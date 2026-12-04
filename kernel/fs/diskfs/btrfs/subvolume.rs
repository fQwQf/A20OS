//! Root selection and directory references between filesystem trees.
use super::*;

pub const TOP: u64 = 5;
const ROOT_BACKREF: u8 = 144;

pub fn is_filesystem(id: u64) -> bool {
    id == TOP || (256..=u64::MAX - 255).contains(&id)
}

pub fn root_key(root: &Tree, id: u64) -> Result<Key> {
    // Snapshot root items on older volumes may have a transaction ID as offset.
    let end = root
        .items
        .partition_point(|i| i.key <= Key(id, ROOT_ITEM, u64::MAX));
    let entry = end
        .checked_sub(1)
        .and_then(|n| root.items.get(n))
        .ok_or(-2)?;
    if entry.key.0 != id || entry.key.1 != ROOT_ITEM {
        return Err(-2);
    }
    Ok(entry.key)
}

pub fn fs_item(root: &Tree, id: u64) -> Result<&[u8]> {
    if !is_filesystem(id) {
        return Err(-2);
    }
    let item = root.require(root_key(root, id)?, 239)?;
    if u32at(item, 216) == 0 {
        return Err(-2);
    }
    Ok(item)
}

pub fn linked(root: &Tree, parent: u64, dir: u64, name: &[u8], child: u64) -> Result<bool> {
    let key = Key(child, ROOT_BACKREF, parent);
    if root.pos(key).is_err() {
        return Ok(false);
    }
    let back = root.require(key, 18)?;
    if back.len() != 18 + usize::from(u16at(back, 16)) {
        return Err(EIO);
    }
    Ok(u64at(back, 0) == dir && &back[18..] == name)
}

fn by_path(d: &mut Disk, root: &Tree, path: &[u8]) -> Result<u64> {
    if path.is_empty() {
        return Err(-22);
    }
    let mut id = TOP;
    let mut dir = u64at(fs_item(root, id)?, 168);
    let mut tree = load_root(d, root, id)?;
    let mut parents = List::new();
    for part in path
        .split(|&c| c == b'/')
        .filter(|p| !p.is_empty() && *p != b".")
    {
        if part == b".." {
            if !parents.is_empty() {
                let (parent, ino) = parents.remove(parents.len() - 1);
                if parent != id {
                    tree = load_root(d, root, parent)?;
                }
                id = parent;
                dir = ino;
            }
            continue;
        }
        if part.len() > 255 {
            return Err(-36);
        }
        let (ino, loc, ty) = name::find(&tree, dir, part)?;
        if ty != 2 {
            return Err(-20);
        }
        parents.push((id, dir))?;
        match loc {
            ROOT_ITEM => {
                if !linked(root, id, dir, part, ino)? {
                    return Err(-2);
                }
                id = ino;
                dir = u64at(fs_item(root, id)?, 168);
                tree = load_root(d, root, id)?;
            }
            INODE_ITEM => dir = ino,
            _ => return Err(EIO),
        }
    }
    if dir != u64at(fs_item(root, id)?, 168) {
        return Err(-22);
    }
    Ok(id)
}

#[derive(Default)]
pub(super) struct Selection<'a> {
    id: Option<u64>,
    path: Option<&'a [u8]>,
    pub compression: compression::Compression,
    pub default_data_flags: u64,
}

