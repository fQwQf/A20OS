//! Linux send-stream encoder. Only metadata and extent ranges enter the plan.
//! File bytes are fetched in bounded packets while the source root is pinned.
use super::*;
use file::Extent;

const PATH: u16 = 15;
const DATA: u16 = 19;
const OFFSET: u16 = 18;
const MODE: u16 = 5;
const UUID: u16 = 1;
const TRANSID: u16 = 2;
const INO: u16 = 3;
const SIZE: u16 = 4;
const CLONE_UUID: u16 = 20;
const CLONE_TRANSID: u16 = 21;
const CLONE_PATH: u16 = 22;
const CLONE_OFFSET: u16 = 23;
const CLONE_LEN: u16 = 24;
const LINK: u16 = 17;

fn packet(version: u32, cmd: u16, attrs: &[(u16, &[u8])]) -> Result<Bytes> {
    let mut size = 10usize;
    for &(ty, value) in attrs {
        let header = if version >= 2 && ty == DATA {
            2
        } else {
            u16::try_from(value.len()).map_err(|_| -75)?;
            4
        };
        size = size.checked_add(header + value.len()).ok_or(-75)?;
    }
    if version == 1 && size > 65536 || size > compression::UNIT + 16384 {
        return Err(-75);
    }
    let mut out = Bytes::zeros(size)?;
    put32(&mut out, 0, (size - 10) as u32);
    put16(&mut out, 4, cmd);
    let mut pos = 10;
    for &(ty, value) in attrs {
        put16(&mut out, pos, ty);
        pos += 2;
        if version < 2 || ty != DATA {
            put16(&mut out, pos, value.len() as u16);
            pos += 2;
        }
        out[pos..pos + value.len()].copy_from_slice(value);
        pos += value.len();
    }
    let sum = crc(0, &out);
    put32(&mut out, 6, sum);
    Ok(out)
}
struct Node {
    path: Bytes,
    ino: u64,
    mode: u32,
    birth: u64,
    kept: bool,
}
struct Catalog {
    nodes: List<Node>,
    fs: Tree,
    uuid: [u8; 16],
    transid: [u8; 8],
    // Sorted by inode, with the canonical (preferably retained) path first.
    by_inode: List<(u64, bool, usize)>,
}
fn items(tree: &Tree, ino: u64, kind: u8) -> &[format::Entry] {
    let a = tree.items.partition_point(|i| i.key < Key(ino, kind, 0));
    let n = tree.items[a..].partition_point(|i| i.key <= Key(ino, kind, u64::MAX));
    &tree.items[a..a + n]
}
impl Catalog {
    fn load(v: &mut Volume, id: u64) -> Result<Self> {
        let r = subvolume::fs_item(&v.t.root, id)?;
        if u64at(r, 208) & 1 == 0 {
            return Err(-1);
        }
        if r.len() < 375 || u64at(r, 239) != u64at(r, 160) {
            return Err(UNSUPPORTED);
        }
        let uuid = if r[279..295] != [0; 16] {
            &r[279..295]
        } else {
            &r[247..263]
        };
        if uuid == [0; 16] {
            return Err(UNSUPPORTED);
        }
        let root = u64at(r, 168);
        let mut c = Self {
            uuid: uuid.try_into().unwrap(),
            transid: u64at(r, 295).to_le_bytes(),
            fs: load_root(&mut v.d, &v.t.root, id)?,
            nodes: List::new(),
            by_inode: List::new(),
        };
        c.nodes.push(c.node(Bytes::new(), root)?)?;
        let mut pos = 0;
        // Walk iteratively. A directory inode must have only one reachable path.
        let mut dirs = List::new();
        while pos < c.nodes.len() {
            let ino = c.nodes[pos].ino;
            if c.nodes[pos].mode == 0o040000 {
                let index = dirs.binary_search(&ino).err().ok_or(EIO)?;
                dirs.insert(index, ino)?;
                for item in items(&c.fs, ino, DIR_INDEX) {
                    let (name, data) = name::record(&item.data)?;
                    let key = Key::read(data);
                    if key.1 == ROOT_ITEM {
                        continue;
                    }
                    if key.1 != INODE_ITEM {
                        return Err(EIO);
                    }
                    let parent = &c.nodes[pos].path;
                    let prefix = parent.len() + usize::from(!parent.is_empty());
                    if prefix + name.len() >= 4096 {
                        return Err(-36);
                    }
                    let mut path = Bytes::zeros(prefix + name.len())?;
                    if prefix > 0 {
                        path[..parent.len()].copy_from_slice(parent);
                        path[parent.len()] = b'/';
                    }
                    path[prefix..].copy_from_slice(name);
                    c.nodes.push(c.node(path, key.0)?)?;
                }
            }
            pos += 1;
        }
        c.nodes.sort_unstable_by(|a, b| a.path.cmp(&b.path));
        if c.nodes.windows(2).any(|n| n[0].path[..] == n[1].path[..]) {
            return Err(EIO);
        }
        c.index()?;
        Ok(c)
    }
    fn node(&self, path: Bytes, ino: u64) -> Result<Node> {
        let inode = self.fs.require(Key(ino, INODE_ITEM, 0), 160)?;
        Ok(Node {
            path,
            ino,
            birth: u64at(inode, 0),
            mode: u32at(inode, 52) & 0o170000,
            kept: false,
        })
    }
    fn index(&mut self) -> Result<()> {
        self.by_inode = List::new();
        for (n, node) in self.nodes.iter().enumerate() {
            self.by_inode.push((node.ino, !node.kept, n))?;
        }
        self.by_inode.sort_unstable();
        Ok(())
    }
    fn path_index(&self, p: &[u8]) -> Option<usize> {
        self.nodes.binary_search_by(|n| n.path[..].cmp(p)).ok()
    }
    fn canonical(&self, ino: u64) -> usize {
        self.by_inode[self.by_inode.partition_point(|e| e.0 < ino)].2
    }
    fn retain(&mut self, old: &mut Self) -> Result<()> {
        self.nodes[0].kept = true;
        old.nodes[0].kept = true;
        for n in 1..self.nodes.len() {
            let node = &self.nodes[n];
            let Some(i) = old.path_index(&node.path) else {
                continue;
            };
            let prev = &old.nodes[i];
            let parent = node.path.iter().rposition(|b| *b == b'/').unwrap_or(0);
            if node.ino == prev.ino
                && node.birth == prev.birth
                && node.mode == prev.mode
                && self.nodes[self.path_index(&node.path[..parent]).ok_or(EIO)?].kept
            {
                self.nodes[n].kept = true;
                old.nodes[i].kept = true;
            }
        }
        self.index()
    }
}

