//! File-backed block-cache ABI for a real mkfs.btrfs image.
extern crate std;
use super::*;
use core::sync::atomic::{AtomicBool, AtomicPtr, Ordering};
static FAIL_WRITE_NUMBER: core::sync::atomic::AtomicUsize = core::sync::atomic::AtomicUsize::new(0);
static FAIL_WRITE_AT: core::sync::atomic::AtomicU64 = core::sync::atomic::AtomicU64::new(u64::MAX);
static FAIL_SUPER: AtomicBool = AtomicBool::new(false);
static FAIL_MEMBER_GENERATION: core::sync::atomic::AtomicU64 =
    core::sync::atomic::AtomicU64::new(0);
static FAIL_MEMBER_SUPER: AtomicPtr<File> = AtomicPtr::new(core::ptr::null_mut());
use std::{env, fs::File, os::unix::fs::FileExt};
extern "C" {
    fn malloc(n: usize) -> *mut u8;
    fn free(p: *mut u8);
}
#[no_mangle]
unsafe extern "C" fn kmalloc(n: usize) -> *mut u8 {
    malloc(n)
}
#[no_mangle]
unsafe extern "C" fn kfree(p: *mut u8) {
    free(p)
}
#[no_mangle]
unsafe extern "C" fn bcache_read_bytes(f: &File, off: u64, p: *mut u8, n: usize) -> i32 {
    f.read_exact_at(slice::from_raw_parts_mut(p, n), off)
        .map_or(-5, |_| 0)
}
#[no_mangle]
unsafe extern "C" fn bcache_write_bytes(f: &File, off: u64, p: *const u8, n: usize) -> i32 {
    if FAIL_WRITE_AT.compare_exchange(off, u64::MAX, Ordering::Relaxed, Ordering::Relaxed).is_ok() {
        return EIO;
    }
    if FAIL_WRITE_NUMBER.fetch_update(Ordering::Relaxed, Ordering::Relaxed, |n| n.checked_sub(1))
        == Ok(1)
    {
        return EIO;
    }
    if off == MIRRORS[0]
        && (FAIL_SUPER.swap(false, Ordering::Relaxed)
            || ((FAIL_MEMBER_GENERATION.load(Ordering::Relaxed) == 0
                || u64at(slice::from_raw_parts(p, n), 72)
                    == FAIL_MEMBER_GENERATION.load(Ordering::Relaxed))
                && FAIL_MEMBER_SUPER
                    .compare_exchange(
                        f as *const File as *mut File,
                        core::ptr::null_mut(),
                        Ordering::Relaxed,
                        Ordering::Relaxed,
                    )
                    .is_ok()))
    {
        return -5;
    }
    f.write_all_at(slice::from_raw_parts(p, n), off)
        .map_or(-5, |_| 0)
}
#[no_mangle]
extern "C" fn bcache_sync_checked(f: &File) -> i32 {
    f.sync_data().map_or(-5, |_| 0)
}

// Exercise the Linux count and truncated-buffer semantics as well as totals.
fn check_space_info(v: &mut Volume) -> std::vec::Vec<(u64, u64, u64)> {
    let mut count = 0;
    assert_eq!(
        unsafe { search::a20_btrfs_space_info(v, core::ptr::null_mut(), 0, &mut count) },
        0
    );
    let expected = count as usize;
    let mut rows = std::vec![search::SpaceInfo::default();expected+1];
    assert_eq!(
        unsafe { search::a20_btrfs_space_info(v, rows.as_mut_ptr(), 1, &mut count) },
        0
    );
    assert_eq!(count, 1);
    assert_eq!(rows[1].flags, 0);
    assert_eq!(
        unsafe { search::a20_btrfs_space_info(v, rows.as_mut_ptr(), expected + 1, &mut count) },
        0
    );
    assert_eq!(count as usize, expected);
    assert_eq!(rows[expected].flags, 0);
    let rows = &rows[..expected];
    assert_eq!(rows.last().unwrap().flags, 1 << 49);
    assert_eq!(
        rows.iter().map(|r| r.used).sum::<u64>(),
        u64at(&v.d.sb, 120)
    );
    for row in rows {
        assert_eq!(
            row.total,
            v.d.chunks
                .iter()
                .filter(|c| c.flags == row.flags)
                .map(|c| c.len)
                .sum::<u64>()
        );
        assert!(row.used <= row.total);
    }
    rows.iter().map(|r| (r.flags, r.total, r.used)).collect()
}

#[test]
fn mutations_survive_remount() {
    let path = env::var("BTRFS_TEST_IMAGE").expect("run tools/fs/btrfs-image-test.sh");
    let f = File::options().read(true).write(true).open(path).unwrap();
    let mount = || {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            true,
            b"",
        )
        .unwrap()
    };
    let mut v = mount();
    let root = v.rootino;
    let usage = check_space_info(&mut v);
    let mut fs_info = [0; 1024];
    let mut dev_info = [0; 4096];
    let mut index = usize::MAX;
    put64(&mut dev_info, 0, v.d.members[0].id());
    assert_eq!(search::a20_btrfs_fs_info(&v, 4, &mut fs_info), 0);
    assert_eq!(search::a20_btrfs_dev_info(&v, &mut dev_info, &mut index), 0);
    assert_eq!(index, 0);
    assert_eq!(fs_info[16..32], v.d.sb[32..48]);
    assert_eq!(dev_info[40..56], fs_info[16..32]);
    if u64at(&v.d.sb, 188) & device::METADATA_UUID != 0 {
        assert_ne!(fs_info[16..32], fs_info[64..80]);
        assert_eq!(fs_info[64..80], v.d.sb[571..587]);
    } else {
        assert_eq!(fs_info[16..32], fs_info[64..80]);
    }
    let mut ro = Volume::mount(
        &f as *const File as *mut c_void,
        f.metadata().unwrap().len(),
        false,
        b"",
    )
    .unwrap();
    assert_eq!(check_space_info(&mut ro), usage);
    let now = 1234567890;
    let create = |v: &mut Volume, dir, name: &[u8], mode| {
        let mut ino = 0;
        assert_eq!(
            unsafe {
                a20_btrfs_create(
                    v,
                    dir,
                    name.as_ptr(),
                    name.len(),
                    mode,
                    1000,
                    1000,
                    now,
                    &mut ino,
                )
            },
            0
        );
        ino
    };
    let dir = create(&mut v, root, b"work", 0o40755);
    let ino = create(&mut v, dir, b"message", 0o100644);
    let gone = create(&mut v, dir, b"gone", 0o100644);
    let rename = |v: &mut Volume, old: &[u8], new: &[u8], flags| unsafe {
        a20_btrfs_rename(
            v,
            root,
            old.as_ptr(),
            old.len(),
            dir,
            new.as_ptr(),
            new.len(),
            flags,
            0,
            now,
        )
    };
    let moving = create(&mut v, root, b"moving", 0o100644);
    let replaced = create(&mut v, dir, b"target", 0o100644);
    assert_eq!(rename(&mut v, b"moving", b"target", 1), -17);
    assert_eq!(rename(&mut v, b"moving", b"target", 0), 0);
    assert_eq!(name::find(&v.t.fs, dir, b"target").unwrap().0, moving);
    assert!(v.inode(replaced).is_err());
    assert_eq!(
        unsafe { a20_btrfs_remove(&mut v, root, b"work".as_ptr(), 4, 1, 0, now) },
        -39
    );
    let write = |v: &mut Volume, ino, off, data: &[u8]| {
        assert_eq!(
            unsafe { a20_btrfs_write(v, ino, off, data.as_ptr(), data.len(), now) },
            data.len() as i32
        );
    };
    write(&mut v, gone, 0, b"unlinked");
    write(&mut v, ino, 0, b"hello");
    let data = [0xabu8; 98304];
    write(&mut v, ino, 8192, &data);
    write(&mut v, ino, 32000, b"middle");
    assert_eq!(a20_btrfs_truncate(&mut v, ino, 70000, now), 0);
    assert_eq!(
        unsafe { a20_btrfs_remove(&mut v, dir, b"gone".as_ptr(), 4, 0, 1, now) },
        0
    );
    let mut tmp = [0; 16];
    assert_eq!(v.read_file(gone, 0, &mut tmp).unwrap(), 8);
    // Exceed the initial mkfs data chunk and check a read in the new chunk.
    let big = create(&mut v, dir, b"big", 0o100644);
    let big_bytes = std::vec![0x59; 10*1024*1024];
    write(&mut v, big, 0, &big_bytes);
    let mut tail = [0; 4096];
    assert_eq!(v.read_file(big, 9 << 20, &mut tail).unwrap(), 4096);
    assert_eq!(tail, [0x59; 4096]);
    let old_chunks = v.d.chunks.len();
    let g = u64at(&v.d.sb, 72);
    FAIL_SUPER.store(true, Ordering::Relaxed);
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, big, 0, b"bad".as_ptr(), 3, now) },
        EIO
    );
    assert!(v.failed);
    drop(v);
    let v = mount();
    assert_eq!(v.d.chunks.len(), old_chunks);
    // Mount recovery may publish a generation to reap "gone".
    assert!(u64at(&v.d.sb, 72) == g || u64at(&v.d.sb, 72) == g + 1);
    assert_eq!(v.read_file(big, 0, &mut tail).unwrap(), 4096);
    assert_eq!(tail, [0x59; 4096]);

    drop(v); // simulate process death before last close; mount reaps the orphan
    let v = mount();
    assert_eq!(name::find(&v.t.fs, dir, b"gone"), Err(-2));
    assert!(v.inode(gone).is_err());
    let mut bytes = std::vec![0;70000];
    assert_eq!(v.read_file(ino, 0, &mut bytes).unwrap(), bytes.len());
    assert_eq!(&bytes[..5], b"hello");
    assert!(bytes[5..8192].iter().all(|b| *b == 0));
    assert!(bytes[8192..32000].iter().all(|b| *b == 0xab));
    assert_eq!(&bytes[32000..32006], b"middle");
    assert!(bytes[32006..].iter().all(|b| *b == 0xab));
    // Damage one checksummed sector, then restore the fixture for btrfs check.
    let extent = v.t.fs.require(Key(big, 108, 0), 53).unwrap();
    let logical = u64at(extent, 21);
    let c = v.d.mapping(logical, 1).unwrap();
    let (_, physical, _) = c.location(&v.d, logical, 0);
    let mut byte = [0];
    f.read_exact_at(&mut byte, physical).unwrap();
    f.write_all_at(&[!byte[0]], physical).unwrap();
    if c.copies == 2 {
        assert_eq!(v.read_file(big, 0, &mut tail), Ok(tail.len()));
        assert_eq!(tail, [0x59; 4096]);
    } else {
        assert_eq!(v.read_file(big, 0, &mut tail), Err(EIO));
    }
    f.write_all_at(&byte, physical).unwrap();
    drop(v);
    let mut ro = Volume::mount(
        &f as *const File as *mut c_void,
        f.metadata().unwrap().len(),
        false,
        b"",
    )
    .unwrap();
    assert_eq!(a20_btrfs_truncate(&mut ro, ino, 0, now), -30);
}

#[test]
fn subvolumes_and_snapshots() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mount = |rw, options: &[u8]| {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            rw,
            options,
        )
    };
    let mut v = mount(true, b"").unwrap();
    let root = v.rootino;
    let src = v.fsid;
    let ino = name::find(&v.t.fs, root, b"data").unwrap().0;
    let mut expected = [0; 65536];
    assert_eq!(v.read_file(ino, 0, &mut expected), Ok(expected.len()));
    let mut tx = Transaction::begin(&v).unwrap();
    let snap = tx
        .create_subvol(
            root,
            b"snapshot",
            Some(src),
            true,
            &[1; 16],
            0,
            0,
            0o755,
            100,
            None,
        )
        .unwrap();
    tx.commit(&mut v).unwrap();
    let mut tx = Transaction::begin(&v).unwrap();
    let sub = tx
        .create_subvol(
            root, b"empty", None, false, &[2; 16], 123, 456, 0o750, 101, None,
        )
        .unwrap();
    tx.commit(&mut v).unwrap();
    assert_ne!(snap, sub);
    let saved = v
        .handle(subvolume::Object {
            tree: snap,
            ino: 256,
            stub: 0,
        })
        .unwrap();
    let mut sender = core::ptr::null_mut();
    assert_eq!(
        unsafe {
            send::a20_btrfs_send_begin(&mut v, saved, 0, core::ptr::null(), 0, 0, 0, &mut sender)
        },
        0
    );
    assert_eq!(
        subvolume::a20_btrfs_set_root_flags(&mut v, saved, 0, 101),
        -16
    );
    assert_eq!(
        unsafe { subvolume::a20_btrfs_destroy_root(&mut v, root, b"snapshot".as_ptr(), 8, 101) },
        -16
    );
    unsafe {
        send::a20_btrfs_send_drop(&mut v, sender);
    }
    assert!(v.sending.is_empty());
    v.enter(root).unwrap();

    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, ino, 0, b"new".as_ptr(), 3, 102) },
        3
    );
    drop(v);
    assert_eq!(mount(true, b"subvol=snapshot").err(), Some(-30));
    assert_eq!(mount(false, b"subvolid=1").err(), Some(-2));
    assert_eq!(mount(false, b"subvol=absent").err(), Some(-2));
    assert_eq!(mount(false, b"subvol=snapshot,subvolid=5").err(), Some(-22));
    let v = mount(false, b"subvol=/snapshot").unwrap();
    assert_eq!(v.fsid, snap);
    let mut restored = [0; 65536];
    assert_eq!(v.read_file(ino, 0, &mut restored), Ok(restored.len()));
    assert_eq!(restored, expected);
    drop(v);
    let mut v = mount(true, std::format!("subvolid={sub}").as_bytes()).unwrap();
    assert_eq!(v.fsid, sub);
    assert_eq!(u32at(v.inode(v.rootino).unwrap(), 44), 123);
    let mut ino = 0;
    let root = v.rootino;
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                root,
                b"inside".as_ptr(),
                6,
                0o100644,
                0,
                0,
                103,
                &mut ino,
            )
        },
        0
    );
    drop(v);
    let v = mount(false, b"subvol=/empty").unwrap();
    assert_eq!(name::find(&v.t.fs, v.rootino, b"inside").unwrap().0, ino);
}

/// Linux fixture: live/large and live/many, a read-only snapshot saved and
/// a writable snapshot clone. Both share the original multi-level file tree.
#[test]
fn imported_snapshots() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mount = |opts: &[u8], rw| {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            rw,
            opts,
        )
        .unwrap()
    };
    let mut buf = [0; 65536];
    let read = |v: &Volume, buf: &mut [u8]| {
        let ino = name::find(&v.t.fs, v.rootino, b"large").unwrap().0;
        assert_eq!(v.read_file(ino, 0, buf), Ok(buf.len()));
        ino
    };
    let saved = mount(b"subvol=saved", false);
    read(&saved, &mut buf);
    let before = buf;
    drop(saved);
    let mut clone = mount(b"subvol=clone", true);
    let ino = read(&clone, &mut buf);
    assert!(before == buf);
    let n = unsafe {
        a20_btrfs_write(
            &mut clone,
            ino,
            0,
            b"changed clone".as_ptr(),
            13,
            1234567890,
        )
    };
    assert_eq!(n, 13);
    drop(clone);
    let mut live = mount(b"subvol=live", true);
    let ino = read(&live, &mut buf);
    assert!(before == buf);
    assert_eq!(a20_btrfs_truncate(&mut live, ino, 100, 1234567891), 0);
    drop(live);
    let saved = mount(b"subvol=saved", false);
    read(&saved, &mut buf);
    assert!(before == buf);
    let clone = mount(b"subvol=clone", false);
    read(&clone, &mut buf);
    assert_eq!(&buf[..13], b"changed clone");
    assert!(buf[13..] == before[13..]);
}

