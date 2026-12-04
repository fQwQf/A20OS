//! Native rotating Btrfs RAID5/6. Columns in the syndrome are ordered by
//! logical data stripe, followed by P (XOR) and Q (Reed-Solomon over GF(256)).
use super::*;

pub(super) fn parity(profile: u64) -> usize {
    match profile {
        128 => 1,
        256 => 2,
        _ => 0,
    }
}

const fn field_tables() -> ([u8; 510], [u8; 256]) {
    let mut exp = [0; 510];
    let mut log = [0; 256];
    let mut x = 1u8;
    let mut i = 0;
    while i < 255 {
        exp[i] = x;
        exp[i + 255] = x;
        log[x as usize] = i as u8;
        x = (x << 1) ^ if x & 128 != 0 { 0x1d } else { 0 };
        i += 1;
    }
    (exp, log)
}
const GF: ([u8; 510], [u8; 256]) = field_tables();

fn mul(a: u8, b: u8) -> u8 {
    if a == 0 || b == 0 {
        0
    } else {
        GF.0[GF.1[a as usize] as usize + GF.1[b as usize] as usize]
    }
}
pub(super) fn add_parity(sum: &mut [u8], data: &[u8], role: usize, q: bool) {
    if q {
        let coef = GF.0[role];
        for (byte, &v) in sum.iter_mut().zip(data) {
            *byte ^= mul(coef, v);
        }
    } else {
        for (byte, &v) in sum.iter_mut().zip(data) {
            *byte ^= v;
        }
    }
}

fn inv(a: u8) -> u8 {
    GF.0[255 - GF.1[a as usize] as usize]
}

impl Chunk {
    pub(super) fn parity(&self) -> usize {
        parity(self.profile())
    }
    // Role zero is the first logical data stripe in this full stripe.
    pub(super) fn column(&self, d: &Disk, relative: u64, role: usize) -> Stripe {
        let rotation = (relative / STRIPE_LEN % self.count as u64) as usize;
        self.stripes(d)[(rotation + role) % self.count]
    }
    fn coordinates(&self, addr: u64) -> (u64, usize, usize) {
        let off = addr - self.start;
        let stripe = off / STRIPE_LEN;
        let within = off % STRIPE_LEN;
        (
            stripe / self.groups() * STRIPE_LEN + within,
            (stripe % self.groups()) as usize,
            (STRIPE_LEN - within) as usize,
        )
    }
    pub(super) fn parity_location(&self, d: &Disk, addr: u64) -> (usize, u64, usize) {
        let (relative, role, n) = self.coordinates(addr);
        let s = self.column(d, relative, role);
        (s.dev, s.offset + relative, n)
    }
}

fn available(d: &Disk, dev: usize, current: bool) -> bool {
    let m = &d.members[dev];
    m.present() && (!current || !d.mixed_generations || m.super_gen == u64at(&d.sb, 72))
}

// One horizontal slice of a full stripe. Keep stripe-sized allocations
// separate so a wide array does not need one large contiguous kernel buffer.
struct Row {
    data: List<Bytes>,
    p: Bytes,
    q: Bytes,
}
impl Row {
    fn new(c: Chunk, n: usize) -> Result<Self> {
        let mut data = List::new();
        for _ in 0..c.groups() {
            data.push(Bytes::zeros(n)?)?;
        }
        Ok(Self {
            data,
            p: Bytes::zeros(n)?,
            q: Bytes::zeros(if c.parity() == 2 { n } else { 0 })?,
        })
    }

    fn sum(&mut self) {
        self.p.fill(0);
        self.q.fill(0);
        for (i, data) in self.data.iter().enumerate() {
            add_parity(&mut self.p, data, i, false);
            if !self.q.is_empty() {
                add_parity(&mut self.q, data, i, true);
            }
        }
    }

