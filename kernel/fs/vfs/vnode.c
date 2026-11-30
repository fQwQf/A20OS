#include "fs/vfs.h"
#include "core/stdio.h"
#include "fs/xattr.h"
#include "ipc/ipc.h"

static size_t g_vnode_live;
static uint64_t g_vnode_generation;

void vnode_ref_init(vnode_t *vn, int refs)
{
    if (!vn)
        return;
    vn->generation = __atomic_add_fetch(&g_vnode_generation, 1,
                                        __ATOMIC_RELAXED);
    vn->cache_pages = NULL;
    vn->cache_dirty_pages = NULL;
    vn->cache_dirty_tail = NULL;
    vn->cache_dirty_root = NULL;
#ifndef CONFIG_NOMMU
    vn->file_resize_seq = 0;
    vn->has_file_mappings = false;
#endif
    mutex_init(&vn->write_lock);
    refcount_set(&vn->ref_count, refs);
    if (refs > 0)
        __atomic_fetch_add(&g_vnode_live, 1, __ATOMIC_RELAXED);
}

size_t vnode_live_count(void)
{
    return __atomic_load_n(&g_vnode_live, __ATOMIC_RELAXED);
}

void vnode_get(vnode_t *vn)
{
    if (!vn)
        return;
    refcount_inc(&vn->ref_count);
}

int vnode_get_unless_zero(vnode_t *vn)
{
    return vn && refcount_inc_not_zero(&vn->ref_count);
}

int vnode_ref_read(vnode_t *vn)
{
    if (!vn)
        return 0;
    return refcount_read(&vn->ref_count);
}

void vnode_put(vnode_t *vn)
{
    if (!vn)
        return;
    if (vnode_ref_read(vn) <= 0) {
        printf("[VFS BUG] vnode_put on freed vnode %p ino=%lu\n",
               (void *)vn, vn->ino);
        return;
    }
    if (refcount_dec_and_test(&vn->ref_count)) {
        __atomic_fetch_sub(&g_vnode_live, 1, __ATOMIC_RELAXED);
        /* Remove filesystem watches keyed on this vnode before it is freed
         * (docs/zh/native-abi/09-native-abi-deepening.md §6). */
        a20_eventq_on_object_destroy(vn, A20_OBJ_DIRECTORY);
        xattr_cleanup_vnode(vn);
        if (vn->ops && vn->ops->release)
            vn->ops->release(vn);
    }
}