#[test]
fn hierarchical_quota_limits() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mount = || {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            true,
            b"",
        )
        .unwrap()
    };
    let mut v = mount();
    let root = v.rootino;
    let ctl = |v: &mut Volume, cmd, a: &[u64]| unsafe {
        quota::a20_btrfs_quota(v, root, cmd, a.as_ptr(), a.len())
    };
    assert_eq!(ctl(&mut v, 40, &[1, 0]), 0);
    let src = v.fsid;
    let ino = name::find(&v.t.fs, root, b"data").unwrap().0;
    let mut tx = Transaction::begin(&v).unwrap();
    let snap = tx
        .create_subvol(
            root,
            b"snap",
            Some(src),
            false,
            &[3; 16],
            0,
            0,
            0o755,
            0,
            None,
        )
        .unwrap();
    tx.commit(&mut v).unwrap();
    let a = (1 << 48) + 1;
    let b = a + 1;
    let grand = (2 << 48) + 1;
    for id in [a, b, grand] {
        assert_eq!(ctl(&mut v, 42, &[1, id]), 0);
    }
    for (child, parent) in [(src, a), (snap, b), (src, b), (a, grand), (b, grand)] {
        assert_eq!(ctl(&mut v, 41, &[1, child, parent]), 0);
    }
    let usage = |v: &Volume, id| {
        let q =
            v.t.quota
                .as_ref()
                .unwrap()
                .require(Key(0, 242, id), 40)
                .unwrap();
        (u64at(q, 8), u64at(q, 24))
    };
    let (r, e) = usage(&v, src);
    assert!(r >= e + 65536);
    assert_eq!(usage(&v, a), (r, e));
    assert_eq!(usage(&v, b), usage(&v, grand));
    assert_eq!(usage(&v, b).0, usage(&v, b).1);
    let cap = usage(&v, grand).0;
    assert_eq!(ctl(&mut v, 43, &[grand, 1, cap, 0, 0, 0]), 0);
    let before = u64at(&v.d.sb, 72);
    let data = [19u8; 8192];
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, ino, 65536, data.as_ptr(), data.len(), 1) },
        -122
    );
    assert_eq!(u64at(&v.d.sb, 72), before);
    drop(v);
    let mut v = mount();
    assert_eq!(usage(&v, grand).0, cap);
    assert_eq!(u64at(v.inode(ino).unwrap(), 16), 65536);
    assert_eq!(ctl(&mut v, 43, &[grand, 1, u64::MAX, 0, 0, 0]), 0);
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, ino, 65536, data.as_ptr(), data.len(), 1) },
        8192
    );
    assert_eq!(ctl(&mut v, 41, &[0, src, b]), 0);
    assert_eq!(
        unsafe { subvolume::a20_btrfs_destroy_root(&mut v, root, b"snap".as_ptr(), 4, 2) },
        0
    );
    assert_eq!(usage(&v, b), (0, 0));
    assert_eq!(usage(&v, src), usage(&v, grand));
    assert_eq!(ctl(&mut v, 42, &[0, b]), 0);
}

#[test]
fn simple_quota_ownership() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mount = || {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            true,
            b"",
        )
        .unwrap()
    };
    let mut v = mount();
    let root = v.rootino;
    let top = v.fsid;
    let ctl = |v: &mut Volume, cmd, args: &[u64]| unsafe {
        quota::a20_btrfs_quota(v, root, cmd, args.as_ptr(), args.len())
    };
    let usage = |v: &Volume, id| {
        let data = v.t.quota.as_ref()?.require(Key(0, 242, id), 40).ok()?;
        if quota::simple(v.t.quota.as_ref()).unwrap() {
            assert_eq!(u64at(data, 8), u64at(data, 24));
        }
        Some(u64at(data, 8))
    };
    let create = |v: &mut Volume, name: &[u8], src: Option<u64>, uuid: u8| {
        v.enter(root).unwrap();
        let mut tx = Transaction::begin(v).unwrap();
        let id = tx
            .create_subvol(root, name, src, false, &[uuid; 16], 0, 0, 0o755, 1, None)
            .unwrap();
        tx.commit(v).unwrap();
        id
    };
    let handle =
        |v: &mut Volume, tree, ino| v.handle(subvolume::Object { tree, ino, stub: 0 }).unwrap();
    let missing = v.t.quota.is_none();
    assert_eq!(ctl(&mut v, 40, &[4, 0]), 0);
    if missing {
        assert_eq!(usage(&v, top), Some(0));
    }
    assert!(quota::simple(v.t.quota.as_ref()).unwrap());
    assert_eq!(ctl(&mut v, 44, &[0]), -22);
    let parent = (1 << 48) + 77;
    assert_eq!(ctl(&mut v, 42, &[1, parent]), 0);
    assert_eq!(ctl(&mut v, 41, &[1, top, parent]), 0);
    let owner = create(&mut v, b"owner", None, 81);
    let mut file = 0;
    let dir = handle(&mut v, owner, 256);
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                dir,
                b"data".as_ptr(),
                4,
                0o100644,
                0,
                0,
                1,
                &mut file,
            )
        },
        0
    );
    let data = [17u8; 65536];
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, file, 0, data.as_ptr(), data.len(), 3) },
        65536
    );
    let owned = usage(&v, owner).unwrap();
    let copy = create(&mut v, b"copy", Some(owner), 82);
    assert_eq!(usage(&v, owner), Some(owned));
    let copy_bytes = usage(&v, copy).unwrap();
    assert_eq!(owned, copy_bytes + 65536);
    let expected = usage(&v, top).unwrap() + owned + copy_bytes;
    assert_eq!(usage(&v, parent), Some(expected));
    assert_eq!(ctl(&mut v, 43, &[parent, 1, expected, 0, 0, 0]), 0);
    let ino = v.object(file).unwrap().ino;
    let copy_file = handle(&mut v, copy, ino);
    let generation = u64at(&v.d.sb, 72);
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, copy_file, 0, data.as_ptr(), data.len(), 4) },
        -122
    );
    assert_eq!(u64at(&v.d.sb, 72), generation);
    assert_eq!(ctl(&mut v, 43, &[parent, 1, u64::MAX, 0, 0, 0]), 0);
    assert_eq!(
        unsafe { subvolume::a20_btrfs_destroy_root(&mut v, root, b"owner".as_ptr(), 5, 5) },
        0
    );
    assert_eq!(usage(&v, owner), Some(65536));
    assert_eq!(ctl(&mut v, 42, &[0, owner]), -16);
    drop(v);
    let mut v = mount();
    assert_eq!(usage(&v, owner), Some(65536));
    v.activate(copy).unwrap();
    let ino = name::find(&v.t.fs, 256, b"data").unwrap().0;
    let copy_file = handle(&mut v, copy, ino);
    assert_eq!(a20_btrfs_truncate(&mut v, copy_file, 0, 6), 0);
    assert_eq!(usage(&v, owner), None);
    assert_eq!(usage(&v, copy), Some(copy_bytes));
    // Disable while owner refs exist, consume them in full and disabled modes,
    // and start a new simple epoch without charging old extents.
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, copy_file, 0, data.as_ptr(), data.len(), 7) },
        65536
    );
    assert_eq!(ctl(&mut v, 40, &[2, 0]), 0);
    assert_eq!(ctl(&mut v, 40, &[1, 0]), 0);
    assert!(!quota::simple(v.t.quota.as_ref()).unwrap());
    let other = create(&mut v, b"other", Some(copy), 83);
    assert!(usage(&v, other).unwrap() >= 65536);
    assert_eq!(ctl(&mut v, 40, &[2, 0]), 0);
    assert_eq!(a20_btrfs_truncate(&mut v, copy_file, 0, 8), 0);
    assert_eq!(ctl(&mut v, 40, &[4, 0]), 0);
    let old_file = handle(&mut v, other, ino);
    assert_eq!(a20_btrfs_truncate(&mut v, old_file, 0, 9), 0);
    assert_eq!(usage(&v, other), Some(v.d.node as u64));
    assert_eq!(usage(&v, copy), Some(0));
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, old_file, 0, data.as_ptr(), data.len(), 10) },
        65536
    );
    let snapshot = create(&mut v, b"final", Some(other), 84);
    assert_eq!(usage(&v, other), Some(65536 + v.d.node as u64));
    assert_eq!(usage(&v, snapshot), Some(v.d.node as u64));
    // A lower-numbered clone outlives the highest-numbered subvolume.
    // Remount must not reuse an ID while it still owns the clone's data.
    let donor = create(&mut v, b"donor", None, 85);
    let dir = handle(&mut v, donor, 256);
    let mut shared = 0;
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                dir,
                b"shared".as_ptr(),
                6,
                0o100644,
                0,
                0,
                11,
                &mut shared,
            )
        },
        0
    );
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, shared, 0, data.as_ptr(), data.len(), 11) },
        65536
    );
    v.clone_range(shared, 0, copy_file, 0, 65536, 12, false)
        .unwrap();
    assert_eq!(
        unsafe { subvolume::a20_btrfs_destroy_root(&mut v, root, b"donor".as_ptr(), 5, 13) },
        0
    );
    assert_eq!(usage(&v, donor), Some(65536));
    drop(v);
    let mut v = mount();
    assert!(create(&mut v, b"later", None, 86) > donor);
    assert_eq!(usage(&v, donor), Some(65536));
}

#[test]
fn compressed_extents_and_snapshot() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let opts = std::format!("compress={}", env::var("BTRFS_TEST_CODEC").unwrap());
    let mut v = Volume::mount(
        &f as *const File as *mut c_void,
        f.metadata().unwrap().len(),
        true,
        opts.as_bytes(),
    )
    .unwrap();
    let root = v.rootino;
    let id = v.fsid;
    let lookup = |v: &Volume, name: &[u8]| name::find(&v.t.fs, root, name).unwrap().0;
    let large = lookup(&v, b"large");
    let small = lookup(&v, b"small");
    let pat = b"0123456789abcdef";
    for (ino, len) in [(large, 400123), (small, 1200)] {
        let mut buf = std::vec![0;len];
        assert_eq!(v.read_file(ino, 0, &mut buf), Ok(len));
        assert!(buf.iter().enumerate().all(|(i, b)| *b == pat[i % 16]));
    }
    let mut tx = Transaction::begin(&v).unwrap();
    let snapshot = tx
        .create_subvol(
            root,
            b"saved",
            Some(id),
            true,
            &[42; 16],
            0,
            0,
            0o755,
            1,
            None,
        )
        .unwrap();
    tx.commit(&mut v).unwrap();
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, large, 131066, b"cross boundary".as_ptr(), 14, 2) },
        14
    );
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, small, 9000, b"tail".as_ptr(), 4, 3) },
        4
    );
    let mut buf = std::vec![0;400123];
    assert_eq!(v.read_file(large, 0, &mut buf), Ok(400123));
    assert_eq!(&buf[131066..131080], b"cross boundary");
    let mut buf = std::vec![0;9004];
    assert_eq!(v.read_file(small, 0, &mut buf), Ok(9004));
    assert_eq!(&buf[..16], pat);
    assert!(buf[1200..9000].iter().all(|b| *b == 0));
    assert_eq!(&buf[9000..], b"tail");
    let i = v.t.fs.require(Key(large, 108, 0), 53).unwrap();
    assert_eq!(i[16], v.compression.kind);
    assert!(u64at(i, 29) < u64at(i, 8));
    v.activate(snapshot).unwrap();
    assert_eq!(v.read_file(large, 131066, &mut buf[..14]), Ok(14));
    assert_ne!(&buf[..14], b"cross boundary");
}

#[test]
fn metadata_survives_snapshot() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mount = || {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            true,
            b"",
        )
        .unwrap()
    };
    let mut v = mount();
    let root = v.rootino;
    let data = name::find(&v.t.fs, root, b"data").unwrap().0;
    let xset = |v: &mut Volume, ino, n: &[u8], val: &[u8], flag| unsafe {
        metadata::a20_btrfs_xattr(
            v,
            ino,
            1,
            n.as_ptr(),
            n.len(),
            val.as_ptr() as *mut u8,
            val.len(),
            flag,
            10,
        )
    };
    assert_eq!(xset(&mut v, data, b"user.saved", b"before", 2), -61);
    assert_eq!(xset(&mut v, data, b"user.saved", b"before", 1), 0);
    assert_eq!(xset(&mut v, data, b"user.saved", b"dup", 1), -17);
    assert_eq!(
        unsafe {
            metadata::a20_btrfs_symlink(
                &mut v,
                root,
                b"sym".as_ptr(),
                3,
                b"data".as_ptr(),
                4,
                0,
                0,
                2,
            )
        },
        0
    );
    assert_eq!(
        unsafe { metadata::a20_btrfs_link(&mut v, root, b"alias".as_ptr(), 5, data, 3) },
        0
    );
    let times = [7200, 1, 8100, 2, 9900, 3];
    assert_eq!(
        unsafe { metadata::a20_btrfs_setattr(&mut v, data, 0o6750, 1000, 123, times.as_ptr(), 7) },
        0
    );
    assert_eq!(u32at(v.inode(data).unwrap(), 52), 0o100750);
    let mut tx = Transaction::begin(&v).unwrap();
    tx.create_subvol(
        root,
        b"before",
        Some(v.fsid),
        true,
        &[9; 16],
        0,
        0,
        0o755,
        3,
        None,
    )
    .unwrap();
    tx.commit(&mut v).unwrap();
    assert_eq!(xset(&mut v, data, b"user.saved", b"after", 2), 0);
    assert_eq!(
        unsafe { a20_btrfs_remove(&mut v, root, b"alias".as_ptr(), 5, 0, 0, 4) },
        0
    );
    assert_eq!(u32at(v.inode(data).unwrap(), 40), 1);
    let mut v = mount();
    assert_eq!(xset(&mut v, root, b"btrfs.compression", b"zstd", 0), 0);
    let mut ino = 0;
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                root,
                b"inherited".as_ptr(),
                9,
                0o100644,
                0,
                0,
                5,
                &mut ino,
            )
        },
        0
    );
    let bytes = [1u8; 16384];
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, ino, 0, bytes.as_ptr(), bytes.len(), 6) },
        16384
    );
    assert_eq!(v.t.fs.require(Key(ino, 108, 0), 53).unwrap()[16], 3);
    for handle in [root, ino] {
        let property = b"btrfs.compression";
        assert_eq!(
            unsafe {
                metadata::a20_btrfs_xattr(
                    &mut v,
                    handle,
                    3,
                    property.as_ptr(),
                    property.len(),
                    core::ptr::null_mut(),
                    0,
                    0,
                    7,
                )
            },
            0
        );
    }
    v.activate(256).unwrap();
    assert_eq!(u32at(v.inode(data).unwrap(), 40), 2);
    assert_eq!(name::find(&v.t.fs, root, b"alias").unwrap().0, data);
    let inode = v.inode(data).unwrap();
    assert_eq!(
        (
            u32at(inode, 44),
            u32at(inode, 48),
            u64at(inode, 112),
            u32at(inode, 144)
        ),
        (1000, 123, 7200, 2)
    );
}

