//! Relocate block groups for balance and member removal while preserving
//! logical extent addresses. The old chunk map stays readable until commit.
use super::*;
use chunk::{largest_gap, Gap, PhysicalRange};
use core::sync::atomic::{AtomicU32, Ordering};

// Shared with btrfs_sb.device_operation. Cancellation and entering the
// commit phase race through the same atomic so exactly one can succeed.
const EVACUATING: u32 = 1;
const PUBLISHING: u32 = 3;
pub(super) fn check_cancel(state: &AtomicU32) -> Result<()> {
    if matches!(state.load(Ordering::Acquire), EVACUATING | balance::RUNNING) {
        Ok(())
    } else {
        Err(-125)
    }
}

pub(super) fn extent_length(i: &format::Entry, node: usize) -> Option<u64> {
    match i.key.1 {
        168 => Some(i.key.2),
        169 => Some(node as u64),
        _ => None,
    }
}

pub(super) fn relocatable(v: &Volume, c: Chunk) -> bool {
    c.count != 0
        && (c.flags & remap::REMAPPED == 0
            || v.d.remap.as_ref().is_some_and(|m| m.in_chunk(c).1 != 0))
}

fn occupied_ranges(v: &Volume, c: Chunk) -> Result<List<(u64, u64)>> {
    let mut ranges = List::new();
    let end = c.start + c.len;
    if c.flags & remap::REMAPPED != 0 {
        // The virtual source range still owns the original extents. Leave its
        // boundaries intact even if only a few identity mappings need stripes.
        ranges.push((c.start, end))?;
        return Ok(ranges);
    }
    let first = v.t.ext.items.partition_point(|i| i.key.0 < c.start);
    for entry in v.t.ext.items[first..].iter().take_while(|i| i.key.0 < end) {
        if let Some(len) = extent_length(entry, v.d.node) {
            let stop = entry.key.0.checked_add(len).filter(|n| *n <= end).ok_or(EIO)?;
            ranges.push((entry.key.0, stop))?;
        }
    }
    if let Some(m) = &v.d.remap {
        // Each reverse mapping must fit in one chunk even when it covers
        // several extents. Remap-tree nodes have no extent items of their own.
        for r in m.in_chunk(c).0 {
            ranges.push((r.start, r.end))?;
        }
        if c.flags & remap::METADATA != 0 {
            for n in m.nodes(c.start, end, v.d.node) {
                ranges.push((n.block.addr, n.block.addr + v.d.node as u64))?;
            }
        }
        ranges.sort_unstable();
    }
    Ok(ranges)
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Packing {
    KeepGroups,
    CompactWithHeadroom,
    FitLiveExtents,
}

// Offsets within the original block group. The outer range is aligned to
// its full stripe cycle so a constrained placement may retain old replicas.
struct BalanceSpan {
    lower: u64,
    first: u64,
    end: u64,
    upper: u64,
    reserve: u64,
}

struct Evacuation<'a> {
    old: &'a Disk,
    remove: usize,
    dev: &'a mut Tree,
    chunks: &'a mut Tree,
    groups: &'a mut Tree,
    pinned: &'a mut List<PhysicalRange>,
}

