//! b1w: an independent implementation of B1U's sealed tensor pack format (.b1w), written from
//! docs/TENSORS.md alone, in safe Rust with only the standard library.
//!
//! Two implementations that must agree on every byte (C writes, Rust verifies; Rust writes,
//! C reads) are what makes the format a specification rather than one program's habit.
//! Parsing untrusted packs (corpora shared between people) is also exactly the job a
//! memory-safe reader should do.
//!
//!   b1w verify FILE            structure + seal; per-tensor payload SHA-256   (exit 3: bad seal,
//!                              exit 2: malformed)
//!   b1w digest FILE NAME       SHA-256 of one tensor's payload
//!   b1w write-sample FILE      a deterministic pack covering every dtype and rank 0..4

use std::env;
use std::fs;
use std::process::exit;

// ------------------------------------------------------------------ SHA-256 (FIPS 180-4)

const K: [u32; 64] = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
    0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
    0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2,
];

fn sha256(data: &[u8]) -> [u8; 32] {
    let mut h: [u32; 8] =
        [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19];
    let mut msg = data.to_vec();
    let bits = (data.len() as u64).wrapping_mul(8);
    msg.push(0x80);
    while msg.len() % 64 != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bits.to_be_bytes());
    let mut w = [0u32; 64];
    for chunk in msg.chunks_exact(64) {
        for i in 0..16 {
            w[i] = u32::from_be_bytes([chunk[4 * i], chunk[4 * i + 1], chunk[4 * i + 2], chunk[4 * i + 3]]);
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1);
        }
        let mut v = h;
        for i in 0..64 {
            let s1 = v[4].rotate_right(6) ^ v[4].rotate_right(11) ^ v[4].rotate_right(25);
            let ch = (v[4] & v[5]) ^ (!v[4] & v[6]);
            let t1 = v[7].wrapping_add(s1).wrapping_add(ch).wrapping_add(K[i]).wrapping_add(w[i]);
            let s0 = v[0].rotate_right(2) ^ v[0].rotate_right(13) ^ v[0].rotate_right(22);
            let maj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
            let t2 = s0.wrapping_add(maj);
            v = [t1.wrapping_add(t2), v[0], v[1], v[2], v[3].wrapping_add(t1), v[4], v[5], v[6]];
        }
        for i in 0..8 {
            h[i] = h[i].wrapping_add(v[i]);
        }
    }
    let mut out = [0u8; 32];
    for i in 0..8 {
        out[4 * i..4 * i + 4].copy_from_slice(&h[i].to_be_bytes());
    }
    out
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{:02x}", x)).collect()
}

// ------------------------------------------------------------------ the format

#[derive(Debug)]
struct Tensor {
    name: String,
    dtype: u8,
    shape: Vec<u32>,
    qscale: f32,
    qzero: f32,
    meta: Vec<u8>,
    payload: Vec<u8>,
}

struct Pack {
    meta: Vec<u8>,
    tensors: Vec<Tensor>,
}

enum PackError {
    Malformed(String),
    Seal,
}

fn dtype_name(d: u8) -> &'static str {
    match d {
        0 => "f32",
        1 => "f16",
        2 => "u8",
        3 => "i32",
        _ => "?",
    }
}

fn dtype_size(d: u8) -> Option<u64> {
    match d {
        0 => Some(4),
        1 => Some(2),
        2 => Some(1),
        3 => Some(4),
        _ => None,
    }
}

struct Rd<'a> {
    p: &'a [u8],
    at: usize,
}

impl<'a> Rd<'a> {
    fn take(&mut self, n: usize) -> Result<&'a [u8], PackError> {
        if self.p.len() - self.at < n {
            return Err(PackError::Malformed(format!("truncated at byte {}", self.at)));
        }
        let s = &self.p[self.at..self.at + n];
        self.at += n;
        Ok(s)
    }
    fn u8(&mut self) -> Result<u8, PackError> {
        Ok(self.take(1)?[0])
    }
    fn u16(&mut self) -> Result<u16, PackError> {
        let b = self.take(2)?;
        Ok(u16::from_le_bytes([b[0], b[1]]))
    }
    fn u32(&mut self) -> Result<u32, PackError> {
        let b = self.take(4)?;
        Ok(u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
    }
    fn u64(&mut self) -> Result<u64, PackError> {
        let b = self.take(8)?;
        let mut a = [0u8; 8];
        a.copy_from_slice(b);
        Ok(u64::from_le_bytes(a))
    }
    fn f32(&mut self) -> Result<f32, PackError> {
        Ok(f32::from_bits(self.u32()?))
    }
}

