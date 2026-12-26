//! Minimal PNG writer (stored deflate blocks) for monitor captures.

pub fn write(path: &str, w: u32, h: u32, px: &[u32]) {
    fn crc(d: &[u8]) -> u32 {
        let mut c = !0u32;
        for b in d { c ^= *b as u32; for _ in 0..8 { c = if c & 1 != 0 { c >> 1 ^ 0xedb8_8320 } else { c >> 1 } } }
        !c
    }
    fn chunk(out: &mut Vec<u8>, ty: &[u8], d: &[u8]) {
        out.extend((d.len() as u32).to_be_bytes());
        let mut b = ty.to_vec();
        b.extend(d);
        out.extend(&b);
        out.extend(crc(&b).to_be_bytes());
    }
    let mut raw = Vec::with_capacity((w * h * 3 + h) as usize);
    for y in 0..h {
        raw.push(0);
        for x in 0..w { let p = px[(y * w + x) as usize]; raw.extend([(p >> 16) as u8, (p >> 8) as u8, p as u8]) }
    }
    let mut z = vec![0x78, 1];
    let n = raw.chunks(65535).count();
    for (i, c) in raw.chunks(65535).enumerate() {
        z.push((i + 1 == n) as u8);
        z.extend((c.len() as u16).to_le_bytes());
        z.extend((!(c.len() as u16)).to_le_bytes());
        z.extend(c);
    }
    let (mut a, mut b) = (1u32, 0u32);
    for c in &raw { a = (a + *c as u32) % 65521; b = (b + a) % 65521 }
    z.extend((b << 16 | a).to_be_bytes());
    let mut out = b"\x89PNG\r\n\x1a\n".to_vec();
    let mut hd = vec![];
    hd.extend(w.to_be_bytes());
    hd.extend(h.to_be_bytes());
    hd.extend([8, 2, 0, 0, 0]);
    chunk(&mut out, b"IHDR", &hd);
    chunk(&mut out, b"IDAT", &z);
    chunk(&mut out, b"IEND", &[]);
    if let Some(d) = std::path::Path::new(path).parent() { let _ = std::fs::create_dir_all(d); }
    std::fs::write(path, out).unwrap();
}
