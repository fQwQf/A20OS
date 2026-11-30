#include "security/landlock.h"
#include "security/audit.h"
#include "core/errno.h"
#include "core/string.h"
#include "core/stdio.h"
#include "fs/anonfd.h"
#include "fs/fdtable.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "fs/vfs/path.h"
#include "mm/slab.h"
#include "proc/proc.h"
#include "sys/usercopy.h"

/* Leaf lock: only bounded Rust policy reads/updates. Never hold it across
 * usercopy, VFS, allocation, reference release or task publication. */
static spinlock_t g_landlock_policy_lock = SPINLOCK_INIT;
static vfile_ops_t g_landlock_ops;
extern int a20_landlock_create(uint64_t handled, void **out);
extern bool a20_landlock_get(void *rs);
extern void a20_landlock_put(void *rs);
extern int a20_landlock_add(void *rs, const landlock_vnode_id_t *anchor,
                            uint64_t access);
extern int a20_landlock_restrict(void *rs);
extern void *a20_landlock_layer_new(void *rs);
extern void a20_landlock_layer_link(void *head, void *next);
extern bool a20_landlock_layer_get(void *head);
extern void a20_landlock_layer_put(void *head);
extern int a20_landlock_layer_match_chain(void *head,
                                          const landlock_vnode_id_t *nodes,
                                          uint32_t count, uint64_t needed);
void *a20_landlock_alloc(size_t size) { return kcalloc(1, size); }
void a20_landlock_free(void *ptr) { kfree(ptr); }

typedef struct __attribute__((packed)) { uint64_t allowed_access; int32_t parent_fd; } landlock_attr_path_beneath_t;
static int landlock_ruleset_close(vfile_t *vf)
{
    if (vf && vf->priv) { a20_landlock_put(vf->priv); vf->priv = NULL; }
    return 0;
}
static vfile_ops_t g_landlock_ops = { .close = landlock_ruleset_close };

static int landlock_ruleset_from_fd(int gfd, void **out)
{
    *out = NULL;
    vfile_t *vf = vfs_get_file_ref(gfd);
    if (!vf) return -EBADF;
    void *rs = vf->ops == &g_landlock_ops ? vf->priv : NULL;
    bool got = rs && a20_landlock_get(rs);
    vfs_put_file_ref(gfd, vf);
    if (!got) return -EBADF;
    *out = rs;
    return 0;
}

static landlock_vnode_id_t landlock_anchor_of(const struct vnode *vn)
{
    landlock_vnode_id_t anchor;
    anchor.ino = vn ? vn->ino : 0;
    anchor.generation = vn ? vn->generation : 0;
    anchor.mnt_id = (vn && vn->mnt) ? vn->mnt->mnt_id : 0;
    anchor.reserved = 0;
    return anchor;
}

int landlock_create_ruleset(uint64_t handled_access_fs)
{
    void *rs = NULL;
    int r = a20_landlock_create(handled_access_fs, &rs);
    if (r < 0) return r;
    vfile_t *vf = vfile_alloc();
    if (!vf) { a20_landlock_put(rs); return -ENOMEM; }
    vf->flags = O_RDONLY; vfile_ref_init(vf, 1); vf->ops = &g_landlock_ops; vf->priv = rs;
    return anonfd_install_vfile(vf, O_CLOEXEC);
}

