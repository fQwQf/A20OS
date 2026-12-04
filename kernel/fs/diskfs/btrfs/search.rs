//! Read-only Btrfs management queries. TREE_SEARCH returns raw on-disk item
//! bytes preceded by a native-endian header containing the leaf generation.
use super::*;

#[repr(C)]
pub struct Query {
    tree: u64,
    min_object: u64,
    max_object: u64,
    min_offset: u64,
    max_offset: u64,
    min_gen: u64,
    max_gen: u64,
    min_type: u32,
    max_type: u32,
    count: u32,
    padding: u32,
    reserved: [u64; 4],
}

#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_search(
    v: &mut Volume,
    handle: u64,
    q: &mut Query,
    data: *mut u8,
    capacity: usize,
    used: &mut usize,
    v2: i32,
) -> i32 {
    result((|| {
        if v.failed {
            return Err(EIO);
        }
        let id = if q.tree == 0 {
            v.object(handle)?.tree
        } else {
            q.tree
        };
        let (block, generation) = match id {
            1 | 3 => {
                let sb = &v.d.sb;
                if id == 1 {
                    (
                        Block {
                            addr: u64at(sb, 80),
                            level: sb[198],
                        },
                        u64at(sb, 72),
                    )
                } else {
                    (
                        Block {
                            addr: u64at(sb, 88),
                            level: sb[199],
                        },
                        u64at(sb, 164),
                    )
                }
            }
            _ => {
                let r = v.t.root.require(subvolume::root_key(&v.t.root, id)?, 239)?;
                (
                    Block {
                        addr: u64at(r, 176),
                        level: r[238],
                    },
                    u64at(r, 160),
                )
            }
        };
        let mut leaves = List::new();
        let tree =
            v.d.load_tree_leaves(id, block, generation, Some(&mut leaves))?;
        let out = slice::from_raw_parts_mut(data, capacity);
        let maximum = q.count;
        q.count = 0;
        *used = 0;
        let min = Key(q.min_object, q.min_type as u8, q.min_offset);
        let max = Key(q.max_object, q.max_type as u8, q.max_offset);
        for leaf in leaves
            .iter()
            .filter(|l| q.min_gen <= l.generation && l.generation <= q.max_gen)
        {
            for i in &tree.items[leaf.start..leaf.end] {
                if i.key < min {
                    continue;
                }
                if i.key > max || q.count == maximum {
                    return Ok(());
                }
                let mut len = i.data.len();
                if 32 + len > capacity - *used {
                    if q.count > 0 {
                        return Ok(());
                    }
                    if v2 != 0 || capacity < 32 {
                        *used = 32 + len;
                        return Err(-75);
                    }
                    // V1 reports an oversized first item with a zero length.
                    len = 0;
                }
                let entry = &mut out[*used..*used + 32 + len];
                put64(entry, 0, leaf.generation);
                put64(entry, 8, i.key.0);
                put64(entry, 16, i.key.2);
                put32(entry, 24, u32::from(i.key.1));
                put32(entry, 28, len as u32);
                entry[32..].copy_from_slice(&i.data[..len]);
                *used += entry.len();
                q.count += 1;
                if len != i.data.len() {
                    return Ok(());
                }
            }
        }
        Ok(())
    })())
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SpaceInfo {
    pub flags: u64,
    pub total: u64,
    pub used: u64,
}

// BTRFS_IOC_SPACE_INFO counts logical block-group bytes. Mirror copies
// contribute to physical device usage but are counted once in these rows.
#[no_mangle]
pub unsafe extern "C" fn a20_btrfs_space_info(
    v: &mut Volume,
    rows: *mut SpaceInfo,
    slots: usize,
    count: &mut u64,
) -> i32 {
    *count = 0;
    result((|| {
        if v.failed {
            return Err(EIO);
        }
        let rows = if slots == 0 {
            &mut [][..]
        } else {
            slice::from_raw_parts_mut(rows, slots)
        };
        let on_disk;
        let groups = if v.readonly && slots != 0 {
            let id = if u64at(&v.d.sb, 180) & 8 != 0 { 11 } else { 2 };
            on_disk = load_root(&mut v.d, &v.t.root, id)?;
            &on_disk
        } else {
            v.t.groups.as_ref().unwrap_or(&v.t.ext)
        };
        for kind in [1, 2, 4, 5] {
            for profile in [64, 16, 32, 8, 0, 128, 256, 512, 1024] {
                let flags = kind | profile;
                let mut row = SpaceInfo {
                    flags,
                    ..SpaceInfo::default()
                };
                for c in v.d.chunks.iter().filter(|c| c.flags == flags) {
                    row.total = row.total.checked_add(c.len).ok_or(EIO)?;
                    if slots != 0 {
                        let item = groups.require(Key(c.start, 192, c.len), 24)?;
                        let used = u64at(item, 0);
                        if u64at(item, 16) != flags || used > c.len {
                            return Err(EIO);
                        }
                        row.used += used;
                    }
                }
                if row.total == 0 {
                    continue;
                }
                if slots != 0 {
                    rows[*count as usize] = row;
                }
                *count += 1;
                if slots != 0 && *count as usize == slots {
                    return Ok(());
                }
            }
        }
        // This allocator has no separately charged global block reserve.
        if slots != 0 {
            rows[*count as usize] = SpaceInfo {
                flags: 1 << 49,
                ..SpaceInfo::default()
            };
        }
        *count += 1;
        Ok(())
    })())
}

#[no_mangle]
pub extern "C" fn a20_btrfs_fs_info(v: &Volume, flags: u64, out: &mut [u8; 1024]) -> i32 {
    if v.failed {
        return EIO;
    }
    let sb = &v.d.sb;
    put64(
        out,
        0,
        v.d.members.iter().map(Device::id).max().unwrap_or(0),
    );
    put64(out, 8, u64at(sb, 136));
    out[16..32].copy_from_slice(&sb[32..48]);
    put32(out, 32, v.d.node as u32);
    put32(out, 36, v.d.sector as u32);
    put32(out, 40, v.d.sector as u32);
    put64(out, 48, flags & 7);
    if flags & 1 != 0 {
        put16(out, 44, u16at(sb, 196));
        put16(out, 46, v.d.csum.size() as u16);
    }
    if flags & 2 != 0 {
        put64(out, 56, u64at(sb, 72));
    }
    if flags & 4 != 0 {
        out[64..80].copy_from_slice(device::metadata_uuid(sb));
    }
    0
}

#[no_mangle]
pub extern "C" fn a20_btrfs_dev_info(v: &Volume, info: &mut [u8; 4096], index: &mut usize) -> i32 {
    if v.failed {
        return EIO;
    }
    let id = u64at(info, 0);
    let uuid = &info[8..24];
    if let Some((i, dev)) =
        v.d.members
            .iter()
            .enumerate()
            .find(|(_, dev)| dev.id() == id && (uuid == [0; 16] || uuid == &dev.item[66..82]))
    {
        *index = i;
        info[8..24].copy_from_slice(&dev.item[66..82]);
        put64(info, 24, u64at(&dev.item, 16));
        put64(info, 32, dev.size());
        info[40..56].copy_from_slice(&v.d.sb[32..48]);
        0
    } else {
        -19
    }
}

#[no_mangle]
pub extern "C" fn a20_btrfs_features(v: &Volume, out: &mut [u64; 3]) -> i32 {
    if v.failed {
        return EIO;
    }
    *out = [
        u64at(&v.d.sb, 172),
        u64at(&v.d.sb, 180),
        u64at(&v.d.sb, 188),
    ];
    0
}
