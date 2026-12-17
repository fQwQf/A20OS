//! File extent and checksum operations for COW and in-place writes.
use super::*;
#[path = "reflink.rs"]
pub(super) mod reflink;
#[path = "nocow.rs"]
mod nocow;
pub(super) use nocow::{apply_overwrites, Overwrite};

pub(super) const FILE_EXTENT: u8 = 108;
pub(super) const NODATASUM: u64 = 1;
pub(super) const NODATACOW: u64 = 2;
pub(super) const PREALLOC: u64 = 16;
pub(super) const CSUM_ID: u64 = u64::MAX - 9;
pub(super) struct Extent<'a> {
    pub(super) data: &'a [u8],
    pub(super) len: u64,
    pub(super) disk: u64,
    pub(super) disk_len: u64,
    pub(super) offset: u64,
    pub(super) kind: u8,
    pub(super) compression: u8,
    pub(super) ram: u64,
}
impl<'a> Extent<'a> {
    pub(super) fn parse(p: &'a [u8]) -> Result<Self> {
        if p.len() < 21 {
            return Err(EIO);
        }
        if p[17..20] != [0; 3] || p[16] > 3 {
            return Err(UNSUPPORTED);
        }
        let kind = p[20];
        let compression = p[16];
        let ram = u64at(p, 8);
        if compression != 0 && (ram == 0 || ram > compression::UNIT as u64 || kind > 1) {
            return Err(EIO);
        }
        if kind == 0 {
            let len = ram;
            if compression == 0 && len != (p.len() - 21) as u64 {
                return Err(EIO);
            }
            return Ok(Self {
                data: &p[21..],
                len,
                disk: 0,
                disk_len: 0,
                offset: 0,
                kind,
                compression,
                ram,
            });
        }
        if p.len() != 53 || kind > 2 {
            return Err(EIO);
        }
        let (disk, disk_len, offset, len) =
            (u64at(p, 21), u64at(p, 29), u64at(p, 37), u64at(p, 45));
        let storage = if compression != 0 { ram } else { disk_len };
        if (compression != 0 && (disk == 0 || disk_len == 0 || disk_len > compression::UNIT as u64))
            || len == 0
            || (disk != 0
                && (disk.checked_add(disk_len).is_none()
                    || offset > storage
                    || len > storage - offset))
        {
            return Err(EIO);
        }
        Ok(Self {
            data: &[],
            len,
            disk,
            disk_len,
            offset,
            kind,
            compression,
            ram,
        })
    }
}
pub(super) fn sector_sum(t: &Tree, addr: u64, sector: u64, width: usize) -> Result<Option<&[u8]>> {
    let pos = t
        .items
        .partition_point(|i| i.key <= Key(CSUM_ID, EXTENT_CSUM, addr));
    let Some(i) = t.items[..pos].last() else {
        return Ok(None);
    };
    if i.key.0 != CSUM_ID || i.key.1 != EXTENT_CSUM {
        return Ok(None);
    }
    if i.key.2 % sector != 0 || addr % sector != 0 || i.data.len() % width != 0 {
        return Err(EIO);
    }
    let n = (addr - i.key.2) / sector;
    if n >= (i.data.len() / width) as u64 {
        return Ok(None);
    }
    let at = n as usize * width;
    Ok(Some(&i.data[at..at + width]))
}
fn data_sum(t: &Tree, addr: u64, sector: u64, width: usize) -> Result<&[u8]> {
    sector_sum(t, addr, sector, width)?.ok_or(EIO)
}
impl Volume {
    pub(super) fn read_data_sector(&self, inode: &[u8], addr: u64, buf: &mut [u8]) -> Result<()> {
        let expected = if u64at(inode, 64) & 1 == 0 {
            Some(data_sum(
                &self.t.cs,
                addr,
                self.d.sector as u64,
                self.d.csum.size(),
            )?)
        } else {
            None
        };
        self.d
            .read_checked(addr, buf, None, expected.is_some(), |p| {
                expected.is_none_or(|c| self.d.csum.matches(p, c))
            })
    }
    pub fn read_file(&self, ino: u64, off: u64, out: &mut [u8]) -> Result<usize> {
        let inode = self.inode(ino)?;
        if verity::enabled(inode) {
            return verity::read(self, ino, inode, off, out);
        }
        self.read_unverified(ino, inode, off, out)
    }

