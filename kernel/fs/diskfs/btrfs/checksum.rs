//! On-disk checksums. Directory hashes and extent-reference keys always use
//! CRC32C independently of the volume checksum algorithm.
use super::*;

#[derive(Clone, Copy)]
pub enum Checksum {
    Crc32c,
    Xxhash64,
    Sha256,
    Blake2b256,
}

impl Checksum {
    pub fn from_super(sb: &[u8]) -> Result<Self> {
        match u16at(sb, 196) {
            0 => Ok(Self::Crc32c),
            1 => Ok(Self::Xxhash64),
            2 => Ok(Self::Sha256),
            3 => Ok(Self::Blake2b256),
            _ => Err(UNSUPPORTED),
        }
    }
    pub fn size(self) -> usize {
        match self {
            Self::Crc32c => 4,
            Self::Xxhash64 => 8,
            _ => 32,
        }
    }
    pub fn digest(self, data: &[u8], out: &mut [u8]) {
        match self {
            Self::Crc32c => out[..4].copy_from_slice(&(!crc(!0, data)).to_le_bytes()),
            Self::Xxhash64 => out[..8].copy_from_slice(&xxhash64(data).to_le_bytes()),
            Self::Sha256 => sha256(data, out),
            Self::Blake2b256 => blake2b256(data, out),
        }
    }
    pub fn matches(self, data: &[u8], expected: &[u8]) -> bool {
        let mut sum = [0u8; 32];
        self.digest(data, &mut sum);
        expected.get(..self.size()) == Some(&sum[..self.size()])
    }
    pub fn seal(self, block: &mut [u8]) {
        let (sum, body) = block.split_at_mut(32);
        sum.fill(0);
        self.digest(body, sum);
    }
}

fn xxhash64(mut data: &[u8]) -> u64 {
    const P1: u64 = 11400714785074694791;
    const P2: u64 = 14029467366897019727;
    const P3: u64 = 1609587929392839161;
    const P4: u64 = 9650029242287828579;
    const P5: u64 = 2870177450012600261;
    let round = |acc: u64, value: u64| {
        acc.wrapping_add(value.wrapping_mul(P2))
            .rotate_left(31)
            .wrapping_mul(P1)
    };
    let len = data.len();
    let mut sum = P5;
    if len >= 32 {
        let mut lanes = [P1.wrapping_add(P2), P2, 0, 0u64.wrapping_sub(P1)];
        while data.len() >= 32 {
            for (n, lane) in lanes.iter_mut().enumerate() {
                *lane = round(*lane, u64at(data, n * 8));
            }
            data = &data[32..];
        }
        sum = 0;
        for (lane, shift) in lanes.into_iter().zip([1, 7, 12, 18]) {
            sum = sum.wrapping_add(lane.rotate_left(shift));
        }
        for lane in lanes {
            sum = (sum ^ round(0, lane)).wrapping_mul(P1).wrapping_add(P4);
        }
    }
    sum = sum.wrapping_add(len as u64);
    while data.len() >= 8 {
        sum = (sum ^ round(0, u64at(data, 0)))
            .rotate_left(27)
            .wrapping_mul(P1)
            .wrapping_add(P4);
        data = &data[8..];
    }
    if data.len() >= 4 {
        sum = (sum ^ u64::from(u32at(data, 0)).wrapping_mul(P1))
            .rotate_left(23)
            .wrapping_mul(P2)
            .wrapping_add(P3);
        data = &data[4..];
    }
    for &b in data {
        sum = (sum ^ u64::from(b).wrapping_mul(P5))
            .rotate_left(11)
            .wrapping_mul(P1);
    }
    sum = (sum ^ (sum >> 33)).wrapping_mul(P2);
    sum = (sum ^ (sum >> 29)).wrapping_mul(P3);
    sum ^ (sum >> 32)
}

const IV: [u64; 8] = [
    0x6a09e667f3bcc908,
    0xbb67ae8584caa73b,
    0x3c6ef372fe94f82b,
    0xa54ff53a5f1d36f1,
    0x510e527fade682d1,
    0x9b05688c2b3e6c1f,
    0x1f83d9abfb41bd6b,
    0x5be0cd19137e2179,
];

pub(super) fn sha256(data: &[u8], out: &mut [u8]) {
    let mut state = IV.map(|x| (x >> 32) as u32);
    let mut chunks = data.chunks_exact(64);
    for block in chunks.by_ref() {
        sha_block(&mut state, block);
    }
    let mut tail = [0u8; 64];
    let rest = chunks.remainder();
    tail[..rest.len()].copy_from_slice(rest);
    tail[rest.len()] = 0x80;
    if rest.len() >= 56 {
        sha_block(&mut state, &tail);
        tail.fill(0);
    }
    tail[56..].copy_from_slice(&(data.len() as u64 * 8).to_be_bytes());
    sha_block(&mut state, &tail);
    for (chunk, word) in out[..32].chunks_exact_mut(4).zip(state) {
        chunk.copy_from_slice(&word.to_be_bytes());
    }
}

