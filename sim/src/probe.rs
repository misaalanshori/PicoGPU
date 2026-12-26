//! Logic analyser: a bounded store of pin changes, and a decoder that turns the
//! SPI pins back into command packets.

use crate::soc::{PIN_CS, PIN_MISO, PIN_MOSI, PIN_SCK};
use std::collections::VecDeque;
use std::sync::Arc;

const BLOCK: usize = 1024;

/// A run of consecutive pin changes. `v` is the level of all pins after each.
#[derive(Clone, Default)]
struct Block {
    t: Vec<u64>,
    v: Vec<u32>,
    /// Pins that changed anywhere in this block.
    chg: u32,
}

/// Pin history. Cloning is cheap (full blocks are shared), so a viewer can take
/// a copy and draw it without holding up the simulation.
#[derive(Clone)]
pub struct Edges {
    full: VecDeque<Arc<Block>>,
    cur: Block,
    /// Levels before the first stored change, and after the last.
    base: u32,
    last: u32,
    cap: usize,
}

impl Edges {
    /// Keep roughly the last `changes` changes.
    pub fn new(changes: usize) -> Edges {
        Edges { full: VecDeque::new(), cur: Block::default(), base: 0, last: 0, cap: (changes / BLOCK).max(1) }
    }

    pub fn push(&mut self, t: u64, v: u32) {
        self.cur.chg |= v ^ self.last;
        self.last = v;
        self.cur.t.push(t);
        self.cur.v.push(v);
        if self.cur.t.len() == BLOCK {
            self.full.push_back(Arc::new(std::mem::take(&mut self.cur)));
            if self.full.len() > self.cap {
                if let Some(b) = self.full.pop_front() { self.base = *b.v.last().unwrap() }
            }
        }
    }

    pub fn len(&self) -> usize { self.full.len() * BLOCK + self.cur.t.len() }
    pub fn is_empty(&self) -> bool { self.len() == 0 }
    pub fn start(&self) -> Option<u64> { if self.is_empty() { None } else { Some(self.at(0).0) } }

    fn at(&self, i: usize) -> (u64, u32) {
        let b = self.full.get(i / BLOCK).map_or(&self.cur, |b| b);
        (b.t[i % BLOCK], b.v[i % BLOCK])
    }

    /// Index of the first change after time `t`.
    fn after(&self, t: u64) -> usize {
        let k = self.full.partition_point(|b| *b.t.last().unwrap() <= t);
        let b = self.full.get(k).map_or(&self.cur, |b| b);
        k * BLOCK + b.t.partition_point(|x| *x <= t)
    }

    /// Pin levels at time `t`.
    pub fn level(&self, t: u64) -> u32 {
        match self.after(t) { 0 => self.base, i => self.at(i - 1).1 }
    }

    /// Pins that changed in (t0, t1].
    pub fn changed(&self, t0: u64, t1: u64) -> u32 {
        let (mut i, end) = (self.after(t0), self.after(t1));
        let mut lv = if i == 0 { self.base } else { self.at(i - 1).1 };
        let mut c = 0;
        while i < end {
            if i % BLOCK == 0 && i + BLOCK <= end {
                let b = &self.full[i / BLOCK];
                c |= b.chg;
                lv = *b.v.last().unwrap();
                i += BLOCK;
            } else {
                let v = self.at(i).1;
                c |= v ^ lv;
                lv = v;
                i += 1;
            }
        }
        c
    }

    /// Changes in (t0, t1], at most `max` of them.
    pub fn range(&self, t0: u64, t1: u64, max: usize) -> impl Iterator<Item = (u64, u32)> + '_ {
        let (a, b) = (self.after(t0), self.after(t1));
        (a..b.min(a + max)).map(move |i| self.at(i))
    }
    pub fn count(&self, t0: u64, t1: u64) -> usize { self.after(t1) - self.after(t0) }

    /// Nearest change of any pin in `mask` after (or before) `t`.
    pub fn seek(&self, t: u64, mask: u32, forward: bool) -> Option<u64> {
        let n = self.len();
        let lv = |i: usize| if i == 0 { self.base } else { self.at(i - 1).1 };
        let mut i = self.after(t);
        if forward {
            while i < n {
                if i % BLOCK == 0 && i / BLOCK < self.full.len() && self.full[i / BLOCK].chg & mask == 0 { i += BLOCK; continue }
                if (self.at(i).1 ^ lv(i)) & mask != 0 { return Some(self.at(i).0) }
                i += 1;
            }
        } else {
            while i > 0 {
                i -= 1;
                if i % BLOCK == BLOCK - 1 && i / BLOCK < self.full.len() && self.full[i / BLOCK].chg & mask == 0 { i -= BLOCK - 1; continue }
                let (te, v) = self.at(i);
                if te < t && (v ^ lv(i)) & mask != 0 { return Some(te) }
            }
        }
        None
    }
}

