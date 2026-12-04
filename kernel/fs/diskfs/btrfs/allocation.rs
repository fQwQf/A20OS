//! Allocated data and metadata in a chunk's physical stripe order.
use super::*;
use evacuate::{extent_length, extent_unit, ExtentCheck};

fn entries(v: &Volume, low: u64, high: u64) -> &[format::Entry] {
    let items = &v.t.ext.items;
    let first = items.partition_point(|i| i.key.0 < low);
    let end = items.partition_point(|i| i.key.0 < high);
    let prev = items[..first]
        .iter()
        .enumerate()
        .rev()
        .find_map(|(pos, i)| {
            extent_length(i, v.d.node).map(|len| (pos, i.key.0.saturating_add(len)))
        });
    let start = prev
        .filter(|&(_, stop)| stop > low)
        .map_or(first, |(pos, _)| pos);
    &items[start..end]
}

fn unit_in_chunk(d: &Disk, c: Chunk, i: &format::Entry, len: u64) -> Result<(bool, usize)> {
    if i.key.0 % d.sector as u64 != 0
        || i.key.0 < c.start
        || i.key
            .0
            .checked_add(len)
            .is_none_or(|end| end > c.start + c.len)
    {
        return Err(EIO);
    }
    extent_unit(d, i, len)
}

pub(super) struct Unit<'a> {
    pub addr: u64,
    pub extent: u64,
    pub size: usize,
    pub check: ExtentCheck<'a>,
    pub level: Option<u64>,
    owner: Option<u64>,
}

impl<'a> Unit<'a> {
    fn extent(
        v: &'a Volume,
        entry: &format::Entry,
        meta: bool,
        size: usize,
        addr: u64,
    ) -> Result<Self> {
        let level = if meta {
            Some(if entry.key.1 == 169 {
                entry.key.2
            } else {
                u64::from(*entry.data.get(41).ok_or(EIO)?)
            })
        } else {
            None
        };
        Ok(Self {
            addr,
            extent: entry.key.0,
            size,
            check: ExtentCheck::new(v, addr, meta.then(|| u64at(&entry.data, 8)))?,
            level,
            owner: None,
        })
    }

    fn remap_node(d: &Disk, node: BlockGeneration) -> Self {
        Self {
            addr: node.block.addr,
            extent: node.block.addr,
            size: d.node,
            check: ExtentCheck::Tree(node.generation),
            level: Some(u64::from(node.block.level)),
            owner: Some(remap::ROOT),
        }
    }

    pub fn verified(&self) -> bool {
        !matches!(self.check, ExtentCheck::NoSum)
    }

    pub fn valid_header(&self, d: &Disk, bytes: &[u8]) -> bool {
        if !self.check.valid_header(d, self.addr, bytes) {
            return false;
        }
        let Some(expected) = self.level else {
            return true;
        };
        let level = bytes[100];
        let count = u32at(bytes, 96) as usize;
        level <= 7
            && u64::from(level) == expected
            && (level == 0 || count != 0)
            && count <= (bytes.len() - HEADER) / if level == 0 { ITEM } else { PTR }
            && self.owner.is_none_or(|root| u64at(bytes, 88) == root)
    }
    pub fn read(&self, d: &Disk, bytes: &mut [u8], avoid: Option<usize>) -> Result<()> {
        let valid = |p: &[u8]| self.check.valid_sum(d, p) && self.valid_header(d, p);
        let verified = self.verified();
        if avoid.is_some()
            && d.read_checked(self.addr, bytes, avoid, verified, valid)
                .is_ok()
        {
            return Ok(());
        }
        d.read_checked(self.addr, bytes, None, verified, valid)
    }
}

pub(super) struct Section<'a> {
    pub unit: Unit<'a>,
    pub logical: u64,
    pub extent_end: u64,
    pub offset: usize,
    pub len: usize,
}

impl Volume {
    fn physical_window(&self, chunk: Chunk, start: u64, end: u64) -> (Option<u64>, u64) {
        self.d.remap.as_ref().map_or((Some(start), end), |tree| {
            tree.physical_window(chunk, start, end)
        })
    }

    pub(super) fn has_allocations(&self, c: Chunk, mut start: u64, end: u64) -> Result<bool> {
        let d = &self.d;
        if c.flags & remap::METADATA != 0 {
            return Ok(!d
                .remap
                .as_ref()
                .ok_or(EIO)?
                .nodes(start, end, d.node)
                .is_empty());
        }
        while start < end {
            let (owner, next) = self.physical_window(c, start, end);
            if let Some(owner) = owner {
                if entries(self, owner, owner + (next - start))
                    .iter()
                    .any(|i| extent_length(i, d.node).is_some())
                {
                    return Ok(true);
                }
            }
            start = next;
        }
        Ok(false)
    }

    pub(super) fn walk_allocations<'a>(
        &'a self,
        chunk: Chunk,
        mut start: u64,
        end: u64,
        mut visit: impl FnMut(Section<'a>) -> Result<()>,
    ) -> Result<()> {
        let d = &self.d;
        let mut emit = |unit: Unit<'a>, low, high, logical| {
            let from = unit.addr.max(low);
            let to = (unit.addr + unit.size as u64).min(high);
            visit(Section {
                logical: logical + (from - low),
                extent_end: logical + (high - low),
                offset: (from - unit.addr) as usize,
                len: (to - from) as usize,
                unit,
            })
        };
        if start >= end {
            return Ok(());
        }
        if chunk.flags & remap::METADATA != 0 {
            for &node in d.remap.as_ref().ok_or(EIO)?.nodes(start, end, d.node) {
                emit(
                    Unit::remap_node(d, node),
                    start,
                    end.min(node.block.addr + d.node as u64),
                    start,
                )?;
            }
            return Ok(());
        }
        while start < end {
            let (owner, next) = self.physical_window(chunk, start, end);
            if let Some(low) = owner {
                let high = low + (next - start);
                let source = if d.remap.is_some() {
                    *d.mapping_range(low, high - low)?
                } else {
                    chunk
                };
                for entry in entries(self, low, high) {
                    let Some(len) = extent_length(entry, d.node) else {
                        continue;
                    };
                    let (meta, size) = unit_in_chunk(d, source, entry, len)?;
                    let extent = entry.key.0;
                    let first = extent + low.saturating_sub(extent) / size as u64 * size as u64;
                    let stop = (extent + len).min(high);
                    for addr in (first..stop).step_by(size) {
                        emit(
                            Unit::extent(self, entry, meta, size, addr)?,
                            low,
                            stop,
                            start,
                        )?;
                    }
                }
            }
            start = next;
        }
        Ok(())
    }

    pub(super) fn allocation_at(&self, chunk: Chunk, logical: u64) -> Result<Option<Section<'_>>> {
        let mut found = None;
        self.walk_allocations(chunk, logical, logical + self.d.sector as u64, |section| {
            if found.is_some() {
                return Err(EIO);
            }
            found = Some(section);
            Ok(())
        })?;
        Ok(found)
    }
}
