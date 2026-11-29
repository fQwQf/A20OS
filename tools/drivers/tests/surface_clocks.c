/* Generic clk-core + Surface GCC provider; host MMIO only. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONFIG_SHARED_MMIO_OWNER 1
#include "../../../kernel/drivers/clk/clk_core.c"
#include "../../../kernel/drivers/platform/surface-laptop-7/surface_clocks.c"

bus_type_t platform_bus;
static uint32_t words[16], pll[8];
static struct clock_state state;
static atomic_uint dependencies;
static void *drop;

static void mutex_host_init(mutex_t *m) { memset(m, 0, sizeof(*m)); }
void mutex_init(mutex_t *m) { mutex_host_init(m); }
void mutex_lock(mutex_t *m) { (void)m; }
void mutex_unlock(mutex_t *m) { (void)m; }

uint64_t shared_mmio_read(unsigned owner, const volatile void *p, unsigned width)
{
    assert(owner == 1 && width == 4);
    return *(volatile const uint32_t *)p;
}

void shared_mmio_write(unsigned owner, volatile void *p, unsigned width,
                       uint64_t value)
{
    assert(owner == 1 && width == 4);
    if (p != drop)
        *(volatile uint32_t *)p = (uint32_t)value;
}

void *kcalloc(size_t n, size_t size)
{
    void *p = calloc(n, size);
    assert(p);
    return p;
}

void kfree(void *p) { free(p); }

int device_add_dependency(device_t *consumer, device_t *provider)
{
    assert(consumer && provider == &surface_clocks.dev);
    dependencies++;
    return 0;
}

/* Probe/resource paths are linked by the driver descriptor but not executed by
 * this fixture. */
int device_probe_use_remove(device_t *dev) { (void)dev; return -EINVAL; }
int device_add_resource_action(device_t *dev, void (*release)(void *),
                               void *context)
{
    (void)dev; (void)release; (void)context;
    return -EINVAL;
}
resource_t *device_get_resource(device_t *dev, enum resource_type type,
                                int index)
{
    (void)dev; (void)type; (void)index;
    return NULL;
}
void *device_map_resource(device_t *dev, const resource_t *res)
{
    (void)dev; (void)res;
    return NULL;
}

static void setup(void)
{
    memset(&state, 0, sizeof(state));
    memset(words, 0, sizeof(words));
    memset(pll, 0, sizeof(pll));
    state.base[0] = (void *)words;
    state.bytes[0] = sizeof(words);
    state.base[1] = (void *)pll;
    state.bytes[1] = sizeof(pll);
    state.base[2] = state.base[3] = state.base[4] = (void *)words;
    state.bytes[2] = state.bytes[3] = state.bytes[4] = sizeof(words);
    mutex_host_init(&state.lock);
    drop = NULL;
    dependencies = 0;
}

int main(void)
{
    setup();
    assert(!clk_provider_register(&surface_clocks.dev, SURFACE_CLK_PROVIDER,
                                  &clock_operations, &state));
    device_t keyboard = {0}, wifi = {0};
    struct clk *k = NULL, *w = NULL;
    uint32_t line = SURFACE_CLK_GATE_LINE(0x30, 0);
    assert(!clk_get(&keyboard, SURFACE_CLK_PROVIDER, line, &k));
    assert(!clk_get(&wifi, SURFACE_CLK_PROVIDER, line, &w));
    assert(__atomic_load_n(&dependencies, __ATOMIC_RELAXED) == 2);
    assert(!clk_enable(k) && !clk_enable(w));
    assert(state.users[5][0] == 2 && (words[12] & 1U));
    assert(!clk_disable(k) && state.users[5][0] == 1 && (words[12] & 1U));
    assert(!clk_disable(w) && state.users[5][0] == 0 && !(words[12] & 1U));
    assert(!clk_put(k) && !clk_put(w));

    /* Multiple lines in one vote word: dropping one consumer must not clear a
     * clock or firmware-owned bit that another still owns. */
    words[4] = 1U << 19;
    k = w = NULL;
    assert(!clk_get(&keyboard, SURFACE_CLK_PROVIDER,
                    SURFACE_CLK_GATE_LINE(0x10, 1), &k));
    assert(!clk_get(&wifi, SURFACE_CLK_PROVIDER,
                    SURFACE_CLK_GATE_LINE(0x10, 27), &w));
    assert(!clk_enable(k) && !clk_enable(w));
    assert((words[4] & ((1U << 1) | (1U << 27))) ==
           ((1U << 1) | (1U << 27)));
    assert(!clk_disable(k) && (words[4] & (1U << 27)));
    assert(!clk_put(k));
    assert(!clk_disable(w) && !(words[4] & (1U << 27)) &&
           (words[4] & (1U << 19)));
    assert(!clk_put(w));

    /* A firmware-owned bit survives the last vote. */
    setup();
    state.initial[5] = words[12] = 1;
    w = NULL;
    assert(!clk_get(&wifi, SURFACE_CLK_PROVIDER, line, &w));
    assert(!clk_enable(w) && !clk_disable(w) && (words[12] & 1U));
    assert(!clk_put(w));

    /* A rejected write keeps the vote and the handle enabled for cleanup. */
    setup();
    w = NULL;
    assert(!clk_get(&wifi, SURFACE_CLK_PROVIDER, line, &w));
    drop = &words[12];
    assert(clk_enable(w) == -EIO);
    assert(state.users[5][0] == 1);
    assert(clk_put(w) == -EBUSY);
    drop = NULL;
    assert(!clk_disable(w) && !words[12] && !clk_put(w));

    /* PLL observation uses the same provider, with invalid lines rejected. */
    setup();
    pll[0] = 1U << 31;
    w = NULL;
    assert(!clk_get(&wifi, SURFACE_CLK_PROVIDER,
                    SURFACE_CLK_PLL_LINE(0), &w));
    uint32_t value = 0;
    assert(!clk_read(w, &value) && value == (1U << 31));
    assert(!clk_put(w));
    assert(!clk_get(&wifi, SURFACE_CLK_PROVIDER, 0xffffffffU, &w));
    assert(clk_read(w, &value) == -EINVAL);
    assert(!clk_put(w));

    assert(!clk_provider_unregister(SURFACE_CLK_PROVIDER));
    puts("PASS: generic clk handles share GCC votes, preserve firmware bits, "
         "retain failed writes, and read GPLL0 without private Surface symbols");
    return 0;
}
