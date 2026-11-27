/* Exercise the production Surface GetVariable path with the ARM64 EFI ABI. */
#include <assert.h>
#include <string.h>
#include "../../../kernel/drivers/platform/surface-laptop-7/arm_pc_machine_boot.h"
#define KERNEL_MEMORY_BYTES 4096
#include "../../../kernel/arch/aarch64/boot/uefi/aarch64_loader.c"

static uint8_t ethernet[6] = {0x00,0x00,0x5e,0x01,0x02,0xf2};
static efi_uintn_t length = 6;
static efi_status_t result;

static efi_status_t get_variable(const efi_char16_t *name, const struct efi_guid *guid,
                                 uint32_t *attributes, efi_uintn_t *size, void *data)
{
    const struct efi_guid expected = {
        0xb7f95555, 0x4ea5, 0x4786, {0xb0,0x88,0x78,0xba,0x35,0x0a,0x1b,0x56}};
    assert(!memcmp(name, L"MacAddressEmulationAddress", sizeof(L"MacAddressEmulationAddress")));
    assert(!memcmp(guid, &expected, sizeof(expected)));
    assert(!attributes && *size == 6);
    if (!result)
        memcpy(data, ethernet, length);
    *size = length;
    return result;
}

int main(void)
{
    struct efi_runtime_services runtime = {.get_variable = get_variable};
    struct efi_system_table table = {.runtime_services = &runtime};
    uint8_t wifi[6] = {0};
    surface_collect_wifi_mac(&table, wifi);
    assert(!memcmp(wifi, (uint8_t[]){0x00,0x00,0x5e,0x01,0x02,0xf0}, 6));
    ethernet[4] = ethernet[5] = 0;
    surface_collect_wifi_mac(&table, wifi);
    assert(!memcmp(wifi, (uint8_t[]){0x00,0x00,0x5e,0x00,0xff,0xfe}, 6));

    memset(wifi, 0, 6);
    ethernet[3] = 0;
    surface_collect_wifi_mac(&table, wifi);
    assert(!memcmp(wifi, (uint8_t[6]){0}, 6));
    ethernet[5] = 0x20;
    ethernet[0] |= 1;
    surface_collect_wifi_mac(&table, wifi);
    assert(!memcmp(wifi, (uint8_t[6]){0}, 6));
    ethernet[0] &= ~1U;
    length = 5;
    surface_collect_wifi_mac(&table, wifi);
    assert(!memcmp(wifi, (uint8_t[6]){0}, 6));
    result = EFI_UNSUPPORTED;
    surface_collect_wifi_mac(&table, wifi);
    assert(!memcmp(wifi, (uint8_t[6]){0}, 6));
    table.runtime_services = NULL;
    surface_collect_wifi_mac(&table, wifi);
    assert(!memcmp(wifi, (uint8_t[6]){0}, 6));
}
