//! Superblock bootstrap and logical-to-physical stripe mapping.
use super::*;

pub const STRIPE_LEN: u64 = 65536;
pub(super) const METADATA_UUID: u64 = 1 << 10;

// A lightweight FSID change preserves the original identity in tree block
// headers and device items. The superblock FSID still identifies the volume.
pub(super) fn metadata_uuid(sb: &[u8]) -> &[u8] {
    if u64at(sb, 188) & METADATA_UUID != 0 {
        &sb[571..587]
    } else {
        &sb[32..48]
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Member {
    pub bc: *mut c_void,
    pub capacity: u64,
}

extern "C" {
    fn bcache_read_bytes(bc: *mut c_void, off: u64, data: *mut u8, len: usize) -> i32;
    fn bcache_write_bytes(bc: *mut c_void, off: u64, data: *const u8, len: usize) -> i32;
    fn bcache_sync_checked(bc: *mut c_void) -> i32;
}
fn status(n: i32) -> Result<()> {
    if n < 0 {
        Err(EIO)
    } else {
        Ok(())
    }
}
impl Member {
    pub(super) fn read(&self, off: u64, buf: &mut [u8]) -> Result<()> {
        if self.bc.is_null()
            || off
                .checked_add(buf.len() as u64)
                .is_none_or(|n| n > self.capacity)
        {
            return Err(EIO);
        }
        status(unsafe { bcache_read_bytes(self.bc, off, buf.as_mut_ptr(), buf.len()) })
    }
    pub(super) fn write(&self, off: u64, buf: &[u8]) -> Result<()> {
        if self.bc.is_null()
            || off
                .checked_add(buf.len() as u64)
                .is_none_or(|n| n > self.capacity)
        {
            return Err(EIO);
        }
        status(unsafe { bcache_write_bytes(self.bc, off, buf.as_ptr(), buf.len()) })
    }
    pub(super) fn flush(&self) -> Result<()> {
        if self.bc.is_null() {
            return Err(-19);
        }
        status(unsafe { bcache_sync_checked(self.bc) })
    }
    // Preserve partition tables, filesystem headers and existing super mirrors.
    // The management command accepts fresh media or an explicitly cleared device.
    fn target_headers(&self) -> Result<impl Iterator<Item = u64>> {
        let end = (self.capacity & !4095).checked_sub(4096).ok_or(-22)?;
        Ok((0..(1 << 20))
            .step_by(4096)
            .chain(MIRRORS[1..].iter().copied())
            .chain([end])
            .filter(move |&off| off <= end))
    }
    pub(super) fn check_target(&self, prepared: Option<(&Disk, u64)>) -> Result<Option<[u8; 16]>> {
        if self.is_zoned_device()? {
            return Err(UNSUPPORTED);
        }
        let mut buf = Bytes::zeros(4096)?;
        let mut uuid = None;
        for off in self.target_headers()? {
            self.read(off, &mut buf)?;
            if buf.iter().all(|&byte| byte == 0) {
                continue;
            }
            // Only an addition may reuse a prepared primary from the same
            // committed roots and new devid. Never adopt a cloned source.
            let Some((disk, id)) = prepared else {
                return Err(-17);
            };
            if off != MIRRORS[0]
                || u64at(&buf, 48) != off
                || buf[32..48] != disk.sb[32..48]
                || buf[56..201] != disk.sb[56..201]
                || buf[299..] != disk.sb[299..]
                || u64at(&buf, 201) != id
                || &buf[283..299] != metadata_uuid(&disk.sb)
                || !disk.csum.matches(&buf[32..], &buf[..32])
            {
                return Err(-17);
            }
            uuid = Some(buf[267..283].try_into().map_err(|_| EIO)?);
        }
        Ok(uuid)
    }
    // On a pre-publication failure, an extent can have filled the blank
    // target's last page. Restore all signature probes so a retry is possible.
    pub(super) fn clear_copy_headers(&self) -> Result<()> {
        let mut buf = Bytes::zeros(4096)?;
        let mut dirty = false;
        for off in self.target_headers()? {
            self.read(off, &mut buf)?;
            if buf.iter().any(|&b| b != 0) {
                buf.fill(0);
                self.write(off, &buf)?;
                dirty = true;
            }
        }
        if dirty {
            self.flush()?;
        }
        Ok(())
    }
}
#[derive(Clone, Copy)]
pub struct Device {
    pub io: Member,
    pub item: [u8; 98],
    pub super_gen: u64,
    pub zone_size: u64,
}
impl Device {
    pub fn present(&self) -> bool {
        !self.io.bc.is_null()
    }
    pub fn id(&self) -> u64 {
        u64at(&self.item, 0)
    }
    pub fn size(&self) -> u64 {
        u64at(&self.item, 8)
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub struct Stripe {
    pub dev: usize,
    pub offset: u64,
}
#[derive(Clone, Copy)]
pub struct Chunk {
    pub start: u64,
    pub len: u64,
    pub flags: u64,
    pub copies: usize,
    first: usize,
    pub count: usize,
}
impl Chunk {
    pub(super) fn accepts(&self, kind: u64) -> bool {
        self.flags & kind != 0 && self.flags & remap::REMAPPED == 0
    }

    pub(super) fn profile(&self) -> u64 {
        self.flags & !(7 | remap::REMAPPED | remap::METADATA)
    }

    pub fn groups(&self) -> u64 {
        if self.count == 0 {
            // A fully remapped chunk retains its logical range only.
            return 1;
        }
        ((self.count - self.parity()) / self.copies) as u64
    }
    pub fn physical_len(&self) -> u64 {
        self.len / self.groups()
    }
    pub fn stripes<'a>(&self, d: &'a Disk) -> &'a [Stripe] {
        &d.stripes[self.first..self.first + self.count]
    }
    // Index in the chunk's stripe array for a non-parity data copy.
    pub(super) fn stripe_index(&self, logical: u64, copy: usize) -> usize {
        let group = (logical - self.start) / STRIPE_LEN % self.groups();
        group as usize * self.copies + copy
    }

    // Logical stripe containing this physical stripe on the specified member.
    pub fn reverse_stripe(&self, index: usize, relative: u64) -> u64 {
        self.start
            + ((relative / STRIPE_LEN) * self.groups() + (index / self.copies) as u64) * STRIPE_LEN
    }
    pub fn location(&self, d: &Disk, logical: u64, copy: usize) -> (usize, u64, usize) {
        if self.parity() != 0 {
            return self.parity_location(d, logical);
        }
        let off = logical - self.start;
        let groups = self.groups();
        if groups == 1 {
            let s = self.stripes(d)[copy];
            return (
                s.dev,
                s.offset + off,
                usize::try_from(self.len - off).unwrap_or(usize::MAX),
            );
        }
        let nr = off / STRIPE_LEN;
        let within = off % STRIPE_LEN;
        let s = self.stripes(d)[(nr % groups) as usize * self.copies + copy];
        (
            s.dev,
            s.offset + nr / groups * STRIPE_LEN + within,
            (STRIPE_LEN - within) as usize,
        )
    }
}

pub(super) type MediaRead = unsafe extern "C" fn(*mut c_void, u64, *mut u8, usize) -> i32;

pub struct Disk {
    pub(super) zone_size: u64,
    pub(super) zone_writes: Option<core::cell::RefCell<List<zoned::Write>>>,
    pub(super) remap: Option<remap::RemapTree>,
    pub(super) rst: Option<stripe_tree::StripeTree>,
    pub(super) media_reader: Option<MediaRead>,
    pub members: List<Device>,
    missing: bool,
    pub mixed_generations: bool,
    pub capacity: u64,
    pub csum: Checksum,
    pub sb: Bytes,
    pub chunks: List<Chunk>,
    stripes: List<Stripe>,
    pub node: usize,
    pub sector: usize,
    pub chunk_uuid: [u8; 16],
}
impl Disk {
    fn check_super_header_match(a: &Bytes, b: &Bytes) -> bool {
        a[32..48] == b[32..48]
            && metadata_uuid(a) == metadata_uuid(b)
            && a[144..152] == b[144..152]
            && a[196..198] == b[196..198]
    }

    fn check_member_compat(other: &Bytes, sb: &Bytes, skip_log: bool) -> Result<()> {
        if !Self::check_super_header_match(other, sb)
            || (u64at(other, 188) ^ u64at(sb, 188)) & (zoned::FEATURE | remap::FEATURE) != 0
        {
            return Err(-22);
        }
        if u64at(other, 72) == u64at(sb, 72)
            && (other[80..96] != sb[80..96]
                || other[112..144] != sb[112..144]
                || (remap::enabled(sb) && other[595..612] != sb[595..612])
                || (!skip_log && other[96..104] != sb[96..104]))
        {
            return Err(EIO);
        }
        Ok(())
    }

    fn collect_members(
        inputs: &[Member],
        skip_log: bool,
    ) -> Result<(Bytes, List<Device>, Option<Device>)> {
        let mut latest: Option<Bytes> = None;
        let mut target = None;
        let mut members = List::new();
        for input in inputs {
            let (sb, zone_size) = input.superblock()?;
            let dev = Device {
                io: *input,
                zone_size,
                super_gen: u64at(&sb, 72),
                item: sb[201..299].try_into().map_err(|_| EIO)?,
            };
            if dev.size() > input.capacity || dev.size() < u64at(&sb, 48) + 4096
                || u64at(&dev.item, 16) > dev.size() || &dev.item[82..98] != metadata_uuid(&sb)
            {
                return Err(EIO);
            }
            if dev.id() == 0 {
                if target.replace((dev, sb)).is_some() || dev.item[66..82] == [0; 16] {
                    return Err(-22);
                }
                continue;
            }
            if members.iter().any(|d: &Device| d.id() == dev.id() || d.item[66..82] == dev.item[66..82]) {
                return Err(-22);
            }
            members.push(dev)?;
            if let Some(other) = &latest {
                Self::check_member_compat(other, &sb, skip_log)?;
            }
            if latest.as_ref().is_none_or(|prev| u64at(prev, 72) < u64at(&sb, 72)) {
                latest = Some(sb);
            }
        }
        let sb = latest.ok_or(EIO)?;
        let target = if let Some((dev, label)) = target {
            if !Self::check_super_header_match(&label, &sb) || dev.super_gen > u64at(&sb, 72)
                || members.iter().any(|m| m.item[66..82] == dev.item[66..82])
            {
                return Err(-22);
            }
            Some(dev)
        } else { None };
        Ok((sb, members, target))
    }

    fn validate_super(
        sb: &Bytes,
        member_count: u64,
        rw: bool,
        degraded: bool,
        skip_log: bool,
    ) -> Result<(usize, usize, u64, u64, bool)> {
        let node = u32at(sb, 148) as usize;
        let sector = u32at(sb, 144) as usize;
        let capacity = u64at(sb, 112);
        let device_count = u64at(sb, 136);
        let missing = device_count > member_count;
        if device_count < member_count || (missing && !degraded) {
            return Err(-19);
        }
        let writing = rw || (u64at(sb, 96) != 0 && !skip_log);
        let incompat = u64at(sb, 188);
        let compat_ro = u64at(sb, 180);
        if incompat & !(0xbff | METADATA_UUID | quota::SIMPLE_FEATURE | stripe_tree::FEATURE | zoned::FEATURE | remap::FEATURE | extent_v2::FEATURE) != 0
            || (writing
                && (!matches!(compat_ro & !verity::FEATURE, 0 | 3 | 11)
                    || (compat_ro & 1 == 0 && !matches!(u64at(sb, 555), 0 | u64::MAX))
                    || u64at(sb, 56) & !1 != 0))
        {
            return Err(UNSUPPORTED);
        }
        if extent_v2::enabled(sb) && (compat_ro & 11 != 11 || incompat & (1 << 9) == 0) {
            return Err(EIO);
        }
        if remap::enabled(sb)
            && (compat_ro & 11 != 11 || incompat & (1 << 9) == 0 || incompat & ((1 << 2) | zoned::FEATURE) != 0)
        {
            return Err(EIO);
        }
        if !(4096..=65536).contains(&sector) || !sector.is_power_of_two()
            || !(sector..=65536).contains(&node) || !node.is_power_of_two()
            || u64at(sb, 120) > capacity
        {
            return Err(EIO);
        }
        Ok((node, sector, capacity, device_count, missing))
    }

    fn load_chunks(&mut self, capacity: u64, device_count: u64) -> Result<()> {
        let n = u32at(&self.sb, 160) as usize;
        if n > 2048 { return Err(EIO); }
        let sys = Bytes::from_slice(&self.sb[811..811 + n])?;
        let mut rest = &sys[..];
        while !rest.is_empty() {
            if rest.len() < 65 { return Err(EIO); }
            let size = 65 + 32 * u16at(rest, 61) as usize;
            if size > rest.len() || u64at(rest, 41) & 2 == 0 { return Err(EIO); }
            self.chunk(Key::read(rest), &rest[17..size])?;
            rest = &rest[size..];
        }
        let root = Block { addr: u64at(&self.sb, 88), level: self.sb[199] };
        let chunks = self.load_tree(3, root, u64at(&self.sb, 164))?;
        let (mut total, mut seen) = (0u64, 0u64);
        for entry in chunks.items.iter().filter(|i| i.key.1 == 216) {
            let item = &entry.data[..];
            if item.len() != 98 || entry.key != Key(1, 216, u64at(item, 0))
                || &item[82..98] != metadata_uuid(&self.sb)
                || u64at(item, 16) > u64at(item, 8)
            {
                return Err(EIO);
            }
            let index = self.device_index(entry.key.2, &item[66..82])?;
            let dev = &mut self.members[index];
            if !dev.io.bc.is_null() && u64at(item, 8) > dev.io.capacity { return Err(EIO); }
            dev.item.copy_from_slice(item);
            total = total.checked_add(dev.size()).ok_or(EIO)?;
            seen += 1;
        }
        if total != capacity || seen != device_count || seen != self.members.len() as u64 {
            return Err(EIO);
        }
        for item in chunks.items.iter().filter(|i| i.key.1 == 228) {
            self.chunk(item.key, &item.data)?;
        }
        for c in self.chunks.iter().filter(|c| c.flags & 2 != 0) {
            chunks.require(Key(256, 228, c.start), 48 + 32 * c.count)?;
        }
        self.chunks.sort_unstable_by_key(|c| c.start);
        if self.chunks.windows(2).any(|p| p[0].start + p[0].len > p[1].start) {
            return Err(EIO);
        }
        if remap::enabled(&self.sb) {
            self.remap = Some(remap::load(self)?);
        }
        Ok(())
    }

    pub fn open(
        inputs: &[Member],
        rw: bool,
        degraded: bool,
        skip_log: bool,
    ) -> Result<(Self, Option<Device>)> {
        if inputs.is_empty() { return Err(-19); }
        let (sb, members, target) = Self::collect_members(inputs, skip_log)?;
        let (node, sector, capacity, device_count, missing) =
            Self::validate_super(&sb, members.len() as u64, rw, degraded, skip_log)?;
        let mixed_generations = members.iter().any(|m| m.super_gen < u64at(&sb, 72));
        let mut d = Self {
            zone_size: 0, zone_writes: None, remap: None, rst: None, media_reader: None,
            mixed_generations, members, missing, capacity,
            csum: Checksum::from_super(&sb)?,
            sb, chunks: List::new(), stripes: List::new(),
            node, sector, chunk_uuid: [0; 16],
        };
        d.load_chunks(capacity, device_count)?;
        Ok((d, target))
    }
    fn device_index(&mut self, id: u64, uuid: &[u8]) -> Result<usize> {
        if id == 0 {
            return Err(EIO);
        }
        if let Some(index) = self
            .members
            .iter()
            .position(|d| d.id() == id || &d.item[66..82] == uuid)
        {
            let dev = &self.members[index];
            return if dev.id() == id && &dev.item[66..82] == uuid {
                Ok(index)
            } else {
                Err(EIO)
            };
        }
        if !self.missing || self.members.len() as u64 >= u64at(&self.sb, 136) {
            return Err(-19);
        }
        // The bootstrap system array names members before the chunk tree supplies their sizes.
        let mut item = [0; 98];
        put64(&mut item, 0, id);
        put64(&mut item, 8, u64::MAX);
        item[66..82].copy_from_slice(uuid);
        let index = self.members.len();
        self.members.push(Device {
            io: Member {
                bc: core::ptr::null_mut(),
                capacity: 0,
            },
            item,
            super_gen: 0,
            zone_size: 0,
        })?;
        Ok(index)
    }
    pub(super) fn refresh_missing(&mut self) {
        self.missing = self.members.iter().any(|m| !m.present());
    }
    pub fn fork(&self) -> Result<Self> {
        let zone_writes = self.zone_writes.as_ref().map(|pending| {
            let mut writes = List::new();
            for w in pending.borrow().iter() {
                writes.push(zoned::Write { addr: w.addr, bytes: Bytes::from_slice(&w.bytes)? })?;
            }
            Ok::<_, i32>(core::cell::RefCell::new(writes))
        }).transpose()?;
        Ok(Self {
            zone_size: self.zone_size,
            zone_writes,
            remap: self.remap.as_ref().map(remap::RemapTree::fork).transpose()?,
            rst: self.rst.as_ref().map(stripe_tree::StripeTree::fork).transpose()?,
            media_reader: None,
            members: List::from_slice(&self.members)?,
            missing: self.missing,
            mixed_generations: self.mixed_generations,
            capacity: self.capacity,
            csum: self.csum,
            sb: Bytes::from_slice(&self.sb)?,
            chunks: List::from_slice(&self.chunks)?,
            stripes: List::from_slice(&self.stripes)?,
            node: self.node,
            sector: self.sector,
            chunk_uuid: self.chunk_uuid,
        })
    }
    pub fn chunk(&mut self, key: Key, p: &[u8]) -> Result<()> {
        if key.0 != 256 || key.1 != 228 || p.len() < 48 {
            return Err(EIO);
        }
        let len = u64at(p, 0);
        let flags = u64at(p, 24);
        let count = u16at(p, 44) as usize;
        let profile = flags & !(7 | remap::REMAPPED | remap::METADATA);
        let copies = match (profile, count) {
            (0 | 8 | 16 | 32 | 64 | 128 | 256 | 512 | 1024, 0)
                if flags & remap::REMAPPED != 0 => 1,
            (0, 1) | (8, 1..) => 1,
            (16 | 32, 2) => 2,
            (128, 2..) | (256, 3..=257) => 1,
            (512, 3) => 3,
            (1024, 4) => 4,
            (64, 2..) if count % 2 == 0 && u16at(p, 46) == 2 => 2,
            _ => return Err(UNSUPPORTED),
        };
        let c = Chunk {
            start: key.2,
            len,
            flags,
            copies,
            first: self.stripes.len(),
            count,
        };
        if !matches!(flags & (7 | remap::METADATA), 1 | 2 | 4 | 5 | remap::METADATA)
            || (flags & (remap::REMAPPED | remap::METADATA) != 0 && !remap::enabled(&self.sb))
            || u64at(p, 8) != 2
            || u64at(p, 16) != STRIPE_LEN
            || len == 0
            || key.2.checked_add(len).is_none()
            || p.len() != 48 + 32 * count
            || key.2 % self.sector as u64 != 0
            || len % (c.groups() * STRIPE_LEN) != 0
        {
            return Err(EIO);
        }
        let mut stripes = List::new();
        for entry in p[48..].chunks_exact(32) {
            let dev = self.device_index(u64at(entry, 0), &entry[16..32])?;
            let offset = u64at(entry, 8);
            if offset % self.sector as u64 != 0
                || offset
                    .checked_add(c.physical_len())
                    .is_none_or(|n| n > self.members[dev].size())
            {
                return Err(EIO);
            }
            for s in stripes.iter().filter(|s: &&Stripe| s.dev == dev) {
                if profile != 32 || s.offset.abs_diff(offset) < c.physical_len() {
                    return Err(EIO);
                }
            }
            stripes.push(Stripe { dev, offset })?;
        }
        if profile == 32 && count != 0 && stripes[0].dev != stripes[1].dev {
            return Err(EIO);
        }
        if self.missing
            && if c.parity() != 0 {
                stripes
                    .iter()
                    .filter(|s| !self.members[s.dev].present())
                    .count()
                    > c.parity()
            } else {
                stripes
                    .chunks_exact(copies)
                    .any(|group| group.iter().all(|s| !self.members[s.dev].present()))
            }
        {
            return Err(-19);
        }
        if let Some(old) = self.chunks.iter().find(|x| x.start == c.start) {
            return if old.len == len && old.flags == flags && old.stripes(self) == &stripes[..] {
                Ok(())
            } else {
                Err(EIO)
            };
        }
        for old in self.chunks.iter() {
            for s in stripes.iter() {
                if old.stripes(self).iter().any(|other| {
                    other.dev == s.dev
                        && other.offset < s.offset + c.physical_len()
                        && s.offset < other.offset + old.physical_len()
                }) {
                    return Err(EIO);
                }
            }
        }
        for s in stripes.iter() {
            self.stripes.push(*s)?;
        }
        self.chunks.push(c)
    }
    pub(super) fn rebuild_chunk_map(&mut self, tree: &Tree) -> Result<()> {
        self.chunks = List::new();
        self.stripes = List::new();
        let mut used = 0;
        self.sb[811..811 + 2048].fill(0);
        for entry in tree.items.iter().filter(|i| i.key.1 == 228) {
            self.chunk(entry.key, &entry.data)?;
            if u64at(&entry.data, 24) & 2 != 0 {
                let end = used + 17 + entry.data.len();
                if end > 2048 {
                    return Err(-28);
                }
                entry.key.write(&mut self.sb[811 + used..]);
                self.sb[811 + used + 17..811 + end].copy_from_slice(&entry.data);
                used = end;
            }
        }
        put32(&mut self.sb, 160, used as u32);
        Ok(())
    }

    pub fn mapping(&self, addr: u64, len: usize) -> Result<&Chunk> {
        self.mapping_range(addr, len as u64)
    }

    pub(super) fn mapping_range(&self, addr: u64, len: u64) -> Result<&Chunk> {
        self.chunks
            .iter()
            .find(|c| {
                addr >= c.start && addr - c.start < c.len && len <= c.len - (addr - c.start)
            })
            .ok_or(EIO)
    }
    pub(super) fn read_member(&self, index: usize, off: u64, buf: &mut [u8]) -> Result<()> {
        let io = self.members[index].io;
        if let Some(read) = self.media_reader {
            if io.bc.is_null()
                || off
                    .checked_add(buf.len() as u64)
                    .is_none_or(|end| end > io.capacity)
            {
                return Err(EIO);
            }
            status(unsafe { read(io.bc, off, buf.as_mut_ptr(), buf.len()) })
        } else {
            io.read(off, buf)
        }
    }
    pub fn read(&self, addr: u64, buf: &mut [u8], valid: impl Fn(&[u8]) -> bool) -> Result<()> {
        self.read_checked(addr, buf, None, true, valid)
    }
    pub(super) fn translated_location(&self, addr: u64, len: usize) -> Result<(Chunk, u64)> {
        let (chunk, logical, span) = self.translate(*self.mapping(addr, len)?, addr, len as u64)?;
        if span != len as u64 {
            return Err(EIO);
        }
        Ok((chunk, logical))
    }

    fn translate(&self, source: Chunk, addr: u64, len: u64) -> Result<(Chunk, u64, u64)> {
        let (chunk, logical, span) = if source.flags & remap::REMAPPED != 0 {
            let (target, span) = self.remap.as_ref().ok_or(EIO)?.translate(addr, len)?;
            (*self.mapping_range(target, span)?, target, span)
        } else {
            (source, addr, len)
        };
        if chunk.count == 0 {
            return Err(EIO);
        }
        Ok((chunk, logical, span))
    }

    pub(super) fn walk_translated(
        &self,
        mut addr: u64,
        mut len: u64,
        mut visit: impl FnMut(Chunk, u64, u64) -> Result<()>,
    ) -> Result<()> {
        let source = *self.mapping_range(addr, len)?;
        while len != 0 {
            let (chunk, logical, span) = self.translate(source, addr, len)?;
            visit(chunk, logical, span)?;
            addr += span;
            len -= span;
        }
        Ok(())
    }
    pub(super) fn read_checked(
        &self,
        addr: u64,
        buf: &mut [u8],
        exclude: Option<usize>,
        verified: bool,
        valid: impl Fn(&[u8]) -> bool,
    ) -> Result<()> {
        if let Some(writes) = &self.zone_writes {
            if let Some(w) = writes.borrow().iter().rev().find(|w|
                addr >= w.addr && addr - w.addr < w.bytes.len() as u64
            ) {
                let start = (addr - w.addr) as usize;
                let end = start.checked_add(buf.len()).ok_or(EIO)?;
                buf.copy_from_slice(w.bytes.get(start..end).ok_or(EIO)?);
                return if valid(buf) { Ok(()) } else { Err(EIO) };
            }
        }
        let (c, addr) = self.translated_location(addr, buf.len())?;
        if c.parity() != 0 {
            return c.read_parity(self, addr, buf, exclude, verified, valid);
        }
        // A returning mirror can contain old bytes with a valid checksum on an
        // old tree block, or arbitrary bytes for NODATASUM. Prefer current
        // members. Allow older mirrored data only with an independent verifier.
        let mirrored = self.mixed_generations && c.copies > 1 && c.flags & 32 == 0;
        for current_only in [true, false] {
            if (current_only && !mirrored) || (!current_only && mirrored && !verified) {
                continue;
            }
            for copy in 0..c.copies {
                let mut pos = 0;
                while pos < buf.len() {
                    let mut n = 0;
                    // Different RAID10 stripe groups can have different surviving mirrors.
                    for shift in 0..c.copies {
                        let (dev, off, available) =
                            c.mapped_location(self, addr + pos as u64, (copy + shift) % c.copies)?;
                        let member = &self.members[dev];
                        if !member.present()
                            || Some(dev) == exclude
                            || (current_only && member.super_gen < u64at(&self.sb, 72))
                        {
                            continue;
                        }
                        let size = available.min(buf.len() - pos);
                        if self
                            .read_member(dev, off, &mut buf[pos..pos + size])
                            .is_ok()
                        {
                            n = size;
                            break;
                        }
                    }
                    if n == 0 {
                        break;
                    }
                    pos += n;
                }
                if pos == buf.len() && valid(buf) {
                    return Ok(());
                }
            }
        }
        // A tree block can straddle two RAID10 mirror sets. Opposite copies
        // may be damaged on either side; validate the assembled block before
        // returning bytes from different copy ordinals.
        let split = c.mapped_location(self, addr, 0)?.2;
        if verified && c.copies > 1 && split < buf.len() && buf.len() <= STRIPE_LEN as usize {
            let read_piece = |logical, copy, out: &mut [u8]| {
                let Ok((dev, off, avail)) = c.mapped_location(self, logical, copy) else {
                    return false;
                };
                Some(dev) != exclude
                    && out.len() <= avail
                    && self.read_member(dev, off, out).is_ok()
            };
            for left in 0..c.copies {
                if !read_piece(addr, left, &mut buf[..split]) {
                    continue;
                }
                for right in 0..c.copies {
                    if right != left
                        && read_piece(addr + split as u64, right, &mut buf[split..])
                        && valid(buf)
                    {
                        return Ok(());
                    }
                }
            }
        }
        Err(EIO)
    }
    pub fn write(&self, addr: u64, buf: &[u8]) -> Result<()> {
        let c = self.mapping(addr, buf.len())?;
        if c.flags & remap::REMAPPED != 0 {
            return Err(EIO);
        }
        if let Some(writes) = &self.zone_writes {
            return writes.borrow_mut().push(zoned::Write { addr, bytes: Bytes::from_slice(buf)? });
        }
        if c.parity() != 0 {
            return c.write_parity(self, addr, buf);
        }
        let mut pos = 0;
        while pos < buf.len() {
            let at = addr + pos as u64;
            let n = c.mapped_location(self, at, 0)?.2.min(buf.len() - pos);
            let mut written = false;
            for copy in 0..c.copies {
                let (dev, off, _) = c.mapped_location(self, at, copy)?;
                if self.members[dev].present() {
                    self.members[dev].io.write(off, &buf[pos..pos + n])?;
                    written = true;
                }
            }
            if !written {
                return Err(-19);
            }
            pos += n;
        }
        Ok(())
    }
    pub fn flush(&self) -> Result<()> {
        for d in self.members.iter().filter(|d| d.present()) {
            d.io.flush()?;
        }
        Ok(())
    }
    // An old member can commit the new chunk tree before the next member's
    // primary super is written. Install a durable identity on each new device
    // first so a remount can always assemble that committed tree.
    pub fn prepare_members(&self, old: &Disk) -> Result<()> {
        if self.members.len() > old.members.len() {
            let mut sb = Bytes::from_slice(&old.sb)?;
            for dev in &self.members[old.members.len()..] {
                self.write_member_super(dev, &mut sb, MIRRORS[0])?;
            }
        }
        Ok(())
    }
    pub(super) fn write_member_super(&self, d: &Device, sb: &mut [u8], off: u64) -> Result<()> {
        sb[201..299].copy_from_slice(&d.item);
        put64(sb, 48, off);
        self.csum.seal(sb);
        if d.zone_size != 0 {
            let mirror = MIRRORS.iter().position(|&m| m == off).ok_or(EIO)?;
            if zoned::SUPER_LOGS[mirror] + 2 * d.zone_size > d.size() {
                return if mirror == 0 { Err(EIO) } else { Ok(()) };
            }
            d.io.write_zoned_super(mirror, d.zone_size, sb)
        } else {
            d.io.write(off, sb)?;
            d.io.flush()
        }
    }
    pub(super) fn note_published(&mut self, generation: u64) {
        for m in self.members.iter_mut().filter(|m| m.present()) {
            m.super_gen = generation;
        }
        self.mixed_generations = false;
    }
    pub fn publish_super(&mut self, sb: &mut [u8]) -> Result<()> {
        for off in MIRRORS {
            for d in self
                .members
                .iter()
                .filter(|d| d.present() && (d.zone_size != 0 || off + 4096 <= d.size()))
            {
                self.write_member_super(d, sb, off)?;
            }
        }
        sb[201..299].copy_from_slice(&self.members.iter().find(|m| m.present()).ok_or(-19)?.item);
        put64(sb, 48, MIRRORS[0]);
        self.csum.seal(sb);
        self.note_published(u64at(sb, 72));
        Ok(())
    }
}

#[no_mangle]
pub extern "C" fn a20_btrfs_flush(v: &Volume) -> i32 {
    if v.failed {
        return EIO;
    }
    if v.readonly {
        return 0;
    }
    result(v.d.flush())
}

#[no_mangle]
pub extern "C" fn a20_btrfs_probe_fsid(member: &Member, fsid: &mut [u8; 16]) -> i32 {
    result(
        member
            .superblock()
            .map(|(sb, _)| fsid.copy_from_slice(&sb[32..48])),
    )
}
#[no_mangle]
pub extern "C" fn a20_btrfs_member_count(v: &Volume) -> usize {
    v.d.members.len()
}

#[no_mangle]
pub extern "C" fn a20_btrfs_member_cache(v: &Volume, index: usize) -> *mut c_void {
    v.d.members
        .get(index)
        .map_or(core::ptr::null_mut(), |m| m.io.bc)
}