    pub(super) fn read_unverified(
        &self,
        ino: u64,
        inode: &[u8],
        off: u64,
        out: &mut [u8],
    ) -> Result<usize> {
        match u32at(inode, 52) & 0o170000 {
            0o100000 | 0o120000 => (),
            0o040000 => return Err(-21),
            _ => return Err(-6),
        }
        let size = u64at(inode, 16);
        let n = out
            .len()
            .min(usize::try_from(size.saturating_sub(off)).unwrap_or(usize::MAX));
        if n == 0 {
            return Ok(0);
        }
        out[..n].fill(0);
        let end = off + n as u64;
        let sector = self.d.sector as u64;
        let mut buf = Bytes::zeros(self.d.sector)?;
        let mut index = self
            .t
            .fs
            .items
            .partition_point(|i| i.key < Key(ino, FILE_EXTENT, off));
        if index > 0
            && self.t.fs.items[index - 1].key.0 == ino
            && self.t.fs.items[index - 1].key.1 == FILE_EXTENT
        {
            index -= 1;
        }
        for i in &self.t.fs.items[index..] {
            if i.key.0 != ino || i.key.1 != FILE_EXTENT || i.key.2 >= end {
                break;
            }
            let e = Extent::parse(&i.data)?;
            let mut pos = i.key.2.max(off);
            let stop = i.key.2.checked_add(e.len).ok_or(EIO)?.min(end);
            if pos >= stop || e.kind == 2 || (e.kind == 1 && e.disk == 0) {
                continue;
            }
            if e.compression != 0 {
                // Linux can compress an entire last sector into an inline item
                // whose ram_bytes records only the bytes visible in the file.
                let capacity = if e.kind == 0 {
                    (e.ram as usize).next_multiple_of(self.d.sector)
                } else {
                    e.ram as usize
                };
                let mut output = Bytes::zeros(capacity)?;
                let input;
                let encoded = if e.kind == 0 {
                    e.data
                } else {
                    if e.disk_len % sector != 0 {
                        return Err(EIO);
                    }
                    let mut raw = Bytes::zeros(e.disk_len as usize)?;
                    for (n, block) in raw.chunks_exact_mut(self.d.sector).enumerate() {
                        let addr = e.disk + n as u64 * sector;
                        self.read_data_sector(inode, addr, block)?;
                    }
                    input = raw;
                    &input[..]
                };
                let decoded =
                    compression::decode(e.compression, encoded, &mut output, self.d.sector)?;
                // mkfs may omit the zero padding beyond a file's last byte.
                if (e.kind == 0 && decoded < e.ram as usize)
                    || (e.kind != 0
                        && (decoded == 0
                            || decoded.next_multiple_of(self.d.sector) != output.len()))
                {
                    return Err(EIO);
                }
                let start = (e.offset + (pos - i.key.2)) as usize;
                let n = (stop - pos) as usize;
                out[(pos - off) as usize..(stop - off) as usize]
                    .copy_from_slice(&output[start..start + n]);
                continue;
            }
            if e.kind == 0 {
                out[(pos - off) as usize..(stop - off) as usize]
                    .copy_from_slice(&e.data[(pos - i.key.2) as usize..(stop - i.key.2) as usize]);
                continue;
            }
            while pos < stop {
                let addr = e.disk + e.offset + (pos - i.key.2);
                let align = addr & !(sector - 1);
                let within = (addr - align) as usize;
                let chunk = ((stop - pos) as usize).min(self.d.sector - within);
                self.read_data_sector(inode, align, &mut buf)?;
                let dst = (pos - off) as usize;
                out[dst..dst + chunk].copy_from_slice(&buf[within..within + chunk]);
                pos += chunk as u64;
            }
        }
        Ok(n)
    }
}
pub(super) fn remove_sums(
    t: &mut Tree,
    addr: u64,
    len: u64,
    sector: u64,
    width: usize,
) -> Result<()> {
    let end = addr.checked_add(len).ok_or(EIO)?;
    // A partly initialized preallocation has checksums only for the written
    // sectors. The final reference can be an unwritten part of the extent.
    let key = Key(CSUM_ID, EXTENT_CSUM, addr);
    let mut pos = t.items.partition_point(|i| i.key < key);
    if pos > 0 && t.items[pos - 1].key.0 == CSUM_ID && t.items[pos - 1].key.1 == EXTENT_CSUM {
        pos -= 1;
    }
    while let Some(item) = t.items.get(pos) {
        let key = item.key;
        if key.0 != CSUM_ID || key.1 != EXTENT_CSUM || key.2 >= end {
            break;
        }
        if key.2 % sector != 0 || item.data.is_empty() || item.data.len() % width != 0 {
            return Err(EIO);
        }
        let span = (item.data.len() as u64 / width as u64)
            .checked_mul(sector)
            .ok_or(EIO)?;
        let stop = key.2.checked_add(span).ok_or(EIO)?;
        if stop <= addr {
            pos += 1;
            continue;
        }
        let old = t.items.remove(pos);
        if key.2 < addr {
            let prefix = ((addr - key.2) / sector) as usize * width;
            t.add(key, Bytes::from_slice(&old.data[..prefix])?)?;
            pos += 1;
        }
        if stop > end {
            let suffix = ((end - key.2) / sector) as usize * width;
            t.add(
                Key(CSUM_ID, EXTENT_CSUM, end),
                Bytes::from_slice(&old.data[suffix..])?,
            )?;
            break;
        }
    }
    Ok(())
}
impl Transaction {
    fn mark_compression(&mut self, kind: u8) {
        let feature = match kind {
            2 => 1 << 3,
            3 => 1 << 4,
            _ => 0,
        };
        let flags = u64at(&self.disk.sb, 188);
        put64(&mut self.disk.sb, 188, flags | feature);
    }

