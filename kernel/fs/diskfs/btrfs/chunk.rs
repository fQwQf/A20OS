//! Choose stripes on members with available physical space and publish the
//! chunk tree, device extents and block group in the consuming transaction.
use super::*;

#[derive(Clone, Copy)]
pub(super) struct PhysicalRange {
    pub id: u64,
    pub start: u64,
    pub end: u64,
}

pub(super) struct Gap {
    pub member: usize,
    pub start: u64,
    pub second: Option<u64>,
    pub length: u64,
}

pub(super) fn largest_gap(
    member: usize,
    d: &Device,
    dev_tree: &Tree,
    stripes: u64,
    pinned: &[PhysicalRange],
) -> Result<Gap> {
    largest_aligned_gap(member, d, dev_tree, stripes, pinned, 0)
}

fn largest_aligned_gap(
    member: usize,
    d: &Device,
    dev_tree: &Tree,
    stripes: u64,
    pinned: &[PhysicalRange],
    zone_size: u64,
) -> Result<Gap> {
    let align = zone_size.max(STRIPE_LEN);
    let limit = d.size();
    let mut taken = List::new();
    for i in dev_tree
        .items
        .iter()
        .filter(|i| i.key.0 == d.id() && i.key.1 == 204)
    {
        if i.data.len() != 48 {
            return Err(EIO);
        }
        let end = i.key.2.checked_add(u64at(&i.data, 24)).ok_or(EIO)?;
        if end > limit {
            return Err(EIO);
        }
        taken.push((i.key.2, end))?;
    }
    for r in pinned.iter().filter(|r| r.id == d.id()) {
        taken.push((r.start, r.end))?;
    }
    for m in MIRRORS {
        if m < limit {
            taken.push((m, m + STRIPE_LEN))?;
        }
    }
    if zone_size != 0 {
        for start in zoned::SUPER_LOGS {
            if start < limit {
                taken.push((start, start + 2 * zone_size))?;
            }
        }
    }
    taken.push((limit, limit))?;
    taken.sort_unstable();
    let mut first = (1u64 << 20).next_multiple_of(align);
    let mut best = Gap {
        member,
        start: 0,
        second: None,
        length: 0,
    };
    let mut runner = (0, 0);
    for &(start, end) in taken.iter() {
        let length = start.saturating_sub(first) & !(align - 1);
        if length > best.length {
            runner = (best.start, best.length);
            best.start = first;
            best.length = length;
        } else if length > runner.1 {
            runner = (first, length);
        }
        first = first.max(end.checked_next_multiple_of(align).ok_or(EIO)?);
    }
    if stripes == 2 {
        let adjacent = (best.length / 2) & !(align - 1);
        if runner.1 > adjacent {
            best.second = Some(runner.0);
            best.length = runner.1;
        } else {
            best.length = adjacent;
        }
    }
    Ok(best)
}

impl Device {
    // CHUNK_ITEM stripe and the matching DEV_EXTENT must describe exactly
    // the same physical range for Linux to assemble the logical block group.
    pub(super) fn record_stripe(
        &self,
        wire: &mut [u8],
        dev_tree: &mut Tree,
        chunk_uuid: &[u8; 16],
        logical: u64,
        offset: u64,
        size: u64,
    ) -> Result<()> {
        put64(wire, 0, self.id());
        put64(wire, 8, offset);
        wire[16..32].copy_from_slice(&self.item[66..82]);
        let mut extent = Bytes::zeros(48)?;
        put64(&mut extent, 0, 3);
        put64(&mut extent, 8, 256);
        put64(&mut extent, 16, logical);
        put64(&mut extent, 24, size);
        extent[32..48].copy_from_slice(chunk_uuid);
        dev_tree.add(Key(self.id(), 204, offset), extent)
    }
}

impl Transaction {
    pub fn reserve_data(&mut self, len: u64) -> Result<u64> {
        match self.alloc.reserve(&self.disk, len, 1) {
            Err(-28) => self.grow_chunk(1, len)?,
            other => return other,
        }
        self.alloc.reserve(&self.disk, len, 1)
    }
    pub(super) fn load_device_trees(&mut self) -> Result<()> {
        let d = &mut self.disk;
        if self.devices.is_none() {
            let block = Block {
                addr: u64at(&d.sb, 88),
                level: d.sb[199],
            };
            let chunks = d.load_tree(3, block, u64at(&d.sb, 164))?;
            let dev = load_root(d, &self.trees.root, 4)?;
            self.devices = Some((chunks, dev));
        }
        Ok(())
    }

