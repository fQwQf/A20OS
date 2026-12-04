/*
 * PCI segment-aperture selftest.
 *
 * QEMU's PC machines expose one PCI segment, so a hardware gate cannot create
 * a real nonzero segment.  This selftest drives the production aperture
 * registry and BAR interval allocator with a synthetic segment, proving that
 * an unregistered nonzero segment still fails closed while a platform-
 * registered aperture allocates, releases and reuses a range.
 */
#include "drivers/tests/pci_aperture_test.h"
#include "drivers/bus/pci_hal.h"
#include "firmware/acpi.h"
#include "core/bootargs.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"

#if defined(CONFIG_PCI_APERTURE_TEST) || !defined(A20_KERNEL_BUILD)

#define SELFTEST_SEGMENT 7U
#define SELFTEST_NO_APERTURE_SEGMENT 8U
#define SELFTEST_APERTURE_BASE 0xd0000000ULL
#define SELFTEST_APERTURE_LENGTH 0x100000ULL

static int failures;

static void expect(int condition, const char *what, int got)
{
    if (condition)
        return;
    failures++;
    klog_event(KLOG_ERR, "PCI-APERTURE", "FAIL %s (got %d)\n", what, got);
}

static bool boot_flag(const char *args, const char *key)
{
    if (!args || !key || !key[0])
        return false;
    size_t key_len = strlen(key);
    for (const char *p = args; *p;) {
        while (*p == ' ' || *p == '\t')
            p++;
        const char *end = p;
        while (*end && *end != ' ' && *end != '\t')
            end++;
        size_t len = (size_t)(end - p);
        if (len == key_len && !memcmp(p, key, len))
            return true;
        p = end;
    }
    return false;
}

void pci_aperture_selftest_boot(void)
{
    if (!boot_flag(bootargs_get(), "pci.aperture_test=1"))
        return;

    klog_event(KLOG_INFO, "PCI-APERTURE", "selftest: START\n");

    /* Exercise the firmware-derived path too: on real multi-segment machines
     * this is where a nonzero segment's window comes from. */
    uint64_t acpi_base = 0, acpi_length = 0;
    int acpi_rc = acpi_pci_mmio_aperture(0, &acpi_base, &acpi_length);
    if (!acpi_rc)
        klog_event(KLOG_INFO, "PCI-APERTURE", "ACPI segment 0 aperture=0x%llx length=0x%llx\n",
                   (unsigned long long)acpi_base,
                   (unsigned long long)acpi_length);
    else
        klog_event(KLOG_INFO, "PCI-APERTURE", "ACPI segment 0 aperture unavailable=%d\n",
                   acpi_rc);

    uint64_t base = 0, length = 0;
    int rc = pci_mmio_aperture_register(SELFTEST_SEGMENT,
                                        SELFTEST_APERTURE_BASE,
                                        SELFTEST_APERTURE_LENGTH);
    expect(rc == 0, "register segment aperture", rc);
    rc = pci_mmio_aperture_register(SELFTEST_SEGMENT,
                                    SELFTEST_APERTURE_BASE,
                                    SELFTEST_APERTURE_LENGTH);
    expect(rc == -EEXIST, "reject duplicate segment aperture", rc);
    rc = pci_mmio_aperture_register(SELFTEST_SEGMENT, 0, 0);
    expect(rc == -EINVAL, "reject empty aperture", rc);
    rc = pci_mmio_aperture_lookup(SELFTEST_SEGMENT, &base, &length);
    expect(rc == 0 && base == SELFTEST_APERTURE_BASE &&
               length == SELFTEST_APERTURE_LENGTH,
           "lookup registered aperture", rc);

    uint64_t first = 0, second = 0, reused = 0;
    rc = pci_mmio_allocate_for_test(SELFTEST_SEGMENT, 0x10000, 0, &first);
    expect(rc == 0 && first == SELFTEST_APERTURE_BASE,
           "allocate from registered segment", rc);
    rc = pci_mmio_allocate_for_test(SELFTEST_SEGMENT, 0x20000, 0, &second);
    expect(rc == 0 && second >= first + 0x10000,
           "allocate second range from same segment", rc);
    rc = pci_mmio_allocate_for_test(SELFTEST_NO_APERTURE_SEGMENT, 0x1000, 0,
                                    &reused);
    expect(rc == -EOPNOTSUPP, "unregistered segment fails closed", rc);

    pci_mmio_release_for_test(SELFTEST_SEGMENT, first, 0x10000);
    rc = pci_mmio_allocate_for_test(SELFTEST_SEGMENT, 0x10000, 1, &reused);
    expect(rc == 0 && reused == first,
           "released aperture range is reusable", rc);
    pci_mmio_release_for_test(SELFTEST_SEGMENT, second, 0x20000);
    pci_mmio_release_for_test(SELFTEST_SEGMENT, reused, 0x10000);

    if (failures) {
        klog_event(KLOG_ERR, "PCI-APERTURE", "FAIL failures=%d\n", failures);
        return;
    }
    klog_event(KLOG_INFO, "PCI-APERTURE", "PASS segment=%u base=0x%llx length=0x%llx "
               "allocated=0x%llx reused=0x%llx\n",
               SELFTEST_SEGMENT, (unsigned long long)base,
               (unsigned long long)length, (unsigned long long)first,
               (unsigned long long)reused);
}
#endif
