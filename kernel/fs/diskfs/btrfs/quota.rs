//! Quota accounting for shared references (full mode) and allocation owners (simple mode).
//! Sort by allocation address so reflinks within a root and ancestors reached
//! through multiple membership paths are each charged only once.
use super::*;

pub const SIMPLE_FEATURE: u64 = 1 << 16;
const SIMPLE_MODE: u64 = 1 << 3;
const STATUS: Key = Key(0, 240, 0);
const INFO: u8 = 242;
const LIMIT: u8 = 244;
const RELATION: u8 = 246;

pub fn validate(q: &Tree) -> Result<()> {
    let s = q.require(STATUS, 32)?;
    if u64at(s, 0) != 1 || u64at(s, 16) & !(7 | SIMPLE_MODE) != 0 || u64at(s, 16) & 1 == 0 {
        return Err(UNSUPPORTED);
    }
    if u64at(s, 16) & SIMPLE_MODE != 0 && s.len() < 40 {
        return Err(EIO);
    }
    Ok(())
}

pub fn simple(q: Option<&Tree>) -> Result<bool> {
    match q {
        None => Ok(false),
        Some(q) => Ok(u64at(q.require(STATUS, 32)?, 16) & SIMPLE_MODE != 0),
    }
}

pub fn highest_owner(q: Option<&Tree>) -> u64 {
    q.and_then(|q| {
        q.items.iter().rev().find(|e| {
            e.key.0 == 0
                && e.key.1 == INFO
                && e.key.2 >> 48 == 0
                && e.data.len() >= 40
                && u64at(&e.data, 8) != 0
        })
    })
    .map_or(0, |e| e.key.2)
}

fn add_group(q: &mut Tree, id: u64) -> Result<()> {
    q.add(Key(0, INFO, id), Bytes::zeros(40)?)?;
    q.add(Key(0, LIMIT, id), Bytes::zeros(40)?)
}

fn drop_group(q: &mut Tree, id: u64) -> Result<()> {
    q.take(Key(0, INFO, id))?;
    q.take(Key(0, LIMIT, id))?;
    while let Some(key) = q
        .items
        .iter()
        .find(|i| i.key.0 == id && i.key.1 == RELATION)
        .map(|i| i.key)
    {
        q.take(key)?;
        q.take(Key(key.2, RELATION, id))?;
    }
    Ok(())
}

pub fn new_subvol(
    q: &mut Option<Tree>,
    id: u64,
    parent: u64,
    snapshot: Option<u64>,
    inherit: Option<&[u64]>,
) -> Result<()> {
    if let Some(args) = inherit {
        if args.len() < 9 || args[1] != (args.len() - 9) as u64 || args[2] != 0 || args[3] != 0 {
            return Err(-22);
        }
        if args[0] & !1 != 0 {
            return Err(UNSUPPORTED);
        }
    }
    let Some(q) = q else {
        return Ok(());
    };
    if q.pos(Key(0, INFO, id)).is_err() {
        add_group(q, id)?;
    }
    let simple_mode = simple(Some(q))?;
    let mut parents = List::new();
    if let Some(args) = inherit {
        for &p in &args[9..] {
            if p >> 48 == 0 {
                return Err(-22);
            }
            if q.pos(Key(0, INFO, p)).is_err() {
                return Err(-2);
            }
            if !parents.contains(&p) {
                parents.push(p)?;
            }
        }
        if args[0] & 1 != 0 {
            let limits = q.edit(Key(0, LIMIT, id), 40)?;
            for (i, &value) in args[4..9].iter().enumerate() {
                put64(limits, 8 * i, value);
            }
        }
    } else if simple_mode {
        for i in q
            .items
            .iter()
            .filter(|i| i.key.0 == parent && i.key.1 == RELATION && i.key.2 > parent)
        {
            parents.push(i.key.2)?;
        }
    }
    if let Some(src) = snapshot.filter(|_| !simple_mode) {
        let limits = Bytes::from_slice(q.require(Key(0, LIMIT, src), 40)?)?;
        q.edit(Key(0, LIMIT, id), 40)?[..40].copy_from_slice(&limits[..40]);
    }
    for &p in parents.iter() {
        q.add(Key(id, RELATION, p), Bytes::new())?;
        q.add(Key(p, RELATION, id), Bytes::new())?;
    }
    Ok(())
}

