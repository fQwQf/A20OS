//! Shadow-paging commit. Keep every extent in the last committed generation
//! pinned until its replacement trees (including their own backrefs) are
//! durable. Only then publish the superblock and recycle the old blocks.
use super::*;
const EXTENT: u8 = 168;
const META: u8 = 169;
const GROUP: u8 = 192;

#[derive(Clone, Copy)]
struct Span {
    start: u64,
    end: u64,
}
pub struct Allocator {
    used: List<Span>,
    exhausted: Option<u64>,
    zone_windows: List<(u64, u64, u64)>,
    reusable_zones: List<u64>,
    pub(super) relocation_profile: Option<(u64, u64)>,
}
impl Allocator {
    // A torn data/parity write must not invalidate an extent reachable from
    // the previous superblock, even with one or two disks already missing.
    // Pin the same byte lanes on sibling data stripes until the COW commit.
    fn pin_parity(used: &mut List<Span>, c: Chunk, start: u64, end: u64) -> Result<()> {
        let width = c.groups() * STRIPE_LEN;
        let mut pos = start;
        while pos < end {
            let row = pos - (pos - c.start) % width;
            let stop = end.min(row + width);
            if stop - pos >= STRIPE_LEN {
                // Coalesce all fully covered rows in a large file extent.
                let full_end = c.start + (end - c.start) / width * width;
                let next = (row + width).max(full_end);
                used.push(Span {
                    start: row,
                    end: next,
                })?;
                pos = next;
                continue;
            }
            let low = (pos - row) % STRIPE_LEN;
            let high = low + (stop - pos);
            for base in (row..row + width).step_by(STRIPE_LEN as usize) {
                used.push(Span {
                    start: base + low,
                    end: base + high.min(STRIPE_LEN),
                })?;
                if high > STRIPE_LEN {
                    used.push(Span {
                        start: base,
                        end: base + (high - STRIPE_LEN),
                    })?;
                }
            }
            pos = stop;
        }
        Ok(())
    }

    fn new(d: &Disk, ext: &Tree) -> Result<Self> {
        let mut used = List::new();
        let mut previous = 0;
        for i in ext.items.iter() {
            let len = match i.key.1 {
                EXTENT => i.key.2,
                META => d.node as u64,
                _ => continue,
            };
            if len == 0 || len > d.capacity || len % (d.sector as u64) != 0 {
                return Err(EIO);
            }
            let end = i.key.0.checked_add(len).ok_or(EIO)?;
            let c = *d
                .chunks
                .iter()
                .find(|c| c.start <= i.key.0 && end <= c.start + c.len)
                .ok_or(EIO)?;
            if previous > i.key.0 {
                return Err(EIO);
            }
            previous = end;
            if c.flags & remap::REMAPPED != 0 {
                continue;
            }
            if c.parity() != 0 {
                Self::pin_parity(&mut used, c, i.key.0, end)?;
            } else {
                used.push(Span {
                    start: i.key.0,
                    end,
                })?;
            }
        }
        if let Some(remap) = &d.remap {
            for r in remap.destinations().iter() {
                let c = *d.mapping_range(r.start, r.end - r.start)?;
                if c.parity() != 0 {
                    Self::pin_parity(&mut used, c, r.start, r.end)?;
                } else {
                    used.push(Span {
                        start: r.start,
                        end: r.end,
                    })?;
                }
            }
            // Remap-tree nodes have no extent items. The super's remap root
            // holds them alive until the next generation is published.
            for b in remap.tree.blocks.iter() {
                let c = *d.mapping(b.addr, d.node)?;
                let end = b.addr + d.node as u64;
                if c.parity() != 0 {
                    Self::pin_parity(&mut used, c, b.addr, end)?;
                } else {
                    used.push(Span { start: b.addr, end })?;
                }
            }
        }
        // A displaced replica can occupy the normal write location of a
        // different logical extent. Pin those lanes until the next super.
        if let Some(s) = &d.rst {
            for r in s.physical.iter() {
                let c = d.mapping(r.logical, 1)?;
                if c.location(d, r.logical, r.copy).1 == r.start {
                    continue;
                }
                let index = c.stripe_index(r.logical, r.copy);
                let base = c.stripes(d)[index].offset;
                let mut off = r.start - base;
                while off < r.end - base {
                    let mut n = r.end - base - off;
                    if c.groups() > 1 {
                        n = n.min(STRIPE_LEN - off % STRIPE_LEN);
                    }
                    let start = c.reverse_stripe(index, off) + off % STRIPE_LEN;
                    used.push(Span { start, end: start + n })?;
                    off += n;
                }
            }
        }
        // Btrfs excludes the entire stripe containing each super mirror.
        for c in d.chunks.iter() {
            for (index, s) in c.stripes(d).iter().enumerate() {
                for m in MIRRORS {
                    if m >= s.offset && m - s.offset < c.physical_len() {
                        let relative = m - s.offset;
                        if c.parity() != 0 {
                            let start = c.start + relative / STRIPE_LEN * c.groups() * STRIPE_LEN;
                            used.push(Span {
                                start,
                                end: start + c.groups() * STRIPE_LEN,
                            })?;
                            continue;
                        }
                        let start = c.reverse_stripe(index, relative);
                        used.push(Span {
                            start,
                            end: (start + 65536).min(c.start + c.len),
                        })?;
                    }
                }
            }
        }
        let mut allocator = Self {
            used,
            exhausted: None,
            zone_windows: List::new(),
            reusable_zones: List::new(),
            relocation_profile: None,
        };
        if d.zone_size != 0 {
            for &c in d.chunks.iter() {
                let first = ext.items.partition_point(|i| i.key.0 < c.start);
                let empty = !ext.items[first..].iter()
                    .take_while(|i| i.key.0 < c.start + c.len)
                    .any(|i| matches!(i.key.1, EXTENT | META));
                allocator.zone_window(d, c, empty)?;
            }
        }
        allocator.merge_pins();
        Ok(allocator)
    }

