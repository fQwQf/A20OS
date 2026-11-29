/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVERS_GPIO_H
#define A20_DRIVERS_GPIO_H

#include "core/types.h"

struct device;
struct gpio_desc;

struct gpio_ops {
    int (*get)(void *context, uint32_t line);
    /* Output latch, independent of the input sample. */
    int (*get_output)(void *context, uint32_t line);
    int (*set)(void *context, uint32_t line, int high);
    /* input != 0 selects input; 0 selects output. */
    int (*direction)(void *context, uint32_t line, int input);
};

int gpio_chip_register(struct device *provider, const char *name,
                       const struct gpio_ops *ops, void *context);
int gpio_chip_unregister(const char *name);

/* Task context.  Missing provider -> -EPROBE_DEFER. */
int gpio_get(struct device *consumer, const char *provider, uint32_t line,
             struct gpio_desc **out);
int gpio_get_value(struct gpio_desc *desc, int *value);
int gpio_get_output(struct gpio_desc *desc, int *value);
int gpio_set_value(struct gpio_desc *desc, int value);
int gpio_direction_input(struct gpio_desc *desc);
int gpio_direction_output(struct gpio_desc *desc);
int gpio_put(struct gpio_desc *desc);

#endif
