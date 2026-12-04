//! Per-device physical scrub. Each step holds the volume lock for one stripe,
//! so all checksum lookups and repairs refer to the same committed allocation.
use super::*;
use allocation::Section;

#[repr(C)]
#[derive(Default, Clone, Copy, Debug)]
pub struct Progress {
    pub data_extents: u64,
    pub tree_extents: u64,
    pub data_bytes: u64,
    pub tree_bytes: u64,
    pub read_errors: u64,
    pub csum_errors: u64,
    pub verify_errors: u64,
    pub no_csum: u64,
    pub csum_discards: u64,
    pub super_errors: u64,
    pub malloc_errors: u64,
    pub uncorrectable: u64,
    pub corrected: u64,
    pub last_physical: u64,
    pub unverified: u64,
}

fn read_copy(d: &Disk, c: Chunk, copy: usize, addr: u64, bytes: &mut [u8]) -> Result<()> {
    let (target, addr) = d.translated_location(addr, bytes.len())?;
    if target.start != c.start {
        return Err(EIO);
    }
    let mut pos = 0;
    while pos < bytes.len() {
        let (dev, off, avail) = c.mapped_location(d, addr + pos as u64, copy)?;
        let n = avail.min(bytes.len() - pos);
        d.read_member(dev, off, &mut bytes[pos..pos + n])?;
        pos += n;
    }
    Ok(())
}

struct StripeRange {
    chunk: Chunk,
    copy: usize,
    logical: u64,
    physical: u64,
}

struct Scan<'a> {
    v: &'a Volume,
    dev: usize,
    repair: bool,
    failed_write: &'a mut bool,
    stats: &'a mut Progress,
}

impl<'a> Scan<'a> {
    fn fix(&mut self, offset: u64, good: &[u8], verify: &mut [u8]) -> Result<()> {
        if self.repair {
            let disk = &self.v.d;
            let io = disk.members[self.dev].io;
            // Propagate failed writeback. A dirty failed write must not be
            // retried later against a recycled physical address on this mount.
            if MIRRORS
                .iter()
                .any(|&off| offset < off + 4096 && off < offset + good.len() as u64)
            {
                return Err(EIO);
            }
            *self.failed_write = true;
            io.write(offset, good)?;
            io.flush()?;
            disk.read_member(self.dev, offset, verify)?;
            if verify != good {
                return Err(EIO);
            }
            *self.failed_write = false;
            self.stats.corrected += 1;
        }
        Ok(())
    }

    fn superblock(&mut self, offset: u64, bytenr: u64) -> Result<()> {
        let d = &self.v.d;
        let m = &d.members[self.dev];
        let mut bytes = Bytes::zeros(4096)?;
        if d.read_member(self.dev, offset, &mut bytes).is_err()
            || &bytes[64..72] != b"_BHRfS_M"
            || u64at(&bytes, 48) != bytenr
            || bytes[32..48] != d.sb[32..48]
            || device::metadata_uuid(&bytes) != device::metadata_uuid(&d.sb)
            || u64at(&bytes, 209) != m.size()
            || u32at(&bytes, 160) > 2048
            || bytes[198] > 7
            || bytes[199] > 7
            || (m.super_gen == u64at(&d.sb, 72)
                && (bytes[80..96] != d.sb[80..96]
                    || bytes[112..144] != d.sb[112..144]
                    || bytes[198..200] != d.sb[198..200]
                    || (d.remap.is_some() && bytes[595..612] != d.sb[595..612])))
            || u64at(&bytes, 201) != m.id()
            || bytes[267..299] != m.item[66..98]
            || bytes[144..152] != d.sb[144..152]
            || bytes[196..198] != d.sb[196..198]
            || u64at(&bytes, 72) != m.super_gen
            || !d.csum.matches(&bytes[32..], &bytes[..32])
        {
            // Linux reports damaged supers separately. The regular transaction
            // publisher refreshes them with the current roots at the next commit.
            self.stats.super_errors += 1;
        }
        Ok(())
    }

