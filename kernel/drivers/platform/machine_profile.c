/* SPDX-License-Identifier: Apache-2.0
 *
 * Runtime machine-profile registry.  Board files describe how the CPU enters
 * the kernel; a profile describes what machine the kernel woke up on.  The two
 * no longer share a compile-time directory or selector.
 */
#include "drivers/platform/machine_profile.h"
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"

#define MACHINE_PROFILE_MAX 8

static const struct machine_profile *g_profiles[MACHINE_PROFILE_MAX];
static size_t g_profile_count;
static const struct machine_profile *g_active;

int machine_profile_register(const struct machine_profile *profile)
{
    if (!profile || !profile->name)
        return -EINVAL;
    for (size_t i = 0; i < g_profile_count; i++)
        if (g_profiles[i] == profile || !strcmp(g_profiles[i]->name, profile->name))
            return -EEXIST;
    if (g_profile_count >= MACHINE_PROFILE_MAX)
        return -ENOSPC;
    g_profiles[g_profile_count++] = profile;
    return 0;
}

/* A board-specific machine description may live in a separately linked
 * platform unit.  It registers itself through this weak hook instead of the
 * board including its private header. */
__attribute__((weak)) const struct machine_profile *machine_profile_builtin(void)
{
    return NULL;
}

const struct machine_profile *machine_profile_select(void)
{
    if (g_active)
        return g_active;
    const struct machine_profile *builtin = machine_profile_builtin();
    if (builtin)
        (void)machine_profile_register(builtin);

    const struct machine_profile *best = NULL;
    for (size_t i = 0; i < g_profile_count; i++) {
        const struct machine_profile *profile = g_profiles[i];
        if (profile->match && !profile->match())
            continue;
        if (!best || profile->priority > best->priority)
            best = profile;
    }
    g_active = best;
    if (best)
        klog_event(KLOG_INFO, "MACHINE", "profile '%s' selected\n", best->name);
    return best;
}

const struct machine_profile *machine_profile_active(void)
{
    return g_active ? g_active : machine_profile_select();
}

unsigned machine_profile_smp_discover(smp_cpu_desc_t *cpus, unsigned capacity,
                                      uint64_t boot_mpidr)
{
    const struct machine_profile *profile = machine_profile_active();
    if (profile && profile->smp_discover)
        return profile->smp_discover(cpus, capacity, boot_mpidr);
    if (capacity)
        cpus[0] = (smp_cpu_desc_t){.hw_id = boot_mpidr};
    return capacity ? 1 : 0;
}

void machine_profile_firmware_devices(const struct a64_uefi_handoff *handoff)
{
    const struct machine_profile *profile = machine_profile_active();
    if (profile && profile->firmware_devices)
        profile->firmware_devices(handoff);
}

void machine_profile_early_init(void)
{
    const struct machine_profile *profile = machine_profile_active();
    if (profile && profile->early_init)
        profile->early_init();
}

void machine_profile_enumerate_devices(void)
{
    const struct machine_profile *profile = machine_profile_active();
    if (profile && profile->enumerate_devices)
        profile->enumerate_devices();
}

void machine_profile_prepare_scheduler(void)
{
    const struct machine_profile *profile = machine_profile_active();
    if (profile && profile->prepare_scheduler)
        profile->prepare_scheduler();
}