    pub(super) fn extent_reference(fsid: u64, file: Key, e: &Extent<'_>) -> backref::DataRef {
        backref::DataRef {
            root: fsid,
            ino: file.0,
            offset: file.2.wrapping_sub(e.offset),
        }
    }
    pub fn clone_data_refs(&mut self, fsid: u64, fs: &Tree) -> Result<()> {
        for item in fs.items.iter().filter(|i| i.key.1 == FILE_EXTENT) {
            let e = Extent::parse(&item.data)?;
            if e.disk != 0 {
                backref::change(
                    &mut self.trees.ext,
                    Key(e.disk, 168, e.disk_len),
                    Self::extent_reference(fsid, item.key, &e),
                    true,
                )?;
            }
        }
        Ok(())
    }
    // Only persist an orphan if a later mount can complete its deletion.
    pub fn check_orphan_extents(&self, ino: u64) -> Result<()> {
        let first = self
            .trees
            .fs
            .items
            .partition_point(|i| i.key < Key(ino, FILE_EXTENT, 0));
        for i in self.trees.fs.items[first..]
            .iter()
            .take_while(|i| i.key.0 == ino && i.key.1 == FILE_EXTENT)
        {
            let e = Extent::parse(&i.data)?;
            if e.disk != 0 {
                backref::check(
                    &self.trees.ext,
                    Key(e.disk, 168, e.disk_len),
                    Self::extent_reference(self.fsid, i.key, &e),
                )?;
            }
        }
        Ok(())
    }
    pub(super) fn release_data(&mut self, v: &Volume, key: Key) -> Result<()> {
        let item = self.trees.fs.take(key)?;
        let e = Extent::parse(&item)?;
        if e.kind == 0 || e.disk == 0 {
            return Ok(());
        }
        if !backref::change(
            &mut self.trees.ext,
            Key(e.disk, 168, e.disk_len),
            Self::extent_reference(self.fsid, key, &e),
            false,
        )? {
            return Ok(());
        }
        self.disk.discard_extent_stripes(e.disk, e.disk_len)?;
        remove_sums(
            &mut self.trees.cs,
            e.disk,
            e.disk_len,
            v.d.sector as u64,
            v.d.csum.size(),
        )
    }
    pub fn drop_tree_data(&mut self, id: u64, fs: &Tree) -> Result<()> {
        for item in fs.items.iter().filter(|i| i.key.1 == FILE_EXTENT) {
            let e = Extent::parse(&item.data)?;
            if e.disk == 0 {
                continue;
            }
            let last = backref::change(
                &mut self.trees.ext,
                Key(e.disk, 168, e.disk_len),
                Self::extent_reference(id, item.key, &e),
                false,
            )?;
            if last {
                self.disk.discard_extent_stripes(e.disk, e.disk_len)?;
                remove_sums(
                    &mut self.trees.cs,
                    e.disk,
                    e.disk_len,
                    self.disk.sector as u64,
                    self.disk.csum.size(),
                )?;
            }
        }
        Ok(())
    }
    fn add_data(
        &mut self,
        v: &Volume,
        ino: u64,
        off: u64,
        bytes: &[u8],
        nodatasum: bool,
    ) -> Result<()> {
        let len = bytes.len() as u64;
        let policy = metadata::compression_policy(v, ino)?;
        let compressed = compression::encode(policy, bytes, v.d.sector, v.d.sector)?;
        let stored = compressed.as_deref().unwrap_or(bytes);
        let kind = if compressed.is_some() { policy.kind } else { 0 };
        self.store_extent(v, ino, off, stored, kind, len, 0, len, nodatasum)
    }
    /// The checksum policy belongs to the inode, while checksums describe physical
    /// sectors. Give this inode private extents before publishing a new policy.
    pub(super) fn convert_data_policy(&mut self, v: &Volume, ino: u64, nodatasum: bool) -> Result<()> {
        let sector = v.d.sector as u64;
        let size = u64at(v.inode(ino)?, 16);
        const CHUNK: usize = 65536;
        let mut buf = Bytes::new();
        for item in reflink::mappings(&v.t.fs, ino) {
            let extent = Extent::parse(&item.data)?;
            if extent.disk == 0 {
                // Inline bytes live in a checksummed metadata block. Holes have no sectors.
                continue;
            }
            let mut pos = item.key.2;
            let end = pos.checked_add(extent.len).ok_or(EIO)?;
            if pos % sector != 0 || end % sector != 0 {
                return Err(EIO);
            }
            self.release_data(v, item.key)?;
            while pos < end {
                let len = (end - pos).min(CHUNK as u64);
                if extent.kind == 2 {
                    self.record_extent(ino, pos, 2, 0, len, 0, len, len)?;
                } else {
                    if buf.is_empty() {
                        buf = Bytes::zeros(CHUNK)?;
                    }
                    let data = &mut buf[..len as usize];
                    let used = v.read_file(ino, pos, data)?;
                    if used as u64 != size.saturating_sub(pos).min(len) {
                        return Err(EIO);
                    }
                    data[used..].fill(0);
                    self.store_extent(v, ino, pos, data, 0, len, 0, len, nodatasum)?;
                }
                pos += len;
            }
        }
        Ok(())
    }
    fn store_extent(
        &mut self,
        v: &Volume,
        ino: u64,
        off: u64,
        stored: &[u8],
        kind: u8,
        ram: u64,
        within: u64,
        len: u64,
        nodatasum: bool,
    ) -> Result<()> {
        let disk_len = stored.len() as u64;
        let disk = self.record_extent(ino, off, 1, kind, ram, within, len, disk_len)?;
        if !nodatasum {
            self.add_sums(v, disk, stored)?;
        }
        self.disk.write(disk, stored)
    }
    fn add_sums(&mut self, v: &Volume, disk: u64, stored: &[u8]) -> Result<()> {
        let width = v.d.csum.size();
        let mut sums = Bytes::zeros(stored.len() / v.d.sector * width)?;
        for (k, p) in stored.chunks_exact(v.d.sector).enumerate() {
            v.d.csum.digest(p, &mut sums[k * width..(k + 1) * width]);
        }
        self.trees.cs.add(Key(CSUM_ID, EXTENT_CSUM, disk), sums)
    }
    fn record_extent(
        &mut self,
        ino: u64,
        off: u64,
        ty: u8,
        kind: u8,
        ram: u64,
        within: u64,
        len: u64,
        disk_len: u64,
    ) -> Result<u64> {
        let disk = self.reserve_data(disk_len)?;
        self.disk.record_stripes(disk, disk_len)?;
        let mut file = Bytes::zeros(53)?;
        put64(&mut file, 0, self.gen);
        put64(&mut file, 8, ram);
        file[16] = kind;
        if kind != 0 {
            self.mark_compression(kind);
        }
        file[20] = ty;
        put64(&mut file, 21, disk);
        put64(&mut file, 29, disk_len);
        put64(&mut file, 37, within);
        put64(&mut file, 45, len);
        self.trees.fs.add(Key(ino, FILE_EXTENT, off), file)?;
        self.add_extent_ref(
            Key(disk, 168, disk_len),
            backref::DataRef {
                root: self.fsid,
                ino,
                offset: off.wrapping_sub(within),
            },
        )?;
        Ok(disk)
    }
    pub(super) fn add_extent_ref(&mut self, key: Key, reference: backref::DataRef) -> Result<()> {
        let simple = quota::simple(self.trees.quota.as_ref())?;
        let start = if simple { 33 } else { 24 };
        let mut back = Bytes::zeros(start + 29)?;
        put64(&mut back, 0, 1);
        put64(&mut back, 8, self.gen);
        put64(&mut back, 16, 1);
        if simple {
            back[24] = backref::OWNER_REF;
            put64(&mut back, 25, reference.root);
        }
        back[start] = 178;
        put64(&mut back, start + 1, reference.root);
        put64(&mut back, start + 9, reference.ino);
        put64(&mut back, start + 17, reference.offset);
        put32(&mut back, start + 25, 1);
        self.trees.ext.add(key, back)
    }
    fn fill_holes(&mut self, ino: u64, size: u64, sector: u64) -> Result<()> {
        let fs = &mut self.trees.fs;
        let start = fs
            .items
            .partition_point(|i| i.key < Key(ino, FILE_EXTENT, 0));
        let mut gaps = List::new();
        let mut end = 0;
        for item in fs.items[start..]
            .iter()
            .take_while(|i| i.key.0 == ino && i.key.1 == FILE_EXTENT)
        {
            let extent = Extent::parse(&item.data)?;
            if extent.kind == 0 {
                return Ok(());
            }
            if item.key.2 < end {
                return Err(EIO);
            }
            if item.key.2 > end {
                gaps.push((end, item.key.2 - end))?;
            }
            end = item.key.2.checked_add(extent.len).ok_or(EIO)?;
        }
        let stop = size.next_multiple_of(sector);
        if end < stop {
            gaps.push((end, stop - end))?;
        }
        for &(offset, len) in gaps.iter() {
            let mut hole = Bytes::zeros(53)?;
            put64(&mut hole, 0, self.gen);
            put64(&mut hole, 8, len);
            hole[20] = 1;
            put64(&mut hole, 45, len);
            fs.add(Key(ino, FILE_EXTENT, offset), hole)?;
        }
        Ok(())
    }

