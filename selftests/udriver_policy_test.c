/* Host test for the append-only user-driver policy table.
 *
 * The former fixed 32-entry array is replaced by a linked list; this test
 * adds well over 32 windows (plus bootarg windows) and verifies exact lookup,
 * flag preservation, containment matching, and snapshot contents.
 */
#include <assert.h>
#include <stdlib.h>

#include "../kernel/drivers/udriver/udriver_policy.c"

static const char *test_bootargs =
    "quiet a20.driver.window=0x100000,0x1000,user,probe "
    "a20.driver.window=0x200000,0x2000,kernel";

const char *bootargs_get(void) { return test_bootargs; }
void *kmalloc(size_t size) { return malloc(size); }
void kfree(void *ptr) { free(ptr); }
void mutex_lock(mutex_t *lock) { (void)lock; }
void mutex_unlock(mutex_t *lock) { (void)lock; }

int main(void)
{
    struct udriver_policy_window window;
    assert(udriver_policy_find(0x100000, 0x1000, &window));
    assert(window.base == 0x100000 && window.size == 0x1000 &&
           window.user_owned && window.probe_virtio);
    assert(udriver_policy_find(0x100400, 0x800, &window));
    assert(window.base == 0x100000);
    assert(udriver_policy_find(0x200000, 0x2000, &window));
    assert(window.base == 0x200000 && !window.user_owned &&
           !window.probe_virtio);
    assert(!udriver_policy_find(0x300000, 1, &window));
    assert(!udriver_policy_find(0x100000, 0x1001, &window));

    for (unsigned i = 0; i < 100; i++) {
        uint64_t base = 0x10000000ULL + (uint64_t)i * 0x1000ULL;
        assert(!udriver_policy_add_window(base, 0x1000,
                                          (uint8_t)(i & 1U),
                                          (uint8_t)((i >> 1) & 1U)));
    }
    for (unsigned i = 0; i < 100; i++) {
        uint64_t base = 0x10000000ULL + (uint64_t)i * 0x1000ULL;
        assert(udriver_policy_find(base, 0x1000, &window));
        assert(window.base == base && window.size == 0x1000);
        assert(window.user_owned == (uint8_t)(i & 1U));
        assert(window.probe_virtio == (uint8_t)((i >> 1) & 1U));
    }

    struct udriver_policy_window *snapshot = NULL;
    int count = udriver_policy_snapshot(&snapshot);
    assert(count == 102 && snapshot);
    assert(snapshot[0].base == 0x100000 && snapshot[0].user_owned &&
           snapshot[0].probe_virtio);
    assert(snapshot[1].base == 0x200000 && !snapshot[1].user_owned);
    assert(snapshot[2].base == 0x10000000ULL && !snapshot[2].user_owned);
    assert(snapshot[101].base == 0x10000000ULL + 99ULL * 0x1000ULL);
    kfree(snapshot);

    printf("UDRIVER_POLICY_TEST: PASS\n");
    return 0;
}
