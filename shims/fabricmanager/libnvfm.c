/*
 * Copyright 2026 NVIDIA CORPORATION
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Stands in for libnvfm, the client library of Fabric Manager, where the
 * daemon is the stand-in next to this file. A client such as fmclient loads
 * the library by name and calls it with the structures of the SDK, so those
 * are reproduced here to the byte, and each call checks the version tag the
 * way the SDK does: a client built against other structures is refused, not
 * misread.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "fabric.h"
#include "nvfm.h"

#define FM_ADDR_UNIX 2

struct connection {
	FILE *in, *out;
};

static int initialized;

#define EXPORT __attribute__((visibility("default")))

EXPORT fmReturn_t fmLibInit(void)
{
	initialized = 1;
	return FM_ST_SUCCESS;
}

EXPORT fmReturn_t fmLibShutdown(void)
{
	initialized = 0;
	return FM_ST_SUCCESS;
}

static int dial(const fmConnectParams_t *params)
{
	struct timeval wait = { .tv_sec = params->timeoutMs / 1000,
				.tv_usec = params->timeoutMs % 1000 * 1000 };
	char host[FM_MAX_STR_LENGTH], *port;
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	struct sockaddr_in sin = { .sin_family = AF_INET,
				   .sin_port = htons(FABRIC_PORT) };
	size_t len;
	int fd, ret;

	if (params->addressType == FM_ADDR_UNIX || params->addressIsUnixSocket) {
		len = strnlen(params->addressInfo, FM_MAX_STR_LENGTH);
		if (len >= sizeof(sun.sun_path))
			return -1;
		memcpy(sun.sun_path, params->addressInfo, len);
		fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0)
			return -1;
		ret = connect(fd, (struct sockaddr *)&sun, sizeof(sun));
	} else {
		snprintf(host, sizeof(host), "%s", params->addressInfo);
		port = strchr(host, ':');
		if (port) {
			*port++ = '\0';
			sin.sin_port = htons(atoi(port));
		}
		if (inet_pton(AF_INET, host, &sin.sin_addr) != 1)
			return -1;
		fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0)
			return -1;
		ret = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
	}
	if (ret < 0) {
		close(fd);
		return -1;
	}
	if (params->timeoutMs)
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
	return fd;
}

EXPORT fmReturn_t fmConnect(fmConnectParams_t *params, fmHandle_t *handle)
{
	struct connection *conn;
	int fd;

	if (!initialized)
		return FM_ST_UNINITIALIZED;
	if (!params || !handle)
		return FM_ST_BADPARAM;
	if (params->version != FM_VERSION(fmConnectParams_t, 2))
		return FM_ST_VERSION_MISMATCH;

	fd = dial(params);
	if (fd < 0)
		return FM_ST_CONNECTION_NOT_VALID;

	conn = calloc(1, sizeof(*conn));
	if (conn) {
		conn->in = fdopen(fd, "r");
		conn->out = fdopen(dup(fd), "w");
	}
	if (!conn || !conn->in || !conn->out) {
		close(fd);
		free(conn);
		return FM_ST_GENERIC_ERROR;
	}
	*handle = conn;
	return FM_ST_SUCCESS;
}

EXPORT fmReturn_t fmDisconnect(fmHandle_t handle)
{
	struct connection *conn = handle;

	if (!conn)
		return FM_ST_BADPARAM;
	fclose(conn->out);
	fclose(conn->in);
	free(conn);
	return FM_ST_SUCCESS;
}

/* Sends one request and reads the reply line; what follows "OK" is in line. */
static fmReturn_t ask(struct connection *conn, char *line, const char *request)
{
	int status;

	if (!initialized)
		return FM_ST_UNINITIALIZED;
	if (!conn)
		return FM_ST_BADPARAM;
	if (fprintf(conn->out, "%s\n", request) < 0 || fflush(conn->out) ||
	    !fgets(line, FABRIC_LINE, conn->in))
		return FM_ST_CONNECTION_NOT_VALID;
	if (!strncmp(line, "OK", 2)) {
		memmove(line, line + 2, strlen(line + 2) + 1);
		return FM_ST_SUCCESS;
	}
	if (sscanf(line, "ERR %d", &status) == 1 && status)
		return status;
	return FM_ST_GENERIC_ERROR;
}