impl<'a> Selection<'a> {
    pub fn parse(opts: &'a [u8]) -> Result<Self> {
        let mut compression = compression::Compression::default();
        let mut default_data_flags = 0;
        let mut id = None;
        let mut path = None;
        if !opts.is_empty() {
            for opt in opts.split(|&c| c == b',') {
                if let Some(number) = opt.strip_prefix(b"subvolid=") {
                    if number.is_empty() || !number.iter().all(u8::is_ascii_digit) {
                        return Err(-22);
                    }
                    let value = number
                        .iter()
                        .try_fold(0u64, |n, b| {
                            n.checked_mul(10)?.checked_add(u64::from(*b - b'0'))
                        })
                        .ok_or(-22)?;
                    id = Some(if value == 0 { TOP } else { value });
                } else if let Some(value) = opt.strip_prefix(b"subvol=") {
                    if value.is_empty() {
                        return Err(-22);
                    }
                    path = Some(value);
                } else {
                    match opt {
                        b"nodatacow" => {
                            default_data_flags = file::NODATASUM | file::NODATACOW;
                            compression = compression::Compression::default();
                        }
                        b"datacow" => default_data_flags &= !file::NODATACOW,
                        b"nodatasum" => default_data_flags |= file::NODATASUM,
                        b"datasum" => default_data_flags = 0,
                        b"degraded" | b"skip_balance" => (),
                        _ if skip_log_option(opt) => (),
                        _ => {
                            compression = compression::Compression::parse(opt)?;
                            if compression.kind != 0 {
                                default_data_flags = 0;
                            }
                        }
                    }
                }
            }
        }
        Ok(Self {
            id,
            path,
            compression,
            default_data_flags,
        })
    }

    pub fn resolve(&self, d: &mut Disk, root: &Tree) -> Result<u64> {
        if let Some(path) = self.path {
            let resolved = by_path(d, root, path)?;
            if self.id.is_some_and(|v| v != resolved) {
                return Err(-22);
            }
            return Ok(resolved);
        }
        if let Some(id) = self.id {
            return Ok(id);
        }
        default_root(d, root)
    }
}

fn default_root(d: &Disk, root: &Tree) -> Result<u64> {
    if u64at(&d.sb, 188) & 2 == 0 {
        return Ok(TOP);
    }
    let (id, kind, _) = name::find(root, u64at(&d.sb, 128), b"default")?;
    if kind != ROOT_ITEM {
        return Err(EIO);
    }
    Ok(id)
}

const ROOT_REF: u8 = 156;

impl Transaction {
    fn link_subvol(&mut self, parent: u64, dir: u64, id: u64, name: &[u8], now: u64) -> Result<()> {
        let seq = self.insert_dir_entry(dir, name, Key(id, ROOT_ITEM, u64::MAX), 2, now)?;
        let mut link = Bytes::zeros(18 + name.len())?;
        put64(&mut link, 0, dir);
        put64(&mut link, 8, seq);
        put16(&mut link, 16, name.len() as u16);
        link[18..].copy_from_slice(name);
        self.trees
            .root
            .add(Key(parent, ROOT_REF, id), Bytes::from_slice(&link)?)?;
        self.trees.root.add(Key(id, ROOT_BACKREF, parent), link)?;
        Ok(())
    }

    fn unlink_root_entry(&mut self, dir: u64, id: u64, name: &[u8], now: u64) -> Result<()> {
        let back = self.trees.root.take(Key(id, ROOT_BACKREF, self.fsid))?;
        let forward = self.trees.root.take(Key(self.fsid, ROOT_REF, id))?;
        if back.len() < 18 || *back != *forward || u64at(&back, 0) != dir || &back[18..] != name {
            return Err(EIO);
        }
        self.detach_dir_entry(dir, name, id, u64at(&back, 8), now)
    }

