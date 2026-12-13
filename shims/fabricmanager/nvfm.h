/*
 * Copyright 2026 NVIDIA CORPORATION
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The structures a client of libnvfm passes, laid out as the SDK's
 * nv_fm_types.h lays them out.
 */

#ifndef MOKKA_NVFM_H
#define MOKKA_NVFM_H

#include "fabric.h"

typedef void *fmHandle_t;
typedef int fmReturn_t;

typedef struct {
	unsigned int version;
	char addressInfo[FM_MAX_STR_LENGTH];
	unsigned int timeoutMs;
	unsigned int addressIsUnixSocket;
	unsigned int addressType;
} fmConnectParams_t;

typedef struct {
	unsigned int domain, bus, device, function;
} fmPciDevice_t;

typedef struct {
	unsigned int physicalId;
	char uuid[FM_UUID_BUFFER_SIZE];
	char pciBusId[FM_DEVICE_PCI_BUS_ID_BUFFER_SIZE];
	unsigned int numNvLinksAvailable;
	unsigned int maxNumNvLinks;
	unsigned int nvlinkLineRateMBps;
} fmFabricPartitionGpuInfo_t;

typedef struct {
	unsigned int partitionId;
	unsigned int isActive;
	unsigned int numGpus;
	fmFabricPartitionGpuInfo_t gpuInfo[FM_MAX_NUM_GPUS];
} fmFabricPartitionInfo_t;

typedef struct {
	unsigned int version;
	unsigned int numPartitions;
	unsigned int maxNumPartitions;
	fmFabricPartitionInfo_t partitionInfo[FM_MAX_FABRIC_PARTITIONS];
} fmFabricPartitionList_t;

typedef struct {
	unsigned int version;
	unsigned int numPartitions;
	unsigned int partitionIds[FM_MAX_FABRIC_PARTITIONS];
} fmActivatedFabricPartitionList_t;

typedef struct {
	char uuid[FM_UUID_BUFFER_SIZE];
	char pciBusId[FM_DEVICE_PCI_BUS_ID_BUFFER_SIZE];
	unsigned int numPorts;
	unsigned int portNum[FM_MAX_NUM_NVLINK_PORTS];
} fmNvlinkFailedDeviceInfo_t;

typedef struct {
	unsigned int version;
	unsigned int numGpus;
	unsigned int numSwitches;
	fmNvlinkFailedDeviceInfo_t gpuInfo[FM_MAX_NUM_GPUS];
	fmNvlinkFailedDeviceInfo_t switchInfo[FM_MAX_NUM_NVSWITCHES];
} fmNvlinkFailedDevices_t;

typedef struct {
	unsigned int partitionId;
	unsigned int numGpus;
	unsigned int gpuPhysicalIds[FM_MAX_NUM_GPUS];
} fmUnsupportedFabricPartitionInfo_t;

typedef struct {
	unsigned int version;
	unsigned int numPartitions;
	fmUnsupportedFabricPartitionInfo_t partitionInfo[FM_MAX_FABRIC_PARTITIONS];
} fmUnsupportedFabricPartitionList_t;

#define FM_VERSION(type, ver) ((unsigned int)(sizeof(type) | ((ver) << 24)))

/* The tags the SDK headers give; a layout that drifts fails the build. */
_Static_assert(FM_VERSION(fmConnectParams_t, 2) == 0x02000110, "connect");
_Static_assert(FM_VERSION(fmFabricPartitionList_t, 1) == 0x0102030c, "list");
_Static_assert(FM_VERSION(fmActivatedFabricPartitionList_t, 1) == 0x01000108,
	       "activated");
_Static_assert(FM_VERSION(fmNvlinkFailedDevices_t, 1) == 0x010028bc, "failed");
_Static_assert(FM_VERSION(fmUnsupportedFabricPartitionList_t, 1) == 0x01001208,
	       "unsupported");
_Static_assert(sizeof(fmPciDevice_t) == 16, "pci device");

#endif
