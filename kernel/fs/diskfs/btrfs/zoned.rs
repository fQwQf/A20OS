//! Superblock discovery for conventional members and zoned superblock logs.
use super::*;

pub(super) const FEATURE: u64 = 1 << 12;
pub(super) const SUPER_LOGS: [u64; 3] = [0, 512 << 30, 4096 << 30];
const SUPER_SIZE: u64 = 4096;
const CONVENTIONAL: u64 = 0;
const SEQUENTIAL: u64 = 1;
const UNAVAILABLE: u64 = 2;

#[repr(C)]
#[derive(Default)]
struct Zone {
    start: u64,
    length: u64,
    capacity: u64,
    write_pointer: u64,
    kind: u64,
}

#[cfg(not(any(test, btrfs_c_service, btrfs_rust_service)))]
extern "C" {
    fn a20_btrfs_report_zone(bc: *mut c_void, offset: u64, zone: &mut Zone) -> i32;
    fn a20_btrfs_zone_write(bc: *mut c_void, offset: u64, data: *const u8, length: usize) -> i32;
    fn a20_btrfs_zone_reset(bc: *mut c_void, offset: u64) -> i32;
}

impl Member {
    fn report_zone(&self, offset: u64) -> Result<Option<Zone>> {
        #[cfg(not(any(test, btrfs_c_service, btrfs_rust_service)))]
        {
            let mut zone = Zone::default();
            let rc = unsafe { a20_btrfs_report_zone(self.bc, offset, &mut zone) };
            match rc {
                0 => Ok(Some(zone)),
                UNSUPPORTED => Ok(None),
                other => Err(other),
            }
        }
        #[cfg(any(test, btrfs_c_service, btrfs_rust_service))]
        {
            let _ = offset;
            Ok(None)
        }
    }

    pub(super) fn is_zoned_device(&self) -> Result<bool> {
        self.report_zone(0).map(|zone| zone.is_some())
    }

    fn valid_super(bytes: &[u8], mirror: usize) -> Result<()> {
        if &bytes[64..72] != b"_BHRfS_M" || u64at(bytes, 48) != MIRRORS[mirror] {
            return Err(EIO);
        }
        let csum = Checksum::from_super(bytes)?;
        if !csum.matches(&bytes[32..], &bytes[..32]) {
            return Err(EIO);
        }
        Ok(())
    }

    pub(super) fn superblock(&self) -> Result<(Bytes, u64)> {
        let mut error = EIO;
        let mut sb = Bytes::zeros(SUPER_SIZE as usize)?;
        let Some(first) = self.report_zone(0)? else {
            for (mirror, off) in MIRRORS.into_iter().enumerate() {
                if off + SUPER_SIZE > self.capacity {
                    break;
                }
                if self.read(off, &mut sb).is_ok() {
                    match Self::valid_super(&sb, mirror) {
                        Ok(()) => return Ok((sb, 0)),
                        Err(rc) if rc != EIO => error = rc,
                        Err(_) => (),
                    }
                }
            }
            return Err(error);
        };

        let length = first.length;
        if first.start != 0 || !(4 << 20..=8 << 30).contains(&length) || !length.is_power_of_two() {
            return Err(EIO);
        }
        for mirror in 0..MIRRORS.len() {
            match self.zoned_super(mirror, length) {
                Ok(Some((bytes, _))) => return Ok((bytes, length)),
                Err(rc) => error = rc,
                Ok(None) => (),
            }
        }
        Err(error)
    }

