#![no_std]

//! Bounded vnode-anchored path policy. C serializes policy access under its
//! leaf spinlock; references are independent atomics so fd/task pins can change
//! concurrently.
//!
//! Rules are keyed by the stable identity of the directory they were added
//! beneath: (generation, mount id, inode number).  Matching is a union over the
//! ancestors supplied by C, so a renamed anchor directory keeps covering its
//! subtree and a fresh inode at the old path does not inherit the rule.
use core::cell::UnsafeCell;
use core::ffi::c_void;
use core::sync::atomic::{AtomicI32, Ordering};

const RULES: usize = 64;
const EINVAL: i32 = 22;
const E2BIG: i32 = 7;
const EACCES: i32 = 13;
const ENOMEM: i32 = 12;
const ACCESS_ALL: u64 = (1 << 16) - 1;

/// Mirrors `landlock_vnode_id_t` in security/landlock.h.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct LandlockVnodeId {
    pub ino: u64,
    pub generation: u64,
    pub mnt_id: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct Rule {
    ino: u64,
    generation: u64,
    mnt_id: u32,
    reserved: u32,
    access: u64,
}

struct Policy {
    handled: u64,
    sealed: bool,
    count: usize,
    rules: [Rule; RULES],
}
struct Ruleset {
    refs: AtomicI32,
    policy: UnsafeCell<Policy>,
}
unsafe extern "C" {
    fn a20_landlock_alloc(size: usize) -> *mut c_void;
    fn a20_landlock_free(p: *mut c_void);
}

#[no_mangle]
pub unsafe extern "C" fn a20_landlock_create(handled: u64, out: *mut *mut c_void) -> i32 {
    if handled == 0 || handled & !ACCESS_ALL != 0 { return -EINVAL; }
    let rs = a20_landlock_alloc(core::mem::size_of::<Ruleset>()) as *mut Ruleset;
    if rs.is_null() { return -ENOMEM; }
    // Initialize in place: the bounded rule array must not consume a kernel
    // stack. All-zero Policy is valid, and no observer can see this allocation.
    core::ptr::write_bytes(rs, 0, 1);
    core::ptr::addr_of_mut!((*rs).refs).write(AtomicI32::new(1));
    (*(*rs).policy.get()).handled = handled;
    *out = rs.cast();
    0
}

// Callers already hold a vfile/task reference while obtaining another pin.
#[no_mangle]
pub unsafe extern "C" fn a20_landlock_get(p: *mut c_void) -> bool {
    if p.is_null() { return false; }
    (*(p as *mut Ruleset)).refs.fetch_add(1, Ordering::Relaxed);
    true
}
#[no_mangle]
pub unsafe extern "C" fn a20_landlock_put(p: *mut c_void) {
    if !p.is_null() && (*(p as *mut Ruleset)).refs.fetch_sub(1, Ordering::AcqRel) == 1 {
        a20_landlock_free(p);
    }
}

/*
 * Per-task layer chain.
 *
 * landlock_restrict_self(2) is cumulative in Linux: each call stacks another
 * ruleset and an access is allowed only when every layer that handles it
 * allows it.  The ruleset object itself stays shared and immutable, so the
 * chain lives in a separate node.  A node owns one reference on its ruleset
 * and one on its successor; sharing a chain (fork) pins the head node, which
 * transitively pins the rest.
 */
struct Layer {
    refs: AtomicI32,
    ruleset: *mut Ruleset,
    next: *mut Layer,
}

/// Allocate a layer that takes ownership of @rs.  Returns NULL on allocation
/// failure, in which case the caller still owns @rs.  The layer's successor
/// is linked separately, before the chain is published.
#[no_mangle]
pub unsafe extern "C" fn a20_landlock_layer_new(rs: *mut c_void) -> *mut c_void {
    if rs.is_null() { return core::ptr::null_mut(); }
    let layer = a20_landlock_alloc(core::mem::size_of::<Layer>()) as *mut Layer;
    if layer.is_null() { return core::ptr::null_mut(); }
    core::ptr::write_bytes(layer, 0, 1);
    core::ptr::addr_of_mut!((*layer).refs).write(AtomicI32::new(1));
    (*layer).ruleset = rs as *mut Ruleset;
    (*layer).next = core::ptr::null_mut();
    layer.cast()
}

