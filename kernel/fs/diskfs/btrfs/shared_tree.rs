//! The writer rebuilds whole filesystem trees. When importing Linux trees
//! that share internal nodes or leaves, transfer their data references to
//! the replacement trees before retiring any shared metadata allocation.
use super::*;

pub(super) fn filesystem_ids(root: &Tree) -> Result<List<u64>> {
    let mut ids = List::new();
    for i in root.items.iter().filter(|i| i.key.1 == ROOT_ITEM && subvolume::is_filesystem(i.key.0)) {
        if ids.last() == Some(&i.key.0) {
            return Err(UNSUPPORTED);
        }
        ids.push(i.key.0)?;
    }
    Ok(ids)
}

fn exclusive(ext: &Tree, owner: u64, blocks: &[Block]) -> Result<bool> {
    for b in blocks {
        let (key, refs) = metadata_entry(ext, *b)?;
        let data = ext.require(key, refs)?;
        if data.len() != refs + 9
            || u64at(data, 0) != 1
            || u64at(data, 16) != 2
            || data[refs] != 176
            || u64at(data, refs + 1) != owner
        {
            return Ok(false);
        }
    }
    Ok(true)
}

fn remember(blocks: &mut List<Block>, b: Block) -> Result<bool> {
    match blocks.binary_search_by_key(&b.addr, |old| old.addr) {
        Ok(i) if blocks[i].level == b.level => Ok(false),
        Ok(_) => Err(EIO),
        Err(i) => {
            blocks.insert(i, b)?;
            Ok(true)
        }
    }
}

fn retire_shared(ext: &mut Tree, b: Block, ids: &[u64], blocks: &[Block]) -> Result<()> {
    let (key, start) = metadata_entry(ext, b)?;
    let header = ext.take(key)?;
    if header.len() < start
        || (header.len() - start) % 9 != 0
        || u64at(&header, 16) & !(1 << 8) != 2
    {
        return Err(EIO);
    }
    let mut refs = 0u64;
    let mut verify = |kind, owner| -> Result<()> {
        match kind {
            176 if ids.binary_search(&owner).is_ok() => (),
            182 if blocks.binary_search_by_key(&owner, |p| p.addr).is_ok() => (),
            _ => return Err(UNSUPPORTED),
        }
        refs += 1;
        Ok(())
    };
    for reference in header[start..].chunks_exact(9) {
        verify(reference[0], u64at(reference, 1))?;
    }
    let pos = ext.items.partition_point(|i| i.key < Key(b.addr, 176, 0));
    while let Some(i) = ext
        .items
        .get(pos)
        .filter(|i| i.key.0 == b.addr && matches!(i.key.1, 176 | 182))
    {
        if !i.data.is_empty() {
            return Err(EIO);
        }
        verify(i.key.1, i.key.2)?;
        ext.items.remove(pos);
    }
    if refs == 0 || refs != u64at(&header, 0) {
        return Err(EIO);
    }
    Ok(())
}

impl Transaction {
    pub fn prepare_shared(&mut self, id: u64) -> Result<()> {
        let private = if id == self.fsid {
            exclusive(&self.trees.ext, id, &self.trees.fs.blocks)?
        } else {
            let tree = load_root(&mut self.disk, &self.trees.root, id)?;
            exclusive(&self.trees.ext, id, &tree.blocks)?
        };
        if private {
            return Ok(());
        }
        let ids = filesystem_ids(&self.trees.root)?;
        let mut blocks = List::new();
        for &id in ids.iter() {
            let r = subvolume::fs_item(&self.trees.root, id)?;
            let root = Block {
                addr: u64at(r, 176),
                level: r[238],
            };
            let mut leaves = List::new();
            let mut tree =
                self.disk
                    .load_tree_leaves(id, root, u64at(r, 160), Some(&mut leaves))?;
            // A private view outside the sharing group can remain unchanged.
            if exclusive(&self.trees.ext, id, &tree.blocks)? {
                continue;
            }
            self.clone_data_refs(id, &tree)?;
            for leaf in leaves.iter() {
                if remember(
                    &mut blocks,
                    Block {
                        addr: leaf.addr,
                        level: 0,
                    },
                )? {
                    self.drop_leaf_data(&tree.items[leaf.start..leaf.end], leaf)?;
                }
            }
            for &b in tree.blocks.iter().filter(|b| b.level != 0) {
                remember(&mut blocks, b)?;
            }
            tree.blocks = List::new();
            if id == self.fsid {
                self.trees.fs.blocks = List::new();
            } else {
                self.stage_tree(id, &mut tree)?;
            }
        }
        for &b in blocks.iter() {
            retire_shared(&mut self.trees.ext, b, &ids, &blocks)?;
        }
        Ok(())
    }
}