pub fn deleted_subvol(q: &mut Option<Tree>, id: u64) -> Result<()> {
    if let Some(q) = q {
        if !simple(Some(q))? && q.pos(Key(0, INFO, id)).is_ok() {
            drop_group(q, id)?;
        }
    }
    Ok(())
}

#[derive(Clone, Copy)]
struct Charge {
    addr: u64,
    len: u64,
    root: u64,
}

fn collect(tree: &Tree, root: u64, node: usize, out: &mut List<Charge>) -> Result<()> {
    for block in tree.blocks.iter() {
        out.push(Charge {
            addr: block.addr,
            len: node as u64,
            root,
        })?;
    }
    for item in tree.items.iter().filter(|i| i.key.1 == 108) {
        let p = &item.data;
        if p.len() < 21 {
            return Err(EIO);
        }
        if p[20] == 0 {
            continue;
        }
        if p.len() != 53 || p[20] > 2 {
            return Err(EIO);
        }
        let addr = u64at(p, 21);
        if addr != 0 {
            let len = u64at(p, 29);
            if len == 0 {
                return Err(EIO);
            }
            out.push(Charge { addr, len, root })?;
        }
    }
    Ok(())
}

struct Group {
    id: u64,
    members: List<u64>,
    referenced: u64,
    exclusive: u64,
}

pub fn recount(
    d: &mut Disk,
    q: &mut Tree,
    roots: &Tree,
    active: &Tree,
    fsid: u64,
    gen: u64,
    enforce: bool,
) -> Result<()> {
    validate(q)?;
    let mut charges = List::new();
    for i in roots
        .items
        .iter()
        .filter(|i| i.key.1 == ROOT_ITEM && subvolume::is_filesystem(i.key.0))
    {
        if i.key != subvolume::root_key(roots, i.key.0)? {
            continue;
        }
        subvolume::fs_item(roots, i.key.0)?;
        if i.key.0 == fsid {
            collect(active, fsid, d.node, &mut charges)?;
        } else {
            let tree = load_root(d, roots, i.key.0)?;
            collect(&tree, i.key.0, d.node, &mut charges)?;
        }
    }
    charges.sort_unstable_by_key(|e| (e.addr, e.root));
    let mut groups = hierarchy(q)?;
    for extent in charges.chunk_by(|a, b| a.addr == b.addr) {
        let len = extent[0].len;
        if extent.iter().any(|r| r.len != len) {
            return Err(EIO);
        }
        for group in groups.iter_mut() {
            let mut any = false;
            let mut all = true;
            for root in extent.chunk_by(|a, b| a.root == b.root) {
                let member = group.members.binary_search(&root[0].root).is_ok();
                any |= member;
                all &= member;
            }
            if any {
                group.referenced = group.referenced.checked_add(len).ok_or(EIO)?;
            }
            if all {
                group.exclusive = group.exclusive.checked_add(len).ok_or(EIO)?;
            }
        }
    }
    persist(q, &groups, gen, enforce)
}

