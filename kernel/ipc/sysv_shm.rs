#![no_std]

//! SysV shared-memory object identity and lifetime transactions.
//! Page allocation, page references, user copy, and the address-space mapping
//! remain narrow C mechanisms; Rust owns namespace/key/id and attach lifetime.

use core::ffi::c_void;
use core::mem::size_of;

const MAX: usize = 32;
const MAX_PAGES: usize = 1024;
const PAGE_SIZE: usize = 4096;
const IPC_CREAT: i32 = 0o1000;
const IPC_EXCL: i32 = 0o2000;
const IPC_64: i32 = 0x100;
const IPC_RMID: i32 = 0;
const IPC_SET: i32 = 1;
const IPC_STAT: i32 = 2;
const SHM_STAT: i32 = 13;
const SHM_INFO: i32 = 14;
const SHM_STAT_ANY: i32 = 15;
const EINVAL: i32 = 22;
const ENOENT: i32 = 2;
const ENOMEM: i32 = 12;
const ENOSPC: i32 = 28;
const EEXIST: i32 = 17;
const EACCES: i32 = 13;
const EPERM: i32 = 1;
const EFAULT: i32 = 14;

#[repr(C)]
#[derive(Copy, Clone)]
pub struct SysvShm {
    used: i32,
    namespace_ino: u64,
    marked_delete: i32,
    key: i32,
    size: usize,
    pages: *mut u32,
    npages: usize,
    nattach: i32,
    /* POSIX/SysV IPC permission triple.  The creator owns the segment and the
     * mode bits decide who may attach/stat it; without these fields every
     * segment in the namespace was readable and removable by every user. */
    uid: u32,
    gid: u32,
    mode: u32,
}

#[repr(C)]
#[derive(Copy, Clone)]
struct IpcPerm {
    key: i32,
    uid: u32,
    gid: u32,
    cuid: u32,
    cgid: u32,
    mode: u32,
    seq: i32,
    unused1: isize,
    unused2: isize,
}

#[repr(C)]
struct ShmidDs {
    perm: IpcPerm,
    segsz: usize,
    atime: isize,
    dtime: isize,
    ctime: isize,
    cpid: i32,
    lpid: i32,
    nattch: usize,
    pad1: usize,
    pad2: usize,
}

#[repr(C)]
struct ShmInfo {
    used_ids: i32,
    tot: usize,
    rss: usize,
    swp: usize,
    swap_attempts: usize,
    swap_successes: usize,
}

const _: () = assert!(size_of::<SysvShm>() == if usize::BITS == 64 { 64 } else { 56 });
const _: () = assert!(size_of::<ShmidDs>() == if usize::BITS == 64 { 112 } else { 72 });
const _: () = assert!(size_of::<ShmInfo>() == if usize::BITS == 64 { 48 } else { 24 });

unsafe extern "C" {
    fn a20_sysv_shm_lock(ctx: *mut c_void) -> u64;
    fn a20_sysv_shm_unlock(ctx: *mut c_void, flags: u64);
    fn a20_sysv_shm_namespace(ctx: *mut c_void) -> u64;
    fn a20_sysv_shm_alloc_pages(ctx: *mut c_void, npages: usize) -> *mut u32;
    fn a20_sysv_shm_free_pages(ctx: *mut c_void, pages: *mut u32, npages: usize);
    fn a20_sysv_shm_copy_out(ctx: *mut c_void, dst: *mut c_void, src: *const c_void, len: usize) -> i32;
    fn a20_sysv_shm_copy_in(ctx: *mut c_void, dst: *mut c_void, src: *const c_void, len: usize) -> i32;
    fn a20_sysv_shm_pid(ctx: *mut c_void) -> i32;
    fn a20_sysv_shm_creds(uid: *mut u32, gid: *mut u32);
    fn a20_sysv_shm_cap(cap: i32) -> i32;
    fn a20_dac_may_current(obj_uid: u32, obj_cuid: u32, obj_gid: u32,
                           obj_cgid: u32, mode: u32, need: u32,
                           owner_only: i32, bypass: i32) -> i32;
}

const CAP_IPC_OWNER: i32 = 15;
const CAP_SYS_ADMIN: i32 = 21;
const SHM_RDONLY: i32 = 0o10000;
const SEC_DAC_WRITE: u32 = 0o2;
const SEC_DAC_READ: u32 = 0o4;