impl Evacuation<'_> {
    fn gaps(&self, profile: u64) -> Result<List<Gap>> {
        let mut gaps = List::new();
        let dup = profile == 32;
        for (index, d) in self.old.members.iter().enumerate() {
            if index != self.remove && d.present() {
                let g = largest_gap(index, d, self.dev, if dup { 2 } else { 1 }, self.pinned)?;
                if g.length != 0 {
                    gaps.push(g)?;
                }
            }
        }
        gaps.sort_unstable_by(|a, b| b.length.cmp(&a.length).then(a.member.cmp(&b.member)));
        Ok(gaps)
    }

    fn layout(&self, c: Chunk, logical: u64, len: u64) -> Result<List<Stripe>> {
        let profile = c.profile();
        let gaps = self.gaps(profile)?;
        let mut out = List::new();
        let old = c.stripes(self.old);
        let cycle = c.groups() * STRIPE_LEN;
        if old
            .iter()
            .all(|s| s.dev == self.remove || self.old.members[s.dev].present())
            && !self.old.displaced(c)
            && profile != 32
            && c.parity() == 0
            && (logical - c.start) % cycle == 0
            && len % cycle == 0
        {
            // Preserve surviving stripes even when a compact group only covers
            // a slice of the original. A group starts at stripe index zero.
            let shift = (logical - c.start) / c.groups();
            if let Some(g) = gaps
                .iter()
                .find(|g| g.length >= len / c.groups() && !old.iter().any(|s| s.dev == g.member))
            {
                for &s in old {
                    out.push(if s.dev == self.remove {
                        Stripe {
                            dev: g.member,
                            offset: g.start,
                        }
                    } else {
                        Stripe {
                            dev: s.dev,
                            offset: s.offset + shift,
                        }
                    })?;
                }
                return Ok(out);
            }
        }
        let dup = profile == 32;
        let step = if matches!(profile, 8 | 64 | 128 | 256) {
            c.copies
        } else {
            0
        };
        let mut count = if dup {
            1
        } else if step != 0 {
            (gaps.len().min(c.count) / step) * step
        } else {
            c.copies
        };
        while count > c.parity() && count <= gaps.len() {
            let groups = if dup {
                1
            } else {
                (count - c.parity()) / c.copies
            } as u64;
            let size = len / groups;
            if len % (groups * STRIPE_LEN) == 0 && gaps[count - 1].length >= size {
                for g in &gaps[..count] {
                    out.push(Stripe {
                        dev: g.member,
                        offset: g.start,
                    })?;
                    if dup {
                        out.push(Stripe {
                            dev: g.member,
                            offset: g.second.unwrap_or(g.start + size),
                        })?;
                    }
                }
                return Ok(out);
            }
            if step == 0 {
                break;
            }
            count -= step;
        }
        Err(-28)
    }

    // When a fresh stripe set cannot fit, an old stripe can remain in place
    // only if every byte still maps to the same logical address. Trimming the
    // old group's free ends releases physical space even on a full member.
    fn retain_layout(
        &self,
        c: Chunk,
        target: Chunk,
        span: &BalanceSpan,
    ) -> Result<(u64, u64, List<Stripe>)> {
        let BalanceSpan {
            lower,
            first,
            end,
            upper,
            reserve,
        } = *span;
        let capacity = upper - lower;
        // A partially retained parity row would couple uncommitted writes to
        // old-generation data. Always place its replacement on fresh stripes.
        if c.parity() != 0 || target.parity() != 0 || self.old.displaced(c) {
            return Err(-28);
        }
        let profile = target.profile();
        let groups = c.groups();
        if groups != 1 && c.flags != target.flags {
            return Err(-28);
        }
        let cycle = groups * STRIPE_LEN;
        let first = first / cycle * cycle;
        let needed = (end - first)
            .max(1)
            .checked_next_multiple_of(cycle)
            .ok_or(EIO)?;
        let old = c.stripes(self.old);
        let single_group = groups == 1 && !matches!(profile, 8 | 64);
        let single_gaps = self.gaps(0)?;
        for len in [
            (needed.saturating_add(reserve).min(capacity) / cycle) * cycle,
            needed,
        ] {
            if len > capacity {
                continue;
            }
            let start = first.min(upper - len);
            let shift = start / groups;
            let mut out = List::new();
            if single_group {
                for s in old.iter().filter(|s| self.old.members[s.dev].present()) {
                    if out.len() == target.copies {
                        break;
                    }
                    if profile == 32 {
                        if out.first().is_some_and(|i: &Stripe| i.dev != s.dev) {
                            continue;
                        }
                    } else if out.iter().any(|i: &Stripe| i.dev == s.dev) {
                        continue;
                    }
                    out.push(Stripe {
                        dev: s.dev,
                        offset: s.offset + shift,
                    })?;
                }
                for gap in &single_gaps[..] {
                    if out.len() == target.copies {
                        break;
                    }
                    if gap.length < len {
                        continue;
                    }
                    if profile == 32 {
                        if out.first().is_none_or(|i| i.dev != gap.member) {
                            continue;
                        }
                    } else if out.iter().any(|s| s.dev == gap.member) {
                        continue;
                    }
                    out.push(Stripe {
                        dev: gap.member,
                        offset: gap.start,
                    })?;
                }
                if out.len() != target.copies {
                    continue;
                }
            } else if c.flags == target.flags
                && old.iter().all(|s| self.old.members[s.dev].present())
            {
                for s in old {
                    out.push(Stripe {
                        dev: s.dev,
                        offset: s.offset + shift,
                    })?;
                }
            } else {
                continue;
            }
            if c.flags != target.flags || len < c.len {
                return Ok((c.start + start, len, out));
            }
        }
        Err(-28)
    }

    fn balance_layout(
        &self,
        c: Chunk,
        target: Chunk,
        span: &BalanceSpan,
    ) -> Result<(u64, u64, List<Stripe>)> {
        let profile = target.profile();
        let copies = target.copies;
        let gaps = self.gaps(profile)?;
        let max_stripes = (self.old.node - HEADER - ITEM - 48) / 32;
        let max = match profile {
            8 | 128 => gaps.len().min(max_stripes),
            256 => gaps.len().min(max_stripes).min(257),
            64 => gaps.len().min(max_stripes) & !1,
            32 => 1,
            _ => copies,
        };
        let min = balance::min_devices(profile, copies);

        for count in (min..=max).rev() {
            if count > gaps.len() || (profile == 64 && count % 2 != 0) {
                continue;
            }
            let groups = if profile == 32 {
                1
            } else {
                (count - target.parity()) / copies
            } as u64;
            let cycle = groups * STRIPE_LEN;
            let capacity = ((span.upper - span.lower) / cycle) * cycle;
            let first = span.first / STRIPE_LEN * STRIPE_LEN;
            let required = (span.end - first)
                .max(1)
                .checked_next_multiple_of(cycle)
                .ok_or(EIO)?;
            let available = (gaps[count - 1].length / STRIPE_LEN) * cycle;
            let length = required
                .saturating_add(span.reserve)
                .min(capacity)
                .min(available)
                / cycle
                * cycle;
            if length < required {
                continue;
            }
            let start = first.min(span.upper - length);
            let size = length / groups;
            let mut stripes = List::new();
            for g in &gaps[..count] {
                stripes.push(Stripe {
                    dev: g.member,
                    offset: g.start,
                })?;
                if profile == 32 {
                    stripes.push(Stripe {
                        dev: g.member,
                        offset: g.second.unwrap_or(g.start + size),
                    })?;
                }
            }
            return Ok((c.start + start, length, stripes));
        }
        self.retain_layout(c, target, span)
    }

    fn record(
        &mut self,
        logical: u64,
        len: u64,
        c: Chunk,
        stripes: &[Stripe],
        header: &[u8],
        group: &[u8],
    ) -> Result<()> {
        let size = len / ((stripes.len() - c.parity()) / c.copies) as u64;
        let mut item = Bytes::zeros(48 + 32 * stripes.len())?;
        item[..48].copy_from_slice(&header[..48]);
        put64(&mut item, 0, len);
        put16(&mut item, 44, stripes.len() as u16);
        for (wire, stripe) in item[48..].chunks_exact_mut(32).zip(stripes) {
            let d = &self.old.members[stripe.dev];
            d.record_stripe(
                wire,
                self.dev,
                &self.old.chunk_uuid,
                logical,
                stripe.offset,
                size,
            )?;
        }
        self.chunks.add(Key(256, 228, logical), item)?;
        self.groups
            .add(Key(logical, 192, len), Bytes::from_slice(group)?)
    }

    fn detach(&mut self, c: Chunk) -> Result<(Bytes, Bytes)> {
        let header = self.chunks.take(Key(256, 228, c.start))?;
        let group = self.groups.take(Key(c.start, 192, c.len))?;
        if header.len() < 80 || group.len() < 24 || u64at(&group, 16) != c.flags {
            return Err(EIO);
        }
        for stripe in c.stripes(self.old) {
            let id = self.old.members[stripe.dev].id();
            let extent = self.dev.take(Key(id, 204, stripe.offset))?;
            if extent.len() != 48
                || u64at(&extent, 16) != c.start
                || u64at(&extent, 24) != c.physical_len()
            {
                return Err(EIO);
            }
            self.pinned.push(PhysicalRange {
                id,
                start: stripe.offset,
                end: stripe.offset + c.physical_len(),
            })?;
        }
        Ok((header, group))
    }

    fn relocate(&mut self, c: Chunk, v: &Volume, packing: Packing) -> Result<()> {
        let (header, group) = self.detach(c)?;
        if packing == Packing::KeepGroups {
            // If one group cannot fit, replan the whole evacuation. Keeping a
            // mostly empty system group can otherwise consume the only space
            // available for ordinary metadata reservations on the survivors.
            let stripes = self.layout(c, c.start, c.len)?;
            return self.record(c.start, c.len, c, &stripes, &header, &group);
        }
        // A sparsely occupied block group can exceed the largest remaining
        // physical hole. Split at unused stripe boundaries, never in an extent.
        let mut spans = List::<(u64, u64)>::new();
        for &(start, stop) in occupied_ranges(v, c)?.iter() {
            let start = c.start + ((start - c.start) & !(STRIPE_LEN - 1));
            let stop = c.start
                + (stop - c.start)
                    .checked_next_multiple_of(STRIPE_LEN)
                    .ok_or(EIO)?;
            if let Some(last) = spans.last_mut() {
                if start < last.1 {
                    last.1 = last.1.max(stop);
                    continue;
                }
            }
            spans.push((start, stop))?;
        }
        // Keep an allocation template for an empty data/metadata/system class.
        if spans.is_empty() {
            spans.push((c.start, c.start + STRIPE_LEN))?;
        }
        let mut first = 0;
        let mut floor = c.start;
        while first < spans.len() {
            let start = spans[first].0;
            let mut end = first + 1;
            while end < spans.len() && (c.flags & 2 != 0 || spans[end].0 == spans[end - 1].1) {
                end += 1;
            }
            loop {
                let len = spans[end - 1].1 - start;
                // Leave space for a subsequent file write and COW transaction.
                // A Linux mount reserves metadata independently of its data
                // reservations and may allocate all remaining physical space.
                if packing == Packing::CompactWithHeadroom {
                    let headroom = match c.flags & 7 {
                        1 => 1 << 20,
                        2 => 64 * self.old.node as u64,
                        _ => 128 * self.old.node as u64,
                    };
                    let boundary = spans.get(end).map_or(c.start + c.len, |span| span.0);
                    let tail = headroom.min(boundary - (start + len));
                    let front = (headroom - tail).min(start - floor);
                    if tail + front != 0 {
                        let padded = len + front + tail;
                        match self.layout(c, start - front, padded) {
                            Ok(stripes) => {
                                self.record(start - front, padded, c, &stripes, &header, &group)?;
                                floor = start + len + tail;
                                break;
                            }
                            Err(-28) => (),
                            Err(e) => return Err(e),
                        }
                    }
                }
                match self.layout(c, start, len) {
                    Ok(stripes) => {
                        self.record(start, len, c, &stripes, &header, &group)?;
                        floor = start + len;
                        break;
                    }
                    Err(-28) if end > first + 1 => end = first + (end - first).div_ceil(2),
                    Err(e) => return Err(e),
                }
            }
            first = end;
        }
        Ok(())
    }
}

