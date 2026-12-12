// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

/*
 * The firmware side of a ConnectX, as far as the kernel's mlx5 driver needs
 * it to bring the device up with an InfiniBand port. A guest that manages an
 * NVLink fabric through such a device is told which port to use by the port's
 * GUID, and only the real driver can show one.
 *
 * Nothing moves a packet. What is here is the conversation the driver has
 * with firmware before it would: the registers at the start of BAR0 and the
 * command queue the driver keeps in its own memory. The layouts are the
 * driver's own, from <linux/mlx5>.
 *
 * Every access to BAR0 comes here as a read or a write, never through a
 * mapping, so a command is carried out while the driver's write of the
 * doorbell is still in progress.
 */

#include <linux/highmem.h>
#include <linux/mlx5/device.h>
#include <linux/mlx5/driver.h>
#include <linux/mlx5/mlx5_ifc.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "mokka.h"

#define CX_LOG_CMDS 5
#define CX_LOG_STRIDE 6
#define CX_CMDIF_REV 5
/* UAR pages are handed out from a part of BAR0 that holds nothing else. */
#define CX_FIRST_UAR 256
#define CX_UARS 512
/*
 * What the port says it can do, as InfiniBand numbers the bits: a subnet
 * manager may run on it, which is what makes it the port to manage a fabric
 * from, and connections can be managed.
 */
#define CX_CAP_MASK (BIT(1) | BIT(16))

struct mokka_cx {
	struct mutex lock;
	u64 guid;
	u32 cmdq_h;
	u32 cmdq_l;
	u32 health_counter;
	u32 issi;
	u32 next_id;
	u32 next_uar;
	u32 cap_mask;
};

struct mokka_cx *mokka_cx_alloc(u64 guid)
{
	struct mokka_cx *cx = kvzalloc(sizeof(*cx), GFP_KERNEL);

	if (!cx)
		return NULL;
	mutex_init(&cx->lock);
	cx->guid = guid;
	cx->cap_mask = CX_CAP_MASK;
	return cx;
}

/* The device as it is before a driver has touched it. */
void mokka_cx_reset(struct mokka_cx *cx)
{
	mutex_lock(&cx->lock);
	cx->cmdq_h = 0;
	cx->cmdq_l = 0;
	cx->issi = 0;
	cx->next_id = 0;
	cx->next_uar = 0;
	cx->cap_mask = CX_CAP_MASK;
	mutex_unlock(&cx->lock);
}

void mokka_cx_free(struct mokka_cx *cx)
{
	if (!cx)
		return;
	mokka_cx_reset(cx);
	kvfree(cx);
}

/* The driver's memory, at the addresses it gives the device. */
static int cx_guest_rw(struct device *dev, u64 addr, void *buf, size_t len,
		       bool write)
{
	while (len) {
		size_t chunk = min_t(size_t, len, PAGE_SIZE - offset_in_page(addr));
		struct page *page = mokka_iommu_page(dev, addr);
		void *va;

		if (!page)
			return -EFAULT;
		va = kmap_local_page(page);
		if (write)
			memcpy(va + offset_in_page(addr), buf, chunk);
		else
			memcpy(buf, va + offset_in_page(addr), chunk);
		kunmap_local(va);
		addr += chunk;
		buf += chunk;
		len -= chunk;
	}
	return 0;
}

/*
 * A command or its answer beyond the first 16 bytes, which sit in the queue
 * entry itself, is a chain of blocks of the driver's.
 */
static int cx_mailbox_rw(struct device *dev, u64 block, void *buf, size_t len,
			 bool write)
{
	__be64 next;
	int ret;

	while (len) {
		size_t chunk = min_t(size_t, len, MLX5_CMD_DATA_BLOCK_SIZE);

		if (!block)
			return -EFAULT;
		ret = cx_guest_rw(dev, block, buf, chunk, write) ?:
		      cx_guest_rw(dev, block + offsetof(struct mlx5_cmd_prot_block, next),
				  &next, sizeof(next), false);
		if (ret)
			return ret;
		block = be64_to_cpu(next);
		buf += chunk;
		len -= chunk;
	}
	return 0;
}