/// Both source and destination span multiple sectors of a single physical
/// extent. Verify the on-disk references and the independently mutable bytes.
#[test]
fn clone_ranges_and_holes() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mount = || {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            true,
            b"compress=zstd",
        )
        .unwrap()
    };
    let mut v = mount();
    let root = v.rootino;
    let create = |v: &mut Volume, name: &[u8]| {
        let mut ino = 0;
        assert_eq!(
            unsafe {
                a20_btrfs_create(
                    v,
                    root,
                    name.as_ptr(),
                    name.len(),
                    0o106750,
                    1000,
                    1000,
                    1,
                    &mut ino,
                )
            },
            0
        );
        ino
    };
    let write = |v: &mut Volume, ino, off, p: &[u8]| {
        assert_eq!(
            unsafe { a20_btrfs_write(v, ino, off, p.as_ptr(), p.len(), 1) },
            p.len() as i32
        );
    };
    let read = |v: &mut Volume, ino| {
        let raw = v.enter(ino).unwrap();
        let size = u64at(v.inode(raw).unwrap(), 16) as usize;
        let mut p = std::vec![0; size];
        assert_eq!(v.read_file(raw, 0, &mut p), Ok(size));
        p
    };
    let addr = |v: &Volume, ino, off| {
        let item = v.t.fs.require(Key(ino, 108, off), 53).unwrap();
        (u64at(item, 21), u64at(item, 37), u64at(item, 45))
    };
    let src = create(&mut v, b"source");
    let dst = create(&mut v, b"target");
    let sparse = create(&mut v, b"sparse");
    let small = create(&mut v, b"small");
    let sec = v.d.sector;
    let n = sec as u64;
    let data: std::vec::Vec<u8> = (0..8 * sec).map(|i| b'A' + (i / sec) as u8).collect();
    write(&mut v, src, 0, &data);
    write(&mut v, dst, 0, &std::vec![b'x'; 6*sec]);
    let (src_disk, _, _) = addr(&v, src, 0);
    let (dst_disk, _, _) = addr(&v, dst, 0);
    assert_eq!(v.t.fs.require(Key(src, 108, 0), 53).unwrap()[16], 3);
    assert_eq!(v.clone_range(src, n, dst, 2 * n, 2 * n, 2, true), Ok(()));
    assert_eq!(addr(&v, dst, 0), (dst_disk, 0, 2 * n));
    assert_eq!(addr(&v, dst, 2 * n), (src_disk, n, 2 * n));
    assert_eq!(addr(&v, dst, 4 * n), (dst_disk, 4 * n, 2 * n));
    assert_eq!(u32at(v.inode(dst).unwrap(), 52) & 0o6000, 0);
    let mut expected = std::vec![b'x'; 6*sec];
    expected[2 * sec..4 * sec].copy_from_slice(&data[sec..3 * sec]);
    assert_eq!(read(&mut v, dst), expected);
    // Share the same extent a second time at a distinct file offset.
    assert_eq!(
        v.clone_range(dst, 2 * n, dst, 4 * n, 2 * n, 3, false),
        Ok(())
    );
    expected.copy_within(2 * sec..4 * sec, 4 * sec);
    assert_eq!(
        v.clone_range(dst, 2 * n, dst, 3 * n, 2 * n, 3, false),
        Err(-22)
    );
    assert_eq!(v.clone_range(src, 1, dst, 0, n, 3, false), Err(-22));
    assert_eq!(v.clone_range(src, 0, dst, 0, n + 1, 3, false), Err(-22));
    assert_eq!(v.clone_range(src, 8 * n, dst, 0, n, 3, false), Err(-22));
    assert_eq!(v.clone_range(src, 8 * n, dst, 0, 0, 3, false), Ok(()));
    write(&mut v, src, n + 12, b"changed");
    assert_eq!(read(&mut v, dst), expected);
    write(&mut v, sparse, 2 * n, b"end");
    assert_eq!(v.clone_range(sparse, 0, dst, 0, 2 * n, 4, false), Ok(()));
    expected[..2 * sec].fill(0);
    assert_eq!(v.clone_range(sparse, 2 * n, dst, 0, 0, 4, false), Err(-22));
    assert_eq!(v.clone_range(sparse, 0, dst, 6 * n, 0, 4, false), Ok(()));
    expected.resize(8 * sec, 0);
    expected.extend_from_slice(b"end");
    assert_eq!(read(&mut v, dst), expected);
    write(&mut v, small, 0, b"inline");
    let tiny = create(&mut v, b"tiny");
    assert_eq!(v.clone_range(small, 0, tiny, 0, 0, 4, false), Ok(()));
    assert_eq!(v.t.fs.require(Key(tiny, 108, 0), 21).unwrap()[20], 0);
    assert_eq!(read(&mut v, tiny), b"inline");
    let copied = create(&mut v, b"inline_copy");
    write(&mut v, copied, 0, b"prefix");
    assert_eq!(v.clone_range(small, 0, copied, 2 * n, 0, 4, false), Ok(()));
    let mut inline = std::vec![0;2*sec];
    inline[..6].copy_from_slice(b"prefix");
    inline.extend_from_slice(b"inline");
    assert_eq!(read(&mut v, copied), inline);

    let mut tx = Transaction::begin(&v).unwrap();
    let snap = tx
        .create_subvol(
            root,
            b"archive",
            Some(v.fsid),
            true,
            &[17; 16],
            0,
            0,
            0o755,
            5,
            None,
        )
        .unwrap();
    tx.commit(&mut v).unwrap();
    let saved = v
        .handle(subvolume::Object {
            tree: snap,
            ino: dst,
            stub: 0,
        })
        .unwrap();
    assert_eq!(v.clone_range(src, 0, saved, 0, n, 5, false), Err(-30));
    assert_eq!(v.clone_range(saved, 0, src, 0, 0, 5, false), Ok(()));
    assert_eq!(read(&mut v, src), expected);
    // The compressed, sliced mappings are still shared with the read-only root.
    // A failed conversion must leave all of them readable under the old policy.
    let generation = u64at(&v.d.sb, 72);
    FAIL_WRITE_NUMBER.store(1, Ordering::Relaxed);
    assert_eq!(metadata::a20_btrfs_receive_fileattr(&mut v, src, 3, 1, 6), EIO);
    assert_eq!(u64at(&v.d.sb, 72), generation);
    assert_eq!(u64at(v.inode(src).unwrap(), 64) & 3, 0);
    assert_eq!(read(&mut v, src), expected);
    assert_eq!(metadata::a20_btrfs_receive_fileattr(&mut v, saved, 3, 1, 6), -30);
    for policy in [3, 1, 0] {
        assert_eq!(metadata::a20_btrfs_receive_fileattr(&mut v, src, policy, 1, 6), 0);
        assert_eq!(u64at(v.inode(src).unwrap(), 64) & 3, policy);
        let disk = addr(&v, src, 2 * n).0;
        let sum = file::sector_sum(&v.t.cs, disk, n, v.d.csum.size()).unwrap();
        assert_eq!(sum.is_none(), policy & 1 != 0);
        assert_eq!(read(&mut v, src), expected);
        assert_eq!(read(&mut v, saved), expected);
    }
    write(&mut v, dst, 2 * n + 3, b"mutated");
    drop(v);
    let mut v = mount();
    assert_eq!(read(&mut v, src), expected);
    expected[2 * sec + 3..2 * sec + 10].copy_from_slice(b"mutated");
    assert_eq!(read(&mut v, dst), expected);
    assert_eq!(read(&mut v, copied), inline);
}

#[test]
fn nocow_overwrites_and_preallocation() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mount = |options: &[u8], writable| {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            writable,
            options,
        )
        .unwrap()
    };
    let create = |v: &mut Volume, name: &[u8]| {
        let mut ino = 0;
        assert_eq!(
            unsafe {
                a20_btrfs_create(
                    v,
                    v.rootino,
                    name.as_ptr(),
                    name.len(),
                    0o100644,
                    0,
                    0,
                    1,
                    &mut ino,
                )
            },
            0
        );
        ino
    };
    let write = |v: &mut Volume, ino, off, data: &[u8]| unsafe {
        a20_btrfs_write(v, ino, off, data.as_ptr(), data.len(), 2)
    };
    let mapping = |v: &Volume, ino, pos| {
        let i =
            v.t.fs
                .items
                .iter()
                .rev()
                .find(|i| i.key.0 == ino && i.key.1 == 108 && i.key.2 <= pos)
                .unwrap();
        let e = file::Extent::parse(&i.data).unwrap();
        assert!(pos < i.key.2 + e.len && e.disk != 0);
        (e.disk + e.offset + (pos - i.key.2), e.kind)
    };
    let read = |v: &Volume, ino, expected: &[u8]| {
        let mut data = std::vec![0; expected.len()];
        assert_eq!(v.read_file(ino, 0, &mut data), Ok(data.len()));
        assert_eq!(data.as_slice(), expected);
    };
    let mut v = mount(b"compress=zstd,nodatacow", true);
    let src = create(&mut v, b"nocow-source");
    let clone = create(&mut v, b"nocow-clone");
    let sec = v.d.sector as u64;
    assert_eq!(u64at(v.inode(src).unwrap(), 64) & 3, 3);
    let mut expected: std::vec::Vec<_> = (0..131072).map(|i| (i % 251) as u8).collect();
    assert_eq!(write(&mut v, src, 0, &expected), expected.len() as i32);
    let base = mapping(&v, src, 0).0;
    let tail = mapping(&v, src, 65536).0;
    assert_eq!(write(&mut v, src, sec - 1, b"ABCD"), 4);
    expected[sec as usize - 1..sec as usize + 3].copy_from_slice(b"ABCD");
    assert_eq!(mapping(&v, src, 0).0, base);
    read(&v, src, &expected);

    // Fail the final mirror of the second write after the first range was changed.
    let chunk = v.d.mapping(tail, v.d.sector).unwrap();
    let (_, physical, _) = chunk.location(&v.d, tail, chunk.copies - 1);
    FAIL_WRITE_AT.store(physical, Ordering::Relaxed);
    assert_eq!(write(&mut v, src, 0, &std::vec![0xaa; expected.len()]), EIO);
    assert_eq!(FAIL_WRITE_AT.load(Ordering::Relaxed), u64::MAX);
    assert!(!v.failed);
    drop(v);
    let mut v = mount(b"nodatacow", true);
    read(&v, src, &expected);
    let mut tx = Transaction::begin(&v).unwrap();
    tx.create_subvol(
        v.rootino,
        b"nocow-saved",
        Some(v.fsid),
        true,
        &[122; 16],
        0,
        0,
        0o755,
        3,
        None,
    )
    .unwrap();
    tx.commit(&mut v).unwrap();
    let snapshot_data = expected.clone();
    assert_eq!(write(&mut v, src, sec + 10, b"private"), 7);
    let private = mapping(&v, src, sec).0;
    assert_ne!(private, base + sec);
    assert_eq!(mapping(&v, src, 2 * sec).0, base + 2 * sec);
    assert_eq!(write(&mut v, src, sec + 10, b"updated"), 7);
    assert_eq!(mapping(&v, src, sec).0, private);
    expected[sec as usize + 10..sec as usize + 17].copy_from_slice(b"updated");
    v.clone_range(src, sec, clone, 0, sec, 4, false).unwrap();
    assert_eq!(mapping(&v, clone, 0).0, private);
    assert_eq!(write(&mut v, clone, 1, b"CLONE"), 5);
    assert_ne!(mapping(&v, clone, 0).0, private);
    read(&v, src, &expected);
    drop(v);
    read(&mount(b"subvol=nocow-saved", false), src, &snapshot_data);

    // A lost size update can leave initialized bytes in the last physical
    // sector past EOF. Subsequent growth must expose zeros, even after remount.
    let mut v = mount(b"nodatacow", true);
    let partial = create(&mut v, b"nocow-eof");
    let prefix = std::vec![0x31; sec as usize + 7];
    assert_eq!(write(&mut v, partial, 0, &prefix), prefix.len() as i32);
    FAIL_SUPER.store(true, Ordering::Relaxed);
    assert_eq!(write(&mut v, partial, sec + 9, b"hidden"), EIO);
    drop(v);
    let mut v = mount(b"nodatacow", true);
    assert_eq!(u64at(v.inode(partial).unwrap(), 16), prefix.len() as u64);
    assert_eq!(a20_btrfs_truncate(&mut v, partial, 3 * sec + 1, 6), 0);
    let mut grown = prefix;
    grown.resize((3 * sec + 1) as usize, 0);
    read(&v, partial, &grown);
    assert_eq!(u64at(v.inode(partial).unwrap(), 24), 2 * sec);
    drop(v);

    for (opt, name, flags) in [
        (&b"nodatacow"[..], &b"allocated-nocow"[..], 3),
        (b"nodatacow,datacow", b"allocated-nodatasum", 1),
        (b"nodatacow,compress=zstd", b"allocated-csum", 0),
    ] {
        let mut v = mount(opt, true);
        let ino = create(&mut v, name);
        assert_eq!(u64at(v.inode(ino).unwrap(), 64) & 3, flags);
        v.fallocate(ino, 1, 0, 8 * sec, 5, false).unwrap();
        let original = mapping(&v, ino, 0).0;
        assert_eq!(write(&mut v, ino, 2 * sec + 5, b"data"), 4);
        assert_eq!(mapping(&v, ino, 0), (original, 2));
        assert_eq!(mapping(&v, ino, 2 * sec), (original + 2 * sec, 1));
        assert_eq!(mapping(&v, ino, 3 * sec), (original + 3 * sec, 2));
        assert_eq!(write(&mut v, ino, 4 * sec + 7, b"more"), 4);
        assert_eq!(mapping(&v, ino, 4 * sec), (original + 4 * sec, 1));
        assert_eq!(
            file::sector_sum(&v.t.cs, original + 2 * sec, sec, v.d.csum.size())
                .unwrap()
                .is_some(),
            flags == 0
        );
        assert_eq!(u64at(v.inode(ino).unwrap(), 24), 8 * sec);
        assert_eq!(a20_btrfs_truncate(&mut v, ino, 7 * sec + 8, 7), 0);
        assert_eq!(mapping(&v, ino, 7 * sec).1, 2);
        assert_eq!(u64at(v.inode(ino).unwrap(), 24), 8 * sec);
        let mut expected = std::vec![0; (4*sec+11) as usize];
        expected[(2 * sec + 5) as usize..(2 * sec + 9) as usize].copy_from_slice(b"data");
        expected[(4 * sec + 7) as usize..].copy_from_slice(b"more");
        read(&v, ino, &expected);
    }
}

#[test]
fn grow_metadata_and_system() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mount = || {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            true,
            b"",
        )
        .unwrap()
    };
    let mut v = mount();
    let root = v.rootino;
    let old_chunks = v.d.chunks.len();
    let old_system_bytes = u32at(&v.d.sb, 160);
    let fill = |tx: &mut Transaction, kind| {
        // Model the old generation and outstanding reservations pinning all
        // remaining nodes. The new groups and their bootstrap array are real.
        loop {
            match tx.alloc.reserve(&tx.disk, tx.disk.node as u64, kind) {
                Ok(_) => (),
                Err(-28) => break,
                Err(e) => panic!("reservation failed: {e}"),
            }
        }
    };
    for fail in [true, false] {
        let mut tx = Transaction::begin(&v).unwrap();
        fill(&mut tx, 4);
        fill(&mut tx, 2);
        tx.create(root, b"after-growth", v.next_ino, 0o100644, 0, 0, 0, 1)
            .unwrap();
        if fail {
            FAIL_SUPER.store(true, Ordering::Relaxed);
        }
        let r = tx.commit(&mut v);
        drop(v);
        v = mount();
        if fail {
            assert_eq!(r, Err(-5));
            assert_eq!(v.d.chunks.len(), old_chunks);
            assert_eq!(name::find(&v.t.fs, root, b"after-growth").err(), Some(-2));
        } else {
            assert_eq!(r, Ok(()));
            assert_eq!(v.d.chunks.len(), old_chunks + 2);
        }
    }
    assert!(u32at(&v.d.sb, 160) > old_system_bytes);
    let sys_root = u64at(&v.d.sb, 88);
    let chunk = v.d.mapping(sys_root, v.d.node).unwrap();
    assert_ne!(chunk.flags & 2, 0);
    assert!(chunk.start >= v.d.chunks[old_chunks].start);
    let mut tx = Transaction::begin(&v).unwrap();
    fill(&mut tx, 4);
    tx.create_subvol(
        root,
        b"after-snapshot",
        Some(v.fsid),
        true,
        &[42; 16],
        0,
        0,
        0o755,
        2,
        None,
    )
    .unwrap();
    tx.commit(&mut v).unwrap();
    drop(v);
    let v = mount();
    assert_eq!(v.d.chunks.len(), old_chunks + 3);
    assert!(name::find(&v.t.fs, root, b"after-growth").is_ok());
}

