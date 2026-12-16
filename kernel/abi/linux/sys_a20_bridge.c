/*
 * A20OS Linux ABI — channel bridge.
 *
 * Exposes the kernel's unified channel IPC (the same a20_channel_ep_t
 * objects the Native ABI references through its handle table) to Linux ABI
 * programs through file descriptors.  This is the "one mechanism, two thin
 * wrappers" boundary: a Linux program can create a channel pair or open the
 * well-known service-registry client endpoint and use plain read()/write()
 * on it, so the native service layer (registry, svcman, ...) is consumable
 * from both ABIs.
 */
#include "syscall_impl.h"
#include "core/errno.h"
#include "core/fcntl.h"
#include "core/lock.h"
#include "core/string.h"
#include "fs/fdtable.h"
#include "security/envelope.h"
#include "security/envelope_acquire_race_test.h"
#include "security/audit.h"
#include "ipc/ipc.h"
#include "ipc/channel_fd.h"
#include "proc/checkpoint.h"
#include "proc/proc.h"
#include "mm/slab.h"
#include "hyp/hyp.h"
#include "hyp/hyp_vcpu.h"
#include "hyp/hyp_bridge.h"
#include "drivers/core/driver_core.h"
#include "abi/native/types.h"

/* a20_channel_fd_install() returns a task-local fd.  Resolve its global fd
 * before exposing it to userspace so the bridge follows the same acquisition
 * contract as the other Linux fd-creation paths. */
static int mediate_channel_fd(int fd)
{
    int64_t gfd = fdtable_get_current(fd);
    if (gfd < 0) {
        fdtable_close_current(fd);
        return (int)gfd;
    }
    env_kind_register((int)gfd, A20_OBJ_CHANNEL_ENDPOINT);
    if (!env_active(proc_current()))
        return 0;

    uint64_t rights = A20_RIGHT_READ | A20_RIGHT_WRITE | A20_RIGHT_STAT;
    int r = env_mediate_acquire((uint8_t)A20_OBJ_CHANNEL_ENDPOINT, rights,
                                (int)gfd);
    if (r)
        fdtable_close_current(fd);
    return r;
}

/*
 * SYS_a20_channel_pair(int fds[2]) — create a channel pair and return both
 * endpoints as file descriptors (socketpair-style).  Messages written on one
 * end are received whole on the other (SOCK_SEQPACKET semantics).
 */
int64_t sys_a20_channel_pair(const linux_syscall_args_t *args)
{
    int *fds = (int *)(uintptr_t)args->arg[0];
    if (!fds)
        return -EFAULT;

    a20_channel_ep_t *ep0 = a20_channel_create(0, NULL);
    if (!ep0)
        return -ENOMEM;
    a20_channel_ep_t *ep1 = ep0->peer;

    int a = a20_channel_fd_install(ep0, O_RDWR);
    if (a < 0) {
        a20_channel_ep_release(ep1);
        return a;
    }
    int mr = mediate_channel_fd(a);
    if (mr) {
        a20_channel_ep_release(ep1);
        return mr;
    }
    int b = a20_channel_fd_install(ep1, O_RDWR);
    if (b < 0) {
        fdtable_close_current(a);
        return b;
    }
    mr = mediate_channel_fd(b);
    if (mr) {
        fdtable_close_current(a);
        return mr;
    }

    int out[2] = { a, b };
    if (copy_to_user(fds, out, sizeof(out)) < 0) {
        fdtable_close_current(a);
        fdtable_close_current(b);
        return -EFAULT;
    }
    return 0;
}

/*
 * SYS_a20_driver_activate(const char *name) — activate a package that is
 * already present in the runtime or distro DriverStore.  drvctl uses this
 * after install/rename so kernel modules bind and user services spawn in the
 * same boot, instead of waiting for the next driver_manager_init().
 */
