//! RAID stripe extent items map a logical data interval to one physical run per
//! copy. Linux selects the member from the chunk, then the offset from this tree.
use super::*;

pub(super) const FEATURE: u64 = 1 << 14;
pub(super) const ROOT: u64 = 12;
const STRIPE_ITEM: u8 = 230;

#[derive(Clone, Copy)]
pub(super) struct Run {
    pub dev: usize,
    pub start: u64,
    pub end: u64,
    pub logical: u64,
    pub copy: usize,
}

pub(super) struct StripeTree {
    tree: Tree,
    pub physical: List<Run>,
    pub(super) dirty: bool,
}

impl Chunk {
    pub(super) fn uses_stripe_tree(&self, d: &Disk) -> bool {
        self.flags & 7 == 1
            && self.flags & (8 | 16 | 32 | 64 | 512 | 1024) != 0
            && u64at(&d.sb, 188) & FEATURE != 0
    }

    fn stride<'a>(&self, d: &Disk, item: &'a Entry, copy: usize) -> Result<&'a [u8]> {
        let (dev, _, _) = self.location(d, item.key.0, copy);
        let id = d.members[dev].id();
        item.data
            .chunks_exact(16)
            .enumerate()
            .find(|(n, p)| u64at(p, 0) == id && (self.flags & 32 == 0 || *n == copy))
            .map(|(_, p)| p)
            .ok_or(EIO)
    }

    pub(super) fn mapped_location(
        &self,
        d: &Disk,
        logical: u64,
        copy: usize,
    ) -> Result<(usize, u64, usize)> {
        let (dev, physical, available) = self.location(d, logical, copy);
        if !self.uses_stripe_tree(d) {
            return Ok((dev, physical, available));
        }
        let entry = d
            .rst
            .as_ref()
            .and_then(|s| s.covering(logical))
            .ok_or(EIO)?;
        let delta = logical - entry.key.0;
        let physical = u64at(self.stride(d, entry, copy)?, 8)
            .checked_add(delta)
            .ok_or(EIO)?;
        let len = (entry.key.2 - delta).min(available as u64);
        Ok((dev, physical, len as usize))
    }
}

impl StripeTree {
    pub(super) fn fork(&self) -> Result<Self> {
        Ok(Self {
            tree: self.tree.fork()?,
            physical: List::from_slice(&self.physical)?,
            dirty: self.dirty,
        })
    }

    fn covering(&self, addr: u64) -> Option<&Entry> {
        let n = self.tree.items.partition_point(|i| i.key.0 <= addr);
        self.tree.items[..n]
            .last()
            .filter(|i| addr - i.key.0 < i.key.2)
    }

    fn reindex(&mut self, d: &Disk) -> Result<()> {
        let mut runs = List::new();
        let mut end = 0;
        let sector = d.sector as u64;
        for i in self.tree.items.iter() {
            let Key(addr, kind, len) = i.key;
            if kind != STRIPE_ITEM || addr < end || len == 0 || (addr | len) % sector != 0 {
                return Err(EIO);
            }
            end = addr.checked_add(len).ok_or(EIO)?;
            let c = d.mapping(addr, usize::try_from(len).map_err(|_| EIO)?)?;
            if c.count == 0 || !c.uses_stripe_tree(d) || i.data.len() != c.copies * 16 {
                return Err(EIO);
            }
            for copy in 0..c.copies {
                let (dev, _, avail) = c.location(d, addr, copy);
                let offset = u64at(c.stride(d, i, copy)?, 8);
                let stop = offset.checked_add(len).ok_or(EIO)?;
                // DUP selects by ordinal even though both runs have the same devid.
                let index = c.stripe_index(addr, copy);
                let base = c.stripes(d)[index].offset;
                if len > avail as u64
                    || offset % sector != 0
                    || offset < base
                    || stop > base + c.physical_len()
                    || ((u64at(&d.sb, 188) & zoned::FEATURE == 0
                        || (d.members[dev].present() && d.members[dev].zone_size == 0))
                        && MIRRORS.iter().any(|&sb| offset < sb + 4096 && stop > sb))
                {
                    return Err(EIO);
                }
                runs.push(Run {
                    dev,
                    start: offset,
                    end: stop,
                    logical: addr,
                    copy,
                })?;
            }
        }
        runs.sort_unstable_by_key(|r| (r.dev, r.start));
        if runs
            .windows(2)
            .any(|w| w[0].dev == w[1].dev && w[0].end > w[1].start)
        {
            return Err(EIO);
        }
        self.physical = runs;
        Ok(())
    }

