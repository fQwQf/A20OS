//! Inode metadata and packed extended attributes in a filesystem tree.
use super::*;

const XATTR: u8 = 24;
const IMMUTABLE: u64 = (1 << 2) | (1 << 6);
const APPEND_ONLY: u64 = 1 << 7;

fn writable_inode(inode: &[u8]) -> Result<()> {
    if u64at(inode, 64) & (IMMUTABLE | APPEND_ONLY) != 0 {
        return Err(-1);
    }
    Ok(())
}

fn changed(inode: &mut [u8], gen: u64, now: u64) {
    put64(inode, 8, gen);
    let sequence = u64at(inode, 72).wrapping_add(1);
    put64(inode, 72, sequence);
    put64(inode, 124, now);
    put32(inode, 132, 0);
}

pub(super) fn xrecord(p: &[u8]) -> Result<(&[u8], &[u8])> {
    if p.len() < 30 || p[29] != 8 {
        return Err(EIO);
    }
    let namesize = u16at(p, 27) as usize;
    let valsize = u16at(p, 25) as usize;
    let name = p.get(30..30 + namesize).ok_or(EIO)?;
    if name.is_empty() || name.contains(&0) {
        return Err(EIO);
    }
    Ok((
        name,
        p.get(30 + namesize..30 + namesize + valsize).ok_or(EIO)?,
    ))
}

pub(super) fn xfind<'a>(tree: &'a Tree, ino: u64, name: &[u8]) -> Result<(usize, &'a [u8])> {
    let key = Key(ino, XATTR, name::hash(name));
    let idx = tree.pos(key).map_err(|_| -61)?;
    let p = &tree.items[idx].data;
    let mut pos = 0;
    while pos < p.len() {
        let (n, value) = xrecord(&p[pos..])?;
        if n == name {
            return Ok((pos, value));
        }
        pos += 30 + n.len() + value.len();
    }
    Err(-61)
}

pub fn compression_policy(v: &Volume, ino: u64) -> Result<compression::Compression> {
    let flags = u64at(v.inode(ino)?, 64);
    if flags & ((1 << 3) | 3) != 0 {
        return Ok(compression::Compression::default());
    }
    if flags & (1 << 11) != 0 {
        let alg = match xfind(&v.t.fs, ino, b"btrfs.compression") {
            Ok((_, value)) => match value {
                b"zlib" => b"compress=zlib".as_slice(),
                b"lzo" => b"compress=lzo".as_slice(),
                b"zstd" => b"compress=zstd".as_slice(),
                _ => return Err(UNSUPPORTED),
            },
            Err(-61) if v.compression.kind == 0 => b"compress=zlib",
            Err(-61) => return Ok(v.compression),
            Err(e) => return Err(e),
        };
        let property = compression::Compression::parse(alg)?;
        if property.kind != v.compression.kind {
            return Ok(property);
        }
    }
    Ok(v.compression)
}