    fn release_overlapped_extents(
        &mut self,
        v: &Volume,
        ino: u64,
        size: u64,
        sector: u64,
        has_input: bool,
        nodatasum: bool,
        start: &mut u64,
        stop: &mut u64,
    ) -> Result<(u64, u64)> {
        let mut removed = 0u64;
        let mut added = 0u64;
        let first = v.t.fs.items.partition_point(|i| i.key < Key(ino, FILE_EXTENT, 0));
        for i in v.t.fs.items[first..]
            .iter()
            .take_while(|i| i.key.0 == ino && i.key.1 == FILE_EXTENT)
        {
            let e = Extent::parse(&i.data)?;
            if e.kind == 1 && e.disk == 0 {
                self.trees.fs.take(i.key)?;
                continue;
            }
            let last = i.key.2.checked_add(e.len).ok_or(EIO)?;
            let promote = e.kind == 0 && size > e.len;
            if !promote && (last <= *start || (has_input && i.key.2 >= *stop)) {
                continue;
            }
            self.release_data(v, i.key)?;
            if e.kind == 0 || e.disk != 0 {
                removed = removed.checked_add(e.len).ok_or(EIO)?;
            }
            if promote && last <= *start && i.key.2 == 0 {
                let mut page = Bytes::zeros(v.d.sector)?;
                if e.len > page.len() as u64 {
                    return Err(EIO);
                }
                v.read_file(ino, 0, &mut page)?;
                self.add_data(v, ino, 0, &page, nodatasum)?;
                added += sector;
            } else {
                *start = (*start).min(i.key.2);
                *stop = (*stop).max(last.min(size).next_multiple_of(sector));
            }
        }
        Ok((removed, added))
    }