#ifdef CONFIG_DRIVER_DEPLOYMENT_GENERIC
int64_t sys_a20_driver_activate(const linux_syscall_args_t *args)
{
    task_t *t = proc_current();
    if (!t)
        return -ESRCH;
    if (!proc_has_cap(t, CAP_SYS_MODULE))
        return -EPERM;
    const char *uname = (const char *)(uintptr_t)args->arg[0];
    if (!uname)
        return -EFAULT;
    char name[64];
    if (user_strncpy(name, uname, sizeof(name)) < 0)
        return -EFAULT;
    int ret = driver_manager_activate_package(name);
    return ret < 0 ? ret : 0;
}
#else
int64_t sys_a20_driver_activate(const linux_syscall_args_t *args)
{
    (void)args;
    /* Embedded deployment links the store scan out of the image. */
    return -EOPNOTSUPP;
}
#endif

/*
 * SYS_a20_registry_client(void) — return the well-known service-registry
 * client endpoint (the same one installed in every Native task's start_info)
 * as a file descriptor.  A Linux program uses read()/write() on it to issue
 * registry RPCs to the supervisor (svcman).
 */
int64_t sys_a20_registry_client_fd(const linux_syscall_args_t *args)
{
    (void)args;
#if defined(CONFIG_ABI_NATIVE) || defined(CONFIG_ABI_BOTH)
    extern a20_channel_ep_t *a20_registry_client_ep(void);
    a20_channel_ep_t *ep = a20_registry_client_ep();
    if (!ep)
        return -EOPNOTSUPP;
    a20_object_ref(ep, A20_OBJ_CHANNEL_ENDPOINT);
    int fd = a20_channel_fd_install(ep, O_RDWR);
    if (fd < 0)
        return fd;
    int mr = mediate_channel_fd(fd);
    return mr ? mr : fd;
#else
    /* Native ABI support is not built into this kernel image. */
    return -EOPNOTSUPP;
#endif
}

/*
 * SYS_a20_envelope_create(policy) — create an envelope from a policy struct
 * and return its id (for a20_envelope_enter / revoke / stats).
 */
int64_t sys_a20_envelope_create(const linux_syscall_args_t *args)
{
    extern int64_t env_create(const a20_env_policy_t *policy, uint32_t flags);
    return env_create((const a20_env_policy_t *)(uintptr_t)args->arg[0],
                      (uint32_t)args->arg[1]);
}

/*
 * SYS_a20_envelope_enter(env_id) — attach the CALLING process to an
 * envelope.  Intended to run in a forked child before execve: the trusted
 * supervisor creates the envelope and forks; untrusted code only ever runs
 * after enter().  Monotone: a second enter fails.
 */
int64_t sys_a20_envelope_enter(const linux_syscall_args_t *args)
{
    extern int env_enter(int64_t env_id);
    return env_enter((int64_t)args->arg[0]);
}

/*
 * SYS_a20_envelope_revoke(env_id) — active revocation: mark expired and,
 * with KILL_ON_EXPIRE, kill attached tasks.  Owner or root only.
 */
int64_t sys_a20_envelope_revoke(const linux_syscall_args_t *args)
{
    extern int env_revoke(int64_t env_id);
    return env_revoke((int64_t)args->arg[0]);
}

/*
 * SYS_a20_envelope_stats(env_id, out) — read mediation counters.
 */
int64_t sys_a20_envelope_stats(const linux_syscall_args_t *args)
{
    extern int env_stats(int64_t env_id, a20_env_stats_t *out);
    return env_stats((int64_t)args->arg[0],
                     (a20_env_stats_t *)(uintptr_t)args->arg[1]);
}

/*
 * SYS_a20_envelope_audit(out) -- E8 runtime invariant audit: re-verifies
 * TypeAllowed / RightsSubCap / budget bounds / attachment consistency
 * across every live envelope (docs/zh/research/08 §2.4).
 */
int64_t sys_a20_envelope_audit(const linux_syscall_args_t *args)
{
    extern int64_t env_audit(struct a20_env_audit *out);
    return env_audit((struct a20_env_audit *)(uintptr_t)args->arg[0]);
}

/* Linux-ABI view of the security audit ring.  The Native ABI serves the same
 * queue through a20_security_audit_read; this extension exists so ordinary
 * Linux programs (and the in-guest audit probe) can consume it with syscall().
 * Requires CAP_AUDIT_READ (or CAP_SYS_ADMIN); bounded and non-blocking. */
