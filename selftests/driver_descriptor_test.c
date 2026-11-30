/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Host-side check of the stable .a20drv descriptor contract.
 *
 * The descriptor is read by the kernel loader and by user-space drvctl, so its
 * layout is a binary ABI.  New bus IDs and match macros must not change the
 * 112-byte v2 layout or the ABI compatibility rule.
 */
#include <assert.h>
#include <stddef.h>
#include <string.h>

#include "drivers/driver_descriptor.h"
#include "drivers/virtio_ids.h"

int main(void)
{
    _Static_assert(sizeof(a20_driver_descriptor_t) == 112,
                   "v2 descriptor layout is a binary ABI");
    _Static_assert(offsetof(a20_driver_descriptor_t, match) == 60,
                   "match table offset is part of the ABI");
    _Static_assert(A20_DRIVER_BUS_VIRTIO == 4,
                   "virtio bus ID is appended to the v2 enum");
    _Static_assert(A20_DRIVER_BUS_ACPI == 5 && A20_DRIVER_BUS_DT == 6,
                   "modalias bus IDs are appended without renumbering");
    _Static_assert(sizeof(a20_driver_id_table_t) == 304,
                   "optional .a20drvid table is a fixed binary layout");
    _Static_assert(sizeof(a20_driver_match_table_t) == 112,
                   "optional .a20drvm table is a fixed binary layout");

    a20_driver_match_t match = A20_DRIVER_MATCH(A20_DRIVER_BUS_VIRTIO,
                                                VIRTIO_ID_BLOCK, 0);
    assert(match.bus == A20_DRIVER_BUS_VIRTIO);
    assert(match.vendor == VIRTIO_ID_BLOCK);
    assert(match.device == 0);

    a20_driver_descriptor_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.magic = A20_DRIVER_DESCRIPTOR_MAGIC;
    desc.version = A20_DRIVER_DESCRIPTOR_VERSION;
    desc.placement = A20_DRIVER_PLACEMENT_USER_SERVICE;
    desc.type = A20_DRIVER_TYPE_BLOCK;
    strcpy(desc.name, "virtio-blk-user");
    desc.abi = A20_DRIVER_ABI;
    desc.match_count = 1;
    desc.match[0] = match;
    assert(a20_driver_descriptor_sane(&desc));
    assert(a20_driver_abi_supported(A20_DRIVER_ABI));
    assert(a20_driver_abi_supported(A20_DRIVER_ABI_SDK_V1));
    assert(a20_driver_abi_supported(A20_DRIVER_ABI_SDK_V2));
    assert(!a20_driver_abi_supported(A20_DRIVER_ABI + 1));
    desc.abi = A20_DRIVER_ABI + 1;
    assert(!a20_driver_descriptor_sane(&desc));
    desc.abi = A20_DRIVER_ABI;

    desc.match_count = A20_DRIVER_MAX_MATCH + 1;
    assert(!a20_driver_descriptor_sane(&desc));

    a20_driver_id_table_t ids;
    memset(&ids, 0, sizeof(ids));
    ids.magic = A20_DRIVER_ID_MAGIC;
    ids.version = A20_DRIVER_ID_TABLE_VERSION;
    ids.count = 2;
    ids.ids[0].bus = A20_DRIVER_BUS_ACPI;
    strcpy(ids.ids[0].id, "PNP0C0F");
    ids.ids[1].bus = A20_DRIVER_BUS_DT;
    strcpy(ids.ids[1].id, "a20,test-device");
    assert(a20_driver_id_table_sane(&ids));
    ids.ids[0].bus = A20_DRIVER_BUS_PCI;
    assert(!a20_driver_id_table_sane(&ids));
    ids.ids[0].bus = A20_DRIVER_BUS_ACPI;
    ids.count = A20_DRIVER_MAX_IDS + 1;
    assert(!a20_driver_id_table_sane(&ids));

    desc.match_count = A20_DRIVER_MAX_MATCH;
    a20_driver_match_table_t extra;
    memset(&extra, 0, sizeof(extra));
    extra.magic = A20_DRIVER_MATCH_TABLE_MAGIC;
    extra.version = A20_DRIVER_MATCH_TABLE_VERSION;
    extra.count = 2;
    a20_driver_match_t extra_match =
        A20_DRIVER_MATCH(A20_DRIVER_BUS_PCI, 0x1022, 0x15c1);
    extra.match[0] = extra_match;
    extra_match = (a20_driver_match_t)
        A20_DRIVER_MATCH(A20_DRIVER_BUS_VIRTIO, VIRTIO_ID_INPUT, 0);
    extra.match[1] = extra_match;
    assert(a20_driver_match_table_sane(&extra));
    assert(a20_driver_match_total(&desc, &extra) == 6);
    assert(a20_driver_match_at(&desc, &extra, 0) == &desc.match[0]);
    assert(a20_driver_match_at(&desc, &extra, 4) == &extra.match[0]);
    assert(a20_driver_match_at(&desc, &extra, 5) == &extra.match[1]);
    assert(a20_driver_match_at(&desc, &extra, 6) == NULL);
    extra.match[0].bus = A20_DRIVER_BUS_ACPI;
    assert(!a20_driver_match_table_sane(&extra));
    extra.match[0].bus = A20_DRIVER_BUS_PCI;
    extra.count = A20_DRIVER_MAX_EXTRA_MATCH + 1;
    assert(!a20_driver_match_table_sane(&extra));

    return 0;
}