    fn verify_unit(
        &mut self,
        range: &StripeRange,
        section: Section<'_>,
        bytes: &mut [u8],
        recovered: &mut [u8],
    ) -> Result<()> {
        let d = &self.v.d;
        let unit = section.unit;
        let bytes = &mut bytes[..unit.size];
        let recovered = &mut recovered[..unit.size];
        let read_error = read_copy(d, range.chunk, range.copy, unit.addr, bytes).is_err();
        let n = section.len as u64;
        if unit.level.is_some() {
            self.stats.tree_bytes += n;
            self.stats.tree_extents += (section.offset == 0) as u64;
        } else {
            self.stats.data_bytes += n;
            self.stats.data_extents += (unit.addr == unit.extent && section.offset == 0) as u64;
        }
        if !unit.verified() {
            self.stats.no_csum += 1;
        }
        let valid = |p: &[u8]| unit.check.valid_sum(d, p) && unit.valid_header(d, p);
        let sum_error = !read_error && !unit.check.valid_sum(d, bytes);
        if !read_error && !sum_error && unit.valid_header(d, bytes) {
            return Ok(());
        }
        if read_error
            && read_copy(d, range.chunk, range.copy, unit.addr, bytes).is_ok()
            && valid(bytes)
        {
            self.stats.unverified += 1;
            return Ok(());
        }
        let piece = section.offset..section.offset + section.len;
        let physical = range.physical + (section.logical - range.logical);
        let recovery = if unit.verified() {
            d.read_checked(unit.addr, recovered, None, true, valid)
        } else {
            Err(EIO)
        };
        if recovery.is_ok()
            && (!read_error
                || (n < unit.size as u64
                    && d.read_member(self.dev, physical, &mut bytes[piece.clone()])
                        .is_ok()))
            && bytes[piece.clone()] == recovered[piece.clone()]
        {
            // A node crosses the physical window. Its damaged bytes are on another stripe.
            return Ok(());
        }
        if read_error {
            self.stats.read_errors += 1;
        } else if sum_error {
            self.stats.csum_errors += 1;
        } else {
            self.stats.verify_errors += 1;
        }
        match recovery {
            Ok(()) => self.fix(physical, &recovered[piece.clone()], &mut bytes[piece]),
            Err(EIO) => {
                self.stats.uncorrectable += 1;
                Ok(())
            }
            Err(e) => Err(e),
        }
    }

    fn data_ranges(
        &mut self,
        chunk: Chunk,
        copy: usize,
        logical: u64,
        end: u64,
        physical: u64,
    ) -> Result<()> {
        let v = self.v;
        let mut actual = Bytes::zeros(v.d.node)?;
        let mut good = Bytes::zeros(v.d.node)?;
        let range = StripeRange {
            chunk,
            copy,
            logical,
            physical,
        };
        v.walk_allocations(chunk, logical, end, |section| {
            self.verify_unit(&range, section, &mut actual, &mut good)
        })
    }

    // Parity also covers free sibling sectors. Incorporate their actual bytes,
    // and only regenerate a mismatched P/Q if all live contributors verify.
    fn parity(&mut self, c: Chunk, rel: u64, physical: u64, len: u64, q: bool) -> Result<()> {
        let v = self.v;
        let d = &v.d;
        let sector = d.sector as u64;
        let row = rel / STRIPE_LEN;
        let low = c.start + row * STRIPE_LEN * c.groups();
        let high = low + STRIPE_LEN * c.groups();
        if !v.has_allocations(c, low, high)? {
            return Ok(());
        }
        let mut sum = Bytes::zeros(d.sector)?;
        let mut actual = Bytes::zeros(d.sector)?;
        let mut unit = Bytes::zeros(d.node)?;
        for pos in (0..len).step_by(d.sector) {
            let offset = rel + pos;
            let logical = low + offset % STRIPE_LEN;
            let mut live = false;
            for role in 0..c.groups() {
                if v.allocation_at(c, logical + role * STRIPE_LEN)?.is_some() {
                    live = true;
                    break;
                }
            }
            if !live {
                continue;
            }
            sum.fill(0);
            let mut trustworthy = true;
            let mut complete = true;
            let mut missing_free = false;
            for role in 0..c.groups() {
                let addr = logical + role * STRIPE_LEN;
                let data = if let Some(section) = v.allocation_at(c, addr)? {
                    let part = section.offset;
                    let expected = section.unit;
                    let verified = expected.verified();
                    match d.read_checked(
                        expected.addr,
                        &mut unit[..expected.size],
                        None,
                        verified,
                        |bytes| {
                            expected.check.valid_sum(d, bytes) && expected.valid_header(d, bytes)
                        },
                    ) {
                        Ok(()) => trustworthy &= verified,
                        Err(EIO) => {
                            complete = false;
                            break;
                        }
                        Err(e) => return Err(e),
                    }
                    &unit[part..part + d.sector]
                } else {
                    let s = c.column(d, offset, role as usize);
                    if d.read_member(s.dev, s.offset + offset, &mut unit[..d.sector])
                        .is_err()
                    {
                        // A second parity column can supply an absent free sibling.
                        // Never use the parity under test to verify itself.
                        trustworthy = false;
                        match c.read_parity(
                            d,
                            addr,
                            &mut unit[..d.sector],
                            Some(self.dev),
                            false,
                            |_| true,
                        ) {
                            Ok(()) => (),
                            Err(EIO) => {
                                complete = false;
                                missing_free = !d.members[s.dev].present();
                                break;
                            }
                            Err(e) => return Err(e),
                        }
                    }
                    &unit[..d.sector]
                };
                raid56::add_parity(&mut sum, data, role as usize, q);
            }
            let read = d.read_member(self.dev, physical + pos, &mut actual).is_ok();
            if !read {
                self.stats.read_errors += 1;
            }
            if !complete {
                if missing_free && read {
                    self.stats.unverified += 1;
                } else {
                    self.stats.uncorrectable += 1;
                }
                continue;
            }
            if read && *actual == *sum {
                continue;
            }
            if read {
                self.stats.verify_errors += 1;
            }
            if trustworthy {
                self.fix(physical + pos, &sum, &mut actual)?;
            } else {
                self.stats.uncorrectable += 1;
            }
        }
        Ok(())
    }

