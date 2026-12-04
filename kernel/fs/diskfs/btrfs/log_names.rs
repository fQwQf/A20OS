//! Apply authoritative directory-index ranges and packed inode references.
//! Link counts are fixed after all renames, so displaced files can reappear
//! under another name before their last reference is reclaimed.
use super::*;

fn refs(
    mut data: &[u8],
    key: Key,
    mut visit: impl FnMut(u64, u64, &[u8]) -> Result<()>,
) -> Result<()> {
    let off = if key.1 == EXTREF { 8 } else { 0 };
    while !data.is_empty() {
        if data.len() < off + 10 {
            return Err(EIO);
        }
        let parent = if off == 0 { key.2 } else { u64at(data, 0) };
        let index = u64at(data, off);
        let len = u16at(data, off + 8) as usize;
        let name = data.get(off + 10..off + 10 + len).ok_or(EIO)?;
        if parent == key.0 && name == b".." && off == 0 {
            // Each subvolume root has a reference to itself without a dir entry.
        } else if !name::valid(name)
            || index < 2
            || (off != 0 && key.2 != u64::from(crc(parent as u32, name)))
        {
            return Err(EIO);
        }
        visit(parent, index, name)?;
        data = &data[off + 10 + len..];
    }
    Ok(())
}

fn remove(tx: &mut Transaction, key: Key, fixups: &mut List<u64>) -> Result<()> {
    let item = tx.trees.fs.take(key)?;
    let (name, entry) = name::record(&item)?;
    if entry.len() != item.len() || entry[8] != INODE_ITEM {
        return Err(UNSUPPORTED);
    }
    let ino = u64at(entry, 0);
    if tx.remove_inode_ref(key.0, name, ino)? != key.2 {
        return Err(EIO);
    }
    let hash = Key(key.0, DIR_ITEM, name::hash(name));
    let bucket = tx.trees.fs.require(hash, 30)?;
    let mut pos = 0;
    loop {
        let (n, p) = name::record(&bucket[pos..])?;
        if n == name {
            if Key::read(p) != Key::read(entry) {
                return Err(EIO);
            }
            break;
        }
        pos += p.len();
    }
    name::remove_record(&mut tx.trees.fs, hash, pos, entry.len())?;
    let dir = tx.trees.fs.edit(Key(key.0, INODE_ITEM, 0), 160)?;
    let size = u64at(dir, 16)
        .checked_sub(2 * name.len() as u64)
        .ok_or(EIO)?;
    put64(dir, 16, size);
    fixups.push(ino)
}

fn install(
    tx: &mut Transaction,
    dir: u64,
    index: u64,
    ino: u64,
    name: &[u8],
    extended: bool,
    fixups: &mut List<u64>,
) -> Result<()> {
    if dir == ino && name == b".." {
        return Ok(());
    }
    let fs = &tx.trees.fs;
    let parent = Key(dir, INODE_ITEM, 0);
    let child = Key(ino, INODE_ITEM, 0);
    if fs.pos(parent).is_err() || fs.pos(child).is_err() {
        return Ok(());
    }
    if index < 2 || !name::valid(name) || u32at(fs.require(parent, 160)?, 52) & 0o170000 != 0o040000
    {
        return Err(EIO);
    }
    let ty = name::file_type(u32at(fs.require(child, 160)?, 52)).map_err(|_| EIO)?;
    let key = Key(dir, DIR_INDEX, index);
    if let Ok(at) = fs.pos(key) {
        let (n, p) = name::record(&fs.items[at].data)?;
        if n == name && Key::read(p) == child && p[29] == ty {
            return Ok(());
        }
        remove(tx, key, fixups)?;
    }
    match name::find(&tx.trees.fs, dir, name) {
        Ok(_) => {
            let mut conflict = None;
            for i in items(&tx.trees.fs, dir, DIR_INDEX) {
                if name::record(&i.data)?.0 == name {
                    conflict = Some(i.key);
                    break;
                }
            }
            remove(tx, conflict.ok_or(EIO)?, fixups)?;
        }
        Err(-2) => (),
        Err(e) => return Err(e),
    }
    let mut entry = Bytes::zeros(30 + name.len())?;
    child.write(&mut entry);
    put64(&mut entry, 17, tx.gen);
    put16(&mut entry, 27, name.len() as u16);
    entry[29] = ty;
    entry[30..].copy_from_slice(name);
    name::append(
        &mut tx.trees.fs,
        Key(dir, DIR_ITEM, name::hash(name)),
        &entry,
    )?;
    tx.trees.fs.add(key, entry)?;
    tx.insert_inode_ref(dir, name, ino, index, extended)?;
    let inode = tx.trees.fs.edit(parent, 160)?;
    let size = u64at(inode, 16)
        .checked_add(2 * name.len() as u64)
        .ok_or(EIO)?;
    put64(inode, 16, size);
    fixups.push(ino)
}