    // Log tree blocks and freshly fsynced data are reachable from a super
    // but need not appear in the committed extent tree.
    pub(super) fn pin_log(&mut self, d: &Disk, start: u64, len: u64, kind: u64) -> Result<()> {
        let end = start.checked_add(len).ok_or(EIO)?;
        let c = d
            .chunks
            .iter()
            .find(|c| c.start <= start && end <= c.start + c.len)
            .ok_or(EIO)?;
        if len == 0
            || start % d.sector as u64 != 0
            || len % d.sector as u64 != 0
            || c.flags & kind == 0
        {
            return Err(EIO);
        }
        // A log-pinned block group can be empty in the committed extent
        // tree. It remains live until recovery publishes the next super.
        if let Ok(index) = self.reusable_zones.binary_search(&c.start) {
            self.reusable_zones.remove(index);
            let slot = self.zone_windows.binary_search_by_key(&c.start, |w| w.0).map_err(|_| EIO)?;
            let (first, end) = d.write_window(*c, false)?;
            self.zone_windows[slot] = (c.start, first, end);
        }
        if c.parity() != 0 {
            Self::pin_parity(&mut self.used, *c, start, end)
        } else {
            self.used.push(Span { start, end })
        }
    }
    pub(super) fn merge_pins(&mut self) {
        let used = &mut self.used;
        used.sort_unstable_by_key(|i| i.start);
        let mut count = 0;
        for i in 0..used.len() {
            let span = used[i];
            if count != 0 && span.start <= used[count - 1].end {
                used[count - 1].end = used[count - 1].end.max(span.end);
            } else {
                used[count] = span;
                count += 1;
            }
        }
        used.truncate(count);
    }
    pub(super) fn zone_window(&mut self, d: &Disk, c: Chunk, reusable: bool) -> Result<()> {
        let (first, end) = d.write_window(c, reusable)?;
        self.zone_windows.push((c.start, first, end))?;
        if reusable && d.has_native_zones() {
            self.reusable_zones.push(c.start)?;
        }
        Ok(())
    }

    pub fn reserve(&mut self, d: &Disk, len: u64, kind: u64) -> Result<u64> {
        self.reserve_profile(d, len, kind, self.profile_for(kind))
    }

    pub(super) fn profile_for(&self, kind: u64) -> Option<u64> {
        self.relocation_profile.filter(|&(ty, _)| ty == kind).map(|(_, profile)| profile)
    }

    pub(super) fn reserve_profile(&mut self, d: &Disk, len: u64, kind: u64, profile: Option<u64>) -> Result<u64> {
        for c in d.chunks.iter().filter(|c| c.accepts(kind) && profile.is_none_or(|p| c.profile() == p)) {
            let mut addr = c.start.max(1 << 20);
            let mut end = c.start + c.len;
            if d.zone_size != 0 {
                let index = self.zone_windows.binary_search_by_key(&c.start, |w| w.0).map_err(|_| EIO)?;
                let (_, first, limit) = self.zone_windows[index];
                addr = addr.max(first);
                end = limit;
                // Every reservation in this group is in the prefix. Holes in
                // that prefix cannot be reused until the entire group is empty.
                let pos = self.used.partition_point(|s| s.start < c.start + c.len);
                if let Some(last) = self.used[..pos].last() {
                    addr = addr.max(last.end);
                }
            } else {
                for s in self.used.iter() {
                    if s.end <= addr {
                        continue;
                    }
                    if s.start >= end || addr.checked_add(len).is_some_and(|e| e <= s.start) {
                        break;
                    }
                    addr = s.end;
                }
            }
            if addr.checked_add(len).is_some_and(|e| e <= end) {
                let i = self.used.partition_point(|s| s.start < addr);
                self.used.insert(
                    i,
                    Span {
                        start: addr,
                        end: addr + len,
                    },
                )?;
                return Ok(addr);
            }
        }
        self.exhausted = Some(kind);
        Err(-28)
    }

    pub(super) fn exclude_zone(&mut self, c: Chunk) -> Result<()> {
        let i = self.zone_windows.binary_search_by_key(&c.start, |w| w.0).map_err(|_| EIO)?;
        self.zone_windows[i] = (c.start, c.start, c.start);
        Ok(())
    }