pub(super) fn extent_unit(d: &Disk, i: &format::Entry, len: u64) -> Result<(bool, usize)> {
    if i.data.len() < 24 {
        return Err(EIO);
    }
    let meta = u64at(&i.data, 16) & 2 != 0;
    let size = if meta { d.node } else { d.sector };
    if len == 0 || len % size as u64 != 0 || (meta && len != size as u64) {
        return Err(EIO);
    }
    Ok((meta, size))
}

pub(super) enum ExtentCheck<'a> {
    Tree(u64),
    Data(&'a [u8]),
    NoSum,
}

impl<'a> ExtentCheck<'a> {
    pub(super) fn new(v: &'a Volume, addr: u64, generation: Option<u64>) -> Result<Self> {
        if let Some(gen) = generation {
            return Ok(Self::Tree(gen));
        }
        Ok(
            match file::sector_sum(&v.t.cs, addr, v.d.sector as u64, v.d.csum.size())? {
                Some(sum) => Self::Data(sum),
                None => Self::NoSum,
            },
        )
    }

    pub(super) fn valid_sum(&self, d: &Disk, bytes: &[u8]) -> bool {
        match self {
            Self::Tree(_) => d.csum.matches(&bytes[32..], &bytes[..32]),
            Self::Data(sum) => d.csum.matches(bytes, sum),
            Self::NoSum => true,
        }
    }