int landlock_add_rule(int ruleset_fd, int rule_type, const void *attr_user, unsigned flags)
{
    if (flags || rule_type != LANDLOCK_RULE_PATH_BENEATH) return -EINVAL;
    if (!attr_user) return -EFAULT;
    int64_t gfd = fdtable_get_current(ruleset_fd);
    if (gfd < 0) return -EBADF;
    void *rs; int r = landlock_ruleset_from_fd((int)gfd, &rs); if (r < 0) return r;
    landlock_attr_path_beneath_t attr;
    if (copy_from_user(&attr, attr_user, sizeof(attr)) < 0) { r=-EFAULT; goto out; }
    char full[MAX_PATH_LEN];
    if (attr.parent_fd == AT_FDCWD) {
        task_t *t=proc_current(); const char *cwd=t && t->fs.cwd[0]?t->fs.cwd:"/";
        strncpy(full,cwd,sizeof(full)-1); full[sizeof(full)-1]='\0';
    } else if (vfs_dirfd_path(attr.parent_fd,full,sizeof(full)) < 0) { r=-EBADF; goto out; }
    char canonical[MAX_PATH_LEN];
    task_t *cur = proc_current();
    const char *root = cur && cur->fs.root_path[0] ? cur->fs.root_path : "/";
    int error = 0;
    struct vnode *vn = vnode_lookup_path_openat2(full, root, root, 0,
                                                 canonical, sizeof(canonical), &error);
    if (!vn) { r = error ? error : -ENOENT; goto out; }
    if (vn->type != VFS_FT_DIR) { vnode_put(vn); r=-ENOTDIR; goto out; }
    landlock_vnode_id_t anchor = landlock_anchor_of(vn);
    vnode_put(vn);
    spin_lock(&g_landlock_policy_lock);
    r = a20_landlock_add(rs, &anchor, attr.allowed_access);
    spin_unlock(&g_landlock_policy_lock);
out:
    a20_landlock_put(rs); return r;
}

int landlock_restrict_self(int ruleset_fd, unsigned flags)
{
    if (flags) return -EINVAL;
    int64_t gfd=fdtable_get_current(ruleset_fd); if (gfd<0) return -EBADF;
    void *rs; int r=landlock_ruleset_from_fd((int)gfd,&rs); if (r<0) return r;
    task_t *t=proc_current();
    if (!t) { a20_landlock_put(rs); return -EINVAL; }
    if (!t->policy.no_new_privs && !proc_has_cap(t, CAP_SYS_ADMIN)) {
        a20_landlock_put(rs);
        return -EACCES;
    }
    /* Stack another layer; landlock_restrict_self(2) is cumulative in Linux.
     * Allocate the node before taking the policy lock and hand the ruleset
     * reference to it. */
    void *layer = a20_landlock_layer_new(rs);
    if (!layer) { a20_landlock_put(rs); return -ENOMEM; }
    spin_lock(&g_landlock_policy_lock);
    r = a20_landlock_restrict(rs);
    if (r == 0) {
        void *old = __atomic_load_n(&t->landlock_rulesets, __ATOMIC_ACQUIRE);
        a20_landlock_layer_link(layer, old);
        __atomic_store_n(&t->landlock_rulesets, layer, __ATOMIC_RELEASE);
    }
    spin_unlock(&g_landlock_policy_lock);
    if (r < 0) { a20_landlock_layer_put(layer); return r; }
    return 0;
}
int landlock_install_task_rules(struct task_t *t, uint64_t handled,
                                const landlock_spawn_rule_t *rules,
                                uint32_t count)
{
    if (!t || !handled || (handled & ~LANDLOCK_ACCESS_FS_ALL) != 0)
        return -EINVAL;
    if (!rules || !count || count > LANDLOCK_SPAWN_MAX_RULES)
        return -EINVAL;

    void *rs = NULL;
    int r = a20_landlock_create(handled, &rs);
    if (r < 0)
        return r;

    task_t *cur = proc_current();
    (void)cur;
    /* Resolve admin-supplied paths in the child's root, the view the
     * restricted program will actually use.  Using the supervisor's root made
     * a chrooted session's "/tmp" mismatch a rule spelled "/tmp". */
    const char *root = t->fs.root_path[0] ? t->fs.root_path : "/";
    uint32_t added = 0;
    for (uint32_t i = 0; i < count; i++) {
        const landlock_spawn_rule_t *rule = &rules[i];
        if (!rule->path[0] || rule->path[0] != '/' ||
            (rule->access & ~handled) != 0) {
            r = -EINVAL;
            break;
        }
        char canonical[LANDLOCK_RULE_MAX_PREFIX];
        canonical[0] = '\0';
        int error = 0;
        /* The enforcement path is the global VFS path ("/extra/tmp"), while
         * the manifest/session rule is spelled in the session root ("/tmp").
         * Resolve the concatenated global spelling so both sides compare the
         * same string. */
        char full[LANDLOCK_RULE_MAX_PREFIX * 2];
        if (root[0] == '/' && root[1] == '\0')
            snprintf(full, sizeof(full), "%s", rule->path);
        else
            snprintf(full, sizeof(full), "%s%s", root, rule->path);
        struct vnode *vn = vnode_lookup_path_openat2(
            full, "/", "/", 0, canonical, sizeof(canonical), &error);
        if (!vn) {
            if (error == -ENOENT)
                continue;
            r = error ? error : -ENOENT;
            break;
        }
        if (vn->type != VFS_FT_DIR) {
            vnode_put(vn);
            r = -ENOTDIR;
            break;
        }
        landlock_vnode_id_t anchor = landlock_anchor_of(vn);
        vnode_put(vn);
        spin_lock(&g_landlock_policy_lock);
        r = a20_landlock_add(rs, &anchor, rule->access);
        spin_unlock(&g_landlock_policy_lock);
        if (r < 0)
            break;
        added++;
    }
    if (r == 0 && added == 0)
        r = -ENOENT;
    if (r == 0) {
        void *layer = a20_landlock_layer_new(rs);
        if (!layer) {
            a20_landlock_put(rs);
            return -ENOMEM;
        }
        /* layer_new transfers ownership of rs even if the restrict below
         * fails; never drop rs again on this path. */
        spin_lock(&g_landlock_policy_lock);
        r = a20_landlock_restrict(rs);
        if (r == 0) {
            void *old = __atomic_load_n(&t->landlock_rulesets,
                                        __ATOMIC_ACQUIRE);
            a20_landlock_layer_link(layer, old);
            __atomic_store_n(&t->landlock_rulesets, layer,
                             __ATOMIC_RELEASE);
        }
        spin_unlock(&g_landlock_policy_lock);
        if (r < 0)
            a20_landlock_layer_put(layer);
        return r;
    }
    a20_landlock_put(rs);
    return r;
}