    pub(super) fn resettable_zones(&self) -> &[u64] {
        &self.reusable_zones
    }
}

#[derive(Copy, Clone)]
struct Node {
    first: Key,
    level: u8,
    start: usize,
    end: usize,
}
struct Plan {
    nodes: List<Node>,
}
impl Plan {
    fn new(t: &Tree, size: usize) -> Result<Self> {
        Self::from_items(&t.items[..], size)
    }

    fn from_items(items: &[impl core::borrow::Borrow<Entry>], size: usize) -> Result<Self> {
        let mut nodes = List::new();
        let mut i = 0;
        loop {
            let start = i;
            let mut bytes = HEADER;
            while let Some(item) = items.get(i).map(|i| i.borrow()) {
                let len = ITEM + item.data.len();
                if len > size - HEADER {
                    return Err(-27);
                }
                if bytes + len > size {
                    break;
                }
                bytes += len;
                i += 1;
            }
            nodes.push(Node {
                first: items.get(start).map_or(Key::default(), |e| e.borrow().key),
                level: 0,
                start,
                end: i,
            })?;
            if i == items.len() {
                break;
            }
        }
        let mut start = 0;
        let limit = (size - HEADER) / PTR;
        while nodes.len() - start > 1 {
            let end = nodes.len();
            // Balance child counts to avoid a singleton trailing node.
            let groups = (end - start).div_ceil(limit);
            for group in 0..groups {
                let children = (end - start).div_ceil(groups - group);
                let n = Node {
                    first: nodes[start].first,
                    level: nodes[start].level + 1,
                    start,
                    end: start + children,
                };
                if n.level > 7 {
                    return Err(-27);
                }
                nodes.push(n)?;
                start += children;
            }
        }
        Ok(Self { nodes })
    }
    fn write(&self, d: &Disk, owner: u64, t: &Tree, blocks: &[Block], gen: u64) -> Result<()> {
        self.write_items(d, owner, &t.items[..], blocks, gen)
    }

    fn write_items(
        &self,
        d: &Disk,
        owner: u64,
        items: &[impl core::borrow::Borrow<Entry>],
        blocks: &[Block],
        gen: u64,
    ) -> Result<()> {
        let mut p = Bytes::zeros(d.node)?;
        for (idx, n) in self.nodes.iter().enumerate() {
            p.fill(0);
            p[32..48].copy_from_slice(device::metadata_uuid(&d.sb));
            put64(&mut p, 48, blocks[idx].addr);
            put64(&mut p, 56, (1 << 56) | 1);
            p[64..80].copy_from_slice(&d.chunk_uuid);
            put64(&mut p, 80, gen);
            put64(&mut p, 88, owner);
            put32(&mut p, 96, (n.end - n.start) as u32);
            p[100] = n.level;
            let mut top = d.node;
            for (slot, i) in (n.start..n.end).enumerate() {
                if n.level == 0 {
                    let item = items[i].borrow();
                    let off = HEADER + slot * ITEM;
                    top -= item.data.len();
                    item.key.write(&mut p[off..]);
                    put32(&mut p, off + 17, (top - HEADER) as u32);
                    put32(&mut p, off + 21, item.data.len() as u32);
                    p[top..top + item.data.len()].copy_from_slice(&item.data);
                } else {
                    let off = HEADER + slot * PTR;
                    self.nodes[i].first.write(&mut p[off..]);
                    put64(&mut p, off + 17, blocks[i].addr);
                    put64(&mut p, off + 25, gen);
                }
            }
            d.csum.seal(&mut p);
            d.write(blocks[idx].addr, &p)?;
        }
        Ok(())
    }
}

struct PlannedRoot {
    plan: Plan,
    blocks: List<Block>,
}

struct RootPlans {
    id: u64,
    roots: List<PlannedRoot>,
}

impl RootPlans {
    fn new(id: u64, count: usize) -> Result<Self> {
        let mut roots = List::new();
        for _ in 0..count {
            roots.push(PlannedRoot {
                plan: Plan { nodes: List::new() },
                blocks: List::new(),
            })?;
        }
        Ok(Self { id, roots })
    }

    fn replan(&mut self, d: &Disk, groups: Option<&Tree>, tree: &Tree) -> Result<bool> {
        if self.roots.is_empty() {
            return Ok(true);
        }
        if let Some(parts) = extent_v2::partition(d, groups, self.id, self.roots.len(), tree)? {
            for (root, items) in self.roots.iter_mut().zip(parts.iter()) {
                root.plan = Plan::from_items(&items[..], d.node)?;
            }
        } else {
            self.roots[0].plan = Plan::new(tree, d.node)?;
        }
        Ok(self.roots.iter().all(|r| matches_blocks(&r.blocks, &r.plan)))
    }

    fn unrecord(&self, ext: &mut Tree) -> Result<()> {
        for b in self.roots.iter().flat_map(|r| r.blocks.iter()) {
            ext.take(metadata_entry(ext, *b)?.0)?;
        }
        Ok(())
    }

