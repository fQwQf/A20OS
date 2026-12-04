//! Recover the fsync trees named by the last superblock. Every subvolume is
//! staged in one COW transaction. Its log remains replayable until publication.
use super::*;
use file::{Extent, CSUM_ID, FILE_EXTENT};
const LOG: u64 = u64::MAX - 5;
const XATTR: u8 = 24;
const EXTREF: u8 = 13;
const DIR_RANGE: u8 = 72;

#[path = "log_names.rs"]
mod names;

fn items(t: &Tree, ino: u64, kind: u8) -> impl Iterator<Item = &Entry> {
    let at = t.items.partition_point(|i| i.key < Key(ino, kind, 0));
    t.items[at..]
        .iter()
        .take_while(move |i| i.key.0 == ino && i.key.1 == kind)
}

fn ignored(log: &Tree, ino: u64) -> Result<bool> {
    let key = Key(ino, INODE_ITEM, 0);
    Ok(log.pos(key).is_ok() && u32at(log.require(key, 160)?, 40) == 0)
}

pub(super) fn recover(v: &mut Volume) -> Result<()> {
    let mut tx = Transaction::begin_with_fs(v, false)?;
    let block = Block {
        addr: u64at(&tx.disk.sb, 96),
        level: tx.disk.sb[200],
    };
    let roots = tx.disk.load_tree(LOG, block, tx.gen)?;
    let mut logs = List::new();
    let mut ranges = List::new();
    let node = tx.disk.node as u64;
    for i in tx.trees.ext.items.iter() {
        match i.key.1 {
            168 => ranges.push((
                i.key.0,
                i.key.0.checked_add(i.key.2).ok_or(EIO)?,
                u64at(tx.trees.ext.require(i.key, 24)?, 16) == 1,
                0,
            ))?,
            169 => ranges.push((
                i.key.0,
                i.key.0.checked_add(node).ok_or(EIO)?,
                false,
                i.key.2,
            ))?,
            _ => (),
        }
    }
    let committed_ranges = ranges.len();
    for i in roots.items.iter() {
        let id = i.key.2;
        if i.key != Key(LOG, ROOT_ITEM, id)
            || !subvolume::is_filesystem(id)
            || i.data.len() < 239
            || u64at(&i.data, 160) != tx.gen
        {
            return Err(EIO);
        }
        let log = tx.disk.load_tree(
            LOG,
            Block {
                addr: u64at(&i.data, 176),
                level: i.data[238],
            },
            tx.gen,
        )?;
        for e in log.items.iter() {
            match e.key.1 {
                INODE_ITEM if e.key.2 == 0 && e.data.len() == 160 => (),
                INODE_REF
                | EXTREF
                | XATTR
                | DIR_RANGE
                | DIR_ITEM
                | DIR_INDEX
                | verity::DESC
                | verity::MERKLE => (),
                EXTENT_CSUM if e.key.0 == CSUM_ID => (),
                FILE_EXTENT => {
                    let extent = Extent::parse(&e.data)?;
                    if extent.disk != 0 {
                        tx.alloc
                            .pin_log(&tx.disk, extent.disk, extent.disk_len, 1)?;
                        ranges.push((extent.disk, extent.disk + extent.disk_len, true, 0))?;
                    }
                }
                _ => return Err(UNSUPPORTED),
            }
        }
        for b in log.blocks.iter() {
            tx.alloc.pin_log(&tx.disk, b.addr, node, 4)?;
            ranges.push((b.addr, b.addr + node, false, u64::from(b.level)))?;
        }
        match subvolume::fs_item(&tx.trees.root, id) {
            Ok(r) if u64at(r, 208) == 0 => logs.push((id, log))?,
            Err(-2) => (),
            Ok(_) => return Err(EIO),
            Err(e) => return Err(e),
        }
    }
    for b in roots.blocks.iter() {
        tx.alloc.pin_log(&tx.disk, b.addr, node, 4)?;
        ranges.push((b.addr, b.addr + node, false, u64::from(b.level)))?;
    }
    let stale_inputs = if v.d.mixed_generations {
        Some(List::from_slice(&ranges[committed_ranges..])?)
    } else {
        None
    };
    ranges.sort_unstable();
    if ranges
        .windows(2)
        .any(|r| r[0].1 > r[1].0 && !(r[0] == r[1] && r[0].2))
    {
        return Err(EIO);
    }
    tx.alloc.merge_pins();
    if let Some(inputs) = stale_inputs {
        // A Linux fsync log points at data written since the last stripe-tree
        // root. Conventional members use the chunk write locations for those
        // intervals. The temporary map also lets a returning replica resync.
        if tx.disk.rst.is_some() {
            for (_, log) in logs.iter() {
                for item in log.items.iter().filter(|i| i.key.1 == FILE_EXTENT) {
                    if let Some((at, len)) = stripe_tree::initialized(&Extent::parse(&item.data)?) {
                        tx.disk.recover_stripes(at, len)?;
                    }
                }
            }
            tx.disk.reindex_stripes()?;
        }
        core::mem::swap(&mut tx.disk.rst, &mut v.d.rst);
        let result = resync(v, &inputs, &logs, tx.gen);
        core::mem::swap(&mut tx.disk.rst, &mut v.d.rst);
        result?;
        // Drop the temporary log stripes and acknowledge the repaired
        // members without discarding chunk edits already staged by the replay.
        tx.disk.rst =
            v.d.rst
                .as_ref()
                .map(stripe_tree::StripeTree::fork)
                .transpose()?;
        tx.disk.note_published(u64at(&v.d.sb, 72));
    }
    for (id, _) in logs.iter() {
        tx.prepare_shared(*id)?;
    }
    // Secure new references before removing any old mappings, including a
    // sole old reference in another subvolume to an extent reused by the log.
    for (id, log) in logs.iter() {
        for item in log.items.iter().filter(|i| i.key.1 == FILE_EXTENT) {
            let e = Extent::parse(&item.data)?;
            if e.disk == 0 || ignored(log, item.key.0)? {
                continue;
            }
            if let Some((at, len)) = stripe_tree::initialized(&e) {
                tx.disk.recover_stripes(at, len)?;
            }
            let k = Key(e.disk, 168, e.disk_len);
            let reference = Transaction::extent_reference(*id, item.key, &e);
            if tx.trees.ext.pos(k).is_ok() {
                backref::change(&mut tx.trees.ext, k, reference, true)?;
            } else {
                tx.add_extent_ref(k, reference)?;
            }
        }
    }
    for (id, log) in logs.iter() {
        if *id == tx.fsid {
            replay(&mut tx, v, log)?;
            tx.write_fs = true;
        } else {
            let mut fs = load_root(&mut tx.disk, &tx.trees.root, *id)?;
            core::mem::swap(&mut tx.trees.fs, &mut fs);
            tx.fsid = *id;
            replay(&mut tx, v, log)?;
            tx.fsid = v.fsid;
            core::mem::swap(&mut tx.trees.fs, &mut fs);
            tx.stage_tree(*id, &mut fs)?;
        }
    }
    // prepare_shared may have retired the active root while unsharing a sibling.
    tx.write_fs |= tx.trees.fs.blocks.is_empty();
    tx.enforce_quota = false;
    put64(&mut tx.disk.sb, 96, 0);
    replace::record_suspension(v, &mut tx)?;
    put64(&mut tx.disk.sb, 104, 0);
    tx.disk.sb[200] = 0;
    tx.commit(v)?;
    replace::note_suspension(v);
    v.next_ino = Volume::check_fs(&v.t.fs, v.rootino)?;
    Ok(())
}

