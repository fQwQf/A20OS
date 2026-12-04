//! Btrfs stores a length-prefixed LZO1X stream for each uncompressed sector.
//! A four-byte segment header may not cross a compressed sector boundary.
use super::*;

fn byte(src: &[u8], pos: &mut usize) -> Result<usize> {
    let b = *src.get(*pos).ok_or(EIO)?;
    *pos += 1;
    Ok(usize::from(b))
}

fn length(src: &[u8], pos: &mut usize, value: usize, mask: usize) -> Result<usize> {
    if value != 0 {
        return Ok(value);
    }
    let mut n = mask;
    loop {
        let b = byte(src, pos)?;
        n = n.checked_add(if b == 0 { 255 } else { b }).ok_or(EIO)?;
        if b != 0 {
            return Ok(n);
        }
    }
}

fn literals(src: &[u8], i: &mut usize, dst: &mut [u8], j: &mut usize, n: usize) -> Result<()> {
    if n > src.len() - *i || n > dst.len() - *j {
        return Err(EIO);
    }
    dst[*j..*j + n].copy_from_slice(&src[*i..*i + n]);
    *i += n;
    *j += n;
    Ok(())
}

fn unpack(src: &[u8], dst: &mut [u8]) -> Result<usize> {
    let (mut i, mut j, mut state) = (0, 0, 0);
    let first = *src.first().ok_or(EIO)?;
    if first > 17 {
        i += 1;
        let n = usize::from(first - 17);
        literals(src, &mut i, dst, &mut j, n)?;
        state = n.min(4);
    }
    loop {
        let op = byte(src, &mut i)?;
        let (n, dist, tail) = match op {
            0..=15 if state == 0 => {
                let n = 3 + length(src, &mut i, op, 15)?;
                literals(src, &mut i, dst, &mut j, n)?;
                state = 4;
                continue;
            }
            0..=15 => {
                let far = state == 4;
                let dist = (byte(src, &mut i)? << 2) + (op >> 2) + if far { 2049 } else { 1 };
                (if far { 3 } else { 2 }, dist, op & 3)
            }
            16..=63 => {
                let far = op < 32;
                let mask = if far { 7 } else { 31 };
                let n = 2 + length(src, &mut i, op & mask, mask)?;
                let low = byte(src, &mut i)?;
                let word = (byte(src, &mut i)? << 8) | low;
                let base = if far { 16384 + ((op & 8) << 11) } else { 1 };
                let dist = base + (word >> 2);
                if far && dist == 16384 {
                    return if n == 3 && i == src.len() {
                        Ok(j)
                    } else {
                        Err(EIO)
                    };
                }
                (n, dist, low & 3)
            }
            _ => (
                1 + (op >> 5),
                1 + ((op >> 2) & 7) + (byte(src, &mut i)? << 3),
                op & 3,
            ),
        };
        if n > dst.len() - j || dist > j {
            return Err(EIO);
        }
        for _ in 0..n {
            dst[j] = dst[j - dist];
            j += 1;
        }
        literals(src, &mut i, dst, &mut j, tail)?;
        state = tail;
    }
}

fn header_padding(pos: usize, sector: usize) -> usize {
    let left = sector - pos % sector;
    if left < 4 {
        left
    } else {
        0
    }
}

pub fn decode(src: &[u8], dst: &mut [u8], sector: usize) -> Result<usize> {
    if src.len() < 8 {
        return Err(EIO);
    }
    let total = u32at(src, 0) as usize;
    if total < 8 || total > src.len() || src.len() - total >= sector {
        return Err(EIO);
    }
    let (mut i, mut written) = (4, 0);
    while i < total {
        if total - i < 4 {
            return Err(EIO);
        }
        let n = u32at(src, i) as usize;
        i += 4;
        if n == 0 || n > total - i || written == dst.len() {
            return Err(EIO);
        }
        let stop = (written + sector).min(dst.len());
        let used = unpack(&src[i..i + n], &mut dst[written..stop])?;
        i += n;
        i = i
            .checked_add(header_padding(i, sector))
            .ok_or(EIO)?
            .min(total);
        if i < total && used != sector {
            return Err(EIO);
        }
        written += used;
    }
    Ok(written)
}

fn emit_length(out: &mut Bytes, tag: u8, n: usize, mask: usize) -> Result<()> {
    if n <= mask {
        return out.push(tag | n as u8);
    }
    out.push(tag)?;
    let mut extra = n - mask;
    while extra > 255 {
        out.push(0)?;
        extra -= 255;
    }
    out.push(extra as u8)
}

fn emit_literals(out: &mut Bytes, src: &[u8], previous: Option<usize>) -> Result<()> {
    let n = src.len();
    if let Some(offset) = previous.filter(|_| n <= 3) {
        out[offset] |= n as u8;
    } else if previous.is_none() && n <= 238 {
        out.push(17 + n as u8)?;
    } else {
        emit_length(out, 0, n - 3, 15)?;
    }
    for &b in src {
        out.push(b)?;
    }
    Ok(())
}

fn pack(src: &[u8], out: &mut Bytes, dictionary: &mut [u32]) -> Result<()> {
    dictionary.fill(u32::MAX);
    let (mut i, mut pending, mut previous) = (0, 0, None);
    while i + 4 <= src.len() {
        let word = u32at(src, i);
        let bucket = (word.wrapping_mul(2654435761) >> 20) as usize;
        let old = dictionary[bucket] as usize;
        dictionary[bucket] = i as u32;
        if old >= i || i - old > 16384 || src[old..old + 4] != src[i..i + 4] {
            i += 1;
            continue;
        }
        let mut n = 4;
        while i + n < src.len() && src[old + n] == src[i + n] {
            n += 1;
        }
        emit_literals(out, &src[pending..i], previous)?;
        emit_length(out, 32, n - 2, 31)?;
        let dist = ((i - old - 1) << 2) as u16;
        previous = Some(out.len());
        for b in dist.to_le_bytes() {
            out.push(b)?;
        }
        i += n;
        pending = i;
    }
    emit_literals(out, &src[pending..], previous)?;
    for b in [17, 0, 0] {
        out.push(b)?;
    }
    Ok(())
}

pub fn encode(src: &[u8], sector: usize) -> Result<Bytes> {
    let mut out = Bytes::zeros(4)?;
    let mut dictionary = List::new();
    for _ in 0..4096 {
        dictionary.push(0u32)?;
    }
    for chunk in src.chunks(sector) {
        for _ in 0..header_padding(out.len(), sector) {
            out.push(0)?;
        }
        let start = out.len();
        for _ in 0..4 {
            out.push(0)?;
        }
        pack(chunk, &mut out, &mut dictionary)?;
        let n = out.len() - start - 4;
        put32(&mut out, start, n as u32);
    }
    let n = out.len();
    put32(&mut out, 0, n as u32);
    Ok(out)
}
