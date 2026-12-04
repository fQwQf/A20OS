//! Btrfs direct and shared data references. New keyed references can coexist
//! with inline references and use linear probing for hash collisions.
use super::*;

const EXTENT: u8 = 168;
const DATA_REF: u8 = 178;
const SHARED_DATA_REF: u8 = 184;
pub const OWNER_REF: u8 = 172;
const REF_SIZE: usize = 28;

// The optional squota owner precedes all counted references. It survives
// quota disable and is removed only with the last real reference.
pub fn data_owner(p: &[u8]) -> Result<Option<u64>> {
    if p.get(24) != Some(&OWNER_REF) {
        return Ok(None);
    }
    Ok(Some(u64at(p.get(25..33).ok_or(EIO)?, 0)))
}

fn first_reference(p: &[u8]) -> Result<usize> {
    Ok(if data_owner(p)?.is_some() { 33 } else { 24 })
}

#[derive(Clone, Copy)]
pub struct DataRef {
    pub root: u64,
    pub ino: u64,
    pub offset: u64,
}

impl DataRef {
    fn hash(self) -> u64 {
        let hi = crc(!0, &self.root.to_le_bytes());
        let lo = crc(crc(!0, &self.ino.to_le_bytes()), &self.offset.to_le_bytes());
        (u64::from(hi) << 31) ^ u64::from(lo)
    }
    fn matches(self, p: &[u8]) -> bool {
        u64at(p, 0) == self.root && u64at(p, 8) == self.ino && u64at(p, 16) == self.offset
    }
    pub fn encode(self) -> Result<Bytes> {
        let mut p = Bytes::zeros(REF_SIZE)?;
        put64(&mut p, 0, self.root);
        put64(&mut p, 8, self.ino);
        put64(&mut p, 16, self.offset);
        put32(&mut p, 24, 1);
        Ok(p)
    }
}

#[derive(Clone, Copy)]
enum Location {
    Inline(usize),
    Keyed(Key),
    Vacant(Key),
}
fn locate(tree: &Tree, extent: Key, reference: DataRef) -> Result<Location> {
    let p = tree.require(extent, 24)?;
    if extent.1 != EXTENT || u64at(p, 16) != 1 || u64at(p, 0) == 0 {
        return Err(EIO);
    }
    let mut off = first_reference(p)?;
    while off < p.len() {
        let len = match p[off] {
            DATA_REF => REF_SIZE,
            SHARED_DATA_REF => 12,
            _ => return Err(UNSUPPORTED),
        };
        let data = p.get(off + 1..off + 1 + len).ok_or(EIO)?;
        if p[off] == DATA_REF && reference.matches(data) {
            return Ok(Location::Inline(off));
        }
        off += 1 + len;
    }
    let start = Key(extent.0, DATA_REF, reference.hash());
    let mut free = start;
    // A deleted collision may leave a hole before an existing matching ref.
    let first = tree.items.partition_point(|i| i.key < start);
    for item in tree.items[first..]
        .iter()
        .take_while(|i| i.key.0 == extent.0 && i.key.1 == DATA_REF)
    {
        if item.data.len() != REF_SIZE {
            return Err(EIO);
        }
        if reference.matches(&item.data) {
            return Ok(Location::Keyed(item.key));
        }
        if item.key == free {
            free.2 = free.2.checked_add(1).ok_or(-28)?;
        }
    }
    Ok(Location::Vacant(free))
}

pub fn check(tree: &Tree, extent: Key, reference: DataRef) -> Result<()> {
    match locate(tree, extent, reference)? {
        Location::Vacant(_) => Err(UNSUPPORTED),
        _ => Ok(()),
    }
}

// Splitting a preallocation can create several references with the same
// root, inode and file-to-disk offset. They map disjoint bytes of one inode.
pub fn exclusive(tree: &Tree, extent: Key, reference: DataRef) -> Result<bool> {
    let total = u64at(tree.require(extent, 24)?, 0);
    let count = match locate(tree, extent, reference)? {
        Location::Inline(off) => u32at(tree.require(extent, off + 1 + REF_SIZE)?, off + 25),
        Location::Keyed(key) => u32at(tree.require(key, REF_SIZE)?, 24),
        Location::Vacant(_) => return Ok(false),
    };
    if count == 0 || u64::from(count) > total {
        return Err(EIO);
    }
    Ok(u64::from(count) == total)
}

pub fn change(tree: &mut Tree, extent: Key, reference: DataRef, add: bool) -> Result<bool> {
    let loc = locate(tree, extent, reference)?;
    let refs = u64at(tree.require(extent, 24)?, 0);
    let total = if add {
        refs.checked_add(1)
    } else {
        refs.checked_sub(1)
    }
    .ok_or(EIO)?;
    match loc {
        Location::Vacant(key) => {
            if !add {
                return Err(UNSUPPORTED);
            }
            tree.add(key, reference.encode()?)?;
        }
        _ => {
            let (key, at) = match loc {
                Location::Inline(off) => (extent, off + 1),
                Location::Keyed(key) => (key, 0),
                Location::Vacant(_) => unreachable!(),
            };
            let p = tree.edit(key, at + REF_SIZE)?;
            let count = u32at(p, at + 24);
            if count == 0 || u64::from(count) > refs {
                return Err(EIO);
            }
            if add || count > 1 {
                put32(
                    p,
                    at + 24,
                    if add {
                        count.checked_add(1).ok_or(-75)?
                    } else {
                        count - 1
                    },
                );
            } else if let Location::Inline(off) = loc {
                name::remove_record(tree, extent, off, 1 + REF_SIZE)?;
            } else {
                tree.take(key)?;
            }
        }
    }
    if total == 0 {
        let header = tree.take(extent)?;
        if header.len() != first_reference(&header)? {
            return Err(EIO);
        }
    } else {
        put64(tree.edit(extent, 24)?, 0, total);
    }
    Ok(total == 0)
}

// The replacement trees already hold a direct reference to this allocation.
// Drop one reference held by a full-backref leaf that is being retired.
pub fn drop_leaf(tree: &mut Tree, extent: Key, leaf: u64) -> Result<()> {
    let header = tree.require(extent, 24)?;
    let refs = u64at(header, 0);
    if refs <= 1 {
        return Err(EIO);
    }
    let mut off = first_reference(header)?;
    let mut found = None;
    while off < header.len() {
        let len = match header[off] {
            DATA_REF => REF_SIZE,
            SHARED_DATA_REF => 12,
            _ => return Err(UNSUPPORTED),
        };
        let data = header.get(off + 1..off + 1 + len).ok_or(EIO)?;
        if header[off] == SHARED_DATA_REF && u64at(data, 0) == leaf {
            found = Some(off);
            break;
        }
        off += 1 + len;
    }
    let (key, at) = found.map_or((Key(extent.0, SHARED_DATA_REF, leaf), 0), |off| {
        (extent, off + 9)
    });
    let data = tree.edit(key, at + 4)?;
    let count = u32at(data, at);
    if count == 0 || u64::from(count) >= refs {
        return Err(EIO);
    }
    if count > 1 {
        put32(data, at, count - 1);
    } else if let Some(off) = found {
        name::remove_record(tree, key, off, 13)?;
    } else {
        tree.take(key)?;
    }
    put64(tree.edit(extent, 24)?, 0, refs - 1);
    Ok(())
}
