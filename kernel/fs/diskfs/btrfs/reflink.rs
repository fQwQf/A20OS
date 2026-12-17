//! File-range cloning. A split extent keeps its physical address, encoding
//! and disk length. Only its file position, offset into the extent and visible
//! length change. New references are acquired before old mappings are removed.
use super::*;

pub(super) fn mappings(fs: &Tree, ino: u64) -> impl Iterator<Item = &Entry> {
    let first = fs
        .items
        .partition_point(|i| i.key < Key(ino, FILE_EXTENT, 0));
    fs.items[first..]
        .iter()
        .take_while(move |i| i.key.0 == ino && i.key.1 == FILE_EXTENT)
}

pub(crate) fn piece(item: &Entry, key: Key, start: u64, end: u64) -> Result<Entry> {
    let mut data = Bytes::from_slice(&item.data)?;
    let offset = u64at(&data, 37)
        .checked_add(start - item.key.2)
        .ok_or(EIO)?;
    put64(&mut data, 37, offset);
    put64(&mut data, 45, end - start);
    Ok(Entry { key, data })
}

struct Replacement {
    pieces: List<Entry>,
    pages: List<(u64, Bytes)>,
    inline: Option<Bytes>,
    encoded: Option<(Bytes, u8, u64, u64)>,
    file_size: Option<u64>,
    allocate: bool,
}
impl Replacement {
    fn new() -> Self {
        Self {
            pieces: List::new(),
            pages: List::new(),
            inline: None,
            encoded: None,
            file_size: None,
            allocate: false,
        }
    }
}
impl Volume {
    pub fn clone_range(
        &mut self,
        src_handle: u64,
        soff: u64,
        dst_handle: u64,
        doff: u64,
        length: u64,
        now: u64,
        drop_privs: bool,
    ) -> Result<()> {
        let dst = self.object(dst_handle)?;
        let src = self.enter(src_handle)?;
        let source = self.inode(src)?;
        if u32at(source, 52) & 0o170000 != 0o100000 {
            return Err(-21);
        }
        let source_flags = u64at(source, 64);
        let source_size = u64at(source, 16);
        if source_size > i64::MAX as u64 {
            return Err(EIO);
        }
        let available = source_size.checked_sub(soff).ok_or(-22)?;
        let len = if length == 0 { available } else { length };
        let sector = self.d.sector as u64;
        doff.checked_add(len)
            .filter(|&n| n <= i64::MAX as u64)
            .ok_or(-22)?;
        if len > available
            || (len != 0
                && (soff % sector != 0
                    || doff % sector != 0
                    || (len % sector != 0 && len != available)))
        {
            return Err(-22);
        }
        let span = len.next_multiple_of(sector);
        if len != 0 && self.object(src_handle)? == dst && doff < soff + span && soff < doff + span {
            return Err(-22);
        }

        let mut pieces = List::new();
        let mut inline_pages = List::new();
        let mut source_inline = None;
        for item in mappings(&self.t.fs, src).take_while(|i| i.key.2 < soff + span) {
            let e = Extent::parse(&item.data)?;
            let start = item.key.2.max(soff);
            let stop = item.key.2.checked_add(e.len).ok_or(EIO)?.min(soff + span);
            if start >= stop {
                continue;
            }
            let target = doff + (start - soff);
            if e.kind == 0 {
                if item.key.2 != 0 || e.len > sector {
                    return Err(EIO);
                }
                let mut data = Bytes::zeros(self.d.sector)?;
                self.read_file(src, start, &mut data)?;
                if target == 0 && len == e.len {
                    source_inline = Some(Bytes::from_slice(&item.data)?);
                }
                inline_pages.push((target, data))?;
            } else if e.disk != 0 {
                pieces.push(piece(item, Key(dst.ino, FILE_EXTENT, target), start, stop)?)?;
            }
        }
        self.replace_range(
            dst_handle,
            doff,
            len,
            Some(source_flags),
            Replacement {
                pieces,
                pages: inline_pages,
                inline: source_inline,
                ..Replacement::new()
            },
            now,
            drop_privs,
        )
    }