    // Check the latest complete record in each live zone. A reset zone's
    // pre-reset bytes can still exist on the medium, beyond its write pointer.
    // If the tail sector was torn, search back for the last valid record.
    pub(super) fn zoned_super(&self, mirror: usize, length: u64) -> Result<Option<(Bytes, u64)>> {
        let start = SUPER_LOGS[mirror];
        if start + 2 * length > self.capacity {
            return Ok(None);
        }
        let mut best: Option<(Bytes, u64, bool)> = None;
        let mut written = false;
        let mut bytes = Bytes::zeros(SUPER_SIZE as usize)?;
        for at in [start, start + length] {
            let zone = self.report_zone(at)?.ok_or(EIO)?;
            if zone.start != at || zone.length != length || zone.capacity > length {
                return Err(EIO);
            }
            let mut end = match zone.kind {
                CONVENTIONAL if at == start => at + SUPER_SIZE,
                SEQUENTIAL
                    if zone.write_pointer >= at && zone.write_pointer <= at + zone.capacity =>
                {
                    zone.write_pointer & !(SUPER_SIZE - 1)
                }
                UNAVAILABLE => continue,
                _ => return Err(EIO),
            };
            let active = zone.write_pointer < zone.start + zone.capacity;
            written |= end >= at + SUPER_SIZE;
            while end >= at + SUPER_SIZE {
                end -= SUPER_SIZE;
                if self.read(end, &mut bytes).is_ok()
                    && Self::valid_super(&bytes, mirror).is_ok()
                    && u64at(&bytes, 188) & FEATURE != 0
                {
                    if best.as_ref().is_none_or(|(prev, _, prev_active)| {
                        // In a tie, use the partial zone. If both are full,
                        // follow Linux's choice of the second zone.
                        (u64at(&bytes, 72), active) >= (u64at(prev, 72), *prev_active)
                    }) {
                        best = Some((Bytes::from_slice(&bytes)?, end, active));
                    }
                    break;
                }
            }
            if zone.kind == CONVENTIONAL {
                break;
            }
        }
        if best.is_none() && written {
            return Err(EIO);
        }
        Ok(best.map(|(sb, off, _)| (sb, off)))
    }
}

impl Disk {
    pub(super) fn validate_zones(&mut self, root: &Tree) -> Result<()> {
        if u64at(&self.sb, 188) & FEATURE == 0 {
            return Ok(());
        }
        let dev = load_root(self, root, 4)?;
        let first = dev.items.iter().find(|i| i.key.1 == 204).ok_or(EIO)?;
        if first.data.len() != 48 {
            return Err(EIO);
        }
        let length = u64at(&first.data, 24);
        if !(4 << 20..=8 << 30).contains(&length) || !length.is_power_of_two() {
            return Err(EIO);
        }
        if self
            .members
            .iter()
            .any(|m| m.zone_size != 0 && m.zone_size != length)
        {
            return Err(EIO);
        }
        for c in self.chunks.iter() {
            if c.physical_len() != length
                || c.flags & 7 == 5
                || c.parity() != 0
                || (c.flags & 7 == 1 && c.flags & !7 != 0 && !c.uses_stripe_tree(self))
            {
                return Err(EIO);
            }
            for stripe in c.stripes(self) {
                let member = &self.members[stripe.dev];
                if stripe.offset % length != 0 {
                    return Err(EIO);
                }
                let record = dev.require(Key(member.id(), 204, stripe.offset), 48)?;
                if u64at(record, 0) != 3
                    || u64at(record, 8) != 256
                    || u64at(record, 16) != c.start
                    || u64at(record, 24) != length
                {
                    return Err(EIO);
                }
                if member.zone_size != 0
                    && SUPER_LOGS.iter().any(|&at| {
                        at + 2 * length <= member.size()
                            && stripe.offset >= at
                            && stripe.offset < at + 2 * length
                    })
                {
                    return Err(EIO);
                }
            }
        }
        self.zone_size = length;
        Ok(())
    }
}

pub(super) struct Write {
    pub addr: u64,
    pub bytes: Bytes,
}

#[derive(Clone, Copy)]
struct WritePart {
    dev: usize,
    zone: u64,
    off: u64,
    write: usize,
    pos: usize,
    len: usize,
    reset_allowed: bool,
}