    fn write_inline_extent(
        &mut self,
        v: &Volume,
        ino: u64,
        off: u64,
        size: u64,
        input: Option<&[u8]>,
    ) -> Result<u64> {
        let mut inline = Bytes::zeros(21 + size as usize)?;
        put64(&mut inline, 0, self.gen);
        put64(&mut inline, 8, size);
        v.read_file(ino, 0, &mut inline[21..])?;
        if let Some(data) = input {
            inline[21 + off as usize..]
                .get_mut(..data.len())
                .ok_or(EIO)?
                .copy_from_slice(data);
        }
        let policy = metadata::compression_policy(v, ino)?;
        if policy.kind != 0 {
            if let Some(bytes) = compression::encode(policy, &inline[21..], 1, v.d.sector)? {
                inline[16] = policy.kind;
                inline[21..21 + bytes.len()].copy_from_slice(&bytes);
                inline.truncate(21 + bytes.len());
                self.mark_compression(policy.kind);
            }
        }
        self.trees.fs.add(Key(ino, FILE_EXTENT, 0), inline)?;
        Ok(size)
    }

    fn write_regular_extents(
        &mut self,
        v: &Volume,
        ino: u64,
        off: u64,
        end: u64,
        size: u64,
        mut start: u64,
        stop: u64,
        input: Option<&[u8]>,
        nodatasum: bool,
    ) -> Result<u64> {
        let mut added = 0u64;
        while start < stop {
            let len = (stop - start).min(65536) as usize;
            let mut buf = Bytes::zeros(len)?;
            let live = (size - start).min(len as u64) as usize;
            v.read_file(ino, start, &mut buf[..live])?;
            if let Some(data) = input {
                let lo = off.max(start);
                let hi = end.min(start + len as u64);
                if lo < hi {
                    buf[(lo - start) as usize..(hi - start) as usize]
                        .copy_from_slice(&data[(lo - off) as usize..(hi - off) as usize]);
                }
            }
            self.add_data(v, ino, start, &buf, nodatasum)?;
            added += len as u64;
            start += len as u64;
        }
        Ok(added)
    }

