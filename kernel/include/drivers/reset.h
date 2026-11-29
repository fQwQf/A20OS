/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVERS_RESET_H
#define A20_DRIVERS_RESET_H

#include "core/types.h"

struct device;
struct reset_control;

struct reset_ops {
    int (*assert)(void *context, uint32_t line);
    int (*deassert)(void *context, uint32_t line);
    /* Optional; 1 means the line is asserted. */
    int (*status)(void *context, uint32_t line, int *asserted);
};

int reset_controller_register(struct device *provider, const char *name,
                              const struct reset_ops *ops, void *context);
int reset_controller_unregister(const char *name);

/* Task context.  Missing provider -> -EPROBE_DEFER. */
int reset_control_get(struct device *consumer, const char *provider,
                      uint32_t line, struct reset_control **out);
int reset_control_assert(struct reset_control *control);
int reset_control_deassert(struct reset_control *control);
int reset_control_status(struct reset_control *control, int *asserted);
/* Drops the access handle.  The line level is unchanged; callers restoring a
 * firmware state may put an asserted line. */
int reset_control_put(struct reset_control *control);

#endif
