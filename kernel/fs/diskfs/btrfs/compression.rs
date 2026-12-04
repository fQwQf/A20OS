use super::*;

pub const UNIT: usize = 128 * 1024;

#[derive(Copy, Clone, Default)]
pub struct Compression {
    pub kind: u8,
    pub level: i32,
}

impl Compression {
    pub fn parse(option: &[u8]) -> Result<Self> {
        let value = match option {
            b"compress" | b"compress-force" => &b"zlib"[..],
            b"nocompress" => return Ok(Self::default()),
            _ => option
                .strip_prefix(b"compress=")
                .or_else(|| option.strip_prefix(b"compress-force="))
                .ok_or(UNSUPPORTED)?,
        };
        let split = value.iter().position(|b| *b == b':');
        let (name, digits) =
            split.map_or((value, None), |at| (&value[..at], Some(&value[at + 1..])));
        let (kind, default, max) = match name {
            b"lzo" if digits.is_none() => (2, 0, 0),
            b"zlib" => (1, 3, 9),
            b"zstd" => (3, 3, 15),
            b"none" | b"no" if digits.is_none() => return Ok(Self::default()),
            _ => return Err(UNSUPPORTED),
        };
        let level = if let Some(raw) = digits {
            let signed = core::str::from_utf8(raw)
                .map_err(|_| -22)?
                .parse::<i32>()
                .map_err(|_| -22)?;
            if signed > max || signed < if kind == 3 { -15 } else { 0 } {
                return Err(-22);
            }
            if signed == 0 {
                default
            } else {
                signed
            }
        } else {
            default
        };
        Ok(Self { kind, level })
    }
}

extern "C" {
    fn a20_btrfs_codec(
        kind: u32,
        encode: i32,
        level: i32,
        src: *const u8,
        len: usize,
        dst: *mut u8,
        capacity: usize,
    ) -> i32;
}
pub fn decode(kind: u8, src: &[u8], out: &mut [u8], sector: usize) -> Result<usize> {
    if kind == 2 {
        return lzo::decode(src, out, sector);
    }
    let n = unsafe {
        a20_btrfs_codec(
            kind.into(),
            0,
            0,
            src.as_ptr(),
            src.len(),
            out.as_mut_ptr(),
            out.len(),
        )
    };
    if n < 0 {
        Err(n)
    } else {
        Ok(n as usize)
    }
}

pub fn encode(
    policy: Compression,
    src: &[u8],
    align: usize,
    sector: usize,
) -> Result<Option<Bytes>> {
    if policy.kind == 0 || src.len() <= align || src.len() > UNIT {
        return Ok(None);
    }
    if policy.kind == 2 {
        let mut out = lzo::encode(src, sector)?;
        let stored = out.len().next_multiple_of(align);
        if stored >= src.len() {
            return Ok(None);
        }
        while out.len() < stored {
            out.push(0)?;
        }
        return Ok(Some(out));
    }
    let mut out = Bytes::zeros(src.len())?;
    let n = unsafe {
        a20_btrfs_codec(
            policy.kind.into(),
            1,
            policy.level,
            src.as_ptr(),
            src.len(),
            out.as_mut_ptr(),
            out.len(),
        )
    };
    if n == -28 {
        return Ok(None);
    }
    if n < 0 {
        return Err(n);
    }
    let n = n as usize;
    let stored = n.next_multiple_of(align);
    if stored >= src.len() {
        return Ok(None);
    }
    out[n..stored].fill(0);
    out.truncate(stored);
    Ok(Some(out))
}