int64_t sys_a20_audit_read(const linux_syscall_args_t *args)
{
    void *uargs = (void *)(uintptr_t)args->arg[0];
    if (!uargs)
        return -EFAULT;
    a20_audit_read_args_t kargs;
    if (copy_from_user(&kargs, uargs, sizeof(kargs)) < 0)
        return -EFAULT;
    _Static_assert(sizeof(a20_audit_event_t) == sizeof(sec_audit_event_t),
                   "audit event ABI drift");
    if (kargs.size < sizeof(kargs) || kargs.version != 1 ||
        kargs.flags != 0 || kargs.max_events == 0 ||
        kargs.max_events > 64 || kargs.events == 0)
        return -EINVAL;
    task_t *cur = proc_current();
    if (!sec_audit_read_allowed(cur))
        return -EACCES;

    size_t bytes = (size_t)kargs.max_events * sizeof(sec_audit_event_t);
    sec_audit_event_t *events = kmalloc(bytes);
    if (!events)
        return -ENOMEM;
    uint32_t lost = 0;
    uint32_t count = sec_audit_snapshot(events, kargs.max_events,
                                        kargs.after_seq, &lost);
    if (count &&
        copy_to_user((void *)(uintptr_t)kargs.events, events,
                     (size_t)count * sizeof(sec_audit_event_t)) < 0) {
        kfree(events);
        return -EFAULT;
    }
    kfree(events);
    kargs.count = count;
    kargs.lost = lost;
    if (copy_to_user(uargs, &kargs, sizeof(kargs)) < 0)
        return -EFAULT;
    return 0;
}

/* Test-only deterministic injection at the descriptor-install/mediation
 * boundary.  Neither implementation nor dispatch entry exists in production. */
#ifdef CONFIG_ENVELOPE_ACQUIRE_RACE_TEST
int64_t sys_a20_envelope_acquire_race_test(const linux_syscall_args_t *args)
{
    int command = (int)args->arg[0];
    if (command == A20_ENVELOPE_RACE_CMD_ARM)
        return a20_envelope_race_test_arm((int)args->arg[1],
                                          (int)args->arg[2]);
    if (command == A20_ENVELOPE_RACE_CMD_CANCEL) {
        a20_envelope_race_test_cancel_task(proc_current());
        return 0;
    }
    if (command == A20_ENVELOPE_RACE_CMD_RESULT) {
        a20_envelope_race_test_result_t result;
        int rc = a20_envelope_race_test_result(&result);
        if (rc < 0)
            return rc;
        return copy_to_user((void *)(uintptr_t)args->arg[3], &result,
                            sizeof(result)) < 0 ? -EFAULT : 0;
    }
    return -EINVAL;
}
#endif

/* ---------------------------------------------------------------------------
 * Hypervisor VM/vcpu bridge.
 *
 * The Native ABI exposes the vcpu slice as five calls in its 0x0F00 class
 * (kernel/abi/native/sys_native_hyp.c), where a VM and a vcpu are objects in
 * the caller's handle table.  A Linux program cannot reach that path: the
 * handle table is compiled only into ABI=native/both images
 * (Makefile: ABI_SRCS) and is allocated only for a task execed through the
 * Native startup protocol (kernel/proc/exec.c), so an ABI=linux task has
 * task->a20_ht == NULL.  These five calls are the same operations over the
 * same kernel objects (kernel/hyp/, hyp_vcpu.h), addressed by a slot index in
 * the bounded table below -- the shape the envelope control plane already
 * uses for its env_id (kernel/ipc/envelope.c).  The slot is tagged with the
 * owning pid, so one task can never name another's VM.
 *
 * Ownership is reaped by hyp_bridge_task_exit() from proc_exit().  That is not
 * only a leak fix: proc_pid_alloc() recycles a dead task's pid, so without the
 * hook a later task can be handed the same pid and every slot keyed on it --
 * and then load into, run and tear down a VM belonging to a task that no
 * longer exists.  "Enforced, not assumed" (hyp_vcpu.h) only holds because the
 * key cannot outlive its task.
 * ------------------------------------------------------------------------- */

#define HYP_LOAD_MAX     (16 * 1024 * 1024)

enum { HYP_SLOT_FREE = 0, HYP_SLOT_VM, HYP_SLOT_VCPU };