fn sha_block(state: &mut [u32; 8], block: &[u8]) {
    const K: [u32; 64] = [
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2,
    ];
    let mut w = [0u32; 64];
    for (value, bytes) in w[..16].iter_mut().zip(block.chunks_exact(4)) {
        *value = u32::from_be_bytes(bytes.try_into().unwrap());
    }
    for i in 16..64 {
        let x = w[i - 15];
        let y = w[i - 2];
        w[i] = w[i - 16]
            .wrapping_add(x.rotate_right(7) ^ x.rotate_right(18) ^ (x >> 3))
            .wrapping_add(w[i - 7])
            .wrapping_add(y.rotate_right(17) ^ y.rotate_right(19) ^ (y >> 10));
    }
    let mut v = *state;
    for (word, k) in w.into_iter().zip(K) {
        let [a, b, c, d, e, f, g, h] = v;
        let t1 = h
            .wrapping_add(e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25))
            .wrapping_add((e & f) ^ (!e & g))
            .wrapping_add(k)
            .wrapping_add(word);
        let t2 = (a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22))
            .wrapping_add((a & b) ^ (a & c) ^ (b & c));
        v = [t1.wrapping_add(t2), a, b, c, d.wrapping_add(t1), e, f, g];
    }
    for (old, n) in state.iter_mut().zip(v) {
        *old = old.wrapping_add(n);
    }
}

fn blake2b256(data: &[u8], out: &mut [u8]) {
    let mut h = IV;
    h[0] ^= 0x01010020;
    let mut count = 0;
    let mut rest = data;
    while rest.len() > 128 {
        count += 128;
        blake_block(&mut h, &rest[..128], count, false);
        rest = &rest[128..];
    }
    let mut final_block = [0u8; 128];
    final_block[..rest.len()].copy_from_slice(rest);
    blake_block(&mut h, &final_block, count + rest.len() as u64, true);
    for (bytes, w) in out[..32].chunks_exact_mut(8).zip(h) {
        bytes.copy_from_slice(&w.to_le_bytes());
    }
}

fn blake_block(h: &mut [u64; 8], data: &[u8], count: u64, last: bool) {
    const SIGMA: [[usize; 16]; 10] = [
        [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15],
        [14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3],
        [11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4],
        [7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8],
        [9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13],
        [2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9],
        [12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11],
        [13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10],
        [6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5],
        [10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0],
    ];
    let m: [u64; 16] = core::array::from_fn(|i| u64at(data, i * 8));
    let mut v = [0u64; 16];
    v[..8].copy_from_slice(h);
    v[8..].copy_from_slice(&IV);
    v[12] ^= count;
    if last {
        v[14] = !v[14];
    }
    for round in 0..12 {
        let s = SIGMA[round % 10];
        for (n, [a, b, c, d]) in [
            [0, 4, 8, 12],
            [1, 5, 9, 13],
            [2, 6, 10, 14],
            [3, 7, 11, 15],
            [0, 5, 10, 15],
            [1, 6, 11, 12],
            [2, 7, 8, 13],
            [3, 4, 9, 14],
        ]
        .into_iter()
        .enumerate()
        {
            v[a] = v[a].wrapping_add(v[b]).wrapping_add(m[s[2 * n]]);
            v[d] = (v[d] ^ v[a]).rotate_right(32);
            v[c] = v[c].wrapping_add(v[d]);
            v[b] = (v[b] ^ v[c]).rotate_right(24);
            v[a] = v[a].wrapping_add(v[b]).wrapping_add(m[s[2 * n + 1]]);
            v[d] = (v[d] ^ v[a]).rotate_right(16);
            v[c] = v[c].wrapping_add(v[d]);
            v[b] = (v[b] ^ v[c]).rotate_right(63);
        }
    }
    for i in 0..8 {
        h[i] ^= v[i] ^ v[i + 8];
    }
}

// FIPS 180-4 SHA-512, used by fs-verity. The circular schedule bounds kernel stack use.
pub(super) fn sha512(data: &[u8], out: &mut [u8]) {
    let mut state = IV;
    let mut blocks = data.chunks_exact(128);
    for block in blocks.by_ref() {
        sha512_block(&mut state, block);
    }
    let mut tail = [0; 128];
    let rest = blocks.remainder();
    tail[..rest.len()].copy_from_slice(rest);
    tail[rest.len()] = 0x80;
    if rest.len() >= 112 {
        sha512_block(&mut state, &tail);
        tail.fill(0);
    }
    tail[112..].copy_from_slice(&((data.len() as u128) * 8).to_be_bytes());
    sha512_block(&mut state, &tail);
    for (dest, word) in out[..64].chunks_exact_mut(8).zip(state) {
        dest.copy_from_slice(&word.to_be_bytes());
    }
}