    pub fn rename_subvol(
        &mut self,
        v: &Volume,
        old_dir: u64,
        old: &[u8],
        dest: Object,
        new: &[u8],
        id: u64,
        noreplace: bool,
        retain: bool,
        now: u64,
    ) -> Result<()> {
        if !name::valid(old) || !name::valid(new) {
            return Err(-22);
        }
        if dest.stub != 0 || u64at(fs_item(&self.trees.root, dest.tree)?, 208) != 0 {
            return Err(-30);
        }
        name::writable_directory(&self.trees.fs, old_dir, true)?;
        if !linked(&self.trees.root, self.fsid, old_dir, old, id)? {
            return Err(UNSUPPORTED);
        }
        if self.fsid == dest.tree && old_dir == dest.ino && old == new {
            return if noreplace { Err(-17) } else { Ok(()) };
        }
        if dest.tree != self.fsid {
            // Follow parent links instead of directory names, including when the
            // destination directory is several subvolumes below the moved root.
            let mut pending = List::new();
            pending.push(dest.tree)?;
            let mut index = 0;
            while index < pending.len() {
                let parent = pending[index];
                if parent == id {
                    return Err(-22);
                }
                let start = self
                    .trees
                    .root
                    .items
                    .partition_point(|i| i.key < Key(parent, ROOT_BACKREF, 0));
                for entry in self.trees.root.items[start..]
                    .iter()
                    .take_while(|i| i.key.0 == parent && i.key.1 == ROOT_BACKREF)
                {
                    if !pending.contains(&entry.key.2) {
                        pending.push(entry.key.2)?;
                    }
                }
                index += 1;
            }
            self.prepare_shared(dest.tree)?;
        }
        self.unlink_root_entry(old_dir, id, old, now)?;
        let mut dest_fs = if dest.tree != self.fsid {
            let fs = load_root(&mut self.disk, &self.trees.root, dest.tree)?;
            Some(core::mem::replace(&mut self.trees.fs, fs))
        } else {
            None
        };
        let source = core::mem::replace(&mut self.fsid, dest.tree);
        name::writable_directory(&self.trees.fs, dest.ino, false)?;
        match name::find(&self.trees.fs, dest.ino, new) {
            Ok(_) if noreplace => return Err(-17),
            Ok((_, ROOT_ITEM, _)) => return Err(-39),
            Ok(_) => self.unlink(v, dest.ino, new, true, retain, now)?,
            Err(-2) => (),
            Err(e) => return Err(e),
        }
        self.link_subvol(dest.tree, dest.ino, id, new, now)?;
        self.fsid = source;
        if let Some(other) = dest_fs.as_mut() {
            core::mem::swap(other, &mut self.trees.fs);
            self.stage_tree(dest.tree, other)?;
        }
        Ok(())
    }

    pub fn create_subvol(
        &mut self,
        dir: u64,
        name: &[u8],
        source: Option<u64>,
        readonly: bool,
        uuid: &[u8; 16],
        uid: u32,
        gid: u32,
        mode: u32,
        now: u64,
        inherit: Option<&[u64]>,
    ) -> Result<u64> {
        if !name::valid(name) {
            return Err(-22);
        }
        name::writable_directory(&self.trees.fs, dir, false)?;
        match name::find(&self.trees.fs, dir, name) {
            Ok(_) => return Err(-17),
            Err(-2) => (),
            Err(e) => return Err(e),
        }
        let root = &self.trees.root;
        let id = root
            .items
            .iter()
            .rev()
            .find(|i| i.key.1 == ROOT_ITEM && is_filesystem(i.key.0))
            .map_or(255, |i| i.key.0)
            .max(self.highest_root)
            .checked_add(1)
            .ok_or(-28)?;
        if !is_filesystem(id) {
            return Err(-28);
        }
        self.highest_root = id;
        quota::new_subvol(&mut self.trees.quota, id, self.fsid, source, inherit)?;
        let mut item = Bytes::zeros(439)?;
        let mut fs = if let Some(src) = source {
            let parent = fs_item(root, src)?;
            item[..160].copy_from_slice(&parent[..160]);
            put64(&mut item, 168, u64at(parent, 168));
            if parent.len() >= 263 && u64at(parent, 239) == u64at(parent, 160) {
                item[263..279].copy_from_slice(&parent[247..263]);
            }
            let mut fs = if src == self.fsid {
                self.trees.fs.fork()?
            } else {
                load_root(&mut self.disk, root, src)?
            };
            fs.blocks = List::new();
            // Open, unlinked inodes belong to the live source handles only.
            while let Some(orphan) = fs
                .items
                .iter()
                .find(|i| i.key.0 == ORPHAN && i.key.1 == ORPHAN_ITEM)
            {
                let key = orphan.key;
                if u32at(fs.require(Key(key.2, INODE_ITEM, 0), 160)?, 40) != 0 {
                    return Err(UNSUPPORTED);
                }
                fs.take(key)?;
                let pos = fs.items.partition_point(|i| i.key.0 < key.2);
                while fs.items.get(pos).is_some_and(|i| i.key.0 == key.2) {
                    fs.items.remove(pos);
                }
            }
            let src_key = root_key(root, src)?;
            put64(self.trees.root.edit(src_key, 239)?, 200, self.gen);
            put64(&mut item, 200, self.gen);
            self.clone_data_refs(id, &fs)?;
            fs
        } else {
            let mut fs = Tree::new();
            let mut inode = Bytes::zeros(160)?;
            put64(&mut inode, 0, self.gen);
            put64(&mut inode, 24, self.disk.node as u64);
            put32(&mut inode, 40, 1);
            put32(&mut inode, 44, uid);
            put32(&mut inode, 48, gid);
            put32(&mut inode, 52, 0o040000 | (mode & 0o7777));
            put64(&mut inode, 112, now);
            put64(&mut inode, 148, now);
            touch(&mut inode, self.gen, now);
            fs.add(Key(256, INODE_ITEM, 0), inode)?;
            let mut dotdot = Bytes::zeros(12)?;
            put16(&mut dotdot, 8, 2);
            dotdot[10..].copy_from_slice(b"..");
            fs.add(Key(256, INODE_REF, 256), dotdot)?;
            item[..160].copy_from_slice(&fs_item(root, TOP)?[..160]);
            put64(&mut item, 168, 256);
            fs
        };
        put64(&mut item, 208, u64::from(readonly));
        put32(&mut item, 216, 1);
        item[247..263].copy_from_slice(uuid);
        for off in [295, 303] {
            put64(&mut item, off, self.gen);
        }
        for off in [327, 339] {
            put64(&mut item, off, now);
        }
        self.trees.root.add(Key(id, ROOT_ITEM, 0), item)?;
        self.link_subvol(self.fsid, dir, id, name, now)?;
        self.stage_tree(id, &mut fs)?;
        if self.trees.root.pos(Key(9, ROOT_ITEM, 0)).is_ok() {
            let mut uuids = load_root(&mut self.disk, &self.trees.root, 9)?;
            uuids.add(
                Key(u64at(uuid, 0), 251, u64at(uuid, 8)),
                Bytes::from_slice(&id.to_le_bytes())?,
            )?;
            self.stage_tree(9, &mut uuids)?;
        }
        Ok(id)
    }
}