static u32 cx_new_id(struct mokka_cx *cx)
{
	return ++cx->next_id;
}

/* What the device can do: little, and with one InfiniBand port. */
static void cx_general_caps(void *cap)
{
	MLX5_SET(cmd_hca_cap, cap, log_max_srq_sz, 10);
	MLX5_SET(cmd_hca_cap, cap, log_max_qp_sz, 10);
	MLX5_SET(cmd_hca_cap, cap, log_max_qp, 12);
	MLX5_SET(cmd_hca_cap, cap, log_max_srq, 8);
	MLX5_SET(cmd_hca_cap, cap, log_max_cq_sz, 16);
	MLX5_SET(cmd_hca_cap, cap, log_max_cq, 12);
	MLX5_SET(cmd_hca_cap, cap, log_max_eq_sz, 12);
	MLX5_SET(cmd_hca_cap, cap, log_max_mkey, 16);
	MLX5_SET(cmd_hca_cap, cap, log_max_eq, 6);
	MLX5_SET(cmd_hca_cap, cap, max_indirection, 4);
	MLX5_SET(cmd_hca_cap, cap, log_max_mrw_sz, 30);
	MLX5_SET(cmd_hca_cap, cap, log_max_klm_list_size, 16);
	MLX5_SET(cmd_hca_cap, cap, log_max_ra_req_qp, 4);
	MLX5_SET(cmd_hca_cap, cap, log_max_ra_res_qp, 4);
	MLX5_SET(cmd_hca_cap, cap, log_max_msg, 30);
	MLX5_SET(cmd_hca_cap, cap, port_type, MLX5_CAP_PORT_TYPE_IB);
	MLX5_SET(cmd_hca_cap, cap, num_ports, 1);
	/* The port is described by commands, not by management datagrams. */
	MLX5_SET(cmd_hca_cap, cap, ib_virt, 1);
	MLX5_SET(cmd_hca_cap, cap, cqe_version, 1);
	MLX5_SET(cmd_hca_cap, cap, log_max_pd, 12);
	MLX5_SET(cmd_hca_cap, cap, log_max_xrcd, 4);
	MLX5_SET(cmd_hca_cap, cap, xrc, 1);
	MLX5_SET(cmd_hca_cap, cap, log_max_transport_domain, 4);
	MLX5_SET(cmd_hca_cap, cap, log_pg_sz, PAGE_SHIFT);
	MLX5_SET(cmd_hca_cap, cap, max_wqe_sz_sq, 512);
	MLX5_SET(cmd_hca_cap, cap, max_wqe_sz_rq, 512);
	MLX5_SET(cmd_hca_cap, cap, log_max_mcg, 8);
}

static void cx_vport_context(struct mokka_cx *cx, void *ctx)
{
	MLX5_SET(hca_vport_context, ctx, port_physical_state, 2);
	MLX5_SET(hca_vport_context, ctx, port_state, MLX5_VPORT_ADMIN_STATE_DOWN + 1);
	MLX5_SET(hca_vport_context, ctx, vport_state, MLX5_VPORT_ADMIN_STATE_DOWN + 1);
	MLX5_SET64(hca_vport_context, ctx, port_guid, cx->guid);
	MLX5_SET64(hca_vport_context, ctx, node_guid, cx->guid);
	MLX5_SET(hca_vport_context, ctx, cap_mask1, cx->cap_mask);
	/* The RDMA core sets bits of it for the services it starts. */
	MLX5_SET(hca_vport_context, ctx, cap_mask1_field_select, ~0U);
}

