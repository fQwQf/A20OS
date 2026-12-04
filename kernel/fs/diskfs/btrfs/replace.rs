//! A replacement keeps the source devid, UUID and physical stripe offsets.
//! No transaction may recycle the source generation while it is being copied.
use super::*;
use core::sync::atomic::{AtomicU32, Ordering};

const KEY: Key = Key(0, 250, 0);
const COPYING: u32 = 5;
const PUBLISHING: u32 = 3;

const STARTED: u64 = 1;
const FINISHED: u64 = 2;
const CANCELED: u64 = 3;
const SUSPENDED: u64 = 4;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Status {
    pub state: u64,
    pub progress: u64,
    pub started: u64,
    pub stopped: u64,
    pub write_errors: u64,
    pub read_errors: u64,
}

#[derive(Clone, Copy)]
pub(super) struct Pending {
    src: u64,
    avoid: bool,
    rewind: bool,
}

pub(super) fn load_status(
    d: &mut Disk,
    root: &Tree,
    target: Option<Device>,
) -> Result<(Status, Option<Pending>)> {
    let dev = load_root(d, root, 4)?;
    let Ok(pos) = dev.pos(KEY) else {
        return if target.is_some() {
            Err(EIO)
        } else {
            Ok((Status::default(), None))
        };
    };
    let p = &dev.items[pos].data;
    if p.len() != 72 {
        return Err(EIO);
    }
    let state = u64at(p, 32);
    if state > SUSPENDED {
        return Err(UNSUPPORTED);
    }
    let pending = if matches!(state, STARTED | SUSPENDED) {
        let src = u64at(p, 0);
        let member = d.members.iter().find(|m| m.id() == src).ok_or(EIO)?;
        if u64at(p, 24) > 1 || u64at(p, 8) > member.size() || u64at(p, 8) > u64at(p, 16) {
            return Err(EIO);
        }
        if target.is_some_and(|t| {
            t.io.capacity < member.size()
                || t.size() != member.size()
                || d.members.iter().any(|m| m.item[66..82] == t.item[66..82])
        }) {
            return Err(-22);
        }
        Some(Pending {
            src,
            avoid: u64at(p, 24) != 0,
            rewind: state != SUSPENDED || u64at(p, 16) != 0,
        })
    } else if target.is_some() {
        return Err(EIO);
    } else {
        None
    };
    let progress = match state {
        FINISHED => 1000,
        STARTED | SUSPENDED => d
            .members
            .iter()
            .find(|m| m.id() == u64at(p, 0))
            .map_or(0, |m| fraction(u64at(p, 8), m.size()) as u64),
        _ => 0,
    };
    Ok((
        Status {
            state,
            progress,
            started: u64at(p, 40),
            stopped: u64at(p, 48),
            write_errors: u64at(p, 56),
            read_errors: u64at(p, 64),
        },
        pending,
    ))
}

fn fraction(done: u64, total: u64) -> u32 {
    (done as u128 * 1000 / total.max(1) as u128).min(999) as u32
}

// All old-generation extents on the replacement and the new COW blocks on
// all members are durable at this point. Install the old identity before
// retiring the source. A crash at any step leaves at least one complete set.
// The old and new sets retain all live and snapshot file contents.
pub(super) fn prepare_switch(
    new: &Disk,
    old: &Disk,
    failed: &mut bool,
    next: &mut [u8],
    resuming: bool,
) -> Result<()> {
    if new.members.len() != old.members.len() {
        return Ok(());
    }
    for (target, source) in new.members.iter().zip(old.members.iter()) {
        if target.io.bc == source.io.bc {
            continue;
        }
        if target.id() != source.id() {
            return Err(EIO);
        }
        let zero = Bytes::zeros(4096)?;
        let mirrors = MIRRORS
            .into_iter()
            .filter(|&off| off + 4096 <= source.size());
        if resuming {
            // The old generation still asks for a devid-zero target. Give the
            // fully rebuilt device a durable FINISHED root before retiring the
            // source, so it is independently mountable at every later step.
            *failed = true;
            for off in mirrors.clone() {
                new.write_member_super(target, next, off)?;
            }
        } else {
            let mut sb = Bytes::from_slice(&old.sb)?;
            let prepared = Device {
                io: target.io,
                ..*source
            };
            *failed = true;
            for off in mirrors.clone() {
                old.write_member_super(&prepared, &mut sb, off)?;
            }
        }
        if source.present() {
            for off in mirrors.rev() {
                source.io.write(off, &zero)?;
            }
            source.io.flush()?;
        }
    }
    Ok(())
}