fn hierarchy(q: &Tree) -> Result<List<Group>> {
    let mut groups = List::new();
    for item in q.items.iter().filter(|i| i.key.0 == 0 && i.key.1 == INFO) {
        let id = item.key.2;
        let mut members = List::new();
        if id >> 48 == 0 {
            members.push(id)?;
        }
        groups.push(Group {
            id,
            members,
            referenced: 0,
            exclusive: 0,
        })?;
    }
    // Object IDs order the hierarchy by level; each child's membership
    // is complete before propagating it to any of its parents.
    for i in q.items.iter().filter(|i| i.key.1 == RELATION) {
        let (child, parent) = (i.key.0, i.key.2);
        if child >> 48 == parent >> 48 || q.pos(Key(parent, RELATION, child)).is_err() {
            return Err(EIO);
        }
        if child > parent {
            continue;
        }
        let a = groups
            .binary_search_by_key(&child, |g| g.id)
            .map_err(|_| EIO)?;
        let b = groups
            .binary_search_by_key(&parent, |g| g.id)
            .map_err(|_| EIO)?;
        let (lower, upper) = groups.split_at_mut(b);
        let dest = &mut upper[0].members;
        for leaf in lower[a].members.iter() {
            if let Err(pos) = dest.binary_search(leaf) {
                dest.insert(pos, *leaf)?;
            }
        }
    }
    Ok(groups)
}

fn persist(q: &mut Tree, groups: &[Group], gen: u64, enforce: bool) -> Result<()> {
    let s = q.edit(STATUS, 32)?;
    put64(s, 8, gen);
    let flags = u64at(s, 16) & SIMPLE_MODE;
    put64(s, 16, 1 | flags);
    put64(s, 24, 0);
    for g in groups.iter() {
        let limits = q.require(Key(0, LIMIT, g.id), 40)?;
        let flags = u64at(limits, 0);
        let maxima = [u64at(limits, 8), u64at(limits, 16)];
        let info = q.edit(Key(0, INFO, g.id), 40)?;
        for (j, bytes) in [g.referenced, g.exclusive].into_iter().enumerate() {
            let off = 8 + 16 * j;
            if enforce && flags & (1 << j) != 0 && bytes > maxima[j] && bytes > u64at(info, off) {
                return Err(-122);
            }
            put64(info, off, bytes);
            put64(info, off + 8, bytes);
        }
        put64(info, 0, gen);
    }
    Ok(())
}

// Data extents carry their original owner even after its last direct backref
// disappears. Metadata retains the allocating root in its tree block header.
fn allocation_owner(
    d: &Disk,
    item: &Entry,
    enable_gen: u64,
    new: bool,
    buf: &mut [u8],
) -> Result<Option<(u64, u64)>> {
    let p = &item.data;
    if p.len() < 24 {
        return Err(EIO);
    }
    let generation = u64at(p, 8);
    if generation < enable_gen {
        return Ok(None);
    }
    if u64at(p, 16) == 1 && item.key.1 == 168 {
        return Ok(backref::data_owner(p)?
            .filter(|id| subvolume::is_filesystem(*id))
            .map(|id| (id, item.key.2)));
    }
    let first = if item.key.1 == 169 { 24 } else { 42 };
    if u64at(p, 16) & 2 == 0 || p.len() < first {
        return Err(EIO);
    }
    let direct = p.len() == first + 9 && p[first] == 176;
    let owner = if new || (direct && !subvolume::is_filesystem(u64at(p, first + 1))) {
        // Every tree allocated by this writer starts with a direct root ref.
        if !direct {
            return Err(EIO);
        }
        u64at(p, first + 1)
    } else {
        d.read(item.key.0, buf, |b| {
            d.csum.matches(&b[32..], &b[..32])
                && &b[32..48] == device::metadata_uuid(&d.sb)
                && u64at(b, 48) == item.key.0
                && u64at(b, 80) == generation
        })?;
        u64at(buf, 88)
    };
    Ok(subvolume::is_filesystem(owner).then_some((owner, d.node as u64)))
}

fn charge_allocations(
    d: &Disk,
    tree: &Tree,
    other: Option<&Tree>,
    enable_gen: u64,
    added: bool,
    fresh_headers: bool,
    totals: &mut [(u64, i128)],
    buf: &mut [u8],
) -> Result<()> {
    for item in tree.items.iter().filter(|e| matches!(e.key.1, 168 | 169)) {
        if other.is_some_and(|other| other.pos(item.key).is_ok()) {
            continue;
        }
        if let Some((id, bytes)) = allocation_owner(d, item, enable_gen, fresh_headers, buf)? {
            let idx = totals.binary_search_by_key(&id, |p| p.0).map_err(|_| EIO)?;
            totals[idx].1 += if added {
                i128::from(bytes)
            } else {
                -i128::from(bytes)
            };
        }
    }
    Ok(())
}

