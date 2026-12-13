/*
 * Copyright 2026 NVIDIA CORPORATION
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Stands in for nv-fabricmanager on simulated NVLink switches. The real daemon
 * trains the links through the switches and then answers its client library,
 * which is how a Service VM is told to put GPUs in partitions. There are no
 * links here. What is kept is what the rest of the stack depends on: the
 * daemon comes up only where there are switches, says so in the words the
 * guest's init waits for, and holds a partition table that behaves like the
 * real one when partitions are activated and deactivated.
 *
 * The table is the one Fabric Manager has for the board. The switches say how
 * many GPUs that is; the GPUs themselves are in other VMs or on the host, and
 * are known here by module slot alone, as they are to the real daemon.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <endian.h>
#include <fcntl.h>
#include <glob.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <syslog.h>
#include <unistd.h>

#include "fabric.h"

#define BOARD_GLOB "/proc/driver/nvidia-nvswitch/devices/*/mokka-board"

/* Where a simulated ConnectX says how many GPUs its board has. */
#define BOARD_FIELD "MOKKA:GPUS="
#define PCI_GLOB "/sys/bus/pci/devices/*"
#define VENDOR_MELLANOX 0x15b3
#define CLASS_INFINIBAND 0x0207

/* An H100 has 18 links to the switches, at 26.5625 Gb/s a lane. */
#define NVLINKS 18
#define NVLINK_RATE_MBPS 26562

struct partition {
	unsigned int ngpus;
	unsigned int slots[FM_MAX_NUM_GPUS];
	int active;
};

static struct partition table[FM_MAX_FABRIC_PARTITIONS];
static unsigned int npartitions;

struct config {
	int fabric_mode;
	int daemonize;
	int port;
	char bind[64];
	char socket[108];
	char topology[256];
};

static void say(int priority, const char *fmt, ...)
{
	va_list ap, copy;

	va_start(ap, fmt);
	va_copy(copy, ap);
	vsyslog(priority, fmt, ap);
	vprintf(fmt, copy);
	putchar('\n');
	fflush(stdout);
	va_end(copy);
	va_end(ap);
}

static void add(unsigned int first, unsigned int count, unsigned int step)
{
	struct partition *p = &table[npartitions++];
	unsigned int i;

	for (i = 0; i < count; i++)
		p->slots[p->ngpus++] = first + i * step;
}

/*
 * Fabric Manager offers the whole board, then halves of it down to single
 * GPUs. On the eight-GPU board the pairs are not neighbours: the documented
 * table has 1 with 3 and 2 with 4, which is how the modules sit on the
 * switches, and a client written against that board may count on the IDs.
 */
static void build_table(unsigned int gpus)
{
	unsigned int size, first;

	if (gpus == 8) {
		add(1, 8, 1);
		add(1, 4, 1);
		add(5, 4, 1);
		add(1, 2, 2);
		add(2, 2, 2);
		add(5, 2, 2);
		add(6, 2, 2);
	} else {
		for (size = gpus; size > 1; size /= 2) {
			for (first = 1; first + size <= gpus + 1; first += size)
				add(first, size, 1);
			if (size % 2)
				break;
		}
	}
	for (first = 1; first <= gpus; first++)
		add(first, 1, 1);
}

static int shares_gpu(const struct partition *a, const struct partition *b)
{
	unsigned int i, j;

	for (i = 0; i < a->ngpus; i++)
		for (j = 0; j < b->ngpus; j++)
			if (a->slots[i] == b->slots[j])
				return 1;
	return 0;
}

static int activate(unsigned int id)
{
	unsigned int i;

	if (id >= npartitions)
		return FM_ST_BADPARAM;
	if (table[id].active)
		return FM_ST_PARTITION_ID_IN_USE;
	for (i = 0; i < npartitions; i++)
		if (table[i].active && shares_gpu(&table[i], &table[id]))
			return FM_ST_RESOURCE_USED_IN_ANOTHER_PARTITION;
	table[id].active = 1;
	return FM_ST_SUCCESS;
}

static int deactivate(unsigned int id)
{
	if (id >= npartitions)
		return FM_ST_BADPARAM;
	if (!table[id].active)
		return FM_ST_PARTITION_ID_NOT_IN_USE;
	table[id].active = 0;
	return FM_ST_SUCCESS;
}

/*
 * The call for a daemon that restarted while VMs kept their GPUs: it is told
 * which partitions are in use and takes that as its state.
 */
static int set_active(char *args)
{
	unsigned int ids[FM_MAX_FABRIC_PARTITIONS], n, i, j;
	char *tok = strtok(args, " ");

	if (!tok)
		return FM_ST_BADPARAM;
	n = strtoul(tok, NULL, 10);
	if (n > FM_MAX_FABRIC_PARTITIONS)
		return FM_ST_BADPARAM;
	for (i = 0; i < n; i++) {
		tok = strtok(NULL, " ");
		if (!tok)
			return FM_ST_BADPARAM;
		ids[i] = strtoul(tok, NULL, 10);
		if (ids[i] >= npartitions)
			return FM_ST_BADPARAM;
		for (j = 0; j < i; j++)
			if (shares_gpu(&table[ids[j]], &table[ids[i]]))
				return FM_ST_RESOURCE_USED_IN_ANOTHER_PARTITION;
	}
	for (i = 0; i < npartitions; i++)
		table[i].active = 0;
	for (i = 0; i < n; i++)
		table[ids[i]].active = 1;
	return FM_ST_SUCCESS;
}