    fn allocate(&mut self, alloc: &mut Allocator, d: &Disk, ext: &mut Tree, gen: u64) -> Result<()> {
        for r in self.roots.iter_mut() {
            assign(alloc, d, &mut r.blocks, &r.plan, 4)?;
            record(ext, self.id, &r.blocks, gen, d, &r.plan)?;
        }
        Ok(())
    }

    fn refresh_first_keys(&self, ext: &mut Tree, d: &Disk) -> Result<()> {
        if u64at(&d.sb, 188) & (1 << 8) == 0 {
            // The last accounting pass can change first keys without changing
            // the number or level of the reserved nodes.
            for r in self.roots.iter() {
                for (b, n) in r.blocks.iter().zip(r.plan.nodes.iter()) {
                    n.first
                        .write(&mut ext.edit(Key(b.addr, EXTENT, d.node as u64), 42)?[24..]);
                }
            }
        }
        Ok(())
    }

    fn write(
        &self,
        d: &Disk,
        root: &mut Tree,
        groups: Option<&Tree>,
        tree: &mut Tree,
        gen: u64,
    ) -> Result<()> {
        if self.roots.is_empty() {
            return Ok(());
        }
        let mut blocks = List::new();
        if let Some(parts) = extent_v2::partition(d, groups, self.id, self.roots.len(), tree)? {
            for (index, (r, items)) in self.roots.iter().zip(parts.iter()).enumerate() {
                r.plan.write_items(d, self.id, &items[..], &r.blocks, gen)?;
                update_root_pointer(
                    root,
                    Key(self.id, ROOT_ITEM, index as u64),
                    &r.blocks,
                    d.node,
                    gen,
                )?;
                for &b in r.blocks.iter() {
                    blocks.push(b)?;
                }
            }
        } else {
            let r = &self.roots[0];
            r.plan.write(d, self.id, tree, &r.blocks, gen)?;
            update_root_pointer(root, subvolume::root_key(root, self.id)?, &r.blocks, d.node, gen)?;
            blocks = List::from_slice(&r.blocks)?;
        }
        tree.blocks = blocks;
        Ok(())
    }
}

pub struct Trees {
    pub root: Tree,
    pub fs: Tree,
    pub cs: Tree,
    pub ext: Tree,
    pub free: Tree,
    pub groups: Option<Tree>,
    pub quota: Option<Tree>,
}
pub struct Transaction {
    pub(super) overwrites: List<file::Overwrite>,
    pub trees: Trees,
    pub alloc: Allocator,
    pub disk: Disk,
    pub devices: Option<(Tree, Tree)>,
    // Supers for the old generation can still reference these physical stripes.
    pub pinned_devices: List<chunk::PhysicalRange>,
    pub(super) retired_zone: Option<Chunk>,
    pub gen: u64,
    pub fsid: u64,
    pub(super) write_fs: bool,
    pub enforce_quota: bool,
    pub highest_root: u64,
}
impl Transaction {
    pub fn begin(v: &Volume) -> Result<Self> {
        let mut tx = Self::begin_with_fs(v, true)?;
        tx.prepare_shared(v.fsid)?;
        Ok(tx)
    }
    pub(super) fn begin_with_fs(v: &Volume, write_fs: bool) -> Result<Self> {
        if v.readonly || (write_fs && v.subvol_readonly) {
            return Err(-30);
        }
        if v.failed {
            return Err(EIO);
        }
        let t = &v.t;
        let mut disk = v.d.fork()?;
        if disk.has_native_zones() {
            disk.zone_writes = Some(core::cell::RefCell::new(List::new()));
        }
        let mut tx = Self {
            trees: Trees {
                root: t.root.fork()?,
                fs: t.fs.fork()?,
                cs: t.cs.fork()?,
                ext: t.ext.fork()?,
                quota: t.quota.as_ref().map(Tree::fork).transpose()?,
                groups: t.groups.as_ref().map(Tree::fork).transpose()?,
                free: Tree {
                    items: List::new(),
                    blocks: List::from_slice(&t.free.blocks)?,
                },
            },
            overwrites: List::new(),
            disk,
            devices: None,
            pinned_devices: List::new(),
            retired_zone: None,
            alloc: Allocator::new(&v.d, &t.ext)?,
            gen: u64at(&v.d.sb, 72).checked_add(1).ok_or(EIO)?,
            fsid: v.fsid,
            write_fs,
            enforce_quota: write_fs,
            highest_root: v.highest_root,
        };
        tx.reclaim_remapped_groups()?;
        Ok(tx)
    }
    // Publish the pointer in the private root tree. The superblock remains
    // the single commit point even when a snapshot also updates the UUID tree.
    pub fn stage_tree(&mut self, id: u64, tree: &mut Tree) -> Result<()> {
        retire(&mut self.trees.ext, id, &tree.blocks)?;
        tree.blocks = List::new();
        let plan = Plan::new(tree, self.disk.node)?;
        while let Err(e) = assign(&mut self.alloc, &self.disk, &mut tree.blocks, &plan, 4) {
            if e != -28 {
                return Err(e);
            }
            self.grow_chunk(4, self.disk.node as u64)?;
        }
        record(
            &mut self.trees.ext,
            id,
            &tree.blocks,
            self.gen,
            &self.disk,
            &plan,
        )?;
        plan.write(&self.disk, id, tree, &tree.blocks, self.gen)?;
        update_root_item(&mut self.trees.root, id, tree, self.disk.node, self.gen)
    }

