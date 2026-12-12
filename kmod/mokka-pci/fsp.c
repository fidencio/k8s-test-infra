// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

/*
 * The firmware of a GPU that has a confidential computing mode, and of an
 * NVSwitch, as far as host tools talk to it: they store the mode in firmware
 * settings, "knobs", through a mailbox in BAR0, and reset the device, after
 * which firmware reports the mode it came up in.
 *
 * A mailbox is a protocol and not a memory: a message goes in and comes out
 * one word at a time through the same register. Host tools reach BAR0 through
 * a mapping, where the kernel sees no access at all, so the pages that hold
 * the mailbox are never mapped, and each access to them faults and is carried
 * out here on behalf of the instruction that made it.
 */

#include <linux/mm.h>
#include <linux/pci.h>
#include <linux/ptrace.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>

#include "mokka.h"

/* Hopper: channel 2 of the firmware processor's shared memory. */
#define MOKKA_EMEM_BASE 2048
#define MOKKA_EMEMC 0x8f2ad0
#define MOKKA_EMEMD 0x8f2ad4
#define MOKKA_QUEUE_HEAD 0x8f2c10
#define MOKKA_QUEUE_TAIL 0x8f2c14
#define MOKKA_MSGQ_HEAD 0x8f2c90
#define MOKKA_MSGQ_TAIL 0x8f2c94

/* Blackwell and Rubin: one mailbox in each direction. */
#define MOKKA_MNOC_INFO_SEND 0x8f1f04
#define MOKKA_MNOC_RDATA_SEND 0x8f1f08
#define MOKKA_MNOC_INFO_RECV 0x8f1f84
#define MOKKA_MNOC_WDATA_RECV 0x8f1f88
#define MOKKA_MNOC_SIZE_MASK 0xfffff
#define MOKKA_MNOC_NEW_MSG BIT(20)
#define MOKKA_MNOC_READY BIT(24)
#define MOKKA_MNOC_CREDITS BIT(26)

/* A message: two header words, then the command and what it carries. */
#define MOKKA_MCTP_HEADER 0xc0000000
#define MOKKA_MCTP_MSG(type) (0x0010de7e | (u32)(type) << 24)
#define MOKKA_NVDM_PRC 0x13
#define MOKKA_NVDM_RESPONSE 0x15
#define MOKKA_PRC_READ 0xc
#define MOKKA_PRC_WRITE 0xd
#define MOKKA_PRC_INVALID_KNOB 0x1e3

#define MOKKA_KNOB_CCD 6
#define MOKKA_KNOB_CCM 8
#define MOKKA_KNOB_PPCIE 45

/* The settings firmware has; it refuses any other. */
static const u8 mokka_fsp_knob_ids[MOKKA_FSP_KNOBS] = {
	2, 4, MOKKA_KNOB_CCD, MOKKA_KNOB_CCM, 10, 34, MOKKA_KNOB_PPCIE,
};

static u16 *mokka_fsp_knob(struct mokka_fsp *fsp, u32 id)
{
	int i;

	for (i = 0; i < MOKKA_FSP_KNOBS; i++)
		if (mokka_fsp_knob_ids[i] == id)
			return &fsp->knobs[i];
	return NULL;
}

void mokka_fsp_init(struct mokka_fsp *fsp, enum mokka_fsp_mailbox mailbox,
		    u32 cc_reg, bool cc, u32 ppcie_bit)
{
	spin_lock_init(&fsp->lock);
	fsp->mailbox = mailbox;
	fsp->cc_reg = cc_reg;
	fsp->cc = cc;
	fsp->ppcie_bit = ppcie_bit;
}

/*
 * Firmware starting again: whatever was in the mailbox is gone, and the mode
 * is the one the settings ask for. Called with interrupts off.
 */
void mokka_fsp_reset(struct mokka_fsp *fsp)
{
	u32 state = 0;

	if (fsp->mailbox == MOKKA_FSP_NONE)
		return;

	spin_lock(&fsp->lock);
	if (fsp->cc && *mokka_fsp_knob(fsp, MOKKA_KNOB_CCM))
		state = *mokka_fsp_knob(fsp, MOKKA_KNOB_CCD) ? 3 : 1;
	if (*mokka_fsp_knob(fsp, MOKKA_KNOB_PPCIE))
		state |= fsp->ppcie_bit;
	fsp->cc_state = state;

	memset(fsp->emem, 0, sizeof(fsp->emem));
	fsp->ememc = 0;
	fsp->emem_at = MOKKA_FSP_EMEM_WORDS;
	fsp->queue_head = 0;
	fsp->queue_tail = 0;
	fsp->msgq_head = 0;
	fsp->msgq_tail = 0;
	fsp->cmd_len = 0;
	fsp->cmd_expected = 0;
	fsp->resp_len = 0;
	fsp->resp_at = 0;
	fsp->info_send = 0;
	spin_unlock(&fsp->lock);
}

