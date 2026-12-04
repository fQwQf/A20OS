//! Relocate live data to the appendable part of another block group. The old
//! zones remain readable until every reference is changed in one transaction.
use super::*;
use core::sync::atomic::AtomicU32;
use file::{Extent, CSUM_ID, FILE_EXTENT};

#[derive(Clone, Copy)]
struct Move {
    old: Key,
    new: u64,
}

fn in_group(c: Chunk, tree: &Tree) -> bool {
    tree.blocks
        .iter()
        .any(|b| c.start <= b.addr && b.addr < c.start + c.len)
}

fn update_files(tree: &mut Tree, refs: &mut Tree, id: u64, moves: &[Move]) -> Result<bool> {
    let mut changed = false;
    for item in tree.items.iter_mut().filter(|i| i.key.1 == FILE_EXTENT) {
        let e = Extent::parse(&item.data)?;
        if let Ok(i) = moves.binary_search_by_key(&e.disk, |m| m.old.0) {
            let m = moves[i];
            if e.disk_len != m.old.2 {
                return Err(EIO);
            }
            backref::change(
                refs,
                m.old,
                Transaction::extent_reference(id, item.key, &e),
                false,
            )?;
            put64(&mut item.data, 21, m.new);
            changed = true;
        }
    }
    Ok(changed)
}

fn move_checksums(v: &Volume, sums: &mut Tree, m: Move) -> Result<()> {
    let sector = v.d.sector as u64;
    let width = v.d.csum.size();
    let old = m.old.0;
    let end = old + m.old.2;
    let start =
        v.t.cs
            .items
            .partition_point(|i| i.key < Key(CSUM_ID, EXTENT_CSUM, old));
    for i in v.t.cs.items[start.saturating_sub(1)..]
        .iter()
        .take_while(|i| i.key <= Key(CSUM_ID, EXTENT_CSUM, end - 1))
        .filter(|i| i.key.0 == CSUM_ID && i.key.1 == EXTENT_CSUM)
    {
        if i.key.2 % sector != 0 || i.data.len() % width != 0 {
            return Err(EIO);
        }
        let lo = i.key.2.max(old);
        let stop = i
            .key
            .2
            .checked_add((i.data.len() / width) as u64 * sector)
            .ok_or(EIO)?;
        let hi = stop.min(end);
        if lo < hi {
            let from = ((lo - i.key.2) / sector) as usize * width;
            let to = ((hi - i.key.2) / sector) as usize * width;
            sums.add(
                Key(CSUM_ID, EXTENT_CSUM, m.new + (lo - old)),
                Bytes::from_slice(&i.data[from..to])?,
            )?;
        }
    }
    file::remove_sums(sums, old, m.old.2, sector, width)
}

impl Transaction {
    fn copy_zoned_data(&mut self, v: &Volume, c: Chunk, m: Move, state: &AtomicU32) -> Result<()> {
        let d = &v.d;
        let mut at = m.old.0;
        let end = at + m.old.2;
        while at < end {
            let (mapped, stop) = d.mapped_span(c, at, end);
            if !mapped {
                at = stop;
                continue;
            }
            self.disk
                .record_stripes(m.new + (at - m.old.0), stop - at)?;
            while at < stop {
                evacuate::check_cancel(state)?;
                let n = (stop - at).min(STRIPE_LEN) as usize;
                let mut bytes = Bytes::zeros(n)?;
                for (i, block) in bytes.chunks_exact_mut(d.sector).enumerate() {
                    let addr = at + i as u64 * d.sector as u64;
                    let verify = evacuate::ExtentCheck::new(v, addr, None)?;
                    let verified = !matches!(verify, evacuate::ExtentCheck::NoSum);
                    d.read_checked(addr, block, None, verified, |bytes| {
                        verify.valid_sum(d, bytes)
                    })?;
                }
                self.disk.write_zoned(
                    &[zoned::Write {
                        addr: m.new + (at - m.old.0),
                        bytes,
                    }],
                    self.alloc.resettable_zones(),
                )?;
                at += n as u64;
            }
        }
        Ok(())
    }

    fn reserve_relocated_data(&mut self, len: u64, profile: u64) -> Result<u64> {
        match self
            .alloc
            .reserve_profile(&self.disk, len, 1, Some(profile))
        {
            Err(-28) => self.grow_chunk_profile(1, len, Some(profile))?,
            other => return other,
        }
        self.alloc
            .reserve_profile(&self.disk, len, 1, Some(profile))
    }