/// Linux's in-place write into a preallocation creates initialized and
/// unwritten file mappings of one allocation, with a partial checksum range.
#[test]
fn imported_partial_preallocation() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mut v = Volume::mount(
        &f as *const File as *mut c_void,
        f.metadata().unwrap().len(),
        true,
        b"",
    )
    .unwrap();
    let root = v.rootino;
    let src = name::find(&v.t.fs, root, b"partly-allocated").unwrap().0;
    let initialized = v.t.fs.require(Key(src, 108, 8192), 53).unwrap();
    let disk = u64at(initialized, 21);
    assert_eq!(u64at(initialized, 29), 65536);
    assert_eq!(v.t.fs.require(Key(src, 108, 12288), 53).unwrap()[20], 2);
    let mut saved = 0;
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                root,
                b"written".as_ptr(),
                7,
                0o100644,
                0,
                0,
                9,
                &mut saved,
            )
        },
        0
    );
    assert_eq!(v.clone_range(src, 8192, saved, 0, 4096, 9, false), Ok(()));
    let mut hole = 0;
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                root,
                b"unwritten".as_ptr(),
                9,
                0o100644,
                0,
                0,
                9,
                &mut hole,
            )
        },
        0
    );
    assert_eq!(v.clone_range(src, 12288, hole, 0, 4096, 9, false), Ok(()));
    assert_eq!(a20_btrfs_truncate(&mut v, src, 0, 9), 0);
    let mut bytes = [0; 11];
    assert_eq!(v.read_file(saved, 0, &mut bytes), Ok(11));
    assert_eq!(&bytes, b"initialized");
    assert_eq!(a20_btrfs_truncate(&mut v, saved, 0, 9), 0);
    assert_eq!(v.read_file(hole, 0, &mut bytes), Ok(11));
    assert_eq!(bytes, [0; 11]);
    assert_eq!(a20_btrfs_truncate(&mut v, hole, 0, 9), 0);
    assert!(v.t.ext.pos(Key(disk, 168, 65536)).is_err());
    for entry in v.t.cs.items.iter().filter(|i| i.key.1 == EXTENT_CSUM) {
        let end = entry.key.2 + (entry.data.len() / v.d.csum.size() * v.d.sector) as u64;
        assert!(end <= disk || entry.key.2 >= disk + 65536);
    }
}

/// File-backed members in reverse discovery order. Use the on-disk chunk
/// table to locate a copy for the fault injection, then use ordinary reads.
#[test]
fn multi_device_snapshots() {
    let files: std::vec::Vec<_> = env::split_paths(&env::var_os("BTRFS_TEST_MEMBERS").unwrap())
        .map(|p| File::options().read(true).write(true).open(p).unwrap())
        .collect();
    let mut members: std::vec::Vec<_> = files
        .iter()
        .map(|f| Member {
            bc: f as *const File as *mut c_void,
            capacity: f.metadata().unwrap().len(),
        })
        .collect();
    assert_eq!(
        Volume::mount_members(&members[..1], true, b"").err(),
        Some(-19)
    );
    assert_eq!(
        Volume::mount_members(&[members[0], members[0]], true, b"").err(),
        Some(-22)
    );
    members.reverse();
    let mut v = Volume::mount_members(&members, true, b"").unwrap();
    assert_eq!(v.d.members.len(), files.len());
    let root = v.rootino;
    let mut ino = 0;
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                root,
                b"striped".as_ptr(),
                7,
                0o100644,
                0,
                0,
                1,
                &mut ino,
            )
        },
        0
    );
    let expected: std::vec::Vec<_> = (0..(840 * 1024 + 197))
        .map(|i| ((i * 73 + i / 251 + i / 65536) % 251) as u8)
        .collect();
    let mut tx = Transaction::begin(&v).unwrap();
    // The released old generation is still pinned while writing this one.
    for kind in [1, 4, 2] {
        while tx.alloc.reserve(&tx.disk, 65536, kind).is_ok() {}
        tx.grow_chunk(kind, 65536).unwrap();
    }
    tx.change_file(&v, ino, 0, Some(&expected), 2).unwrap();
    tx.commit(&mut v).unwrap();
    let mut tx = Transaction::begin(&v).unwrap();
    tx.create_subvol(
        root,
        b"saved",
        Some(v.fsid),
        true,
        &[23; 16],
        0,
        0,
        0o755,
        3,
        None,
    )
    .unwrap();
    tx.commit(&mut v).unwrap();
    let patch = b"changed on source";
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, ino, 65530, patch.as_ptr(), patch.len(), 4) },
        patch.len() as i32
    );
    drop(v);
    members.rotate_left(1);
    let v = Volume::mount_members(&members, false, b"subvol=saved").unwrap();
    let mut buffer = std::vec![0;expected.len()];
    assert_eq!(v.read_file(ino, 0, &mut buffer), Ok(expected.len()));
    assert_eq!(buffer, expected);
    let logical = u64at(v.t.fs.require(Key(ino, 108, 0), 53).unwrap(), 21);
    let c = v.d.mapping(logical, v.d.sector).unwrap();
    assert!(Volume::mount_members(&members[1..], true, b"").is_err());
    if matches!(c.flags & !7, 16 | 64 | 512 | 1024) {
        for missing in 0..members.len() {
            let remaining: std::vec::Vec<_> = members
                .iter()
                .enumerate()
                .filter_map(|(index, member)| (index != missing).then_some(*member))
                .collect();
            let partial =
                Volume::mount_members(&remaining, false, b"degraded,subvol=saved").unwrap();
            assert_eq!(partial.read_file(ino, 0, &mut buffer), Ok(expected.len()));
            assert_eq!(buffer, expected);
        }
        if c.copies == members.len() {
            let partial =
                Volume::mount_members(&members[..1], false, b"degraded,subvol=saved").unwrap();
            assert_eq!(partial.read_file(ino, 0, &mut buffer), Ok(expected.len()));
            assert_eq!(buffer, expected);
        }
    } else if c.flags & !7 == 8 {
        assert_eq!(
            Volume::mount_members(&members[1..], false, b"degraded").err(),
            Some(-19)
        );
    }
    if c.copies > 1 {
        let (dev, off, _) = c.location(&v.d, logical, 0);
        let f = unsafe { &*(v.d.members[dev].io.bc as *const File) };
        let mut byte = [0];
        f.read_exact_at(&mut byte, off).unwrap();
        f.write_all_at(&[!byte[0]], off).unwrap();
        assert_eq!(v.read_file(ino, 0, &mut buffer[..4096]), Ok(4096));
        assert_eq!(&buffer[..4096], &expected[..4096]);
        f.write_all_at(&byte, off).unwrap();
    }
    let v = Volume::mount_members(&members, false, b"").unwrap();
    assert_eq!(
        v.read_file(ino, 65530, &mut buffer[..patch.len()]),
        Ok(patch.len())
    );
    assert_eq!(&buffer[..patch.len()], patch);
    drop(v);
    let mut v = Volume::mount_members(&members, true, b"").unwrap();
    // Lose a primary superblock after another member has published the new generation.
    let create = |v: &mut Volume, name: &[u8]| {
        let mut id = 0;
        unsafe {
            a20_btrfs_create(
                v,
                root,
                name.as_ptr(),
                name.len(),
                0o100644,
                0,
                0,
                5,
                &mut id,
            )
        }
    };
    FAIL_MEMBER_SUPER.store(members[1].bc.cast(), Ordering::Relaxed);
    assert_eq!(create(&mut v, b"checkpoint"), EIO);
    assert!(v.failed);
    drop(v);
    members.swap(0, 1);
    let mut v = Volume::mount_members(&members, true, b"").unwrap();
    assert!(name::find(&v.t.fs, root, b"checkpoint").is_ok());
    assert_eq!(create(&mut v, b"recovered"), 0);
    drop(v);
    let f = unsafe { &*(members[0].bc as *const File) };
    let mut saved = [0; 4096];
    f.read_exact_at(&mut saved, MIRRORS[0]).unwrap();
    let mut damaged = saved;
    put16(&mut damaged, 196, u16::MAX);
    f.write_all_at(&damaged, MIRRORS[0]).unwrap();
    let backup = Volume::mount_members(&members, false, b"subvol=saved").unwrap();
    assert_eq!(backup.read_file(ino, 0, &mut buffer), Ok(expected.len()));
    assert_eq!(buffer, expected);
    drop(backup);
    // An interrupted log publication may leave matching transaction roots
    // but different log pointers. Recovery mode reads only the committed roots.
    let mut with_log = saved;
    put64(&mut with_log, 96, u64at(&saved, 80));
    Checksum::from_super(&saved).unwrap().seal(&mut with_log);
    f.write_all_at(&with_log, MIRRORS[0]).unwrap();
    assert!(Volume::mount_members(&members, true, b"").is_err());
    let rescued = Volume::mount_members(&members, false, b"nologreplay,subvol=saved").unwrap();
    assert_eq!(rescued.read_file(ino, 0, &mut buffer), Ok(expected.len()));
    assert_eq!(buffer, expected);
    f.write_all_at(&saved, MIRRORS[0]).unwrap();
}

/// Linux fsynced a new value to the tree log after committing the snapshot.
/// The read-only descriptor also catches accidental writes to the volume.
#[test]
fn readonly_pending_tree_log() {
    let f = File::open(env::var("BTRFS_TEST_IMAGE").unwrap()).unwrap();
    let mount = |rw, opts: &[u8]| {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            rw,
            opts,
        )
    };
    let member = Member {
        bc: &f as *const File as *mut c_void,
        capacity: f.metadata().unwrap().len(),
    };
    assert_eq!(
        Volume::mount_devices(&[member], false, false, b"").err(),
        Some(-30)
    );
    assert_eq!(mount(false, b"").err(), Some(EIO));
    assert_eq!(mount(true, b"nologreplay").err(), Some(-22));
    for option in [
        &b"nologreplay,subvol=live"[..],
        b"norecovery,subvol=saved",
        b"rescue=nologreplay,subvol=saved",
    ] {
        let v = mount(false, option).unwrap();
        assert_ne!(u64at(&v.d.sb, 96), 0);
        let (ino, _, _) = name::find(&v.t.fs, v.rootino, b"message").unwrap();
        let mut data = [0; 32];
        assert_eq!(v.read_file(ino, 0, &mut data), Ok(10));
        assert_eq!(&data[..10], b"committed\n");
    }
}

/// A Linux fsync log can describe several subvolumes. Failed publication
/// must leave the old roots and the entire replay input available for a retry.
#[test]
fn replay_pending_tree_log() {
    let paths = env::var_os("BTRFS_TEST_MEMBERS")
        .or_else(|| env::var_os("BTRFS_TEST_IMAGE"))
        .unwrap();
    let files: std::vec::Vec<_> = env::split_paths(&paths)
        .map(|p| File::options().read(true).write(true).open(p).unwrap())
        .collect();
    let members: std::vec::Vec<_> = files
        .iter()
        .map(|f| Member {
            bc: f as *const File as *mut c_void,
            capacity: f.metadata().unwrap().len(),
        })
        .collect();
    let mount = |rw, opts: &[u8]| {
        let mut options = opts.to_vec();
        if env::var_os("BTRFS_TEST_DEGRADED").is_some() {
            options.extend_from_slice(b",degraded");
        }
        Volume::mount_members(&members, rw, &options)
    };
    assert_eq!(mount(false, b"subvolid=bad").err(), Some(-22));
    let old = mount(false, b"nologreplay").unwrap();
    let generation = u64at(&old.d.sb, 72);
    let log = u64at(&old.d.sb, 96);
    assert_ne!(log, 0);
    assert!(name::find(&old.t.fs, old.rootino, b"marker").is_err());
    drop(old);
    for point in [1, 0] {
        if point == 0 {
            FAIL_SUPER.store(true, Ordering::Relaxed);
        } else {
            FAIL_WRITE_NUMBER.store(point, Ordering::Relaxed);
        }
        assert_eq!(mount(false, b"subvol=saved").err(), Some(EIO));
        let v = mount(false, b"norecovery").unwrap();
        assert_eq!(u64at(&v.d.sb, 72), generation);
        assert_eq!(u64at(&v.d.sb, 96), log);
        assert!(name::find(&v.t.fs, v.rootino, b"marker").is_err());
    }
    let saved = mount(false, b"subvol=saved").unwrap();
    assert!(saved.readonly && saved.subvol_readonly);
    assert_eq!(u64at(&saved.d.sb, 72), generation + 1);
    assert_eq!(u64at(&saved.d.sb, 96), 0);
    assert_eq!(Transaction::begin(&saved).err(), Some(-30));
    let message = name::find(&saved.t.fs, saved.rootino, b"message")
        .unwrap()
        .0;
    let mut data = [0; 32];
    assert_eq!(saved.read_file(message, 0, &mut data), Ok(10));
    assert_eq!(&data[..10], b"committed\n");
    drop(saved);
    let live = mount(true, b"subvol=live").unwrap();
    let message = name::find(&live.t.fs, live.rootino, b"message").unwrap().0;
    let count = live.read_file(message, 0, &mut data).unwrap();
    assert_ne!(&data[..count], b"committed\n");
    drop(live);
    let top = mount(false, b"subvolid=5").unwrap();
    assert_eq!(u64at(&top.d.sb, 72), generation + 1);
    let marker = name::find(&top.t.fs, top.rootino, b"marker").unwrap().0;
    assert!(top.read_file(marker, 0, &mut data).unwrap() > 0);
}

#[test]
fn fallocate_and_snapshots() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mount = |rw, opts: &[u8]| {
        Volume::mount(
            &f as *const File as *mut c_void,
            f.metadata().unwrap().len(),
            rw,
            opts,
        )
        .unwrap()
    };
    let mut v = mount(true, b"");
    let root = v.rootino;
    let mut ino = 0;
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                root,
                b"ranges".as_ptr(),
                6,
                0o100644,
                0,
                0,
                1,
                &mut ino,
            )
        },
        0
    );
    let original: std::vec::Vec<u8> = (0..32768u32).map(|n| (n % 251) as u8).collect();
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, ino, 0, original.as_ptr(), original.len(), 2) },
        32768
    );
    let mut tx = Transaction::begin(&v).unwrap();
    tx.create_subvol(
        root,
        b"saved",
        Some(v.fsid),
        true,
        &[47; 16],
        0,
        0,
        0o755,
        3,
        None,
    )
    .unwrap();
    tx.commit(&mut v).unwrap();
    assert_eq!(v.fallocate(ino, 1, 65536, 12288, 4, false), Ok(()));
    assert_eq!(u64at(v.inode(ino).unwrap(), 16), 32768);
    assert_eq!(u64at(v.inode(ino).unwrap(), 24), 32768 + 12288);
    assert_eq!(v.t.fs.require(Key(ino, 108, 65536), 53).unwrap()[20], 2);
    assert_eq!(v.fallocate(ino, 3, 501, 24343, 5, false), Ok(()));
    let mut expected = original.clone();
    expected[501..24844].fill(0);
    let mut bytes = std::vec![0;32768];
    assert_eq!(v.read_file(ino, 0, &mut bytes), Ok(bytes.len()));
    assert_eq!(bytes, expected);
    assert_eq!(u64at(v.inode(ino).unwrap(), 24), 32768 + 12288 - 5 * 4096);
    assert_eq!(v.fallocate(ino, 16, 30391, 48888, 6, false), Ok(()));
    expected.resize(30391 + 48888, 0);
    expected[30391..].fill(0);
    assert_eq!(v.fallocate(ino, 0, 24576, 14400, 7, false), Ok(()));
    drop(v);
    let v = mount(false, b"");
    bytes.resize(expected.len(), 0xff);
    assert_eq!(v.read_file(ino, 0, &mut bytes), Ok(bytes.len()));
    assert_eq!(bytes, expected);
    let v = mount(false, b"subvol=saved");
    assert_eq!(v.read_file(ino, 0, &mut bytes), Ok(original.len()));
    assert_eq!(&bytes[..original.len()], &original);
}