/// SysV permission check.  `write` selects the read/write bit; ownership uses
/// the creator uid/gid stored in the segment.  A task holding CAP_IPC_OWNER or
/// CAP_SYS_ADMIN in the initial user namespace bypasses the bits.  The
/// owner/group/other algebra (including supplementary groups) is the shared
/// kernel/security/dac.c primitive, not a local copy.
unsafe fn shm_may(obj: &SysvShm, write: bool, owner_only: bool) -> bool {
    let bypass = (unsafe { a20_sysv_shm_cap(CAP_IPC_OWNER) } != 0 ||
                  unsafe { a20_sysv_shm_cap(CAP_SYS_ADMIN) } != 0) as i32;
    let need = if write { SEC_DAC_WRITE } else { SEC_DAC_READ };
    unsafe {
        a20_dac_may_current(obj.uid, obj.uid, obj.gid, obj.gid, obj.mode,
                            need, owner_only as i32, bypass) != 0
    }
}

unsafe fn release(ctx: *mut c_void, pages: *mut u32, count: usize) {
    if !pages.is_null() { unsafe { a20_sysv_shm_free_pages(ctx, pages, count) }; }
}

#[no_mangle]
pub unsafe extern "C" fn a20_sysv_shm_get_txn(
    table: *mut SysvShm, ctx: *mut c_void, key: i32, size: usize, flags: i32,
) -> i32 {
    if table.is_null() { return -EINVAL; }
    let namespace = unsafe { a20_sysv_shm_namespace(ctx) };
    let irq = unsafe { a20_sysv_shm_lock(ctx) };
    if key != 0 {
        for id in 0..MAX {
            let obj = unsafe { &*table.add(id) };
            if obj.used != 0 && obj.namespace_ino == namespace && obj.marked_delete == 0 && obj.key == key {
                let rc = if !unsafe { shm_may(obj, false, false) } { -EACCES }
                    else if size > obj.size { -EINVAL } else if flags & IPC_CREAT != 0 && flags & IPC_EXCL != 0 { -EEXIST } else { id as i32 };
                unsafe { a20_sysv_shm_unlock(ctx, irq) };
                return rc;
            }
        }
    }
    if key != 0 && flags & IPC_CREAT == 0 {
        unsafe { a20_sysv_shm_unlock(ctx, irq) };
        return -ENOENT;
    }
    if size == 0 || size > MAX_PAGES * PAGE_SIZE {
        unsafe { a20_sysv_shm_unlock(ctx, irq) };
        return if size == 0 { -EINVAL } else { -ENOMEM };
    }
    let npages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    let mut slot = None;
    for id in 0..MAX { if unsafe { (*table.add(id)).used == 0 } { slot = Some(id); break; } }
    unsafe { a20_sysv_shm_unlock(ctx, irq) };
    let Some(slot) = slot else { return -ENOSPC; };
    let pages = unsafe { a20_sysv_shm_alloc_pages(ctx, npages) };
    if pages.is_null() { return -ENOMEM; }
    let irq = unsafe { a20_sysv_shm_lock(ctx) };
    if key != 0 {
        for id in 0..MAX {
            let obj = unsafe { &*table.add(id) };
            if obj.used != 0 && obj.namespace_ino == namespace && obj.marked_delete == 0 && obj.key == key {
                let rc = if !unsafe { shm_may(obj, false, false) } { -EACCES }
                    else if size > obj.size { -EINVAL } else if flags & IPC_EXCL != 0 { -EEXIST } else { id as i32 };
                unsafe { a20_sysv_shm_unlock(ctx, irq); release(ctx, pages, npages); }
                return rc;
            }
        }
    }
    let actual = if unsafe { (*table.add(slot)).used == 0 } { slot } else {
        match (0..MAX).find(|id| unsafe { (*table.add(*id)).used == 0 }) {
            Some(id) => id,
            None => { unsafe { a20_sysv_shm_unlock(ctx, irq); release(ctx, pages, npages); } return -ENOSPC; }
        }
    };
    let mut cred_uid = 0u32;
    let mut cred_gid = 0u32;
    unsafe { a20_sysv_shm_creds(&mut cred_uid, &mut cred_gid) };
    unsafe {
        *table.add(actual) = SysvShm { used: 1, namespace_ino: namespace, marked_delete: 0,
            key, size: npages * PAGE_SIZE, pages, npages, nattach: 0,
            uid: cred_uid, gid: cred_gid, mode: (flags as u32) & 0o777 };
        a20_sysv_shm_unlock(ctx, irq);
    }
    actual as i32
}