#[derive(Clone, Copy, PartialEq)]
pub struct Object {
    pub tree: u64,
    pub ino: u64,
    // Nested roots without a backreference in a snapshot are empty directory stubs.
    pub stub: u64,
}
impl Volume {
    pub fn object(&self, handle: u64) -> Result<Object> {
        if handle <= i64::MAX as u64 {
            return Ok(Object {
                tree: self.mount_tree,
                ino: handle,
                stub: 0,
            });
        }
        let idx = usize::try_from(u64::MAX - handle).map_err(|_| EIO)?;
        self.objects.get(idx).copied().ok_or(-116)
    }

    pub fn handle(&mut self, obj: Object) -> Result<u64> {
        if obj.tree == self.mount_tree && obj.ino <= i64::MAX as u64 && obj.stub == 0 {
            return Ok(obj.ino);
        }
        let idx = match self.objects.iter().position(|p| *p == obj) {
            Some(idx) => idx,
            None => {
                let idx = self.objects.len();
                self.objects.push(obj)?;
                idx
            }
        };
        Ok(u64::MAX - idx as u64)
    }

    pub fn activate(&mut self, id: u64) -> Result<()> {
        if self.failed {
            return Err(EIO);
        }
        if self.fsid != id {
            let r = fs_item(&self.t.root, id)?;
            let ino = u64at(r, 168);
            let ro = u64at(r, 208) != 0;
            let tree = load_root(&mut self.d, &self.t.root, id)?;
            let next = Volume::check_fs(&tree, ino)?;
            self.fsid = id;
            self.t.fs = tree;
            self.rootino = ino;
            self.next_ino = next;
            self.subvol_readonly = ro;
        }
        self.recover_once()
    }

    pub fn enter(&mut self, handle: u64) -> Result<u64> {
        let obj = self.object(handle)?;
        if obj.stub != 0 {
            return Err(-30);
        }
        self.activate(obj.tree)?;
        Ok(obj.ino)
    }