#[test]
fn online_device_add() {
    let files: std::vec::Vec<_> = env::split_paths(&env::var_os("BTRFS_TEST_MEMBERS").unwrap())
        .map(|p| File::options().read(true).write(true).open(p).unwrap())
        .collect();
    let members: std::vec::Vec<_> = files
        .iter()
        .map(|f| Member {
            bc: f as *const File as *mut c_void,
            capacity: f.metadata().unwrap().len(),
        })
        .collect();
    let [first, new] = members.as_slice() else {
        panic!("need source and blank disk")
    };
    let mut keep = 9;
    let add =
        |v: &mut Volume, m, keep: &mut i32| chunk::a20_btrfs_add_device(v, m, &[31; 16], keep);
    let mut ro = Volume::mount_members(&[*first], false, b"").unwrap();
    assert_eq!(add(&mut ro, new, &mut keep), -30);
    assert_eq!(keep, 0);
    drop(ro);
    let mut v = Volume::mount_members(&[*first], true, b"").unwrap();
    let old_capacity = v.d.capacity;
    let gen = u64at(&v.d.sb, 72) + 1;
    assert_eq!(add(&mut v, first, &mut keep), -17);
    files[1].write_all_at(b"not blank", 1024).unwrap();
    assert_eq!(add(&mut v, new, &mut keep), -17);
    files[1].write_all_at(&[0; 9], 1024).unwrap();
    // Failure to prepare the candidate cannot poison the original volume.
    FAIL_MEMBER_SUPER.store(new.bc.cast(), Ordering::Relaxed);
    assert_eq!(add(&mut v, new, &mut keep), EIO);
    assert_eq!(keep, 0);
    assert!(!v.failed);
    // Old member's primary fails. Its original device set still works, and
    // retry can recognize the prepared candidate without clearing the disk.
    FAIL_MEMBER_SUPER.store(first.bc.cast(), Ordering::Relaxed);
    assert_eq!(add(&mut v, new, &mut keep), EIO);
    assert_eq!(keep, 1);
    drop(v);
    let mut v = Volume::mount_members(&[*first], true, b"").unwrap();
    assert!(Volume::mount_members(&[*new], true, b"").is_err());
    // Once an old member commits, either device order assembles the new
    // generation even if the candidate only has its prepared primary.
    FAIL_MEMBER_GENERATION.store(gen, Ordering::Relaxed);
    FAIL_MEMBER_SUPER.store(new.bc.cast(), Ordering::Relaxed);
    assert_eq!(add(&mut v, new, &mut keep), EIO);
    assert_eq!(keep, 1);
    drop(v);
    FAIL_MEMBER_GENERATION.store(0, Ordering::Relaxed);
    assert!(Volume::mount_members(&[*first], true, b"").is_err());
    let mut v = Volume::mount_members(&[*new, *first], true, b"").unwrap();
    assert_eq!(v.d.capacity, old_capacity + new.capacity);
    assert_eq!(v.d.members[0].id(), 2);
    let mut tx = Transaction::begin(&v).unwrap();
    tx.grow_chunk(1, 1 << 20).unwrap();
    tx.commit(&mut v).unwrap();
    assert!(u64at(&v.d.members[0].item, 16) > 0);
    drop(v);
    let v = Volume::mount_members(&members, false, b"").unwrap();
    assert_eq!(v.d.members[1].id(), 2);
    assert!(u64at(&v.d.members[1].item, 16) > 0);
}

#[test]
fn remove_used_device() {
    let remove = |v: &mut Volume, id, bc, index: &mut usize| {
        evacuate::a20_btrfs_remove_device(v, id, bc, index, &core::sync::atomic::AtomicU32::new(1))
    };
    let files: std::vec::Vec<_> = env::split_paths(&env::var_os("BTRFS_TEST_MEMBERS").unwrap())
        .map(|p| File::options().read(true).write(true).open(p).unwrap())
        .collect();
    let mut members: std::vec::Vec<_> = files
        .iter()
        .map(|f| Member {
            bc: f as *const File as *mut c_void,
            capacity: f.metadata().unwrap().len(),
        })
        .collect();
    let mut v = Volume::mount_members(&members, true, b"").unwrap();
    let root = v.rootino;
    let mut ino = 0;
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                root,
                b"payload".as_ptr(),
                7,
                0o100644,
                0,
                0,
                1,
                &mut ino,
            )
        },
        0
    );
    let expected: std::vec::Vec<_> = (0..(1280 * 1024 + 3))
        .map(|i| ((i * 29 + i / 251) % 251) as u8)
        .collect();
    let mut tx = Transaction::begin(&v).unwrap();
    tx.change_file(&v, ino, 0, Some(&expected), 2).unwrap();
    tx.commit(&mut v).unwrap();
    let mut tx = Transaction::begin(&v).unwrap();
    tx.create_subvol(
        root,
        b"saved",
        Some(v.fsid),
        true,
        &[72; 16],
        0,
        0,
        0o755,
        3,
        None,
    )
    .unwrap();
    tx.commit(&mut v).unwrap();
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, ino, 0, b"new".as_ptr(), 3, 4) },
        3
    );
    // Choose a device that really holds a sector of the retained snapshot.
    let snap = Volume::mount_members(&members, false, b"subvol=saved").unwrap();
    let logical = u64at(snap.t.fs.require(Key(ino, 108, 0), 53).unwrap(), 21);
    let c = *snap.d.mapping(logical, snap.d.sector).unwrap();
    let (index, _, _) = c.location(&snap.d, logical, 0);
    let id = snap.d.members[index].id();
    let mut ro = snap;
    let mut detached = 0;
    assert_eq!(
        remove(&mut ro, id, core::ptr::null_mut(), &mut detached),
        -30
    );
    drop(ro);
    let check = |set: &[Member]| {
        let v = Volume::mount_members(set, false, b"subvol=saved").unwrap();
        let mut data = std::vec![0;expected.len()];
        assert_eq!(v.read_file(ino, 0, &mut data), Ok(expected.len()));
        assert_eq!(data, expected);
    };
    assert_eq!(
        evacuate::a20_btrfs_remove_device(
            &mut v,
            id,
            core::ptr::null_mut(),
            &mut detached,
            &core::sync::atomic::AtomicU32::new(2)
        ),
        -125
    );
    assert_eq!(detached, usize::MAX);
    // With two survivors the later primary can fail after the new generation
    // is durable on the first. Label erasure is a different failure boundary.
    if let Ok(fault) = env::var("BTRFS_REMOVE_FAULT") {
        let wipe = fault == "wipe";
        let fail = if wipe {
            index
        } else {
            (0..members.len()).filter(|&n| n != index).last().unwrap()
        };
        FAIL_MEMBER_SUPER.store(members[fail].bc.cast(), Ordering::Relaxed);
        assert_eq!(
            remove(&mut v, id, core::ptr::null_mut(), &mut detached),
            EIO
        );
        assert_eq!(detached, if wipe { index } else { usize::MAX });
        assert_eq!(v.failed, !wipe);
        drop(v);
        members.remove(index);
        members.reverse();
        check(&members);
        let mut v = Volume::mount_members(&members, true, b"").unwrap();
        assert_eq!(v.d.members.len(), 2);
        assert_eq!(
            unsafe { a20_btrfs_write(&mut v, ino, 0, b"end".as_ptr(), 3, 5) },
            3
        );
        drop(v);
        check(&members);
        return;
    }
    // Corrupt the logical byte consistently across all copies and parity. Its
    // independent data checksum must prevent publishing a new topology.
    v.d.write(logical, &[expected[0] ^ 255]).unwrap();
    assert_eq!(
        remove(&mut v, id, core::ptr::null_mut(), &mut detached),
        EIO
    );
    assert_eq!(detached, usize::MAX);
    assert!(!v.failed);
    v.d.write(logical, &expected[..1]).unwrap();
    // An interrupted first survivor super leaves the original layout recoverable.
    let other = if index == 0 { 1 } else { 0 };
    FAIL_MEMBER_SUPER.store(members[other].bc.cast(), Ordering::Relaxed);
    assert_eq!(
        remove(&mut v, id, core::ptr::null_mut(), &mut detached),
        EIO
    );
    assert!(v.failed);
    assert_eq!(detached, usize::MAX);
    drop(v);
    check(&members);
    let mut v = Volume::mount_members(&members, true, b"").unwrap();
    // Leave a corrupt mirror on a survivor. Its checksum must be repaired or
    // relocated from the good copy on the device about to be removed.
    if c.copies > 1 {
        let (dev, off, _) = c.location(&v.d, logical, 1);
        files[dev].write_all_at(&[expected[0] ^ 255], off).unwrap();
    }
    assert_eq!(remove(&mut v, 0, members[index].bc, &mut detached), 0);
    assert_eq!(detached, index);
    let moved = v.d.mapping(logical, v.d.sector).unwrap();
    for copy in 0..moved.copies {
        let (dev, off, _) = moved.location(&v.d, logical, copy);
        let mut b = [0u8; 1];
        unsafe { &*v.d.members[dev].io.bc.cast::<File>() }
            .read_exact_at(&mut b, off)
            .unwrap();
        assert_eq!(b, expected[..1]);
    }
    members.remove(index);
    assert_eq!(v.d.capacity, members.iter().map(|m| m.capacity).sum());
    assert!(!v.d.members.iter().any(|m| m.id() == id));
    for off in MIRRORS
        .into_iter()
        .filter(|&off| off + 4096 <= files[index].metadata().unwrap().len())
    {
        let mut buf = [0; 4096];
        files[index].read_exact_at(&mut buf, off).unwrap();
        assert!(buf.iter().all(|&x| x == 0));
    }
    assert_eq!(
        unsafe { a20_btrfs_write(&mut v, ino, 0, b"end".as_ptr(), 3, 5) },
        3
    );
    drop(v);
    members.reverse();
    check(&members);
    let v = Volume::mount_members(&members, false, b"").unwrap();
    let mut bytes = [0; 3];
    assert_eq!(v.read_file(ino, 0, &mut bytes), Ok(3));
    assert_eq!(&bytes, b"end");
}

#[test]
fn compact_device_removal() {
    let files: std::vec::Vec<_> = env::split_paths(&env::var_os("BTRFS_TEST_MEMBERS").unwrap())
        .map(|p| File::options().read(true).write(true).open(p).unwrap())
        .collect();
    let members: std::vec::Vec<_> = files
        .iter()
        .map(|f| Member {
            bc: f as *const File as *mut c_void,
            capacity: f.metadata().unwrap().len(),
        })
        .collect();
    let mut v = Volume::mount_members(&members[..1], true, b"").unwrap();
    let mut tx = Transaction::begin(&v).unwrap();
    tx.create_subvol(
        v.rootino,
        b"saved",
        Some(v.fsid),
        true,
        &[77; 16],
        0,
        0,
        0o755,
        1,
        None,
    )
    .unwrap();
    tx.commit(&mut v).unwrap();
    let mut keep = 0;
    assert_eq!(
        chunk::a20_btrfs_add_device(&mut v, &members[1], &[79; 16], &mut keep),
        0
    );
    assert_eq!(keep, 1);
    let mut detached = usize::MAX;
    assert_eq!(
        evacuate::a20_btrfs_remove_device(
            &mut v,
            1,
            core::ptr::null_mut(),
            &mut detached,
            &core::sync::atomic::AtomicU32::new(1)
        ),
        0
    );
    assert_eq!(detached, 0);
    drop(v);
    let v = Volume::mount_members(&members[1..], false, b"subvol=saved").unwrap();
    let ino = name::find(&v.t.fs, v.rootino, b"payload").unwrap().0;
    assert_eq!(u64at(v.inode(ino).unwrap(), 16), 4 << 20);
}

static TRANSIENT_SCRUB_READ: core::sync::atomic::AtomicU64 =
    core::sync::atomic::AtomicU64::new(u64::MAX);
unsafe extern "C" fn scrub_media(bc: *mut c_void, off: u64, out: *mut u8, n: usize) -> i32 {
    if TRANSIENT_SCRUB_READ
        .compare_exchange(off, u64::MAX, Ordering::Relaxed, Ordering::Relaxed)
        .is_ok()
    {
        return EIO;
    }
    bcache_read_bytes(&*bc.cast::<File>(), off, out, n)
}