#[repr(C)]
pub struct Counters {
    pub progress: AtomicU32,
    pub write_errors: AtomicU32,
    pub read_errors: AtomicU32,
}
fn copy_member(
    v: &Volume,
    index: usize,
    target: Member,
    avoid: bool,
    state: &AtomicU32,
    counters: &Counters,
    compare_target: bool,
) -> Result<()> {
    let d = &v.d;
    let mut buf = Bytes::zeros(d.node)?;
    // A stale super may also be left by an interrupted healthy commit. Most
    // of that member can be current already. Compare before rewriting it.
    let mut existing = if compare_target {
        Some(Bytes::zeros(if d.chunks.iter().any(|c| c.parity() != 0) {
            STRIPE_LEN as usize
        } else {
            d.node
        })?)
    } else {
        None
    };
    let on_member = |c: &&Chunk| c.stripes(d).iter().any(|s| s.dev == index);
    let copy_weight = |c: &Chunk| {
        if c.parity() == 0 {
            c.len
        } else {
            c.physical_len()
        }
    };
    let total = d
        .chunks
        .iter()
        .filter(on_member)
        .try_fold(0u64, |sum, c| sum.checked_add(copy_weight(c)))
        .ok_or(EIO)?;
    let mut scanned = 0;
    let mut write = |off, bytes: &[u8]| {
        if let Some(previous) = &mut existing {
            let previous = &mut previous[..bytes.len()];
            if target.read(off, previous).is_ok() && previous == bytes {
                return Ok(());
            }
        }
        target.write(off, bytes).inspect_err(|_| {
            counters.write_errors.fetch_add(1, Ordering::Relaxed);
        })
    };
    for &c in d.chunks.iter().filter(on_member) {
        let progress = |at| {
            if state.load(Ordering::Acquire) != COPYING {
                return Err(-125);
            }
            counters
                .progress
                .store(fraction(scanned + at, total), Ordering::Relaxed);
            Ok(())
        };
        if c.parity() != 0 {
            let previous = counters.write_errors.load(Ordering::Relaxed);
            let rc = raid56::rebuild(v, c, index, avoid, progress, &mut write);
            if rc == Err(EIO) && previous == counters.write_errors.load(Ordering::Relaxed) {
                counters.read_errors.fetch_add(1, Ordering::Relaxed);
            }
            rc?;
        } else {
            progress(0)?;
            v.walk_allocations(c, c.start, c.start + c.len, |section| {
                progress(section.logical - c.start)?;
                let mut read = false;
                let mut pos = 0;
                let stop = section.logical + section.len as u64;
                while pos < section.len {
                    let at = section.logical + pos as u64;
                    let (mapped, next) = d.mapped_span(c, at, stop);
                    if !mapped {
                        pos += (next - at) as usize;
                        continue;
                    }
                    let n = c.mapped_location(d, at, 0)?.2.min(section.len - pos);
                    for mirror in 0..c.copies {
                        let (dev, off, _) = c.mapped_location(d, at, mirror)?;
                        if dev != index {
                            continue;
                        }
                        if !read {
                            section
                                .unit
                                .read(d, &mut buf[..section.unit.size], avoid.then_some(index))
                                .inspect_err(|_| {
                                    counters.read_errors.fetch_add(1, Ordering::Relaxed);
                                })?;
                            read = true;
                        }
                        let start = section.offset + pos;
                        write(off, &buf[start..start + n])?;
                    }
                    pos += n;
                }
                Ok(())
            })?;
        }
        scanned += copy_weight(&c);
    }
    Ok(())
}

