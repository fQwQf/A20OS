/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_SURFACE_CLOCKS_H
#define A20_SURFACE_CLOCKS_H
#include "core/string.h"
#include "drivers/bus/platform_bus.h"
#include "drivers/clk.h"

#define SURFACE_CLOCK_PLL 0x100U
#define SURFACE_CLOCK_REGISTERS 6U
#define SURFACE_CLK_PROVIDER "surface-gcc"

/* Provider line encoding: a GCC window, a byte offset and one gate bit. */
#define SURFACE_CLK_WINDOW_SHARED 0U
#define SURFACE_CLK_WINDOW_USB_A  1U
#define SURFACE_CLK_WINDOW_USB_C0 2U
#define SURFACE_CLK_WINDOW_USB_C1 3U
#define SURFACE_CLK_WINDOW_PLL    0xfU
#define SURFACE_CLK_LINE(window, offset, bit) \
    (((uint32_t)(window) << 24) | ((uint32_t)(offset) << 5) | ((uint32_t)(bit) & 31U))
#define SURFACE_CLK_PLL_LINE(offset) \
    SURFACE_CLK_LINE(SURFACE_CLK_WINDOW_PLL, (offset), 0U)
#define SURFACE_CLK_GATE_LINE(offset, bit) \
    SURFACE_CLK_LINE(SURFACE_CLK_WINDOW_SHARED, (offset), (bit))

extern platform_device_t surface_clocks;

/* A consumer's cached handles.  The generic clk core owns provider lookup,
 * enable accounting and dependency ordering; this helper only maps the
 * Surface register/bit vocabulary to numbered clock lines. */
struct surface_clock_client {
    device_t *dev;
    struct clk *lines[SURFACE_CLOCK_REGISTERS][32];
    uint32_t votes[SURFACE_CLOCK_REGISTERS];
};

static inline const unsigned *surface_clock_offsets(void)
{
    static const unsigned offsets[SURFACE_CLOCK_REGISTERS] = {
        0, 8, 0x10, 0x20, 0x28, 0x30,
    };
    return offsets;
}

static inline int surface_clock_index(unsigned offset)
{
    const unsigned *offsets = surface_clock_offsets();
    for (unsigned i = 0; i < SURFACE_CLOCK_REGISTERS; i++)
        if (offsets[i] == offset)
            return (int)i;
    return -1;
}

static inline int surface_clock_get(device_t *consumer,
                                    struct surface_clock_client *client)
{
    if (!consumer || !client)
        return -EINVAL;
    memset(client, 0, sizeof(*client));
    client->dev = consumer;
    return 0;
}

static inline int surface_clock_vote(struct surface_clock_client *client,
                                     unsigned offset, uint32_t mask,
                                     bool enable)
{
    int n = surface_clock_index(offset);
    if (!client || !client->dev || n < 0 || !mask)
        return -EINVAL;
    uint32_t changed = 0;
    for (unsigned bit = 0; bit < 32; bit++) {
        uint32_t one = 1U << bit;
        if (!(mask & one) || (!!(client->votes[n] & one) == enable))
            continue;
        struct clk *clk = client->lines[n][bit];
        if (!clk) {
            int rc = clk_get(client->dev, SURFACE_CLK_PROVIDER,
                             SURFACE_CLK_GATE_LINE(offset, bit), &clk);
            if (rc) {
                for (unsigned undo = 0; undo < bit; undo++)
                    if (changed & (1U << undo))
                        (void)(enable ? clk_disable : clk_enable)
                            (client->lines[n][undo]);
                client->votes[n] &= ~changed;
                return rc;
            }
            client->lines[n][bit] = clk;
        }
        int rc = enable ? clk_enable(clk) : clk_disable(clk);
        if (rc) {
            for (unsigned undo = 0; undo < bit; undo++)
                if (changed & (1U << undo))
                    (void)(enable ? clk_disable : clk_enable)
                        (client->lines[n][undo]);
            client->votes[n] &= ~changed;
            return rc;
        }
        changed |= one;
    }
    if (enable)
        client->votes[n] |= changed;
    else
        client->votes[n] &= ~changed;
    return 0;
}

static inline int surface_clock_read(struct surface_clock_client *client,
                                     unsigned offset, uint32_t *out)
{
    if (!client || !client->dev || !out)
        return -EINVAL;
    uint32_t line;
    int n = surface_clock_index(offset);
    if (offset == SURFACE_CLOCK_PLL || offset == SURFACE_CLOCK_PLL + 0x10 ||
        offset == SURFACE_CLOCK_PLL + 0x14 || offset == SURFACE_CLOCK_PLL + 0x18)
        line = SURFACE_CLK_PLL_LINE(offset - SURFACE_CLOCK_PLL);
    else if (n >= 0)
        line = SURFACE_CLK_GATE_LINE(offset, 0);
    else
        return -EINVAL;
    struct clk *clk;
    int rc = clk_get(client->dev, SURFACE_CLK_PROVIDER, line, &clk);
    if (rc)
        return rc;
    rc = clk_read(clk, out);
    (void)clk_put(clk);
    return rc;
}

static inline int surface_clock_read_line(struct surface_clock_client *client,
                                          uint32_t line, uint32_t *out)
{
    if (!client || !client->dev || !out)
        return -EINVAL;
    struct clk *clk;
    int rc = clk_get(client->dev, SURFACE_CLK_PROVIDER, line, &clk);
    if (rc)
        return rc;
    rc = clk_read(clk, out);
    (void)clk_put(clk);
    return rc;
}

static inline int surface_clock_clear(struct surface_clock_client *client)
{
    if (!client)
        return -EINVAL;
    const unsigned *offsets = surface_clock_offsets();
    for (unsigned n = 0; n < SURFACE_CLOCK_REGISTERS; n++) {
        if (!client->votes[n])
            continue;
        int rc = surface_clock_vote(client, offsets[n], client->votes[n], false);
        if (rc)
            return rc;
    }
    return 0;
}

static inline int surface_clock_put(struct surface_clock_client *client)
{
    if (!client)
        return -EINVAL;
    int rc = surface_clock_clear(client);
    if (rc)
        return rc;
    for (unsigned n = 0; n < SURFACE_CLOCK_REGISTERS; n++)
        for (unsigned bit = 0; bit < 32; bit++) {
            if (!client->lines[n][bit])
                continue;
            int put = clk_put(client->lines[n][bit]);
            if (put)
                return put;
            client->lines[n][bit] = NULL;
        }
    device_t *dev = client->dev;
    memset(client, 0, sizeof(*client));
    client->dev = dev;
    return 0;
}

#endif