fn read_pack(data: &[u8]) -> Result<Pack, PackError> {
    if data.len() < 4 + 12 + 36 || &data[..4] != b"B1UW" {
        return Err(PackError::Malformed("not a B1U tensor pack".into()));
    }
    let body = data.len() - 36;
    if &data[body..body + 4] != b"SEAL" {
        return Err(PackError::Malformed("seal missing (truncated?)".into()));
    }
    // the seal is the SHA-256 of every byte before "SEAL"
    if sha256(&data[..body])[..] != data[body + 4..] {
        return Err(PackError::Seal);
    }
    let mut r = Rd { p: &data[..body], at: 4 };
    let ver = r.u16()?;
    if ver != 1 {
        return Err(PackError::Malformed(format!("unsupported version {}", ver)));
    }
    let flags = r.u16()?;
    if flags != 0 {
        return Err(PackError::Malformed(format!("unknown flags {}", flags)));
    }
    let count = r.u32()?;
    let ml = r.u32()? as usize;
    let meta = r.take(ml)?.to_vec();
    let mut tensors = Vec::new();
    for _ in 0..count {
        let nl = r.u16()? as usize;
        let name = String::from_utf8(r.take(nl)?.to_vec()).map_err(|_| PackError::Malformed("tensor name is not UTF-8".into()))?;
        let dtype = r.u8()?;
        let rank = r.u8()?;
        let pad = r.u16()?;
        if rank > 4 || pad != 0 {
            return Err(PackError::Malformed(format!("tensor {}: rank {} / reserved {}", name, rank, pad)));
        }
        let size = dtype_size(dtype).ok_or_else(|| PackError::Malformed(format!("tensor {}: dtype {}", name, dtype)))?;
        let mut shape = Vec::new();
        for _ in 0..rank {
            shape.push(r.u32()?);
        }
        let qscale = r.f32()?;
        let qzero = r.f32()?;
        let tml = r.u16()? as usize;
        let tmeta = r.take(tml)?.to_vec();
        let nbytes = r.u64()?;
        let numel = shape.iter().fold(1u64, |a, &d| a.saturating_mul(d as u64));
        if numel.checked_mul(size) != Some(nbytes) {
            return Err(PackError::Malformed(format!("tensor {}: {} bytes for {} elements of {}", name, nbytes, numel, dtype_name(dtype))));
        }
        let payload = r.take(nbytes as usize)?.to_vec();
        tensors.push(Tensor { name, dtype, shape, qscale, qzero, meta: tmeta, payload });
    }
    if r.at != body {
        return Err(PackError::Malformed(format!("{} trailing bytes before the seal", body - r.at)));
    }
    Ok(Pack { meta, tensors })
}

fn write_pack(p: &Pack) -> Vec<u8> {
    let mut o = Vec::new();
    o.extend_from_slice(b"B1UW");
    o.extend_from_slice(&1u16.to_le_bytes());
    o.extend_from_slice(&0u16.to_le_bytes());
    o.extend_from_slice(&(p.tensors.len() as u32).to_le_bytes());
    o.extend_from_slice(&(p.meta.len() as u32).to_le_bytes());
    o.extend_from_slice(&p.meta);
    for t in &p.tensors {
        o.extend_from_slice(&(t.name.len() as u16).to_le_bytes());
        o.extend_from_slice(t.name.as_bytes());
        o.push(t.dtype);
        o.push(t.shape.len() as u8);
        o.extend_from_slice(&0u16.to_le_bytes());
        for d in &t.shape {
            o.extend_from_slice(&d.to_le_bytes());
        }
        o.extend_from_slice(&t.qscale.to_bits().to_le_bytes());
        o.extend_from_slice(&t.qzero.to_bits().to_le_bytes());
        o.extend_from_slice(&(t.meta.len() as u16).to_le_bytes());
        o.extend_from_slice(&t.meta);
        o.extend_from_slice(&(t.payload.len() as u64).to_le_bytes());
        o.extend_from_slice(&t.payload);
    }
    let d = sha256(&o);
    o.extend_from_slice(b"SEAL");
    o.extend_from_slice(&d);
    o
}