// Every extent referenced by the winning roots must be present on the
// returning member before its superblock can acknowledge that generation.
pub(super) fn resync_returned(v: &mut Volume) -> Result<()> {
    if !v.d.mixed_generations || v.readonly {
        return Ok(());
    }
    let generation = u64at(&v.d.sb, 72);
    let stale = |m: &Device| m.present() && m.super_gen < generation;
    let state = AtomicU32::new(COPYING);
    let counters = Counters {
        progress: AtomicU32::new(0),
        write_errors: AtomicU32::new(0),
        read_errors: AtomicU32::new(0),
    };
    for (index, m) in v.d.members.iter().enumerate().filter(|(_, m)| stale(m)) {
        copy_member(v, index, m.io, false, &state, &counters, true)?;
        m.io.flush()?;
    }
    let mut sb = Bytes::from_slice(&v.d.sb)?;
    for m in v.d.members.iter().filter(|m| stale(m)) {
        for off in MIRRORS.into_iter().filter(|&off| off + 4096 <= m.size()) {
            v.d.write_member_super(m, &mut sb, off)?;
        }
    }
    v.d.note_published(generation);
    Ok(())
}

fn record(tx: &mut Transaction, id: u64, avoid: bool, cursor: u64, status: &Status) -> Result<()> {
    tx.load_device_trees()?;
    let (_, tree) = tx.devices.as_mut().ok_or(EIO)?;
    if tree.pos(KEY).is_err() {
        tree.add(KEY, Bytes::zeros(72)?)?;
    }
    let p = tree.edit(KEY, 72)?;
    for (i, n) in [
        id,
        cursor,
        cursor,
        avoid as u64,
        status.state,
        status.started,
        status.stopped,
        status.write_errors,
        status.read_errors,
    ]
    .into_iter()
    .enumerate()
    {
        put64(p, i * 8, n);
    }
    Ok(())
}

// If the target is absent, subsequent writes cannot update its copied prefix.
// Rewind before exposing a writable mount, or inside the log replay transaction.
pub(super) fn record_suspension(v: &Volume, tx: &mut Transaction) -> Result<()> {
    if let Some(p) = v.pending_replace.filter(|p| p.rewind) {
        record(
            tx,
            p.src,
            p.avoid,
            0,
            &Status {
                state: SUSPENDED,
                progress: 0,
                ..v.replacement
            },
        )?;
    }
    Ok(())
}

pub(super) fn note_suspension(v: &mut Volume) {
    if let Some(p) = &mut v.pending_replace {
        p.rewind = false;
        v.replacement.state = SUSPENDED;
        v.replacement.progress = 0;
    }
}

pub(super) fn recover(
    v: &mut Volume,
    target: Option<Device>,
    clock: Option<extern "C" fn() -> u64>,
) -> Result<()> {
    let Some(p) = v.pending_replace else {
        return Ok(());
    };
    if v.readonly {
        return Ok(());
    }
    let Some(target) = target else {
        if !p.rewind {
            return Ok(());
        }
        let mut tx = Transaction::begin_with_fs(v, false)?;
        record_suspension(v, &mut tx)?;
        tx.commit(v)?;
        note_suspension(v);
        return Ok(());
    };
    let src =
        v.d.members
            .iter()
            .position(|m| m.id() == p.src)
            .ok_or(EIO)?;
    let counters = Counters {
        progress: AtomicU32::new(0),
        write_errors: AtomicU32::new(0),
        read_errors: AtomicU32::new(0),
    };
    // A cursor describes a device extent, not the validity of each target
    // sector. Verify allocated bytes against the current roots, including all
    // snapshots. Leave matching sectors in place and repair stale ones.
    copy_member(
        v,
        src,
        target.io,
        p.avoid,
        &AtomicU32::new(COPYING),
        &counters,
        true,
    )?;
    target.io.flush()?;
    let mut tx = Transaction::begin_with_fs(v, false)?;
    let now = clock.map_or(v.replacement.started, |f| f());
    let status = Status {
        state: FINISHED,
        progress: 1000,
        stopped: now.max(v.replacement.started),
        ..v.replacement
    };
    tx.disk.members[src].io = target.io;
    tx.disk.refresh_missing();
    record(&mut tx, p.src, p.avoid, v.d.members[src].size(), &status)?;
    tx.commit(v)?;
    v.replacement = status;
    v.pending_replace = None;
    Ok(())
}