pub fn account_simple(
    d: &Disk,
    q: &mut Tree,
    old: Option<&Trees>,
    ext: &Tree,
    roots: &Tree,
    gen: u64,
    enforce: bool,
) -> Result<bool> {
    let enable_gen = u64at(q.require(STATUS, 40)?, 32);
    let mut groups = hierarchy(q)?;
    let mut totals = List::new();
    for g in groups.iter().take_while(|g| g.id >> 48 == 0) {
        let start = if old.is_some() {
            u64at(q.require(Key(0, INFO, g.id), 40)?, 8)
        } else {
            0
        };
        totals.push((g.id, i128::from(start)))?;
    }
    let mut buf = Bytes::zeros(d.node)?;
    // Establish the mount baseline from allocation owners, including legacy
    // metadata extent items. Subsequent transactions charge only the delta.
    if let Some(old) = old {
        // Committed blocks stay pinned until publication. A surviving key is
        // the same allocation even if the last direct reference was replaced.
        charge_allocations(
            d,
            &old.ext,
            Some(ext),
            enable_gen,
            false,
            false,
            &mut totals,
            &mut buf,
        )?;
    }
    charge_allocations(
        d,
        ext,
        old.map(|t| &t.ext),
        enable_gen,
        true,
        old.is_some(),
        &mut totals,
        &mut buf,
    )?;
    let mut empty = List::new();
    let mut changed = false;
    for g in groups.iter_mut() {
        for member in g.members.iter() {
            let idx = totals
                .binary_search_by_key(member, |p| p.0)
                .map_err(|_| EIO)?;
            let bytes = u64::try_from(totals[idx].1).map_err(|_| EIO)?;
            g.referenced = g.referenced.checked_add(bytes).ok_or(EIO)?;
        }
        g.exclusive = g.referenced;
        let info = q.require(Key(0, INFO, g.id), 40)?;
        changed |= u64at(info, 8) != g.referenced || u64at(info, 24) != g.exclusive;
        if g.id >> 48 == 0
            && g.referenced == 0
            && subvolume::root_key(roots, g.id).is_err()
            && old.is_some()
            && (old.is_some_and(|t| subvolume::root_key(&t.root, g.id).is_ok())
                || u64at(q.require(Key(0, INFO, g.id), 40)?, 8) != 0)
        {
            empty.push(g.id)?;
        }
    }
    persist(q, &groups, gen, enforce)?;
    for id in empty.iter() {
        drop_group(q, *id)?;
    }
    Ok(changed)
}

impl Transaction {
    pub fn quotas(&mut self, enable: bool, simple: bool) -> Result<()> {
        if enable == self.trees.quota.is_some() {
            return Ok(());
        }
        if enable {
            let mut q = Tree::new();
            let mut s = Bytes::zeros(40)?;
            put64(&mut s, 0, 1);
            put64(&mut s, 16, if simple { 1 | SIMPLE_MODE } else { 1 });
            if simple {
                put64(&mut s, 32, self.gen);
                let flags = u64at(&self.disk.sb, 188) | SIMPLE_FEATURE;
                put64(&mut self.disk.sb, 188, flags);
            }
            q.add(STATUS, s)?;
            for i in self
                .trees
                .root
                .items
                .iter()
                .filter(|i| i.key.1 == ROOT_ITEM && subvolume::is_filesystem(i.key.0))
            {
                if q.pos(Key(0, INFO, i.key.0)).is_err() {
                    add_group(&mut q, i.key.0)?;
                }
            }
            let mut item = Bytes::zeros(439)?;
            put32(&mut item, 216, 1);
            self.trees.root.add(Key(8, ROOT_ITEM, 0), item)?;
            self.trees.quota = Some(q);
        } else {
            let q = self.trees.quota.take().ok_or(EIO)?;
            retire(&mut self.trees.ext, 8, &q.blocks)?;
            self.trees
                .root
                .take(subvolume::root_key(&self.trees.root, 8)?)?;
        }
        Ok(())
    }