#[no_mangle]
pub unsafe extern "C" fn a20_sysv_shm_control_txn(
    table: *mut SysvShm, ctx: *mut c_void, id: i32, command: i32, buffer: *mut c_void,
) -> i32 {
    if table.is_null() || id < 0 || id as usize >= MAX { return -EINVAL; }
    let cmd = command & !IPC_64;
    /* IPC_SET must not copy from user memory under the spinlock.  Fetch the
     * replacement mode/ownership before taking it; the locked section then
     * revalidates the object and applies only the mutable ipc_perm fields. */
    let mut set_ds: Option<ShmidDs> = None;
    if cmd == IPC_SET {
        if buffer.is_null() { return -EFAULT; }
        let mut ds = core::mem::MaybeUninit::<ShmidDs>::uninit();
        if unsafe { a20_sysv_shm_copy_in(ctx, ds.as_mut_ptr().cast(), buffer,
                                         size_of::<ShmidDs>()) } < 0 {
            return -EFAULT;
        }
        set_ds = Some(unsafe { ds.assume_init() });
    }
    let irq = unsafe { a20_sysv_shm_lock(ctx) };
    let namespace = unsafe { a20_sysv_shm_namespace(ctx) };
    let obj = unsafe { &mut *table.add(id as usize) };
    if obj.used == 0 || obj.namespace_ino != namespace {
        unsafe { a20_sysv_shm_unlock(ctx, irq) };
        return -EINVAL;
    }
    if cmd == IPC_RMID {
        if !unsafe { shm_may(obj, true, true) } {
            unsafe { a20_sysv_shm_unlock(ctx, irq) };
            return -EPERM;
        }
        if obj.nattach > 0 { obj.marked_delete = 1; unsafe { a20_sysv_shm_unlock(ctx, irq) }; return 0; }
        let pages = obj.pages; let npages = obj.npages;
        *obj = empty();
        unsafe { a20_sysv_shm_unlock(ctx, irq); release(ctx, pages, npages); }
        return 0;
    }
    if cmd == IPC_SET {
        /* Owner (or IPC-owner/admin capability) may change the mode.  Moving
         * uid/gid is a chown-class operation and stays CAP_SYS_ADMIN-only;
         * Linux's ipcctl_obtain_check rejects an owner supplying different
         * ids even when the mode is merely being narrowed. */
        if !unsafe { shm_may(obj, true, true) } {
            unsafe { a20_sysv_shm_unlock(ctx, irq) };
            return -EPERM;
        }
        let ds = match set_ds {
            Some(ds) => ds,
            None => { unsafe { a20_sysv_shm_unlock(ctx, irq) }; return -EFAULT; }
        };
        let same_owner = ds.perm.uid == obj.uid && ds.perm.gid == obj.gid;
        if !same_owner && unsafe { a20_sysv_shm_cap(CAP_SYS_ADMIN) } == 0 {
            unsafe { a20_sysv_shm_unlock(ctx, irq) };
            return -EPERM;
        }
        obj.uid = ds.perm.uid;
        obj.gid = ds.perm.gid;
        obj.mode = ds.perm.mode & 0o777;
        unsafe { a20_sysv_shm_unlock(ctx, irq) };
        return 0;
    }
    if cmd == IPC_STAT || cmd == SHM_STAT || cmd == SHM_STAT_ANY {
        /* SHM_STAT_ANY is the unprivileged existence probe added in Linux
         * 4.17: it reports a segment without requiring read access. */
        if cmd != SHM_STAT_ANY && !unsafe { shm_may(obj, false, false) } {
            unsafe { a20_sysv_shm_unlock(ctx, irq) };
            return -EACCES;
        }
        if buffer.is_null() {
            unsafe { a20_sysv_shm_unlock(ctx, irq) };
            return 0;
        }
        let status = ShmidDs {
            perm: IpcPerm { key: obj.key, uid: obj.uid, gid: obj.gid, cuid: obj.uid,
                            cgid: obj.gid, mode: obj.mode, seq: id, unused1: 0, unused2: 0 },
            segsz: obj.size, atime: 0, dtime: 0, ctime: 0, cpid: unsafe { a20_sysv_shm_pid(ctx) },
            lpid: unsafe { a20_sysv_shm_pid(ctx) }, nattch: obj.nattach as usize, pad1: 0, pad2: 0,
        };
        unsafe { a20_sysv_shm_unlock(ctx, irq) };
        return if unsafe { a20_sysv_shm_copy_out(ctx, buffer, &status as *const _ as *const c_void, size_of::<ShmidDs>()) } < 0 { -14 } else { 0 };
    }
    if cmd == SHM_INFO && !buffer.is_null() {
        let info = ShmInfo { used_ids: 0, tot: 0, rss: 0, swp: 0, swap_attempts: 0, swap_successes: 0 };
        unsafe { a20_sysv_shm_unlock(ctx, irq) };
        return if unsafe { a20_sysv_shm_copy_out(ctx, buffer, &info as *const _ as *const c_void, size_of::<ShmInfo>()) } < 0 { -14 } else { 0 };
    }
    unsafe { a20_sysv_shm_unlock(ctx, irq) };
    0
}

