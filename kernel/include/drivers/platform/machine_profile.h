/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVERS_CORE_MACHINE_PROFILE_H
#define A20_DRIVERS_CORE_MACHINE_PROFILE_H

#include "core/smp.h"

struct a64_uefi_handoff;

/*
 * A machine profile is the hardware description for one board family that
 * shares a boot layout.  It is a normal registered object, not a board-file
 * switch: the board supplies the architecture/boot substrate (UEFI handoff,
 * GIC, PSCI, PCIe ECAM) while a profile supplies the machine's platform
 * devices, CPU topology and early MMIO apertures.
 *
 * Profiles are selected once, after the boot context is published and before
 * board early_init.  The highest-priority matching profile wins; a profile
 * with no match callback matches only when nothing else does.
 */
struct machine_profile {
    const char *name;
    int priority;
    bool (*match)(void);
    unsigned (*smp_discover)(smp_cpu_desc_t *cpus, unsigned capacity,
                             uint64_t boot_mpidr);
    void (*firmware_devices)(const struct a64_uefi_handoff *handoff);
    void (*early_init)(void);
    void (*enumerate_devices)(void);
    void (*prepare_scheduler)(void);
};

int machine_profile_register(const struct machine_profile *profile);
/* Idempotent; safe to call from board early_init and boot-context setup. */
const struct machine_profile *machine_profile_select(void);
const struct machine_profile *machine_profile_active(void);

/* Dispatch helpers for board and generic boot code.  A missing profile hook
 * is a no-op, never a board-specific fallback. */
unsigned machine_profile_smp_discover(smp_cpu_desc_t *cpus, unsigned capacity,
                                      uint64_t boot_mpidr);
void machine_profile_firmware_devices(const struct a64_uefi_handoff *handoff);
void machine_profile_early_init(void);
void machine_profile_enumerate_devices(void);
void machine_profile_prepare_scheduler(void);

#endif