/// Link @next behind @head and transfer the caller's reference on @next.
/// C calls this under the policy lock while building a not-yet-published
/// chain, so no reader can observe the half-linked node.
#[no_mangle]
pub unsafe extern "C" fn a20_landlock_layer_link(head: *mut c_void, next: *mut c_void) {
    if head.is_null() { return; }
    (*(head as *mut Layer)).next = next as *mut Layer;
}

#[no_mangle]
pub unsafe extern "C" fn a20_landlock_layer_get(head: *mut c_void) -> bool {
    if head.is_null() { return false; }
    (*(head as *mut Layer)).refs.fetch_add(1, Ordering::Relaxed);
    true
}

/// Drop one chain reference.  Iterative so a process cannot exhaust the
/// kernel stack by stacking a pathological number of layers.
#[no_mangle]
pub unsafe extern "C" fn a20_landlock_layer_put(head: *mut c_void) {
    let mut layer = head as *mut Layer;
    while !layer.is_null() {
        if (*layer).refs.fetch_sub(1, Ordering::AcqRel) != 1 { break; }
        let rs = (*layer).ruleset;
        let next = (*layer).next;
        a20_landlock_free(layer.cast());
        a20_landlock_put(rs.cast());
        layer = next;
    }
}

unsafe fn node_access(policy: &Policy, node: &LandlockVnodeId) -> u64 {
    let mut allowed = 0;
    for n in 0..policy.count {
        let rule = &policy.rules[n];
        if rule.ino == node.ino
            && rule.generation == node.generation
            && rule.mnt_id == node.mnt_id
        {
            allowed |= rule.access;
        }
    }
    allowed
}

/// C supplies the resolved ancestor chain leaf-first.  An access is allowed
/// when every layer that handles it finds a matching anchor on some level;
/// rules within one layer union their rights, layers intersect.
#[no_mangle]
pub unsafe extern "C" fn a20_landlock_layer_match_chain(
    head: *mut c_void,
    nodes: *const LandlockVnodeId,
    count: u32,
    needed: u64,
) -> i32 {
    if head.is_null() { return 0; }
    if count != 0 && nodes.is_null() { return -EINVAL; }
    let mut layer = head as *mut Layer;
    while !layer.is_null() {
        let policy = &*(*(*layer).ruleset).policy.get();
        let masked = needed & policy.handled;
        if masked != 0 {
            let mut allowed = 0;
            for n in 0..count as usize {
                allowed |= node_access(policy, &*nodes.add(n));
            }
            if masked & !allowed != 0 { return -EACCES; }
        }
        layer = (*layer).next;
    }
    0
}

// The following entry points require g_landlock_policy_lock in C.
// They allocate nothing, sleep nowhere and call no filesystem/task operations.
#[no_mangle]
pub unsafe extern "C" fn a20_landlock_add(
    p: *mut c_void,
    anchor: *const LandlockVnodeId,
    access: u64,
) -> i32 {
    if p.is_null() || anchor.is_null() { return -EINVAL; }
    let policy = &mut *(*(p as *mut Ruleset)).policy.get();
    if policy.sealed || access == 0 || access & !policy.handled != 0 {
        return -EINVAL;
    }
    let anchor = &*anchor;
    for n in 0..policy.count {
        let rule = &mut policy.rules[n];
        if rule.ino == anchor.ino
            && rule.generation == anchor.generation
            && rule.mnt_id == anchor.mnt_id
        {
            rule.access |= access;
            return 0;
        }
    }
    if policy.count == RULES { return -E2BIG; }
    policy.rules[policy.count] = Rule {
        ino: anchor.ino,
        generation: anchor.generation,
        mnt_id: anchor.mnt_id,
        reserved: 0,
        access,
    };
    policy.count += 1;
    0
}
#[no_mangle]
pub unsafe extern "C" fn a20_landlock_restrict(p: *mut c_void) -> i32 {
    // Freezing is idempotent: independently confined tasks may share one fd.
    (*(*(p as *mut Ruleset)).policy.get()).sealed = true;
    0
}