    pub fn resolve_entry(&mut self, dir: u64, name: &[u8], target: u64, kind: u8) -> Result<u64> {
        let mut obj = Object {
            tree: self.fsid,
            ino: target,
            stub: 0,
        };
        match kind {
            INODE_ITEM => (),
            ROOT_ITEM if linked(&self.t.root, self.fsid, dir, name, target)? => {
                obj.tree = target;
                obj.ino = u64at(fs_item(&self.t.root, target)?, 168);
            }
            ROOT_ITEM => {
                obj.stub = target;
                obj.ino = 2;
            }
            _ => return Err(EIO),
        }
        self.handle(obj)
    }
}

impl Transaction {
    pub fn set_default(&mut self, id: u64) -> Result<()> {
        fs_item(&self.trees.root, id)?;
        let dir = u64at(&self.disk.sb, 128);
        let bucket = self
            .trees
            .root
            .edit(Key(dir, DIR_ITEM, name::hash(b"default")), 30)?;
        let mut pos = 0;
        while pos < bucket.len() {
            let (name, entry) = name::record(&bucket[pos..])?;
            if name == b"default" {
                Key(id, ROOT_ITEM, u64::MAX).write(&mut bucket[pos..]);
                put64(&mut bucket[pos..], 17, self.gen);
                let incompat = u64at(&self.disk.sb, 188);
                put64(&mut self.disk.sb, 188, incompat | 2);
                return Ok(());
            }
            pos += entry.len();
        }
        Err(EIO)
    }