    // None means truncate. The old tree remains readable while assembling
    // replacement data, including a partially overwritten first/last sector.
    pub fn change_file(
        &mut self,
        v: &Volume,
        ino: u64,
        off: u64,
        input: Option<&[u8]>,
        now: u64,
    ) -> Result<()> {
        let inode = v.inode(ino)?;
        if u32at(inode, 52) & 0o170000 != 0o100000 {
            return Err(-21);
        }
        let flags = u64at(inode, 64);
        if flags & ((1 << 2) | (1 << 6) | (1 << 7) | (1u64 << 32)) != 0 {
            return Err(-1);
        }
        let old = u64at(inode, 16);
        let end = off.checked_add(input.map_or(0, |p| p.len() as u64)).ok_or(-27)?;
        let size = if input.is_some() { old.max(end) } else { off };
        if size > i64::MAX as u64 {
            return Err(-27);
        }
        if let Some(data) = input {
            if (flags & (NODATACOW | PREALLOC) != 0 || off > old)
                && self.write_allocated(v, ino, off, data, now)?
            {
                return Ok(());
            }
        } else if size > old && self.write_allocated(v, ino, size, &[], now)? {
            return Ok(());
        }
        let sector = v.d.sector as u64;
        let mut start = off & !(sector - 1);
        let mut stop = if input.is_some() { end.next_multiple_of(sector) } else { start };
        let nodatasum = flags & 1 != 0;
        let explicit_holes = u64at(&v.d.sb, 188) & (1 << 9) == 0;
        let (removed, mut added) = self.release_overlapped_extents(
            v, ino, size, sector, input.is_some(), nodatasum, &mut start, &mut stop,
        )?;
        stop = stop.min(size.next_multiple_of(sector));
        added += if start == 0 && size > 0 && size <= 2048 && stop > 0 {
            self.write_inline_extent(v, ino, off, size, input)?
        } else {
            self.write_regular_extents(v, ino, off, end, size, start, stop, input, nodatasum)?
        };
        if explicit_holes {
            self.fill_holes(ino, size, sector)?;
        }
        let p = self.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        let nbytes = u64at(p, 24)
            .checked_sub(removed)
            .and_then(|x| x.checked_add(added))
            .ok_or(EIO)?;
        put64(p, 16, size);
        put64(p, 24, nbytes);
        touch(p, self.gen, now);
        Ok(())
    }
    pub fn purge(&mut self, v: &Volume, ino: u64) -> Result<()> {
        self.trees.fs.require(Key(ino, INODE_ITEM, 0), 160)?;
        let pos = self.trees.fs.items.partition_point(|i| i.key.0 < ino);
        while self.trees.fs.items.get(pos).is_some_and(|i| i.key.0 == ino) {
            let key = self.trees.fs.items[pos].key;
            if key.1 == FILE_EXTENT {
                self.release_data(v, key)?;
            } else {
                self.trees.fs.take(key)?;
            }
        }
        Ok(())
    }
}

impl Transaction {
    pub fn drop_leaf_data(&mut self, items: &[Entry], leaf: &LeafRange) -> Result<()> {
        let (key, _) = metadata_entry(
            &self.trees.ext,
            Block {
                addr: leaf.addr,
                level: 0,
            },
        )?;
        let flags = u64at(self.trees.ext.require(key, 24)?, 16);
        for item in items.iter().filter(|i| i.key.1 == FILE_EXTENT) {
            let e = Extent::parse(&item.data)?;
            if e.disk == 0 {
                continue;
            }
            let extent = Key(e.disk, 168, e.disk_len);
            if flags & (1 << 8) != 0 {
                backref::drop_leaf(&mut self.trees.ext, extent, leaf.addr)?;
            } else if backref::change(
                &mut self.trees.ext,
                extent,
                Self::extent_reference(leaf.owner, item.key, &e),
                false,
            )? {
                // A new private leaf must already reference the same data.
                return Err(EIO);
            }
        }
        Ok(())
    }
}
