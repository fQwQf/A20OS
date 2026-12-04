//! Linux fs-verity version 1. The descriptor and Merkle tree live alongside
//! the inode in its filesystem tree and share the snapshot transaction.
use super::*;

pub(super) const FEATURE: u64 = 1 << 2;
const FLAG: u64 = 1 << 32;
pub(super) const DESC: u8 = 36;
pub(super) const MERKLE: u8 = 37;
const MAX_DESCRIPTOR: usize = 16384;
const HEADER_SIZE: usize = 256;
const ROOT: usize = 16;
const SALT: usize = 80;

pub(super) fn enabled(inode: &[u8]) -> bool {
    u64at(inode, 64) & FLAG != 0
}

#[derive(Clone, Copy)]
enum Hash {
    Sha256,
    Sha512,
}
impl Hash {
    fn from_id(id: u32) -> Result<Self> {
        match id {
            1 => Ok(Self::Sha256),
            2 => Ok(Self::Sha512),
            _ => Err(-22),
        }
    }
    fn size(self) -> usize {
        match self {
            Self::Sha256 => 32,
            Self::Sha512 => 64,
        }
    }
    fn digest(self, bytes: &[u8], out: &mut [u8]) {
        match self {
            Self::Sha256 => checksum::sha256(bytes, out),
            Self::Sha512 => checksum::sha512(bytes, out),
        }
    }
}

struct Layout {
    block: usize,
    hash: Hash,
    arity: u64,
    // From the level above the data to the level immediately below the root.
    starts: List<u64>,
    bytes: u64,
}
impl Layout {
    fn new(size: u64, hash: Hash, block: usize, sector: usize) -> Result<Self> {
        if !block.is_power_of_two() || !(1024..=sector).contains(&block) || size > i64::MAX as u64 {
            return Err(-22);
        }
        let arity = (block / hash.size()) as u64;
        let mut count = size.div_ceil(block as u64);
        let mut starts = List::new();
        while count > 1 {
            count = count.div_ceil(arity);
            starts.push(count)?;
        }
        let mut bytes = 0;
        for n in starts.iter_mut().rev() {
            let count = *n;
            *n = bytes;
            bytes += count * block as u64;
        }
        Ok(Self {
            block,
            hash,
            arity,
            starts,
            bytes,
        })
    }
    fn work(&self, salt: &[u8]) -> Result<Bytes> {
        // Salt is zero-padded to the SHA compression block size (64/128).
        let prefix = if salt.is_empty() {
            0
        } else {
            self.hash.size() * 2
        };
        let mut work = Bytes::zeros(prefix + self.block)?;
        work[..salt.len()].copy_from_slice(salt);
        Ok(work)
    }
}

// Descriptor offset zero holds a separate length item. Offset one starts
// the descriptor byte stream. Merkle offsets start at zero.
fn bytes(fs: &Tree, ino: u64, kind: u8, offset: u64, mut out: &mut [u8]) -> Result<()> {
    if out.is_empty() {
        return Ok(());
    }
    let mut pos = offset;
    let end = fs.items.partition_point(|i| i.key <= Key(ino, kind, pos));
    let mut idx = end.checked_sub(1).ok_or(EIO)?;
    while !out.is_empty() {
        let i = fs.items.get(idx).ok_or(EIO)?;
        if i.key.0 != ino
            || i.key.1 != kind
            || (kind == DESC && i.key.2 == 0)
            || (pos != offset && i.key.2 != pos)
        {
            return Err(EIO);
        }
        let off = usize::try_from(pos.checked_sub(i.key.2).ok_or(EIO)?).map_err(|_| EIO)?;
        let available = i.data.get(off..).filter(|s| !s.is_empty()).ok_or(EIO)?;
        let n = out.len().min(available.len());
        out[..n].copy_from_slice(&available[..n]);
        out = &mut out[n..];
        pos = pos.checked_add(n as u64).ok_or(EIO)?;
        idx += 1;
    }
    Ok(())
}
fn store(fs: &mut Tree, ino: u64, kind: u8, offset: u64, data: &[u8]) -> Result<()> {
    for (n, part) in data.chunks(2048).enumerate() {
        fs.add(
            Key(ino, kind, offset + (n * 2048) as u64),
            Bytes::from_slice(part)?,
        )?;
    }
    Ok(())
}