    pub fn destroy_subvol(&mut self, dir: u64, name: &[u8], now: u64) -> Result<u64> {
        name::writable_directory(&self.trees.fs, dir, true)?;
        let (id, kind, _) = name::find(&self.trees.fs, dir, name)?;
        if kind != ROOT_ITEM || id == TOP {
            return Err(-22);
        }
        if !linked(&self.trees.root, self.fsid, dir, name, id)? {
            return Err(-2);
        }
        if id == default_root(&self.disk, &self.trees.root)? {
            return Err(-1);
        }
        if self
            .trees
            .root
            .items
            .iter()
            .any(|i| i.key.0 == id && i.key.1 == ROOT_REF)
        {
            return Err(-39);
        }
        self.prepare_shared(id)?;
        let key = root_key(&self.trees.root, id)?;
        let item = self.trees.root.require(key, 239)?;
        let fs = load_root(&mut self.disk, &self.trees.root, id)?;
        if self.trees.root.pos(Key(9, ROOT_ITEM, 0)).is_ok() && item.len() >= 295 {
            let mut uuids = load_root(&mut self.disk, &self.trees.root, 9)?;
            for (off, kind) in [(247, 251), (279, 252)] {
                let uuid = &item[off..off + 16];
                if uuid.iter().all(|b| *b == 0) {
                    continue;
                }
                let key = Key(u64at(uuid, 0), kind, u64at(uuid, 8));
                let list = uuids.require(key, 8)?;
                if list.len() % 8 != 0 {
                    return Err(EIO);
                }
                let pos = list
                    .chunks_exact(8)
                    .position(|p| u64at(p, 0) == id)
                    .ok_or(EIO)?;
                name::remove_record(&mut uuids, key, pos * 8, 8)?;
            }
            self.stage_tree(9, &mut uuids)?;
        }
        quota::deleted_subvol(&mut self.trees.quota, id)?;
        self.drop_tree_data(id, &fs)?;
        retire(&mut self.trees.ext, id, &fs.blocks)?;
        self.trees.root.take(key)?;
        self.unlink_root_entry(dir, id, name, now)?;
        Ok(id)
    }
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_make_root(
    v: &mut Volume,
    parent: u64,
    name: *const u8,
    len: usize,
    source: u64,
    snapshot: i32,
    ro: i32,
    uuid: &[u8; 16],
    uid: u32,
    gid: u32,
    mode: u32,
    now: u64,
    inherit: *const u64,
    count: usize,
) -> i32 {
    result((|| {
        let src = if snapshot != 0 {
            let o = v.object(source)?;
            if o.stub != 0 || o.ino != u64at(fs_item(&v.t.root, o.tree)?, 168) {
                return Err(-22);
            }
            Some(o.tree)
        } else {
            None
        };
        let dir = v.enter(parent)?;
        let mut tx = Transaction::begin(v)?;
        tx.create_subvol(
            dir,
            slice::from_raw_parts(name, len),
            src,
            ro != 0,
            uuid,
            uid,
            gid,
            mode,
            now,
            if inherit.is_null() {
                None
            } else {
                Some(slice::from_raw_parts(inherit, count))
            },
        )?;
        tx.commit(v)
    })())
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_destroy_root(
    v: &mut Volume,
    parent: u64,
    name: *const u8,
    len: usize,
    now: u64,
) -> i32 {
    result((|| {
        let dir = v.enter(parent)?;
        let mut tx = Transaction::begin(v)?;
        tx.enforce_quota = false;
        let component = slice::from_raw_parts(name, len);
        let (target, kind, _) = name::find(&v.t.fs, dir, component)?;
        if kind == ROOT_ITEM && v.sending.contains(&target) {
            return Err(-16);
        }
        let id = tx.destroy_subvol(dir, component, now)?;
        tx.commit(v)?;
        if let Some(n) = v.recovered.iter().position(|r| *r == id) {
            v.recovered.remove(n);
        }
        Ok(())
    })())
}

#[no_mangle]
pub extern "C" fn a20_btrfs_set_default(v: &mut Volume, handle: u64, id: u64) -> i32 {
    result((|| {
        let obj = v.object(handle)?;
        if obj.stub != 0 {
            return Err(-22);
        }
        let mut tx = Transaction::begin_with_fs(v, false)?;
        tx.set_default(if id == 0 { obj.tree } else { id })?;
        tx.commit(v)
    })())
}

#[repr(C)]
pub struct RootTime {
    sec: u64,
    nsec: u32,
}

#[repr(C)]
pub struct RootInfo {
    id: u64,
    name: [u8; 256],
    parent: u64,
    dir: u64,
    generation: u64,
    flags: u64,
    uuids: [u8; 48],
    transids: [u64; 4],
    times: [RootTime; 4],
    reserved: [u64; 8],
}

#[no_mangle]
pub extern "C" fn a20_btrfs_root_info(
    v: &Volume,
    handle: u64,
    info: &mut RootInfo,
    require_root: i32,
) -> i32 {
    result((|| {
        if v.failed {
            return Err(EIO);
        }
        let obj = v.object(handle)?;
        let root = &v.t.root;
        let r = fs_item(root, obj.tree)?;
        if require_root != 0 && (obj.stub != 0 || obj.ino != u64at(r, 168)) {
            return Err(-22);
        }
        info.id = obj.tree;
        if obj.tree != TOP {
            let pos = root
                .items
                .partition_point(|i| i.key < Key(obj.tree, ROOT_BACKREF, 0));
            if let Some(e) = root
                .items
                .get(pos)
                .filter(|i| i.key.0 == obj.tree && i.key.1 == ROOT_BACKREF)
            {
                let b = root.require(e.key, 18)?;
                let n = usize::from(u16at(b, 16));
                if n > 255 || n != b.len() - 18 {
                    return Err(EIO);
                }
                info.name[..n].copy_from_slice(&b[18..]);
                info.parent = e.key.2;
                info.dir = u64at(b, 0);
            }
        }
        info.generation = u64at(r, 160);
        info.flags = u64at(r, 208);
        if r.len() >= 375 && u64at(r, 239) == info.generation {
            info.uuids.copy_from_slice(&r[247..295]);
            for n in 0..4 {
                info.transids[n] = u64at(r, 295 + n * 8);
                info.times[n].sec = u64at(r, 327 + n * 12);
                info.times[n].nsec = u32at(r, 335 + n * 12);
            }
        }
        Ok(())
    })())
}

#[repr(C)]
struct StreamTime {
    sec: u64,
    nsec: u32,
    pad: u32,
}

#[repr(C)]
pub struct Received {
    uuid: [u8; 16],
    stransid: u64,
    rtransid: u64,
    stime: StreamTime,
    rtime: StreamTime,
    flags: u64,
    reserved: [u64; 16],
}
const _: () = assert!(core::mem::size_of::<Received>() == 200);
impl Transaction {
    fn received_uuid(&mut self, id: u64, old: &[u8; 16], new: &[u8; 16]) -> Result<()> {
        if old == new {
            return Ok(());
        }
        let mut tree = load_root(&mut self.disk, &self.trees.root, 9)?;
        if *old != [0; 16] {
            let k = Key(u64at(old, 0), 252, u64at(old, 8));
            let list = tree.require(k, 8)?;
            let i = list
                .chunks_exact(8)
                .position(|p| u64at(p, 0) == id)
                .ok_or(EIO)?;
            name::remove_record(&mut tree, k, i * 8, 8)?;
        }
        if *new != [0; 16] {
            let k = Key(u64at(new, 0), 252, u64at(new, 8));
            let mut values = if tree.pos(k).is_ok() {
                tree.take(k)?
            } else {
                Bytes::new()
            };
            if values.len() % 8 != 0 {
                return Err(EIO);
            }
            for b in id.to_le_bytes() {
                values.push(b)?;
            }
            tree.add(k, values)?;
        }
        self.stage_tree(9, &mut tree)
    }
}
#[no_mangle]
pub extern "C" fn a20_btrfs_receive_info(
    v: &mut Volume,
    handle: u64,
    args: &mut Received,
    sec: u64,
    nsec: u32,
) -> i32 {
    result((|| {
        if args.flags != 0 || args.stime.nsec >= 1_000_000_000 {
            return Err(-22);
        }
        let obj = v.object(handle)?;
        let key = root_key(&v.t.root, obj.tree)?;
        let r = v.t.root.require(key, 375)?;
        if obj.stub != 0 || obj.ino != u64at(r, 168) {
            return Err(-22);
        }
        if u64at(r, 208) & 1 != 0 {
            return Err(-30);
        }
        let old: [u8; 16] = r[279..295].try_into().unwrap();
        let mut tx = Transaction::begin_with_fs(v, false)?;
        tx.received_uuid(obj.tree, &old, &args.uuid)?;
        let r = tx.trees.root.edit(key, 375)?;
        r[279..295].copy_from_slice(&args.uuid);
        put64(r, 311, args.stransid);
        put64(r, 319, tx.gen);
        put64(r, 351, args.stime.sec);
        put32(r, 359, args.stime.nsec);
        put64(r, 363, sec);
        put32(r, 371, nsec);
        args.rtransid = tx.gen;
        args.rtime.sec = sec;
        args.rtime.nsec = nsec;
        tx.commit(v)
    })())
}

#[no_mangle]
pub extern "C" fn a20_btrfs_set_root_flags(
    v: &mut Volume,
    handle: u64,
    flags: u64,
    now: u64,
) -> i32 {
    result((|| {
        if flags & !2 != 0 {
            return Err(UNSUPPORTED);
        }
        let obj = v.object(handle)?;
        let key = root_key(&v.t.root, obj.tree)?;
        let r = v.t.root.require(key, 239)?;
        if obj.stub != 0 || obj.ino != u64at(r, 168) {
            return Err(-22);
        }
        if v.readonly {
            return Err(-30);
        }
        let old = u64at(r, 208);
        let ro = flags & 2 != 0;
        if (old & 1 != 0) == ro {
            return Ok(());
        }
        if v.sending.contains(&obj.tree) {
            return Err(-16);
        }
        let received: Option<[u8; 16]> = (!ro && r.len() >= 375 && r[279..295] != [0; 16])
            .then(|| r[279..295].try_into().unwrap());
        let mut tx = Transaction::begin_with_fs(v, false)?;
        if let Some(uuid) = received {
            tx.received_uuid(obj.tree, &uuid, &[0; 16])?;
        }
        let r = tx.trees.root.edit(key, 239)?;
        if received.is_some() {
            r[279..295].fill(0);
            r[311..327].fill(0);
            r[351..375].fill(0);
        }
        put64(r, 208, (old & !1) | u64::from(ro));
        if r.len() >= 375 {
            put64(r, 295, tx.gen);
            put64(r, 327, now);
            put32(r, 335, 0);
        }
        tx.commit(v)?;
        if v.fsid == obj.tree {
            v.subvol_readonly = ro;
        }
        Ok(())
    })())
}
