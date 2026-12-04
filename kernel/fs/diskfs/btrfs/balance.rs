//! Linux balance control, filters and persistent balance item. Relocating one
//! block group per transaction permits foreground writes between commits.
use super::*;
use core::sync::atomic::{AtomicU32, Ordering};

pub(super) const RUNNING: u32 = 6;
const ITEM_KEY: Key = Key(u64::MAX - 3, 248, 0);
const SINGLE: u64 = 1 << 48;
const CONVERT: u64 = 256;
const SOFT: u64 = 512;
const TYPES: [u64; 3] = [1, 4, 2];

#[repr(C)]
#[derive(Default, Clone, Copy, PartialEq, Eq)]
pub struct Filter {
    pub profiles: u64,
    pub usage: u64,
    pub devid: u64,
    pub pstart: u64,
    pub pend: u64,
    pub vstart: u64,
    pub vend: u64,
    pub target: u64,
    pub flags: u64,
    pub limit: u64,
    pub stripes: u64,
    reserved: [u64; 6],
}
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Args {
    pub flags: u64,
    pub state: u64,
    pub filters: [Filter; 3],
    pub expected: u64,
    pub considered: u64,
    pub completed: u64,
}
const _: () = assert!(core::mem::size_of::<Filter>() == 136 && core::mem::size_of::<Args>() == 448);

pub(super) struct Job {
    args: Args,
    work: List<(u64, bool)>,
    position: usize,
    no_space: bool,
}

pub(super) fn copies(profile: u64) -> Result<usize> {
    match profile {
        0 | 8 | 128 | 256 => Ok(1),
        16 | 32 | 64 => Ok(2),
        512 => Ok(3),
        1024 => Ok(4),
        _ => Err(-22),
    }
}

pub(super) fn min_devices(profile: u64, copies: usize) -> usize {
    if profile == 32 {
        1
    } else {
        copies + raid56::parity(profile)
    }
}

impl Filter {
    fn disk_profile(&self) -> u64 {
        self.target & !SINGLE
    }
    fn limit_range(&self) -> (u64, u64) {
        if self.flags & 32 != 0 {
            (0, self.limit)
        } else if self.flags & 64 != 0 {
            (self.limit as u32 as u64, self.limit >> 32)
        } else {
            (0, u64::MAX)
        }
    }
    fn matches(&self, v: &Volume, c: Chunk) -> Result<bool> {
        let flags = self.flags;
        let profile = if c.profile() == 0 {
            SINGLE
        } else {
            c.profile()
        };
        if flags & 1 != 0 && profile & self.profiles == 0
            || flags & (CONVERT | SOFT) == CONVERT | SOFT && self.target == profile
            || flags & 16 != 0 && (c.start >= self.vend || c.start + c.len <= self.vstart)
            || flags & 128 != 0
                && (c.count < self.stripes as u32 as usize
                    || c.count > (self.stripes >> 32) as usize)
        {
            return Ok(false);
        }
        if flags & 4 != 0
            && !c.stripes(&v.d).iter().any(|s| {
                v.d.members[s.dev].id() == self.devid
                    && (flags & 8 == 0
                        || s.offset < self.pend && self.pstart < s.offset + c.physical_len())
            })
        {
            return Ok(false);
        }
        if flags & (2 | 1024) != 0 {
            let groups = v.t.groups.as_ref().unwrap_or(&v.t.ext);
            let used = u64at(groups.require(Key(c.start, 192, c.len), 24)?, 0);
            let (lo, hi) = if flags & 2 != 0 {
                (0, self.usage)
            } else {
                (self.usage as u32 as u64, self.usage >> 32)
            };
            let threshold = |pct: u64| ((c.len as u128 * pct.min(100) as u128) / 100) as u64;
            if used < threshold(lo) || used >= if hi == 0 { 1 } else { threshold(hi) } {
                return Ok(false);
            }
        }
        Ok(true)
    }
}

impl Args {
    fn validate(&self, v: &Volume) -> Result<()> {
        if self.flags & !31 != 0 || self.flags & 7 == 0 {
            return Err(-22);
        }
        if v.d.chunks.iter().any(|c| c.flags & 7 == 5)
            && self.flags & 5 != 0
            && (self.flags & 5 != 5 || self.filters[0] != self.filters[1])
        {
            return Err(-22);
        }
        for (f, kind) in self.filters.iter().zip(TYPES) {
            if self.flags & kind == 0 {
                continue;
            }
            if f.flags & !2047 != 0 {
                return Err(UNSUPPORTED);
            }
            if f.flags & SOFT != 0 && f.flags & CONVERT == 0
                || f.flags & 8 != 0 && f.flags & 4 == 0
                || f.flags & (2 | 1024) == 2 | 1024
                || f.flags & (32 | 64) == 32 | 64
            {
                return Err(-22);
            }
            if f.flags & CONVERT == 0 {
                continue;
            }
            if f.target.count_ones() != 1 {
                return Err(-22);
            }
            let profile = f.disk_profile();
            if v.d.zone_size != 0
                && (raid56::parity(profile) != 0 || (kind == 1 && profile != 0 && v.d.rst.is_none()))
            {
                return Err(UNSUPPORTED);
            }
            let copies = copies(profile)?;
            let min = min_devices(profile, copies);
            if v.d.members.iter().filter(|m| m.present()).count() < min {
                return Err(-22);
            }
            if kind & 6 != 0
                && copies == 1
                && raid56::parity(profile) == 0
                && self.flags & 8 == 0
                && v.d
                    .chunks
                    .iter()
                    .any(|&c| {
                        chunk_type(c) & kind != 0
                            && evacuate::relocatable(v, c)
                            && (c.copies > 1 || c.parity() != 0)
                    })
            {
                return Err(-22);
            }
        }
        Ok(())
    }