/// One command found in a transfer.
#[derive(Clone, Debug, PartialEq)]
pub struct Command {
    pub op: u8,
    pub len: u16,
    pub crc_ok: bool,
}

/// Everything between CS falling and rising.
#[derive(Clone, Debug, Default)]
pub struct Transfer {
    pub t0: u64,
    pub t1: u64,
    /// First bytes in each direction (at most `KEEP`), and the full count.
    pub mosi: Vec<u8>,
    pub miso: Vec<u8>,
    pub bytes: usize,
    /// Bits left over when CS rose; a clean transfer has none.
    pub stray_bits: u32,
    pub commands: Vec<Command>,
    /// Bytes that belong to no packet.
    pub junk: usize,
    /// A reply frame seen on MISO: accepted?, payload, checksum right?
    pub reply: Option<(bool, Vec<u8>, bool)>,
}

pub const KEEP: usize = 256;

pub fn crc16(d: &[u8]) -> u16 {
    d.iter().fold(0xffff, |mut c: u16, b| {
        c ^= (*b as u16) << 8;
        for _ in 0..8 { c = if c & 0x8000 != 0 { c << 1 ^ 0x1021 } else { c << 1 } }
        c
    })
}

fn commands(b: &[u8]) -> (Vec<Command>, usize) {
    let (mut v, mut i, mut junk) = (vec![], 0, 0);
    while i < b.len() {
        if b[i] != 0xaa || i + 6 > b.len() { junk += 1; i += 1; continue }
        let len = u16::from_le_bytes([b[i + 2], b[i + 3]]);
        let end = i + 4 + len as usize;
        if end + 2 > b.len() { v.push(Command { op: b[i + 1], len, crc_ok: false }); break }
        let ok = crc16(&b[i + 1..end]) == u16::from_le_bytes([b[end], b[end + 1]]);
        v.push(Command { op: b[i + 1], len, crc_ok: ok });
        i = end + 2;
    }
    (v, junk)
}

fn reply(b: &[u8]) -> Option<(bool, Vec<u8>, bool)> {
    let i = b.iter().position(|x| *x == 0xa5 || *x == 0x5a)?;
    let n = *b.get(i + 1)? as usize;
    let end = i + 2 + n;
    if end + 2 > b.len() { return None }
    let ok = crc16(&b[i + 1..end]) == u16::from_le_bytes([b[end], b[end + 1]]);
    Some((b[i] == 0xa5, b[i + 2..end].to_vec(), ok))
}

/// Mode-0 SPI decoder fed with pin changes.
#[derive(Default)]
pub struct SpiDecoder {
    pins: u32,
    active: bool,
    cur: Transfer,
    out: u8,
    inp: u8,
    bits: u32,
}

impl SpiDecoder {
    pub fn feed(&mut self, t: u64, v: u32) -> Option<Transfer> {
        let ch = v ^ self.pins;
        self.pins = v;
        let bit = |p: u32| (v >> p & 1) as u8;
        if ch >> PIN_CS & 1 != 0 {
            if bit(PIN_CS) == 0 {
                self.active = true;
                self.cur = Transfer { t0: t, ..Default::default() };
                self.bits = 0;
            } else if self.active {
                self.active = false;
                let mut x = std::mem::take(&mut self.cur);
                x.t1 = t;
                x.bytes = x.mosi.len();
                x.stray_bits = self.bits;
                (x.commands, x.junk) = commands(&x.mosi);
                if x.commands.is_empty() { x.reply = reply(&x.miso) }
                x.mosi.truncate(KEEP);
                x.miso.truncate(KEEP);
                return Some(x);
            }
        }
        if self.active && ch >> PIN_SCK & 1 != 0 && bit(PIN_SCK) == 1 {
            self.out = self.out << 1 | bit(PIN_MOSI);
            self.inp = self.inp << 1 | bit(PIN_MISO);
            self.bits += 1;
            if self.bits == 8 { self.bits = 0; self.cur.mosi.push(self.out); self.cur.miso.push(self.inp) }
        }
        None
    }
}

