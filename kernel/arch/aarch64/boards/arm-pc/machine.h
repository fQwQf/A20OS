#pragma once
#include "core/smp.h"

unsigned arm_pc_machine_smp_discover(smp_cpu_desc_t *cpus, unsigned capacity, uint64_t boot_mpidr);
void arm_pc_machine_enumerate_devices(void);
void arm_pc_machine_prepare_scheduler(void);
void arm_pc_machine_early_init(void);
struct a64_uefi_handoff;
void arm_pc_machine_firmware_devices(const struct a64_uefi_handoff *handoff);