    fn retire_relocated(&mut self, d: &Disk) -> Result<()> {
        if d.remap.is_none() {
            return Ok(());
        }
        let mut obsolete = List::new();
        let mut end = 0;
        let sector = d.sector as u64;
        for item in self.tree.items.iter() {
            let Key(addr, kind, len) = item.key;
            if kind != STRIPE_ITEM || addr < end || len == 0 || (addr | len) % sector != 0 {
                return Err(EIO);
            }
            end = addr.checked_add(len).ok_or(EIO)?;
            let source = d.mapping_range(addr, len)?;
            if source.flags & remap::REMAPPED == 0 {
                continue;
            }
            if !source.uses_stripe_tree(d) || item.data.len() != balance::copies(source.profile())? * 16 {
                return Err(EIO);
            }
            // Linux relocation can leave stripe keys at the original address.
            // Drop only the parts whose forward map proves they have moved.
            let mut original = addr;
            d.walk_translated(addr, len, |_, at, len| {
                if at != original {
                    obsolete.push((original, len))?;
                }
                original += len;
                Ok(())
            })?;
        }
        for &(at, len) in obsolete.iter() {
            self.discard(at, len)?;
        }
        Ok(())
    }

    pub(super) fn load(d: &mut Disk, root: &Tree) -> Result<()> {
        if u64at(&d.sb, 188) & FEATURE != 0 {
            let mut s = Self {
                tree: load_root(d, root, ROOT)?,
                physical: List::new(),
                dirty: false,
            };
            s.retire_relocated(d)?;
            s.reindex(d)?;
            d.rst = Some(s);
        }
        Ok(())
    }

    // Unwritten Linux preallocations can have holes in this tree. Every run
    // must belong to allocated data, and every initialized file slice needs a run.
    pub(super) fn check_allocations(d: &mut Disk, root: &Tree, ext: &Tree) -> Result<()> {
        let Some(s) = &d.rst else { return Ok(()) };
        let mut allocated: List<(u64, u64)> = List::new();
        let mut holes = false;
        for i in ext.items.iter().filter(|i| i.key.1 == 168) {
            if i.data.len() < 24 {
                return Err(EIO);
            }
            if u64at(&i.data, 16) & 1 == 0 {
                continue;
            }
            d.walk_translated(i.key.0, i.key.2, |c, at, len| {
                if c.uses_stripe_tree(d) {
                    let end = at + len;
                    allocated.push((at, end))?;
                    holes |= !d.stripes_cover(c, at, end);
                }
                Ok(())
            })?;
        }
        // Remapping can change the order of data extents. A single stripe
        // record may still cover several adjacent extents at its destination.
        allocated.sort_unstable();
        let mut merged = 0;
        for i in 0..allocated.len() {
            let (start, end) = allocated[i];
            if merged != 0 && allocated[merged - 1].1 >= start {
                if allocated[merged - 1].1 != start {
                    return Err(EIO);
                }
                allocated[merged - 1].1 = end;
            } else {
                allocated[merged] = (start, end);
                merged += 1;
            }
        }
        allocated.truncate(merged);
        for i in s.tree.items.iter() {
            let idx = allocated.partition_point(|&(_, end)| end <= i.key.0);
            if allocated
                .get(idx)
                .is_none_or(|&(start, end)| start > i.key.0 || end < i.key.0 + i.key.2)
            {
                return Err(EIO);
            }
        }
        if holes {
            for item in root
                .items
                .iter()
                .filter(|i| i.key.1 == ROOT_ITEM && subvolume::is_filesystem(i.key.0))
            {
                let fs = load_root(d, root, item.key.0)?;
                for i in fs.items.iter().filter(|i| i.key.1 == file::FILE_EXTENT) {
                    let e = file::Extent::parse(&i.data)?;
                    if let Some((at, len)) = initialized(&e) {
                        d.walk_translated(at, len, |c, addr, len| {
                            if !d.stripes_cover(c, addr, addr + len) {
                                return Err(EIO);
                            }
                            Ok(())
                        })?;
                    }
                }
            }
        }
        Ok(())
    }

    // Keep slices on either side: one Linux I/O can span several file extents.
    fn slice(item: &Entry, start: u64, end: u64) -> Result<Entry> {
        let mut data = Bytes::from_slice(&item.data)?;
        for stride in data.chunks_exact_mut(16) {
            let physical = u64at(stride, 8)
                .checked_add(start - item.key.0)
                .ok_or(EIO)?;
            put64(stride, 8, physical);
        }
        Ok(Entry {
            key: Key(start, STRIPE_ITEM, end - start),
            data,
        })
    }

    fn discard(&mut self, start: u64, len: u64) -> Result<()> {
        let end = start.checked_add(len).ok_or(EIO)?;
        let mut pos = self
            .tree
            .items
            .partition_point(|i| i.key.0 + i.key.2 <= start);
        while pos < self.tree.items.len() && self.tree.items[pos].key.0 < end {
            let old = self.tree.items.remove(pos);
            let stop = old.key.0 + old.key.2;
            if old.key.0 < start {
                self.tree
                    .items
                    .insert(pos, Self::slice(&old, old.key.0, start)?)?;
                pos += 1;
            }
            if stop > end {
                self.tree.items.insert(pos, Self::slice(&old, end, stop)?)?;
            }
            self.dirty = true;
        }
        Ok(())
    }

    pub(super) fn physical_at(&self, dev: usize, start: u64) -> Option<&Run> {
        let pos = self
            .physical
            .partition_point(|r| r.dev < dev || (r.dev == dev && r.end <= start));
        self.physical.get(pos).filter(|r| r.dev == dev)
    }
}

