//! Little-endian Btrfs disk keys, item tables and block-device mapping.
//! Offsets follow the packed structures in the Btrfs on-disk format.
use super::*;
pub type Bytes = List<u8>;
pub const HEADER: usize = 101;
pub const ITEM: usize = 25;
pub const PTR: usize = 33;
pub const MIRRORS: [u64; 3] = [64 << 10, 64 << 20, 256 << 30];
pub const INODE_ITEM: u8 = 1;
pub const INODE_REF: u8 = 12;
pub const ORPHAN_ITEM: u8 = 48;
pub const DIR_ITEM: u8 = 84;
pub const DIR_INDEX: u8 = 96;
pub const EXTENT_CSUM: u8 = 128;
pub const ROOT_ITEM: u8 = 132;

pub fn u16at(p: &[u8], o: usize) -> u16 {
    u16::from_le_bytes(p[o..o + 2].try_into().unwrap())
}
pub fn u32at(p: &[u8], o: usize) -> u32 {
    u32::from_le_bytes(p[o..o + 4].try_into().unwrap())
}
pub fn u64at(p: &[u8], o: usize) -> u64 {
    u64::from_le_bytes(p[o..o + 8].try_into().unwrap())
}
pub fn put16(p: &mut [u8], o: usize, v: u16) {
    p[o..o + 2].copy_from_slice(&v.to_le_bytes());
}
pub fn put32(p: &mut [u8], o: usize, v: u32) {
    p[o..o + 4].copy_from_slice(&v.to_le_bytes());
}
pub fn put64(p: &mut [u8], o: usize, v: u64) {
    p[o..o + 8].copy_from_slice(&v.to_le_bytes());
}

const fn crc_table() -> [u32; 256] {
    let mut table = [0; 256];
    let mut i = 0;
    while i < 256 {
        let mut c = i as u32;
        let mut n = 0;
        while n < 8 {
            c = (c >> 1) ^ (0x82f63b78 & (c & 1).wrapping_neg());
            n += 1;
        }
        table[i] = c;
        i += 1;
    }
    table
}
const CRC: [u32; 256] = crc_table();
pub fn crc(mut seed: u32, bytes: &[u8]) -> u32 {
    for &b in bytes {
        seed = (seed >> 8) ^ CRC[((seed as u8) ^ b) as usize];
    }
    seed
}
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Default, Debug)]
pub struct Key(pub u64, pub u8, pub u64);
impl Key {
    pub fn read(p: &[u8]) -> Self {
        Self(u64at(p, 0), p[8], u64at(p, 9))
    }
    pub fn write(self, p: &mut [u8]) {
        put64(p, 0, self.0);
        p[8] = self.1;
        put64(p, 9, self.2);
    }
}

pub struct Entry {
    pub key: Key,
    pub data: Bytes,
}
#[derive(Copy, Clone)]
pub struct Block {
    pub addr: u64,
    pub level: u8,
}
#[derive(Clone, Copy)]
pub(super) struct BlockGeneration {
    pub block: Block,
    pub generation: u64,
}
pub struct LeafRange {
    pub generation: u64,
    pub addr: u64,
    pub owner: u64,
    pub start: usize,
    pub end: usize,
}
pub struct Tree {
    pub items: List<Entry>,
    pub blocks: List<Block>,
}
impl Tree {
    pub fn new() -> Self {
        Self {
            items: List::new(),
            blocks: List::new(),
        }
    }
    pub fn fork(&self) -> Result<Self> {
        let mut items = List::new();
        for i in self.items.iter() {
            items.push(Entry {
                key: i.key,
                data: Bytes::from_slice(&i.data)?,
            })?;
        }
        Ok(Self {
            items,
            blocks: List::from_slice(&self.blocks)?,
        })
    }
    pub fn pos(&self, key: Key) -> core::result::Result<usize, usize> {
        self.items.binary_search_by_key(&key, |i| i.key)
    }
    pub fn require(&self, key: Key, size: usize) -> Result<&[u8]> {
        let d = &self.items[self.pos(key).map_err(|_| EIO)?].data;
        if d.len() < size {
            Err(EIO)
        } else {
            Ok(d)
        }
    }
    pub fn edit(&mut self, key: Key, size: usize) -> Result<&mut [u8]> {
        let pos = self.pos(key).map_err(|_| EIO)?;
        let d = &mut self.items[pos].data;
        if d.len() < size {
            Err(EIO)
        } else {
            Ok(d)
        }
    }
    pub fn add(&mut self, key: Key, data: Bytes) -> Result<()> {
        match self.pos(key) {
            Err(pos) => self.items.insert(pos, Entry { key, data }),
            Ok(_) => Err(EIO),
        }
    }
    pub fn take(&mut self, key: Key) -> Result<Bytes> {
        let i = self.pos(key).map_err(|_| EIO)?;
        Ok(self.items.remove(i).data)
    }
}