    // Ignore unreadable or stale columns. The final checksum (when available)
    // selects the correct recovery hypothesis in the presence of silent damage.
    fn load(
        &mut self,
        d: &Disk,
        c: Chunk,
        rel: u64,
        skip: impl Fn(usize) -> bool,
        current: bool,
    ) -> Result<()> {
        let read = |role: usize, buf: &mut [u8]| {
            let s = c.column(d, rel, role);
            !skip(s.dev)
                && available(d, s.dev, current)
                && d.read_member(s.dev, s.offset + rel, buf).is_ok()
        };
        let mut absent = [0; 2];
        let mut count = 0;
        for (i, bytes) in self.data.iter_mut().enumerate() {
            if !read(i, bytes) {
                if count == c.parity() {
                    return Err(EIO);
                }
                absent[count] = i;
                count += 1;
                bytes.fill(0);
            }
        }
        if count == 0 {
            return Ok(());
        }
        self.sum();
        let k = self.data.len();
        let mut scratch = Bytes::zeros(self.p.len())?;
        let have_p = read(k, &mut scratch);
        if have_p {
            for (p, &v) in self.p.iter_mut().zip(scratch.iter()) {
                *p ^= v;
            }
            if count == 1 {
                self.data[absent[0]].copy_from_slice(&self.p);
                return Ok(());
            }
        }
        if c.parity() != 2 || !read(k + 1, &mut scratch) {
            return Err(EIO);
        }
        for (q, &v) in self.q.iter_mut().zip(scratch.iter()) {
            *q ^= v;
        }
        let a = GF.0[absent[0]];
        if count == 1 {
            for (v, &q) in self.data[absent[0]].iter_mut().zip(self.q.iter()) {
                *v = mul(q, inv(a));
            }
        } else {
            if !have_p {
                return Err(EIO);
            }
            let b = GF.0[absent[1]];
            let factor = inv(a ^ b);
            for i in 0..self.p.len() {
                let x = mul(self.q[i] ^ mul(b, self.p[i]), factor);
                self.data[absent[0]][i] = x;
                self.data[absent[1]][i] = x ^ self.p[i];
            }
        }
        Ok(())
    }
}

impl Chunk {
    pub(super) fn read_parity(
        &self,
        d: &Disk,
        addr: u64,
        buf: &mut [u8],
        exclude: Option<usize>,
        verified: bool,
        valid: impl Fn(&[u8]) -> bool,
    ) -> Result<()> {
        for current in [true, false] {
            if !current && (!verified || !d.mixed_generations) {
                break;
            }
            let attempt = |buf: &mut [u8],
                           first: Option<usize>,
                           extra: Option<usize>|
             -> Result<bool> {
                let skip = |dev| Some(dev) == first || Some(dev) == extra || Some(dev) == exclude;
                let mut pos = 0;
                while pos < buf.len() {
                    let (rel, role, n) = self.coordinates(addr + pos as u64);
                    let n = n.min(buf.len() - pos);
                    let s = self.column(d, rel, role);
                    let out = &mut buf[pos..pos + n];
                    if skip(s.dev)
                        || !available(d, s.dev, current)
                        || d.read_member(s.dev, s.offset + rel, out).is_err()
                    {
                        let mut row = Row::new(*self, n)?;
                        match row.load(d, *self, rel, |dev| dev == s.dev || skip(dev), current) {
                            Ok(()) => (),
                            Err(EIO) => return Ok(false),
                            Err(e) => return Err(e),
                        }
                        out.copy_from_slice(&row.data[role]);
                    }
                    pos += n;
                }
                Ok(valid(buf))
            };
            if attempt(buf, None, None)? {
                return Ok(());
            }
            if verified {
                // A tree block can cross a stripe boundary. Exclude actual
                // suspect devices so its healthy half can still be read directly.
                let mut pos = 0;
                while pos < buf.len() {
                    let (dev, _, avail) = self.parity_location(d, addr + pos as u64);
                    if attempt(buf, Some(dev), None)? {
                        return Ok(());
                    }
                    if self.parity() == 2 {
                        for stripe in self.stripes(d).iter().filter(|s| s.dev != dev) {
                            if attempt(buf, Some(dev), Some(stripe.dev))? {
                                return Ok(());
                            }
                        }
                    }
                    pos += avail.min(buf.len() - pos);
                }
            }
        }
        if d.mixed_generations
            && !verified
            && exclude.is_none()
            && self.stripes(d).iter().all(|s| d.members[s.dev].present())
        {
            let mut pos = 0;
            while pos < buf.len() {
                let (rel, role, avail) = self.coordinates(addr + pos as u64);
                let n = avail.min(buf.len() - pos);
                let mut row = Row::new(*self, n)?;
                row.read_all_data(d, *self, rel)?;
                if !row.consistent(d, *self, rel, None)? {
                    return Err(EIO);
                }
                buf[pos..pos + n].copy_from_slice(&row.data[role]);
                pos += n;
            }
            if valid(buf) {
                return Ok(());
            }
        }
        Err(EIO)
    }

    pub(super) fn write_parity(&self, d: &Disk, addr: u64, buf: &[u8]) -> Result<()> {
        let mut pos = 0;
        while pos < buf.len() {
            let (rel, role, avail) = self.coordinates(addr + pos as u64);
            let n = avail.min(buf.len() - pos);
            let mut row = Row::new(*self, n)?;
            row.load(d, *self, rel, |_| false, true)?;
            row.data[role].copy_from_slice(&buf[pos..pos + n]);
            row.sum();
            let write = |col: usize, data: &[u8]| -> Result<()> {
                let s = self.column(d, rel, col);
                if d.members[s.dev].present() {
                    d.members[s.dev].io.write(s.offset + rel, data)?;
                }
                Ok(())
            };
            write(role, &row.data[role])?;
            write(row.data.len(), &row.p)?;
            if self.parity() == 2 {
                write(row.data.len() + 1, &row.q)?;
            }
            pos += n;
        }
        Ok(())
    }
}

