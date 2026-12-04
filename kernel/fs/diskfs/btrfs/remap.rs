//! Logical-to-logical translation for block groups relocated by Linux.
use super::*;

pub(super) const FEATURE: u64 = 1 << 17;
pub(super) const REMAPPED: u64 = 1 << 11;
pub(super) const METADATA: u64 = 1 << 12;
pub(super) const ROOT: u64 = 13;
pub(super) const GROUP_SIZE: usize = 36;
const IDENTITY: u8 = 234;
const FORWARD: u8 = 235;
const BACKREF: u8 = 236;

#[derive(Clone, Copy, PartialEq, Eq)]
pub(super) struct Mapping {
    pub(super) start: u64,
    pub(super) end: u64,
    target: u64,
}

impl Mapping {
    fn at(self, addr: u64) -> u64 {
        self.target + (addr - self.start)
    }
    fn identity(self) -> bool {
        self.start == self.target
    }
}

pub(super) struct RemapTree {
    pub(super) tree: Tree,
    forward: List<Mapping>,
    reverse: List<Mapping>,
    nodes: List<BlockGeneration>,
}

pub(super) fn enabled(sb: &[u8]) -> bool {
    u64at(sb, 188) & FEATURE != 0
}

pub(super) fn load(d: &mut Disk) -> Result<RemapTree> {
    let root = Block {
        addr: u64at(&d.sb, 595),
        level: d.sb[611],
    };
    let generation = u64at(&d.sb, 603);
    if generation == 0 || generation > u64at(&d.sb, 72) {
        return Err(EIO);
    }
    let mut nodes = List::new();
    let tree = d.load_tree_details(ROOT, root, generation, None, Some(&mut nodes))?;
    nodes.sort_unstable_by_key(|n| n.block.addr);
    if tree.blocks.iter().any(|b| {
        !d.mapping(b.addr, d.node)
            .is_ok_and(|c| c.flags & (METADATA | REMAPPED) == METADATA)
    }) {
        return Err(EIO);
    }
    let mut forward = List::new();
    let mut reverse = List::new();
    let mut prev_end = 0;
    let sector = d.sector as u64;
    for item in tree.items.iter() {
        let Key(start, kind, length) = item.key;
        if start < prev_end || length == 0 || (start | length) % sector != 0 {
            return Err(EIO);
        }
        let end = start.checked_add(length).ok_or(EIO)?;
        prev_end = end;
        let chunk = d.mapping_range(start, length)?;
        let target = match (kind, item.data.len()) {
            (IDENTITY, 0) if chunk.flags & REMAPPED != 0 && chunk.count != 0 => start,
            (FORWARD | BACKREF, 8) => {
                let target = u64at(&item.data, 0);
                if target % sector != 0 || target == start {
                    return Err(EIO);
                }
                let other = d.mapping_range(target, length)?;
                let (source, destination, matching) = if kind == FORWARD {
                    (chunk, other, BACKREF)
                } else {
                    (other, chunk, FORWARD)
                };
                if source.flags & REMAPPED == 0
                    || destination.flags & REMAPPED != 0
                    || u64at(tree.require(Key(target, matching, length), 8)?, 0) != start
                {
                    return Err(EIO);
                }
                if kind == BACKREF {
                    reverse.push(Mapping { start, end, target })?;
                    continue;
                }
                target
            }
            _ => return Err(EIO),
        };
        forward.push(Mapping { start, end, target })?;
    }
    Ok(RemapTree {
        tree,
        forward,
        reverse,
        nodes,
    })
}

fn covering(map: &[Mapping], addr: u64) -> Option<Mapping> {
    let i = map.partition_point(|run| run.start <= addr);
    map[..i].last().copied().filter(|r| addr < r.end)
}

fn within(map: &[Mapping], chunk: Chunk) -> &[Mapping] {
    let first = map.partition_point(|r| r.start < chunk.start);
    let end = map.partition_point(|r| r.start < chunk.start + chunk.len);
    &map[first..end]
}