// Linux may commit an orphan and incomplete hash items before its final
// transaction sets the inode flag. The file data and its hardlinks survive.
pub(super) fn discard_incomplete(fs: &mut Tree, ino: u64) -> Result<()> {
    let first = fs.items.partition_point(|i| i.key < Key(ino, DESC, 0));
    while let Some(i) = fs.items.get(first) {
        if i.key.0 != ino || !matches!(i.key.1, DESC | MERKLE) {
            break;
        }
        fs.take(i.key)?;
    }
    Ok(())
}

pub(super) struct Descriptor {
    pub header: [u8; HEADER_SIZE],
    layout: Layout,
}
impl Descriptor {
    pub fn load(fs: &Tree, ino: u64, inode: &[u8], sector: usize) -> Result<Self> {
        if !enabled(inode) {
            return Err(-61);
        }
        let info = fs.require(Key(ino, DESC, 0), 25)?;
        let size = u64at(info, 0);
        if info.len() != 25
            || info[8..].iter().any(|&b| b != 0)
            || !(256..=MAX_DESCRIPTOR as u64).contains(&size)
        {
            return Err(EIO);
        }
        let mut header = [0; HEADER_SIZE];
        bytes(fs, ino, DESC, 1, &mut header)?;
        if header[0] != 1
            || header[3] > 32
            || u64at(&header, 8) != u64at(inode, 16)
            || (HEADER_SIZE as u64 + u64::from(u32at(&header, 4))) != size
            || header[112..].iter().any(|&b| b != 0)
            || u32at(inode, 52) & 0o170000 != 0o100000
        {
            return Err(EIO);
        }
        let hash = Hash::from_id(header[1].into()).map_err(|_| UNSUPPORTED)?;
        let used_root = if u64at(inode, 16) == 0 {
            0
        } else {
            hash.size()
        };
        if header[ROOT + used_root..SALT].iter().any(|&b| b != 0)
            || header[SALT + header[3] as usize..112]
                .iter()
                .any(|&b| b != 0)
        {
            return Err(EIO);
        }
        let block = 1usize.checked_shl(header[2].into()).ok_or(EIO)?;
        let layout = Layout::new(u64at(inode, 16), hash, block, sector)?;
        Ok(Self { header, layout })
    }
    pub fn check_storage(&self, fs: &Tree, ino: u64) -> Result<()> {
        let end = 1 + HEADER_SIZE as u64 + u64::from(u32at(&self.header, 4));
        for (kind, start, end) in [(DESC, 1, end), (MERKLE, 0, self.layout.bytes)] {
            let first = fs.items.partition_point(|i| i.key < Key(ino, kind, start));
            let mut pos = start;
            for item in fs.items[first..]
                .iter()
                .take_while(|i| i.key.0 == ino && i.key.1 == kind)
            {
                if item.key.2 != pos || item.data.is_empty() {
                    return Err(EIO);
                }
                pos = pos.checked_add(item.data.len() as u64).ok_or(EIO)?;
            }
            if pos != end {
                return Err(EIO);
            }
        }
        Ok(())
    }
    pub fn salt(&self) -> &[u8] {
        &self.header[SALT..SALT + self.header[3] as usize]
    }
    pub fn signature(&self, fs: &Tree, ino: u64) -> Result<Bytes> {
        let mut result = Bytes::zeros(u32at(&self.header, 4) as usize)?;
        bytes(fs, ino, DESC, 1 + HEADER_SIZE as u64, &mut result)?;
        Ok(result)
    }
    fn canonical(&self) -> [u8; HEADER_SIZE] {
        let mut header = self.header;
        put32(&mut header, 4, 0);
        header
    }
}