#[no_mangle]
pub unsafe extern "C" fn a20_sysv_shm_ref_txn(table: *mut SysvShm, ctx: *mut c_void, id: i32, delta: i32) -> i32 {
    if table.is_null() || id < 0 || id as usize >= MAX { return -EINVAL; }
    let irq = unsafe { a20_sysv_shm_lock(ctx) };
    let obj = unsafe { &mut *table.add(id as usize) };
    if obj.used == 0 || obj.nattach < 0 || (delta < 0 && obj.nattach == 0) {
        unsafe { a20_sysv_shm_unlock(ctx, irq) };
        return -EINVAL;
    }
    obj.nattach += delta;
    let free = obj.marked_delete != 0 && obj.nattach == 0;
    let (pages, npages) = if free { let pair = (obj.pages, obj.npages); *obj = empty(); pair } else { (core::ptr::null_mut(), 0) };
    unsafe { a20_sysv_shm_unlock(ctx, irq); release(ctx, pages, npages); }
    0
}

#[no_mangle]
pub unsafe extern "C" fn a20_sysv_shm_attach_txn(table: *mut SysvShm, ctx: *mut c_void, id: i32,
                                                 flags: i32) -> i32 {
    if table.is_null() || id < 0 || id as usize >= MAX { return -EINVAL; }
    let irq = unsafe { a20_sysv_shm_lock(ctx) };
    let obj = unsafe { &mut *table.add(id as usize) };
    // Linux allows shmat after IPC_RMID while another attachment keeps the
    // segment alive. GIMP removes the name before its plug-ins attach.
    if obj.used == 0 || obj.namespace_ino != unsafe { a20_sysv_shm_namespace(ctx) } {
        unsafe { a20_sysv_shm_unlock(ctx, irq) };
        return -EINVAL;
    }
    if !unsafe { shm_may(obj, flags & SHM_RDONLY == 0, false) } {
        unsafe { a20_sysv_shm_unlock(ctx, irq) };
        return -EACCES;
    }
    obj.nattach += 1;
    unsafe { a20_sysv_shm_unlock(ctx, irq) };
    0
}

#[no_mangle]
pub unsafe extern "C" fn a20_sysv_shm_size_txn(table: *mut SysvShm, ctx: *mut c_void, id: i32, out: *mut usize) -> i32 {
    if table.is_null() || out.is_null() || id < 0 || id as usize >= MAX { return -EINVAL; }
    let irq = unsafe { a20_sysv_shm_lock(ctx) };
    let obj = unsafe { &*table.add(id as usize) };
    let rc = if obj.used == 0 || obj.namespace_ino != unsafe { a20_sysv_shm_namespace(ctx) } { -EINVAL } else { unsafe { *out = obj.size }; 0 };
    unsafe { a20_sysv_shm_unlock(ctx, irq) };
    rc
}