/// Damage a physical copy used by the saved snapshot, including non-first
/// mirrors, rotating parity and a checksummed metadata block with a bad header.
#[test]
fn scrub_snapshot_copies() {
    let files: std::vec::Vec<_> = env::split_paths(&env::var_os("BTRFS_TEST_MEMBERS").unwrap())
        .map(|p| File::options().read(true).write(true).open(p).unwrap())
        .collect();
    let members: std::vec::Vec<_> = files
        .iter()
        .map(|f| Member {
            bc: f as *const File as *mut c_void,
            capacity: f.metadata().unwrap().len(),
        })
        .collect();
    let snap = Volume::mount_members(&members, false, b"subvol=saved").unwrap();
    let ino = name::find(&snap.t.fs, snap.rootino, b"striped").unwrap().0;
    let addr = u64at(snap.t.fs.require(Key(ino, 108, 0), 53).unwrap(), 21) + 65536;
    let tree = snap.t.fs.blocks[0].addr;
    drop(snap);
    let mut v = Volume::mount_members(&members, true, b"").unwrap();
    let ids: std::vec::Vec<_> = v.d.members.iter().map(Device::id).collect();
    let run = |v: &mut Volume, dev: usize, lo, end, readonly| {
        let mut p = scrub::Progress::default();
        let mut cursor = lo;
        loop {
            let rc = scrub::a20_btrfs_scrub_step(
                v,
                ids[dev],
                cursor,
                end,
                readonly,
                cursor == lo,
                scrub_media,
                &mut p,
            );
            assert!(rc >= 0, "scrub errno {rc}");
            if rc == 0 {
                return p;
            }
            assert!(p.last_physical > cursor);
            cursor = p.last_physical;
        }
    };
    let corrupt = |dev, off, size| {
        let f: &File = &files[dev];
        let mut data = std::vec![0;size];
        f.read_exact_at(&mut data, off).unwrap();
        f.write_all_at(&[data[0] ^ 0xff], off).unwrap();
        data
    };
    for dev in 0..ids.len() {
        let p = run(&mut v, dev, 0, u64::MAX, true);
        assert_eq!(
            p.read_errors + p.csum_errors + p.verify_errors + p.uncorrectable + p.super_errors,
            0,
            "{p:?}"
        );
    }
    for (logical, meta) in [(addr, false), (tree, true)] {
        let size = if meta { v.d.node } else { v.d.sector };
        let c = *v.d.mapping(logical, size).unwrap();
        for copy in 0..c.copies {
            let (dev, off, avail) = c.location(&v.d, logical, copy);
            assert!(avail >= size);
            let original = corrupt(dev, off, size);
            if meta {
                let mut bad = original.clone();
                let gen = u64at(&bad, 80);
                put64(&mut bad, 80, gen + 1);
                v.d.csum.seal(&mut bad);
                files[dev].write_all_at(&bad, off).unwrap();
            }
            let end = off + size as u64;
            let p = run(&mut v, dev, off, end, true);
            assert_eq!(p.csum_errors, (!meta) as u64);
            assert_eq!(p.verify_errors, meta as u64);
            assert_eq!(p.corrected, 0);
            let mut actual = original.clone();
            files[dev].read_exact_at(&mut actual, off).unwrap();
            assert_ne!(actual, original);
            let p = run(&mut v, dev, off, end, false);
            if c.copies > 1 || c.parity() > 0 {
                assert_eq!((p.corrected, p.uncorrectable), (1, 0), "{p:?}");
                files[dev].read_exact_at(&mut actual, off).unwrap();
                assert_eq!(original, actual);
            } else {
                assert_eq!((p.corrected, p.uncorrectable), (0, 1));
                files[dev].write_all_at(&original, off).unwrap();
            }
        }
    }
    let c = *v.d.mapping(addr, v.d.sector).unwrap();
    let sector = v.d.sector;
    let rel =
        (addr - c.start) / STRIPE_LEN / c.groups() * STRIPE_LEN + (addr - c.start) % STRIPE_LEN;
    for role in c.groups() as usize..c.count {
        if c.parity() == 0 {
            break;
        }
        let stripe = c.column(&v.d, rel, role);
        let off = stripe.offset + rel;
        let original = corrupt(stripe.dev, off, sector);
        let p = run(&mut v, stripe.dev, off, off + sector as u64, true);
        assert_eq!((p.verify_errors, p.corrected), (1, 0), "{p:?}");
        let p = run(&mut v, stripe.dev, off, off + sector as u64, false);
        assert_eq!((p.corrected, p.uncorrectable), (1, 0), "{p:?}");
        let mut actual = original.clone();
        files[stripe.dev].read_exact_at(&mut actual, off).unwrap();
        assert_eq!(actual, original);
    }
    let (dev, off, _) = c.location(&v.d, addr, 0);
    TRANSIENT_SCRUB_READ.store(off, Ordering::Relaxed);
    let p = run(&mut v, dev, off + 1, off + 2, true);
    assert_eq!((p.unverified, p.read_errors, p.corrected), (1, 0, 0));

    if c.copies > 1 || c.parity() > 0 {
        let original = corrupt(dev, off, sector);
        let mut p = scrub::Progress::default();
        FAIL_WRITE_AT.store(off, Ordering::Relaxed);
        assert_eq!(
            scrub::a20_btrfs_scrub_step(
                &mut v,
                ids[dev],
                off,
                off + sector as u64,
                false,
                true,
                scrub_media,
                &mut p
            ),
            EIO
        );
        assert!(v.failed);
        assert_eq!((p.uncorrectable, p.corrected), (1, 0));
        files[dev].write_all_at(&original, off).unwrap();
        v = Volume::mount_members(&members, true, b"").unwrap();
    }
    if c.copies > 1 {
        let mut damaged = std::vec::Vec::new();
        for copy in 0..c.copies {
            let (member, physical, _) = c.location(&v.d, addr, copy);
            damaged.push((member, physical, corrupt(member, physical, sector)));
        }
        let p = run(&mut v, dev, off, off + sector as u64, false);
        assert_eq!((p.csum_errors, p.uncorrectable, p.corrected), (1, 1, 0));
        for (member, physical, good) in damaged {
            files[member].write_all_at(&good, physical).unwrap();
        }
    }
    if c.groups() > 1 && c.copies == 2 {
        let boundary = c.start + ((addr - c.start) / STRIPE_LEN + 1) * STRIPE_LEN;
        let logical = boundary - sector as u64;
        let mut reference = std::vec![0;sector*2];
        v.d.read(logical, &mut reference, |_| true).unwrap();
        let mut damaged = std::vec::Vec::new();
        for (copy, at) in [(0, logical), (1, boundary)] {
            let (member, physical, _) = c.location(&v.d, at, copy);
            damaged.push((member, physical, corrupt(member, physical, sector)));
        }
        let mut recovered = std::vec![0;reference.len()];
        v.d.read_checked(logical, &mut recovered, None, true, |b| b == reference)
            .unwrap();
        for (member, physical, original) in damaged {
            files[member].write_all_at(&original, physical).unwrap();
        }
    }
    let off = MIRRORS[1];
    let label = corrupt(0, off, 4096);
    assert_eq!(run(&mut v, 0, off, off + 4096, true).super_errors, 1);
    let mut wrong_root = label.clone();
    wrong_root[80] ^= 0x20;
    v.d.csum.seal(&mut wrong_root);
    files[0].write_all_at(&wrong_root, off).unwrap();
    assert_eq!(run(&mut v, 0, 0, 4096, true).super_errors, 1);
    files[0].write_all_at(&label, off).unwrap();
}

/// Run after multi_device_snapshots. Use a stripe that backs the readonly
/// snapshot, so read-error and recovery checks exercise live user data.
#[test]
fn replace_snapshot_device() {
    use core::sync::atomic::AtomicU32;
    extern "C" fn now() -> u64 {
        101
    }
    let paths: std::vec::Vec<_> =
        env::split_paths(&env::var_os("BTRFS_TEST_MEMBERS").unwrap()).collect();
    let target_path = env::var_os("BTRFS_TEST_TARGET").unwrap();
    let open = |p: &std::path::Path| File::options().read(true).write(true).open(p).unwrap();
    let files: std::vec::Vec<_> = paths.iter().map(|p| open(p)).collect();
    let member = |f: &File| Member {
        bc: f as *const File as *mut c_void,
        capacity: f.metadata().unwrap().len(),
    };
    let mut members: std::vec::Vec<_> = files.iter().map(member).collect();
    let target = open(std::path::Path::new(&target_path));
    let spare = member(&target);
    let snap = Volume::mount_members(&members, false, b"subvol=saved").unwrap();
    let ino = name::find(&snap.t.fs, snap.rootino, b"striped").unwrap().0;
    let expected: std::vec::Vec<_> = (0..(840 * 1024 + 197))
        .map(|i| ((i * 73 + i / 251 + i / 65536) % 251) as u8)
        .collect();
    let check = |set: &[Member]| {
        let snap = Volume::mount_members(set, false, b"subvol=saved").unwrap();
        let mut data = std::vec![0;expected.len()];
        assert_eq!(snap.read_file(ino, 0, &mut data), Ok(expected.len()));
        assert_eq!(data, expected);
    };
    let logical = u64at(snap.t.fs.require(Key(ino, 108, 0), 53).unwrap(), 21);
    let c = snap.d.mapping(logical, snap.d.sector).unwrap();
    let (src, off, _) = c.location(&snap.d, logical, 0);
    let has_parity = c.parity() != 0;
    let single_copy = c.copies == 1 && !has_parity;
    let id = snap.d.members[src].id();
    let identity = snap.d.members[src].item;
    let run = |v: &mut Volume, target: Member, phase: u32| {
        let counters = replace::Counters {
            progress: AtomicU32::new(0),
            write_errors: AtomicU32::new(0),
            read_errors: AtomicU32::new(0),
        };
        let mut index = 0;
        let mut keep = 0;
        let rc = replace::a20_btrfs_replace_device(
            v,
            id,
            core::ptr::null_mut(),
            &target,
            true,
            &AtomicU32::new(phase),
            &counters,
            100,
            now,
            &mut index,
            &mut keep,
        );
        (rc, index, keep)
    };
    let mut ro = snap;
    assert_eq!(run(&mut ro, spare, 5).0, -30);
    drop(ro);
    let mut v = Volume::mount_members(&members, true, b"").unwrap();
    assert_eq!(run(&mut v, members[src], 5).0, -16);
    assert_eq!(
        run(
            &mut v,
            Member {
                capacity: u64at(&identity, 8) - 1,
                ..spare
            },
            5
        )
        .0,
        -28
    );
    // Linux can suspend a native replacement and leave its target detached.
    // Check both Linux states, an absent target and errors on either side
    // of the identity switch. Keep the original members for the tests below.
    for state in [1, 4] {
        let key = Key(0, 250, 0);
        let mut tx = Transaction::begin_with_fs(&v, false).unwrap();
        tx.load_device_trees().unwrap();
        let tree = &mut tx.devices.as_mut().unwrap().1;
        let mut item = Bytes::zeros(72).unwrap();
        put64(&mut item, 0, id);
        let end = u64at(&identity, 8);
        let cursor = if state == 1 { end / 2 } else { end };
        put64(&mut item, 8, cursor);
        put64(&mut item, 16, cursor);
        put64(&mut item, 24, 1);
        put64(&mut item, 32, state);
        put64(&mut item, 40, 93);
        put64(&mut item, 56, 5);
        let previous = tree.pos(key).is_ok().then(|| tree.take(key).unwrap());
        tree.add(key, item).unwrap();
        tx.commit(&mut v).unwrap();
        assert_eq!(Volume::mount_members(&members, true, b"").err(), Some(-19));
        let ro = Volume::mount_members(&members, false, b"").unwrap();
        assert_eq!(
            (ro.replacement.state, ro.replacement.progress),
            (state, if state == 1 { 500 } else { 999 })
        );
        drop(ro);
        if state == 1 {
            let mut suspended = Volume::mount_members(&members, true, b"degraded").unwrap();
            assert_eq!(
                (suspended.replacement.state, suspended.replacement.progress),
                (4, 0)
            );
            let device_tree = load_root(&mut suspended.d, &suspended.t.root, 4).unwrap();
            let item = device_tree.require(key, 72).unwrap();
            assert_eq!((u64at(item, 8), u64at(item, 16)), (0, 0));
            assert_eq!(run(&mut suspended, spare, 5).0, -16);
            assert_eq!(replace::a20_btrfs_cancel_suspended(&mut suspended, 100), 0);
            drop(suspended);
            v = Volume::mount_members(&members, true, b"").unwrap();
            assert_eq!((v.replacement.state, v.replacement.write_errors), (3, 5));
        } else {
            let mut linux_target = Device {
                io: spare,
                ..v.d.members[src]
            };
            put64(&mut linux_target.item, 0, 0);
            linux_target.item[66..82].fill(0x79);
            let mut sb = Bytes::from_slice(&v.d.sb).unwrap();
            let mut all = members.clone();
            all.insert(0, spare);
            let write_label = |dev: &Device, sb: &mut [u8]| {
                for offset in MIRRORS.into_iter().filter(|&o| o + 4096 <= dev.size()) {
                    v.d.write_member_super(dev, sb, offset).unwrap();
                }
            };
            let mut foreign = linux_target;
            foreign.item[82] ^= 0xff;
            sb[32] ^= 0xff;
            write_label(&foreign, &mut sb);
            assert_eq!(Volume::mount_members(&all, true, b"").err(), Some(-22));
            sb[32] ^= 0xff;
            write_label(&linux_target, &mut sb);
            let before = u64at(&v.d.sb, 72);
            assert_eq!(
                Volume::mount_members(&all, false, b"")
                    .unwrap()
                    .replacement
                    .state,
                4
            );
            // Even a sector before the recorded cursor must be checked. A
            // failed recopy leaves both the source and devid-zero label usable.
            target.write_all_at(&[expected[0] ^ 255], off).unwrap();
            let write_at = if has_parity {
                off / STRIPE_LEN * STRIPE_LEN
            } else {
                off
            };
            FAIL_WRITE_AT.store(write_at, Ordering::Relaxed);
            assert_eq!(Volume::mount_members(&all, true, b"").err(), Some(EIO));
            assert_eq!(FAIL_WRITE_AT.load(Ordering::Relaxed), u64::MAX);
            assert_eq!(
                Volume::mount_members(&all, false, b"")
                    .unwrap()
                    .replacement
                    .state,
                4
            );
            check(&members);
            FAIL_MEMBER_SUPER.store(spare.bc.cast(), Ordering::Relaxed);
            assert_eq!(Volume::mount_members(&all, true, b"").err(), Some(EIO));
            check(&members);
            assert_eq!(
                u64at(&Volume::mount_members(&all, false, b"").unwrap().d.sb, 72),
                before
            );
            FAIL_MEMBER_SUPER.store(members[src].bc.cast(), Ordering::Relaxed);
            assert_eq!(
                Volume::mount_devices_at(&all, true, true, b"", Some(now)).err(),
                Some(EIO)
            );
            let mut recovered = members.clone();
            recovered[src] = spare;
            check(&recovered);
            let finished = Volume::mount_members(&recovered, false, b"")
                .unwrap()
                .replacement;
            assert_eq!(
                (
                    finished.state,
                    finished.started,
                    finished.stopped,
                    finished.write_errors
                ),
                (2, 93, 101, 5)
            );
            check(&members);
            spare.clear_copy_headers().unwrap();
        }
        let mut tx = Transaction::begin_with_fs(&v, false).unwrap();
        tx.load_device_trees().unwrap();
        let tree = &mut tx.devices.as_mut().unwrap().1;
        tree.take(key).unwrap();
        if let Some(previous) = previous {
            tree.add(key, previous).unwrap();
        }
        tx.commit(&mut v).unwrap();
    }
    // A copied source label must not be mistaken for a prepared add target.
    let mut label = [0; 4096];
    files[src].read_exact_at(&mut label, MIRRORS[0]).unwrap();
    target.write_all_at(&label, MIRRORS[0]).unwrap();
    assert_eq!(run(&mut v, spare, 5).0, -17);
    target.write_all_at(&[0; 4096], MIRRORS[0]).unwrap();
    assert_eq!(run(&mut v, spare, 2).0, -125);
    drop(v);
    let mut v = Volume::mount_members(&members, true, b"").unwrap();
    assert_eq!(
        v.replacement,
        replace::Status {
            state: 3,
            progress: 0,
            started: 100,
            stopped: 101,
            ..Default::default()
        }
    );
    let mut replacement_set = members.clone();
    replacement_set[src] = spare;
    // Fail before the candidate becomes discoverable, then at source retirement.
    for failure in [spare, members[src]] {
        FAIL_MEMBER_SUPER.store(failure.bc.cast(), Ordering::Relaxed);
        assert_eq!(run(&mut v, spare, 5), (EIO, usize::MAX, 1));
        assert!(v.failed);
        check(&members);
        if failure.bc == members[src].bc {
            check(&replacement_set);
            for off in MIRRORS
                .into_iter()
                .filter(|&off| off + 4096 <= spare.capacity)
            {
                target.write_all_at(&[0; 4096], off).unwrap();
            }
        }
        v = Volume::mount_members(&members, true, b"").unwrap();
    }
    // Fail publishing the new generation after retiring the old identity.
    FAIL_MEMBER_GENERATION.store(u64at(&v.d.sb, 72) + 1, Ordering::Relaxed);
    FAIL_MEMBER_SUPER.store(spare.bc.cast(), Ordering::Relaxed);
    assert_eq!(run(&mut v, spare, 5), (EIO, usize::MAX, 1));
    FAIL_MEMBER_GENERATION.store(0, Ordering::Relaxed);
    assert!(Volume::mount_members(&members, false, b"").is_err());
    check(&replacement_set);
    // Replace back onto the retired original, including a corrupt source sector.
    let retired = members[src];
    members = replacement_set;
    v = Volume::mount_members(&members, true, b"").unwrap();
    target.write_all_at(&[expected[0] ^ 255], off).unwrap();
    if single_copy {
        assert_eq!(run(&mut v, retired, 5), (EIO, usize::MAX, 0));
        assert_eq!(v.replacement.read_errors, 1);
        target.write_all_at(&expected[..1], off).unwrap();
    }
    assert_eq!(run(&mut v, retired, 5), (0, src, 0));
    members[src] = retired;
    assert_eq!(&v.d.members[src].item[66..82], &identity[66..82]);
    assert_eq!(v.d.members[src].size(), u64at(&identity, 8));
    assert_eq!(
        v.replacement,
        replace::Status {
            state: 2,
            progress: 1000,
            started: 100,
            stopped: 101,
            ..Default::default()
        }
    );
    drop(v);
    members.reverse();
    check(&members);
    let v = Volume::mount_members(&members, true, b"").unwrap();
    assert_eq!(
        v.replacement,
        replace::Status {
            state: 2,
            progress: 1000,
            started: 100,
            stopped: 101,
            ..Default::default()
        }
    );
    let mut bytes = [0; 17];
    assert_eq!(v.read_file(ino, 65530, &mut bytes), Ok(17));
    assert_eq!(&bytes, b"changed on source");
}