    // File and checksum items are immutable throughout publication. Lend
    // them to each attempt, including large inline data and checksum arrays.
    // Keep the small control trees and original reservations available for a
    // retry if accounting its own blocks exhausts a metadata/system profile.
    fn commit_attempt(&mut self) -> Result<Self> {
        let blocks = |tree: &Tree| -> Result<Tree> {
            Ok(Tree {
                items: List::new(),
                blocks: List::from_slice(&tree.blocks)?,
            })
        };
        let mut trial = Self {
            overwrites: List::new(),
            disk: self.disk.fork()?,
            alloc: Allocator {
                used: List::from_slice(&self.alloc.used)?,
                exhausted: None,
                zone_windows: List::from_slice(&self.alloc.zone_windows)?,
                reusable_zones: List::from_slice(&self.alloc.reusable_zones)?,
                relocation_profile: self.alloc.relocation_profile,
            },
            pinned_devices: List::from_slice(&self.pinned_devices)?,
            retired_zone: self.retired_zone,
            devices: self
                .devices
                .as_ref()
                .map(|(chunks, dev)| -> Result<_> { Ok((chunks.fork()?, dev.fork()?)) })
                .transpose()?,
            trees: Trees {
                root: self.trees.root.fork()?,
                fs: blocks(&self.trees.fs)?,
                cs: blocks(&self.trees.cs)?,
                ext: self.trees.ext.fork()?,
                free: blocks(&self.trees.free)?,
                groups: self.trees.groups.as_ref().map(Tree::fork).transpose()?,
                quota: self.trees.quota.as_ref().map(Tree::fork).transpose()?,
            },
            gen: self.gen,
            fsid: self.fsid,
            write_fs: self.write_fs,
            enforce_quota: self.enforce_quota,
            highest_root: self.highest_root,
        };
        core::mem::swap(&mut trial.trees.fs.items, &mut self.trees.fs.items);
        core::mem::swap(&mut trial.trees.cs.items, &mut self.trees.cs.items);
        Ok(trial)
    }

    pub fn commit(mut self, v: &mut Volume) -> Result<()> {
        self.stage_stripes()?;
        loop {
            let mut trial = self.commit_attempt()?;
            match trial.publish(v, &self.overwrites) {
                Ok(()) => {
                    v.d = trial.disk;
                    v.t = trial.trees;
                    v.highest_root = trial.highest_root;
                    v.failed = false;
                    return Ok(());
                }
                Err(-28) if !v.failed && trial.alloc.exhausted.is_some() => {
                    core::mem::swap(&mut trial.trees.fs.items, &mut self.trees.fs.items);
                    core::mem::swap(&mut trial.trees.cs.items, &mut self.trees.cs.items);
                    let kind = trial.alloc.exhausted.ok_or(EIO)?;
                    drop(trial);
                    self.grow_chunk(kind, self.disk.node as u64)?;
                }
                Err(e) => return Err(e),
            }
        }
    }