/* Returns the words of the answer in resp, or 0 for a message not understood. */
static unsigned int mokka_fsp_answer(struct mokka_fsp *fsp, const u32 *cmd,
				     unsigned int len, u32 *resp)
{
	unsigned int n = 5;
	u32 sub, completion = 0;
	u16 *knob;

	if (len < 3 || cmd[1] != MOKKA_MCTP_MSG(MOKKA_NVDM_PRC))
		return 0;
	sub = cmd[2] & 0xff;
	knob = mokka_fsp_knob(fsp, cmd[2] >> 16);

	if (sub == MOKKA_PRC_READ) {
		if (knob)
			resp[n++] = *knob;
	} else if (sub == MOKKA_PRC_WRITE && len >= 4) {
		if (knob)
			*knob = cmd[3];
	} else {
		return 0;
	}
	if (!knob)
		completion = MOKKA_PRC_INVALID_KNOB;

	resp[0] = MOKKA_MCTP_HEADER;
	resp[1] = MOKKA_MCTP_MSG(MOKKA_NVDM_RESPONSE);
	resp[2] = 0;
	resp[3] = MOKKA_NVDM_PRC;
	resp[4] = completion;
	return n;
}

static void mokka_emem_doorbell(struct mokka_fsp *fsp)
{
	u32 resp[MOKKA_FSP_MSG_WORDS];
	unsigned int at = (fsp->queue_head - MOKKA_EMEM_BASE) / 4;
	unsigned int len = (fsp->queue_tail - fsp->queue_head) / 4 + 1;
	unsigned int n = 0;

	if (fsp->queue_head >= MOKKA_EMEM_BASE && at < MOKKA_FSP_EMEM_WORDS &&
	    len <= MOKKA_FSP_MSG_WORDS && at + len <= MOKKA_FSP_EMEM_WORDS)
		n = mokka_fsp_answer(fsp, &fsp->emem[at], len, resp);
	fsp->queue_tail = fsp->queue_head;
	if (!n)
		return;

	memcpy(fsp->emem, resp, n * sizeof(u32));
	fsp->msgq_head = MOKKA_EMEM_BASE;
	fsp->msgq_tail = MOKKA_EMEM_BASE + (n - 1) * 4;
}

static bool mokka_emem_access(struct mokka_fsp *fsp, u32 off, u32 *val,
			      bool write)
{
	u32 *reg = NULL;

	switch (off) {
	case MOKKA_EMEMC:
		reg = &fsp->ememc;
		break;
	case MOKKA_EMEMD:
		/* Out of the channel reads as nothing and stores nowhere. */
		if (fsp->emem_at >= MOKKA_FSP_EMEM_WORDS) {
			if (!write)
				*val = 0;
			return true;
		}
		reg = &fsp->emem[fsp->emem_at++];
		break;
	case MOKKA_QUEUE_HEAD:
		reg = &fsp->queue_head;
		break;
	case MOKKA_QUEUE_TAIL:
		reg = &fsp->queue_tail;
		break;
	case MOKKA_MSGQ_HEAD:
		reg = &fsp->msgq_head;
		break;
	case MOKKA_MSGQ_TAIL:
		reg = &fsp->msgq_tail;
		break;
	default:
		return false;
	}

	if (!write) {
		*val = *reg;
		return true;
	}
	*reg = *val;

	if (off == MOKKA_EMEMC) {
		u32 at = *val & 0xffffff;

		fsp->emem_at = at < MOKKA_EMEM_BASE ? MOKKA_FSP_EMEM_WORDS :
						      (at - MOKKA_EMEM_BASE) / 4;
	}
	/* Head meeting tail is the queue being emptied, not a message. */
	if (off == MOKKA_QUEUE_HEAD && fsp->queue_head != fsp->queue_tail)
		mokka_emem_doorbell(fsp);
	return true;
}

