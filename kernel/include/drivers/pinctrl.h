/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVERS_PINCTRL_H
#define A20_DRIVERS_PINCTRL_H

#include "core/types.h"

struct device;
struct pinctrl;

/*
 * Pin controllers expose their native pin configuration register.  The pin
 * number is controller-defined; consumers save, modify and restore that value
 * through the framework instead of mapping the TLMM/SoC register window.
 */
struct pinctrl_ops {
    int (*pin_read)(void *context, uint32_t pin, uint32_t *value);
    int (*pin_write)(void *context, uint32_t pin, uint32_t value);
};

int pinctrl_controller_register(struct device *provider, const char *name,
                                const struct pinctrl_ops *ops, void *context);
int pinctrl_controller_unregister(const char *name);

/* Task context.  Missing provider -> -EPROBE_DEFER. */
int pinctrl_get(struct device *consumer, const char *provider,
                struct pinctrl **out);
int pinctrl_pin_read(struct pinctrl *pinctrl, uint32_t pin, uint32_t *value);
int pinctrl_pin_write(struct pinctrl *pinctrl, uint32_t pin, uint32_t value);
int pinctrl_pin_update(struct pinctrl *pinctrl, uint32_t pin, uint32_t mask,
                       uint32_t value);
int pinctrl_put(struct pinctrl *pinctrl);

#endif