    fn collect_overlapped_extents(
        &self,
        ino: u64,
        doff: u64,
        stop: u64,
        old_size: u64,
        size: u64,
        rep: &mut Replacement,
    ) -> Result<List<Key>> {
        let sector = self.d.sector as u64;
        let mut remove = List::new();
        for item in mappings(&self.t.fs, ino) {
            let e = Extent::parse(&item.data)?;
            let start = item.key.2;
            let last = start.checked_add(e.len).ok_or(EIO)?;
            // When extending past a partial last sector, bytes beyond the old
            // EOF are not file data, even in a shared compressed extent.
            let cut = if size > old_size && doff > old_size && e.kind == 1 && e.disk != 0 {
                old_size & !(sector - 1)
            } else {
                doff
            };
            if e.kind == 0 && last <= doff {
                // Inline data cannot coexist with another extent or an implicit
                // trailing hole. Promote the old inline prefix when extending.
                if start != 0 || last > sector {
                    return Err(EIO);
                }
                let mut data = Bytes::zeros(self.d.sector)?;
                self.read_file(ino, 0, &mut data)?;
                rep.pages.push((0, data))?;
            } else if last <= cut || start >= stop {
                continue;
            } else if e.disk != 0 {
                if start < cut {
                    rep.pieces.push(piece(item, item.key, start, cut)?)?;
                }
                if cut < old_size && old_size < doff && start <= cut && cut < last {
                    let mut data = Bytes::zeros(self.d.sector)?;
                    self.read_file(ino, cut, &mut data)?;
                    rep.pages.push((cut, data))?;
                }
                if stop < last {
                    rep.pieces.push(piece(item, Key(ino, FILE_EXTENT, stop), stop, last)?)?;
                }
            }
            remove.push(item.key)?;
        }
        Ok(remove)
    }

    fn apply_extent_replacements(
        &mut self,
        ino: u64,
        doff: u64,
        len: u64,
        size: u64,
        flags: u64,
        mut rep: Replacement,
        remove: List<Key>,
        now: u64,
        drop_privs: bool,
    ) -> Result<()> {
        let sector = self.d.sector as u64;
        let span = len.next_multiple_of(sector);
        let nodatasum = flags & 1 != 0;
        let mut tx = Transaction::begin(self)?;
        for item in rep.pieces.iter_mut() {
            put64(&mut item.data, 0, tx.gen);
            let e = Extent::parse(&item.data)?;
            backref::change(
                &mut tx.trees.ext,
                Key(e.disk, 168, e.disk_len),
                Transaction::extent_reference(tx.fsid, item.key, &e),
                true,
            )?;
        }
        for &key in remove.iter() {
            tx.release_data(self, key)?;
        }
        while !rep.pieces.is_empty() {
            let item = rep.pieces.remove(rep.pieces.len() - 1);
            tx.trees.fs.add(item.key, item.data)?;
        }
        // A complete inline clone can keep its encoding in the destination
        // leaf if no retained allocation (including one beyond EOF) coexists.
        if let Some(mut data) =
            rep.inline.filter(|_| size == len && mappings(&tx.trees.fs, ino).next().is_none())
        {
            put64(&mut data, 0, tx.gen);
            tx.trees.fs.add(Key(ino, FILE_EXTENT, 0), data)?;
        } else {
            for (pos, data) in rep.pages.iter() {
                tx.add_data(self, ino, *pos, data, nodatasum)?;
            }
        }
        if let Some((data, kind, ram, within)) = rep.encoded {
            tx.store_extent(self, ino, doff, &data, kind, ram, within, span, nodatasum)?;
        }
        if rep.allocate {
            tx.allocate_holes(ino, doff, doff + span)?;
        }
        if u64at(&tx.disk.sb, 188) & (1 << 9) == 0 {
            tx.fill_holes(ino, size, sector)?;
        }
        let mut bytes = 0u64;
        let mut has_prealloc = false;
        for item in mappings(&tx.trees.fs, ino) {
            let e = Extent::parse(&item.data)?;
            has_prealloc |= e.kind == 2;
            if e.disk != 0 || e.kind == 0 {
                bytes = bytes.checked_add(e.len).ok_or(EIO)?;
            }
        }
        match tx.xchange(ino, b"security.capability", None, 0, now) {
            Ok(()) | Err(-61) => (),
            Err(e) => return Err(e),
        }
        let inode = tx.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        put64(inode, 16, size);
        put64(inode, 24, bytes);
        if has_prealloc {
            put64(inode, 64, flags | (1 << 4));
        }
        if drop_privs {
            let mode = u32at(inode, 52);
            let mask = 0o4000 | if mode & 0o010 != 0 { 0o2000 } else { 0 };
            put32(inode, 52, mode & !mask);
        }
        touch(inode, tx.gen, now);
        tx.commit(self)
    }

