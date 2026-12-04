//! Writeback into exclusive data extents and preallocations.
use super::*;

pub(in super::super) struct Overwrite {
    addr: u64,
    before: Bytes,
    after: Bytes,
}

pub(in super::super) fn apply_overwrites(
    d: &Disk,
    writes: &[Overwrite],
    failed: &mut bool,
) -> Result<()> {
    if writes.is_empty() {
        return Ok(());
    }
    let mut started = 0;
    let result = (|| {
        for w in writes {
            started += 1;
            d.write(w.addr, &w.after)?;
        }
        d.flush()
    })();
    if result.is_err() {
        // A mirror can fail after another copy has already been written.
        for w in writes[..started].iter().rev() {
            if d.write(w.addr, &w.before).is_err() {
                *failed = true;
            }
        }
        if d.flush().is_err() {
            *failed = true;
        }
    }
    result
}

struct WriteRange<'a> {
    ino: u64,
    flags: u64,
    off: u64,
    end: u64,
    old_size: u64,
    last_snapshot: u64,
    data: &'a [u8],
}

impl WriteRange<'_> {
    // Bytes after the old EOF can contain an unexposed tail from a clone.
    fn overlay(&self, pos: u64, buf: &mut [u8]) {
        let live = self.old_size.saturating_sub(pos).min(buf.len() as u64) as usize;
        buf[live..].fill(0);
        let lo = self.off.max(pos);
        let hi = self.end.min(pos + buf.len() as u64);
        if lo < hi {
            buf[(lo - pos) as usize..(hi - pos) as usize]
                .copy_from_slice(&self.data[(lo - self.off) as usize..(hi - self.off) as usize]);
        }
    }

    fn cow(&self, tx: &mut Transaction, v: &Volume, mut pos: u64, stop: u64) -> Result<()> {
        while pos < stop {
            let len = (stop - pos).min(65536) as usize;
            let mut buf = Bytes::zeros(len)?;
            v.read_file(self.ino, pos, &mut buf)?;
            self.overlay(pos, &mut buf);
            tx.add_data(v, self.ino, pos, &buf, self.flags & NODATASUM != 0)?;
            pos += len as u64;
        }
        Ok(())
    }

    fn can_reuse(
        &self,
        tx: &Transaction,
        v: &Volume,
        item: &Entry,
        e: &Extent,
        lo: u64,
        hi: u64,
    ) -> Result<bool> {
        if v.d.zone_size != 0
            || e.disk == 0
            || e.compression != 0
            || (e.kind == 1 && self.flags & (NODATACOW | NODATASUM) != (NODATACOW | NODATASUM))
            || u64at(&item.data, 0) <= self.last_snapshot
        {
            return Ok(false);
        }
        let addr = e.disk + e.offset + (lo - item.key.2);
        let stop = addr.checked_add(hi - lo).ok_or(EIO)?;
        let sector = v.d.sector as u64;
        if addr % sector != 0 || e.len % sector != 0 || e.offset % sector != 0 {
            return Err(EIO);
        }
        // Keep committed parity rows intact until their replacement superblock
        // is durable, including rows with unchecksummed neighbours.
        let c = *v.d.mapping(addr, v.d.sector)?;
        if c.parity() != 0 || c.flags & remap::REMAPPED != 0 || stop > c.start + c.len {
            return Ok(false);
        }
        // Linux preallocations may have no physical stripe record until written.
        // Allocate fresh space for that case, respecting displaced replica pins.
        if !v.d.stripes_cover(c, addr, stop) {
            return Ok(false);
        }
        let extent = Key(e.disk, 168, e.disk_len);
        let reference = Transaction::extent_reference(tx.fsid, item.key, e);
        // The committed tree still has readers. The prepared tree also counts
        // references from Linux snapshots that used to share metadata leaves.
        if !backref::exclusive(&v.t.ext, extent, reference)?
            || !backref::exclusive(&tx.trees.ext, extent, reference)?
        {
            return Ok(false);
        }
        for at in (addr..stop).step_by(v.d.sector) {
            if sector_sum(&v.t.cs, at, sector, v.d.csum.size())?.is_some() {
                return Ok(false);
            }
        }
        Ok(true)
    }

    fn reuse(
        &self,
        tx: &mut Transaction,
        v: &Volume,
        mut pos: u64,
        stop: u64,
        mut addr: u64,
        prealloc: bool,
    ) -> Result<()> {
        while pos < stop {
            let len = (stop - pos).min(65536) as usize;
            if prealloc {
                let mut buf = Bytes::zeros(len)?;
                self.overlay(pos, &mut buf);
                if self.flags & NODATASUM == 0 {
                    tx.add_sums(v, addr, &buf)?;
                }
                // The committed mapping reads as zeros until the new metadata is published.
                tx.disk.write(addr, &buf)?;
            } else {
                let mut before = Bytes::zeros(len)?;
                v.d.read_checked(addr, &mut before, None, false, |_| true)?;
                let mut after = Bytes::from_slice(&before)?;
                self.overlay(pos, &mut after);
                tx.overwrites.push(Overwrite {
                    addr,
                    before,
                    after,
                })?;
            }
            pos += len as u64;
            addr += len as u64;
        }
        Ok(())
    }
}