    pub(super) fn valid_header(&self, d: &Disk, addr: u64, bytes: &[u8]) -> bool {
        match self {
            Self::Tree(gen) => {
                u64at(bytes, 80) == *gen
                    && u64at(bytes, 48) == addr
                    && &bytes[32..48] == device::metadata_uuid(&d.sb)
            }
            _ => true,
        }
    }
}

fn copy_allocated(v: &Volume, dst: &mut Disk, old: Chunk, state: &AtomicU32) -> Result<()> {
    let d = &v.d;
    let mut buf = Bytes::zeros(d.node)?;
    let mut replica = Bytes::zeros(d.node)?;
    dst.discard_stripes(old.start, old.len)?;
    let end = old.start + old.len;
    let mut stripe_end = old.start;
    let mut mapped = false;
    v.walk_allocations(old, old.start, end, |section| {
        check_cancel(state)?;
        let addr = section.logical;
        let len = section.len;
        let new = *dst.mapping(addr, len)?;
        if section.unit.level.is_none() {
            if addr >= stripe_end {
                (mapped, stripe_end) = d.mapped_span(old, addr, section.extent_end);
                if mapped && new.uses_stripe_tree(dst) {
                    dst.record_stripes(addr, stripe_end - addr)?;
                }
            }
            // A preallocated extent can have no physical stripe yet.
            if !mapped {
                return Ok(());
            }
        }
        let data = &mut buf[..section.unit.size];
        section.unit.read(d, data, None)?;
        let data = &data[section.offset..section.offset + len];
        if new.parity() != 0 {
            // These are the new physical stripes, including for identity
            // ranges in a remapped source group.
            return new.write_parity(dst, addr, data);
        }
        for copy in 0..new.copies {
            let mut pos = 0;
            while pos < len {
                let at = addr + pos as u64;
                let (dev, offset, avail) = new.location(dst, at, copy);
                let n = avail.min(len - pos);
                let retained = (0..old.copies).any(|j| {
                    let Ok((src, start, contiguous)) = old.mapped_location(d, at, j) else {
                        return false;
                    };
                    d.members[src].id() == dst.members[dev].id()
                        && start == offset
                        && contiguous >= n
                });
                let io = dst.members[dev].io;
                let bytes = &data[pos..pos + n];
                // Old-generation stripes can only be overwritten with the
                // same verified content, to repair a bad retained copy.
                let repair = if retained && section.unit.verified() {
                    io.read(offset, &mut replica[..n])?;
                    &replica[..n] != bytes
                } else {
                    false
                };
                if !retained || repair {
                    io.write(offset, bytes)?;
                }
                pos += n;
            }
        }
        Ok(())
    })
}