/// Name of an opcode, from the firmware's own header.
pub fn op_name(op: u8) -> &'static str {
    static NAMES: std::sync::OnceLock<Vec<&'static str>> = std::sync::OnceLock::new();
    NAMES.get_or_init(|| {
        let mut v = vec!["unknown"; 256];
        for l in include_str!("../../include/opcodes.h").lines() {
            let mut w = l.split_whitespace();
            if w.next() != Some("#define") { continue }
            let (Some(n), Some(x)) = (w.next(), w.next()) else { continue };
            let (Some(n), Some(x)) = (n.strip_prefix("OP_"), x.strip_prefix("0x")) else { continue };
            if let Ok(x) = u8::from_str_radix(x.trim_end_matches('u'), 16) { v[x as usize] = n }
        }
        v
    })[op as usize]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn edges_answer_like_a_plain_list() {
        let mut e = Edges::new(4 * BLOCK);
        let mut all = vec![];
        let (mut t, mut v, mut x) = (0u64, 0u32, 12345u64);
        for _ in 0..20_000 {
            x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            t += 1 + (x >> 60);
            v ^= 1 << (x >> 40 & 3) | ((x >> 20 & 4095 == 0) as u32) << 9;
            e.push(t, v);
            all.push((t, v));
        }
        let kept = &all[all.len() - e.len()..];
        assert!(kept.len() >= 4 * BLOCK && kept.len() < 6 * BLOCK);
        assert_eq!(e.start(), Some(kept[0].0));
        let base = all[all.len() - e.len() - 1].1;
        let level = |t: u64| kept.iter().rev().find(|p| p.0 <= t).map_or(base, |p| p.1);
        for k in 0..400u64 {
            let a = kept[0].0 + k * 83 % (t - kept[0].0);
            let b = a + k * k;
            assert_eq!(e.level(a), level(a));
            let (mut c, mut lv) = (0, level(a));
            for p in kept.iter().filter(|p| p.0 > a && p.0 <= b) { c |= p.1 ^ lv; lv = p.1 }
            assert_eq!(e.changed(a, b), c);
            assert_eq!(e.count(a, b), kept.iter().filter(|p| p.0 > a && p.0 <= b).count());
            let mut lv = level(a);
            let next = kept.iter().filter(|p| p.0 > a).find(|p| { let r = (p.1 ^ lv) >> 9 & 1 != 0; lv = p.1; r }).map(|p| p.0);
            assert_eq!(e.seek(a, 1 << 9, true), next);
            let mut lv = base;
            let mut prev = None;
            for p in kept.iter().filter(|p| p.0 < a) { if (p.1 ^ lv) >> 9 & 1 != 0 { prev = Some(p.0) } lv = p.1 }
            assert_eq!(e.seek(a, 1 << 9, false), prev);
        }
    }

    #[test]
    fn decodes_packets_and_replies() {
        let packet = |op: u8, p: &[u8]| { let mut b = vec![0xaa, op, p.len() as u8, 0]; b.extend(p); let c = crc16(&b[1..]); b.extend(c.to_le_bytes()); b };
        let mut mosi = packet(0x31, &[7, 0]);
        mosi.extend(packet(0xe7, &[]));
        let mut miso = vec![0xff; mosi.len()];
        miso[1..].fill(0);
        let mut d = SpiDecoder::default();
        let mut send = |mosi: &[u8], miso: &[u8]| {
            let mut t = 0;
            let mut out = d.feed(t, 1 << PIN_CS);
            let mut put = |v: u32| { t += 10; if let Some(x) = d.feed(t, v) { out = Some(x) } };
            for (a, b) in mosi.iter().zip(miso) {
                for k in (0..8).rev() {
                    let v = ((*a >> k & 1) as u32) << PIN_MOSI | ((*b >> k & 1) as u32) << PIN_MISO;
                    put(v);
                    put(v | 1 << PIN_SCK);
                }
            }
            put(0);
            put(1 << PIN_CS);
            out.unwrap()
        };
        let x = send(&mosi, &miso);
        assert_eq!(x.commands, [Command { op: 0x31, len: 2, crc_ok: true }, Command { op: 0xe7, len: 0, crc_ok: true }]);
        assert_eq!((x.junk, x.stray_bits, x.bytes), (0, 0, mosi.len()));
        mosi[4] ^= 1;
        assert!(!send(&mosi, &miso).commands[0].crc_ok);
        let mut r = vec![0, 0, 0xa5, 2, 9, 8];
        r.extend(crc16(&r[3..]).to_le_bytes());
        assert_eq!(send(&vec![0; r.len()], &r).reply, Some((true, vec![9, 8], true)));
        assert_eq!((op_name(0x31), op_name(0xe7), op_name(0x02)), ("FILL_SCREEN", "GET_CAPABILITIES", "unknown"));
    }
}
