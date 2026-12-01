/* SPDX-License-Identifier: Apache-2.0
 *
 * Boot-time user-driver MMIO policy table.  The table is append-only and is
 * populated by board configuration and a20.driver.window= bootargs.  A
 * linked list replaces the former fixed 32-entry array; each window costs a
 * small node, so a board may describe every user-owned slot it has.
 */
#include "drivers/udriver/udriver_policy.h"
#include "core/bootargs.h"
#include "core/errno.h"
#include "core/lock.h"
#include "core/sync.h"
#include "core/string.h"
#include "mm/slab.h"

struct udriver_policy_node {
    struct udriver_policy_node *next;
    struct udriver_policy_window window;
};

static struct udriver_policy_node *g_policy_head;
static struct udriver_policy_node *g_policy_tail;
static unsigned g_policy_count;
static int g_policy_ready;
static mutex_t g_policy_lock = MUTEX_INIT;

static int udriver_policy_hex(const char **text, uint64_t *value)
{
    const char *p = *text;
    uint64_t result = 0;
    int digits = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
        p += 2;
    while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') ||
           (*p >= 'A' && *p <= 'F')) {
        uint64_t digit = (uint64_t)(*p <= '9' ? *p - '0' :
                         (*p <= 'F' ? *p - 'A' + 10 : *p - 'a' + 10));
        if (result > (~(uint64_t)0 - digit) / 16U)
            return -1;
        result = result * 16U + digit;
        p++;
        digits++;
    }
    if (!digits)
        return -1;
    *value = result;
    *text = p;
    return 0;
}

/* Called with g_policy_lock held.  Failure to allocate one bootarg window
 * drops that window; the board's explicit additions still run. */
static void udriver_policy_parse_locked(void)
{
    if (g_policy_ready)
        return;
    g_policy_ready = 1;
    const char prefix[] = "a20.driver.window=";
    const char *p = bootargs_get();
    while (p && *p) {
        while (*p == ' ' || *p == '\t')
            p++;
        const char *end = p;
        while (*end && *end != ' ' && *end != '\t')
            end++;
        if ((size_t)(end - p) > sizeof(prefix) - 1 &&
            strncmp(p, prefix, sizeof(prefix) - 1) == 0) {
            const char *q = p + sizeof(prefix) - 1;
            uint64_t base, size;
            if (udriver_policy_hex(&q, &base) == 0 && *q == ',') {
                q++;
                if (udriver_policy_hex(&q, &size) == 0 && *q == ',' &&
                    base + size >= base && size) {
                    q++;
                    struct udriver_policy_window window = {
                        .base = base,
                        .size = size,
                        .user_owned = strncmp(q, "user", 4) == 0,
                    };
                    while (q < end && *q != ',')
                        q++;
                    if (q < end && strncmp(q + 1, "probe", 5) == 0)
                        window.probe_virtio = 1;
                    struct udriver_policy_node *node = kmalloc(sizeof(*node));
                    if (node) {
                        node->next = NULL;
                        node->window = window;
                        if (g_policy_tail)
                            g_policy_tail->next = node;
                        else
                            g_policy_head = node;
                        g_policy_tail = node;
                        g_policy_count++;
                    }
                }
            }
        }
        p = end;
    }
}

int udriver_policy_add_window(uint64_t base, uint64_t size,
                              uint8_t user_owned, uint8_t probe_virtio)
{
    if (!size || base + size < base)
        return -1;
    struct udriver_policy_node *node = kmalloc(sizeof(*node));
    if (!node)
        return -1;
    node->next = NULL;
    node->window = (struct udriver_policy_window){
        .base = base,
        .size = size,
        .user_owned = user_owned ? 1 : 0,
        .probe_virtio = probe_virtio ? 1 : 0,
    };

    mutex_lock(&g_policy_lock);
    udriver_policy_parse_locked();
    if (g_policy_tail)
        g_policy_tail->next = node;
    else
        g_policy_head = node;
    g_policy_tail = node;
    g_policy_count++;
    mutex_unlock(&g_policy_lock);
    return 0;
}

int udriver_policy_find(uint64_t phys, uint64_t size,
                        struct udriver_policy_window *out)
{
    if (!out)
        return 0;
    mutex_lock(&g_policy_lock);
    udriver_policy_parse_locked();
    int found = 0;
    for (struct udriver_policy_node *node = g_policy_head; node;
         node = node->next) {
        const struct udriver_policy_window *window = &node->window;
        if (phys >= window->base && size <= window->size &&
            phys - window->base <= window->size - size) {
            *out = *window;
            found = 1;
            break;
        }
    }
    mutex_unlock(&g_policy_lock);
    return found;
}

int udriver_policy_snapshot(struct udriver_policy_window **out)
{
    if (!out)
        return -EINVAL;
    *out = NULL;
    mutex_lock(&g_policy_lock);
    udriver_policy_parse_locked();
    unsigned count = g_policy_count;
    struct udriver_policy_window *copy = NULL;
    if (count) {
        copy = kmalloc((size_t)count * sizeof(*copy));
        if (!copy) {
            mutex_unlock(&g_policy_lock);
            return -ENOMEM;
        }
        unsigned index = 0;
        for (struct udriver_policy_node *node = g_policy_head;
             node && index < count; node = node->next)
            copy[index++] = node->window;
    }
    mutex_unlock(&g_policy_lock);
    *out = copy;
    return (int)count;
}