#[no_mangle]
pub unsafe extern "C" fn a20_sysv_shm_count_txn(table: *mut SysvShm, ctx: *mut c_void) -> i32 {
    if table.is_null() { return 0; }
    let ns = unsafe { a20_sysv_shm_namespace(ctx) };
    let irq = unsafe { a20_sysv_shm_lock(ctx) };
    let n = (0..MAX).filter(|i| unsafe { let o = &*table.add(*i); o.used != 0 && o.namespace_ino == ns }).count() as i32;
    unsafe { a20_sysv_shm_unlock(ctx, irq) };
    n
}

#[no_mangle]
pub unsafe extern "C" fn a20_sysv_shm_namespace_destroy_txn(table: *mut SysvShm, ctx: *mut c_void, ns: u64) {
    if table.is_null() { return; }
    for id in 0..MAX {
        let irq = unsafe { a20_sysv_shm_lock(ctx) };
        let obj = unsafe { &mut *table.add(id) };
        let (pages, npages) = if obj.used != 0 && obj.namespace_ino == ns {
            obj.marked_delete = 1;
            if obj.nattach == 0 { let pair = (obj.pages, obj.npages); *obj = empty(); pair } else { (core::ptr::null_mut(), 0) }
        } else { (core::ptr::null_mut(), 0) };
        unsafe { a20_sysv_shm_unlock(ctx, irq); release(ctx, pages, npages); }
    }
}

fn empty() -> SysvShm { SysvShm { used: 0, namespace_ino: 0, marked_delete: 0, key: 0, size: 0, pages: core::ptr::null_mut(), npages: 0, nattach: 0, uid: 0, gid: 0, mode: 0 } }

#[cfg(test)]
mod tests {
    use super::*;
    use core::alloc::Layout;
    extern crate std;

    struct Mock { locked: bool, freed: usize }

    #[no_mangle]
    unsafe extern "C" fn a20_sysv_shm_lock(ctx: *mut c_void) -> u64 {
        let m = unsafe { &mut *(ctx as *mut Mock) };
        assert!(!m.locked); m.locked = true; 0
    }
    #[no_mangle]
    unsafe extern "C" fn a20_sysv_shm_unlock(ctx: *mut c_void, _: u64) {
        let m = unsafe { &mut *(ctx as *mut Mock) };
        assert!(m.locked); m.locked = false;
    }
    #[no_mangle]
    unsafe extern "C" fn a20_sysv_shm_namespace(_: *mut c_void) -> u64 { 7 }
    #[no_mangle]
    unsafe extern "C" fn a20_sysv_shm_alloc_pages(_: *mut c_void, npages: usize) -> *mut u32 {
        let layout = Layout::array::<u32>(npages).unwrap();
        unsafe { std::alloc::alloc_zeroed(layout).cast() }
    }
    #[no_mangle]
    unsafe extern "C" fn a20_sysv_shm_free_pages(ctx: *mut c_void, pages: *mut u32, npages: usize) {
        let m = unsafe { &mut *(ctx as *mut Mock) };
        let layout = Layout::array::<u32>(npages).unwrap();
        unsafe { std::alloc::dealloc(pages.cast(), layout) };
        m.freed += npages;
    }
    #[no_mangle]
    unsafe extern "C" fn a20_sysv_shm_copy_out(_: *mut c_void, dst: *mut c_void, src: *const c_void, len: usize) -> i32 {
        unsafe { core::ptr::copy_nonoverlapping(src.cast::<u8>(), dst.cast::<u8>(), len) }; 0
    }
    #[no_mangle]
    unsafe extern "C" fn a20_sysv_shm_copy_in(_: *mut c_void, dst: *mut c_void, src: *const c_void, len: usize) -> i32 {
        unsafe { core::ptr::copy_nonoverlapping(src.cast::<u8>(), dst.cast::<u8>(), len) }; 0
    }
    #[no_mangle]
    unsafe extern "C" fn a20_sysv_shm_pid(_: *mut c_void) -> i32 { 42 }
    std::thread_local! {
        static T_UID: std::cell::Cell<u32> = const { std::cell::Cell::new(1000) };
        static T_GID: std::cell::Cell<u32> = const { std::cell::Cell::new(1000) };
        static T_IN_GROUP: std::cell::Cell<u32> = const { std::cell::Cell::new(0) };
    }