static void cx_access_reg(const void *in, void *out, size_t outlen)
{
	void *data = MLX5_ADDR_OF(access_register_out, out, register_data);
	size_t room = outlen - MLX5_ST_SZ_BYTES(access_register_out);

	switch (MLX5_GET(access_register_in, in, register_id)) {
	case MLX5_REG_PTYS:
		if (room < MLX5_ST_SZ_BYTES(ptys_reg))
			break;
		MLX5_SET(ptys_reg, data, ib_link_width_capability, BIT(1));
		MLX5_SET(ptys_reg, data, ib_proto_capability, BIT(6));
		MLX5_SET(ptys_reg, data, ib_link_width_admin, BIT(1));
		MLX5_SET(ptys_reg, data, ib_proto_admin, BIT(6));
		MLX5_SET(ptys_reg, data, ib_link_width_oper, BIT(1));
		MLX5_SET(ptys_reg, data, ib_proto_oper, BIT(6));
		break;
	case MLX5_REG_PMTU:
		if (room < MLX5_ST_SZ_BYTES(pmtu_reg))
			break;
		MLX5_SET(pmtu_reg, data, max_mtu, 4096);
		MLX5_SET(pmtu_reg, data, admin_mtu, 4096);
		MLX5_SET(pmtu_reg, data, oper_mtu, 4096);
		break;
	case MLX5_REG_PVLC:
		if (room < MLX5_ST_SZ_BYTES(pvlc_reg))
			break;
		MLX5_SET(pvlc_reg, data, vl_hw_cap, 1);
		MLX5_SET(pvlc_reg, data, vl_admin, 1);
		MLX5_SET(pvlc_reg, data, vl_operational, 1);
		break;
	}
}

/*
 * Carries out one command. Whatever is not named here succeeds and answers
 * with zeroes: a device with no features has little to say, and the driver
 * asks about a great many.
 */