fn sha512_block(state: &mut [u64; 8], block: &[u8]) {
    const K: [u64; 80] = [
        0x428a2f98d728ae22,
        0x7137449123ef65cd,
        0xb5c0fbcfec4d3b2f,
        0xe9b5dba58189dbbc,
        0x3956c25bf348b538,
        0x59f111f1b605d019,
        0x923f82a4af194f9b,
        0xab1c5ed5da6d8118,
        0xd807aa98a3030242,
        0x12835b0145706fbe,
        0x243185be4ee4b28c,
        0x550c7dc3d5ffb4e2,
        0x72be5d74f27b896f,
        0x80deb1fe3b1696b1,
        0x9bdc06a725c71235,
        0xc19bf174cf692694,
        0xe49b69c19ef14ad2,
        0xefbe4786384f25e3,
        0x0fc19dc68b8cd5b5,
        0x240ca1cc77ac9c65,
        0x2de92c6f592b0275,
        0x4a7484aa6ea6e483,
        0x5cb0a9dcbd41fbd4,
        0x76f988da831153b5,
        0x983e5152ee66dfab,
        0xa831c66d2db43210,
        0xb00327c898fb213f,
        0xbf597fc7beef0ee4,
        0xc6e00bf33da88fc2,
        0xd5a79147930aa725,
        0x06ca6351e003826f,
        0x142929670a0e6e70,
        0x27b70a8546d22ffc,
        0x2e1b21385c26c926,
        0x4d2c6dfc5ac42aed,
        0x53380d139d95b3df,
        0x650a73548baf63de,
        0x766a0abb3c77b2a8,
        0x81c2c92e47edaee6,
        0x92722c851482353b,
        0xa2bfe8a14cf10364,
        0xa81a664bbc423001,
        0xc24b8b70d0f89791,
        0xc76c51a30654be30,
        0xd192e819d6ef5218,
        0xd69906245565a910,
        0xf40e35855771202a,
        0x106aa07032bbd1b8,
        0x19a4c116b8d2d0c8,
        0x1e376c085141ab53,
        0x2748774cdf8eeb99,
        0x34b0bcb5e19b48a8,
        0x391c0cb3c5c95a63,
        0x4ed8aa4ae3418acb,
        0x5b9cca4f7763e373,
        0x682e6ff3d6b2b8a3,
        0x748f82ee5defb2fc,
        0x78a5636f43172f60,
        0x84c87814a1f0ab72,
        0x8cc702081a6439ec,
        0x90befffa23631e28,
        0xa4506cebde82bde9,
        0xbef9a3f7b2c67915,
        0xc67178f2e372532b,
        0xca273eceea26619c,
        0xd186b8c721c0c207,
        0xeada7dd6cde0eb1e,
        0xf57d4f7fee6ed178,
        0x06f067aa72176fba,
        0x0a637dc5a2c898a6,
        0x113f9804bef90dae,
        0x1b710b35131c471b,
        0x28db77f523047d84,
        0x32caab7b40c72493,
        0x3c9ebe0a15c9bebc,
        0x431d67c49c100d4c,
        0x4cc5d4becb3e42b6,
        0x597f299cfc657e2a,
        0x5fcb6fab3ad6faec,
        0x6c44198c4a475817,
    ];
    let mut w = [0u64; 16];
    let mut v = *state;
    for (i, k) in K.into_iter().enumerate() {
        let slot = i % 16;
        let word = if i < 16 {
            u64::from_be_bytes(block[i * 8..i * 8 + 8].try_into().unwrap())
        } else {
            let x = w[(i - 15) % 16];
            let y = w[(i - 2) % 16];
            w[slot]
                .wrapping_add(x.rotate_right(1) ^ x.rotate_right(8) ^ (x >> 7))
                .wrapping_add(w[(i - 7) % 16])
                .wrapping_add(y.rotate_right(19) ^ y.rotate_right(61) ^ (y >> 6))
        };
        w[slot] = word;
        let [a, b, c, d, e, f, g, h] = v;
        let t1 = h
            .wrapping_add(e.rotate_right(14) ^ e.rotate_right(18) ^ e.rotate_right(41))
            .wrapping_add((e & f) ^ (!e & g))
            .wrapping_add(word)
            .wrapping_add(k);
        let t2 = (a.rotate_right(28) ^ a.rotate_right(34) ^ a.rotate_right(39))
            .wrapping_add((a & b) ^ (a & c) ^ (b & c));
        v = [t1.wrapping_add(t2), a, b, c, d.wrapping_add(t1), e, f, g];
    }
    for (old, n) in state.iter_mut().zip(v) {
        *old = old.wrapping_add(n);
    }
}
