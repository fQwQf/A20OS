//! Btrfs disk engine. The C adapter serializes operations per
//! mount, owns vnode references, and supplies the block cache and slab.
#![cfg_attr(not(btrfs_rust_service), no_std)]

#[path = "allocation.rs"]
mod allocation;
#[path = "backref.rs"]
mod backref;
#[path = "balance.rs"]
mod balance;
#[path = "buffer.rs"]
mod buffer;
#[path = "checksum.rs"]
mod checksum;
#[path = "chunk.rs"]
mod chunk;
#[path = "device.rs"]
mod device;
#[path = "evacuate.rs"]
mod evacuate;
#[path = "extent_v2.rs"]
mod extent_v2;
use device::*;
#[path = "compression.rs"]
mod compression;
#[path = "file.rs"]
mod file;
#[path = "format.rs"]
mod format;
#[path = "lzo.rs"]
mod lzo;
#[path = "metadata.rs"]
mod metadata;
#[path = "name.rs"]
mod name;
#[path = "quota.rs"]
mod quota;
#[path = "raid56.rs"]
mod raid56;
#[path = "remap.rs"]
mod remap;
#[path = "replace.rs"]
mod replace;
#[cfg(btrfs_c_service)]
#[allow(unused_attributes)]
#[path = "../../../rust/runtime.rs"]
mod runtime;
#[path = "search.rs"]
mod search;
#[path = "scrub.rs"]
mod scrub;
#[path = "send.rs"]
mod send;
#[path = "shared_tree.rs"]
mod shared_tree;
#[path = "stripe_tree.rs"]
mod stripe_tree;
#[path = "subvolume.rs"]
mod subvolume;
#[path = "transaction.rs"]
mod transaction;
#[path = "tree_log.rs"]
mod tree_log;
#[path = "verity.rs"]
mod verity;
#[path = "zoned.rs"]
mod zoned;
#[path = "zoned_reclaim.rs"]
mod zoned_reclaim;
use buffer::List;
use checksum::Checksum;
use core::{ffi::c_void, slice};
use format::*;
use transaction::*;

type Result<T> = core::result::Result<T, i32>;
const EIO: i32 = -5;
const ENOMEM: i32 = -12;
const UNSUPPORTED: i32 = -95;
const ORPHAN: u64 = u64::MAX - 4;
pub struct Volume {
    d: Disk,
    t: Trees,
    fsid: u64,
    rootino: u64,
    readonly: bool,
    subvol_readonly: bool,
    replacement: replace::Status,
    pending_replace: Option<replace::Pending>,
    balance: Option<balance::Job>,
    mount_tree: u64,
    highest_root: u64,
    objects: List<subvolume::Object>,
    recovered: List<u64>,
    sending: List<u64>,
    failed: bool,
    compression: compression::Compression,
    default_data_flags: u64,
    next_ino: u64,
}