fn account_stripes(dst: &mut Disk, chunks: &mut Tree, dev: &Tree) -> Result<()> {
    for m in dst.members.iter_mut() {
        let mut used = 0u64;
        for i in dev
            .items
            .iter()
            .filter(|i| i.key.0 == m.id() && i.key.1 == 204)
        {
            if i.data.len() != 48 {
                return Err(EIO);
            }
            used = used
                .checked_add(u64at(&i.data, 24))
                .filter(|&n| n <= m.size())
                .ok_or(EIO)?;
        }
        put64(&mut m.item, 16, used);
        chunks
            .edit(Key(1, 216, m.id()), 98)?
            .copy_from_slice(&m.item);
    }
    Ok(())
}

impl Transaction {
    pub(super) fn detach_zoned_group(&mut self, v: &Volume, c: Chunk) -> Result<()> {
        self.load_device_trees()?;
        let (chunks, dev) = self.devices.as_mut().ok_or(EIO)?;
        Evacuation {
            old: &v.d,
            remove: usize::MAX,
            dev,
            chunks,
            groups: self.trees.groups.as_mut().unwrap_or(&mut self.trees.ext),
            pinned: &mut self.pinned_devices,
        }.detach(c)?;
        account_stripes(&mut self.disk, chunks, dev)?;
        self.disk.rebuild_chunk_map(chunks)
    }