struct hyp_bridge_slot {
    int   used;
    int   owner;
    int   kind;
    void *obj;
};

static struct hyp_bridge_slot g_hyp_slots[HYP_BRIDGE_SLOTS];
static spinlock_t g_hyp_slots_lock = SPINLOCK_INIT;
static uint32_t g_hyp_slots_used;

static int64_t hyp_slot_install(int owner, int kind, void *obj)
{
    int64_t slot = -1;
    uint64_t flags = spin_lock_irqsave(&g_hyp_slots_lock);
    for (int i = 0; i < HYP_BRIDGE_SLOTS; i++) {
        if (g_hyp_slots[i].used)
            continue;
        g_hyp_slots[i].used  = 1;
        g_hyp_slots[i].owner = owner;
        g_hyp_slots[i].kind  = kind;
        g_hyp_slots[i].obj   = obj;
        __atomic_fetch_add(&g_hyp_slots_used, 1u, __ATOMIC_RELEASE);
        slot = i;
        break;
    }
    spin_unlock_irqrestore(&g_hyp_slots_lock, flags);
    return slot;
}

/* Resolve a userspace id to its object, or NULL when the slot is free, holds
 * another task's object, or holds the other kind. */
static void *hyp_slot_get(int owner, int kind, int64_t id)
{
    if (id < 0 || id >= HYP_BRIDGE_SLOTS)
        return NULL;
    uint64_t flags = spin_lock_irqsave(&g_hyp_slots_lock);
    void *obj = NULL;
    if (g_hyp_slots[id].used && g_hyp_slots[id].owner == owner &&
        g_hyp_slots[id].kind == kind) {
        obj = g_hyp_slots[id].obj;
        if (kind == HYP_SLOT_VM)
            hyp_vm_get(obj);
        else
            hyp_vcpu_get(obj);
    }
    spin_unlock_irqrestore(&g_hyp_slots_lock, flags);
    return obj;
}

/* Detach and return the object; the caller owns the reference from here. */
static void *hyp_slot_take(int owner, int kind, int64_t id)
{
    if (id < 0 || id >= HYP_BRIDGE_SLOTS)
        return NULL;
    uint64_t flags = spin_lock_irqsave(&g_hyp_slots_lock);
    void *obj = NULL;
    if (g_hyp_slots[id].used && g_hyp_slots[id].owner == owner &&
        g_hyp_slots[id].kind == kind) {
        obj = g_hyp_slots[id].obj;
        g_hyp_slots[id].used = 0;
        g_hyp_slots[id].obj = NULL;
        __atomic_fetch_sub(&g_hyp_slots_used, 1u, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&g_hyp_slots_lock, flags);
    return obj;
}

static int hyp_bridge_owner(void)
{
    task_t *task = proc_current();
    return task->tgid > 0 ? task->tgid : task->pid;
}

static hyp_vm_t *hyp_bridge_vm(int64_t id)
{
    hyp_vm_t *vm = (hyp_vm_t *)hyp_slot_get(hyp_bridge_owner(), HYP_SLOT_VM, id);
    if (!vm || vm->magic != HYP_VM_MAGIC)
        return NULL;
    return vm;
}

static hyp_vcpu_t *hyp_bridge_vcpu(int64_t id)
{
    hyp_vcpu_t *vcpu =
        (hyp_vcpu_t *)hyp_slot_get(hyp_bridge_owner(), HYP_SLOT_VCPU, id);
    if (!vcpu || vcpu->magic != HYP_VCPU_MAGIC)
        return NULL;
    return vcpu;
}

/* Guest creation and execution are host-level authority with no envelope
 * delegation or resource accounting contract.  Deny the entire hyp_* syscall
 * family before validating arguments, probing hardware, or looking up slots.
 * Being outside an Envelope is not authority by itself: the caller also needs
 * CAP_SYS_ADMIN in the initial user namespace, which is what owning EL2 and
 * the guest's pinned memory actually requires. */
static int hyp_envelope_denied(void)
{
    task_t *t = proc_current();
    return env_active(t) || !t || !proc_has_cap(t, CAP_SYS_ADMIN);
}

/* SYS_hyp_vm_create(mem_size) -> vm id >= 0, or a negative errno. */
int64_t sys_hyp_vm_create(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied())
        return -EPERM;
    uint64_t mem_size = args->arg[0];
    if (mem_size == 0)
        return -EINVAL;
    if (!hyp_supported())
        return -EOPNOTSUPP;

    hyp_vm_t *vm = hyp_vm_create(mem_size);
    if (!vm)
        return -ENOMEM;

    int64_t id = hyp_slot_install(hyp_bridge_owner(), HYP_SLOT_VM, vm);
    if (id < 0) {
        hyp_vm_put(vm);
        return -ENOSPC;
    }
    return id;
}