    #[no_mangle]
    unsafe extern "C" fn a20_dac_may_current(obj_uid: u32, obj_cuid: u32,
                                              obj_gid: u32, obj_cgid: u32,
                                              mode: u32, need: u32,
                                              owner_only: i32, bypass: i32) -> i32 {
        if bypass != 0 { return 1; }
        let uid = T_UID.with(|v| v.get());
        let gid = T_GID.with(|v| v.get());
        if owner_only != 0 {
            return (uid == obj_uid || uid == obj_cuid) as i32;
        }
        let in_group = T_IN_GROUP.with(|v| v.get());
        let shift = if uid == obj_uid || uid == obj_cuid {
            6
        } else if gid == obj_gid || gid == obj_cgid ||
                  in_group == obj_gid || in_group == obj_cgid {
            3
        } else {
            0
        };
        (((mode >> shift) & need) == need) as i32
    }

    #[no_mangle]
    unsafe extern "C" fn a20_sysv_shm_creds(uid: *mut u32, gid: *mut u32) {
        if !uid.is_null() { unsafe { *uid = T_UID.with(|v| v.get()); } }
        if !gid.is_null() { unsafe { *gid = T_GID.with(|v| v.get()); } }
    }
    #[no_mangle]
    unsafe extern "C" fn a20_sysv_shm_cap(_: i32) -> i32 { 0 }

    #[test]
    fn another_user_cannot_attach_or_remove_a_segment() {
        let mut table = [empty(); MAX];
        let mut mock = Mock { locked: false, freed: 0 };
        let ctx = &mut mock as *mut Mock as *mut c_void;
        unsafe {
            assert_eq!(a20_sysv_shm_get_txn(table.as_mut_ptr(), ctx, 91, 1,
                                             IPC_CREAT | 0o600), 0);
            T_UID.with(|v| v.set(2000));
            T_GID.with(|v| v.set(2000));
            assert_eq!(a20_sysv_shm_attach_txn(table.as_mut_ptr(), ctx, 0, 0),
                       -EACCES);
            assert_eq!(a20_sysv_shm_attach_txn(table.as_mut_ptr(), ctx, 0,
                                               SHM_RDONLY), -EACCES);
            assert_eq!(a20_sysv_shm_control_txn(table.as_mut_ptr(), ctx, 0,
                                                IPC_RMID, core::ptr::null_mut()),
                       -EPERM);
            assert_eq!(a20_sysv_shm_control_txn(table.as_mut_ptr(), ctx, 0,
                                                IPC_STAT, core::ptr::null_mut()),
                       -EACCES);
            // The owner is still able to remove its own segment.
            T_UID.with(|v| v.set(1000));
            T_GID.with(|v| v.set(1000));
            assert_eq!(a20_sysv_shm_control_txn(table.as_mut_ptr(), ctx, 0,
                                                IPC_RMID, core::ptr::null_mut()),
                       0);
        }
        assert_eq!(mock.freed, 1);
    }

    #[test]
    fn supplementary_group_read_only_attach_and_ipc_set() {
        let mut table = [empty(); MAX];
        let mut mock = Mock { locked: false, freed: 0 };
        let ctx = &mut mock as *mut Mock as *mut c_void;
        unsafe {
            assert_eq!(a20_sysv_shm_get_txn(table.as_mut_ptr(), ctx, 55, 1,
                                             IPC_CREAT | 0o440), 0);
            // A foreign uid whose *supplementary* group owns read access may
            // attach read-only, but not read-write.
            T_UID.with(|v| v.set(2000));
            T_GID.with(|v| v.set(2000));
            T_IN_GROUP.with(|v| v.set(1000));
            assert_eq!(a20_sysv_shm_attach_txn(table.as_mut_ptr(), ctx, 0,
                                               SHM_RDONLY), 0);
            assert_eq!(a20_sysv_shm_attach_txn(table.as_mut_ptr(), ctx, 0, 0),
                       -EACCES);

            T_UID.with(|v| v.set(1000));
            T_GID.with(|v| v.set(1000));
            T_IN_GROUP.with(|v| v.set(0));
            let mut ds = core::mem::zeroed::<ShmidDs>();
            ds.perm.uid = 1000;
            ds.perm.gid = 1000;
            ds.perm.mode = 0o640;
            assert_eq!(a20_sysv_shm_control_txn(table.as_mut_ptr(), ctx, 0,
                                                IPC_SET | IPC_64,
                                                (&mut ds as *mut ShmidDs).cast()),
                       0);
            assert_eq!(table[0].mode, 0o640);

            // A non-admin owner may not move the segment to another uid.
            ds.perm.uid = 2000;
            assert_eq!(a20_sysv_shm_control_txn(table.as_mut_ptr(), ctx, 0,
                                                IPC_SET | IPC_64,
                                                (&mut ds as *mut ShmidDs).cast()),
                       -EPERM);
        }
    }