// A returning device must contain both generations of reachable blocks
// before it can publish a super that points at this log. The extra extent
// descriptors below are used only by the replica copier.
fn resync(
    v: &mut Volume,
    inputs: &[(u64, u64, bool, u64)],
    logs: &[(u64, Tree)],
    gen: u64,
) -> Result<()> {
    let mut ext = v.t.ext.fork()?;
    let mut cs = v.t.cs.fork()?;
    for &(start, end, data, level) in inputs {
        let k = if data {
            Key(start, 168, end - start)
        } else {
            Key(start, 169, level)
        };
        if ext.pos(k).is_err() {
            let mut header = Bytes::zeros(24)?;
            put64(&mut header, 8, gen);
            put64(&mut header, 16, if data { 1 } else { 2 });
            ext.add(k, header)?;
        }
    }
    let sector = v.d.sector as u64;
    let width = v.d.csum.size();
    for (_, log) in logs {
        for i in items(log, CSUM_ID, EXTENT_CSUM) {
            if i.data.is_empty() || i.data.len() % width != 0 || i.key.2 % sector != 0 {
                return Err(EIO);
            }
            let len = (i.data.len() / width) as u64 * sector;
            file::remove_sums(&mut cs, i.key.2, len, sector, width)?;
            cs.add(i.key, Bytes::from_slice(&i.data)?)?;
        }
    }
    core::mem::swap(&mut v.t.ext, &mut ext);
    core::mem::swap(&mut v.t.cs, &mut cs);
    let result = replace::resync_returned(v);
    v.t.ext = ext;
    v.t.cs = cs;
    result
}

