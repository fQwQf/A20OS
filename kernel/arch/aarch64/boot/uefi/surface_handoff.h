#ifndef A20_A64_EFI_SURFACE_HANDOFF_H
#define A20_A64_EFI_SURFACE_HANDOFF_H

static const struct efi_guid smbios3_table_guid = {
    0xf2fd1544, 0x9794, 0x4a2c, {0x99, 0x2e, 0xe5, 0xbb, 0xcf, 0x20, 0xe3, 0x94}};
static const struct efi_guid gop_guid = {
    0x9042a9de, 0x23dc, 0x4a38, {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}};

static uint64_t read_le(const uint8_t *data, unsigned bytes) {
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; i++)
        value |= (uint64_t)data[i] << (8 * i);
    return value;
}

static int bytes_equal(const uint8_t *data, const char *expected, size_t bytes) {
    for (size_t i = 0; i < bytes; i++)
        if (data[i] != (uint8_t)expected[i])
            return 0;
    return 1;
}

/* SMBIOS 3.x entry point and Type 1 System Information's SKU Number. */
static int surface_model_matches(const struct efi_system_table *st) {
    const uint8_t *entry = 0;
    for (efi_uintn_t i = 0; st->configuration_table &&
                            i < st->number_of_table_entries; i++) {
        const struct efi_configuration_table *table = &st->configuration_table[i];
        if (guid_equal(&table->vendor_guid, &smbios3_table_guid)) {
            entry = table->vendor_table;
            break;
        }
    }
    if (!entry || !bytes_equal(entry, "_SM3_", 5) || entry[6] != 24)
        return 0;
    uint8_t checksum = 0;
    for (unsigned i = 0; i < 24; i++)
        checksum += entry[i];
    uint64_t bytes = read_le(entry + 12, 4), address = read_le(entry + 16, 8);
    if (checksum || !address || !bytes || bytes > (1U << 20) ||
        bytes > UINTPTR_MAX - address)
        return 0;
    const uint8_t *record = (const void *)(uintptr_t)address;
    const uint8_t *end = record + bytes;
    const char sku[] = "Surface_Laptop_7th_Edition_2036";
    while ((size_t)(end - record) >= 4) {
        unsigned type = record[0], length = record[1];
        if (type == 127 || length < 4 || length > (size_t)(end - record))
            return 0;
        unsigned index = type == 1 && length > 0x19 ? record[0x19] : 0;
        const uint8_t *p = record + length;
        for (unsigned string = 1; (size_t)(end - p) >= 2; string++) {
            if (!p[0] && !p[1]) {
                record = p + 2;
                break;
            }
            const uint8_t *start = p;
            while (p < end && *p)
                p++;
            if (p == end)
                return 0;
            if (string == index && (size_t)(p - start) == sizeof(sku) - 1)
                return bytes_equal(start, sku, sizeof(sku) - 1);
            if ((size_t)(end - p) < 2)
                return 0;
            if (!p[1]) {
                record = p + 2;
                break;
            }
            p++;
        }
        if (p == end || record <= p)
            return 0;
        if (type == 1)
            return 0;
    }
    return 0;
}

struct efi_gop_info {
    uint32_t version, width, height, format;
    uint32_t red, green, blue, reserved;
    uint32_t pixels_per_scanline;
};

struct efi_gop_mode {
    uint32_t max_mode, mode;
    const struct efi_gop_info *info;
    efi_uintn_t info_size;
    efi_physical_address_t framebuffer;
    efi_uintn_t framebuffer_size;
};

struct efi_gop {
    void *query_mode, *set_mode, *blt;
    const struct efi_gop_mode *mode;
};