static bool mokka_mnoc_access(struct mokka_fsp *fsp, u32 off, u32 *val,
			      bool write)
{
	switch (off) {
	case MOKKA_MNOC_INFO_RECV:
		if (!write) {
			*val = MOKKA_MNOC_READY | MOKKA_MNOC_CREDITS;
		} else if (*val & MOKKA_MNOC_NEW_MSG) {
			fsp->cmd_len = 0;
			fsp->cmd_expected = (*val & MOKKA_MNOC_SIZE_MASK) / 4;
			if (fsp->cmd_expected > MOKKA_FSP_MSG_WORDS)
				fsp->cmd_expected = 0;
		}
		return true;
	case MOKKA_MNOC_WDATA_RECV:
		if (!write) {
			*val = 0;
			return true;
		}
		if (fsp->cmd_len >= fsp->cmd_expected)
			return true;
		fsp->cmd[fsp->cmd_len++] = *val;
		if (fsp->cmd_len < fsp->cmd_expected)
			return true;

		fsp->resp_at = 0;
		fsp->resp_len = mokka_fsp_answer(fsp, fsp->cmd, fsp->cmd_len,
						 fsp->resp);
		fsp->cmd_expected = 0;
		if (fsp->resp_len)
			fsp->info_send = MOKKA_MNOC_READY | fsp->resp_len * 4;
		return true;
	case MOKKA_MNOC_INFO_SEND:
		if (!write)
			*val = fsp->info_send;
		return true;
	case MOKKA_MNOC_RDATA_SEND:
		if (write)
			return true;
		*val = 0;
		if (fsp->resp_at < fsp->resp_len)
			*val = fsp->resp[fsp->resp_at++];
		if (fsp->resp_at == fsp->resp_len)
			fsp->info_send = 0;
		return true;
	}
	return false;
}

/* False for a register that is no part of the mailbox, which is memory. */
static bool mokka_fsp_access(struct mokka_fsp *fsp, u32 off, u32 *val,
			     bool write)
{
	unsigned long flags;
	bool ret;

	spin_lock_irqsave(&fsp->lock, flags);
	if (fsp->mailbox == MOKKA_FSP_EMEM)
		ret = mokka_emem_access(fsp, off, val, write);
	else
		ret = mokka_mnoc_access(fsp, off, val, write);
	spin_unlock_irqrestore(&fsp->lock, flags);
	return ret;
}

bool mokka_fsp_traps(const struct mokka_fsp *fsp, pgoff_t pgoff)
{
	switch (fsp->mailbox) {
	case MOKKA_FSP_EMEM:
		return pgoff >= MOKKA_EMEMC >> PAGE_SHIFT &&
		       pgoff <= MOKKA_MSGQ_TAIL >> PAGE_SHIFT;
	case MOKKA_FSP_MNOC:
		return pgoff >= MOKKA_MNOC_INFO_SEND >> PAGE_SHIFT &&
		       pgoff <= MOKKA_MNOC_WDATA_RECV >> PAGE_SHIFT;
	default:
		return false;
	}
}

/*
 * The instruction that faulted. A register is read and written 32 bits at a
 * time, and a compiler turns that into a load, a store, or a comparison with
 * what the register holds. Anything else is refused, which the caller turns
 * into a bus error.
 */
enum mokka_mmio_op {
	MOKKA_MMIO_LOAD,
	MOKKA_MMIO_STORE,
	MOKKA_MMIO_CMP,
	MOKKA_MMIO_TEST,
};

struct mokka_mmio {
	enum mokka_mmio_op op;
	/* What a store stores, and what a comparison compares with. */
	u32 val;
	/* The comparison is of the register with val, not of val with it. */
	bool mem_first;
	/* Where a load goes; negative for nowhere. */
	int reg;
	unsigned int len;
};

#if defined(CONFIG_X86_64)
static unsigned long *mokka_mmio_gpr(struct pt_regs *regs, unsigned int n)
{
	static const unsigned short off[] = {
		offsetof(struct pt_regs, ax), offsetof(struct pt_regs, cx),
		offsetof(struct pt_regs, dx), offsetof(struct pt_regs, bx),
		offsetof(struct pt_regs, sp), offsetof(struct pt_regs, bp),
		offsetof(struct pt_regs, si), offsetof(struct pt_regs, di),
		offsetof(struct pt_regs, r8), offsetof(struct pt_regs, r9),
		offsetof(struct pt_regs, r10), offsetof(struct pt_regs, r11),
		offsetof(struct pt_regs, r12), offsetof(struct pt_regs, r13),
		offsetof(struct pt_regs, r14), offsetof(struct pt_regs, r15),
	};

	return (void *)regs + off[n];
}