    fn add_member(&mut self, io: Member, uuid: &[u8; 16]) -> Result<()> {
        let d = &self.disk;
        if d.zone_size != 0 {
            return Err(UNSUPPORTED);
        }
        let size = io.capacity & !(d.sector as u64 - 1);
        if size < (1 << 20) + STRIPE_LEN || io.bc.is_null() || *uuid == [0; 16] {
            return Err(-22);
        }
        let id = d
            .members
            .iter()
            .map(Device::id)
            .max()
            .ok_or(EIO)?
            .checked_add(1)
            .ok_or(-75)?;
        let uuid = io.check_target(Some((d, id)))?.unwrap_or(*uuid);
        if uuid == [0; 16]
            || d.members
                .iter()
                .any(|m| m.io.bc == io.bc || m.item[66..82] == uuid[..])
        {
            return Err(-17);
        }
        let total = d.capacity.checked_add(size).ok_or(-75)?;
        let mut item = [0; 98];
        put64(&mut item, 0, id);
        put64(&mut item, 8, size);
        for offset in [24, 28, 32] {
            put32(&mut item, offset, d.sector as u32);
        }
        item[66..82].copy_from_slice(&uuid);
        item[82..98].copy_from_slice(device::metadata_uuid(&d.sb));
        self.load_device_trees()?;
        let (chunks, _) = self.devices.as_mut().ok_or(EIO)?;
        chunks.add(Key(1, 216, id), Bytes::from_slice(&item)?)?;
        let d = &mut self.disk;
        d.members.push(Device {
            io,
            zone_size: 0,
            item,
            super_gen: u64at(&d.sb, 72),
        })?;
        d.capacity = total;
        put64(&mut d.sb, 112, total);
        put64(&mut d.sb, 136, d.members.len() as u64);
        Ok(())
    }

    pub fn grow_chunk(&mut self, kind: u64, min_len: u64) -> Result<()> {
        self.grow_chunk_profile(kind, min_len, self.alloc.profile_for(kind))
    }