fn load_root(d: &mut Disk, root: &Tree, id: u64) -> Result<Tree> {
    load_root_key(d, root, subvolume::root_key(root, id)?)
}
fn load_root_key(d: &mut Disk, root: &Tree, key: Key) -> Result<Tree> {
    let p = root.require(key, 239)?;
    d.load_tree(
        key.0,
        Block {
            addr: u64at(p, 176),
            level: p[238],
        },
        u64at(p, 160),
    )
}
fn touch(p: &mut [u8], gen: u64, now: u64) {
    put64(p, 8, gen);
    let seq = u64at(p, 72).wrapping_add(1);
    put64(p, 72, seq);
    for o in [124, 136] {
        put64(p, o, now);
        put32(p, o + 8, 0);
    }
}
fn skip_log_option(opt: &[u8]) -> bool {
    matches!(opt, b"nologreplay" | b"norecovery" | b"rescue=nologreplay")
}
impl Volume {
    #[cfg(test)]
    fn mount(bc: *mut c_void, cap: u64, rw: bool, opts: &[u8]) -> Result<Self> {
        Self::mount_members(&[Member { bc, capacity: cap }], rw, opts)
    }
    #[cfg(test)]
    fn mount_members(members: &[Member], rw: bool, opts: &[u8]) -> Result<Self> {
        Self::mount_devices(members, rw, true, opts)
    }
    #[cfg(test)]
    fn mount_devices(members: &[Member], rw: bool, can_replay: bool, opts: &[u8]) -> Result<Self> {
        Self::mount_devices_at(members, rw, can_replay, opts, None)
    }
    fn validate_write_mount(
        d: &Disk,
        root: &Tree,
        r: &[u8],
        rw: bool,
        replay: bool,
        writing: bool,
        degraded: bool,
        has_target: bool,
        has_pending_replace: bool,
        default_data_flags: u64,
    ) -> Result<()> {
        if writing && d.zone_size != 0 {
            if d.mixed_generations || d.members.iter().any(|m| !m.present()) {
                return Err(-30);
            }
            if has_pending_replace || default_data_flags & file::NODATACOW != 0 {
                return Err(UNSUPPORTED);
            }
        }
        if writing && has_pending_replace && !has_target && !degraded {
            return Err(-19);
        }
        if rw && !replay && u64at(r, 208) & 1 != 0 {
            return Err(-30);
        }
        if writing
            && (u64at(r, 208) & !1 != 0
                || root.items.iter().any(|e| {
                    (e.key.1 == ROOT_ITEM
                        && ((e.key.0 == stripe_tree::ROOT && d.rst.is_none())
                            || (e.key.0 == 11 && u64at(&d.sb, 180) & 8 == 0)))
                        || e.key.1 == ORPHAN_ITEM
                }))
        {
            return Err(UNSUPPORTED);
        }
        Ok(())
    }

    fn load_aux_trees(d: &mut Disk, root: &Tree, writing: bool) -> Result<(Tree, Tree, Tree, Option<Tree>, Option<Tree>, bool)> {
        let extent_v2 = extent_v2::enabled(&d.sb);
        let groups = if extent_v2 || (writing && u64at(&d.sb, 180) & 8 != 0) {
            Some(load_root(d, root, 11)?)
        } else {
            None
        };
        if extent_v2 {
            extent_v2::validate(d, root, groups.as_ref().ok_or(EIO)?)?;
        }
        let cs = extent_v2::load(d, root, groups.as_ref(), 7)?;
        let ext = if writing || d.rst.is_some() {
            extent_v2::load(d, root, groups.as_ref(), 2)?
        } else {
            Tree::new()
        };
        stripe_tree::StripeTree::check_allocations(d, root, &ext)?;
        let free = if writing && u64at(&d.sb, 180) & 1 != 0 {
            extent_v2::load(d, root, groups.as_ref(), 10)?
        } else {
            Tree::new()
        };
        if let Some(remap) = d.remap.as_ref().filter(|_| writing) {
            remap.validate(d, &ext, groups.as_ref().ok_or(EIO)?)?;
        }
        let mut quota_changed = false;
        let quota = if root.pos(Key(8, ROOT_ITEM, 0)).is_ok() {
            let mut tree = load_root(d, root, 8)?;
            if writing {
                quota::validate(&tree)?;
                if quota::simple(Some(&tree))? {
                    if u64at(&d.sb, 188) & quota::SIMPLE_FEATURE == 0 {
                        return Err(EIO);
                    }
                    quota_changed = quota::account_simple(
                        d, &mut tree, None, &ext, root, u64at(&d.sb, 72), false,
                    )?;
                }
            }
            Some(tree)
        } else {
            None
        };
        Ok((cs, ext, free, groups, quota, quota_changed))
    }

