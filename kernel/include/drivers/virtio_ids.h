/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRIVERS_VIRTIO_IDS_H
#define _DRIVERS_VIRTIO_IDS_H

/*
 * Standard virtio device IDs (virtio specification, "Device ID").
 *
 * A virtio-mmio transport is identified by the magic value at offset 0x000
 * and the device ID at offset 0x008.  Device IDs are part of the transport
 * ABI, not a board address, so user-space driver descriptors can match on
 * them without knowing which QEMU/board slot the device occupies.
 */
#define VIRTIO_ID_NET        1U
#define VIRTIO_ID_BLOCK      2U
#define VIRTIO_ID_CONSOLE    3U
#define VIRTIO_ID_RNG        4U
#define VIRTIO_ID_BALLOON    5U
#define VIRTIO_ID_SCSI       8U
#define VIRTIO_ID_9P         9U
#define VIRTIO_ID_GPU       16U
#define VIRTIO_ID_INPUT     18U
#define VIRTIO_ID_SOUND     25U

#define VIRTIO_MMIO_MAGIC_VALUE 0x74726976U /* "virt" */

#endif /* _DRIVERS_VIRTIO_IDS_H */
