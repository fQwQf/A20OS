/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_DRIVERS_CLK_H
#define A20_DRIVERS_CLK_H

#include "core/types.h"

struct device;
struct clk;
struct clk_provider;

/*
 * A clock provider exposes numbered clock lines.  The line number is
 * provider-defined: a gate controller may encode a register and bit, while a
 * fixed-clock provider uses an index.  Consumers hold an opaque clk handle, so
 * neither the provider layout nor the machine's register addresses leak into
 * drivers or modules.
 */
struct clk_ops {
    int (*enable)(void *context, uint32_t line);
    int (*disable)(void *context, uint32_t line);
    /* Raw status/observation word for the line's register.  Optional. */
    int (*read)(void *context, uint32_t line, uint32_t *value);
};

int clk_provider_register(struct device *provider, const char *name,
                          const struct clk_ops *ops, void *context);
/* Fails with -EBUSY while consumers still hold handles. */
int clk_provider_unregister(const char *name);

/* Task context.  A missing provider returns -EPROBE_DEFER; a provider that
 * exists but rejects the line returns -ENODEV.  The consumer dependency is
 * recorded so probe ordering survives deferred retries. */
int clk_get(struct device *consumer, const char *provider, uint32_t line,
            struct clk **out);
int clk_enable(struct clk *clk);
int clk_disable(struct clk *clk);
int clk_read(struct clk *clk, uint32_t *value);
/* Returns -EBUSY if the handle is still enabled; callers must not leak that. */
int clk_put(struct clk *clk);

#endif