    fn finish_mount(
        &mut self,
        selection: &subvolume::Selection,
        rw: bool,
        replay: bool,
        quota_changed: bool,
        target: Option<device::Device>,
        opts: &[u8],
        clock: Option<extern "C" fn() -> u64>,
    ) -> Result<()> {
        if replay {
            tree_log::recover(self)?;
            let id = selection.resolve(&mut self.d, &self.t.root)?;
            let flags = u64at(subvolume::fs_item(&self.t.root, id)?, 208);
            if rw && flags != 0 {
                return Err(if flags & 1 != 0 { -30 } else { UNSUPPORTED });
            }
            self.mount_tree = id;
            self.readonly = !rw;
            self.activate(id)?;
        } else {
            replace::resync_returned(self)?;
        }
        replace::recover(self, target, clock)?;
        if quota_changed && !replay {
            Transaction::begin_with_fs(self, false)?.commit(self)?;
        }
        self.recover_once()?;
        if self.pending_replace.is_none()
            && !opts.split(|&c| c == b',').any(|o| o == b"skip_balance")
        {
            balance::recover(self)?;
        }
        Ok(())
    }

    fn mount_devices_at(members: &[Member], rw: bool, can_replay: bool, opts: &[u8], clock: Option<extern "C" fn() -> u64>) -> Result<Self> {
        let options = opts.split(|&c| c == b',');
        let degraded = options.clone().any(|opt| opt == b"degraded");
        let skip_log = options.into_iter().any(skip_log_option);
        if rw && skip_log { return Err(-22); }
        let selection = subvolume::Selection::parse(opts)?;
        let (mut d, target) = Disk::open(members, rw, degraded, skip_log)?;
        let root = d.load_tree(
            1,
            Block { addr: u64at(&d.sb, 80), level: d.sb[198] },
            u64at(&d.sb, 72),
        )?;
        d.validate_zones(&root)?;
        stripe_tree::StripeTree::load(&mut d, &root)?;
        let replay = !skip_log && u64at(&d.sb, 96) != 0;
        if replay && !can_replay { return Err(-30); }
        let writing = rw || replay;
        let (replacement, pending_replace) = replace::load_status(&mut d, &root, target)?;
        let fsid = if replay { subvolume::TOP } else { selection.resolve(&mut d, &root)? };
        let r = subvolume::fs_item(&root, fsid)?;
        Self::validate_write_mount(
            &d, &root, r, rw, replay, writing, degraded, target.is_some(),
            pending_replace.is_some(), selection.default_data_flags,
        )?;
        let rootino = u64at(r, 168);
        let subvol_readonly = u64at(r, 208) & 1 != 0;
        let fs = load_root(&mut d, &root, fsid)?;
        let (cs, ext, free, groups, quota, quota_changed) = Self::load_aux_trees(&mut d, &root, writing)?;
        let next_ino = Self::check_fs(&fs, rootino)?;
        let highest_root = quota::highest_owner(quota.as_ref()).max(255);
        let mut v = Self {
            d, t: Trees { root, fs, cs, ext, free, groups, quota },
            rootino, fsid, readonly: !writing, subvol_readonly,
            replacement, pending_replace, balance: None, mount_tree: fsid,
            highest_root, objects: List::new(), recovered: List::new(),
            sending: List::new(), failed: false,
            compression: selection.compression,
            default_data_flags: selection.default_data_flags, next_ino,
        };
        v.finish_mount(&selection, rw, replay, quota_changed, target, opts, clock)?;
        Ok(v)
    }
    fn check_fs(fs: &Tree, rootino: u64) -> Result<u64> {
        let next_ino = fs
            .items
            .iter()
            .rev()
            .find(|i| i.key.1 == INODE_ITEM && i.key.0 <= i64::MAX as u64)
            .map_or(257, |i| i.key.0 + 1);
        if u32at(fs.require(Key(rootino, INODE_ITEM, 0), 160)?, 52) & 0o170000 != 0o040000 {
            return Err(EIO);
        }
        Ok(next_ino)
    }
    fn recover_once(&mut self) -> Result<()> {
        if self.readonly || self.subvol_readonly || self.recovered.contains(&self.fsid) {
            return Ok(());
        }
        if self
            .t
            .fs
            .items
            .iter()
            .any(|i| i.key.0 == ORPHAN && i.key.1 == ORPHAN_ITEM)
        {
            let mut tx = Transaction::begin(self)?;
            tx.enforce_quota = false;
            for i in self
                .t
                .fs
                .items
                .iter()
                .filter(|i| i.key.0 == ORPHAN && i.key.1 == ORPHAN_ITEM)
            {
                let ino = i.key.2;
                if self.t.fs.pos(Key(ino, INODE_ITEM, 0)).is_ok() {
                    let inode = self.inode(ino)?;
                    if u32at(inode, 40) == 0 {
                        tx.purge(self, ino)?;
                    } else if !verity::enabled(inode) {
                        verity::discard_incomplete(&mut tx.trees.fs, ino)?;
                    }
                }
                tx.trees.fs.take(i.key)?;
            }
            tx.commit(self)?;
        }
        self.recovered.push(self.fsid)
    }
    fn inode(&self, ino: u64) -> Result<&[u8]> {
        if self.failed {
            return Err(EIO);
        }
        if self.t.fs.pos(Key(ino, INODE_ITEM, 0)).is_err() {
            return Err(-2);
        }
        self.t.fs.require(Key(ino, INODE_ITEM, 0), 160)
    }
}
#[repr(C)]
#[derive(Default)]
pub struct Attr {
    size: u64,
    bytes: u64,
    atime: u64,
    ctime: u64,
    mtime: u64,
    mode: u32,
    uid: u32,
    gid: u32,
    links: u32,
    atime_nsec: u32,
    ctime_nsec: u32,
    mtime_nsec: u32,
    readonly: u32,
    verity: u32,
    rdev: u32,
    tree: u64,
    ino: u64,
}
#[repr(C)]
pub struct Dirent {
    ino: u64,
    next: u64,
    raw_ino: u64,
    kind: u8,
    len: u8,
    name: [u8; 256],
}
fn result(r: Result<()>) -> i32 {
    r.err().unwrap_or(0)
}