EXPORT fmReturn_t fmGetSupportedFabricPartitions(fmHandle_t handle,
						 fmFabricPartitionList_t *list)
{
	unsigned int max, count, links, rate, i, j;
	struct connection *conn = handle;
	char line[FABRIC_LINE], *tok;
	fmReturn_t ret;

	if (!list)
		return FM_ST_BADPARAM;
	if (list->version != FM_VERSION(fmFabricPartitionList_t, 1))
		return FM_ST_VERSION_MISMATCH;

	ret = ask(conn, line, "LIST");
	if (ret)
		return ret;
	if (sscanf(line, "%u %u %u %u", &max, &count, &links, &rate) != 4 ||
	    count > FM_MAX_FABRIC_PARTITIONS)
		return FM_ST_GENERIC_ERROR;

	memset(list->partitionInfo, 0, sizeof(list->partitionInfo));
	list->maxNumPartitions = max;
	list->numPartitions = count;
	for (i = 0; i < count; i++) {
		fmFabricPartitionInfo_t *p = &list->partitionInfo[i];

		if (!fgets(line, sizeof(line), conn->in) ||
		    sscanf(line, "P %u %u %u", &p->partitionId, &p->isActive,
			   &p->numGpus) != 3 ||
		    p->numGpus > FM_MAX_NUM_GPUS)
			return FM_ST_GENERIC_ERROR;
		strtok(line, " \n");
		for (j = 0; j < 3; j++)
			strtok(NULL, " \n");
		for (j = 0; j < p->numGpus; j++) {
			tok = strtok(NULL, " \n");
			if (!tok)
				return FM_ST_GENERIC_ERROR;
			/*
			 * No UUID and no address: the daemon is in a VM that
			 * has the switches and none of the GPUs.
			 */
			p->gpuInfo[j].physicalId = strtoul(tok, NULL, 10);
			p->gpuInfo[j].numNvLinksAvailable = links;
			p->gpuInfo[j].maxNumNvLinks = links;
			p->gpuInfo[j].nvlinkLineRateMBps = rate;
		}
	}
	return FM_ST_SUCCESS;
}

static fmReturn_t change(fmHandle_t handle, const char *verb, unsigned int id)
{
	char line[FABRIC_LINE], request[64];

	snprintf(request, sizeof(request), "%s %u", verb, id);
	return ask(handle, line, request);
}

EXPORT fmReturn_t fmActivateFabricPartition(fmHandle_t handle, unsigned int id)
{
	return change(handle, "ACTIVATE", id);
}

/* Virtual functions are for vGPU, which has no simulated counterpart. */
EXPORT fmReturn_t fmActivateFabricPartitionWithVFs(fmHandle_t handle,
						   unsigned int id,
						   fmPciDevice_t *vfs,
						   unsigned int count)
{
	return FM_ST_NOT_SUPPORTED;
}

EXPORT fmReturn_t fmDeactivateFabricPartition(fmHandle_t handle,
					      unsigned int id)
{
	return change(handle, "DEACTIVATE", id);
}

EXPORT fmReturn_t
fmSetActivatedFabricPartitions(fmHandle_t handle,
			       fmActivatedFabricPartitionList_t *list)
{
	char line[FABRIC_LINE], request[FABRIC_LINE];
	unsigned int i;
	int len;

	if (!list || list->numPartitions > FM_MAX_FABRIC_PARTITIONS)
		return FM_ST_BADPARAM;
	if (list->version != FM_VERSION(fmActivatedFabricPartitionList_t, 1))
		return FM_ST_VERSION_MISMATCH;

	len = snprintf(request, sizeof(request), "SETACTIVE %u",
		       list->numPartitions);
	for (i = 0; i < list->numPartitions; i++)
		len += snprintf(request + len, sizeof(request) - len, " %u",
				list->partitionIds[i]);
	return ask(handle, line, request);
}

EXPORT fmReturn_t fmGetNvlinkFailedDevices(fmHandle_t handle,
					   fmNvlinkFailedDevices_t *devices)
{
	char line[FABRIC_LINE];
	fmReturn_t ret;

	if (!devices)
		return FM_ST_BADPARAM;
	if (devices->version != FM_VERSION(fmNvlinkFailedDevices_t, 1))
		return FM_ST_VERSION_MISMATCH;

	ret = ask(handle, line, "FAILED");
	if (ret)
		return ret;
	/* Links that do not exist do not fail. */
	devices->numGpus = 0;
	devices->numSwitches = 0;
	return FM_ST_SUCCESS;
}

EXPORT fmReturn_t
fmGetUnsupportedFabricPartitions(fmHandle_t handle,
				 fmUnsupportedFabricPartitionList_t *list)
{
	char line[FABRIC_LINE];
	fmReturn_t ret;

	if (!list)
		return FM_ST_BADPARAM;
	if (list->version != FM_VERSION(fmUnsupportedFabricPartitionList_t, 1))
		return FM_ST_VERSION_MISMATCH;

	ret = ask(handle, line, "UNSUPPORTED");
	if (ret)
		return ret;
	list->numPartitions = 0;
	return FM_ST_SUCCESS;
}