static u8 cx_command(struct mokka_cx *cx, const void *in, size_t inlen,
		     void *out, size_t outlen)
{
	u16 opcode = MLX5_GET(enable_hca_in, in, opcode);
	u16 op_mod = MLX5_GET(enable_hca_in, in, op_mod);
	void *p;
	u32 sel;

	switch (opcode) {
	case MLX5_CMD_OP_QUERY_ISSI:
		if (outlen < MLX5_ST_SZ_BYTES(query_issi_out))
			break;
		MLX5_SET(query_issi_out, out, current_issi, cx->issi);
		MLX5_SET(query_issi_out, out, supported_issi_dw0, 3);
		break;
	case MLX5_CMD_OP_SET_ISSI:
		cx->issi = MLX5_GET(set_issi_in, in, current_issi);
		break;
	case MLX5_CMD_OP_QUERY_HCA_CAP:
		if (outlen < MLX5_ST_SZ_BYTES(query_hca_cap_out))
			break;
		if (op_mod >> 1 == MLX5_CAP_GENERAL)
			cx_general_caps(MLX5_ADDR_OF(query_hca_cap_out, out,
						     capability));
		break;
	case MLX5_CMD_OP_ALLOC_UAR:
		MLX5_SET(alloc_uar_out, out, uar,
			 CX_FIRST_UAR + cx->next_uar++ % CX_UARS);
		break;
	case MLX5_CMD_OP_ALLOC_PD:
		MLX5_SET(alloc_pd_out, out, pd, cx_new_id(cx));
		break;
	case MLX5_CMD_OP_ALLOC_TRANSPORT_DOMAIN:
		MLX5_SET(alloc_transport_domain_out, out, transport_domain,
			 cx_new_id(cx));
		break;
	case MLX5_CMD_OP_ALLOC_XRCD:
		MLX5_SET(alloc_xrcd_out, out, xrcd, cx_new_id(cx));
		break;
	case MLX5_CMD_OP_ALLOC_Q_COUNTER:
		MLX5_SET(alloc_q_counter_out, out, counter_set_id,
			 cx_new_id(cx) & 0xff);
		break;
	case MLX5_CMD_OP_CREATE_MKEY:
		MLX5_SET(create_mkey_out, out, mkey_index, cx_new_id(cx));
		break;
	case MLX5_CMD_OP_CREATE_CQ:
		MLX5_SET(create_cq_out, out, cqn, cx_new_id(cx));
		break;
	case MLX5_CMD_OP_CREATE_QP:
		MLX5_SET(create_qp_out, out, qpn, cx_new_id(cx));
		break;
	case MLX5_CMD_OP_CREATE_SRQ:
		MLX5_SET(create_srq_out, out, srqn, cx_new_id(cx));
		break;
	case MLX5_CMD_OP_CREATE_XRC_SRQ:
		MLX5_SET(create_xrc_srq_out, out, xrc_srqn, cx_new_id(cx));
		break;
	case MLX5_CMD_OP_CREATE_RMP:
		MLX5_SET(create_rmp_out, out, rmpn, cx_new_id(cx));
		break;
	case MLX5_CMD_OP_QUERY_HCA_VPORT_CONTEXT:
		if (outlen < MLX5_ST_SZ_BYTES(query_hca_vport_context_out))
			break;
		cx_vport_context(cx, MLX5_ADDR_OF(query_hca_vport_context_out,
						  out, hca_vport_context));
		break;
	case MLX5_CMD_OP_MODIFY_HCA_VPORT_CONTEXT:
		if (inlen < MLX5_ST_SZ_BYTES(modify_hca_vport_context_in))
			break;
		p = MLX5_ADDR_OF(modify_hca_vport_context_in, in,
				 hca_vport_context);
		sel = MLX5_GET(hca_vport_context, p, cap_mask1_field_select);
		cx->cap_mask = (cx->cap_mask & ~sel) |
			       (MLX5_GET(hca_vport_context, p, cap_mask1) & sel);
		break;
	case MLX5_CMD_OP_QUERY_HCA_VPORT_GID:
		if (outlen < MLX5_ST_SZ_BYTES(query_hca_vport_gid_out) + 16)
			break;
		MLX5_SET(query_hca_vport_gid_out, out, gids_num, 1);
		p = MLX5_ADDR_OF(query_hca_vport_gid_out, out, gid);
		/* The link-local prefix and the port's GUID. */
		put_unaligned_be64(0xfe80000000000000ULL, p);
		put_unaligned_be64(cx->guid, p + 8);
		break;
	case MLX5_CMD_OP_QUERY_HCA_VPORT_PKEY:
		if (outlen < MLX5_ST_SZ_BYTES(query_hca_vport_pkey_out) + 4)
			break;
		p = MLX5_ADDR_OF(query_hca_vport_pkey_out, out, pkey);
		put_unaligned_be32(0xffff, p);
		break;
	case MLX5_CMD_OP_ACCESS_REG:
		if (outlen < MLX5_ST_SZ_BYTES(access_register_out) ||
		    inlen < MLX5_ST_SZ_BYTES(access_register_in))
			break;
		/* A register reads back what was written, and then some. */
		memcpy(MLX5_ADDR_OF(access_register_out, out, register_data),
		       MLX5_ADDR_OF(access_register_in, in, register_data),
		       min(inlen - MLX5_ST_SZ_BYTES(access_register_in),
			   outlen - MLX5_ST_SZ_BYTES(access_register_out)));
		cx_access_reg(in, out, outlen);
		break;
	}
	return 0;
}