impl RemapTree {
    pub(super) fn fork(&self) -> Result<Self> {
        Ok(Self {
            tree: self.tree.fork()?,
            forward: List::from_slice(&self.forward)?,
            reverse: List::from_slice(&self.reverse)?,
            nodes: List::from_slice(&self.nodes)?,
        })
    }

    pub(super) fn translate(&self, addr: u64, len: u64) -> Result<(u64, u64)> {
        let run = covering(&self.forward, addr).ok_or(EIO)?;
        Ok((run.at(addr), len.min(run.end - addr)))
    }

    pub(super) fn update_super(&self, sb: &mut [u8], gen: u64) -> Result<()> {
        let root = self.tree.blocks.last().ok_or(EIO)?;
        put64(sb, 595, root.addr);
        put64(sb, 603, gen);
        sb[611] = root.level;
        Ok(())
    }

    pub(super) fn record_nodes(&mut self, generation: u64) -> Result<()> {
        self.nodes.truncate(0);
        self.nodes.reserve(self.tree.blocks.len())?;
        for &block in self.tree.blocks.iter() {
            self.nodes.push(BlockGeneration { block, generation })?;
        }
        self.nodes.sort_unstable_by_key(|n| n.block.addr);
        Ok(())
    }

    pub(super) fn nodes(&self, low: u64, high: u64, node: usize) -> &[BlockGeneration] {
        let first = self
            .nodes
            .partition_point(|n| n.block.addr + node as u64 <= low);
        let end = self.nodes.partition_point(|n| n.block.addr < high);
        &self.nodes[first..end]
    }

    // In a remapped source group only identity ranges still have live bytes.
    // In a destination group a reverse mapping supplies their original owner.
    pub(super) fn physical_window(&self, c: Chunk, start: u64, end: u64) -> (Option<u64>, u64) {
        let source = c.flags & REMAPPED != 0;
        let map = if source { &self.forward } else { &self.reverse };
        let next = map.partition_point(|r| r.end <= start);
        match map.get(next) {
            Some(&r) if start >= r.start => (
                (!source || r.identity()).then(|| r.at(start)),
                end.min(r.end),
            ),
            nearby => (
                (!source).then_some(start),
                nearby.map_or(end, |r| end.min(r.start)),
            ),
        }
    }

    pub(super) fn destinations(&self) -> &[Mapping] {
        &self.reverse
    }

    pub(super) fn in_chunk(&self, c: Chunk) -> (&[Mapping], u32) {
        let identities = within(&self.forward, c)
            .iter()
            .filter(|r| r.identity())
            .count();
        (within(&self.reverse, c), identities as u32)
    }

    // Intersect the committed mappings with the transaction's remaining
    // allocations. The same extent can be reachable from several snapshots.
    // It leaves the extent tree only when its last reference is dropped.
    fn live(&self, d: &Disk, ext: &Tree) -> Result<List<Mapping>> {
        let mut live: List<Mapping> = List::new();
        for e in ext.items.iter() {
            let Some(len) = evacuate::extent_length(e, d.node) else {
                continue;
            };
            let c = d.mapping_range(e.key.0, len)?;
            if c.flags & METADATA != 0 {
                return Err(EIO);
            }
            if c.flags & REMAPPED == 0 {
                let pos = self.reverse.partition_point(|r| r.end <= e.key.0);
                if self
                    .reverse
                    .get(pos)
                    .is_some_and(|r| r.start < e.key.0 + len)
                {
                    return Err(EIO);
                }
                continue;
            }
            let stop = e.key.0 + len;
            let mut at = e.key.0;
            while at < stop {
                let old = covering(&self.forward, at).ok_or(EIO)?;
                let end = stop.min(old.end);
                if let Some(last) = live
                    .last_mut()
                    .filter(|r| r.start >= old.start && r.end == at)
                {
                    last.end = end;
                } else {
                    live.push(Mapping {
                        start: at,
                        end,
                        target: old.at(at),
                    })?;
                }
                at = end;
            }
        }
        Ok(live)
    }