/* Overwrite a staging page through a volatile pointer.  This tree has no
 * explicit_bzero(), and a plain memset() on a buffer that is dead immediately
 * after is a store the compiler is free to delete; the guest image that passes
 * through this page is exactly the kind of thing that must not survive into
 * whatever slab allocation lands next. */
static void hyp_scrub_page(void *page)
{
    volatile uint8_t *q = (volatile uint8_t *)page;
    for (uint64_t i = 0; i < PAGE_SIZE; i++)
        q[i] = 0;
}

/*
 * SYS_hyp_vm_load(vm, gpa, buf, len) -> 0
 *
 * hyp_vm_load() wants a kernel pointer, so the payload is staged one page at a
 * time; gpa must be page-aligned because the frozen contract takes whole
 * stage-2 pages (the tail chunk is short and the kernel rounds it up).
 *
 * The staging page is kmalloc'd rather than automatic: 4 KiB of array is 6% of
 * a 64 KiB task stack, spent on the deepest path of a syscall that is already
 * several frames deep.  It is scrubbed before release on every path out,
 * because a slab page outlives this call and is then handed to whatever
 * allocates next.
 */
int64_t sys_hyp_vm_load(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied())
        return -EPERM;
    uint64_t gpa = args->arg[1];
    const char *ubuf = (const char *)(uintptr_t)args->arg[2];
    uint64_t len = args->arg[3];
    if (!ubuf)
        return -EFAULT;
    if (len == 0 || len > HYP_LOAD_MAX)
        return -EINVAL;
    if (gpa & (PAGE_SIZE - 1))
        return -EINVAL;

    hyp_vm_t *vm = hyp_bridge_vm((int64_t)args->arg[0]);
    if (!vm)
        return -EBADF;

    char *page = kmalloc(PAGE_SIZE);
    if (!page) {
        hyp_vm_put(vm);
        return -ENOMEM;
    }

    int64_t rc = 0;
    uint64_t done = 0;
    while (done < len) {
        uint64_t chunk = len - done;
        if (chunk > PAGE_SIZE)
            chunk = PAGE_SIZE;
        if (copy_from_user(page, ubuf + done, chunk) < 0) {
            rc = -EFAULT;
            break;
        }
        int lr = hyp_vm_load(vm, gpa + done, page, chunk);
        if (lr == -ENOMEM) {
            rc = -ENOMEM;
            break;
        }
        if (lr < 0) {
            rc = -EINVAL;
            break;
        }
        done += chunk;
    }

    hyp_scrub_page(page);
    kfree(page);
    hyp_vm_put(vm);
    return rc;
}

/* SYS_hyp_vcpu_create(vm, entry_gpa) -> vcpu id >= 0, or a negative errno. */
int64_t sys_hyp_vcpu_create(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied())
        return -EPERM;
    if (!hyp_supported())
        return -EOPNOTSUPP;

    hyp_vm_t *vm = hyp_bridge_vm((int64_t)args->arg[0]);
    if (!vm)
        return -EBADF;

    hyp_vcpu_t *vcpu = hyp_vcpu_create(vm, args->arg[1]);
    hyp_vm_put(vm);
    if (!vcpu)
        return -ENOMEM;

    int64_t id = hyp_slot_install(hyp_bridge_owner(), HYP_SLOT_VCPU, vcpu);
    if (id < 0) {
        hyp_vcpu_put(vcpu);
        return -ENOSPC;
    }
    return id;
}

/*
 * SYS_hyp_vcpu_run(vcpu) -> exit reason >= 0, or a negative errno.
 *
 * The exit reason is returned rather than the kernel C API's "0, see
 * vcpu->exit" because a caller has to be able to tell a guest shutdown from a
 * guest fault; hyp_exit_reason_t is part of the frozen contract
 * (HYP_EXIT_SHUTDOWN == 1).
 */