#[cfg(test)]
mod tests {
    extern crate std;
    use super::*;
    use std::alloc::{alloc_zeroed, dealloc, Layout};
    fn test_layout() -> Layout {
        // Rulesets and layer nodes come from the same allocator hook; the
        // test allocator must hand both back with the matching layout.
        let size = core::mem::size_of::<Ruleset>().max(core::mem::size_of::<Layer>());
        let align = core::mem::align_of::<Ruleset>().max(core::mem::align_of::<Layer>());
        Layout::from_size_align(size, align).unwrap()
    }
    #[no_mangle]
    unsafe extern "C" fn a20_landlock_alloc(size: usize) -> *mut c_void {
        assert!(size <= test_layout().size());
        alloc_zeroed(test_layout()).cast()
    }
    #[no_mangle]
    unsafe extern "C" fn a20_landlock_free(p: *mut c_void) {
        dealloc(p.cast(), test_layout());
    }
    fn id(mnt_id: u32, ino: u64, generation: u64) -> LandlockVnodeId {
        LandlockVnodeId { ino, generation, mnt_id, reserved: 0 }
    }
    unsafe fn add(rs: *mut c_void, anchor: LandlockVnodeId, access: u64) -> i32 {
        a20_landlock_add(rs, &anchor, access)
    }
    unsafe fn matched(layer: *mut c_void, chain: &[LandlockVnodeId], needed: u64) -> i32 {
        a20_landlock_layer_match_chain(layer, chain.as_ptr(), chain.len() as u32, needed)
    }

    #[test]
    fn rule_follows_the_anchored_inode_not_the_path_string() {
        unsafe {
            // Rule anchored at the directory inode (7, generation 100) on
            // mount 3.  The policy stores no path, so renaming the anchor
            // changes nothing; a different inode at the old path is denied.
            let mut rs = core::ptr::null_mut();
            assert_eq!(a20_landlock_create(6, &mut rs), 0);
            assert_eq!(add(rs, id(3, 7, 100), 6), 0);
            assert_eq!(a20_landlock_restrict(rs), 0);
            let layer = a20_landlock_layer_new(rs);
            assert!(!layer.is_null());

            assert_eq!(matched(layer, &[id(3, 7, 100)], 6), 0);
            assert_eq!(matched(layer, &[id(3, 9, 101), id(3, 7, 100)], 4), 0);
            // Decoy directory created at the old spelling: same mount and
            // inode-class, different identity.
            assert_eq!(matched(layer, &[id(3, 8, 102)], 6), -EACCES);
            // Inode reuse has a fresh generation and must not inherit the
            // rule, even with an identical inode number.
            assert_eq!(matched(layer, &[id(3, 7, 200)], 6), -EACCES);
            // Same inode number on another mount is unrelated.
            assert_eq!(matched(layer, &[id(4, 7, 100)], 6), -EACCES);

            a20_landlock_layer_put(layer);
        }
    }