    pub fn group(&mut self, id: u64, create: bool) -> Result<()> {
        let q = self.trees.quota.as_mut().ok_or(-107)?;
        if id == 0 {
            return Err(-22);
        }
        if create {
            if q.pos(Key(0, INFO, id)).is_ok() {
                return Err(-17);
            }
            add_group(q, id)
        } else {
            if id >> 48 == 0 && subvolume::fs_item(&self.trees.root, id).is_ok() {
                return Err(-16);
            }
            if q.items
                .iter()
                .any(|i| i.key.1 == RELATION && i.key.2 == id && i.key.0 < id)
            {
                return Err(-16);
            }
            if q.pos(Key(0, INFO, id)).is_err() {
                return Err(-2);
            }
            if simple(Some(q))? && u64at(q.require(Key(0, INFO, id), 40)?, 8) != 0 {
                return Err(-16);
            }
            drop_group(q, id)
        }
    }

    pub fn associate(&mut self, child: u64, parent: u64, add: bool) -> Result<()> {
        if child >> 48 >= parent >> 48 {
            return Err(-22);
        }
        let q = self.trees.quota.as_mut().ok_or(-107)?;
        if [child, parent]
            .iter()
            .any(|id| q.pos(Key(0, INFO, *id)).is_err())
        {
            return Err(-2);
        }
        for (a, b) in [(child, parent), (parent, child)] {
            let k = Key(a, RELATION, b);
            if add {
                if q.pos(k).is_ok() {
                    return Err(-17);
                }
                q.add(k, Bytes::new())?;
            } else {
                if q.pos(k).is_err() {
                    return Err(-2);
                }
                q.take(k)?;
            }
        }
        Ok(())
    }

    pub fn set_limit(&mut self, id: u64, values: &[u64]) -> Result<()> {
        let q = self.trees.quota.as_mut().ok_or(-107)?;
        if values.len() != 5 || values[0] & !0x33 != 0 {
            return Err(UNSUPPORTED);
        }
        if q.pos(Key(0, LIMIT, id)).is_err() {
            return Err(-2);
        }
        let p = q.edit(Key(0, LIMIT, id), 40)?;
        let mut flags = u64at(p, 0);
        for bit in 0..2 {
            if values[0] & (1 << bit) == 0 {
                continue;
            }
            let v = values[1 + bit];
            flags &= !((1 << bit) | (16 << bit));
            if v != u64::MAX {
                flags |= (1 << bit) | (values[0] & (16 << bit));
            }
            put64(p, 8 + 8 * bit, if v == u64::MAX { 0 } else { v });
        }
        put64(p, 0, flags);
        Ok(())
    }
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_quota(
    v: &mut Volume,
    handle: u64,
    cmd: u32,
    args: *const u64,
    count: usize,
) -> i32 {
    result((|| {
        let a = slice::from_raw_parts(args, count);
        let current = v.object(handle)?.tree;
        let mut tx = Transaction::begin_with_fs(v, false)?;
        match (cmd, a) {
            (40, [1, _]) => tx.quotas(true, false)?,
            (40, [2, _]) => tx.quotas(false, false)?,
            (40, [4, _]) => tx.quotas(true, true)?,
            (41, [assign @ 0..=1, child, parent]) => tx.associate(*child, *parent, *assign == 1)?,
            (42, [create @ 0..=1, id]) => tx.group(*id, *create == 1)?,
            (43, [id, limits @ ..]) if limits.len() == 5 => {
                tx.set_limit(if *id == 0 { current } else { *id }, limits)?
            }
            (44, [0, ..]) if simple(tx.trees.quota.as_ref())? => return Err(-22),
            (44, [0, ..]) if tx.trees.quota.is_some() => (),
            (44, [0, ..]) => return Err(-107),
            _ => return Err(-22),
        }
        tx.commit(v)
    })())
}