impl Member {
    fn write_sequential(&self, off: u64, bytes: &[u8]) -> Result<()> {
        if off
            .checked_add(bytes.len() as u64)
            .is_none_or(|end| end > self.capacity)
        {
            return Err(EIO);
        }
        #[cfg(not(any(test, btrfs_c_service, btrfs_rust_service)))]
        {
            if unsafe { a20_btrfs_zone_write(self.bc, off, bytes.as_ptr(), bytes.len()) } != 0 {
                return Err(EIO);
            }
            Ok(())
        }
        #[cfg(any(test, btrfs_c_service, btrfs_rust_service))]
        Err(UNSUPPORTED)
    }

    pub(super) fn reset_zone(&self, start: u64) -> Result<()> {
        #[cfg(not(any(test, btrfs_c_service, btrfs_rust_service)))]
        {
            if unsafe { a20_btrfs_zone_reset(self.bc, start) } != 0 {
                return Err(EIO);
            }
            Ok(())
        }
        #[cfg(any(test, btrfs_c_service, btrfs_rust_service))]
        {
            let _ = start;
            Err(UNSUPPORTED)
        }
    }

    pub(super) fn write_zoned_super(&self, mirror: usize, size: u64, sb: &[u8]) -> Result<()> {
        let start = SUPER_LOGS[mirror];
        if start + 2 * size > self.capacity {
            return if mirror == 0 { Err(EIO) } else { Ok(()) };
        }
        let first = self.report_zone(start)?.ok_or(EIO)?;
        if first.kind == CONVENTIONAL {
            self.write(start, sb)?;
            return self.flush();
        }
        // Never reset the zone containing the last committed generation.
        let current = self.zoned_super(mirror, size)?;
        let active = current.map_or(start, |(_, location)| {
            start + (location - start) / size * size
        });
        let mut zone = self.report_zone(active)?.ok_or(EIO)?;
        if zone.write_pointer + SUPER_SIZE > zone.start + zone.capacity || zone.kind != SEQUENTIAL {
            let other = start + size - (active - start);
            zone = self.report_zone(other)?.ok_or(EIO)?;
            if zone.kind != SEQUENTIAL || zone.capacity < SUPER_SIZE {
                return Err(EIO);
            }
            if zone.write_pointer != zone.start {
                self.reset_zone(zone.start)?;
                zone.write_pointer = zone.start;
            }
        }
        if zone.write_pointer % SUPER_SIZE != 0 {
            return Err(EIO);
        }
        self.write_sequential(zone.write_pointer, sb)?;
        self.flush()
    }
}

impl Disk {
    pub(super) fn has_native_zones(&self) -> bool {
        self.members.iter().any(|m| m.zone_size != 0)
    }

    pub(super) fn reset_retired_zones(&self, stripes: &[Stripe]) -> Result<()> {
        for stripe in stripes {
            let member = &self.members[stripe.dev];
            if member.zone_size == 0 {
                continue;
            }
            if self.chunks.iter().any(|c| c.stripes(self).contains(stripe)) {
                return Err(EIO);
            }
            let zone = member.io.report_zone(stripe.offset)?.ok_or(EIO)?;
            if zone.start != stripe.offset || zone.length != self.zone_size {
                return Err(EIO);
            }
            if zone.kind == SEQUENTIAL && zone.write_pointer != zone.start {
                member.io.reset_zone(zone.start)?;
                member.io.flush()?;
            }
        }
        Ok(())
    }