    fn replace_range(
        &mut self,
        dst_handle: u64,
        doff: u64,
        len: u64,
        source_flags: Option<u64>,
        mut rep: Replacement,
        now: u64,
        drop_privs: bool,
    ) -> Result<()> {
        let end = doff
            .checked_add(len)
            .filter(|&v| v <= i64::MAX as u64)
            .ok_or(-27)?;
        let sector = self.d.sector as u64;
        let span = len.next_multiple_of(sector);
        let ino = self.enter(dst_handle)?;
        let destination = self.inode(ino)?;
        if u32at(destination, 52) & 0o170000 != 0o100000 {
            return Err(-21);
        }
        let flags = u64at(destination, 64);
        if flags & ((1 << 2) | (1 << 6) | (1 << 7) | (1u64 << 32)) != 0 {
            return Err(-1);
        }
        if source_flags.is_some_and(|f| (f ^ flags) & 1 != 0) {
            return Err(-22);
        }
        if self.readonly || self.subvol_readonly {
            return Err(-30);
        }
        let old_size = u64at(destination, 16);
        if len == 0 {
            return Ok(());
        }
        if len % sector != 0 && end < old_size {
            return Err(-22);
        }
        let size = rep.file_size.unwrap_or_else(|| old_size.max(end));
        let remove = self.collect_overlapped_extents(ino, doff, doff + span, old_size, size, &mut rep)?;
        self.apply_extent_replacements(ino, doff, len, size, flags, rep, remove, now, drop_privs)
    }
}