    pub(super) fn grow_chunk_profile(&mut self, kind: u64, min_len: u64, profile: Option<u64>) -> Result<()> {
        self.load_device_trees()?;
        let d = &mut self.disk;
        let (chunks, dev) = self.devices.as_mut().ok_or(EIO)?;
        let template = *d
            .chunks
            .iter()
            .rev()
            .find(|c| c.accepts(kind))
            .or_else(|| d.remap.as_ref().and_then(|_| d.chunks.last()))
            .ok_or(UNSUPPORTED)?;
        // Linux chooses the strongest existing profile the online devices can
        // allocate. If none fits, only the new block group falls back to SINGLE.
        let online = d.members.iter().filter(|m| m.present()).count();
        let online_bytes: u64 = d
            .members
            .iter()
            .filter(|m| m.present())
            .map(Device::size)
            .sum();
        let target = profile.or(balance::allocation_target(&self.trees.root, kind, online)?);
        let profile = target.unwrap_or_else(|| {
            [
                (1024, 4),
                (512, 3),
                (256, 3),
                (128, 2),
                (64, 2),
                (16, 2),
                (32, 1),
                (8, 1),
            ]
            .into_iter()
            .find(|&(profile, min)| {
                online >= min
                    && d.chunks
                        .iter()
                        .any(|c| c.flags & kind != 0 && c.profile() == profile)
            })
            .map_or(0, |(profile, _)| profile)
        });
        let kind_flags = if template.accepts(kind) {
            template.flags & (7 | remap::METADATA)
        } else {
            kind
        };
        let flags = kind_flags | profile;
        let copies = match profile {
            16 | 32 | 64 => 2,
            512 => 3,
            1024 => 4,
            _ => 1,
        };
        let stripes_per_device = if profile == 32 { 2 } else { 1 };
        let mut gaps = List::new();
        for (n, member) in d.members.iter().enumerate() {
            if !member.present() {
                continue;
            }
            let gap = largest_aligned_gap(
                n, member, dev, stripes_per_device, &self.pinned_devices, d.zone_size,
            )?;
            if gap.length != 0 {
                gaps.push(gap)?;
            }
        }
        gaps.sort_unstable_by(|a, b| b.length.cmp(&a.length).then(a.member.cmp(&b.member)));
        let mut devices = match profile {
            // Linux "single" and mirror profiles have a fixed stripe count.
            0 | 32 => 1,
            16 => 2,
            512 => 3,
            1024 => 4,
            8 | 128 => gaps.len(),
            256 => gaps.len().min(257),
            64 => gaps.len() & !1,
            _ => return Err(UNSUPPORTED),
        };
        let mut max_count = (d.node - HEADER - ITEM - 48) / 32;
        if kind == 2 {
            let used = u32at(&d.sb, 160) as usize;
            max_count = max_count.min(2048usize.saturating_sub(used + 65) / 32);
        }
        if matches!(profile, 8 | 64 | 128 | 256) {
            devices = devices.min(max_count);
            if profile == 64 {
                devices &= !1;
            }
        }
        if devices <= raid56::parity(profile)
            || devices > gaps.len()
            || devices * stripes_per_device as usize > max_count
        {
            return Err(-28);
        }
        // A nearly full member must not prevent allocation on the others.
        let (groups, size) = loop {
            let groups =
                devices as u64 * stripes_per_device / copies - raid56::parity(profile) as u64;
            let unit = groups * STRIPE_LEN;
            let needed = min_len.checked_next_multiple_of(unit).ok_or(-28)? / groups;
            let max = gaps[devices - 1].length;
            if d.zone_size != 0 && max >= d.zone_size && needed <= d.zone_size {
                break (groups, d.zone_size);
            }
            if d.zone_size == 0 && max >= needed {
                let cap = match kind {
                    2 => 8 << 20,
                    4 | remap::METADATA => 32 << 20,
                    _ => 64 << 20,
                };
                let target = (online_bytes / (8 * devices as u64 * stripes_per_device))
                    .clamp(1 << 20, cap)
                    & !(STRIPE_LEN - 1);
                break (groups, max.min(target.max(needed)));
            }
            let step = if profile == 64 { 2 } else { 1 };
            if !matches!(profile, 8 | 64 | 128 | 256) || devices <= step + raid56::parity(profile) {
                return Err(-28);
            }
            devices -= step;
        };
        let count = devices * stripes_per_device as usize;
        let logical = d
            .chunks
            .last()
            .and_then(|c| (c.start + c.len).checked_next_multiple_of(d.zone_size.max(STRIPE_LEN)))
            .ok_or(EIO)?;
        let len = size.checked_mul(groups).ok_or(-28)?;
        let key = Key(256, 228, logical);
        let mut item = Bytes::zeros(48 + 32 * count)?;
        item[..48].copy_from_slice(&chunks.require(Key(256, 228, template.start), 48)?[..48]);
        put64(&mut item, 0, len);
        put64(&mut item, 24, flags);
        put16(&mut item, 46, if profile == 64 { 2 } else { 1 });
        put16(&mut item, 44, count as u16);
        let mut slot = 0;
        for gap in &gaps[..devices] {
            let member = &mut d.members[gap.member];
            let id = member.id();
            for j in 0..stripes_per_device {
                let offset = if j == 0 {
                    gap.start
                } else {
                    gap.second.unwrap_or(gap.start + size)
                };
                let stripe = &mut item[48 + 32 * slot..][..32];
                member.record_stripe(stripe, dev, &d.chunk_uuid, logical, offset, size)?;
                slot += 1;
            }
            let di = chunks.edit(Key(1, 216, id), 98)?;
            let used = u64at(di, 16)
                .checked_add(size * stripes_per_device)
                .filter(|&n| n <= member.size())
                .ok_or(EIO)?;
            put64(di, 16, used);
            member.item.copy_from_slice(di);
        }
        balance::enable_profile(d, profile);
        d.chunk(key, &item)?;
        if d.zone_size != 0 {
            self.alloc.zone_window(d, *d.mapping(logical, 1)?, true)?;
        }
        if kind == 2 {
            let start = u32at(&d.sb, 160) as usize;
            let end = start
                .checked_add(17 + item.len())
                .filter(|&n| n <= 2048)
                .ok_or(-28)?;
            key.write(&mut d.sb[811 + start..]);
            d.sb[811 + start + 17..811 + end].copy_from_slice(&item);
            put32(&mut d.sb, 160, end as u32);
        }
        chunks.add(key, item)?;
        let groups = self.trees.groups.as_mut().unwrap_or(&mut self.trees.ext);
        let mut group =
            Bytes::from_slice(groups.require(Key(template.start, 192, template.len), 24)?)?;
        put64(&mut group, 0, 0);
        if extent_v2::enabled(&d.sb) {
            put64(&mut group, 8, extent_v2::new_group_id(d, &self.trees.root, logical)?);
        }
        put64(&mut group, 16, flags);
        if d.remap.is_some() {
            if group.len() != remap::GROUP_SIZE {
                return Err(EIO);
            }
            group[24..].fill(0);
        }
        groups.add(Key(logical, 192, len), group)
    }
}

#[no_mangle]
pub extern "C" fn a20_btrfs_add_device(
    v: &mut Volume,
    io: &Member,
    uuid: &[u8; 16],
    keep: &mut i32,
) -> i32 {
    *keep = 0;
    result((|| {
        let mut tx = Transaction::begin_with_fs(v, false)?;
        if v.pending_replace.is_some() { return Err(-16); }
        tx.add_member(*io, uuid)?;
        let result = tx.commit(v);
        *keep = i32::from(result.is_ok() || v.failed);
        result
    })())
}

#[cfg(test)]
#[test]
fn dup_stripes_in_separate_holes() {
    let mut member = Device {
        io: Member {
            bc: core::ptr::null_mut(),
            capacity: 8 << 20,
        },
        item: [0; 98],
        super_gen: 0,
        zone_size: 0,
    };
    put64(&mut member.item, 0, 1);
    put64(&mut member.item, 8, 8 << 20);
    let mut dev = Tree::new();
    let mut extent = Bytes::zeros(48).unwrap();
    put64(&mut extent, 24, 1 << 20);
    dev.add(Key(1, 204, 4 << 20), extent).unwrap();
    let gap = largest_gap(0, &member, &dev, 2, &[]).unwrap();
    assert_eq!(gap.length, 3 << 20);
    assert_eq!(gap.start, 1 << 20);
    assert_eq!(gap.second, Some(5 << 20));
}
