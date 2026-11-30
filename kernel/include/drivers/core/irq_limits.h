#ifndef _DRIVER_IRQ_LIMITS_H
#define _DRIVER_IRQ_LIMITS_H

#ifdef CONFIG_AARCH64
/* GIC INTIDs 1020–1023 are reserved. */
#define PLATFORM_IRQ_MAX_LINES 1020U
#else
#define PLATFORM_IRQ_MAX_LINES 256U
#endif

#endif