    fn decode(tree: &Tree) -> Result<Self> {
        if tree.pos(ITEM_KEY).is_err() {
            return Err(-107);
        }
        let bytes = tree.require(ITEM_KEY, 448)?;
        let mut args = Args {
            flags: u64at(bytes, 0),
            ..Default::default()
        };
        // All supported A20 targets are little-endian. The 136-byte filters
        // are identical in the Linux ioctl and on disk, with no implicit padding.
        for (f, src) in args.filters.iter_mut().zip(bytes[8..416].chunks_exact(136)) {
            *f = unsafe { core::ptr::read_unaligned(src.as_ptr().cast::<Filter>()) };
        }
        Ok(args)
    }
    fn encode(&self) -> Result<Bytes> {
        let mut bytes = Bytes::zeros(448)?;
        put64(&mut bytes, 0, self.flags & !16);
        for (mut f, dst) in self
            .filters
            .into_iter()
            .zip(bytes[8..416].chunks_exact_mut(136))
        {
            f.reserved.fill(0);
            unsafe {
                core::ptr::write_unaligned(dst.as_mut_ptr().cast::<Filter>(), f);
            }
        }
        Ok(bytes)
    }
}

#[no_mangle]
pub extern "C" fn a20_btrfs_balance_pending(v: &Volume) -> bool {
    pending(v)
}
pub(super) fn pending(v: &Volume) -> bool {
    v.t.root.pos(ITEM_KEY).is_ok()
}
// Consult the transaction's own root: the initial balance commit can itself
// grow metadata, and concurrent foreground writes can also allocate chunks.
pub(super) fn allocation_target(root: &Tree, kind: u64, online: usize) -> Result<Option<u64>> {
    let kind = if kind == remap::METADATA { 4 } else { kind };
    let args = match Args::decode(root) {
        Ok(args) => args,
        Err(-107) => return Ok(None),
        Err(e) => return Err(e),
    };
    let k = TYPES.iter().position(|&t| t == kind).ok_or(EIO)?;
    let f = &args.filters[k];
    if args.flags & kind == 0 || f.flags & CONVERT == 0 {
        return Ok(None);
    }
    let profile = f.disk_profile();
    let copies = copies(profile)?;
    Ok((online >= min_devices(profile, copies)).then_some(profile))
}

pub(super) fn enable_profile(d: &mut Disk, profile: u64) {
    let feature = match profile {
        128 | 256 => 1 << 7,
        512 | 1024 => 1 << 11,
        _ => 0,
    };
    if feature != 0 {
        let incompat = u64at(&d.sb, 188) | feature;
        put64(&mut d.sb, 188, incompat);
    }
}

fn writable(v: &Volume) -> Result<()> {
    if v.readonly {
        Err(-30)
    } else if v.failed {
        Err(EIO)
    } else {
        Ok(())
    }
}
fn chunk_type(c: Chunk) -> u64 {
    if c.flags & remap::METADATA != 0 {
        4
    } else {
        c.flags & 7
    }
}
fn filter_index(c: Chunk) -> usize {
    if c.flags & 1 != 0 {
        0
    } else if c.flags & 2 != 0 {
        2
    } else {
        1
    }
}

pub(super) fn start(v: &mut Volume, mut args: Args) -> Result<()> {
    writable(v)?;
    if v.pending_replace.is_some() { return Err(-16); }
    let resume = args.flags & 16 != 0;
    if resume {
        if let Some(job) = &mut v.balance {
            if job.args.state != 0 {
                return Err(-115);
            }
            job.args.state = 1;
            return Ok(());
        }
        args = Args::decode(&v.t.root)?;
        for f in &mut args.filters {
            if f.flags & CONVERT != 0 {
                f.flags |= SOFT;
            } else if f.flags & (2 | 1024) == 0 {
                f.flags |= 2;
                f.usage = 90;
            }
        }
    } else if pending(v) {
        return Err(-115);
    }
    args.validate(v)?;
    args.state = 1;
    args.expected = 0;
    args.considered = 0;
    args.completed = 0;
    let mut work = List::new();
    let mut counts = [0u64; 3];
    let candidates = || v.d.chunks.iter().rev().copied().filter(|&c| evacuate::relocatable(v, c));
    for c in candidates() {
        let k = filter_index(c);
        let f = &args.filters[k];
        let selected =
            args.flags & chunk_type(c) != 0 && counts[k] < f.limit_range().1 && f.matches(v, c)?;
        if selected {
            counts[k] += 1;
        }
        work.push((c.start, selected))?;
    }
    for ((_, selected), c) in work.iter_mut().zip(candidates()) {
        let k = filter_index(c);
        *selected &= counts[k] >= args.filters[k].limit_range().0;
        args.expected += u64::from(*selected);
    }
    if !resume {
        let mut tx = Transaction::begin_with_fs(v, false)?;
        tx.trees.root.add(ITEM_KEY, args.encode()?)?;
        tx.commit(v)?;
    }
    v.balance = Some(Job {
        args,
        work,
        position: 0,
        no_space: false,
    });
    Ok(())
}