static unsigned long mokka_mmio_pc(struct pt_regs *regs)
{
	return regs->ip;
}

/* MOV, CMP and TEST with one 32-bit memory operand. */
static int mokka_mmio_decode(struct pt_regs *regs, struct mokka_mmio *io)
{
	u8 insn[15], rex = 0, op, modrm, mod, rm, ext;
	unsigned int n = sizeof(insn), p = 0, reg, imm = 0;

	if (!user_64bit_mode(regs))
		return -EOPNOTSUPP;
	/* The instruction may end where what is mapped ends. */
	while (copy_from_user_nofault(insn, (void __user *)regs->ip, n))
		if (--n < 2)
			return -EAGAIN;

	if ((insn[p] & 0xf0) == 0x40)
		rex = insn[p++];
	if (p + 2 > n)
		return -EAGAIN;
	op = insn[p++];
	modrm = insn[p++];
	mod = modrm >> 6;
	rm = modrm & 7;
	ext = (modrm >> 3) & 7;
	reg = ext | (rex & 4 ? 8 : 0);

	/* 64-bit operands, and operands that are not memory. */
	if ((rex & 8) || mod == 3)
		return -EOPNOTSUPP;

	switch (op) {
	case 0x8b:
		io->op = MOKKA_MMIO_LOAD;
		break;
	case 0x89:
		io->op = MOKKA_MMIO_STORE;
		break;
	case 0xc7:
		if (ext)
			return -EOPNOTSUPP;
		io->op = MOKKA_MMIO_STORE;
		imm = 4;
		break;
	case 0x3b:
		io->op = MOKKA_MMIO_CMP;
		break;
	case 0x39:
		io->op = MOKKA_MMIO_CMP;
		io->mem_first = true;
		break;
	case 0x81:
	case 0x83:
		if (ext != 7)
			return -EOPNOTSUPP;
		io->op = MOKKA_MMIO_CMP;
		io->mem_first = true;
		imm = op == 0x81 ? 4 : 1;
		break;
	case 0x85:
		io->op = MOKKA_MMIO_TEST;
		break;
	case 0xf7:
		if (ext > 1)
			return -EOPNOTSUPP;
		io->op = MOKKA_MMIO_TEST;
		imm = 4;
		break;
	default:
		return -EOPNOTSUPP;
	}

	if (rm == 4) {
		if (p + 1 > n)
			return -EAGAIN;
		if (mod == 0 && (insn[p] & 7) == 5)
			p += 4;
		p++;
	}
	if (mod == 1)
		p += 1;
	else if (mod == 2 || (mod == 0 && rm == 5))
		p += 4;
	p += imm;
	if (p > n)
		return -EAGAIN;

	io->reg = reg;
	io->len = p;
	if (imm == 4)
		io->val = get_unaligned_le32(&insn[p - 4]);
	else if (imm == 1)
		io->val = (s8)insn[p - 1];
	else
		io->val = *mokka_mmio_gpr(regs, reg);
	return 0;
}

static void mokka_mmio_flags(struct pt_regs *regs, const struct mokka_mmio *io,
			     u32 mem)
{
	unsigned long flags = 0;
	u32 res;

	if (io->op == MOKKA_MMIO_TEST) {
		res = mem & io->val;
	} else {
		u32 a = io->mem_first ? mem : io->val;
		u32 b = io->mem_first ? io->val : mem;

		res = a - b;
		if (a < b)
			flags |= X86_EFLAGS_CF;
		if ((a ^ b) & (a ^ res) & BIT(31))
			flags |= X86_EFLAGS_OF;
		if ((a ^ b ^ res) & BIT(4))
			flags |= X86_EFLAGS_AF;
	}
	if (!res)
		flags |= X86_EFLAGS_ZF;
	if (res & BIT(31))
		flags |= X86_EFLAGS_SF;
	if (!(hweight8(res) & 1))
		flags |= X86_EFLAGS_PF;

	regs->flags &= ~(X86_EFLAGS_CF | X86_EFLAGS_OF | X86_EFLAGS_AF |
			 X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_PF);
	regs->flags |= flags;
}