#[no_mangle]
pub extern "C" fn a20_btrfs_clone(
    v: &mut Volume,
    src: u64,
    soff: u64,
    dst: u64,
    doff: u64,
    len: u64,
    now: u64,
    drop_privs: i32,
) -> i32 {
    result(v.clone_range(src, soff, dst, doff, len, now, drop_privs != 0))
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_encoded_write(
    v: &mut Volume,
    handle: u64,
    offset: u64,
    file_len: u64,
    ram: u64,
    within: u64,
    compression: u32,
    input: *const u8,
    n: usize,
    now: u64,
    drop_privs: i32,
) -> i32 {
    result((|| {
        let sector = v.d.sector as u64;
        if ram == 0
            || ram > compression::UNIT as u64
            || n == 0
            || n > compression::UNIT
            || file_len == 0
            || within >= ram
            || file_len > ram - within
            || offset % sector != 0
            || within % sector != 0
        {
            return Err(-22);
        }
        let kind = match compression {
            1 => 1,
            2 => 3,
            3..=7 if 4096u64 << (compression - 3) == sector => 2,
            _ => return Err(UNSUPPORTED),
        };
        let raw = slice::from_raw_parts(input, n);
        let padded_ram = ram.next_multiple_of(sector);
        let mut decoded = Bytes::zeros(padded_ram as usize)?;
        let decoded_size = compression::decode(kind, raw, &mut decoded, sector as usize)?;
        if decoded_size == 0
            || decoded_size.next_multiple_of(sector as usize) != padded_ram as usize
        {
            return Err(EIO);
        }
        let mut stored = Bytes::zeros(n.next_multiple_of(sector as usize))?;
        stored[..n].copy_from_slice(raw);
        v.replace_range(
            handle,
            offset,
            file_len,
            None,
            Replacement {
                encoded: Some((stored, kind, padded_ram, within)),
                ..Replacement::new()
            },
            now,
            drop_privs != 0,
        )
    })())
}

impl Transaction {
    fn allocate_holes(&mut self, ino: u64, start: u64, end: u64) -> Result<()> {
        let mut at = start;
        let mut gaps = List::new();
        for i in mappings(&self.trees.fs, ino) {
            let e = Extent::parse(&i.data)?;
            if e.disk == 0 && e.kind != 0 {
                continue;
            }
            if i.key.2 >= end {
                break;
            }
            if i.key.2 > at {
                gaps.push((at, i.key.2))?;
            }
            at = at.max(i.key.2.checked_add(e.len).ok_or(EIO)?);
        }
        if at < end {
            gaps.push((at, end))?;
        }
        for &(mut off, last) in gaps.iter() {
            while off < last {
                let len = (last - off).min(1 << 20);
                self.record_extent(ino, off, 2, 0, len, 0, len, len)?;
                off += len;
            }
        }
        Ok(())
    }
}

impl Volume {
    pub fn fallocate(
        &mut self,
        handle: u64,
        mode: u32,
        offset: u64,
        len: u64,
        now: u64,
        drop_privs: bool,
    ) -> Result<()> {
        if self.d.zone_size != 0 || !matches!(mode, 0 | 1 | 3 | 16 | 17) {
            return Err(UNSUPPORTED);
        }
        if len == 0 {
            return Err(-22);
        }
        let ino = self.enter(handle)?;
        let old = u64at(self.inode(ino)?, 16);
        let end = offset
            .checked_add(len)
            .filter(|&n| n <= i64::MAX as u64)
            .ok_or(-27)?;
        let sector = self.d.sector as u64;
        let first = offset & !(sector - 1);
        let stop = end.next_multiple_of(sector);
        let size = if mode & 1 != 0 { old } else { old.max(end) };
        let plain = mode & !1 == 0;
        let mut replacement = Replacement {
            file_size: Some(size),
            allocate: mode != 3,
            ..Replacement::new()
        };
        for i in mappings(&self.t.fs, ino) {
            let e = Extent::parse(&i.data)?;
            if e.kind == 1 && e.disk == 0 {
                continue;
            }
            let start = i.key.2.max(first);
            let last = i.key.2.checked_add(e.len).ok_or(EIO)?.min(stop);
            if start >= last {
                continue;
            }
            let key = |off| Key(ino, FILE_EXTENT, off);
            if plain && e.kind != 0 {
                // A partial old EOF sector may contain unexposed bytes in a
                // shared extent. Preserve its visible prefix when growing.
                let tail = old & !(sector - 1);
                if size > old && old != tail && e.kind == 1 && start <= tail && tail < last {
                    if start < tail {
                        replacement
                            .pieces
                            .push(piece(i, key(start), start, tail)?)?;
                    }
                    let mut page = Bytes::zeros(self.d.sector)?;
                    self.read_file(ino, tail, &mut page)?;
                    replacement.pages.push((tail, page))?;
                    if tail + sector < last {
                        replacement.pieces.push(piece(
                            i,
                            key(tail + sector),
                            tail + sector,
                            last,
                        )?)?;
                    }
                } else {
                    replacement
                        .pieces
                        .push(piece(i, key(start), start, last)?)?;
                }
                continue;
            }
            for (idx, edge) in [first, stop - sector].into_iter().enumerate() {
                if (idx == 1 && edge == first) || edge < start || edge >= last {
                    continue;
                }
                let zero_from = offset.max(edge) - edge;
                let zero_to = end.min(edge + sector) - edge;
                if !plain && zero_from == 0 && zero_to == sector {
                    continue;
                }
                if e.kind == 2 {
                    replacement
                        .pieces
                        .push(piece(i, key(edge), edge, edge + sector)?)?;
                } else {
                    let mut page = Bytes::zeros(self.d.sector)?;
                    self.read_file(ino, edge, &mut page)?;
                    if !plain {
                        page[zero_from as usize..zero_to as usize].fill(0);
                    }
                    replacement.pages.push((edge, page))?;
                }
            }
        }
        self.replace_range(
            handle,
            first,
            stop - first,
            None,
            replacement,
            now,
            drop_privs,
        )
    }
}
#[no_mangle]
pub extern "C" fn a20_btrfs_fallocate(
    v: &mut Volume,
    handle: u64,
    mode: u32,
    off: u64,
    len: u64,
    now: u64,
    drop_privs: i32,
) -> i32 {
    result(v.fallocate(handle, mode, off, len, now, drop_privs != 0))
}