    pub(super) fn validate(&self, d: &Disk, ext: &Tree, groups: &Tree) -> Result<()> {
        if *self.live(d, ext)? != *self.forward {
            return Err(EIO);
        }
        for &c in d.chunks.iter() {
            let group = groups.require(Key(c.start, 192, c.len), GROUP_SIZE)?;
            let (runs, identities) = self.in_chunk(c);
            if group.len() != GROUP_SIZE
                || u64at(group, 16) != c.flags
                || u64at(group, 24) != runs.iter().map(|r| r.end - r.start).sum()
                || u32at(group, 32) != identities
            {
                return Err(EIO);
            }
            if c.flags & METADATA != 0 {
                let nodes = self
                    .tree
                    .blocks
                    .iter()
                    .filter(|b| b.addr >= c.start && b.addr < c.start + c.len)
                    .count();
                if u64at(group, 0) != nodes as u64 * d.node as u64 {
                    return Err(EIO);
                }
            }
        }
        Ok(())
    }

    pub(super) fn retire_unused(&mut self, d: &Disk, ext: &Tree) -> Result<bool> {
        let live = self.live(d, ext)?;
        if *live == *self.forward {
            return Ok(false);
        }
        let mut items = List::new();
        let mut reverse = List::new();
        for &r in live.iter() {
            let len = r.end - r.start;
            if r.identity() {
                items.push(Entry {
                    key: Key(r.start, IDENTITY, len),
                    data: Bytes::new(),
                })?;
            } else {
                items.push(Entry {
                    key: Key(r.start, FORWARD, len),
                    data: Bytes::from_slice(&r.target.to_le_bytes())?,
                })?;
                items.push(Entry {
                    key: Key(r.target, BACKREF, len),
                    data: Bytes::from_slice(&r.start.to_le_bytes())?,
                })?;
                reverse.push(Mapping {
                    start: r.target,
                    end: r.target + len,
                    target: r.start,
                })?;
            }
        }
        items.sort_unstable_by_key(|i| i.key);
        reverse.sort_unstable_by_key(|r| r.start);
        self.tree.items = items;
        self.forward = live;
        self.reverse = reverse;
        Ok(true)
    }
}

impl Transaction {
    // Only reclaim groups that were already retired in the committed extent
    // and remap trees. A failed commit must leave their previous stripes usable.
    pub(super) fn reclaim_remapped_groups(&mut self) -> Result<()> {
        let Some(remap) = &self.disk.remap else {
            return Ok(());
        };
        let mut retired = List::new();
        for &c in self.disk.chunks.iter().filter(|c| c.flags & REMAPPED != 0) {
            let runs = within(&remap.forward, c);
            if (c.count != 0 || runs.is_empty()) && !runs.iter().any(|r| r.identity()) {
                retired.push((c, runs.is_empty()))?;
            }
        }
        if retired.is_empty() {
            return Ok(());
        }
        self.load_device_trees()?;
        let (chunks, dev) = self.devices.as_mut().ok_or(EIO)?;
        let groups = self.trees.groups.as_mut().ok_or(EIO)?;
        let d = &mut self.disk;
        for &(c, remove) in retired.iter() {
            let bytes = c.physical_len();
            let stripes = List::from_slice(c.stripes(d))?;
            for s in stripes.iter() {
                let member = &mut d.members[s.dev];
                let id = member.id();
                let extent = dev.take(Key(id, 204, s.offset))?;
                if extent.len() != 48
                    || u64at(&extent, 16) != c.start
                    || u64at(&extent, 24) != bytes
                {
                    return Err(EIO);
                }
                let device = chunks.edit(Key(1, 216, id), 98)?;
                let used = u64at(device, 16).checked_sub(bytes).ok_or(EIO)?;
                put64(device, 16, used);
                member.item.copy_from_slice(device);
                self.pinned_devices.push(chunk::PhysicalRange {
                    id,
                    start: s.offset,
                    end: s.offset + bytes,
                })?;
            }
            let key = Key(256, 228, c.start);
            let old = chunks.take(key)?;
            if remove {
                groups.take(Key(c.start, 192, c.len))?;
            } else {
                let mut item = Bytes::from_slice(&old[..48])?;
                item[44..48].fill(0);
                chunks.add(key, item)?;
            }
        }
        d.rebuild_chunk_map(chunks)
    }
}