    #[test]
    fn key_lookup_remove_and_attachment_lifetime() {
        let mut table = [empty(); MAX];
        let mut mock = Mock { locked: false, freed: 0 };
        let ctx = &mut mock as *mut Mock as *mut c_void;
        unsafe {
            assert_eq!(a20_sysv_shm_get_txn(table.as_mut_ptr(), ctx, 17, 4097, IPC_CREAT | 0o600), 0);
            assert_eq!(a20_sysv_shm_get_txn(table.as_mut_ptr(), ctx, 17, 1, IPC_CREAT | 0o600), 0);
            assert_eq!(a20_sysv_shm_get_txn(table.as_mut_ptr(), ctx, 17, 1, IPC_CREAT | IPC_EXCL), -EEXIST);
            assert_eq!(a20_sysv_shm_get_txn(table.as_mut_ptr(), ctx, 17, 9000, 0), -EINVAL);
            assert_eq!(a20_sysv_shm_ref_txn(table.as_mut_ptr(), ctx, 0, 1), 0);
            assert_eq!(a20_sysv_shm_control_txn(table.as_mut_ptr(), ctx, 0, IPC_RMID, core::ptr::null_mut()), 0);
            assert_eq!(a20_sysv_shm_ref_txn(table.as_mut_ptr(), ctx, 0, 1), 0);
            assert_eq!(a20_sysv_shm_get_txn(table.as_mut_ptr(), ctx, 17, 1, 0), -ENOENT);
            assert_eq!(a20_sysv_shm_attach_txn(table.as_mut_ptr(), ctx, 0, 0), 0);
        }
        assert_eq!((table[0].marked_delete, table[0].nattach, mock.freed), (1, 3, 0));
        unsafe { assert_eq!(a20_sysv_shm_ref_txn(table.as_mut_ptr(), ctx, 0, -1), 0) };
        assert_eq!((table[0].used, mock.freed), (1, 0));
        unsafe { assert_eq!(a20_sysv_shm_ref_txn(table.as_mut_ptr(), ctx, 0, -1), 0) };
        assert_eq!((table[0].used, mock.freed), (1, 0));
        unsafe { assert_eq!(a20_sysv_shm_ref_txn(table.as_mut_ptr(), ctx, 0, -1), 0) };
        assert_eq!((table[0].used, mock.freed), (0, 2));
        unsafe { assert_eq!(a20_sysv_shm_attach_txn(table.as_mut_ptr(), ctx, 0, 0), -EINVAL) };
        assert!(!mock.locked);
    }

    #[test]
    fn namespace_destroy_defers_free_until_last_detach() {
        let mut table = [empty(); MAX];
        let mut mock = Mock { locked: false, freed: 0 };
        let ctx = &mut mock as *mut Mock as *mut c_void;
        unsafe {
            assert_eq!(a20_sysv_shm_get_txn(table.as_mut_ptr(), ctx, 0, 8, IPC_CREAT | 0o600), 0);
            assert_eq!(a20_sysv_shm_ref_txn(table.as_mut_ptr(), ctx, 0, 1), 0);
            a20_sysv_shm_namespace_destroy_txn(table.as_mut_ptr(), ctx, 7);
        }
        assert_eq!(table[0].marked_delete, 1);
        unsafe { assert_eq!(a20_sysv_shm_ref_txn(table.as_mut_ptr(), ctx, 0, -1), 0) };
        assert_eq!((table[0].used, mock.freed), (0, 1));
        assert!(!mock.locked);
    }
}