// Verify a leaf hash block all the way to the root in the descriptor. Its
// digests can then serve every requested file block covered by that leaf.
fn leaf(
    desc: &Descriptor,
    fs: &Tree,
    ino: u64,
    mut idx: u64,
    work: &mut [u8],
    out: &mut [u8],
) -> Result<()> {
    let p = &desc.layout;
    let split = work.len() - p.block;
    let mut digest = [0u8; 64];
    let width = p.hash.size();
    let mut slot = 0;
    for (level, &start) in p.starts.iter().enumerate() {
        bytes(
            fs,
            ino,
            MERKLE,
            start + idx * p.block as u64,
            &mut work[split..],
        )?;
        if level == 0 {
            out.copy_from_slice(&work[split..]);
        } else if digest[..width] != work[split + slot..split + slot + width] {
            return Err(EIO);
        }
        p.hash.digest(work, &mut digest);
        slot = (idx % p.arity) as usize * width;
        idx /= p.arity;
    }
    if digest[..width] != desc.header[ROOT..ROOT + width] {
        return Err(EIO);
    }
    Ok(())
}

pub(super) fn read(v: &Volume, ino: u64, inode: &[u8], off: u64, out: &mut [u8]) -> Result<usize> {
    let desc = Descriptor::load(&v.t.fs, ino, inode, v.d.sector)?;
    let size = u64at(inode, 16);
    let n = out
        .len()
        .min(usize::try_from(size.saturating_sub(off)).unwrap_or(usize::MAX));
    if n == 0 {
        return Ok(0);
    }
    let p = &desc.layout;
    let width = p.hash.size();
    let mut work = p.work(desc.salt())?;
    let prefix = work.len() - p.block;
    let mut hashes = Bytes::zeros(if p.starts.is_empty() { 0 } else { p.block })?;
    let mut loaded = None;
    let mut done = 0;
    while done < n {
        let at = off + done as u64;
        let block = at / p.block as u64;
        let group = block / p.arity;
        let expected = if p.starts.is_empty() {
            &desc.header[ROOT..ROOT + width]
        } else {
            if loaded != Some(group) {
                leaf(&desc, &v.t.fs, ino, group, &mut work, &mut hashes)?;
                loaded = Some(group);
            }
            let slot = (block % p.arity) as usize * width;
            &hashes[slot..slot + width]
        };
        let length = v.read_unverified(ino, inode, block * p.block as u64, &mut work[prefix..])?;
        work[prefix + length..].fill(0);
        let mut digest = [0; 64];
        p.hash.digest(&work, &mut digest);
        if digest[..width] != *expected {
            return Err(EIO);
        }
        let within = (at % p.block as u64) as usize;
        let take = (p.block - within).min(n - done);
        out[done..done + take].copy_from_slice(&work[prefix + within..prefix + within + take]);
        done += take;
    }
    Ok(n)
}