int64_t sys_hyp_vcpu_run(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied())
        return -EPERM;
    if (!hyp_supported())
        return -EOPNOTSUPP;

    hyp_vcpu_t *vcpu = hyp_bridge_vcpu((int64_t)args->arg[0]);
    if (!vcpu)
        return -EBADF;

    hyp_exit_reason_t reason = HYP_EXIT_NONE;
    int rc = hyp_vcpu_run_result(vcpu, &reason);
    int64_t result = rc < 0 ? rc : (int64_t)reason;
    hyp_vcpu_put(vcpu);
    return result;
}

/*
 * SYS_hyp_vm_destroy(vm) -> 0.  A vcpu keeps its VM alive through the
 * reference hyp_vcpu_create() took, so only the caller's own reference goes. */
int64_t sys_hyp_vm_destroy(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied())
        return -EPERM;
    hyp_vm_t *vm = (hyp_vm_t *)hyp_slot_take(hyp_bridge_owner(),
                                             HYP_SLOT_VM,
                                             (int64_t)args->arg[0]);
    if (!vm || vm->magic != HYP_VM_MAGIC)
        return -EBADF;
    hyp_vm_put(vm);
    return 0;
}

int64_t sys_hyp_vcpu_destroy(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied())
        return -EPERM;
    hyp_vcpu_t *vcpu = hyp_slot_take(hyp_bridge_owner(), HYP_SLOT_VCPU,
                                    (int64_t)args->arg[0]);
    if (!vcpu)
        return -EBADF;
    hyp_vcpu_put(vcpu);
    return 0;
}

/* ---------------------------------------------------------------------------
 * A20OS-as-guest: boot a real kernel instead of a byte-coded demo.
 *
 * hyp_vcpu_run() answers "how did the guest leave", which is not the question
 * a kernel guest raises.  Three facts are unreachable without these three
 * calls, and all three are part of the frozen contract rather than policy
 * invented here (kernel/include/hyp/hyp_vcpu.h v2):
 *
 *   - the guest is entered with a0=hartid, a1=dtb_gpa.  A demo guest ignores
 *     them; a kernel guest parses the DTB in a1 and panics on a null one, so
 *     the caller has to be able to say what the loader found.
 *   - the device model counts every guest console byte, but "the guest wrote
 *     something" is not "the guest reached its banner": with a full kernel on
 *     the same console as the host, only a named substring distinguishes the
 *     two.
 *   - the byte count and the exit detail are the report a smoke gate prints,
 *     and hyp_vcpu_run() only returns the reason.
 * ------------------------------------------------------------------------- */

/* Contract: the device model scans against a marker of at most 32 bytes.  The
 * buffer is one byte larger so an over-long user string can be rejected by
 * length instead of being silently truncated into a prefix that matches. */
#define HYP_MARKER_MAX 32

/* SYS_hyp_vcpu_set_boot(vcpu, hartid, dtb_gpa) -> 0 */
int64_t sys_hyp_vcpu_set_boot(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied())
        return -EPERM;
    hyp_vcpu_t *vcpu = hyp_bridge_vcpu((int64_t)args->arg[0]);
    if (!vcpu)
        return -EBADF;

    int rc = hyp_vcpu_set_boot(vcpu, args->arg[1], args->arg[2]);
    hyp_vcpu_put(vcpu);
    return rc;
}

/* SYS_hyp_vm_set_marker(vm, marker) -> 0.  The string is copied rather than
 * pinned: a Linux task's address space is not the kernel's to keep a pointer
 * into across the run, and the copy is 32 bytes on a syscall stack. */