fn replay(tx: &mut Transaction, v: &Volume, log: &Tree) -> Result<()> {
    let sector = tx.disk.sector as u64;
    let mut fixups = List::new();
    for i in log
        .items
        .iter()
        .filter(|i| i.key.1 == INODE_ITEM && u32at(&i.data, 40) != 0)
    {
        let ino = i.key.0;
        let mut data = Bytes::from_slice(&i.data)?;
        let mode = u32at(&data, 52) & 0o170000;
        let size = u64at(&data, 16);
        let partial = u64at(&data, 0) == 0;
        if partial {
            put64(&mut data, 0, tx.gen);
        }
        if tx.trees.fs.pos(i.key).is_ok() {
            let mut old = tx.trees.fs.take(i.key)?;
            if old.len() != 160 || u32at(&old, 52) & 0o170000 != mode {
                return Err(EIO);
            }
            if partial {
                if mode == 0o100000 && size != 0 {
                    put64(&mut old, 16, size);
                }
                data = old;
            } else if mode == 0o040000 {
                put64(&mut data, 16, u64at(&old, 16));
            }
        } else if mode == 0o040000 {
            put64(&mut data, 16, 0);
        }
        let size = u64at(&data, 16);
        tx.trees.fs.add(i.key, data)?;
        if mode == 0o100000 {
            let end = size.checked_next_multiple_of(sector).ok_or(EIO)?;
            drop_mappings(tx, v, ino, end, u64::MAX)?;
        }
        let mut at = tx
            .trees
            .fs
            .items
            .partition_point(|i| i.key < Key(ino, XATTR, 0));
        while tx
            .trees
            .fs
            .items
            .get(at)
            .is_some_and(|i| i.key.0 == ino && i.key.1 == XATTR)
        {
            if log.pos(tx.trees.fs.items[at].key).is_err() {
                tx.trees.fs.items.remove(at);
            } else {
                at += 1;
            }
        }
        fixups.push(ino)?;
    }
    names::replay(tx, log, &mut fixups)?;
    for i in log.items.iter() {
        if matches!(i.key.1, verity::DESC | verity::MERKLE) {
            if ignored(log, i.key.0)? {
                continue;
            }
            let inode = tx.trees.fs.require(Key(i.key.0, INODE_ITEM, 0), 160)?;
            if verity::enabled(inode) {
                if tx.trees.fs.pos(i.key).is_ok() {
                    tx.trees.fs.take(i.key)?;
                }
                tx.trees.fs.add(i.key, Bytes::from_slice(&i.data)?)?;
            }
            continue;
        }
        if !matches!(i.key.1, XATTR | FILE_EXTENT) || ignored(log, i.key.0)? {
            continue;
        }
        tx.trees.fs.require(Key(i.key.0, INODE_ITEM, 0), 160)?;
        if i.key.1 == XATTR {
            let mut rest = &i.data[..];
            while !rest.is_empty() {
                let (attr, value) = metadata::xrecord(rest)?;
                if name::hash(attr) != i.key.2 {
                    return Err(EIO);
                }
                rest = &rest[30 + attr.len() + value.len()..];
            }
            if tx.trees.fs.pos(i.key).is_ok() {
                tx.trees.fs.take(i.key)?;
            }
        } else {
            let e = Extent::parse(&i.data)?;
            if i.key.2 % sector != 0
                || (e.kind == 0 && (i.key.2 != 0 || e.len > sector))
                || (e.kind != 0 && (e.len % sector != 0 || e.offset % sector != 0))
            {
                return Err(EIO);
            }
            let end = i
                .key
                .2
                .checked_add(e.len)
                .and_then(|n| n.checked_next_multiple_of(sector))
                .ok_or(EIO)?;
            drop_mappings(tx, v, i.key.0, i.key.2, end)?;
            if e.kind != 0 && e.disk == 0 && u64at(&tx.disk.sb, 188) & (1 << 9) != 0 {
                continue;
            }
        }
        tx.trees.fs.add(i.key, Bytes::from_slice(&i.data)?)?;
    }
    for i in log
        .items
        .iter()
        .filter(|i| i.key.1 == FILE_EXTENT && i.data[20] == 1)
    {
        let e = Extent::parse(&i.data)?;
        if e.disk == 0 || ignored(log, i.key.0)? {
            continue;
        }
        let inode = tx.trees.fs.require(Key(i.key.0, INODE_ITEM, 0), 160)?;
        if u64at(inode, 64) & 1 != 0 {
            continue;
        }
        let (start, len) = if e.compression == 0 {
            (e.disk + e.offset, e.len)
        } else {
            (e.disk, e.disk_len)
        };
        replay_sums(tx, log, start, len)?;
    }
    for i in log
        .items
        .iter()
        .filter(|i| i.key.1 == INODE_ITEM && u32at(&i.data, 40) != 0)
    {
        let mut bytes = 0u64;
        for m in items(&tx.trees.fs, i.key.0, FILE_EXTENT) {
            let e = Extent::parse(&m.data)?;
            if e.kind == 0 || e.disk != 0 {
                bytes = bytes.checked_add(e.len).ok_or(EIO)?;
            }
        }
        put64(tx.trees.fs.edit(i.key, 160)?, 24, bytes);
        let inode = tx.trees.fs.require(i.key, 160)?;
        if verity::enabled(inode) {
            let desc = verity::Descriptor::load(&tx.trees.fs, i.key.0, inode, tx.disk.sector)?;
            desc.check_storage(&tx.trees.fs, i.key.0)?;
            let features = u64at(&tx.disk.sb, 180) | verity::FEATURE;
            put64(&mut tx.disk.sb, 180, features);
        }
    }
    names::fix_links(tx, v, &mut fixups)
}