impl Disk {
    pub fn load_tree(&mut self, owner: u64, block: Block, gen: u64) -> Result<Tree> {
        self.load_tree_leaves(owner, block, gen, None)
    }
    pub fn load_tree_leaves(
        &mut self,
        owner: u64,
        block: Block,
        gen: u64,
        leaves: Option<&mut List<LeafRange>>,
    ) -> Result<Tree> {
        self.load_tree_details(owner, block, gen, leaves, None)
    }
    pub(super) fn load_tree_details(
        &mut self,
        owner: u64,
        block: Block,
        gen: u64,
        mut leaves: Option<&mut List<LeafRange>>,
        mut blocks: Option<&mut List<BlockGeneration>>,
    ) -> Result<Tree> {
        let mut tree = Tree::new();
        self.load_node(&mut tree, owner, block, gen, None, &mut leaves, &mut blocks)?;
        Ok(tree)
    }
    fn load_node(
        &mut self,
        tree: &mut Tree,
        owner: u64,
        b: Block,
        gen: u64,
        first: Option<Key>,
        leaves: &mut Option<&mut List<LeafRange>>,
        blocks: &mut Option<&mut List<BlockGeneration>>,
    ) -> Result<()> {
        if b.level > 7 || b.addr % self.sector as u64 != 0 || b.addr == 0 {
            return Err(EIO);
        }
        let mut buf = Bytes::zeros(self.node)?;
        self.read(b.addr, &mut buf, |p| {
            self.csum.matches(&p[32..], &p[..32])
                && &p[32..48] == device::metadata_uuid(&self.sb)
                && u64at(p, 48) == b.addr
                && u64at(p, 80) == gen
                // Descendants shared with a snapshot retain their original tree owner.
                && (u64at(p, 88) == owner || (first.is_some() && subvolume::is_filesystem(owner) && subvolume::is_filesystem(u64at(p, 88))))
                && p[100] == b.level
        })?;
        if owner == 3 && first.is_none() {
            self.chunk_uuid.copy_from_slice(&buf[64..80]);
        }
        tree.blocks.push(b)?;
        if let Some(blocks) = blocks {
            blocks.push(BlockGeneration { block: b, generation: gen })?;
        }
        let n = u32at(&buf, 96) as usize;
        let unit = if b.level == 0 { ITEM } else { PTR };
        if n > (buf.len() - HEADER) / unit || (n == 0 && (first.is_some() || b.level != 0)) {
            return Err(EIO);
        }
        let mut top = buf.len();
        let mut prev = None;
        let start_item = tree.items.len();
        for (i, item) in buf[HEADER..HEADER + n * unit]
            .chunks_exact(unit)
            .enumerate()
        {
            let key = Key::read(item);
            if (i == 0 && first.is_some_and(|k| k != key)) || prev.is_some_and(|k| k >= key) {
                return Err(EIO);
            }
            prev = Some(key);
            if b.level > 0 {
                self.load_node(
                    tree,
                    owner,
                    Block {
                        addr: u64at(item, 17),
                        level: b.level - 1,
                    },
                    u64at(item, 25),
                    Some(key),
                    leaves,
                    blocks,
                )?;
            } else {
                let len = u32at(item, 21) as usize;
                let start = top.checked_sub(len).ok_or(EIO)?;
                if start < HEADER + n * unit
                    || start - HEADER != u32at(item, 17) as usize
                    || tree.items.last().is_some_and(|last| last.key >= key)
                {
                    return Err(EIO);
                }
                tree.items.push(Entry {
                    key,
                    data: Bytes::from_slice(&buf[start..top])?,
                })?;
                top = start;
            }
        }
        if b.level == 0 {
            if let Some(ranges) = leaves {
                ranges.push(LeafRange {
                    generation: gen,
                    addr: b.addr,
                    owner: u64at(&buf, 88),
                    start: start_item,
                    end: tree.items.len(),
                })?;
            }
        }
        Ok(())
    }
}