#[no_mangle]
pub extern "C" fn a20_btrfs_cancel_suspended(v: &mut Volume, now: u64) -> i32 {
    result((|| {
        let p = v.pending_replace.ok_or(-107)?;
        let mut tx = Transaction::begin_with_fs(v, false)?;
        let status = Status {
            state: CANCELED,
            stopped: now.max(v.replacement.started),
            ..v.replacement
        };
        record(&mut tx, p.src, p.avoid, 0, &status)?;
        tx.commit(v)?;
        v.replacement = status;
        v.pending_replace = None;
        Ok(())
    })())
}

#[no_mangle]
pub extern "C" fn a20_btrfs_replace_status(v: &Volume, out: &mut Status) {
    *out = v.replacement;
}

// An ambiguous superblock write requires keeping both devices claimed until
// unmount. An ordinary refusal leaves the previous operation's status intact.
#[no_mangle]
pub extern "C" fn a20_btrfs_replace_device(
    v: &mut Volume,
    id: u64,
    bc: *mut c_void,
    target: &Member,
    avoid: bool,
    state: &AtomicU32,
    counters: &Counters,
    start: u64,
    now: extern "C" fn() -> u64,
    index: &mut usize,
    keep_both: &mut i32,
) -> i32 {
    *index = usize::MAX;
    *keep_both = 0;
    result((|| {
        if v.readonly {
            return Err(-30);
        }
        if v.d.zone_size != 0 {
            return Err(UNSUPPORTED);
        }
        if v.failed {
            return Err(EIO);
        }
        if v.pending_replace.is_some() {
            return Err(-16);
        }
        let src =
            v.d.members
                .iter()
                .position(|m| if id != 0 { m.id() == id } else { m.io.bc == bc })
                .ok_or(-2)?;
        let member = v.d.members[src];
        if target.bc.is_null() || v.d.members.iter().any(|m| m.io.bc == target.bc) {
            return Err(-16);
        }
        if target.capacity < member.size() {
            return Err(-28);
        }
        target.check_target(None)?;
        let mut tx = Transaction::begin_with_fs(v, false)?;
        let copied = copy_member(v, src, *target, avoid, state, counters, false).and_then(|_| {
            state
                .compare_exchange(COPYING, PUBLISHING, Ordering::AcqRel, Ordering::Acquire)
                .map(|_| ())
                .map_err(|_| -125)
        });
        let mut status = Status {
            state: CANCELED,
            progress: 0,
            started: start,
            stopped: now(),
            write_errors: counters.write_errors.load(Ordering::Relaxed) as u64,
            read_errors: counters.read_errors.load(Ordering::Relaxed) as u64,
        };
        if let Err(e) = copied {
            v.replacement = status;
            target.clear_copy_headers()?;
            record(&mut tx, member.id(), avoid, 0, &status)?;
            tx.commit(v)?;
            return Err(e);
        }
        status.state = FINISHED;
        status.progress = 1000;
        tx.disk.members[src].io = *target;
        tx.disk.refresh_missing();
        let committed =
            record(&mut tx, member.id(), avoid, member.size(), &status).and_then(|_| tx.commit(v));
        if let Err(e) = committed {
            *keep_both = v.failed as i32;
            status.state = CANCELED;
            status.progress = 0;
            status.write_errors = (e == EIO && v.failed) as u64;
            v.replacement = status;
            if !v.failed {
                target.clear_copy_headers()?;
            }
            return Err(e);
        }
        *index = src;
        v.replacement = status;
        Ok(())
    })())
}