impl Transaction {
    pub(super) fn xchange(
        &mut self,
        ino: u64,
        name: &[u8],
        value: Option<&[u8]>,
        flags: i32,
        now: u64,
    ) -> Result<()> {
        if name.is_empty() || name.len() > 255 || name.contains(&0) || flags & !3 != 0 || flags == 3
        {
            return Err(-22);
        }
        let t = &mut self.trees.fs;
        let key = Key(ino, XATTR, name::hash(name));
        writable_inode(t.require(Key(ino, INODE_ITEM, 0), 160)?)?;
        match xfind(t, ino, name) {
            Ok(_) if flags & 1 != 0 => return Err(-17),
            Ok((pos, old)) => {
                let len = 30 + name.len() + old.len();
                name::remove_record(t, key, pos, len)?;
            }
            Err(-61) if value.is_some() && flags & 2 == 0 => (),
            Err(e) => return Err(e),
        }
        if let Some(data) = value {
            let size = 30 + name.len() + data.len();
            let used = t.pos(key).ok().map_or(0, |i| t.items[i].data.len());
            if size + used > self.disk.node - HEADER - ITEM || data.len() > u16::MAX as usize {
                return Err(-28);
            }
            let mut entry = Bytes::zeros(size)?;
            put64(&mut entry, 17, self.gen);
            put16(&mut entry, 25, data.len() as u16);
            put16(&mut entry, 27, name.len() as u16);
            entry[29] = 8;
            entry[30..30 + name.len()].copy_from_slice(name);
            entry[30 + name.len()..].copy_from_slice(data);
            name::append(t, key, &entry)?;
        }
        let inode = t.edit(Key(ino, INODE_ITEM, 0), 160)?;
        if name == b"btrfs.compression" {
            let mut bits = u64at(inode, 64) & !((1 << 11) | (1 << 3));
            match value {
                Some(b"zlib" | b"lzo" | b"zstd") => bits |= 1 << 11,
                Some(b"no" | b"none") => bits |= 1 << 3,
                None => (),
                _ => return Err(-22),
            }
            put64(inode, 64, bits);
        }
        changed(inode, self.gen, now);
        Ok(())
    }
    pub fn inherit_file_policy(&mut self, parent: u64, ino: u64, now: u64) -> Result<()> {
        let flags = u64at(self.trees.fs.require(Key(parent, INODE_ITEM, 0), 160)?, 64);
        let inode = self.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        let mut inherited = flags & ((1 << 11) | 8 | 2);
        if inherited & 2 != 0 && u32at(inode, 52) & 0o170000 == 0o100000 {
            inherited |= 1;
        }
        let bits = u64at(inode, 64) | inherited;
        put64(inode, 64, bits);
        let copy = match xfind(&self.trees.fs, parent, b"btrfs.compression") {
            Ok((_, value)) => Bytes::from_slice(value)?,
            Err(-61) => return Ok(()),
            Err(e) => return Err(e),
        };
        self.xchange(ino, b"btrfs.compression", Some(&copy), 0, now)
    }
    pub fn hardlink(&mut self, dir: u64, name: &[u8], ino: u64, now: u64) -> Result<()> {
        if !name::valid(name) {
            return Err(-22);
        }
        name::writable_directory(&self.trees.fs, dir, false)?;
        match name::find(&self.trees.fs, dir, name) {
            Ok(_) => return Err(-17),
            Err(-2) => (),
            Err(e) => return Err(e),
        }
        let p = self.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        writable_inode(p)?;
        let ty = name::file_type(u32at(p, 52))?;
        if ty == 2 {
            return Err(-1);
        }
        let links = u32at(p, 40);
        if links == 0 {
            return Err(-2);
        }
        put32(p, 40, links.checked_add(1).ok_or(-31)?);
        changed(p, self.gen, now);
        self.insert_name(dir, name, ino, ty, now)
    }
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_link(
    v: &mut Volume,
    dir: u64,
    name: *const u8,
    len: usize,
    handle: u64,
    now: u64,
) -> i32 {
    result((|| {
        let o = v.object(handle)?;
        let dir = v.enter(dir)?;
        if o.tree != v.fsid {
            return Err(-18);
        }
        if o.stub != 0 {
            return Err(-1);
        }
        let mut tx = Transaction::begin(v)?;
        tx.hardlink(dir, slice::from_raw_parts(name, len), o.ino, now)?;
        tx.commit(v)
    })())
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_symlink(
    v: &mut Volume,
    dir: u64,
    name: *const u8,
    n: usize,
    target: *const u8,
    len: usize,
    uid: u32,
    gid: u32,
    now: u64,
) -> i32 {
    result((|| {
        let dir = v.enter(dir)?;
        if len == 0 {
            return Err(-2);
        }
        if len > v.d.node - HEADER - ITEM - 21 || len >= 4096 {
            return Err(-36);
        }
        let ino = v.next_ino;
        if ino >= i64::MAX as u64 {
            return Err(-28);
        }
        let mut tx = Transaction::begin(v)?;
        tx.create(
            dir,
            slice::from_raw_parts(name, n),
            ino,
            0o120777,
            0,
            uid,
            gid,
            now,
        )?;
        let mut data = Bytes::zeros(21 + len)?;
        put64(&mut data, 0, tx.gen);
        put64(&mut data, 8, len as u64);
        data[21..].copy_from_slice(slice::from_raw_parts(target, len));
        tx.trees.fs.add(Key(ino, 108, 0), data)?;
        let inode = tx.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        put64(inode, 16, len as u64);
        put64(inode, 24, len as u64);
        tx.commit(v)?;
        v.next_ino = ino + 1;
        Ok(())
    })())
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_setattr(
    v: &mut Volume,
    handle: u64,
    mode: i32,
    uid: i32,
    gid: i32,
    times: *const u64,
    mask: u32,
) -> i32 {
    result((|| {
        let ino = v.enter(handle)?;
        let mut tx = Transaction::begin(v)?;
        let p = tx.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        writable_inode(p)?;
        let times = slice::from_raw_parts(times, 6);
        changed(p, tx.gen, times[4]);
        let mut bits = u32at(p, 52);
        if mode >= 0 {
            bits = (bits & !0o7777) | (mode as u32 & 0o7777);
        }
        if uid >= 0 {
            put32(p, 44, uid as u32);
        }
        if gid >= 0 {
            put32(p, 48, gid as u32);
        }
        if (uid >= 0 || gid >= 0) && bits & 0o170000 != 0o040000 {
            bits &= !0o6000;
        }
        put32(p, 52, bits);
        for (n, off) in [112, 136, 124].into_iter().enumerate() {
            if mask & (1 << n) != 0 {
                if times[2 * n + 1] >= 1_000_000_000 {
                    return Err(-22);
                }
                put64(p, off, times[2 * n]);
                put32(p, off + 8, times[2 * n + 1] as u32);
            }
        }
        tx.commit(v)
    })())
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_xattr(
    v: &mut Volume,
    handle: u64,
    op: u32,
    name: *const u8,
    n: usize,
    buf: *mut u8,
    size: usize,
    flags: i32,
    now: u64,
) -> i32 {
    (|| {
        if buf.is_null() && size != 0 {
            return Err(-14);
        }
        if v.object(handle)?.stub != 0 {
            return match op {
                0 => Err(-61),
                2 => Ok(0),
                _ => Err(-30),
            };
        }
        let ino = v.enter(handle)?;
        let name = if n == 0 {
            &[]
        } else {
            slice::from_raw_parts(name, n)
        };
        if op == 1 || op == 3 {
            let data = if op == 3 {
                None
            } else if size == 0 {
                Some(&[][..])
            } else {
                Some(slice::from_raw_parts(buf, size))
            };
            let mut tx = Transaction::begin(v)?;
            tx.xchange(ino, name, data, flags, now)?;
            tx.commit(v)?;
            return Ok(0);
        }
        let mut used = 0usize;
        let mut emit = |bytes: &[u8]| -> Result<()> {
            let end = used.checked_add(bytes.len()).ok_or(-75)?;
            if size != 0 {
                if end > size {
                    return Err(-34);
                }
                if !bytes.is_empty() {
                    core::ptr::copy_nonoverlapping(bytes.as_ptr(), buf.add(used), bytes.len());
                }
            }
            used = end;
            Ok(())
        };
        if op == 0 {
            emit(xfind(&v.t.fs, ino, name)?.1)?;
        } else if op == 2 {
            let start = v.t.fs.items.partition_point(|i| i.key < Key(ino, XATTR, 0));
            for i in v.t.fs.items[start..]
                .iter()
                .take_while(|i| i.key.0 == ino && i.key.1 == XATTR)
            {
                let mut p = &i.data[..];
                while !p.is_empty() {
                    let (attr, val) = xrecord(p)?;
                    emit(attr)?;
                    emit(&[0])?;
                    p = &p[30 + attr.len() + val.len()..];
                }
            }
        } else {
            return Err(-22);
        }
        i32::try_from(used).map_err(|_| -75)
    })()
    .unwrap_or_else(|e| e)
}

#[no_mangle]
pub extern "C" fn a20_btrfs_receive_fileattr(
    v: &mut Volume, handle: u64, flags: u64, immutable_cap: i32, now: u64,
) -> i32 {
    result((|| {
        let ino = v.enter(handle)?;
        if v.readonly || v.subvol_readonly {
            return Err(-30);
        }
        let inode = v.inode(ino)?;
        let regular = match u32at(inode, 52) & 0o170000 {
            0o100000 => true,
            0o040000 => false,
            _ => return Err(-22),
        };
        // PREALLOC reflects local mappings. Verity is established by ENABLE_VERITY.
        const MANAGED: u64 = 0xfff & !(4 | 16);
        if flags & !(MANAGED | 16 | (1 << 32)) != 0 {
            return Err(UNSUPPORTED);
        }
        if (regular && flags & 3 == 2) || (flags & (1 << 11) != 0 && flags & (8 | 2) != 0) {
            return Err(-22);
        }
        let old = u64at(inode, 64);
        let new = (old & !MANAGED) | (flags & MANAGED);
        if (old ^ new) & (64 | 128) != 0 && immutable_cap == 0 {
            return Err(-1);
        }
        if old == new {
            return Ok(());
        }
        let mut tx = Transaction::begin(v)?;
        if regular && (old ^ new) & 1 != 0 {
            tx.convert_data_policy(v, ino, new & 1 != 0)?;
        }
        let p = tx.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        put64(p, 64, new);
        changed(p, tx.gen, now);
        tx.commit(v)
    })())
}

// Generic Linux file flags and their Btrfs inode item equivalents.
const FILE_FLAGS: [(u32, u64); 9] = [
    (0x4, 1 << 11),
    (0x8, 1 << 5),
    (0x10, 1 << 6),
    (0x20, 1 << 7),
    (0x40, 1 << 8),
    (0x80, 1 << 9),
    (0x400, 1 << 3),
    (0x10000, 1 << 10),
    (0x800000, 1 << 1),
];
#[no_mangle]
pub extern "C" fn a20_btrfs_file_flags(
    v: &mut Volume,
    handle: u64,
    value: &mut u32,
    set: i32,
    immutable_cap: i32,
    now: u64,
) -> i32 {
    result((|| {
        let ino = v.enter(handle)?;
        let inode = v.inode(ino)?;
        let old = u64at(inode, 64);
        let generic = FILE_FLAGS
            .iter()
            .filter(|(_, f)| old & f != 0)
            .fold(0, |v, (f, _)| v | f);
        if set == 0 {
            *value = generic | if verity::enabled(inode) { 0x100000 } else { 0 };
            return Ok(());
        }
        if v.readonly || v.subvol_readonly {
            return Err(-30);
        }
        if v.d.zone_size != 0 && *value & 0x800000 != 0 {
            return Err(UNSUPPORTED);
        }
        let supported = FILE_FLAGS.iter().fold(0, |v, (f, _)| v | f);
        if *value & 0x100000 != 0 && !verity::enabled(inode) {
            return Err(UNSUPPORTED);
        }
        if *value & !(supported | 0x100000) != 0 {
            return Err(UNSUPPORTED);
        }
        if (*value ^ generic) & 0x30 != 0 && immutable_cap == 0 {
            return Err(-1);
        }
        let mut new = old;
        for &(flag, on_disk) in &FILE_FLAGS {
            if *value & flag != 0 {
                new |= on_disk;
            } else {
                new &= !on_disk;
            }
        }
        if new & (1 << 11) != 0 && new & (8 | 2) != 0 {
            return Err(-22);
        }
        if (old ^ new) & 2 != 0 && u32at(inode, 52) & 0o170000 == 0o100000 {
            if v.t
                .fs
                .items
                .iter()
                .any(|i| i.key.0 == ino && i.key.1 == 108)
            {
                return Err(-22);
            }
            if new & 2 != 0 {
                new |= 1;
            } else {
                new &= !1;
            }
        }
        if new == old {
            return Ok(());
        }
        let mut tx = Transaction::begin(v)?;
        let p = tx.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        put64(p, 64, new);
        changed(p, tx.gen, now);
        tx.commit(v)
    })())
}