    pub(super) fn balance_group(
        &mut self,
        v: &Volume,
        c: Chunk,
        profile: u64,
        state: &AtomicU32,
    ) -> Result<()> {
        self.load_device_trees()?;
        let (chunks, dev) = self.devices.as_mut().ok_or(EIO)?;
        let mut plan = Evacuation {
            old: &v.d,
            remove: usize::MAX,
            dev,
            chunks,
            groups: self.trees.groups.as_mut().unwrap_or(&mut self.trees.ext),
            pinned: &mut self.pinned_devices,
        };
        let (mut header, mut group) = plan.detach(c)?;
        let kind = c.flags & 7;
        let copies = balance::copies(profile)?;
        let mut target = c;
        target.flags = (c.flags & (7 | remap::REMAPPED | remap::METADATA)) | profile;
        target.copies = copies;
        put64(&mut header, 24, target.flags);
        put16(&mut header, 46, if profile == 64 { 2 } else { 1 });
        put64(&mut group, 16, target.flags);

        // Split sparse data at long unallocated intervals. No extent changes
        // logical address and a file extent never straddles a replacement chunk.
        let reserve = match (c.flags & remap::REMAPPED != 0, kind) {
            (true, _) => 0,
            (_, 1) => 4 << 20,
            (_, 2) => 2 << 20,
            _ => 8 << 20,
        };
        let cycle = c.groups() * STRIPE_LEN;
        let mut spans = List::<BalanceSpan>::new();
        for &(start, end) in occupied_ranges(v, c)?.iter() {
            let offset = start - c.start;
            let end = end - c.start;
            let mut lower = 0;
            if let Some(last) = spans.last_mut() {
                let boundary = offset / cycle * cycle;
                if kind != 1 || boundary.saturating_sub(last.end) <= 2 * reserve {
                    last.end = end.max(last.end);
                    continue;
                }
                last.upper = boundary;
                lower = boundary;
            }
            spans.push(BalanceSpan {
                lower,
                first: offset,
                end,
                upper: c.len,
                reserve,
            })?;
        }
        if spans.is_empty()
            && !v
                .d
                .chunks
                .iter()
                .any(|x| x.start != c.start && x.flags == target.flags)
        {
            spans.push(BalanceSpan {
                lower: 0,
                first: 0,
                end: 0,
                upper: c.len,
                reserve,
            })?;
        }
        for span in &spans[..] {
            let (start, len, stripes) = plan.balance_layout(c, target, span)?;
            plan.record(start, len, target, &stripes, &header, &group)?;
        }
        let dst = &mut self.disk;
        balance::enable_profile(dst, profile);
        account_stripes(dst, chunks, dev)?;
        dst.rebuild_chunk_map(chunks)?;
        copy_allocated(v, dst, c, state)
    }