    fn relocate_data_zone(
        &mut self,
        v: &Volume,
        c: Chunk,
        profile: u64,
        state: &AtomicU32,
    ) -> Result<()> {
        let end = c.start + c.len;
        let sector = v.d.sector as u64;
        let first = v.t.ext.items.partition_point(|i| i.key.0 < c.start);
        let mut moves = List::new();
        for i in v.t.ext.items[first..].iter().take_while(|i| i.key.0 < end) {
            if i.key.1 == 168 {
                if i.key.0 % sector != 0
                    || i.key.2 > end - i.key.0
                    || evacuate::extent_unit(&v.d, i, i.key.2)?.0
                {
                    return Err(EIO);
                }
                moves.push(Move {
                    old: i.key,
                    new: self.reserve_relocated_data(i.key.2, profile)?,
                })?;
            } else if i.key.1 == 169 {
                return Err(EIO);
            }
        }
        if moves.is_empty() {
            if !self
                .disk
                .chunks
                .iter()
                .any(|x| x.start != c.start && x.accepts(1) && x.profile() == profile)
            {
                self.grow_chunk_profile(1, sector, Some(profile))?;
            }
            return Ok(());
        }
        let ids = shared_tree::filesystem_ids(&self.trees.root)?;
        for &id in ids.iter() {
            evacuate::check_cancel(state)?;
            self.prepare_shared(id)?;
        }
        self.write_fs |= self.trees.fs.blocks.is_empty();
        let mut refs = Tree::new();
        let first = self.trees.ext.items.partition_point(|i| i.key.0 < c.start);
        for i in self.trees.ext.items[first..]
            .iter()
            .take_while(|i| i.key.0 < end)
        {
            if matches!(i.key.1, 168 | 178 | 184) {
                refs.items.push(Entry {
                    key: i.key,
                    data: Bytes::from_slice(&i.data)?,
                })?;
            }
        }
        for &id in ids.iter() {
            evacuate::check_cancel(state)?;
            if id == self.fsid {
                self.write_fs |= update_files(&mut self.trees.fs, &mut refs, id, &moves)?;
            } else {
                let mut tree = load_root(&mut self.disk, &self.trees.root, id)?;
                if update_files(&mut tree, &mut refs, id, &moves)? {
                    self.stage_tree(id, &mut tree)?;
                }
            }
        }
        if !refs.items.is_empty() {
            return Err(EIO);
        }
        for &m in moves.iter() {
            self.copy_zoned_data(v, c, m, state)?;
            move_checksums(v, &mut self.trees.cs, m)?;
            let pos = self.trees.ext.items.partition_point(|i| i.key < m.old);
            while self
                .trees
                .ext
                .items
                .get(pos)
                .is_some_and(|i| i.key.0 == m.old.0 && matches!(i.key.1, 168 | 178 | 184))
            {
                let item = self.trees.ext.items.remove(pos);
                self.trees
                    .ext
                    .add(Key(m.new, item.key.1, item.key.2), item.data)?;
            }
        }
        Ok(())
    }

    fn relocate_metadata_zone(&mut self, c: Chunk, profile: u64, state: &AtomicU32) -> Result<()> {
        let kind = c.flags & 7;
        self.alloc.relocation_profile = Some((kind, profile));
        if !self
            .disk
            .chunks
            .iter()
            .any(|x| x.start != c.start && x.accepts(kind) && x.profile() == profile)
        {
            self.grow_chunk(kind, self.disk.node as u64)?;
        }
        let ids = shared_tree::filesystem_ids(&self.trees.root)?;
        for &id in ids.iter() {
            evacuate::check_cancel(state)?;
            let affected = if id == self.fsid {
                in_group(c, &self.trees.fs)
            } else {
                in_group(c, &load_root(&mut self.disk, &self.trees.root, id)?)
            };
            if affected {
                self.prepare_shared(id)?;
            }
        }
        self.write_fs |= self.trees.fs.blocks.is_empty() || in_group(c, &self.trees.fs);
        let active = self.fsid;
        for &id in ids.iter().filter(|&&id| id != active) {
            evacuate::check_cancel(state)?;
            let mut tree = load_root(&mut self.disk, &self.trees.root, id)?;
            if in_group(c, &tree) {
                self.stage_tree(id, &mut tree)?;
            }
        }
        // Publication already rebuilds the global roots and the loaded
        // chunk/device trees. Stage the other control roots if affected.
        self.load_device_trees()?;
        self.restage_stripes_in(c);
        let mut controls = List::new();
        for i in self
            .trees
            .root
            .items
            .iter()
            .filter(|i| i.key.1 == ROOT_ITEM)
        {
            let id = i.key.0;
            if !subvolume::is_filesystem(id)
                && !matches!(id, 2 | 4 | 7 | 8 | 10 | 11 | stripe_tree::ROOT)
            {
                controls.push(i.key)?;
            }
        }
        for &key in controls.iter() {
            evacuate::check_cancel(state)?;
            let mut tree = load_root_key(&mut self.disk, &self.trees.root, key)?;
            if in_group(c, &tree) {
                self.stage_tree(key.0, &mut tree)?;
            }
        }
        Ok(())
    }

    pub(super) fn reclaim_zoned_group(
        &mut self,
        v: &Volume,
        c: Chunk,
        profile: u64,
        state: &AtomicU32,
    ) -> Result<()> {
        self.alloc.exclude_zone(c)?;
        if c.flags & 1 != 0 {
            self.relocate_data_zone(v, c, profile, state)?;
            self.disk.discard_stripes(c.start, c.len)?;
        } else {
            self.relocate_metadata_zone(c, profile, state)?;
        }
        self.retired_zone = Some(c);
        self.detach_zoned_group(v, c)
    }
}