enum Event {
    Command(Bytes),
    File {
        node: usize,
        offset: u64,
        end: u64,
    },
    Encoded {
        node: usize,
        key: u64,
        offset: u64,
        len: u64,
    },
}
struct Plan {
    version: u32,
    flags: u64,
    events: List<Event>,
}
struct Range {
    disk: u64,
    start: u64,
    end: u64,
    file_off: u64,
    file_size: u64,
    root: usize,
    node: usize,
}
impl Plan {
    fn cmd(&mut self, id: u16, attrs: &[(u16, &[u8])]) -> Result<()> {
        self.events
            .push(Event::Command(packet(self.version, id, attrs)?))
    }
    fn namespace(&mut self, v: &Volume, c: &Catalog, old: Option<&Catalog>) -> Result<()> {
        if let Some(old) = old {
            if self.version >= 2 {
                for (i, n) in old.nodes.iter().enumerate() {
                    if !matches!(n.mode, 0o040000 | 0o100000) || old.canonical(n.ino) != i {
                        continue;
                    }
                    let flags =
                        u64::from(u32at(old.fs.require(Key(n.ino, INODE_ITEM, 0), 160)?, 64));
                    // Allow namespace and metadata updates on the writable base snapshot.
                    if flags & (64 | 128) != 0 {
                        self.cmd(
                            24,
                            &[(PATH, &n.path), (26, &(flags & !(64 | 128)).to_le_bytes())],
                        )?;
                    }
                }
            }
            for n in old.nodes.iter().rev().filter(|n| !n.kept) {
                self.cmd(if n.mode == 0o040000 { 12 } else { 11 }, &[(PATH, &n.path)])?;
            }
        }
        for (i, n) in c.nodes.iter().enumerate().skip(1) {
            if c.canonical(n.ino) != i {
                continue;
            }
            let inode = c.fs.require(Key(n.ino, INODE_ITEM, 0), 160)?;
            let base = [(PATH, &n.path[..]), (INO, &n.ino.to_le_bytes()[..])];
            if n.kept {
                if self.version >= 2 && n.mode == 0o100000 {
                    let previous = old.ok_or(EIO)?.fs.require(Key(n.ino, INODE_ITEM, 0), 160)?;
                    let flags = u64at(inode, 64);
                    if (u64at(previous, 64) ^ flags) & 3 != 0 {
                        self.cmd(24, &[base[0], (26, &(flags & 3).to_le_bytes())])?;
                    }
                }
                continue;
            }
            match n.mode {
                0o100000 => {
                    self.cmd(3, &base)?;
                }
                0o040000 => self.cmd(4, &base)?,
                0o120000 => {
                    let len = usize::try_from(u64at(inode, 16)).map_err(|_| -36)?;
                    if len >= 4096 {
                        return Err(-36);
                    }
                    let mut target = Bytes::zeros(len)?;
                    if v.read_file(n.ino, 0, &mut target)? != len {
                        return Err(EIO);
                    }
                    self.cmd(8, &[base[0], base[1], (LINK, &target)])?;
                }
                0o010000 | 0o140000 | 0o060000 | 0o020000 => {
                    let cmd = match n.mode {
                        0o010000 => 6,
                        0o140000 => 7,
                        _ => 5,
                    };
                    self.cmd(
                        cmd,
                        &[
                            base[0],
                            base[1],
                            (MODE, &u64::from(u32at(inode, 52)).to_le_bytes()),
                            (8, &u64::from(name::encoded_rdev(inode)?).to_le_bytes()),
                        ],
                    )?;
                }
                _ => return Err(UNSUPPORTED),
            }
            // The receiver may inherit a different policy from its parent. Set
            // it before data and CLONE, which requires matching checksum modes.
            if self.version >= 2 && matches!(n.mode, 0o040000 | 0o100000) {
                self.cmd(24, &[base[0], (26, &(u64at(inode, 64) & 3).to_le_bytes())])?;
            }
        }
        for (i, n) in c.nodes.iter().enumerate().skip(1) {
            let canon = c.canonical(n.ino);
            if !n.kept && canon != i {
                self.cmd(10, &[(PATH, &n.path), (LINK, &c.nodes[canon].path)])?;
            }
        }
        Ok(())
    }
    fn contents(
        &mut self,
        c: &Catalog,
        old: Option<&Catalog>,
        sources: &[Catalog],
        sector: u64,
    ) -> Result<()> {
        let mut ranges = List::new();
        for (root, src) in sources.iter().chain(core::iter::once(c)).enumerate() {
            for (node, n) in src.nodes.iter().enumerate() {
                if n.mode != 0o100000 || src.canonical(n.ino) != node {
                    continue;
                }
                let file_size = u64at(src.fs.require(Key(n.ino, INODE_ITEM, 0), 160)?, 16);
                for i in items(&src.fs, n.ino, 108) {
                    let e = Extent::parse(&i.data)?;
                    if e.kind == 1 && e.disk != 0 && i.key.2 < file_size {
                        ranges.push(Range {
                            disk: e.disk,
                            start: e.offset,
                            end: e.offset + e.len.min(file_size - i.key.2),
                            file_off: i.key.2,
                            file_size,
                            root,
                            node,
                        })?;
                    }
                }
            }
        }
        ranges.sort_unstable_by_key(|r| (r.disk, r.start));
        for (idx, n) in c.nodes.iter().enumerate() {
            if n.mode != 0o100000 || c.canonical(n.ino) != idx {
                continue;
            }
            let inode = c.fs.require(Key(n.ino, INODE_ITEM, 0), 160)?;
            let size = u64at(inode, 16);
            let extents = items(&c.fs, n.ino, 108);
            if let Some(parent) = old.filter(|_| n.kept) {
                let before = items(&parent.fs, n.ino, 108);
                if before.len() == extents.len()
                    && before
                        .iter()
                        .zip(extents)
                        .all(|(a, b)| a.key == b.key && a.data[..] == b.data[..])
                    && u64at(parent.fs.require(Key(n.ino, INODE_ITEM, 0), 160)?, 16) == size
                {
                    continue;
                }
                // Discard stale ranges including ranges that became sparse.
                self.cmd(17, &[(PATH, &n.path), (SIZE, &0u64.to_le_bytes())])?;
            }
            for item in extents {
                let e = Extent::parse(&item.data)?;
                if e.kind == 2 {
                    continue;
                }
                if (e.kind == 1 && e.disk == 0) || item.key.2 >= size {
                    continue;
                }
                let len = e.len.min(size - item.key.2);
                let end = item.key.2.checked_add(len).ok_or(EIO)?;
                let mut off = item.key.2;
                while off < end {
                    let at = e.offset + (off - item.key.2);
                    let from = ranges.partition_point(|r| r.disk < e.disk);
                    let same =
                        &ranges[from..from + ranges[from..].partition_point(|r| r.disk == e.disk)];
                    let found = same
                        .iter()
                        .filter(|r| {
                            (r.root < sources.len() || r.node < idx) && r.start <= at && at < r.end
                        })
                        .filter(|r| {
                            let source_off = r.file_off + (at - r.start);
                            let len = (end - off).min(r.end - at);
                            off % sector == 0
                                && source_off % sector == 0
                                && (len % sector == 0
                                    || (source_off + len == r.file_size && off + len == size))
                        })
                        .max_by_key(|r| r.end);
                    if let Some(r) = found {
                        let src = sources.get(r.root).unwrap_or(c);
                        let length = (end - off).min(r.end - at);
                        self.cmd(
                            16,
                            &[
                                (PATH, &n.path),
                                (OFFSET, &off.to_le_bytes()),
                                (CLONE_UUID, &src.uuid),
                                (CLONE_TRANSID, &src.transid),
                                (CLONE_PATH, &src.nodes[r.node].path),
                                (CLONE_OFFSET, &(r.file_off + (at - r.start)).to_le_bytes()),
                                (CLONE_LEN, &length.to_le_bytes()),
                            ],
                        )?;
                        off += length;
                    } else {
                        let next = same
                            .iter()
                            .find(|r| (r.root < sources.len() || r.node < idx) && r.start > at)
                            .map_or(end, |r| off + (r.start - at).min(end - off));
                        if self.flags & 1 != 0 {
                            self.cmd(
                                22,
                                &[
                                    (PATH, &n.path),
                                    (OFFSET, &off.to_le_bytes()),
                                    (SIZE, &(next - off).to_le_bytes()),
                                ],
                            )?;
                        } else if self.flags & 16 != 0 && e.compression != 0 {
                            self.events.push(Event::Encoded {
                                node: idx,
                                key: item.key.2,
                                offset: off,
                                len: next - off,
                            })?;
                        } else {
                            self.events.push(Event::File {
                                node: idx,
                                offset: off,
                                end: next,
                            })?;
                        }
                        off = next;
                    }
                }
            }
            self.cmd(17, &[(PATH, &n.path), (SIZE, &size.to_le_bytes())])?;
            // Truncating to EOF may discard reservations past EOF on the receiver.
            if self.version >= 2 {
                for item in extents {
                    let e = Extent::parse(&item.data)?;
                    if e.kind == 2 {
                        self.cmd(
                            23,
                            &[
                                (PATH, &n.path),
                                (25, &1u32.to_le_bytes()),
                                (OFFSET, &item.key.2.to_le_bytes()),
                                (SIZE, &e.len.to_le_bytes()),
                            ],
                        )?;
                    }
                }
            }
        }
        Ok(())
    }
    fn metadata(&mut self, v: &Volume, c: &Catalog, old: Option<&Catalog>) -> Result<()> {
        // Restore directory times after the last mutation of their children.
        for (idx, n) in c.nodes.iter().enumerate().rev() {
            if c.canonical(n.ino) != idx {
                continue;
            }
            let inode = c.fs.require(Key(n.ino, INODE_ITEM, 0), 160)?;
            if let Some(base) = old.filter(|_| n.kept && u64at(inode, 64) & (64 | 128) == 0) {
                // Include backrefs and directory entries. Recreating a child or
                // another hardlink can change times on an otherwise identical inode.
                let records = |fs: &'_ Tree| {
                    let a = fs.items.partition_point(|i| i.key.0 < n.ino);
                    let b = fs.items.partition_point(|i| i.key.0 <= n.ino);
                    a..b
                };
                let before = &base.fs.items[records(&base.fs)];
                let after = &c.fs.items[records(&c.fs)];
                if after.len() == before.len()
                    && after
                        .iter()
                        .zip(before)
                        .all(|(a, b)| a.key == b.key && a.data[..] == b.data[..])
                {
                    continue;
                }
            }
            let path = (PATH, &n.path[..]);
            let parent_sealed = old
                .filter(|_| n.kept)
                .map(|base| {
                    base.fs
                        .require(Key(n.ino, INODE_ITEM, 0), 160)
                        .map(verity::enabled)
                })
                .transpose()?
                .unwrap_or(false);
            if verity::enabled(inode) && !parent_sealed {
                // CLONE, holes and ENCODED_WRITE can bypass the regular read path.
                // Authenticate all bytes before asking the receiver to seal its copy.
                let desc = verity::Descriptor::load(&c.fs, n.ino, inode, v.d.sector)?;
                let size = u64at(inode, 16);
                let mut buf = Bytes::zeros(size.min(65536) as usize)?;
                let mut offset = 0;
                while offset < size {
                    let read = v.read_file(n.ino, offset, &mut buf)?;
                    if read == 0 {
                        return Err(EIO);
                    }
                    offset += read as u64;
                }
                if self.version >= 3 {
                    let sig = desc.signature(&c.fs, n.ino)?;
                    self.cmd(
                        26,
                        &[
                            path,
                            (32, &desc.header[1..2]),
                            (33, &(1u32 << desc.header[2]).to_le_bytes()),
                            (34, desc.salt()),
                            (35, &sig),
                        ],
                    )?;
                }
            }
            self.cmd(
                19,
                &[
                    path,
                    (6, &u64::from(u32at(inode, 44)).to_le_bytes()),
                    (7, &u64::from(u32at(inode, 48)).to_le_bytes()),
                ],
            )?;
            if n.mode != 0o120000 {
                self.cmd(
                    18,
                    &[
                        path,
                        (MODE, &u64::from(u32at(inode, 52) & 0o7777).to_le_bytes()),
                    ],
                )?;
            }
            let attrs = items(&c.fs, n.ino, 24);
            if let Some(old) = old.filter(|_| n.kept) {
                for i in items(&old.fs, n.ino, 24) {
                    let mut rest = &i.data[..];
                    while !rest.is_empty() {
                        let (name, value) = metadata::xrecord(rest)?;
                        if let Err(e) = metadata::xfind(&c.fs, n.ino, name) {
                            if e != -61 {
                                return Err(e);
                            }
                            self.cmd(14, &[path, (13, name)])?;
                        }
                        rest = &rest[30 + name.len() + value.len()..];
                    }
                }
            }
            for i in attrs {
                let mut rest = &i.data[..];
                while !rest.is_empty() {
                    let (name, value) = metadata::xrecord(rest)?;
                    self.cmd(13, &[path, (13, name), (14, value)])?;
                    rest = &rest[30 + name.len() + value.len()..];
                }
            }
            self.cmd(
                20,
                &[
                    path,
                    (11, &inode[112..124]),
                    (9, &inode[124..136]),
                    (10, &inode[136..148]),
                ],
            )?;
            if self.version >= 2
                && matches!(n.mode, 0o100000 | 0o040000)
                && (u32at(inode, 64) != 0
                    || old.is_some_and(|o| {
                        n.kept
                            && o.fs
                                .require(Key(n.ino, INODE_ITEM, 0), 160)
                                .is_ok_and(|p| u32at(p, 64) != 0)
                    }))
            {
                self.cmd(
                    24,
                    &[path, (26, &u64::from(u32at(inode, 64)).to_le_bytes())],
                )?;
            }
        }
        Ok(())
    }
}
pub struct Sender {
    root: u64,
    version: u32,
    nodes: List<Node>,
    events: List<Event>,
    at: usize,
    pins: List<u64>,
    current: Bytes,
}
impl Sender {
    fn prepare(
        v: &mut Volume,
        handle: u64,
        parent: u64,
        clones: &[u64],
        flags: u64,
        version: u32,
    ) -> Result<Self> {
        let obj = v.object(handle)?;
        let root = obj.tree;
        let options = if flags & 8 == 0 {
            1
        } else if version == 0 {
            3
        } else {
            version
        };
        if !matches!(options, 1..=3) || flags & !31 != 0 || (flags & 16 != 0 && options < 2) {
            return Err(UNSUPPORTED);
        }
        if obj.stub != 0
            || obj.ino != u64at(subvolume::fs_item(&v.t.root, root)?, 168)
            || root == parent
        {
            return Err(-22);
        }
        v.activate(root)?;
        let mut c = Catalog::load(v, root)?;
        let mut sources = List::new();
        let mut pins = List::new();
        pins.push(root)?;
        for &id in core::iter::once(&parent).chain(clones.iter()) {
            if id == 0 || pins.contains(&id) {
                continue;
            }
            sources.push(Catalog::load(v, id)?)?;
            pins.push(id)?;
        }
        if parent != 0 {
            c.retain(&mut sources[0])?;
        }
        let old = if parent != 0 { Some(&sources[0]) } else { None };
        let mut plan = Plan {
            version: options,
            flags,
            events: List::new(),
        };
        if flags & 2 == 0 {
            let mut header = Bytes::from_slice(b"btrfs-stream\0\0\0\0\0")?;
            put32(&mut header, 13, options);
            plan.events.push(Event::Command(header))?;
        }
        let link =
            v.t.root
                .items
                .iter()
                .find(|i| i.key.0 == root && i.key.1 == 144)
                .ok_or(-2)?;
        let name = link.data.get(18..).ok_or(EIO)?;
        if !name::valid(name) {
            return Err(EIO);
        }
        let base = [(PATH, name), (UUID, &c.uuid[..]), (TRANSID, &c.transid[..])];
        if let Some(parent) = old {
            plan.cmd(
                2,
                &[
                    base[0],
                    base[1],
                    base[2],
                    (CLONE_UUID, &parent.uuid),
                    (CLONE_TRANSID, &parent.transid),
                ],
            )?;
        } else {
            plan.cmd(1, &base)?;
        }
        plan.namespace(v, &c, old)?;
        plan.contents(&c, old, &sources, v.d.sector as u64)?;
        plan.metadata(v, &c, old)?;
        if flags & 4 == 0 {
            plan.cmd(21, &[])?;
        }
        Ok(Self {
            root,
            version: options,
            nodes: c.nodes,
            events: plan.events,
            at: 0,
            pins,
            current: Bytes::new(),
        })
    }
    fn next<'a>(&'a mut self, v: &mut Volume) -> Result<Option<&'a [u8]>> {
        let Some(event) = self.events.get_mut(self.at) else {
            return Ok(None);
        };
        match event {
            Event::Command(bytes) => {
                self.at += 1;
                Ok(Some(bytes))
            }
            Event::Encoded {
                node,
                key,
                offset,
                len,
            } => {
                v.activate(self.root)?;
                let n = &self.nodes[*node];
                let e = Extent::parse(v.t.fs.require(Key(n.ino, 108, *key), 21)?)?;
                let compression = match e.compression {
                    1 => 1u32,
                    3 => 2,
                    2 => 3 + (v.d.sector / 4096).ilog2(),
                    _ => return Err(EIO),
                };
                let raw;
                let data = if e.kind == 0 {
                    e.data
                } else {
                    if e.disk_len > compression::UNIT as u64 || e.disk_len % v.d.sector as u64 != 0
                    {
                        return Err(EIO);
                    }
                    let mut disk = Bytes::zeros(e.disk_len as usize)?;
                    let inode = v.inode(n.ino)?;
                    for (i, sector) in disk.chunks_exact_mut(v.d.sector).enumerate() {
                        v.read_data_sector(inode, e.disk + (i * v.d.sector) as u64, sector)?;
                    }
                    raw = disk;
                    &raw[..]
                };
                self.current = packet(
                    self.version,
                    25,
                    &[
                        (PATH, &n.path),
                        (OFFSET, &offset.to_le_bytes()),
                        (27, &len.to_le_bytes()),
                        (28, &e.ram.to_le_bytes()),
                        (29, &(e.offset + (*offset - *key)).to_le_bytes()),
                        (30, &compression.to_le_bytes()),
                        (DATA, data),
                    ],
                )?;
                self.at += 1;
                Ok(Some(&self.current))
            }
            Event::File { node, offset, end } => {
                v.activate(self.root)?;
                let n = &self.nodes[*node];
                let size = (*end - *offset).min(48 << 10) as usize;
                let mut data = Bytes::zeros(size)?;
                if v.read_file(n.ino, *offset, &mut data)? != size {
                    return Err(EIO);
                }
                self.current = packet(
                    self.version,
                    15,
                    &[
                        (PATH, &n.path),
                        (OFFSET, &offset.to_le_bytes()),
                        (DATA, &data),
                    ],
                )?;
                *offset += size as u64;
                if *offset == *end {
                    self.at += 1;
                }
                Ok(Some(&self.current))
            }
        }
    }
}
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_send_begin(
    v: &mut Volume,
    handle: u64,
    parent: u64,
    ids: *const u64,
    count: usize,
    flags: u64,
    version: u32,
    out: &mut *mut Sender,
) -> i32 {
    result((|| {
        let clones = if count == 0 {
            &[]
        } else {
            slice::from_raw_parts(ids, count)
        };
        let s = Sender::prepare(v, handle, parent, clones, flags, version)?;
        v.sending
            .reserve(v.sending.len().checked_add(s.pins.len()).ok_or(ENOMEM)?)?;
        let sender = buffer::boxed(s)?;
        for &id in (*sender).pins.iter() {
            v.sending.push(id)?;
        }
        *out = sender;
        Ok(())
    })())
}
#[no_mangle]
pub extern "C" fn a20_btrfs_send_next(v: &mut Volume, s: &mut Sender, data: &mut *const u8) -> i32 {
    match s.next(v) {
        Ok(Some(buf)) => {
            *data = buf.as_ptr();
            buf.len() as i32
        }
        Ok(None) => 0,
        Err(e) => e,
    }
}
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_send_drop(v: &mut Volume, s: *mut Sender) {
    for id in (*s).pins.iter() {
        if let Some(i) = v.sending.iter().position(|x| x == id) {
            v.sending.remove(i);
        }
    }
    buffer::unbox(s);
}