#[test]
fn degraded_members() {
    let files: std::vec::Vec<_> = env::split_paths(&env::var_os("BTRFS_TEST_MEMBERS").unwrap())
        .map(|p| File::options().read(true).write(true).open(p).unwrap())
        .collect();
    let members: std::vec::Vec<_> = files
        .iter()
        .map(|f| Member {
            bc: f as *const File as *mut c_void,
            capacity: f.metadata().unwrap().len(),
        })
        .collect();
    let mut v = Volume::mount_members(&members, true, b"").unwrap();
    for mask in 1..(1usize << members.len()) - 1 {
        let remaining: std::vec::Vec<_> = members
            .iter()
            .enumerate()
            .filter_map(|(i, m)| (mask & (1 << i) != 0).then_some(*m))
            .collect();
        let readable = v.d.chunks.iter().all(|c| {
            if c.parity() != 0 {
                return c
                    .stripes(&v.d)
                    .iter()
                    .filter(|s| mask & (1 << s.dev) == 0)
                    .count()
                    <= c.parity();
            }
            c.stripes(&v.d)
                .chunks_exact(c.copies)
                .all(|group| group.iter().any(|s| mask & (1 << s.dev) != 0))
        });
        assert_eq!(
            Volume::mount_members(&remaining, true, b"degraded").is_ok(),
            readable,
            "mask {mask}"
        );
        assert_eq!(
            Volume::mount_members(&remaining, false, b"degraded").is_ok(),
            readable,
            "mask {mask}"
        );
    }
    if !v
        .d
        .chunks
        .iter()
        .any(|c| c.flags & 1 != 0 && matches!(c.flags & !7, 16 | 64 | 512 | 1024))
    {
        return;
    }
    let root = v.rootino;
    let mut ino = 0;
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                root,
                b"unchecked".as_ptr(),
                9,
                0o100644,
                0,
                0,
                10,
                &mut ino,
            )
        },
        0
    );
    assert_eq!(
        metadata::a20_btrfs_file_flags(&mut v, ino, &mut 0x800000, 1, 1, 11),
        0
    );
    let data: std::vec::Vec<_> = (0..196608).map(|i| (i % 251) as u8).collect();
    let write = |v: &mut Volume, bytes: &[u8]| {
        let mut tx = Transaction::begin(v).unwrap();
        tx.change_file(v, ino, 0, Some(bytes), 12).unwrap();
        tx.commit(v).unwrap();
    };
    write(&mut v, &data);
    let logical = u64at(v.t.fs.require(Key(ino, 108, 0), 53).unwrap(), 21);
    let (absent, _, _) =
        v.d.mapping(logical, 4096)
            .unwrap()
            .location(&v.d, logical, 0);
    let devid = v.d.members[absent].id();
    let remaining: std::vec::Vec<_> = members
        .iter()
        .enumerate()
        .filter_map(|(i, m)| (i != absent).then_some(*m))
        .collect();
    drop(v);
    let mut v = Volume::mount_members(&remaining, true, b"degraded").unwrap();
    assert!(v.d.members.iter().any(|m| m.id() == devid && !m.present()));
    let expected: std::vec::Vec<_> = data.iter().map(|x| !x).collect();
    write(&mut v, &expected);
    let logical = u64at(v.t.fs.require(Key(ino, 108, 0), 53).unwrap(), 21);
    assert!(
        file::sector_sum(&v.t.cs, logical, v.d.sector as u64, v.d.csum.size())
            .unwrap()
            .is_none()
    );
    let c = v.d.mapping(logical, data.len()).unwrap();
    let (relative, off) = (0..data.len())
        .step_by(v.d.sector)
        .find_map(|pos| {
            (0..c.copies).find_map(|j| {
                let (m, off, _) = c.location(&v.d, logical + pos as u64, j);
                (v.d.members[m].id() == devid).then_some((pos, off))
            })
        })
        .unwrap();
    files[absent].write_all_at(&[0x33; 4096], off).unwrap();
    let check = |v: &Volume| {
        let mut got = std::vec![0;expected.len()];
        assert_eq!(v.read_file(ino, 0, &mut got), Ok(got.len()));
        assert_eq!(got, expected);
    };
    let ro = Volume::mount_members(&members, false, b"").unwrap();
    check(&ro);
    let mut raw = [0; 4096];
    files[absent].read_exact_at(&mut raw, off).unwrap();
    assert_eq!(raw, [0x33; 4096]); // readonly assembly must not perform the repair
    drop(ro);
    FAIL_MEMBER_SUPER.store(members[absent].bc.cast(), Ordering::Relaxed);
    assert_eq!(Volume::mount_members(&members, true, b"").err(), Some(EIO));
    check(&Volume::mount_members(&remaining, false, b"degraded").unwrap());
    let rebuilt = Volume::mount_members(&members, true, b"").unwrap();
    check(&rebuilt);
    files[absent].read_exact_at(&mut raw, off).unwrap();
    assert_eq!(raw[..], expected[relative..relative + 4096]);
    drop(rebuilt);
    // Lose the replacement's prepared super, then lose its new generation
    // after the survivors have published. Never require the absent source.
    let scratch = env::temp_dir().join(std::format!("a20-btrfs-rebuild-{}", std::process::id()));
    let target = File::options()
        .read(true)
        .write(true)
        .create_new(true)
        .open(&scratch)
        .unwrap();
    std::fs::remove_file(&scratch).unwrap();
    target.set_len(members[absent].capacity).unwrap();
    let spare = Member {
        bc: &target as *const File as *mut c_void,
        capacity: members[absent].capacity,
    };
    let mut repaired = remaining.clone();
    repaired.push(spare);
    extern "C" fn clock() -> u64 {
        100
    }
    for publish_new in [false, true] {
        use core::sync::atomic::AtomicU32;
        v = Volume::mount_members(&remaining, true, b"degraded").unwrap();
        let generation = if publish_new {
            u64at(&v.d.sb, 72) + 1
        } else {
            0
        };
        FAIL_MEMBER_GENERATION.store(generation, Ordering::Relaxed);
        FAIL_MEMBER_SUPER.store(spare.bc.cast(), Ordering::Relaxed);
        let counters = replace::Counters {
            progress: AtomicU32::new(0),
            write_errors: AtomicU32::new(0),
            read_errors: AtomicU32::new(0),
        };
        let mut index = 0;
        let mut keep = 0;
        let rc = replace::a20_btrfs_replace_device(
            &mut v,
            devid,
            core::ptr::null_mut(),
            &spare,
            true,
            &AtomicU32::new(5),
            &counters,
            99,
            clock,
            &mut index,
            &mut keep,
        );
        assert_eq!((rc, index, keep, v.failed), (EIO, usize::MAX, 1, true));
        FAIL_MEMBER_GENERATION.store(0, Ordering::Relaxed);
        check(&Volume::mount_members(&remaining, false, b"degraded").unwrap());
        if publish_new {
            check(&Volume::mount_members(&repaired, true, b"").unwrap());
        }
    }
    check(&Volume::mount_members(&members, true, b"").unwrap());
    // Force growth even if existing block groups still have room. New groups
    // must use available devices and encode their actual profile in both trees.
    v = Volume::mount_members(&remaining, true, b"degraded").unwrap();
    let mut tx = Transaction::begin(&v).unwrap();
    while tx.alloc.reserve(&tx.disk, 65536, 1).is_ok() {}
    let first_new = tx.disk.chunks.last().unwrap().start + tx.disk.chunks.last().unwrap().len;
    for kind in [1, 4, 2] {
        let before = tx.disk.chunks.len();
        tx.grow_chunk(kind, 65536)
            .unwrap_or_else(|err| panic!("growth kind {kind}, err {err}"));
        let new = &tx.disk.chunks[before];
        assert!(new
            .stripes(&tx.disk)
            .iter()
            .all(|s| tx.disk.members[s.dev].present()));
        let group = tx
            .trees
            .groups
            .as_ref()
            .unwrap_or(&tx.trees.ext)
            .require(Key(new.start, 192, new.len), 24)
            .unwrap();
        assert_eq!(u64at(group, 16), new.flags);
        if remaining.len() == 1 {
            assert_eq!(new.flags & !7, 0);
        }
    }
    // Appending requires a new allocation even when existing NODATACOW
    // sectors can be overwritten in place.
    let append_at = expected.len() as u64;
    tx.change_file(&v, ino, append_at, Some(&expected), 13).unwrap();
    tx.commit(&mut v).unwrap();
    let extent = u64at(v.t.fs.require(Key(ino, 108, append_at), 53).unwrap(), 21);
    assert!(extent >= first_new);
    let mut appended = std::vec![0; expected.len()];
    assert_eq!(v.read_file(ino, append_at, &mut appended), Ok(expected.len()));
    assert_eq!(appended, expected);
    let usage = check_space_info(&mut v);
    if remaining.len() == 1 {
        assert!(
            usage
                .iter()
                .any(|r| r.0 == 1 && r.2 >= expected.len() as u64)
                && usage.iter().any(|r| r.0 == 17)
        );
    }
    assert_eq!(
        check_space_info(&mut Volume::mount_members(&remaining, false, b"degraded").unwrap()),
        usage
    );
    check(&Volume::mount_members(&members, true, b"").unwrap());
}

#[test]
fn balance_snapshot_profiles() {
    use balance::{Args, Filter};
    use core::sync::atomic::AtomicU32;
    let files: std::vec::Vec<_> = env::split_paths(&env::var_os("BTRFS_TEST_MEMBERS").unwrap())
        .map(|p| File::options().read(true).write(true).open(p).unwrap())
        .collect();
    let members: std::vec::Vec<_> = files
        .iter()
        .map(|f| Member {
            bc: f as *const File as *mut c_void,
            capacity: f.metadata().unwrap().len(),
        })
        .collect();
    let open = |opts: &[u8]| Volume::mount_members(&members, true, opts).unwrap();
    let run = |v: &mut Volume, mut args: Args| {
        balance::start(v, args)?;
        while balance::step(v, &AtomicU32::new(balance::RUNNING), &mut args)? {}
        Ok::<_, i32>(args)
    };
    let convert = |profile: u64| {
        let mut filter = Filter::default();
        filter.target = profile;
        filter.flags = 256 | 512;
        Args {
            flags: 7,
            filters: [filter; 3],
            ..Default::default()
        }
    };
    let mut v = open(b"");
    assert_eq!(balance::start(&mut v, convert(2048)), Err(-22));
    assert!(!balance::pending(&v));
    let original: std::vec::Vec<_> = (0..840 * 1024 + 197)
        .map(|i| ((i * 73 + i / 251 + i / 65536) % 251) as u8)
        .collect();
    let verify = |set: &[Member], opts: &[u8]| {
        let snapshot = Volume::mount_members(set, false, opts).unwrap();
        let ino = name::find(&snapshot.t.fs, snapshot.rootino, b"striped")
            .unwrap()
            .0;
        let mut data = std::vec![0;original.len()];
        assert_eq!(snapshot.read_file(ino, 0, &mut data), Ok(original.len()));
        assert_eq!(data, original);
    };
    if env::var("BTRFS_BALANCE_PROFILE").as_deref() == Ok("raid1") {
        // Place two extents on opposite sides of a large unused interval.
        // Temporary allocator reservations vanish when the transaction ends.
        let (root, mut ino) = (v.rootino, 0);
        assert_eq!(
            unsafe {
                a20_btrfs_create(
                    &mut v,
                    root,
                    b"fragment".as_ptr(),
                    8,
                    0o100644,
                    0,
                    0,
                    1,
                    &mut ino,
                )
            },
            0
        );
        let data = std::vec![0x62;65536];
        assert_eq!(
            unsafe { a20_btrfs_write(&mut v, ino, 0, data.as_ptr(), data.len(), 2) },
            65536
        );
        let raw = v.enter(ino).unwrap();
        let addr = |v: &Volume, off| u64at(v.t.fs.require(Key(raw, 108, off), 53).unwrap(), 21);
        let left = addr(&v, 0);
        let before = *v.d.mapping(left, 65536).unwrap();
        let mut tx = Transaction::begin(&v).unwrap();
        while tx.alloc.reserve(&tx.disk, 65536, 1).unwrap() < left + (12 << 20) {}
        tx.change_file(&v, raw, 65536, Some(&data), 3).unwrap();
        tx.commit(&mut v).unwrap();
        let right = addr(&v, 65536);
        assert_eq!(v.d.mapping(right, 65536).unwrap().start, before.start);
        let mut range = Args {
            flags: 1,
            ..Default::default()
        };
        range.filters[0].flags = 16;
        range.filters[0].vstart = left;
        range.filters[0].vend = left + 1;
        assert_eq!(run(&mut v, range).unwrap().completed, 1);
        let a = v.d.mapping(left, 65536).unwrap();
        let b = v.d.mapping(right, 65536).unwrap();
        assert!(a.start + a.len < b.start && a.len + b.len < before.len);
        let mut actual = std::vec![0;131072];
        assert_eq!(v.read_file(raw, 0, &mut actual), Ok(actual.len()));
        assert!(actual.iter().all(|b| *b == 0x62));
    }
    let mut filtered = Args {
        flags: 1,
        ..Default::default()
    };
    filtered.filters[0].flags = 32 | 128 | 16 | 4 | 8;
    filtered.filters[0].limit = 1;
    filtered.filters[0].stripes = (256u64 << 32) | 1;
    filtered.filters[0].devid = v.d.members[0].id();
    filtered.filters[0].pend = u64::MAX;
    filtered.filters[0].vend = u64::MAX;
    assert!(run(&mut v, filtered).unwrap().completed <= 1);
    filtered.filters[0].vend = 1;
    assert_eq!(run(&mut v, filtered).unwrap().expected, 0);
    // A durable request remains visible on a skip_balance mount. Cancel it and
    // start a second one, then lose a primary super in a relocation commit.
    balance::start(&mut v, convert(16)).unwrap();
    assert_eq!(balance::start(&mut v, convert(16)), Err(-115));
    // A foreground write can need another chunk before this job gets its next
    // step. Its profile must already match the requested layout.
    let mut foreground = Transaction::begin_with_fs(&v, false).unwrap();
    foreground.grow_chunk(1, 65536).unwrap();
    assert_eq!(foreground.disk.chunks.last().unwrap().flags & !7, 16);
    drop(foreground);
    assert_eq!(balance::a20_btrfs_balance_stop(&mut v, true), 0);
    drop(v);
    v = open(b"skip_balance");
    let mut status = Args::default();
    assert_eq!(balance::a20_btrfs_balance_status(&v, &mut status), 0);
    assert_eq!(
        (status.flags, status.state, status.filters[0].target),
        (7, 0, 16)
    );
    balance::finish(&mut v).unwrap();
    let mut all = Args {
        flags: 7,
        ..Default::default()
    };
    balance::start(&mut v, all).unwrap();
    FAIL_SUPER.store(true, Ordering::Relaxed);
    assert_eq!(
        balance::step(&mut v, &AtomicU32::new(balance::RUNNING), &mut all),
        Err(EIO)
    );
    assert!(v.failed);
    drop(v);
    verify(&members, b"subvol=saved");
    v = open(b"");
    assert!(!balance::pending(&v));
    // Restore every class, including SINGLE groups allocated on a degraded
    // mirror. Read the old snapshot from each member independently.
    run(&mut v, convert(16)).unwrap();
    assert!(v.d.chunks.iter().all(|c| c.flags & !7 == 16));
    assert_eq!(run(&mut v, convert(16)).unwrap().expected, 0);
    if members.len() == 2 {
        for m in &members {
            verify(&[*m], b"degraded,subvol=saved");
        }
    }
    assert_eq!(balance::start(&mut v, convert(1 << 48)), Err(-22));
    // Exercise distinct stripe geometries, then leave the image in its
    // requested profile for a native Linux mount and scrub.
    let profile = env::var("BTRFS_BALANCE_PROFILE").unwrap_or_else(|_| "raid1".into());
    let target = match profile.as_str() {
        "single" => 1 << 48,
        "dup" => 32,
        "raid0" => 8,
        "raid1" => 16,
        "raid10" => 64,
        "raid5" => 128,
        "raid6" => 256,
        "raid1c3" => 512,
        "raid1c4" => 1024,
        _ => panic!("unknown profile"),
    };
    let mut args = convert(target);
    args.flags |= 8;
    run(&mut v, args).unwrap();
    assert!(v
        .d
        .chunks
        .iter()
        .all(|c| c.flags & !7 == target & !(1 << 48)));
    verify(&members, b"subvol=saved");
}

