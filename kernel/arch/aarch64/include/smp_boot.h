#ifndef _AARCH64_SMP_BOOT_H
#define _AARCH64_SMP_BOOT_H
#include "core/types.h"
/* Publish all levels of the current bootstrap page map to PoC before a
 * secondary with caches/translation off starts its page-table walk. */
void aarch64_boot_clean_page_tables(void);

#ifdef CONFIG_AARCH64_GICV3
void aarch64_gicv3_send_reschedule(uint64_t mpidr);
#endif
#endif