static void reply_status(FILE *out, int status)
{
	if (status == FM_ST_SUCCESS)
		fputs("OK\n", out);
	else
		fprintf(out, "ERR %d\n", status);
}

static void serve(int fd, const struct config *cfg)
{
	struct timeval idle = { .tv_sec = 30 };
	char line[FABRIC_LINE];
	unsigned int i, j;
	FILE *in, *out;
	int status;

	/* One client at a time, so one that goes quiet must not hold the rest. */
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &idle, sizeof(idle));
	in = fdopen(fd, "r");
	out = fdopen(dup(fd), "w");
	if (!in || !out)
		goto out;

	while (fgets(line, sizeof(line), in)) {
		line[strcspn(line, "\r\n")] = '\0';

		/* Without virtualization the real daemon has no partitions. */
		if (!cfg->fabric_mode) {
			reply_status(out, FM_ST_NOT_SUPPORTED);
		} else if (!strcmp(line, "LIST")) {
			fprintf(out, "OK %u %u %u %u\n", npartitions,
				npartitions, NVLINKS, NVLINK_RATE_MBPS);
			for (i = 0; i < npartitions; i++) {
				fprintf(out, "P %u %d %u", i, table[i].active,
					table[i].ngpus);
				for (j = 0; j < table[i].ngpus; j++)
					fprintf(out, " %u", table[i].slots[j]);
				fputc('\n', out);
			}
		} else if (!strncmp(line, "ACTIVATE ", 9)) {
			status = activate(strtoul(line + 9, NULL, 10));
			say(LOG_INFO, "activate partition %s: %d", line + 9,
			    status);
			reply_status(out, status);
		} else if (!strncmp(line, "DEACTIVATE ", 11)) {
			status = deactivate(strtoul(line + 11, NULL, 10));
			say(LOG_INFO, "deactivate partition %s: %d", line + 11,
			    status);
			reply_status(out, status);
		} else if (!strncmp(line, "SETACTIVE ", 10)) {
			reply_status(out, set_active(line + 10));
		} else if (!strcmp(line, "UNSUPPORTED")) {
			fputs("OK 0\n", out);
		} else if (!strcmp(line, "FAILED")) {
			fputs("OK 0 0\n", out);
		} else {
			reply_status(out, FM_ST_BADPARAM);
		}
		fflush(out);
	}
out:
	if (out)
		fclose(out);
	if (in)
		fclose(in);
	else
		close(fd);
}

static unsigned int board_gpus(unsigned int *switches)
{
	unsigned int gpus = 0, n;
	glob_t found;
	size_t i;
	FILE *f;

	*switches = 0;
	if (glob(BOARD_GLOB, 0, NULL, &found))
		return 0;
	for (i = 0; i < found.gl_pathc; i++) {
		f = fopen(found.gl_pathv[i], "r");
		if (!f)
			continue;
		if (fscanf(f, "GPUs: %u", &n) == 1 && n > gpus)
			gpus = n;
		fclose(f);
		(*switches)++;
	}
	globfree(&found);
	return gpus;
}

static unsigned long sysfs_hex(const char *device, const char *attr)
{
	char path[FABRIC_LINE], value[32] = "";
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", device, attr);
	f = fopen(path, "r");
	if (!f)
		return 0;
	if (!fgets(value, sizeof(value), f))
		value[0] = '\0';
	fclose(f);
	return strtoul(value, NULL, 16);
}

/*
 * On B200 and later the switches are reached through ConnectX functions, and
 * the real daemon runs on an InfiniBand port of one. Nothing here uses the
 * port. The functions are looked up on the PCI bus, and the board is read
 * from their vital product data, which is there whatever driver has them.
 */
static unsigned int connectx_gpus(unsigned int *functions)
{
	char path[FABRIC_LINE], vpd[512];
	unsigned int gpus = 0, n;
	glob_t found;
	size_t i, len;
	char *field;
	FILE *f;

	*functions = 0;
	if (glob(PCI_GLOB, 0, NULL, &found))
		return 0;
	for (i = 0; i < found.gl_pathc; i++) {
		const char *device = found.gl_pathv[i];

		if (sysfs_hex(device, "vendor") != VENDOR_MELLANOX ||
		    sysfs_hex(device, "class") >> 8 != CLASS_INFINIBAND)
			continue;
		(*functions)++;

		snprintf(path, sizeof(path), "%s/vpd", device);
		f = fopen(path, "r");
		if (!f)
			continue;
		len = fread(vpd, 1, sizeof(vpd) - 1, f);
		fclose(f);
		vpd[len] = 0;
		field = memmem(vpd, len, BOARD_FIELD, strlen(BOARD_FIELD));
		if (field && sscanf(field + strlen(BOARD_FIELD), "%u", &n) == 1 &&
		    n > gpus)
			gpus = n;
	}
	globfree(&found);
	return gpus;
}