    fn publish(&mut self, v: &mut Volume, overwrites: &[file::Overwrite]) -> Result<()> {
        let d = &mut self.disk;
        let gen = self.gen;
        let t = &mut self.trees;
        for (owner, blocks) in [
            (1, &t.root.blocks),
            (2, &v.t.ext.blocks),
            (self.fsid, &t.fs.blocks),
            (7, &t.cs.blocks),
            (10, &t.free.blocks),
        ] {
            if self.write_fs || owner != self.fsid {
                retire(&mut t.ext, owner, blocks)?;
            }
        }
        let mut chunk_root = None;
        if let Some((chunks, dev)) = &mut self.devices {
            for (id, tree, kind) in [(3, &mut *chunks, 2), (4, &mut *dev, 4)] {
                retire(&mut t.ext, id, &tree.blocks)?;
                tree.blocks = List::new();
                let plan = Plan::new(tree, d.node)?;
                assign(&mut self.alloc, d, &mut tree.blocks, &plan, kind)?;
                record(&mut t.ext, id, &tree.blocks, gen, d, &plan)?;
                plan.write(d, id, tree, &tree.blocks, gen)?;
            }
            chunk_root = chunks.blocks.last().copied();
            update_root_item(&mut t.root, 4, dev, d.node, gen)?;
        }
        let has_free = u64at(&d.sb, 180) & 1 != 0;
        let globals = extent_v2::count(d, &t.root)?.max(1);
        let root = Plan::new(&t.root, d.node)?;
        let fs = Plan::new(&t.fs, d.node)?;
        let mut cs = RootPlans::new(7, globals)?;
        cs.replan(d, t.groups.as_ref(), &t.cs)?;
        for (owner, tree, plan) in [(1, &mut t.root, &root), (self.fsid, &mut t.fs, &fs)] {
            if owner == self.fsid && !self.write_fs {
                continue;
            }
            tree.blocks = List::new();
            assign(&mut self.alloc, d, &mut tree.blocks, plan, 4)?;
            record(&mut t.ext, owner, &tree.blocks, gen, d, plan)?;
        }
        cs.allocate(&mut self.alloc, d, &mut t.ext, gen)?;
        if let Some(q) = &mut t.quota {
            if quota::simple(Some(q))? {
                quota::account_simple(d, q, Some(&v.t), &t.ext, &t.root, gen, self.enforce_quota)?;
            } else {
                quota::recount(d, q, &t.root, &t.fs, self.fsid, gen, self.enforce_quota)?;
            }
            retire(&mut t.ext, 8, &q.blocks)?;
            q.blocks = List::new();
            let plan = Plan::new(q, d.node)?;
            assign(&mut self.alloc, d, &mut q.blocks, &plan, 4)?;
            record(&mut t.ext, 8, &q.blocks, gen, d, &plan)?;
            plan.write(d, 8, q, &q.blocks, gen)?;
            update_root_item(&mut t.root, 8, q, d.node, gen)?;
        }
        // Group counters have fixed width. Reserve their tree once before
        // solving the extent and free-space trees that account for it.
        let group_plan = if let Some(groups) = &mut t.groups {
            retire(&mut t.ext, 11, &groups.blocks)?;
            groups.blocks = List::new();
            let plan = Plan::new(groups, d.node)?;
            assign(&mut self.alloc, d, &mut groups.blocks, &plan, 4)?;
            record(&mut t.ext, 11, &groups.blocks, gen, d, &plan)?;
            update_root_item(&mut t.root, 11, groups, d.node, gen)?;
            Some(plan)
        } else {
            None
        };
        let remap_plan = if let Some(mut remap) = d.remap.take() {
            let plan = if remap.retire_unused(d, &t.ext)? {
                let tree = &mut remap.tree;
                tree.blocks = List::new();
                let plan = Plan::new(tree, d.node)?;
                assign(&mut self.alloc, d, &mut tree.blocks, &plan, remap::METADATA)?;
                if t.root.pos(Key(remap::ROOT, ROOT_ITEM, 0)).is_ok() {
                    update_root_item(&mut t.root, remap::ROOT, tree, d.node, gen)?;
                }
                remap.record_nodes(gen)?;
                Some(plan)
            } else {
                None
            };
            d.remap = Some(remap);
            plan
        } else {
            None
        };
        if let Some(c) = self.retired_zone {
            let first = t.ext.items.partition_point(|i| i.key.0 < c.start);
            if t.ext.items[first..].iter().take_while(|i| i.key.0 < c.start + c.len)
                .any(|i| matches!(i.key.1, EXTENT | META))
            {
                return Err(EIO);
            }
        }
        // Extent/free-space trees describe their own blocks. Solve the two
        // sizes before writing either tree. Dropped reservations stay pinned
        // for this transaction, so no tentative address is accidentally reused.
        let mut ep = RootPlans::new(2, globals)?;
        let mut fp = RootPlans::new(10, if has_free { globals } else { 0 })?;
        let mut settled = None;
        for _ in 0..16 {
            let used = account(d, &mut t.ext, t.groups.as_mut(), &mut t.free, has_free)?;
            let extent_fits = ep.replan(d, t.groups.as_ref(), &t.ext)?;
            let free_fits = fp.replan(d, t.groups.as_ref(), &t.free)?;
            if extent_fits && free_fits {
                settled = Some(used);
                break;
            }
            ep.unrecord(&mut t.ext)?;
            fp.unrecord(&mut t.ext)?;
            ep.allocate(&mut self.alloc, d, &mut t.ext, gen)?;
            fp.allocate(&mut self.alloc, d, &mut t.ext, gen)?;
        }
        let used = settled.ok_or(-28)?;
        ep.refresh_first_keys(&mut t.ext, d)?;
        fp.refresh_first_keys(&mut t.ext, d)?;
        if self.write_fs {
            update_root_item(&mut t.root, self.fsid, &t.fs, d.node, gen)?;
            fs.write(d, self.fsid, &t.fs, &t.fs.blocks, gen)?;
        }
        cs.write(d, &mut t.root, t.groups.as_ref(), &mut t.cs, gen)?;
        ep.write(d, &mut t.root, t.groups.as_ref(), &mut t.ext, gen)?;
        fp.write(d, &mut t.root, t.groups.as_ref(), &mut t.free, gen)?;
        if let (Some(plan), Some(groups)) = (group_plan, &t.groups) {
            plan.write(d, 11, groups, &groups.blocks, gen)?;
        }
        if let Some(plan) = &remap_plan {
            let tree = &d.remap.as_ref().ok_or(EIO)?.tree;
            plan.write(d, remap::ROOT, tree, &tree.blocks, gen)?;
        }
        root.write(d, 1, &t.root, &t.root.blocks, gen)?;
        if d.has_native_zones() {
            // A command can advance a hardware write pointer before reporting
            // an error. Remount and report it again before reserving space.
            v.failed = true;
            d.flush_zoned(&self.alloc.reusable_zones)?;
        }
        d.flush()?;
        let newroot = t.root.blocks.last().ok_or(EIO)?;
        let mut sb = Bytes::from_slice(&d.sb)?;
        put64(&mut sb, 72, gen);
        put64(&mut sb, 80, newroot.addr);
        sb[198] = newroot.level;
        if let Some(b) = chunk_root {
            put64(&mut sb, 88, b.addr);
            put64(&mut sb, 164, gen);
            sb[199] = b.level;
        }
        if remap_plan.is_some() {
            d.remap.as_ref().ok_or(EIO)?.update_super(&mut sb, gen)?;
        }
        put64(&mut sb, 120, used);
        // Invalidate the legacy v1 free-space cache when its generation is
        // stale. The v2 free-space tree above is transactionally current.
        if !has_free {
            put64(&mut sb, 555, u64::MAX);
        }
        // A failed super write/flush has an ambiguous outcome. Require a new
        // mount before any more allocations can recycle blocks from either root.
        backup_roots(&mut sb, &t.root)?;
        d.prepare_members(&v.d)?;
        replace::prepare_switch(d, &v.d, &mut v.failed, &mut sb, v.pending_replace.is_some())?;
        // Allocation, qgroup checks and COW metadata I/O have all succeeded.
        file::apply_overwrites(d, overwrites, &mut v.failed)?;
        v.failed = true;
        d.publish_super(&mut sb)?;
        self.disk.sb = sb;
        Ok(())
    }
}