static void mokka_mmio_done(struct pt_regs *regs, const struct mokka_mmio *io,
			    u32 val)
{
	/* A 32-bit load clears the upper half of the register. */
	if (io->op == MOKKA_MMIO_LOAD)
		*mokka_mmio_gpr(regs, io->reg) = val;
	else if (io->op != MOKKA_MMIO_STORE)
		mokka_mmio_flags(regs, io, val);
	regs->ip += io->len;
}
#elif defined(CONFIG_ARM64)
static unsigned long mokka_mmio_pc(struct pt_regs *regs)
{
	return regs->pc;
}

/*
 * LDR and STR of a W register, with an immediate or a register offset and no
 * writeback of the base.
 */
static int mokka_mmio_decode(struct pt_regs *regs, struct mokka_mmio *io)
{
	__le32 raw;
	u32 insn;

	if (compat_user_mode(regs))
		return -EOPNOTSUPP;
	if (copy_from_user_nofault(&raw, (void __user *)regs->pc, sizeof(raw)))
		return -EAGAIN;
	insn = le32_to_cpu(raw);

	/* 32 bits, a general register, and no sign extension. */
	if ((insn & 0xfe800000) != 0xb8000000)
		return -EOPNOTSUPP;
	if (!(insn & BIT(24))) {
		u32 kind = insn & (BIT(21) | 0xc00);

		/* Unscaled immediate, or register offset. */
		if (kind != 0 && kind != (BIT(21) | 0x800))
			return -EOPNOTSUPP;
	}

	io->op = insn & BIT(22) ? MOKKA_MMIO_LOAD : MOKKA_MMIO_STORE;
	io->reg = insn & 31;
	io->len = 4;
	/* Register 31 is the zero register here. */
	if (io->reg == 31) {
		io->reg = -1;
		io->val = 0;
	} else {
		io->val = regs->regs[io->reg];
	}
	return 0;
}

static void mokka_mmio_done(struct pt_regs *regs, const struct mokka_mmio *io,
			    u32 val)
{
	if (io->op == MOKKA_MMIO_LOAD && io->reg >= 0)
		regs->regs[io->reg] = val;
	regs->pc += io->len;
}
#else
static unsigned long mokka_mmio_pc(struct pt_regs *regs)
{
	return 0;
}

static int mokka_mmio_decode(struct pt_regs *regs, struct mokka_mmio *io)
{
	return -EOPNOTSUPP;
}

static void mokka_mmio_done(struct pt_regs *regs, const struct mokka_mmio *io,
			    u32 val)
{
}
#endif

vm_fault_t mokka_fsp_fault(struct mokka_store *store, struct vm_fault *vmf)
{
	u32 off = (vmf->pgoff << PAGE_SHIFT) |
		  offset_in_page(vmf->real_address);
	struct pt_regs *regs = current_pt_regs();
	struct mokka_mmio io = {};
	__le32 *mem = NULL;
	bool write;
	u32 val;
	int ret;

	/* Only an instruction of the task itself can be carried out for it. */
	if (!(vmf->flags & FAULT_FLAG_USER) || !IS_ALIGNED(off, 4))
		return VM_FAULT_SIGBUS;

	ret = mokka_mmio_decode(regs, &io);
	/* Not readable right now; running it again brings it back. */
	if (ret == -EAGAIN)
		return VM_FAULT_NOPAGE;
	if (ret) {
		pr_warn_ratelimited("mokka: %s[%d] reads or writes the firmware mailbox with an instruction at %#lx that is not a 32-bit load, store or comparison\n",
				    current->comm, task_pid_nr(current),
				    mokka_mmio_pc(regs));
		return VM_FAULT_SIGBUS;
	}

	write = io.op == MOKKA_MMIO_STORE;
	val = io.val;
	if (!mokka_fsp_access(&store->fsp, off, &val, write)) {
		mem = mokka_store_reg(store, off);
		if (!mem)
			return VM_FAULT_OOM;
		if (write)
			*mem = cpu_to_le32(val);
		else
			val = le32_to_cpu(*mem);
	}

	mokka_mmio_done(regs, &io, val);
	return VM_FAULT_NOPAGE;
}
