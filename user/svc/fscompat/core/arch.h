/* fscompat/core/arch.h — shields defs.h from referencing arch inline assembly. */
#ifndef _ARCH_COMPAT_H
#define _ARCH_COMPAT_H

/* The diskfs crash-injection point needs the kernel's emergency halt path.
 * In the user-space filesystem server there is no CPU/firmware control, so
 * the compat runtime provides inert equivalents that keep the journal code
 * linkable without pulling architecture assembly into userspace. */
void arch_local_irq_disable(void);
void firmware_shutdown(void);
void arch_halt(void);

#endif /* _ARCH_COMPAT_H */