pub(super) fn replay(tx: &mut Transaction, log: &Tree, fixups: &mut List<u64>) -> Result<()> {
    for i in log.items.iter().filter(|i| i.key.1 == DIR_RANGE) {
        if ignored(log, i.key.0)? {
            continue;
        }
        if i.data.len() != 8 || u64at(&i.data, 0) < i.key.2 {
            return Err(EIO);
        }
        let fs = &tx.trees.fs;
        let mut stale = List::new();
        for old in items(fs, i.key.0, DIR_INDEX)
            .skip_while(|old| old.key.2 < i.key.2)
            .take_while(|old| old.key.2 <= u64at(&i.data, 0))
        {
            if log.pos(old.key).is_err() {
                stale.push(old.key)?;
            }
        }
        for key in stale.iter() {
            remove(tx, *key, fixups)?;
        }
    }
    // A logged ref bucket is authoritative for all names packed in that key.
    for i in log
        .items
        .iter()
        .filter(|i| matches!(i.key.1, INODE_REF | EXTREF))
    {
        if ignored(log, i.key.0)? {
            continue;
        }
        if let Ok(at) = tx.trees.fs.pos(i.key) {
            let mut stale = List::new();
            refs(&tx.trees.fs.items[at].data, i.key, |dir, index, name| {
                if dir == i.key.0 && name == b".." {
                    return Ok(());
                }
                let mut found = false;
                refs(&i.data, i.key, |d, k, n| {
                    found |= d == dir && k == index && n == name;
                    Ok(())
                })?;
                if !found {
                    stale.push(Key(dir, DIR_INDEX, index))?;
                }
                Ok(())
            })?;
            for k in stale.iter() {
                remove(tx, *k, fixups)?;
            }
        }
    }
    for i in log.items.iter().filter(|i| i.key.1 == DIR_INDEX) {
        if ignored(log, i.key.0)? {
            continue;
        }
        let (name, p) = name::record(&i.data)?;
        if p.len() != i.data.len() {
            return Err(EIO);
        }
        if p[8] == ROOT_ITEM {
            if name::find(&tx.trees.fs, i.key.0, name)? != (u64at(p, 0), ROOT_ITEM, 2) {
                return Err(UNSUPPORTED);
            }
            continue;
        }
        if p[8] != INODE_ITEM || u64at(p, 9) != 0 {
            return Err(EIO);
        }
        let ino = u64at(p, 0);
        let ext = Key(ino, EXTREF, u64::from(crc(i.key.0 as u32, name)));
        // Defer to the packed reference when Linux logged it, retaining the
        // same representation even for directories with thousands of hardlinks.
        let mut later = false;
        for k in [Key(ino, INODE_REF, i.key.0), ext] {
            if let Ok(at) = log.pos(k) {
                refs(&log.items[at].data, k, |d, n, b| {
                    later |= d == i.key.0 && n == i.key.2 && b == name;
                    Ok(())
                })?;
            }
        }
        if !later {
            install(tx, i.key.0, i.key.2, ino, name, false, fixups)?;
        }
    }
    for i in log
        .items
        .iter()
        .filter(|i| matches!(i.key.1, INODE_REF | EXTREF))
    {
        if ignored(log, i.key.0)? {
            continue;
        }
        refs(&i.data, i.key, |dir, index, name| {
            install(tx, dir, index, i.key.0, name, i.key.1 == EXTREF, fixups)
        })?;
    }
    Ok(())
}

pub(super) fn fix_links(tx: &mut Transaction, v: &Volume, fixups: &mut List<u64>) -> Result<()> {
    let root = u64at(subvolume::fs_item(&tx.trees.root, tx.fsid)?, 168);
    while !fixups.is_empty() {
        let ino = fixups.remove(fixups.len() - 1);
        let key = Key(ino, INODE_ITEM, 0);
        if tx.trees.fs.pos(key).is_err() {
            continue;
        }
        let mut count = 0u32;
        for i in items(&tx.trees.fs, ino, INODE_REF).chain(items(&tx.trees.fs, ino, EXTREF)) {
            refs(&i.data, i.key, |_, _, _| {
                count = count.checked_add(1).ok_or(EIO)?;
                Ok(())
            })?;
        }
        if count != 0 || ino == root {
            put32(tx.trees.fs.edit(key, 160)?, 40, count.max(1));
            continue;
        }
        loop {
            let child = items(&tx.trees.fs, ino, DIR_INDEX).next().map(|i| i.key);
            let Some(child) = child else {
                break;
            };
            remove(tx, child, fixups)?;
        }
        tx.purge(v, ino)?;
        let orphan = Key(ORPHAN, ORPHAN_ITEM, ino);
        if tx.trees.fs.pos(orphan).is_ok() {
            tx.trees.fs.take(orphan)?;
        }
    }
    Ok(())
}