int64_t sys_hyp_vm_set_marker(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied())
        return -EPERM;
    hyp_vm_t *vm = hyp_bridge_vm((int64_t)args->arg[0]);
    if (!vm)
        return -EBADF;

    const char *umarker = (const char *)(uintptr_t)args->arg[1];
    if (!umarker) {
        hyp_vm_put(vm);
        return -EFAULT;
    }

    char marker[HYP_MARKER_MAX + 1];
    if (copy_from_user(marker, umarker, HYP_MARKER_MAX) < 0) {
        hyp_vm_put(vm);
        return -EFAULT;
    }
    marker[HYP_MARKER_MAX] = '\0';
    if (strlen(marker) == HYP_MARKER_MAX) {
        hyp_vm_put(vm);
        return -EINVAL;
    }

    int rc = hyp_vm_set_marker(vm, marker);
    hyp_vm_put(vm);
    return rc;
}

/*
 * Post-run status, copied out in one struct so a caller gets a consistent
 * snapshot.  The layout is all uint64_t on purpose: a kernel struct with mixed
 * widths would need packing rules that a user program cannot see, and every
 * field here is a small integer or a raw CSR value.
 *
 * user/cmds/core/hyp/hyp_guest.h mirrors this layout; it is the user-side ABI
 * copy, the same way hyp_test.c mirrors the syscall numbers.  Fields are
 * APPENDED and never reordered: the whole struct is one copy_to_user, and the
 * user copy is a separate translation unit that has to agree by hand.
 */
/* SYS_hyp_vm_status(vm, out) -> 0 */
int64_t sys_hyp_vm_status(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied())
        return -EPERM;
    hyp_vm_t *vm = hyp_bridge_vm((int64_t)args->arg[0]);
    if (!vm)
        return -EBADF;

    void *uout = (void *)(uintptr_t)args->arg[1];
    if (!uout) {
        hyp_vm_put(vm);
        return -EFAULT;
    }

    struct hyp_vm_status st;
    hyp_vm_get_status(vm, &st);
    hyp_vm_put(vm);
    if (copy_to_user(uout, &st, sizeof(st)) < 0)
        return -EFAULT;
    return 0;
}

/*
 * Task-exit reaper for the slot table above, called from proc_exit() alongside
 * udriver_task_cleanup()/udisk_task_exit().  Two things depend on it:
 *
 *  - the leak.  SYS_hyp_vm_destroy is optional for a task that simply exits,
 *    and there is no vcpu-destroy in the five-call set at all, so without this
 *    the VM (and the guest frames hyp_vm_load lent it) and the vcpu's VM
 *    reference are never dropped.
 *
 *  - the ownership guarantee.  proc_pid_alloc() recycles pids from a bitmap,
 *    so a dead task's pid comes back.  A slot keyed on that pid would then be
 *    reachable by an unrelated task, which could load into, run and destroy
 *    another task's guest.  Clearing the key before the pid is reusable is
 *    what makes the per-task check above sound rather than merely present.
 *
 * Detach under the lock, drop the references outside it: hyp_vcpu_put() and
 * hyp_vm_put() free, and hyp_vm_put() tears down a stage-2 page table walk.
 * Vcpus go first, because each one holds a reference on its VM.
 */