    // Convert each physical write pointer/capacity back into the logical
    // lane served by that stripe. The highest written lane constrains the
    // start, and the first unwriteable lane constrains the end.
    pub(super) fn write_window(&self, c: Chunk, reusable: bool) -> Result<(u64, u64)> {
        let mut first = c.start;
        let mut end = c.start + c.len;
        for (index, stripe) in c.stripes(self).iter().enumerate() {
            let member = &self.members[stripe.dev];
            if member.zone_size == 0 {
                continue;
            }
            let zone = member.io.report_zone(stripe.offset)?.ok_or(EIO)?;
            if zone.start != stripe.offset
                || zone.length != self.zone_size
                || zone.capacity > zone.length
            {
                return Err(EIO);
            }
            if zone.kind == CONVENTIONAL {
                continue;
            }
            if zone.kind != SEQUENTIAL
                || zone.write_pointer < zone.start
                || zone.write_pointer > zone.start + zone.capacity
            {
                return Ok((c.start, c.start));
            }

            let capacity = zone.capacity / self.sector as u64 * self.sector as u64;
            if capacity < c.physical_len() {
                end = end.min(c.reverse_stripe(index, capacity) + capacity % STRIPE_LEN);
            }
            if !reusable && zone.write_pointer != zone.start {
                let last = zone.write_pointer - zone.start - 1;
                let next = c.reverse_stripe(index, last) + last % STRIPE_LEN + 1;
                first = first.max(
                    next.checked_next_multiple_of(self.sector as u64)
                        .ok_or(EIO)?,
                );
            }
        }
        Ok((first, end))
    }

    pub(super) fn flush_zoned(&mut self, reusable: &[u64]) -> Result<()> {
        let writes = self.zone_writes.take().ok_or(EIO)?.into_inner();
        self.write_zoned(&writes, reusable)
    }

    pub(super) fn write_zoned(&self, writes: &[Write], reusable: &[u64]) -> Result<()> {
        let mut parts = List::new();
        for (write, w) in writes.iter().enumerate() {
            let c = *self.mapping(w.addr, w.bytes.len())?;
            let reset_allowed = reusable.contains(&c.start);
            let mut pos = 0;
            while pos < w.bytes.len() {
                let logical = w.addr + pos as u64;
                let n = c
                    .mapped_location(self, logical, 0)?
                    .2
                    .min(w.bytes.len() - pos);
                for i in 0..c.copies {
                    let (dev, off, available) = c.mapped_location(self, logical, i)?;
                    if n > available || !self.members[dev].present() {
                        return Err(EIO);
                    }
                    parts.push(WritePart {
                        dev,
                        zone: off & !(self.zone_size - 1),
                        off,
                        write,
                        pos,
                        len: n,
                        reset_allowed,
                    })?;
                }
                pos += n;
            }
        }
        parts.sort_unstable_by_key(|p| (p.dev, p.off));
        if parts.windows(2).any(|pair| {
            pair[0].dev == pair[1].dev && pair[0].off + pair[0].len as u64 > pair[1].off
        }) {
            return Err(EIO);
        }

        let mut pos = 0;
        let zero = Bytes::zeros(STRIPE_LEN as usize)?;
        while pos < parts.len() {
            let p = parts[pos];
            let stop = pos + parts[pos..].partition_point(|q| q.dev == p.dev && q.zone == p.zone);
            let (group, member) = (&parts[pos..stop], &self.members[p.dev]);
            let io = &member.io;
            let last = &group[group.len() - 1];
            let device_zone = if member.zone_size == 0 {
                None
            } else {
                Some(io.report_zone(p.zone)?.ok_or(EIO)?)
            };
            if let Some(z) = device_zone.filter(|z| z.kind != CONVENTIONAL) {
                if z.start != p.zone
                    || z.kind != SEQUENTIAL
                    || last.off + last.len as u64 > z.start + z.capacity
                {
                    return Err(EIO);
                }
                let mut wp = z.write_pointer;
                if p.off < wp {
                    if !p.reset_allowed {
                        return Err(EIO);
                    }
                    io.reset_zone(z.start)?;
                    wp = z.start;
                }
                for part in group {
                    while wp < part.off {
                        let n = (part.off - wp).min(zero.len() as u64) as usize;
                        io.write_sequential(wp, &zero[..n])?;
                        wp += n as u64;
                    }
                    io.write_sequential(
                        part.off,
                        &writes[part.write].bytes[part.pos..part.pos + part.len],
                    )?;
                    wp = part.off + part.len as u64;
                }
            } else {
                for part in group {
                    io.write(
                        part.off,
                        &writes[part.write].bytes[part.pos..part.pos + part.len],
                    )?;
                }
            }
            pos = stop;
        }
        Ok(())
    }
}