impl Transaction {
    // Acquire the surviving references before dropping the original. The middle
    // piece of an exclusive preallocation becomes a regular initialized extent.
    fn split_write_extent(
        &mut self,
        v: &Volume,
        item: &Entry,
        e: &Extent,
        lo: u64,
        hi: u64,
        initialized: bool,
    ) -> Result<()> {
        let start = item.key.2;
        let mut pieces = List::new();
        if e.disk != 0 {
            for (a, b, middle) in [
                (start, lo, false),
                (lo, hi, true),
                (hi, start + e.len, false),
            ] {
                if a == b || (middle && !initialized) {
                    continue;
                }
                let key = Key(item.key.0, FILE_EXTENT, a);
                let mut piece = reflink::piece(item, key, a, b)?;
                if middle {
                    piece.data[20] = 1;
                    put64(&mut piece.data, 0, self.gen);
                }
                let extent = Extent::parse(&piece.data)?;
                backref::change(
                    &mut self.trees.ext,
                    Key(e.disk, 168, e.disk_len),
                    Self::extent_reference(self.fsid, key, &extent),
                    true,
                )?;
                pieces.push(piece)?;
            }
        }
        self.release_data(v, item.key)?;
        while !pieces.is_empty() {
            let piece = pieces.remove(pieces.len() - 1);
            self.trees.fs.add(piece.key, piece.data)?;
        }
        Ok(())
    }

    pub(super) fn write_allocated(
        &mut self,
        v: &Volume,
        ino: u64,
        off: u64,
        data: &[u8],
        now: u64,
    ) -> Result<bool> {
        let inode = v.inode(ino)?;
        let old_size = u64at(inode, 16);
        let sector = v.d.sector as u64;
        let end = off.checked_add(data.len() as u64).ok_or(-27)?;
        let stop = end.next_multiple_of(sector);
        // Truncate growth exposes zeros in existing mappings. It neither writes
        // the final sector of a hole nor initializes an intervening preallocation.
        let first = if data.is_empty() { stop } else { off & !(sector - 1) };
        let mut pos = off.min(old_size) & !(sector - 1);
        let mut items = reflink::mappings(&v.t.fs, ino).peekable();
        if items.peek().is_none_or(|i| i.data.get(20) == Some(&0)) {
            return Ok(false);
        }
        let write = WriteRange {
            ino,
            off,
            end,
            data,
            old_size,
            flags: u64at(inode, 64),
            last_snapshot: u64at(subvolume::fs_item(&v.t.root, self.fsid)?, 200),
        };
        for item in items.take_while(|i| i.key.2 < stop) {
            let e = Extent::parse(&item.data)?;
            let start = item.key.2;
            let last = start.checked_add(e.len).ok_or(EIO)?;
            if last <= pos {
                continue;
            }
            if e.kind == 0 || start % sector != 0 || last % sector != 0 {
                return Err(EIO);
            }
            write.cow(self, v, pos.max(first), start)?;
            let mut lo = pos.max(start);
            let hi = stop.min(last);
            if e.disk == 0 || e.kind == 2 {
                lo = lo.max(first);
            }
            if lo < hi {
                let reuse = write.can_reuse(self, v, item, &e, lo, hi)?;
                if !reuse || e.kind == 2 {
                    self.split_write_extent(v, item, &e, lo, hi, reuse)?;
                }
                if reuse {
                    write.reuse(
                        self,
                        v,
                        lo,
                        hi,
                        e.disk + e.offset + (lo - start),
                        e.kind == 2,
                    )?;
                } else {
                    write.cow(self, v, lo, hi)?;
                }
            }
            pos = hi;
        }
        write.cow(self, v, pos.max(first), stop)?;
        let size = old_size.max(end);
        if u64at(&v.d.sb, 188) & (1 << 9) == 0 {
            self.fill_holes(ino, size, sector)?;
        }
        let mut bytes = 0u64;
        for item in reflink::mappings(&self.trees.fs, ino) {
            let e = Extent::parse(&item.data)?;
            if e.disk != 0 {
                bytes = bytes.checked_add(e.len).ok_or(EIO)?;
            }
        }
        let p = self.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        put64(p, 16, size);
        put64(p, 24, bytes);
        touch(p, self.gen, now);
        Ok(true)
    }
}