static int surface_collect_gop(const struct efi_system_table *st,
                               boot_framebuffer_t *out) {
    struct efi_boot_services *bs = st->boot_services;
    const struct efi_gop *gop = 0;
    if (EFI_ERROR(bs->handle_protocol(st->console_out_handle, &gop_guid,
                                       (void **)&gop)) &&
        EFI_ERROR(bs->locate_protocol(&gop_guid, 0, (void **)&gop)))
        return -1;
    if (!gop || !gop->mode)
        return -1;
    const struct efi_gop_mode *mode = gop->mode;
    const struct efi_gop_info *info = mode->info;
    if (!info || mode->info_size < sizeof(*info) ||
        info->pixels_per_scanline > UINT32_MAX / 4 || info->format > 2)
        return -1;
    *out = (boot_framebuffer_t){
        .magic = BOOT_FRAMEBUFFER_MAGIC,
        .version = BOOT_FRAMEBUFFER_VERSION,
        .physical = mode->framebuffer,
        .aperture_bytes = mode->framebuffer_size,
        .width = info->width,
        .height = info->height,
        .stride = info->pixels_per_scanline * 4,
        .bits_per_pixel = 32,
        .red_mask = info->red,
        .green_mask = info->green,
        .blue_mask = info->blue,
        .reserved_mask = info->reserved,
    };
    if (info->format < 2) {
        out->red_mask = info->format == 0 ? 0x000000ff : 0x00ff0000;
        out->green_mask = 0x0000ff00;
        out->blue_mask = info->format == 0 ? 0x00ff0000 : 0x000000ff;
        out->reserved_mask = 0xff000000;
    }
    /* Accept a whole mapped span with uniform attributes. Device windows
     * surround the DRAM block and are otherwise absent from the allocator. */
    int rc = boot_framebuffer_validate(out);
    if (rc)
        return rc;
    uint64_t end = out->physical + out->aperture_bytes;
    if (end <= 0x40000000 ||
        (out->physical >= SURFACE_RAM_BASE && end <= SURFACE_RAM_END) ||
        (out->physical >= SURFACE_RAM_END && end <= 0x100000000ULL))
        return 0;
    return -1;
}

static int ranges_overlap(uint64_t a, uint64_t a_bytes, uint64_t b,
                          uint64_t b_bytes) {
    return a < b + b_bytes && b < a + a_bytes;
}

static void surface_log_hex(const char *label, uint64_t value) {
    static const char digits[] = "0123456789abcdef";
    char line[20] = "0x";
    for (unsigned i = 0; i < 16; i++)
        line[2 + i] = digits[(value >> (60 - i * 4)) & 15];
    line[18] = '\n';
    esp_log_text(label);
    esp_log_text(line);
}

/* Surface Laptop 7 provisions Wi-Fi at Ethernet pass-through minus two.
 * GetVariable returns just the six address bytes (attributes are separate). */
static void surface_collect_wifi_mac(struct efi_system_table *st, uint8_t wifi[6]) {
    static const struct efi_guid vendor = {
        0xb7f95555, 0x4ea5, 0x4786, {0xb0, 0x88, 0x78, 0xba, 0x35, 0x0a, 0x1b, 0x56}};
    uint8_t eth[6];
    efi_uintn_t size = sizeof(eth);
    if (!st->runtime_services || !st->runtime_services->get_variable) {
        esp_log_text("Surface Wi-Fi MAC: UEFI runtime services unavailable\n");
        return;
    }
    efi_status_t status = st->runtime_services->get_variable(
        L"MacAddressEmulationAddress", &vendor, NULL, &size, eth);
    if (status != EFI_SUCCESS) {
        surface_log_hex("Surface Wi-Fi MAC GetVariable status=", status);
        return;
    }
    if (size != sizeof(eth) || (eth[0] & 1U)) {
        esp_log_text("Surface Wi-Fi MAC: invalid Ethernet address\n");
        return;
    }
    uint32_t nic = ((uint32_t)eth[3] << 16) | ((uint32_t)eth[4] << 8) | eth[5];
    if (nic < 2 || (nic == 2 && !(eth[0] | eth[1] | eth[2]))) {
        esp_log_text("Surface Wi-Fi MAC: invalid address family base\n");
        return;
    }
    nic -= 2;
    copy_bytes(wifi, eth, 3);
    wifi[3] = nic >> 16;
    wifi[4] = nic >> 8;
    wifi[5] = nic;
}

#endif