// Older volumes store the first key and level inside an EXTENT_ITEM.
// Volumes converted to skinny metadata may still contain both representations.
pub(super) fn metadata_entry(ext: &Tree, block: Block) -> Result<(Key, usize)> {
    let pos = ext
        .items
        .partition_point(|i| i.key < Key(block.addr, EXTENT, 0));
    let item = ext.items.get(pos).ok_or(EIO)?;
    if item.key.0 != block.addr || item.data.len() < 24 || u64at(&item.data, 16) & 2 == 0 {
        return Err(EIO);
    }
    match item.key.1 {
        META if item.key.2 == u64::from(block.level) => Ok((item.key, 24)),
        EXTENT if item.data.len() >= 42 && item.data[41] == block.level => Ok((item.key, 42)),
        _ => Err(EIO),
    }
}
pub(super) fn retire(ext: &mut Tree, owner: u64, blocks: &[Block]) -> Result<()> {
    for b in blocks.iter() {
        let (key, refs) = metadata_entry(ext, *b)?;
        let data = ext.take(key)?;
        if data.len() != refs + 9
            || u64at(&data, 0) != 1
            || u64at(&data, 16) != 2
            || data[refs] != 176
            || u64at(&data, refs + 1) != owner
        {
            return Err(UNSUPPORTED);
        }
    }
    Ok(())
}
fn update_root_item(
    root: &mut Tree,
    id: u64,
    tree: &Tree,
    nodesize: usize,
    gen: u64,
) -> Result<()> {
    update_root_pointer(root, subvolume::root_key(root, id)?, &tree.blocks, nodesize, gen)
}
fn update_root_pointer(
    root: &mut Tree,
    key: Key,
    blocks: &[Block],
    nodesize: usize,
    gen: u64,
) -> Result<()> {
    let b = blocks.last().ok_or(EIO)?;
    let item = root.edit(key, 239)?;
    put64(item, 160, gen);
    put64(item, 176, b.addr);
    put64(item, 192, blocks.len() as u64 * nodesize as u64);
    item[238] = b.level;
    if item.len() >= 247 {
        put64(item, 239, gen);
    }
    Ok(())
}
fn backup_roots(sb: &mut [u8], root: &Tree) -> Result<()> {
    // The four recovery slots follow the 2048-byte system chunk array.
    // Replace the oldest slot, keeping the other generations available.
    let at = (0..4)
        .map(|i| 2859 + i * 168)
        .min_by_key(|&i| u64at(sb, i + 8))
        .ok_or(EIO)?;
    let mut slot = [0u8; 168];
    for (i, (addr, gen, level)) in [(80, 72, 198), (88, 164, 199)].into_iter().enumerate() {
        put64(&mut slot, 16 * i, u64at(sb, addr));
        put64(&mut slot, 16 * i + 8, u64at(sb, gen));
        slot[152 + i] = sb[level];
    }
    for (i, id) in [(2, 2), (3, 5), (4, 4), (5, 7)] {
        if extent_v2::enabled(sb) && matches!(id, 2 | 7) {
            continue;
        }
        let p = root.require(subvolume::root_key(root, id)?, 239)?;
        put64(&mut slot, 16 * i, u64at(p, 176));
        put64(&mut slot, 16 * i + 8, u64at(p, 160));
        slot[152 + i] = p[238];
    }
    for (i, off) in [(96, 112), (104, 120), (112, 136)] {
        put64(&mut slot, i, u64at(sb, off));
    }
    sb[at..at + 168].copy_from_slice(&slot);
    Ok(())
}
fn matches_blocks(b: &[Block], p: &Plan) -> bool {
    b.len() == p.nodes.len()
        && b.iter()
            .zip(p.nodes.iter())
            .all(|(b, n)| b.level == n.level)
}
fn assign(
    a: &mut Allocator,
    d: &Disk,
    blocks: &mut List<Block>,
    p: &Plan,
    kind: u64,
) -> Result<()> {
    while blocks.len() > p.nodes.len() {
        blocks.remove(blocks.len() - 1);
    }
    for (i, n) in p.nodes.iter().enumerate() {
        if i < blocks.len() {
            blocks[i].level = n.level;
        } else {
            blocks.push(Block {
                addr: a.reserve(d, d.node as u64, kind)?,
                level: n.level,
            })?;
        }
    }
    Ok(())
}
fn record(
    ext: &mut Tree,
    owner: u64,
    blocks: &[Block],
    gen: u64,
    d: &Disk,
    plan: &Plan,
) -> Result<()> {
    let skinny = u64at(&d.sb, 188) & (1 << 8) != 0;
    let refs = if skinny { 24 } else { 42 };
    for (b, n) in blocks.iter().zip(plan.nodes.iter()) {
        let mut p = Bytes::zeros(refs + 9)?;
        put64(&mut p, 0, 1);
        put64(&mut p, 8, gen);
        put64(&mut p, 16, 2);
        let key = if skinny {
            Key(b.addr, META, b.level as u64)
        } else {
            n.first.write(&mut p[24..]);
            p[41] = b.level;
            Key(b.addr, EXTENT, d.node as u64)
        };
        p[refs] = 176;
        put64(&mut p, refs + 1, owner);
        ext.add(key, p)?;
    }
    Ok(())
}
fn account(
    d: &Disk,
    ext: &mut Tree,
    mut groups: Option<&mut Tree>,
    free: &mut Tree,
    has_free: bool,
) -> Result<u64> {
    free.items = List::new();
    let mut total = 0u64;
    let mut remap_nodes = List::new();
    if let Some(remap) = &d.remap {
        remap_nodes.reserve(remap.tree.blocks.len())?;
        for b in remap.tree.blocks.iter() {
            remap_nodes.push(b.addr)?;
        }
        remap_nodes.sort_unstable();
    }
    for &c in d.chunks.iter() {
        let mut pos = c.start;
        let end = c.start + c.len;
        let mut count = 0u32;
        let mut used = 0;
        let build_free = has_free && c.flags & remap::REMAPPED == 0;
        let mut gap = |start: u64, stop: u64| -> Result<()> {
            if build_free && start < stop {
                free.add(Key(start, 199, stop - start), Bytes::new())?;
                count = count.checked_add(1).ok_or(EIO)?;
            }
            Ok(())
        };
        let mut occupy = |start: u64, length: u64| -> Result<()> {
            if start < pos || start >= end || length == 0 || length > end - start {
                return Err(EIO);
            }
            gap(pos, start)?;
            pos = start + length;
            Ok(())
        };
        let (destinations, identities) = d.remap.as_ref().map_or((&[][..], 0), |m| m.in_chunk(c));
        let mut destinations = destinations.iter().peekable();
        let mut remapped = 0u64;
        let first = ext.items.partition_point(|i| i.key.0 < c.start);
        for i in ext.items[first..].iter().take_while(|i| i.key.0 < end) {
            let Some(len) = evacuate::extent_length(i, d.node) else {
                continue;
            };
            while let Some(r) = destinations.next_if(|r| r.start < i.key.0) {
                occupy(r.start, r.end - r.start)?;
                remapped += r.end - r.start;
            }
            occupy(i.key.0, len)?;
            used += len;
        }
        for r in destinations {
            occupy(r.start, r.end - r.start)?;
            remapped += r.end - r.start;
        }
        if c.flags & remap::METADATA != 0 {
            let first = remap_nodes.partition_point(|&at| at < c.start);
            for &at in remap_nodes[first..].iter().take_while(|&&at| at < end) {
                occupy(at, d.node as u64)?;
                used += d.node as u64;
            }
        }
        gap(pos, end)?;
        let group_tree = groups.as_deref_mut().unwrap_or(ext);
        let item_size = if d.remap.is_some() { remap::GROUP_SIZE } else { 24 };
        let group = group_tree.edit(Key(c.start, GROUP, c.len), item_size)?;
        if u64at(group, 16) != c.flags {
            return Err(EIO);
        }
        put64(group, 0, used);
        if d.remap.is_some() {
            put64(group, 24, remapped);
            put32(group, 32, identities);
        }
        total = total.checked_add(used).ok_or(EIO)?;
        if build_free {
            let mut info = Bytes::zeros(8)?;
            put32(&mut info, 0, count);
            free.add(Key(c.start, 198, c.len), info)?;
        }
    }
    Ok(total)
}