/// a deterministic pack covering every dtype and ranks 0..4
fn sample() -> Pack {
    let mut ts = Vec::new();
    let f: Vec<u8> = (0..24).flat_map(|i| (i as f32 * 0.25 - 2.0).to_bits().to_le_bytes()).collect();
    ts.push(Tensor { name: "rs.f32".into(), dtype: 0, shape: vec![2, 3, 4], qscale: 0.0, qzero: 0.0, meta: b"layout=CHW\n".to_vec(), payload: f });
    // binary16: 1.0, -2.0, 0.5, 65504, smallest subnormal, +inf
    let h: Vec<u8> = [0x3c00u16, 0xc000, 0x3800, 0x7bff, 0x0001, 0x7c00].iter().flat_map(|v| v.to_le_bytes()).collect();
    ts.push(Tensor { name: "rs.f16".into(), dtype: 1, shape: vec![6], qscale: 0.0, qzero: 0.0, meta: vec![], payload: h });
    let u: Vec<u8> = (0..16u32).map(|i| (i * 17) as u8).collect();
    ts.push(Tensor { name: "rs.u8".into(), dtype: 2, shape: vec![1, 2, 2, 4], qscale: 1.0 / 255.0, qzero: 0.0, meta: vec![], payload: u });
    let n: Vec<u8> = [-2147483647i32, -1, 0, 1, 2147483647].iter().flat_map(|v| v.to_le_bytes()).collect();
    ts.push(Tensor { name: "rs.i32".into(), dtype: 3, shape: vec![5], qscale: 0.0, qzero: 0.0, meta: b"unit=count\n".to_vec(), payload: n });
    ts.push(Tensor { name: "rs.scalar".into(), dtype: 0, shape: vec![], qscale: 0.0, qzero: 0.0, meta: vec![], payload: 3.5f32.to_bits().to_le_bytes().to_vec() });
    Pack { meta: b"generator=b1w (rust)\nkind=conformance-sample\n".to_vec(), tensors: ts }
}

fn main() {
    let a: Vec<String> = env::args().collect();
    let usage = "usage: b1w verify FILE | b1w digest FILE NAME | b1w write-sample FILE";
    if a.len() < 3 {
        eprintln!("{}", usage);
        exit(2);
    }
    match a[1].as_str() {
        "verify" | "digest" => {
            let data = fs::read(&a[2]).unwrap_or_else(|e| {
                eprintln!("b1w: cannot read {}: {}", a[2], e);
                exit(2)
            });
            let p = match read_pack(&data) {
                Ok(p) => p,
                Err(PackError::Seal) => {
                    eprintln!("b1w: {}: seal mismatch (contents were modified)", a[2]);
                    exit(3)
                }
                Err(PackError::Malformed(m)) => {
                    eprintln!("b1w: {}: {}", a[2], m);
                    exit(2)
                }
            };
            if a[1] == "digest" {
                let name = a.get(3).unwrap_or_else(|| {
                    eprintln!("{}", usage);
                    exit(2)
                });
                match p.tensors.iter().find(|t| &t.name == name) {
                    Some(t) => println!("{}", hex(&sha256(&t.payload))),
                    None => {
                        eprintln!("b1w: no tensor {}", name);
                        exit(2)
                    }
                }
                return;
            }
            println!("{}: seal ok, {} tensors, {} bytes of metadata", a[2], p.tensors.len(), p.meta.len());
            for t in &p.tensors {
                let shape: Vec<String> = t.shape.iter().map(|d| d.to_string()).collect();
                println!(
                    "  {:<22} {:<4} [{}] q={}/{} meta={}B sha {}",
                    t.name,
                    dtype_name(t.dtype),
                    shape.join(","),
                    t.qscale,
                    t.qzero,
                    t.meta.len(),
                    &hex(&sha256(&t.payload))[..12]
                );
            }
        }
        "write-sample" => {
            let bytes = write_pack(&sample());
            // a reader of our own output must accept it: round trip before writing
            if read_pack(&bytes).is_err() {
                eprintln!("b1w: internal error: sample does not round-trip");
                exit(1);
            }
            fs::write(&a[2], &bytes).unwrap_or_else(|e| {
                eprintln!("b1w: cannot write {}: {}", a[2], e);
                exit(2)
            });
            println!("wrote {} ({} bytes)", a[2], bytes.len());
        }
        _ => {
            eprintln!("{}", usage);
            exit(2)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn sha256_vectors() {
        assert_eq!(hex(&sha256(b"abc")), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        assert_eq!(hex(&sha256(b"")), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        assert_eq!(
            hex(&sha256(b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"
        );
    }
    #[test]
    fn sample_round_trips_and_any_flip_breaks_the_seal() {
        let b = write_pack(&sample());
        assert!(read_pack(&b).is_ok());
        assert_eq!(write_pack(&read_pack(&b).ok().unwrap()), b);
        for i in (0..b.len() - 32).step_by(7) {
            let mut c = b.clone();
            c[i] ^= 1;
            assert!(read_pack(&c).is_err(), "flip at {} accepted", i);
        }
    }
    #[test]
    fn truncation_is_rejected() {
        let b = write_pack(&sample());
        for n in [0usize, 10, b.len() / 2, b.len() - 1] {
            assert!(read_pack(&b[..n]).is_err());
        }
    }
}