static void read_config(const char *path, struct config *cfg)
{
	char line[FABRIC_LINE], *value;
	FILE *f = fopen(path, "r");

	if (!f) {
		say(LOG_ERR, "cannot read %s", path);
		exit(1);
	}
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		value = strchr(line, '=');
		if (line[0] == '#' || !value)
			continue;
		*value++ = '\0';
		if (!strcmp(line, "FABRIC_MODE"))
			cfg->fabric_mode = atoi(value);
		else if (!strcmp(line, "DAEMONIZE"))
			cfg->daemonize = atoi(value);
		else if (!strcmp(line, "FM_CMD_PORT_NUMBER"))
			cfg->port = atoi(value);
		else if (!strcmp(line, "FM_CMD_BIND_INTERFACE"))
			snprintf(cfg->bind, sizeof(cfg->bind), "%s", value);
		else if (!strcmp(line, "FM_CMD_UNIX_SOCKET_PATH"))
			snprintf(cfg->socket, sizeof(cfg->socket), "%s", value);
		else if (!strcmp(line, "TOPOLOGY_FILE_PATH"))
			snprintf(cfg->topology, sizeof(cfg->topology), "%s",
				 value);
	}
	fclose(f);
}

static int listen_tcp(const struct config *cfg)
{
	struct sockaddr_in addr = { .sin_family = AF_INET,
				    .sin_port = htons(cfg->port) };
	int fd, one = 1;

	if (inet_pton(AF_INET, cfg->bind, &addr.sin_addr) != 1)
		return -1;
	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(fd, 8) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int listen_unix(const struct config *cfg)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", cfg->socket);
	unlink(cfg->socket);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    chmod(cfg->socket, 0666) < 0 || listen(fd, 8) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

int main(int argc, char **argv)
{
	struct config cfg = { .port = FABRIC_PORT, .bind = "127.0.0.1" };
	struct pollfd fds[2];
	unsigned int gpus, switches;
	const char *path = NULL, *guid = NULL;
	int opt, nfds = 0, i, fd;

	openlog("nv-fabricmanager", LOG_PID, LOG_DAEMON);

	/* -g names the port to run on, and so says the fabric is a ConnectX one. */
	while ((opt = getopt(argc, argv, "c:g:")) != -1) {
		if (opt == 'c')
			path = optarg;
		else if (opt == 'g')
			guid = optarg;
	}
	if (!path) {
		fprintf(stderr, "usage: nv-fabricmanager -c <config>\n");
		return 1;
	}
	read_config(path, &cfg);

	gpus = guid ? connectx_gpus(&switches) : board_gpus(&switches);
	if (!switches) {
		say(LOG_ERR, "no %s found, nothing to manage",
		    guid ? "switch-management function" : "NVSwitch");
		return 1;
	}
	if (!gpus || gpus > FM_MAX_NUM_GPUS) {
		say(LOG_ERR, "%u fabric devices of a board with %u GPUs",
		    switches, gpus);
		return 1;
	}
	/*
	 * With switches of its own the real daemon reads the board's topology
	 * from this directory and exits without it. The files are not looked
	 * at here, but an image in which the directory is out of reach has to
	 * fail as it would with the real daemon.
	 */
	if (!guid && cfg.topology[0] && access(cfg.topology, R_OK | X_OK) < 0) {
		say(LOG_ERR, "cannot open the topology directory %s",
		    cfg.topology);
		return 1;
	}
	build_table(gpus);

	fds[nfds].fd = listen_tcp(&cfg);
	if (fds[nfds].fd < 0) {
		say(LOG_ERR, "cannot listen on %s:%d", cfg.bind, cfg.port);
		return 1;
	}
	fds[nfds++].events = POLLIN;
	if (cfg.socket[0]) {
		fds[nfds].fd = listen_unix(&cfg);
		if (fds[nfds].fd < 0) {
			say(LOG_ERR, "cannot listen on %s", cfg.socket);
			return 1;
		}
		fds[nfds++].events = POLLIN;
	}

	if (cfg.daemonize && daemon(0, 0) < 0)
		return 1;
	signal(SIGPIPE, SIG_IGN);

	say(LOG_INFO, "%u %s, %u GPUs, %u partitions, fabric mode %d",
	    switches, guid ? "switch-management functions" : "NVSwitches",
	    gpus, npartitions, cfg.fabric_mode);
	/*
	 * What the guest's init waits for: with switches of its own the real
	 * daemon announces the in-band path, and on a ConnectX fabric, where
	 * the subnet manager has that part, it reports its state.
	 */
	if (guid)
		say(LOG_INFO, "port %s; fabric manager state is `3` (configured)",
		    guid);
	else
		say(LOG_INFO, "FM starting NvLink Inband");

	for (;;) {
		if (poll(fds, nfds, -1) < 0)
			continue;
		for (i = 0; i < nfds; i++) {
			if (!(fds[i].revents & POLLIN))
				continue;
			fd = accept(fds[i].fd, NULL, NULL);
			if (fd >= 0)
				serve(fd, &cfg);
		}
	}
}