impl Volume {
    fn enable_verity(
        &mut self,
        handle: u64,
        algorithm: u32,
        block: usize,
        salt: &[u8],
        sig: &[u8],
    ) -> Result<()> {
        if salt.len() > 32 || sig.len() > MAX_DESCRIPTOR - HEADER_SIZE {
            return Err(-90);
        }
        let ino = self.enter(handle)?;
        let inode = self.inode(ino)?;
        if self.readonly || self.subvol_readonly {
            return Err(-30);
        }
        if enabled(inode) {
            return Err(-17);
        }
        if u32at(inode, 52) & 0o170000 != 0o100000 {
            return Err(-22);
        }
        if u64at(inode, 64) & (1 << 2) != 0 {
            return Err(UNSUPPORTED);
        }
        if u64at(inode, 64) & ((1 << 6) | (1 << 7)) != 0 {
            return Err(-1);
        }
        let size = u64at(inode, 16);
        let p = Layout::new(size, Hash::from_id(algorithm)?, block, self.d.sector)?;
        let mut tx = Transaction::begin(self)?;
        let mut header = [0; HEADER_SIZE];
        header[0] = 1;
        header[1] = algorithm as u8;
        header[2] = block.ilog2() as u8;
        header[3] = salt.len() as u8;
        put32(&mut header, 4, sig.len() as u32);
        put64(&mut header, 8, size);
        header[SALT..SALT + salt.len()].copy_from_slice(salt);
        let mut work = p.work(salt)?;
        let prefix = work.len() - block;
        let width = p.hash.size();
        let mut parent = Bytes::zeros(block)?;
        let mut children = size.div_ceil(block as u64);
        for level in 0..=p.starts.len() {
            for idx in 0..children {
                if level == 0 {
                    let n =
                        self.read_unverified(ino, inode, idx * block as u64, &mut work[prefix..])?;
                    work[prefix + n..].fill(0);
                } else {
                    bytes(
                        &tx.trees.fs,
                        ino,
                        MERKLE,
                        p.starts[level - 1] + idx * block as u64,
                        &mut work[prefix..],
                    )?;
                }
                if children == 1 {
                    p.hash.digest(&work, &mut header[ROOT..ROOT + width]);
                } else {
                    let slot = (idx % p.arity) as usize * width;
                    p.hash.digest(&work, &mut parent[slot..slot + width]);
                    if slot + width == block || idx + 1 == children {
                        store(
                            &mut tx.trees.fs,
                            ino,
                            MERKLE,
                            p.starts[level] + idx / p.arity * block as u64,
                            &parent,
                        )?;
                        parent.fill(0);
                    }
                }
            }
            children = children.div_ceil(p.arity);
        }
        let mut info = Bytes::zeros(25)?;
        put64(&mut info, 0, (HEADER_SIZE + sig.len()) as u64);
        tx.trees.fs.add(Key(ino, DESC, 0), info)?;
        store(&mut tx.trees.fs, ino, DESC, 1, &header)?;
        store(&mut tx.trees.fs, ino, DESC, 1 + HEADER_SIZE as u64, sig)?;
        let i = tx.trees.fs.edit(Key(ino, INODE_ITEM, 0), 160)?;
        put64(i, 64, u64at(inode, 64) | FLAG);
        put64(i, 8, tx.gen);
        let compat = u64at(&tx.disk.sb, 180);
        put64(&mut tx.disk.sb, 180, compat | FEATURE);
        tx.commit(self)
    }
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_verity_enable(
    v: &mut Volume,
    handle: u64,
    alg: u32,
    block: u32,
    salt: *const u8,
    salt_len: usize,
    sig: *const u8,
    sig_len: usize,
) -> i32 {
    let salt = if salt_len == 0 {
        &[]
    } else {
        slice::from_raw_parts(salt, salt_len)
    };
    let sig = if sig_len == 0 {
        &[]
    } else {
        slice::from_raw_parts(sig, sig_len)
    };
    result(v.enable_verity(handle, alg, block as usize, salt, sig))
}

#[no_mangle]
pub extern "C" fn a20_btrfs_verity_measure(
    v: &mut Volume,
    handle: u64,
    alg: &mut u16,
    size: &mut u16,
    out: &mut [u8; 64],
) -> i32 {
    result((|| {
        let ino = v.enter(handle)?;
        let desc = Descriptor::load(&v.t.fs, ino, v.inode(ino)?, v.d.sector)?;
        let width = desc.layout.hash.size();
        if (*size as usize) < width {
            return Err(-75);
        }
        *size = width as u16;
        *alg = desc.header[1].into();
        desc.layout.hash.digest(&desc.canonical(), out);
        Ok(())
    })())
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_verity_metadata(
    v: &mut Volume,
    handle: u64,
    kind: u64,
    offset: u64,
    buf: *mut u8,
    len: usize,
) -> i32 {
    let r = (|| {
        let ino = v.enter(handle)?;
        let desc = Descriptor::load(&v.t.fs, ino, v.inode(ino)?, v.d.sector)?;
        let size = match kind {
            1 => desc.layout.bytes,
            2 => HEADER_SIZE as u64,
            3 => {
                let n = u32at(&desc.header, 4);
                if n == 0 {
                    return Err(-61);
                }
                n as u64
            }
            _ => return Err(-22),
        };
        let n = len.min(usize::try_from(size.saturating_sub(offset)).unwrap_or(usize::MAX));
        if n == 0 {
            return Ok(0);
        }
        let out = slice::from_raw_parts_mut(buf, n);
        match kind {
            1 => bytes(&v.t.fs, ino, MERKLE, offset, out)?,
            2 => out.copy_from_slice(&desc.canonical()[offset as usize..offset as usize + n]),
            _ => bytes(&v.t.fs, ino, DESC, 1 + HEADER_SIZE as u64 + offset, out)?,
        }
        Ok(n as i32)
    })();
    r.unwrap_or_else(|e| e)
}