impl Row {
    fn read_all_data(&mut self, d: &Disk, c: Chunk, rel: u64) -> Result<()> {
        for (role, bytes) in self.data.iter_mut().enumerate() {
            let s = c.column(d, rel, role);
            d.read_member(s.dev, s.offset + rel, bytes)?;
        }
        Ok(())
    }

    // A crash while publishing superblocks can leave more old-generation
    // labels than there are parity columns, although every stripe was flushed.
    // A full on-disk codeword also provides evidence for unchecksummed bytes.
    fn consistent(&mut self, d: &Disk, c: Chunk, rel: u64, active: Option<&[u8]>) -> Result<bool> {
        self.sum();
        let mut actual = Bytes::zeros(self.p.len())?;
        for (j, expected) in [&self.p, &self.q].iter().take(c.parity()).enumerate() {
            let s = c.column(d, rel, self.data.len() + j);
            if !d.members[s.dev].present()
                || d.read_member(s.dev, s.offset + rel, &mut actual).is_err()
            {
                return Ok(false);
            }
            if actual
                .iter()
                .zip(expected.iter())
                .enumerate()
                .any(|(i, (a, b))| a != b && active.is_none_or(|bits| bits[i / d.sector] != 0))
            {
                return Ok(false);
            }
        }
        Ok(true)
    }
}

// Rebuild all roles of the target, including rotating parity and the unused
// sibling sectors which contribute to checksummed bytes on another member.
pub(super) fn rebuild(
    v: &Volume,
    c: Chunk,
    index: usize,
    avoid: bool,
    mut progress: impl FnMut(u64) -> Result<()>,
    mut write: impl FnMut(u64, &[u8]) -> Result<()>,
) -> Result<()> {
    let d = &v.d;
    let Some(physical_index) = c.stripes(d).iter().position(|s| s.dev == index) else {
        return Ok(());
    };
    let width = c.groups() * STRIPE_LEN;
    let base = c.stripes(d)[physical_index].offset;
    let mut row = Row::new(c, STRIPE_LEN as usize)?;
    let mut unit = Bytes::zeros(d.node)?;
    let mut active = Bytes::zeros(STRIPE_LEN as usize / d.sector)?;
    for rel in (0..c.physical_len()).step_by(STRIPE_LEN as usize) {
        progress(rel)?;
        let low = c.start + rel * c.groups();
        let high = low + width;
        if !v.has_allocations(c, low, high)? {
            continue;
        }
        if MIRRORS
            .iter()
            .any(|&m| m >= base + rel && m < base + rel + STRIPE_LEN)
        {
            return Err(EIO);
        }
        let mut check_code = false;
        let mut rc = row.load(d, c, rel, |dev| avoid && dev == index, true);
        if rc == Err(EIO) && avoid {
            rc = row.load(d, c, rel, |_| false, true);
        }
        if rc == Err(EIO)
            && d.mixed_generations
            && c.stripes(d).iter().all(|s| d.members[s.dev].present())
        {
            row.read_all_data(d, c, rel)?;
            check_code = true;
        } else {
            rc?;
        }
        active.fill(0);
        v.walk_allocations(c, low, high, |section| {
            let bytes = &mut unit[..section.unit.size];
            section.unit.read(d, bytes, avoid.then_some(index))?;
            let mut pos = 0;
            while pos < section.len {
                let at = section.logical + pos as u64;
                let (relative, role, n) = c.coordinates(at);
                let n = n.min(section.len - pos);
                let o = (relative - rel) as usize;
                let offset = section.offset + pos;
                row.data[role][o..o + n].copy_from_slice(&bytes[offset..offset + n]);
                active[o / d.sector..(o + n).div_ceil(d.sector)].fill(1);
                pos += n;
            }
            Ok(())
        })?;
        if check_code && !row.consistent(d, c, rel, Some(&active))? {
            return Err(EIO);
        }
        let role =
            (physical_index + c.count - (rel / STRIPE_LEN % c.count as u64) as usize) % c.count;
        let bytes = if role < row.data.len() {
            &row.data[role]
        } else {
            row.sum();
            if role == row.data.len() {
                &row.p
            } else {
                &row.q
            }
        };
        write(base + rel, bytes)?;
    }
    Ok(())
}