void hyp_bridge_detach_group(int pid, struct hyp_bridge_drop *drop)
{
    drop->count = 0;
    if (!__atomic_load_n(&g_hyp_slots_used, __ATOMIC_ACQUIRE))
        return;
    uint64_t flags = spin_lock_irqsave(&g_hyp_slots_lock);
    for (unsigned i = 0; i < HYP_BRIDGE_SLOTS; i++) {
        if (!g_hyp_slots[i].used || g_hyp_slots[i].owner != pid) continue;
        unsigned n = drop->count++;
        drop->objects[n] = g_hyp_slots[i].obj;
        drop->kinds[n] = (unsigned char)g_hyp_slots[i].kind;
        g_hyp_slots[i].used = 0;
        g_hyp_slots[i].obj = NULL;
        __atomic_fetch_sub(&g_hyp_slots_used, 1u, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&g_hyp_slots_lock, flags);
}

void hyp_bridge_release_group(struct hyp_bridge_drop *drop)
{
    for (unsigned i = 0; i < drop->count; i++)
        if (drop->kinds[i] == HYP_SLOT_VCPU) hyp_vcpu_put(drop->objects[i]);
    for (unsigned i = 0; i < drop->count; i++)
        if (drop->kinds[i] == HYP_SLOT_VM) hyp_vm_put(drop->objects[i]);
    drop->count = 0;
}

int64_t sys_hyp_console(const linux_syscall_args_t *args)
{
    uint64_t op = args->arg[1], len = args->arg[3];
    void *user = (void *)(uintptr_t)args->arg[2];
    uint8_t data[256];
    int rc;
    if (hyp_envelope_denied())
        return -EPERM;
    hyp_vm_t *vm = hyp_bridge_vm((int64_t)args->arg[0]);
    if (!vm)
        return -EBADF;
    if (op == HYP_CONSOLE_CONFIG) {
        rc = args->arg[2] > 1 || len ? -EINVAL :
             hyp_console_config(vm, (int)args->arg[2]);
    } else if (len > sizeof(data)) {
        rc = -EINVAL;
    } else if (op == HYP_CONSOLE_WRITE) {
        rc = copy_from_user(data, user, len) < 0 ? -EFAULT :
             hyp_console_write(vm, data, (unsigned)len);
    } else if (op == HYP_CONSOLE_READ) {
        rc = hyp_console_read(vm, data, (unsigned)len);
        if (rc > 0 && copy_to_user(user, data, rc) < 0)
            rc = -EFAULT;
    } else {
        rc = -EINVAL;
    }
    hyp_vm_put(vm);
    return rc;
}

int64_t sys_hyp_vm_set_ram(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied())
        return -EPERM;
    hyp_vm_t *vm = hyp_bridge_vm((int64_t)args->arg[0]);
    if (!vm)
        return -EBADF;
    int rc = hyp_vm_set_ram(vm, args->arg[1], args->arg[2]);
    hyp_vm_put(vm);
    return rc;
}

int64_t sys_hyp_vcpu_control(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied()) return -EPERM;
    hyp_vcpu_t *vcpu = hyp_bridge_vcpu((int64_t)args->arg[0]);
    if (!vcpu) return -EBADF;
    int rc = args->arg[1] > HYP_CONTROL_STOP ? -EINVAL :
             hyp_vcpu_control(vcpu, (unsigned)args->arg[1]);
    hyp_vcpu_put(vcpu);
    return rc;
}

int64_t sys_hyp_vcpu_irq(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied()) return -EPERM;
    hyp_vcpu_t *vcpu = hyp_bridge_vcpu((int64_t)args->arg[0]);
    if (!vcpu) return -EBADF;
    int rc = args->arg[1] > HYP_IRQ_EXTERNAL || args->arg[2] > 1 ? -EINVAL :
             hyp_vcpu_inject_irq(vcpu, (unsigned)args->arg[1], (int)args->arg[2]);
    hyp_vcpu_put(vcpu);
    return rc;
}

int64_t sys_hyp_stats(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied()) return -EPERM;
    struct hyp_stats stats;
    hyp_stats_get(&stats);
    return copy_to_user((void *)(uintptr_t)args->arg[0], &stats, sizeof(stats)) < 0 ? -EFAULT : 0;
}

int64_t sys_hyp_vm_smp(const linux_syscall_args_t *args)
{
    if (hyp_envelope_denied()) return -EPERM;
    hyp_vm_t *vm = hyp_bridge_vm((int64_t)args->arg[0]);
    if (!vm) return -EBADF;
    int rc = args->arg[1] > HYP_MAX_VCPUS ? -EINVAL :
             hyp_vm_configure_smp(vm, (unsigned)args->arg[1]);
    hyp_vm_put(vm);
    return rc;
}

/*
 * SYS_a20_task_checkpoint(int pid, int out_fd, unsigned flags) — freeze the
 * single-threaded task @pid and serialize its registers, address space and
 * fd table to @out_fd (A20CKPT1 image).  SYS_a20_task_restore(int in_fd)
 * replaces the caller with the checkpointed image and never returns on
 * success.  Both are thin wrappers over kernel/proc/checkpoint.c and
 * kernel/proc/ckpt_restore.c.
 */
int64_t sys_linux_task_checkpoint(const linux_syscall_args_t *args)
{
    return proc_ckpt_checkpoint((int)args->arg[0], (int)args->arg[1],
                                (uint32_t)args->arg[2]);
}

int64_t sys_linux_task_restore(const linux_syscall_args_t *args)
{
    return proc_ckpt_restore((int)args->arg[0]);
}