pub(super) fn finish(v: &mut Volume) -> Result<()> {
    if !pending(v) {
        return Err(-107);
    }
    // Dropping the request leaves committed relocation maps usable.
    let mut tx = Transaction::begin_with_fs(v, false)?;
    tx.trees.root.take(ITEM_KEY)?;
    tx.commit(v)?;
    v.balance = None;
    Ok(())
}

// Returns true if another group remains. A failed copy never publishes its map.
pub(super) fn step(v: &mut Volume, state: &AtomicU32, out: &mut Args) -> Result<bool> {
    writable(v)?;
    let job = v.balance.as_ref().ok_or(-107)?;
    if state.load(Ordering::Acquire) != RUNNING {
        return Err(-125);
    }
    let Some(&(logical, selected)) = job.work.get(job.position) else {
        *out = job.args;
        out.state = 0;
        let no_space = job.no_space;
        finish(v)?;
        return if no_space { Err(-28) } else { Ok(false) };
    };
    let mut relocated = false;
    let mut no_space = false;
    if selected {
        if let Ok(i) = v.d.chunks.binary_search_by_key(&logical, |c| c.start) {
            let c = v.d.chunks[i];
            let f = job.args.filters[filter_index(c)];
            if evacuate::relocatable(v, c) && f.matches(v, c)? {
                let profile = if f.flags & CONVERT != 0 {
                    f.disk_profile()
                } else {
                    c.profile()
                };
                let mut tx = Transaction::begin_with_fs(v, false)?;
                let old_zones = if v.d.zone_size != 0 && v.d.has_native_zones() {
                    List::from_slice(c.stripes(&v.d))?
                } else {
                    List::new()
                };
                let result = if v.d.zone_size != 0 {
                    tx.reclaim_zoned_group(v, c, profile, state)
                } else {
                    tx.balance_group(v, c, profile, state)
                };
                match result.and_then(|()| {
                    if state.load(Ordering::Acquire) != RUNNING {
                        return Err(-125);
                    }
                    tx.commit(v)
                }) {
                    Ok(()) => {
                        v.d.reset_retired_zones(&old_zones)?;
                        relocated = true;
                    }
                    Err(-28) if !v.failed => no_space = true,
                    Err(e) => return Err(e),
                }
            }
        }
    }
    let job = v.balance.as_mut().ok_or(EIO)?;
    job.no_space |= no_space;
    job.position += 1;
    job.args.considered += 1;
    job.args.completed += u64::from(relocated);
    *out = job.args;
    Ok(true)
}

#[no_mangle]
pub extern "C" fn a20_btrfs_balance_start(v: &mut Volume, args: &Args) -> i32 {
    result(start(v, *args))
}
#[no_mangle]
pub extern "C" fn a20_btrfs_balance_step(
    v: &mut Volume,
    state: &AtomicU32,
    args: &mut Args,
) -> i32 {
    step(v, state, args).map_or_else(|e| e, i32::from)
}
#[no_mangle]
pub extern "C" fn a20_btrfs_balance_stop(v: &mut Volume, pause: bool) -> i32 {
    if pause {
        if let Some(job) = &mut v.balance {
            job.args.state = 0;
        }
        return 0;
    }
    result(finish(v))
}
#[no_mangle]
pub extern "C" fn a20_btrfs_balance_status(v: &Volume, args: &mut Args) -> i32 {
    let status = v
        .balance
        .as_ref()
        .map(|job| job.args)
        .map_or_else(|| Args::decode(&v.t.root), Ok);
    result(status.map(|a| *args = a))
}

pub(super) fn recover(v: &mut Volume) -> Result<()> {
    if v.readonly || !pending(v) {
        return Ok(());
    }
    let state = AtomicU32::new(RUNNING);
    let mut args = Args {
        flags: 16,
        ..Default::default()
    };
    if start(v, args).is_ok() {
        while let Ok(true) = step(v, &state, &mut args) {}
        if let Some(job) = &mut v.balance {
            job.args.state = 0;
        }
    }
    if v.failed {
        Err(EIO)
    } else {
        Ok(())
    }
}
