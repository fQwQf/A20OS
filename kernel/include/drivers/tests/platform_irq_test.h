/*
 * A20OS platform-bus IRQ resource channel self-check.
 *
 * Compiled only when CONFIG_PLATFORM_IRQ_TEST=y; see
 * kernel/drivers/tests/platform_irq_test.c for what it asserts and why it is
 * not a hardware test.
 */
#ifndef _DRIVERS_TESTS_PLATFORM_IRQ_TEST_H
#define _DRIVERS_TESTS_PLATFORM_IRQ_TEST_H

#ifdef CONFIG_PLATFORM_IRQ_TEST
int platform_irq_test_run(void);
#else
static inline int platform_irq_test_run(void) { return 0; }
#endif

#endif