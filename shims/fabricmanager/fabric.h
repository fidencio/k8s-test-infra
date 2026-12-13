/*
 * Copyright 2026 NVIDIA CORPORATION
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * What the stand-in for Fabric Manager and the stand-in for its client library
 * say to each other. The real pair speaks a protocol of its own that nothing
 * else reads, so this one is free to be the least that carries the calls: one
 * request line, one reply line, and after the reply to LIST one line for each
 * partition.
 *
 *   LIST                   OK <max> <count> <links> <rate>
 *                          P <id> <active> <gpus> <slot>...
 *   ACTIVATE <id>          OK | ERR <status>
 *   DEACTIVATE <id>        OK | ERR <status>
 *   SETACTIVE <n> <id>...  OK | ERR <status>
 *   UNSUPPORTED            OK 0
 *   FAILED                 OK 0 0
 *
 * A status is one of the client library's, as nv_fm_types.h numbers them.
 */

#ifndef MOKKA_FABRIC_H
#define MOKKA_FABRIC_H

#define FABRIC_PORT 6666
#define FABRIC_LINE 512

#define FM_MAX_STR_LENGTH 256
#define FM_UUID_BUFFER_SIZE 80
#define FM_DEVICE_PCI_BUS_ID_BUFFER_SIZE 32
#define FM_MAX_NUM_GPUS 16
#define FM_MAX_NUM_NVSWITCHES 12
#define FM_MAX_FABRIC_PARTITIONS 64
#define FM_MAX_NUM_NVLINK_PORTS 64

#define FM_ST_SUCCESS 0
#define FM_ST_BADPARAM -1
#define FM_ST_GENERIC_ERROR -2
#define FM_ST_NOT_SUPPORTED -3
#define FM_ST_UNINITIALIZED -4
#define FM_ST_TIMEOUT -5
#define FM_ST_VERSION_MISMATCH -6
#define FM_ST_CONNECTION_NOT_VALID -9
#define FM_ST_PARTITION_ID_IN_USE -17
#define FM_ST_PARTITION_ID_NOT_IN_USE -18
#define FM_ST_RESOURCE_USED_IN_ANOTHER_PARTITION -24

#endif