    #[test]
    fn nested_anchors_union_across_the_ancestor_chain() {
        unsafe {
            let mut rs = core::ptr::null_mut();
            assert_eq!(a20_landlock_create(6, &mut rs), 0);
            assert_eq!(add(rs, id(1, 2, 10), 4), 0); // /srv: read
            assert_eq!(add(rs, id(1, 3, 11), 2), 0); // /srv/data: write
            assert_eq!(a20_landlock_restrict(rs), 0);
            let layer = a20_landlock_layer_new(rs);
            assert!(!layer.is_null());

            // The ancestor chain supplies one level per directory; rights
            // granted by both anchors combine, exactly like separate rules.
            assert_eq!(matched(layer, &[id(1, 4, 12), id(1, 3, 11), id(1, 2, 10)], 6), 0);
            assert_eq!(matched(layer, &[id(1, 4, 12), id(1, 2, 10)], 6), -EACCES);
            assert_eq!(matched(layer, &[id(1, 3, 11)], 2), 0);
            assert_eq!(matched(layer, &[id(1, 4, 12)], 2), -EACCES);

            // A hardlink opened through an uncovered parent directory is
            // judged by that directory chain, not by the file's own inode.
            assert_eq!(matched(layer, &[id(1, 9, 19), id(1, 8, 18)], 4), -EACCES);

            a20_landlock_layer_put(layer);
        }
    }

    #[test]
    fn stacked_layers_intersect_anchors_and_release() {
        unsafe {
            let mut a = core::ptr::null_mut();
            assert_eq!(a20_landlock_create(6, &mut a), 0);
            assert_eq!(add(a, id(1, 2, 20), 6), 0);
            assert_eq!(a20_landlock_restrict(a), 0);
            let mut b = core::ptr::null_mut();
            assert_eq!(a20_landlock_create(2, &mut b), 0);
            assert_eq!(add(b, id(1, 3, 21), 2), 0);
            assert_eq!(a20_landlock_restrict(b), 0);

            let layer_a = a20_landlock_layer_new(a);
            let layer_b = a20_landlock_layer_new(b);
            assert!(!layer_a.is_null() && !layer_b.is_null());
            a20_landlock_layer_link(layer_b, layer_a);

            // Written bit 2 needs both layers to find an anchor.
            assert_eq!(matched(layer_b, &[id(1, 4, 22), id(1, 3, 21), id(1, 2, 20)], 2), 0);
            // Read bit 4 is only handled by the first layer.
            assert_eq!(matched(layer_b, &[id(1, 4, 22), id(1, 2, 20)], 4), 0);
            assert_eq!(matched(layer_b, &[id(1, 4, 22), id(1, 2, 20)], 2), -EACCES);
            assert_eq!(matched(layer_b, &[id(1, 3, 21)], 4), -EACCES);

            // A fork-style share pins the whole chain; both puts are needed.
            assert!(a20_landlock_layer_get(layer_b));
            a20_landlock_layer_put(layer_b);
            assert_eq!(matched(layer_b, &[id(1, 3, 21), id(1, 2, 20)], 2), 0);
            a20_landlock_layer_put(layer_b);
        }
    }

    #[test]
    fn seal_capacity_and_reference_lifetime() {
        unsafe {
            let mut rs = core::ptr::null_mut();
            assert_eq!(a20_landlock_create(6, &mut rs), 0);
            assert_eq!(add(rs, id(1, 2, 30), 4), 0);
            assert_eq!(add(rs, id(1, 2, 30), 2), 0); // coalesce same anchor
            assert_eq!(a20_landlock_restrict(rs), 0);
            let layer = a20_landlock_layer_new(rs);
            assert!(!layer.is_null());
            assert_eq!(matched(layer, &[id(1, 2, 30)], 6), 0);
            assert_eq!(add(rs, id(1, 9, 31), 4), -EINVAL);

            assert!(a20_landlock_layer_get(layer));
            a20_landlock_layer_put(layer);
            assert_eq!(matched(layer, &[id(1, 2, 30)], 2), 0);
            a20_landlock_layer_put(layer);
        }
    }

    #[test]
    fn rule_table_is_bounded() {
        unsafe {
            let mut rs = core::ptr::null_mut();
            assert_eq!(a20_landlock_create(6, &mut rs), 0);
            for n in 0..RULES as u64 {
                assert_eq!(add(rs, id(1, n + 100, n + 1), 4), 0);
            }
            assert_eq!(add(rs, id(1, 999, 999), 4), -E2BIG);
            a20_landlock_put(rs);
        }
    }
}