// The FFI caller holds the volume mutex and borrows all buffers for this call.
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_mount(
    bc: *mut c_void,
    cap: u64,
    rw: i32,
    opts: *const u8,
    opts_len: usize,
    out: *mut *mut Volume,
    ino: *mut u64,
) -> i32 {
    a20_btrfs_mount_members(
        &Member { bc, capacity: cap },
        1,
        rw,
        opts,
        opts_len,
        None,
        out,
        ino,
    )
}
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_mount_members(
    members: *const Member,
    count: usize,
    rw: i32,
    opts: *const u8,
    opts_len: usize,
    clock: Option<extern "C" fn() -> u64>,
    out: *mut *mut Volume,
    ino: *mut u64,
) -> i32 {
    result((|| {
        let options = if opts_len == 0 {
            &[]
        } else {
            slice::from_raw_parts(opts, opts_len)
        };
        let mut v = Volume::mount_devices_at(
            slice::from_raw_parts(members, count),
            rw > 0,
            rw >= 0,
            options,
            clock,
        )?;
        *ino = v.handle(subvolume::Object {
            tree: v.fsid,
            ino: v.rootino,
            stub: 0,
        })?;
        *out = buffer::boxed(v)?;
        Ok(())
    })())
}
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_drop(v: *mut Volume) {
    buffer::unbox(v);
}
#[no_mangle]
pub extern "C" fn a20_btrfs_attr(v: &mut Volume, ino: u64, out: &mut Attr) -> i32 {
    result((|| {
        let obj = v.object(ino)?;
        if obj.stub != 0 {
            *out = Attr {
                ino: 2,
                tree: obj.tree,
                mode: 0o40555,
                links: 1,
                readonly: 1,
                ..Attr::default()
            };
            return Ok(());
        }
        let ino = v.enter(ino)?;
        let p = v.inode(ino)?;
        *out = Attr {
            size: u64at(p, 16),
            bytes: u64at(p, 24),
            atime: u64at(p, 112),
            ctime: u64at(p, 124),
            mtime: u64at(p, 136),
            mode: u32at(p, 52),
            uid: u32at(p, 44),
            gid: u32at(p, 48),
            links: u32at(p, 40),
            atime_nsec: u32at(p, 120),
            ctime_nsec: u32at(p, 132),
            mtime_nsec: u32at(p, 144),
            readonly: u32::from(v.readonly || v.subvol_readonly),
            verity: u32::from(verity::enabled(p)),
            rdev: name::encoded_rdev(p)?,
            tree: v.fsid,
            ino,
        };
        Ok(())
    })())
}
#[no_mangle]
pub extern "C" fn a20_btrfs_space(v: &Volume, total: &mut u64, used: &mut u64, block: &mut u64) {
    *block = v.d.sector as u64;
    *total = u64at(&v.d.sb, 112);
    *used = u64at(&v.d.sb, 120);
}
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_lookup(
    v: &mut Volume,
    dir: u64,
    s: *const u8,
    len: usize,
    out: &mut u64,
) -> i32 {
    result((|| {
        if v.object(dir)?.stub != 0 {
            return Err(-2);
        }
        let dir = v.enter(dir)?;
        v.inode(dir)?;
        let name = slice::from_raw_parts(s, len);
        let (ino, kind, _) = name::find(&v.t.fs, dir, name)?;
        *out = v.resolve_entry(dir, name, ino, kind)?;
        Ok(())
    })())
}
#[no_mangle]
pub extern "C" fn a20_btrfs_next(v: &mut Volume, dir: u64, cookie: u64, out: &mut Dirent) -> i32 {
    (|| {
        if v.object(dir)?.stub != 0 {
            return Ok(0);
        }
        let dir = v.enter(dir)?;
        v.inode(dir)?;
        let idx =
            v.t.fs
                .items
                .partition_point(|i| i.key < Key(dir, DIR_INDEX, cookie));
        let Some(i) = v.t.fs.items.get(idx) else {
            return Ok(0);
        };
        if i.key.0 != dir || i.key.1 != DIR_INDEX {
            return Ok(0);
        }
        let (name, entry) = name::record(&i.data)?;
        let target = Key::read(entry);
        out.kind = entry[29];
        out.len = name.len() as u8;
        out.next = i.key.2.checked_add(1).ok_or(EIO)?;
        out.name[..name.len()].copy_from_slice(name);
        out.name[name.len()] = 0;
        out.ino = v.resolve_entry(dir, &out.name[..usize::from(out.len)], target.0, target.1)?;
        out.raw_ino = v.object(out.ino)?.ino;
        Ok(1)
    })()
    .unwrap_or_else(|e: i32| e)
}
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_read(
    v: &mut Volume,
    ino: u64,
    off: u64,
    p: *mut u8,
    len: usize,
) -> i32 {
    if len == 0 {
        return 0;
    }
    v.enter(ino)
        .and_then(|ino| {
            v.read_file(
                ino,
                off,
                slice::from_raw_parts_mut(p, len.min(i32::MAX as usize)),
            )
        })
        .map_or_else(|e| e, |n| n as i32)
}
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_write(
    v: &mut Volume,
    ino: u64,
    off: u64,
    p: *const u8,
    len: usize,
    now: u64,
) -> i32 {
    if len == 0 {
        return 0;
    }
    let n = len.min(i32::MAX as usize);
    (|| {
        let ino = v.enter(ino)?;
        let mut tx = Transaction::begin(v)?;
        tx.change_file(v, ino, off, Some(slice::from_raw_parts(p, n)), now)?;
        tx.commit(v)?;
        Ok(n as i32)
    })()
    .unwrap_or_else(|e: i32| e)
}
#[no_mangle]
pub extern "C" fn a20_btrfs_truncate(v: &mut Volume, ino: u64, size: u64, now: u64) -> i32 {
    result((|| {
        let ino = v.enter(ino)?;
        let mut tx = Transaction::begin(v)?;
        tx.enforce_quota = size > u64at(v.inode(ino)?, 16);
        tx.change_file(v, ino, size, None, now)?;
        tx.commit(v)
    })())
}
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_create(
    v: &mut Volume,
    dir: u64,
    s: *const u8,
    len: usize,
    mode: u32,
    uid: u32,
    gid: u32,
    now: u64,
    out: &mut u64,
) -> i32 {
    a20_btrfs_mknod(v, dir, s, len, mode, 0, uid, gid, now, out)
}
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_mknod(
    v: &mut Volume,
    dir: u64,
    s: *const u8,
    len: usize,
    mode: u32,
    rdev: u32,
    uid: u32,
    gid: u32,
    now: u64,
    out: &mut u64,
) -> i32 {
    result((|| {
        let dir = v.enter(dir)?;
        let ino = v.next_ino;
        if ino >= i64::MAX as u64 {
            return Err(-28);
        }
        let mut tx = Transaction::begin(v)?;
        tx.create(
            dir,
            slice::from_raw_parts(s, len),
            ino,
            mode,
            rdev,
            uid,
            gid,
            now,
        )?;
        if v.default_data_flags != 0 && mode & 0o170000 == 0o100000 {
            let inode = tx.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
            let inherited = u64at(inode, 64);
            if inherited & (1 << 11) == 0 {
                put64(inode, 64, inherited | v.default_data_flags);
            }
        }
        let handle = v.handle(subvolume::Object {
            tree: v.fsid,
            ino,
            stub: 0,
        })?;
        tx.commit(v)?;
        v.next_ino = ino + 1;
        *out = handle;
        Ok(())
    })())
}
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_remove(
    v: &mut Volume,
    dir: u64,
    s: *const u8,
    len: usize,
    isdir: i32,
    retain: i32,
    now: u64,
) -> i32 {
    result((|| {
        let dir = v.enter(dir)?;
        let mut tx = Transaction::begin(v)?;
        tx.enforce_quota = false;
        tx.unlink(
            v,
            dir,
            slice::from_raw_parts(s, len),
            isdir != 0,
            retain != 0,
            now,
        )?;
        tx.commit(v)
    })())
}
#[no_mangle]
pub extern "C" fn a20_btrfs_reap(v: &mut Volume, ino: u64) -> i32 {
    result((|| {
        let ino = v.enter(ino)?;
        let key = Key(ORPHAN, ORPHAN_ITEM, ino);
        if v.t.fs.pos(key).is_err() {
            return Ok(());
        }
        let mut tx = Transaction::begin(v)?;
        tx.enforce_quota = false;
        tx.purge(v, ino)?;
        tx.trees.fs.take(key)?;
        tx.commit(v)
    })())
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_rename(
    v: &mut Volume,
    od: u64,
    old: *const u8,
    olen: usize,
    nd: u64,
    new: *const u8,
    nlen: usize,
    flags: u32,
    retain: i32,
    now: u64,
) -> i32 {
    if flags & !1 != 0 {
        return UNSUPPORTED;
    }
    result((|| {
        let dest = v.object(nd)?;
        let od = v.enter(od)?;
        let old = slice::from_raw_parts(old, olen);
        let new = slice::from_raw_parts(new, nlen);
        let (target, kind, _) = name::find(&v.t.fs, od, old)?;
        if dest.tree != v.fsid && kind != ROOT_ITEM {
            return Err(-18);
        }
        if dest.stub != 0 {
            return Err(-30);
        }
        let mut tx = Transaction::begin(v)?;
        if kind == ROOT_ITEM {
            tx.rename_subvol(v, od, old, dest, new, target, flags != 0, retain != 0, now)?;
        } else {
            tx.rename(v, od, old, dest.ino, new, flags != 0, retain != 0, now)?;
        }
        tx.commit(v)
    })())
}

#[cfg(test)]
#[path = "tests/btrfs_image.rs"]
mod tests;