pub(super) fn initialized(e: &file::Extent<'_>) -> Option<(u64, u64)> {
    if e.kind != 1 || e.disk == 0 {
        return None;
    }
    Some(if e.compression == 0 {
        (e.disk + e.offset, e.len)
    } else {
        (e.disk, e.disk_len)
    })
}

impl Disk {
    pub(super) fn mapped_span(&self, c: Chunk, addr: u64, end: u64) -> (bool, u64) {
        if !c.uses_stripe_tree(self) {
            return (true, end);
        }
        if let Some(s) = &self.rst {
            if let Some(i) = s.covering(addr) {
                return (true, end.min(i.key.0 + i.key.2));
            }
            let n = s.tree.items.partition_point(|i| i.key.0 <= addr);
            if let Some(next) = s.tree.items.get(n) {
                return (false, end.min(next.key.0));
            }
        }
        (false, end)
    }

    pub(super) fn stripes_cover(&self, c: Chunk, mut addr: u64, end: u64) -> bool {
        while addr < end {
            let (mapped, next) = self.mapped_span(c, addr, end);
            if !mapped {
                return false;
            }
            addr = next;
        }
        true
    }

    pub(super) fn reindex_stripes(&mut self) -> Result<()> {
        if let Some(mut s) = self.rst.take() {
            s.reindex(self)?;
            self.rst = Some(s);
        }
        Ok(())
    }

    pub(super) fn discard_stripes(&mut self, addr: u64, len: u64) -> Result<()> {
        if let Some(s) = &mut self.rst {
            s.discard(addr, len)?;
        }
        Ok(())
    }

    pub(super) fn discard_extent_stripes(&mut self, addr: u64, len: u64) -> Result<()> {
        let Some(mut tree) = self.rst.take() else {
            return Ok(());
        };
        let result = self.walk_translated(addr, len, |c, at, len| {
            if c.uses_stripe_tree(self) {
                tree.discard(at, len)?;
            }
            Ok(())
        });
        self.rst = Some(tree);
        result
    }

    pub(super) fn recover_stripes(&mut self, addr: u64, len: u64) -> Result<()> {
        if self.rst.is_none() {
            return Ok(());
        }
        let mut missing = List::new();
        self.walk_translated(addr, len, |c, at, len| {
            if !self.stripes_cover(c, at, at + len) {
                // Zone append can displace a replica, so only conventional
                // media can recover a logged write from chunk geometry.
                if self.has_native_zones() {
                    return Err(UNSUPPORTED);
                }
                missing.push((at, len))?;
            }
            Ok(())
        })?;
        for &(at, len) in missing.iter() {
            self.record_stripes(at, len)?;
        }
        Ok(())
    }

    // New writes to ordinary block devices use chunk geometry. A zone append
    // would need its returned physical address before it could record a run.
    pub(super) fn record_stripes(&mut self, mut addr: u64, len: u64) -> Result<()> {
        if self.rst.is_none() {
            return Ok(());
        }
        let end = addr.checked_add(len).ok_or(EIO)?;
        let c = *self.mapping(addr, usize::try_from(len).map_err(|_| EIO)?)?;
        if !c.uses_stripe_tree(self) {
            return Ok(());
        }
        while addr < end {
            let (mapped, next) = self.mapped_span(c, addr, end);
            if mapped {
                addr = next;
                continue;
            }
            let n = (next - addr).min(c.location(self, addr, 0).2 as u64);
            let mut strides = Bytes::zeros(c.copies * 16)?;
            for (copy, p) in strides.chunks_exact_mut(16).enumerate() {
                let (dev, off, _) = c.location(self, addr, copy);
                put64(p, 0, self.members[dev].id());
                put64(p, 8, off);
            }
            let s = self.rst.as_mut().ok_or(EIO)?;
            s.tree.add(Key(addr, STRIPE_ITEM, n), strides)?;
            s.dirty = true;
            addr += n;
        }
        Ok(())
    }

    pub(super) fn displaced(&self, c: Chunk) -> bool {
        self.rst.as_ref().is_some_and(|s| {
            s.physical.iter().any(|r| {
                r.logical >= c.start
                    && r.logical - c.start < c.len
                    && c.location(self, r.logical, r.copy).1 != r.start
            })
        })
    }
}

impl Transaction {
    pub(super) fn restage_stripes_in(&mut self, c: Chunk) {
        if let Some(s) = &mut self.disk.rst {
            if s.tree.blocks.iter().any(|b| c.start <= b.addr && b.addr < c.start + c.len) {
                s.dirty = true;
            }
        }
    }

    pub(super) fn stage_stripes(&mut self) -> Result<()> {
        if self.disk.rst.as_ref().is_some_and(|s| s.dirty) {
            let mut s = self.disk.rst.take().ok_or(EIO)?;
            s.reindex(&self.disk)?;
            self.stage_tree(ROOT, &mut s.tree)?;
            s.dirty = false;
            self.disk.rst = Some(s);
        }
        Ok(())
    }
}