    fn evacuate(
        &mut self,
        v: &Volume,
        index: usize,
        packing: Packing,
        state: &AtomicU32,
    ) -> Result<()> {
        check_cancel(state)?;
        self.load_device_trees()?;
        let (chunks, dev) = self.devices.as_mut().ok_or(EIO)?;
        let d = &v.d;
        let removed = d.members[index];
        let affected = |c: &&Chunk| relocatable(v, **c) && c.stripes(d).iter().any(|s| s.dev == index);
        {
            let mut plan = Evacuation {
                old: d,
                remove: index,
                chunks,
                dev,
                pinned: &mut self.pinned_devices,
                groups: self.trees.groups.as_mut().unwrap_or(&mut self.trees.ext),
            };
            for &c in d.chunks.iter().filter(affected) {
                check_cancel(state)?;
                plan.relocate(c, v, packing)?;
            }
        }
        if dev
            .items
            .iter()
            .any(|i| i.key.0 == removed.id() && i.key.1 == 204)
        {
            return Err(EIO);
        }
        let stats = Key(0, 249, removed.id());
        if dev.pos(stats).is_ok() {
            dev.take(stats)?;
        }
        chunks.take(Key(1, 216, removed.id()))?;
        let dst = &mut self.disk;
        dst.members.remove(index);
        if let Some(s) = &mut dst.rst {
            // Removing a member shifts the indices in the physical lookup.
            s.dirty = true;
        }
        dst.refresh_missing();
        account_stripes(dst, chunks, dev)?;
        dst.capacity = dst.capacity.checked_sub(removed.size()).ok_or(EIO)?;
        put64(&mut dst.sb, 112, dst.capacity);
        put64(&mut dst.sb, 136, dst.members.len() as u64);
        dst.rebuild_chunk_map(chunks)?;
        for &c in d.chunks.iter().filter(affected) {
            copy_allocated(v, dst, c, state)?;
        }
        Ok(())
    }
}

#[no_mangle]
pub extern "C" fn a20_btrfs_remove_device(
    v: &mut Volume,
    id: u64,
    bc: *mut c_void,
    removed: &mut usize,
    state: &AtomicU32,
) -> i32 {
    *removed = usize::MAX;
    if v.readonly {
        return -30;
    }
    if v.d.zone_size != 0 {
        return UNSUPPORTED;
    }
    if v.pending_replace.is_some() {
        return -16;
    }
    if v.failed {
        return EIO;
    }
    let Some(index) =
        v.d.members
            .iter()
            .position(|m| if id != 0 { m.id() == id } else { m.io.bc == bc })
    else {
        return if id == 0 && bc.is_null() { 6 } else { -2 };
    };
    let count =
        v.d.members
            .iter()
            .enumerate()
            .filter(|(i, m)| *i != index && m.present())
            .count();
    if count == 0 {
        return 7;
    } // BTRFS_ERROR_DEV_ONLY_WRITABLE
    for &c in v.d.chunks.iter().filter(|&&c| relocatable(v, c)) {
        let (min, error) = match c.profile() {
            16 => (2, 1),
            64 => (2, 2),
            128 => (2, 3),
            256 => (3, 4),
            512 => (3, 9),
            1024 => (4, 10),
            _ => continue,
        };
        if count < min {
            return error;
        }
    }
    result((|| {
        let member = v.d.members[index];
        let zero = Bytes::zeros(4096)?;
        for packing in [
            Packing::KeepGroups,
            Packing::CompactWithHeadroom,
            Packing::FitLiveExtents,
        ] {
            let attempt = (|| {
                let mut tx = Transaction::begin_with_fs(v, false)?;
                tx.evacuate(v, index, packing, state)?;
                state
                    .compare_exchange(EVACUATING, PUBLISHING, Ordering::AcqRel, Ordering::Acquire)
                    .map_err(|_| -125)?;
                let rc = tx.commit(v);
                if rc == Err(-28) && !v.failed {
                    state.store(EVACUATING, Ordering::Release);
                }
                rc
            })();
            match attempt {
                Ok(()) => break,
                Err(-28) if packing != Packing::FitLiveExtents && !v.failed => continue,
                Err(e) => return Err(e),
            }
        }
        *removed = index;
        if !member.present() {
            return Ok(());
        }
        // Only erase the departing labels after all survivor supers are durable.
        // On a cleanup I/O error the removal itself has already committed.
        for off in MIRRORS
            .into_iter()
            .rev()
            .filter(|&off| off + 4096 <= member.size())
        {
            member.io.write(off, &zero)?;
        }
        member.io.flush()
    })())
}