void landlock_inherit_task(struct task_t *child, const struct task_t *parent)
{
    /* Task construction pins the live parent and runs before publication.
     * Only that parent installs its policy; teardown cannot race this pin.
     * Pinning the head keeps every stacked layer alive transitively. */
    void *chain = parent ? __atomic_load_n(&parent->landlock_rulesets, __ATOMIC_ACQUIRE) : NULL;
    child->landlock_rulesets = a20_landlock_layer_get(chain) ? chain : NULL;
}

static bool landlock_task_has_policy(void)
{
    task_t *t = proc_current();
    return t && __atomic_load_n(&t->landlock_rulesets, __ATOMIC_ACQUIRE);
}

/* Resolve the directory that names @path's final component.  Used for files:
 * a hardlink opened through an uncovered directory must be judged by that
 * directory's chain, not by whichever parent the file vnode remembers. */
static struct vnode *landlock_lookup_parent(const char *path)
{
    task_t *cur = proc_current();
    const char *cwd = cur && cur->fs.cwd[0] ? cur->fs.cwd : "/";
    const char *root = cur && cur->fs.root_path[0] ? cur->fs.root_path : "/";
    if (!path || !*path)
        return NULL;
    char absolute[MAX_PATH_LEN];
    if (vfs_path_join(cwd, path, absolute, sizeof(absolute)) < 0)
        return NULL;
    if (vfs_path_normalize_absolute_with_root(absolute, root) < 0)
        return NULL;
    char parent_path[MAX_PATH_LEN];
    char name[MAX_NAME_LEN];
    if (vfs_path_split_parent_name(absolute, parent_path, sizeof(parent_path),
                                   name, sizeof(name)) < 0)
        return NULL;
    char canonical[MAX_PATH_LEN];
    int error = 0;
    return vnode_lookup_path_openat2(parent_path, root, root, 0,
                                     canonical, sizeof(canonical), &error);
}

