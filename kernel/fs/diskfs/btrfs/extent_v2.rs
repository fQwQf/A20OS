//! Extent-tree-v2 chooses the extent, checksum and free-space roots by block
//! group. Keep one ordered in-memory view of each tree for filesystem edits.
use super::*;

pub(super) const FEATURE: u64 = 1 << 13;

pub(super) fn enabled(sb: &[u8]) -> bool {
    u64at(sb, 188) & FEATURE != 0
}

fn root_count(root: &Tree, id: u64) -> Result<usize> {
    let first = root
        .items
        .partition_point(|i| i.key < Key(id, ROOT_ITEM, 0));
    let mut count = 0;
    for i in root.items[first..]
        .iter()
        .take_while(|i| i.key.0 == id && i.key.1 == ROOT_ITEM)
    {
        if i.key.2 != count as u64 || i.data.len() < 239 {
            return Err(EIO);
        }
        count += 1;
    }
    if count == 0 {
        Err(EIO)
    } else {
        Ok(count)
    }
}

pub(super) fn count(d: &Disk, root: &Tree) -> Result<usize> {
    if enabled(&d.sb) {
        root_count(root, 2)
    } else {
        Ok(0)
    }
}

pub(super) fn validate(d: &Disk, root: &Tree, groups: &Tree) -> Result<()> {
    let count = root_count(root, 2)?;
    if root_count(root, 7)? != count
        || root_count(root, 10)? != count
        || groups.items.len() != d.chunks.len()
    {
        return Err(EIO);
    }
    for c in d.chunks.iter() {
        let group = groups.require(Key(c.start, 192, c.len), 24)?;
        if u64at(group, 8) >= count as u64 || u64at(group, 16) != c.flags {
            return Err(EIO);
        }
    }
    Ok(())
}

pub(super) fn new_group_id(d: &Disk, root: &Tree, addr: u64) -> Result<u64> {
    let div = if d.capacity <= 10 << 30 {
        128 << 20
    } else {
        1 << 30
    };
    Ok(addr / div % root_count(root, 2)? as u64)
}

fn group_at(groups: &Tree, addr: u64) -> Result<&Entry> {
    let i = groups.items.partition_point(|i| i.key.0 <= addr);
    groups.items[..i]
        .last()
        .filter(|entry| {
            entry.key.1 == 192 && entry.data.len() >= 24 && addr - entry.key.0 < entry.key.2
        })
        .ok_or(EIO)
}

fn item_index(d: &Disk, groups: &Tree, id: u64, item: &Entry) -> Result<usize> {
    let addr = if id == 7 { item.key.2 } else { item.key.0 };
    let mut group = group_at(groups, addr)?;
    let index = u64at(&group.data, 8);
    if id == 7 {
        let width = d.csum.size();
        let sector = d.sector as u64;
        if item.key.0 != file::CSUM_ID
            || item.key.1 != EXTENT_CSUM
            || item.data.is_empty()
            || item.data.len() % width != 0
            || addr % sector != 0
        {
            return Err(EIO);
        }
        let bytes = (item.data.len() / width) as u64 * sector;
        let end = addr.checked_add(bytes).ok_or(EIO)?;
        while group.key.0 + group.key.2 < end {
            group = group_at(groups, group.key.0 + group.key.2)?;
            if u64at(&group.data, 8) != index {
                return Err(EIO);
            }
        }
    }
    usize::try_from(index).map_err(|_| EIO)
}

pub(super) fn load(d: &mut Disk, root: &Tree, groups: Option<&Tree>, id: u64) -> Result<Tree> {
    if !enabled(&d.sb) {
        return load_root(d, root, id);
    }
    let groups = groups.ok_or(EIO)?;
    let mut all = Tree::new();
    for index in 0..root_count(root, id)? {
        let mut tree = load_root_key(d, root, Key(id, ROOT_ITEM, index as u64))?;
        for &block in tree.blocks.iter() {
            all.blocks.push(block)?;
        }
        while let Some(i) = tree.items.len().checked_sub(1) {
            let item = tree.items.remove(i);
            if item_index(d, groups, id, &item)? != index {
                return Err(EIO);
            }
            all.items.push(item)?;
        }
    }
    all.items.sort_unstable_by_key(|i| i.key);
    if all.items.windows(2).any(|w| w[0].key == w[1].key) {
        return Err(EIO);
    }
    Ok(all)
}

pub(super) fn partition<'a>(
    d: &Disk,
    groups: Option<&Tree>,
    id: u64,
    count: usize,
    tree: &'a Tree,
) -> Result<Option<List<List<&'a Entry>>>> {
    if !enabled(&d.sb) {
        return Ok(None);
    }
    let groups = groups.ok_or(EIO)?;
    let mut parts = List::new();
    for _ in 0..count {
        parts.push(List::new())?;
    }
    for item in tree.items.iter() {
        let index = item_index(d, groups, id, item)?;
        parts.get_mut(index).ok_or(EIO)?.push(item)?;
    }
    Ok(Some(parts))
}