#[test]
fn balance_disk_formats() {
    let image = File::options()
        .read(true)
        .write(true)
        .open(env::var_os("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let open = |rw, opts: &[u8]| {
        Volume::mount(
            &image as *const File as *mut c_void,
            image.metadata().unwrap().len(),
            rw,
            opts,
        )
        .unwrap()
    };
    let mut v = open(true, b"subvolid=5");
    let mut args = balance::Args {
        flags: 15,
        ..Default::default()
    };
    let mut filter = balance::Filter::default();
    let data = v.d.chunks.iter().find(|c| c.flags & 1 != 0).unwrap();
    filter.target = if data.flags & !7 == 32 { 1 << 48 } else { 32 };
    filter.flags = 256 | 512;
    args.filters.fill(filter);
    if data.flags & 7 == 5 {
        let mut invalid = args;
        invalid.flags = 1;
        assert_eq!(balance::start(&mut v, invalid), Err(-22));
    }
    balance::start(&mut v, args).unwrap();
    while balance::step(
        &mut v,
        &core::sync::atomic::AtomicU32::new(balance::RUNNING),
        &mut args,
    )
    .unwrap()
    {}
    assert!(args.completed > 0);
    let saved = open(false, b"subvolid=256");
    assert!(saved
        .d
        .chunks
        .iter()
        .all(|c| c.flags & !7 == filter.target & !(1 << 48)));
    assert!(name::find(&saved.t.fs, saved.rootino, b"data").is_ok());
}

#[test]
fn parity_member_recovery() {
    use core::sync::atomic::AtomicU32;
    let files: std::vec::Vec<_> = env::split_paths(&env::var_os("BTRFS_TEST_MEMBERS").unwrap())
        .map(|p| File::options().read(true).write(true).open(p).unwrap())
        .collect();
    let members: std::vec::Vec<_> = files
        .iter()
        .map(|f| Member {
            bc: f as *const File as *mut c_void,
            capacity: f.metadata().unwrap().len(),
        })
        .collect();
    let mut v = Volume::mount_members(&members, true, b"").unwrap();
    let p =
        v.d.chunks
            .iter()
            .find(|c| c.flags & 1 != 0)
            .unwrap()
            .parity();
    assert!(p == 1 || p == 2);
    let original: std::vec::Vec<_> = (0..840 * 1024 + 197)
        .map(|i| ((i * 73 + i / 251 + i / 65536) % 251) as u8)
        .collect();
    let check = |set: &[Member], opt: &[u8], name: &[u8], expected: &[u8]| {
        let view = Volume::mount_members(set, false, opt).unwrap();
        let ino = name::find(&view.t.fs, view.rootino, name).unwrap().0;
        let mut data = std::vec![0;expected.len()];
        assert_eq!(view.read_file(ino, 0, &mut data), Ok(expected.len()));
        assert_eq!(data, expected);
    };
    let each = |name: &[u8], opt: &[u8], expected: &[u8]| {
        for lost in 1usize..1 << members.len() {
            if lost.count_ones() as usize > p {
                continue;
            }
            let set: std::vec::Vec<_> = members
                .iter()
                .enumerate()
                .filter_map(|(i, m)| (lost & (1 << i) == 0).then_some(*m))
                .collect();
            check(&set, opt, name, expected);
        }
    };
    let root = v.rootino;
    let ino = name::find(&v.t.fs, root, b"striped").unwrap().0;
    let mut tx = Transaction::begin(&v).unwrap();
    // Stop after the new data reaches a member and before its P reaches the
    // next. Every old-generation sector must still be reconstructible.
    FAIL_WRITE_NUMBER.store(2, Ordering::Relaxed);
    assert_eq!(
        tx.change_file(&v, ino, 65536, Some(&[0x19; 4096]), 7),
        Err(EIO)
    );
    drop(tx);
    each(b"striped", b"degraded,subvol=saved", &original);
    let mut live = original.clone();
    live[65530..65547].copy_from_slice(b"changed on source");
    each(b"striped", b"degraded", &live);
    let snap = Volume::mount_members(&members, false, b"subvol=saved").unwrap();
    let addr = u64at(snap.t.fs.require(Key(ino, 108, 0), 53).unwrap(), 21);
    let c = *snap.d.mapping(addr, 4096).unwrap();
    let (dev, off, _) = c.location(&snap.d, addr, 0);
    let rel = off
        - c.stripes(&snap.d)
            .iter()
            .find(|s| s.dev == dev)
            .unwrap()
            .offset;
    // Test P, Q and a second unknown data error without declaring either
    // affected disk missing. The file's checksum decides the correct result.
    let mut secondaries = std::vec![None];
    if p == 2 {
        secondaries.extend(
            c.stripes(&snap.d)
                .iter()
                .filter(|s| s.dev != dev)
                .map(|s| Some(*s)),
        );
    }
    for other in secondaries {
        let damage = |f: &File, off, mask| {
            let mut b = [0];
            f.read_exact_at(&mut b, off).unwrap();
            f.write_all_at(&[b[0] ^ mask], off).unwrap();
            b
        };
        let a = damage(&files[dev], off, 0xa3);
        let b = other.map(|s| damage(&files[s.dev], s.offset + rel, 0x59));
        let mut sector = std::vec![0;snap.d.sector];
        assert_eq!(snap.read_file(ino, 0, &mut sector), Ok(sector.len()));
        assert_eq!(sector, &original[..sector.len()]);
        files[dev].write_all_at(&a, off).unwrap();
        if let (Some(s), Some(b)) = (other, b) {
            files[s.dev].write_all_at(&b, s.offset + rel).unwrap();
        }
    }
    drop(snap);
    let mut plain = 0;
    assert_eq!(
        unsafe {
            a20_btrfs_create(
                &mut v,
                root,
                b"parity-plain".as_ptr(),
                12,
                0o100644,
                0,
                0,
                8,
                &mut plain,
            )
        },
        0
    );
    assert_eq!(
        metadata::a20_btrfs_file_flags(&mut v, plain, &mut 0x800000, 1, 1, 9),
        0
    );
    let data: std::vec::Vec<_> = (0..1179648).map(|i| (i % 251) as u8).collect();
    let latest: std::vec::Vec<_> = data.iter().map(|v| !v).collect();
    let write = |v: &mut Volume, bytes: &[u8]| {
        assert_eq!(
            unsafe { a20_btrfs_write(v, plain, 0, bytes.as_ptr(), bytes.len(), 10) },
            bytes.len() as i32
        );
    };
    write(&mut v, &data);
    // With an unchecked live contributor, a parity mismatch cannot identify
    // the damaged column. A repair pass must leave the physical bytes alone.
    let logical = u64at(v.t.fs.require(Key(plain, 108, 0), 53).unwrap(), 21);
    let chunk = *v.d.mapping(logical, v.d.sector).unwrap();
    let rel = (logical - chunk.start) / STRIPE_LEN / chunk.groups() * STRIPE_LEN
        + (logical - chunk.start) % STRIPE_LEN;
    let parity = chunk.column(&v.d, rel, chunk.groups() as usize);
    let offset = parity.offset + rel;
    let mut original_parity = [0u8; 1];
    files[parity.dev]
        .read_exact_at(&mut original_parity, offset)
        .unwrap();
    let wrong = [original_parity[0] ^ 255];
    files[parity.dev].write_all_at(&wrong, offset).unwrap();
    let mut progress = scrub::Progress::default();
    let id = v.d.members[parity.dev].id();
    let end = offset + v.d.sector as u64;
    assert_eq!(
        scrub::a20_btrfs_scrub_step(
            &mut v,
            id,
            offset,
            end,
            false,
            true,
            scrub_media,
            &mut progress
        ),
        0
    );
    assert_eq!(
        (
            progress.verify_errors,
            progress.corrected,
            progress.uncorrectable
        ),
        (1, 0, 1)
    );
    let mut actual = [0];
    files[parity.dev]
        .read_exact_at(&mut actual, offset)
        .unwrap();
    assert_eq!(actual, wrong);
    files[parity.dev]
        .write_all_at(&original_parity, offset)
        .unwrap();
    drop(v);
    let surviving = &members[p..];
    v = Volume::mount_members(surviving, true, b"degraded").unwrap();
    let mut interrupted = Transaction::begin(&v).unwrap();
    FAIL_WRITE_NUMBER.store(2, Ordering::Relaxed);
    assert_eq!(
        interrupted.change_file(&v, plain, 0, Some(&latest), 10),
        Err(EIO)
    );
    drop(interrupted);
    check(surviving, b"degraded", b"parity-plain", &data);
    write(&mut v, &latest);
    let mut tx = Transaction::begin(&v).unwrap();
    tx.create_subvol(
        root,
        b"parity-saved",
        Some(v.fsid),
        true,
        &[95; 16],
        0,
        0,
        0o755,
        10,
        None,
    )
    .unwrap();
    tx.commit(&mut v).unwrap();
    drop(v);
    check(
        surviving,
        b"degraded,subvol=parity-saved",
        b"parity-plain",
        &latest,
    );
    check(&members, b"subvol=parity-saved", b"parity-plain", &latest);
    // Rebuild a missing member while the maximum number of disks is offline.
    // The replacement must work even after a different set of devices is lost.
    let path = env::temp_dir().join(std::format!("a20-parity-spare-{}", std::process::id()));
    let spare = File::options()
        .read(true)
        .write(true)
        .create_new(true)
        .open(&path)
        .unwrap();
    std::fs::remove_file(path).unwrap();
    spare.set_len(members[0].capacity).unwrap();
    let target = Member {
        bc: &spare as *const File as *mut c_void,
        capacity: members[0].capacity,
    };
    v = Volume::mount_members(surviving, true, b"degraded").unwrap();
    let mut label = [0; 4096];
    files[0].read_exact_at(&mut label, MIRRORS[0]).unwrap();
    let id = u64at(&label, 201);
    let (mut index, mut keep) = (usize::MAX, 0);
    let counters = replace::Counters {
        progress: AtomicU32::new(0),
        read_errors: AtomicU32::new(0),
        write_errors: AtomicU32::new(0),
    };
    extern "C" fn now() -> u64 {
        11
    }
    assert_eq!(
        replace::a20_btrfs_replace_device(
            &mut v,
            id,
            core::ptr::null_mut(),
            &target,
            true,
            &AtomicU32::new(5),
            &counters,
            10,
            now,
            &mut index,
            &mut keep
        ),
        0
    );
    let mut swapped = surviving.to_vec();
    swapped[0] = target;
    check(
        &swapped,
        b"degraded,subvol=parity-saved",
        b"parity-plain",
        &latest,
    );
    drop(v);
    v = Volume::mount_members(&members, true, b"").unwrap();
    drop(v);
    each(b"parity-plain", b"degraded,subvol=parity-saved", &latest);
    each(b"striped", b"degraded,subvol=saved", &original);
}


#[test]
fn verity_integrity_and_recovery() {
    let img = File::options()
        .read(true)
        .write(true)
        .open(env::var_os("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let mount = || {
        Volume::mount(
            &img as *const File as *mut c_void,
            img.metadata().unwrap().len(),
            true,
            b"",
        )
        .unwrap()
    };
    let mut v = mount();
    let small = name::find(&v.t.fs, v.rootino, b"existing").unwrap().0;
    let large = name::find(&v.t.fs, v.rootino, b"data").unwrap().0;
    // Model an interrupted Linux enable and remove only its unpublished metadata.
    let mut tx = Transaction::begin(&v).unwrap();
    tx.trees
        .fs
        .add(Key(ORPHAN, ORPHAN_ITEM, small), Bytes::new())
        .unwrap();
    tx.trees
        .fs
        .add(Key(small, 37, 0), Bytes::zeros(1024).unwrap())
        .unwrap();
    tx.commit(&mut v).unwrap();
    drop(v);
    let mut v = mount();
    assert!(v.t.fs.pos(Key(small, 37, 0)).is_err());
    let mut data = [0; 9];
    assert_eq!(v.read_file(small, 0, &mut data), Ok(9));
    assert_eq!(&data, b"existing\n");
    let sig = [0x53; 4601];
    let seal = |v: &mut Volume, ino| unsafe {
        verity::a20_btrfs_verity_enable(
            v,
            ino,
            2,
            1024,
            b"salt".as_ptr(),
            4,
            sig.as_ptr(),
            sig.len(),
        )
    };
    FAIL_SUPER.store(true, Ordering::Relaxed);
    assert_eq!(seal(&mut v, small), EIO);
    drop(v);
    let mut v = mount();
    assert!(!verity::enabled(v.inode(small).unwrap()));
    assert!(v.t.fs.pos(Key(small, 36, 0)).is_err());
    assert_eq!(seal(&mut v, small), 0);
    assert_eq!(seal(&mut v, large), 0);
    drop(v);
    let mut v = mount();
    let mut part = [0; 3001];
    assert_eq!(
        unsafe {
            verity::a20_btrfs_verity_metadata(&mut v, large, 3, 1511, part.as_mut_ptr(), part.len())
        },
        part.len() as i32
    );
    assert!(part.iter().all(|&b| b == 0x53));
    let mut canonical = [0; 256];
    assert_eq!(
        unsafe {
            verity::a20_btrfs_verity_metadata(&mut v, large, 2, 0, canonical.as_mut_ptr(), 256)
        },
        256
    );
    assert_eq!(u32at(&canonical, 4), 0);
    assert_eq!(v.read_file(large, 16000, &mut part), Ok(part.len()));
    // Alter only the in-memory filesystem tree; the independent Btrfs disk
    // checksums remain valid. Each change must fail its own Merkle verification.
    for (ino, key, byte) in [
        (small, Key(small, 108, 0), 21),
        (large, Key(large, 37, 0), 1),
        (large, Key(large, 36, 1), 16),
    ] {
        v.t.fs.edit(key, byte + 1).unwrap()[byte] ^= 1;
        assert_eq!(v.read_file(ino, 0, &mut data), Err(EIO));
        v.t.fs.edit(key, byte + 1).unwrap()[byte] ^= 1;
        assert_eq!(v.read_file(ino, 0, &mut data), Ok(data.len()));
    }
    assert_eq!(a20_btrfs_truncate(&mut v, small, 0, 123), -1);
}

#[test]
fn recover_linux_verity() {
    let f = File::options()
        .read(true)
        .write(true)
        .open(env::var_os("BTRFS_TEST_IMAGE").unwrap())
        .unwrap();
    let v = Volume::mount(
        &f as *const File as *mut c_void,
        f.metadata().unwrap().len(),
        true,
        b"",
    )
    .unwrap();
    let ino = name::find(&v.t.fs, v.rootino, b"pending").unwrap().0;
    let source = name::find(&v.t.fs, v.rootino, b"large").unwrap().0;
    let size = u64at(v.inode(source).unwrap(), 16);
    assert!(verity::enabled(v.inode(ino).unwrap()));
    assert_eq!(u64at(v.inode(ino).unwrap(), 16), size);
    assert_eq!(u64at(&v.d.sb, 96), 0);
    for off in (0..size).step_by(4096) {
        let mut verified = [0; 4096];
        let mut plain = [0; 4096];
        let n = v.read_file(ino, off, &mut verified).unwrap();
        assert_eq!(v.read_file(source, off, &mut plain).unwrap(), n);
        assert_eq!(&verified[..n], &plain[..n]);
    }
}