/* Walk @start and its ancestors level by level, crossing mount roots through
 * the mountpoint vnode in the parent mount.  The chain supplied to Rust is
 * leaf-first; matching unions anchors within one layer and intersects layers. */
static int landlock_check_from(struct vnode *start, const char *path,
                               uint64_t needed_access)
{
    if (!start || !needed_access)
        return 0;
    task_t *t = proc_current();
    void *chain = t ? __atomic_load_n(&t->landlock_rulesets,
                                      __ATOMIC_ACQUIRE) : NULL;
    if (!chain)
        return 0;

    landlock_vnode_id_t nodes[LANDLOCK_MAX_ANCESTORS];
    uint32_t n = 0;
    bool overflow = false;
    struct vnode *cur = start;
    vnode_get(cur);
    for (uint32_t steps = 0; cur && steps < LANDLOCK_MAX_ANCESTORS * 4;
         steps++) {
        landlock_vnode_id_t id = landlock_anchor_of(cur);
        if (n < LANDLOCK_MAX_ANCESTORS)
            nodes[n++] = id;
        else
            overflow = true;

        struct vnode *next = cur->parent;
        if (!next || next == cur) {
            mount_t *mnt = cur->mnt;
            next = (mnt && mnt->mnt_parent && mnt->mnt_mp &&
                    mnt->mnt_mp != cur) ? mnt->mnt_mp : NULL;
        }
        if (!next) {
            /* An over-deep chain keeps the closest anchors and the namespace
             * root; any anchor in the omitted middle fails closed. */
            if (overflow)
                nodes[LANDLOCK_MAX_ANCESTORS - 1] = id;
            vnode_put(cur);
            cur = NULL;
            break;
        }
        vnode_get(next);
        vnode_put(cur);
        cur = next;
    }
    if (cur) {
        /* Parent/mount cycle or pathological depth: deny rather than loop. */
        vnode_put(cur);
        sec_audit_log_path(SEC_AUDIT_LANDLOCK_DENY, -EACCES, path,
                           needed_access);
        return -EACCES;
    }

    spin_lock(&g_landlock_policy_lock);
    int r = a20_landlock_layer_match_chain(chain, nodes, n, needed_access);
    spin_unlock(&g_landlock_policy_lock);
    if (r < 0)
        sec_audit_log_path(SEC_AUDIT_LANDLOCK_DENY, r, path, needed_access);
    return r;
}

int landlock_check_object(const char *path, const struct vnode *vn,
                          uint64_t needed_access)
{
    if (!needed_access || !landlock_task_has_policy())
        return 0;
    if (!vn)
        return -EACCES;
    if (vn->type == VFS_FT_DIR)
        return landlock_check_from((struct vnode *)vn, path, needed_access);

    struct vnode *parent = landlock_lookup_parent(path);
    if (parent) {
        int r = landlock_check_from(parent, path, needed_access);
        vnode_put(parent);
        return r;
    }
    /* The target resolved but its named parent did not: fail closed rather
     * than fall back to a vnode parent that may be a different hardlink. */
    return -EACCES;
}

int landlock_check_parent(const char *path, const struct vnode *parent,
                          uint64_t needed_access)
{
    if (!needed_access || !landlock_task_has_policy())
        return 0;
    if (!parent || parent->type != VFS_FT_DIR)
        return -EACCES;
    return landlock_check_from((struct vnode *)parent, path, needed_access);
}
void landlock_release_task(struct task_t *t)
{
    if (t)
        a20_landlock_layer_put(__atomic_exchange_n(&t->landlock_rulesets, NULL, __ATOMIC_ACQ_REL));
}