    fn step(&mut self, mut cursor: u64, end: u64) -> Result<u64> {
        let d = &self.v.d;
        let size = d.members[self.dev].size();
        let end = end.min(size);
        if cursor >= end {
            return Ok(end);
        }
        let mut next = end;
        let mut found = None;
        for c in d.chunks.iter() {
            for (i, s) in c
                .stripes(d)
                .iter()
                .enumerate()
                .filter(|(_, s)| s.dev == self.dev)
            {
                let stop = s.offset + c.physical_len();
                if cursor >= stop || s.offset >= next {
                    continue;
                }
                let start = cursor.max(s.offset);
                next = start;
                found = Some((*c, i, s.offset));
            }
        }
        let Some((c, i, base)) = found else {
            return Ok(end);
        };
        cursor = next;
        let rel = cursor - base;
        let bytes = (STRIPE_LEN - rel % STRIPE_LEN).min(end - cursor);
        if bytes % d.sector as u64 != 0 || rel % d.sector as u64 != 0 {
            return Err(-22);
        }
        if c.uses_stripe_tree(d) {
            let Some(run) = d.rst.as_ref().ok_or(EIO)?.physical_at(self.dev, cursor) else {
                return Ok((base + c.physical_len()).min(end));
            };
            let limit = (base + c.physical_len()).min(end);
            if cursor < run.start {
                return Ok(limit.min(run.start));
            }
            let n = bytes.min(run.end - cursor);
            let logical = run.logical + (cursor - run.start);
            self.data_ranges(c, run.copy, logical, logical + n, cursor)?;
            return Ok(cursor + n);
        }
        let role = if c.parity() != 0 {
            (i + c.count - (rel / STRIPE_LEN % c.count as u64) as usize) % c.count
        } else {
            i / c.copies
        };
        if role < c.groups() as usize {
            let logical = c.start
                + (rel / STRIPE_LEN * c.groups() + role as u64) * STRIPE_LEN
                + rel % STRIPE_LEN;
            self.data_ranges(c, i % c.copies, logical, logical + bytes, cursor)?;
        } else {
            self.parity(c, rel, cursor, bytes, role > c.groups() as usize)?;
        }
        Ok(cursor + bytes)
    }
}

#[no_mangle]
pub(super) extern "C" fn a20_btrfs_scrub_cache(v: &Volume, id: u64) -> *mut c_void {
    v.d.members
        .iter()
        .find(|m| m.id() == id)
        .map_or(core::ptr::null_mut(), |m| m.io.bc)
}

#[no_mangle]
pub(super) extern "C" fn a20_btrfs_scrub_step(
    v: &mut Volume,
    id: u64,
    cursor: u64,
    end: u64,
    readonly: bool,
    first: bool,
    media: MediaRead,
    stats: &mut Progress,
) -> i32 {
    let Some(dev) = v.d.members.iter().position(|m| m.id() == id && m.present()) else {
        return -19;
    };
    if v.failed {
        return EIO;
    }
    if !readonly && v.readonly {
        return -30;
    }
    if !readonly && v.d.zone_size != 0 {
        return UNSUPPORTED;
    }
    if cursor == end {
        stats.last_physical = cursor;
        return 0;
    }
    if cursor > end {
        return -22;
    }
    let sector = v.d.sector as u64;
    let capacity = v.d.members[dev].size();
    let limit = end.saturating_add(sector - 1).min(capacity) & !(sector - 1);
    let cursor = cursor.min(limit) & !(sector - 1);
    if v.t.ext.blocks.is_empty() && v.readonly {
        match extent_v2::load(&mut v.d, &v.t.root, v.t.groups.as_ref(), 2) {
            Ok(ext) => v.t.ext = ext,
            Err(e) => return e,
        }
    }
    v.d.media_reader = Some(media);
    let mut failed_write = false;
    let mut scan = Scan {
        v,
        dev,
        repair: !readonly,
        failed_write: &mut failed_write,
        stats,
    };
    let result = (|| {
        if first {
            let member = scan.v.d.members[dev];
            for (mirror, bytenr) in MIRRORS.into_iter().enumerate() {
                if member.zone_size != 0 {
                    match member.io.zoned_super(mirror, member.zone_size) {
                        Ok(Some((_, off))) => scan.superblock(off, bytenr)?,
                        Ok(None) => (),
                        Err(error) if error == EIO => scan.stats.super_errors += 1,
                        Err(error) => return Err(error),
                    }
                } else if bytenr + 4096 <= capacity {
                    scan.superblock(bytenr, bytenr)?;
                }
            }
        }
        scan.step(cursor, limit)
    })();
    v.d.media_reader = None;
    if failed_write {
        v.failed = true;
        stats.uncorrectable += 1;
    }
    match result {
        Ok(next) => {
            stats.last_physical = next;
            (next < limit) as i32
        }
        Err(e) => {
            if e == ENOMEM {
                stats.malloc_errors += 1;
            }
            e
        }
    }
}
