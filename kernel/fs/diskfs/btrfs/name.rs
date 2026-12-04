use super::*;
pub(super) fn valid(name: &[u8]) -> bool {
    !name.is_empty()
        && name.len() <= 255
        && name != b"."
        && name != b".."
        && !name.contains(&0)
        && !name.contains(&b'/')
}
pub(super) fn file_type(mode: u32) -> Result<u8> {
    match mode & 0o170000 {
        0o100000 => Ok(1),
        0o040000 => Ok(2),
        0o020000 => Ok(3),
        0o060000 => Ok(4),
        0o010000 => Ok(5),
        0o140000 => Ok(6),
        0o120000 => Ok(7),
        _ => Err(UNSUPPORTED),
    }
}

// The inode stores Linux's internal 12:20 dev_t. stat and send streams
// use the external encoding, with the upper minor bits above the major.
pub(super) fn encoded_rdev(inode: &[u8]) -> Result<u32> {
    if !matches!(u32at(inode, 52) & 0o170000, 0o020000 | 0o060000) {
        return Ok(0);
    }
    let raw = u32::try_from(u64at(inode, 56)).map_err(|_| EIO)?;
    Ok(((raw >> 20) << 8) | ((raw & 0xfff00) << 12) | (raw & 255))
}
pub fn record(data: &[u8]) -> Result<(&[u8], &[u8])> {
    if data.len() < 30 || u16at(data, 25) != 0 {
        return Err(EIO);
    }
    let n = u16at(data, 27) as usize;
    let e = data.get(..30 + n).ok_or(EIO)?;
    if !valid(&e[30..]) {
        return Err(EIO);
    }
    Ok((&e[30..], e))
}
pub(super) fn hash(name: &[u8]) -> u64 {
    crc(!1, name) as u64
}
pub(super) fn writable_directory(t: &Tree, dir: u64, removing: bool) -> Result<()> {
    let p = t.require(Key(dir, INODE_ITEM, 0), 160)?;
    if u32at(p, 52) & 0o170000 != 0o040000 {
        return Err(-20);
    }
    if u32at(p, 40) == 0 {
        return Err(-2);
    }
    let flags = u64at(p, 64);
    if flags & ((1 << 2) | (1 << 6)) != 0 || (removing && flags & (1 << 7) != 0) {
        return Err(-1);
    }
    Ok(())
}
pub fn find(t: &Tree, dir: u64, name: &[u8]) -> Result<(u64, u8, u8)> {
    let i = t.pos(Key(dir, DIR_ITEM, hash(name))).map_err(|_| -2)?;
    let mut rest = &t.items[i].data[..];
    while !rest.is_empty() {
        let (n, e) = record(rest)?;
        if n == name {
            return Ok((u64at(e, 0), e[8], e[29]));
        }
        rest = &rest[e.len()..];
    }
    Err(-2)
}
pub(super) fn append(t: &mut Tree, key: Key, item: &[u8]) -> Result<()> {
    let mut p = if t.pos(key).is_ok() {
        t.take(key)?
    } else {
        Bytes::new()
    };
    for &b in item {
        p.push(b)?;
    }
    t.add(key, p)
}
pub(super) fn remove_record(t: &mut Tree, k: Key, pos: usize, len: usize) -> Result<()> {
    let p = t.take(k)?;
    if len != p.len() {
        let mut rest = Bytes::zeros(p.len() - len)?;
        rest[..pos].copy_from_slice(&p[..pos]);
        rest[pos..].copy_from_slice(&p[pos + len..]);
        t.add(k, rest)?;
    }
    Ok(())
}
impl Transaction {
    pub fn create(
        &mut self,
        dir: u64,
        name: &[u8],
        ino: u64,
        mode: u32,
        rdev: u32,
        uid: u32,
        gid: u32,
        now: u64,
    ) -> Result<()> {
        if !valid(name) {
            return Err(-22);
        }
        let t = &mut self.trees.fs;
        match find(t, dir, name) {
            Err(-2) => (),
            Ok(_) => return Err(-17),
            Err(e) => return Err(e),
        }
        writable_directory(t, dir, false)?;
        let ty = file_type(mode)?;
        let mut inode = Bytes::zeros(160)?;
        put64(&mut inode, 0, self.gen);
        put32(&mut inode, 40, 1);
        put32(&mut inode, 44, uid);
        put32(&mut inode, 48, gid);
        put32(&mut inode, 52, mode);
        if matches!(ty, 3 | 4) {
            let raw = ((rdev & 0xfff00) << 12) | ((rdev >> 12) & 0xfff00) | (rdev & 255);
            put64(&mut inode, 56, u64::from(raw));
        }
        put64(&mut inode, 112, now);
        put64(&mut inode, 148, now);
        touch(&mut inode, self.gen, now);
        t.add(Key(ino, INODE_ITEM, 0), inode)?;
        if matches!(ty, 1 | 2) {
            self.inherit_file_policy(dir, ino, now)?;
        }
        self.insert_name(dir, name, ino, ty, now)
    }
    pub(super) fn insert_name(
        &mut self,
        dir: u64,
        name: &[u8],
        ino: u64,
        ty: u8,
        now: u64,
    ) -> Result<()> {
        let index = self.insert_dir_entry(dir, name, Key(ino, INODE_ITEM, 0), ty, now)?;
        self.insert_inode_ref(dir, name, ino, index, false)
    }
    pub(super) fn insert_inode_ref(
        &mut self,
        dir: u64,
        name: &[u8],
        ino: u64,
        index: u64,
        extended: bool,
    ) -> Result<()> {
        let t = &mut self.trees.fs;
        let mut r = Bytes::zeros(10 + name.len())?;
        put64(&mut r, 0, index);
        put16(&mut r, 8, name.len() as u16);
        r[10..].copy_from_slice(name);
        let key = Key(ino, INODE_REF, dir);
        let bytes = t.pos(key).ok().map_or(0, |i| t.items[i].data.len());
        let max = self.disk.node - HEADER - ITEM;
        if !extended && bytes + r.len() <= max {
            return append(t, key, &r);
        }
        if u64at(&self.disk.sb, 188) & (1 << 6) == 0 {
            return Err(-31);
        }
        let key = Key(ino, 13, u64::from(crc(dir as u32, name)));
        let mut ext = Bytes::zeros(8 + r.len())?;
        put64(&mut ext, 0, dir);
        ext[8..].copy_from_slice(&r);
        if t.pos(key).ok().map_or(0, |i| t.items[i].data.len()) + ext.len() > max {
            return Err(-31);
        }
        append(t, key, &ext)
    }
    pub(super) fn insert_dir_entry(
        &mut self,
        dir: u64,
        name: &[u8],
        target: Key,
        ty: u8,
        now: u64,
    ) -> Result<u64> {
        let t = &mut self.trees.fs;
        let upper = t
            .items
            .partition_point(|i| i.key <= Key(dir, DIR_INDEX, u64::MAX));
        let index = if upper > 0
            && t.items[upper - 1].key.0 == dir
            && t.items[upper - 1].key.1 == DIR_INDEX
        {
            t.items[upper - 1].key.2.checked_add(1).ok_or(-28)?
        } else {
            2
        };
        let mut entry = Bytes::zeros(30 + name.len())?;
        target.write(&mut entry);
        put64(&mut entry, 17, self.gen);
        put16(&mut entry, 27, name.len() as u16);
        entry[29] = ty;
        entry[30..].copy_from_slice(name);
        append(t, Key(dir, DIR_ITEM, hash(name)), &entry)?;
        t.add(Key(dir, DIR_INDEX, index), entry)?;
        let parent = t.edit(Key(dir, INODE_ITEM, 0), 160)?;
        let size = u64at(parent, 16)
            .checked_add(2 * name.len() as u64)
            .ok_or(EIO)?;
        put64(parent, 16, size);
        touch(parent, self.gen, now);
        Ok(index)
    }
    pub fn unlink(
        &mut self,
        v: &Volume,
        dir: u64,
        name: &[u8],
        isdir: bool,
        retain: bool,
        now: u64,
    ) -> Result<()> {
        if !valid(name) {
            return Err(-22);
        }
        let t = &mut self.trees.fs;
        writable_directory(t, dir, true)?;
        let (ino, loc, _) = find(t, dir, name)?;
        if loc != 1 || ino == v.rootino {
            return Err(UNSUPPORTED);
        }
        let inode = t.require(Key(ino, INODE_ITEM, 0), 160)?;
        let actual_dir = u32at(inode, 52) & 0o170000 == 0o040000;
        if isdir != actual_dir {
            return Err(if isdir { -20 } else { -21 });
        }
        if actual_dir
            && t.items
                .iter()
                .any(|i| i.key.0 == ino && i.key.1 == DIR_INDEX)
        {
            return Err(-39);
        }
        if u64at(inode, 64) & ((1 << 6) | (1 << 7)) != 0 {
            return Err(-1);
        }
        let links = u32at(inode, 40).checked_sub(1).ok_or(EIO)?;
        if links == 0 && retain {
            self.check_orphan_extents(ino)?;
        }
        self.detach_name(dir, name, ino, now)?;
        let t = &mut self.trees.fs;
        let inode = t.edit(Key(ino, INODE_ITEM, 0), 160)?;
        put32(inode, 40, links);
        touch(inode, self.gen, now);
        if links == 0 {
            if retain {
                t.add(Key(ORPHAN, ORPHAN_ITEM, ino), Bytes::new())?;
            } else {
                self.purge(v, ino)?;
            }
        }
        Ok(())
    }
    fn detach_name(&mut self, dir: u64, name: &[u8], ino: u64, now: u64) -> Result<()> {
        let index = self.remove_inode_ref(dir, name, ino)?;
        self.detach_dir_entry(dir, name, ino, index, now)
    }
    pub(super) fn remove_inode_ref(&mut self, dir: u64, name: &[u8], ino: u64) -> Result<u64> {
        let t = &mut self.trees.fs;
        let rk = Key(ino, INODE_REF, dir);
        let extended = Key(ino, 13, u64::from(crc(dir as u32, name)));
        let mut found = None;
        for (key, skip) in [(rk, 0), (extended, 8)] {
            let Ok(idx) = t.pos(key) else { continue };
            let refs = &t.items[idx].data;
            let mut pos = 0;
            while pos < refs.len() {
                let p = &refs[pos..];
                if p.len() < skip + 10 {
                    return Err(EIO);
                }
                let n = usize::from(u16at(p, skip + 8));
                let bytes = p.get(skip + 10..skip + 10 + n).ok_or(EIO)?;
                if (skip == 0 || u64at(p, 0) == dir) && bytes == name {
                    found = Some((key, pos, skip + 10 + n, u64at(p, skip)));
                    break;
                }
                pos += skip + 10 + n;
            }
            if found.is_some() {
                break;
            }
        }
        let (key, pos, len, index) = found.ok_or(EIO)?;
        remove_record(t, key, pos, len)?;
        Ok(index)
    }
    pub(super) fn detach_dir_entry(
        &mut self,
        dir: u64,
        name: &[u8],
        ino: u64,
        index: u64,
        now: u64,
    ) -> Result<()> {
        let t = &mut self.trees.fs;
        let idx = t.take(Key(dir, DIR_INDEX, index))?;
        if record(&idx)?.0 != name || u64at(&idx, 0) != ino {
            return Err(EIO);
        }
        let mut pos = 0;
        let dk = Key(dir, DIR_ITEM, hash(name));
        let bucket = t.require(dk, 30)?;
        loop {
            let (n, p) = record(&bucket[pos..])?;
            if n == name {
                break;
            }
            pos += p.len();
        }
        remove_record(t, dk, pos, 30 + name.len())?;
        let parent = t.edit(Key(dir, INODE_ITEM, 0), 160)?;
        let size = u64at(parent, 16)
            .checked_sub(2 * name.len() as u64)
            .ok_or(EIO)?;
        put64(parent, 16, size);
        touch(parent, self.gen, now);
        Ok(())
    }