fn drop_mappings(tx: &mut Transaction, v: &Volume, ino: u64, start: u64, end: u64) -> Result<()> {
    let mut remove = List::new();
    let mut pieces = List::new();
    for i in items(&tx.trees.fs, ino, FILE_EXTENT) {
        let e = Extent::parse(&i.data)?;
        let last = i.key.2.checked_add(e.len).ok_or(EIO)?;
        if last <= start || i.key.2 >= end {
            continue;
        }
        if e.kind != 0 {
            if i.key.2 < start {
                pieces.push(file::reflink::piece(i, i.key, i.key.2, start)?)?;
            }
            if end < last {
                pieces.push(file::reflink::piece(
                    i,
                    Key(ino, FILE_EXTENT, end),
                    end,
                    last,
                )?)?;
            }
        }
        remove.push(i.key)?;
    }
    for i in pieces.iter() {
        let e = Extent::parse(&i.data)?;
        if e.disk != 0 {
            backref::change(
                &mut tx.trees.ext,
                Key(e.disk, 168, e.disk_len),
                Transaction::extent_reference(tx.fsid, i.key, &e),
                true,
            )?;
        }
    }
    for key in remove.iter() {
        tx.release_data(v, *key)?;
    }
    while !pieces.is_empty() {
        let item = pieces.remove(pieces.len() - 1);
        tx.trees.fs.add(item.key, item.data)?;
    }
    Ok(())
}

fn replay_sums(tx: &mut Transaction, log: &Tree, start: u64, len: u64) -> Result<()> {
    let sector = tx.disk.sector as u64;
    let width = tx.disk.csum.size();
    let end = start.checked_add(len).ok_or(EIO)?;
    let mut pos = start;
    while pos < end {
        let key = Key(CSUM_ID, EXTENT_CSUM, pos);
        let at = log.items.partition_point(|i| i.key <= key);
        if let Some(i) = at
            .checked_sub(1)
            .map(|n| &log.items[n])
            .filter(|i| i.key.0 == CSUM_ID && i.key.1 == EXTENT_CSUM)
        {
            if i.key.2 % sector != 0 || i.data.len() % width != 0 {
                return Err(EIO);
            }
            let off = (pos - i.key.2) / sector;
            let count = (i.data.len() / width) as u64;
            if off < count {
                let n = (count - off).min((end - pos) / sector);
                file::remove_sums(&mut tx.trees.cs, pos, n * sector, sector, width)?;
                tx.trees.cs.add(
                    key,
                    Bytes::from_slice(&i.data[off as usize * width..(off + n) as usize * width])?,
                )?;
                pos += n * sector;
                continue;
            }
        }
        // Unmodified portions of shared extents can use committed checksums.
        if file::sector_sum(&tx.trees.cs, pos, sector, width)?.is_none() {
            return Err(EIO);
        }
        pos += sector;
    }
    Ok(())
}