static void cx_run_command(struct mokka_cx *cx, struct device *dev,
			   unsigned int idx)
{
	u64 cmdq = ((u64)cx->cmdq_h << 32) | cx->cmdq_l;
	u64 entry = cmdq + ((u64)idx << CX_LOG_STRIDE);
	struct mlx5_cmd_layout lay;
	size_t inlen, outlen, inroom, outroom;
	void *in, *out;
	u8 status = MLX5_CMD_STAT_INT_ERR;

	if (!cmdq || cx_guest_rw(dev, entry, &lay, sizeof(lay), false)) {
		dev_warn_ratelimited(dev, "command queue at %#llx is not in the guest's memory\n",
				     cmdq);
		return;
	}
	inlen = be32_to_cpu(lay.inlen);
	outlen = be32_to_cpu(lay.outlen);
	if (inlen > SZ_1M || outlen > SZ_1M) {
		dev_warn_ratelimited(dev, "command %u of %zu bytes for %zu\n",
				     idx, inlen, outlen);
		return;
	}

	/* Room for the largest command layout, whatever the driver sent. */
	inroom = max_t(size_t, inlen, SZ_4K);
	outroom = max_t(size_t, outlen, SZ_4K);
	in = kvzalloc(inroom, GFP_KERNEL);
	out = kvzalloc(outroom, GFP_KERNEL);
	if (!in || !out)
		goto done;

	memcpy(in, lay.in, sizeof(lay.in));
	if (inlen > sizeof(lay.in) &&
	    cx_mailbox_rw(dev, be64_to_cpu(lay.in_ptr), in + sizeof(lay.in),
			  inlen - sizeof(lay.in), false))
		goto done;

	status = cx_command(cx, in, inlen, out, outlen);
	dev_dbg(dev, "command %#x mod %#x: %u\n",
		MLX5_GET(enable_hca_in, in, opcode),
		MLX5_GET(enable_hca_in, in, op_mod), status);
	MLX5_SET(enable_hca_out, out, status, status);

	memcpy(lay.out, out, sizeof(lay.out));
	if (outlen > sizeof(lay.out))
		cx_mailbox_rw(dev, be64_to_cpu(lay.out_ptr),
			      out + sizeof(lay.out), outlen - sizeof(lay.out),
			      true);
done:
	kvfree(in);
	kvfree(out);
	if (status == MLX5_CMD_STAT_INT_ERR)
		*(u8 *)lay.out = status;
	/* Delivered, and the driver's again. */
	lay.status_own = 0;
	cx_guest_rw(dev, entry, &lay, sizeof(lay), true);
}

static u32 cx_reg_read(struct mokka_cx *cx, u32 off)
{
	switch (off) {
	case offsetof(struct mlx5_init_seg, fw_rev):
		return 28 | 39 << 16;
	case offsetof(struct mlx5_init_seg, cmdif_rev_fw_sub):
		return CX_CMDIF_REV << 16 | 1002;
	case offsetof(struct mlx5_init_seg, cmdq_addr_h):
		return cx->cmdq_h;
	case offsetof(struct mlx5_init_seg, cmdq_addr_l_sz):
		return cx->cmdq_l | CX_LOG_CMDS << 4 | CX_LOG_STRIDE;
	case offsetof(struct mlx5_init_seg, health.fw_ver):
		return 28 << 16 | 39;
	case offsetof(struct mlx5_init_seg, health_counter):
		/* A counter that stands still is firmware that has hung. */
		return ++cx->health_counter;
	}
	return 0;
}

static void cx_reg_write(struct mokka_cx *cx, struct device *dev, u32 off,
			 u32 val)
{
	unsigned int idx;

	switch (off) {
	case offsetof(struct mlx5_init_seg, cmdq_addr_h):
		cx->cmdq_h = val;
		break;
	case offsetof(struct mlx5_init_seg, cmdq_addr_l_sz):
		cx->cmdq_l = val & ~0xfffU;
		break;
	case offsetof(struct mlx5_init_seg, cmd_dbell):
		for (idx = 0; idx < BIT(CX_LOG_CMDS); idx++)
			if (val & BIT(idx))
				cx_run_command(cx, dev, idx);
		break;
	}
}

/* One access to BAR0. The registers are big-endian words. */
ssize_t mokka_cx_rw(struct mokka_cx *cx, struct device *dev, char __user *buf,
		    size_t count, loff_t off, bool write)
{
	u8 bytes[8] = {};

	count = min(count, sizeof(bytes));
	if (write && copy_from_user(bytes, buf, count))
		return -EFAULT;

	if (count == 4 && !(off & 3) && off < sizeof(struct mlx5_init_seg)) {
		mutex_lock(&cx->lock);
		if (write)
			cx_reg_write(cx, dev, off, get_unaligned_be32(bytes));
		else
			put_unaligned_be32(cx_reg_read(cx, off), bytes);
		mutex_unlock(&cx->lock);
	}

	if (!write && copy_to_user(buf, bytes, count))
		return -EFAULT;
	return count;
}