    pub fn rename(
        &mut self,
        v: &Volume,
        old_dir: u64,
        old: &[u8],
        new_dir: u64,
        new: &[u8],
        noreplace: bool,
        retain_target: bool,
        now: u64,
    ) -> Result<()> {
        if !valid(old) || !valid(new) {
            return Err(-22);
        }
        let (ino, location, ty) = find(&self.trees.fs, old_dir, old)?;
        if location != 1 || ino == v.rootino {
            return Err(UNSUPPORTED);
        }
        let src = v.inode(ino)?;
        if u64at(src, 64) & ((1 << 6) | (1 << 7)) != 0 {
            return Err(-1);
        }
        let isdir = u32at(src, 52) & 0o170000 == 0o040000;
        writable_directory(&self.trees.fs, old_dir, true)?;
        writable_directory(&self.trees.fs, new_dir, false)?;
        if isdir && old_dir != new_dir {
            let mut parent = new_dir;
            // A directory has one INODE_REF to its parent. Bound the walk
            // even if a damaged disk contains a cycle.
            for _ in 0..=self.trees.fs.items.len() {
                if parent == ino {
                    return Err(-22);
                }
                if parent == v.rootino {
                    break;
                }
                let idx = self
                    .trees
                    .fs
                    .items
                    .partition_point(|i| i.key < Key(parent, INODE_REF, 0));
                let k = self.trees.fs.items.get(idx).ok_or(EIO)?.key;
                if k.0 != parent || k.1 != 12 {
                    return Err(UNSUPPORTED);
                }
                parent = k.2;
            }
            if parent != v.rootino {
                return Err(EIO);
            }
        }
        match find(&self.trees.fs, new_dir, new) {
            Ok((target, loc, _)) => {
                if noreplace {
                    return Err(-17);
                }
                if loc == ROOT_ITEM {
                    return Err(if isdir { -39 } else { -21 });
                }
                if target == ino {
                    return Ok(());
                }
                self.unlink(v, new_dir, new, isdir, retain_target, now)?;
            }
            Err(-2) => (),
            Err(e) => return Err(e),
        }
        self.detach_name(old_dir, old, ino, now)?;
        self.insert_name(new_dir, new, ino, ty, now)?;
        let p = self.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        put64(p, 8, self.gen);
        put64(p, 124, now);
        put32(p, 132, 0);
        Ok(())
    }
}
