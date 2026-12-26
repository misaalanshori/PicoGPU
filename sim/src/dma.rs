//! RP2350 DMA: 16 channels, DREQ pacing, CHAIN_TO, ring wrap, null triggers,
//! IRQ_QUIET, narrow-write replication, abort (with erratum RP2350-E5).

use crate::cpu::NEVER;
use crate::decode::{SZ_B, SZ_H, SZ_W};
use crate::soc::Soc;

#[derive(Clone, Copy, Default, Debug)]
pub struct Ch {
    pub read: u32,
    pub write: u32,
    pub count: u32,
    pub reload: u32,
    pub ctrl: u32,
    pub busy: bool,
    pub start_at: u64,
    pub xfers: u64,
    pub triggers: u64,
}

pub struct Dma {
    pub ch: [Ch; 16],
    pub intr: u32,
    inte: [u32; 4],
    intf: [u32; 4],
    pub secs: Vec<u32>,
    rr: usize,
    pub retriggers: u64,
    chain_lat: u64,
}

pub const TREQ_HSTX: u32 = 52;

impl Ch {
    fn en(&self) -> bool { self.ctrl & 1 != 0 }
    pub fn treq(&self) -> u32 { self.ctrl >> 17 & 63 }
    fn chain(&self) -> usize { (self.ctrl >> 13 & 15) as usize }
    fn quiet(&self) -> bool { self.ctrl >> 23 & 1 != 0 }
}

impl Dma {
    pub fn new() -> Dma {
        Dma { ch: [Ch::default(); 16], intr: 0, inte: [0; 4], intf: [0; 4], secs: vec![0; 1024], rr: 0, retriggers: 0, chain_lat: 4 }
    }

    pub fn ints(&self, i: usize) -> u32 {
        (self.intr | self.intf[i]) & self.inte[i]
    }

    fn trigger(&mut self, i: usize, at: u64) {
        let c = &mut self.ch[i];
        if !c.en() || c.busy { return }
        c.count = c.reload & 0x0fff_ffff;
        c.triggers += 1;
        if c.count == 0 && c.reload >> 28 != 15 {
            // zero-length: completes immediately
            c.busy = false;
            self.complete(i, at);
            return;
        }
        c.busy = true;
        c.start_at = at;
    }

    fn complete(&mut self, i: usize, at: u64) {
        let c = self.ch[i];
        if !c.quiet() { self.intr |= 1 << i }
        if c.chain() != i {
            let l = self.chain_lat;
            self.trigger(c.chain(), at + l);
        }
    }

    pub fn peek(&self, off: u32) -> u32 {
        if off < 0x400 {
            let c = &self.ch[(off >> 6) as usize];
            // word index -> (read, write, count, ctrl) per alias
            return match off >> 2 & 15 {
                0 | 5 | 10 | 15 => c.read,
                1 | 6 | 11 | 13 => c.write,
                2 | 7 | 9 | 14 => c.count | c.reload & 0xf000_0000,
                _ => c.ctrl | (c.busy as u32) << 26,
            };
        }
        match off {
            0x400 => self.intr,
            0x404 | 0x414 | 0x424 | 0x434 => self.inte[((off - 0x404) >> 4) as usize],
            0x408 | 0x418 | 0x428 | 0x438 => self.intf[((off - 0x408) >> 4) as usize],
            0x40c | 0x41c | 0x42c | 0x43c => self.ints(((off - 0x40c) >> 4) as usize),
            0x464 => 0,
            0x468 => 16,
            _ => self.secs[(off >> 2) as usize & 1023],
        }
    }
    pub fn read(&self, off: u32) -> u32 { self.peek(off) }

    pub fn write(&mut self, off: u32, v: u32, t: u64, e5: bool) {
        if off < 0x400 {
            let i = (off >> 6) as usize;
            let c = &mut self.ch[i];
            let w = off >> 2 & 15;
            match w {
                0 | 5 | 10 | 15 => c.read = v,
                1 | 6 | 11 | 13 => c.write = v,
                2 | 7 | 9 | 14 => { c.reload = v; if !c.busy { c.count = v & 0x0fff_ffff } }
                _ => c.ctrl = v & 0x03ff_ffff | c.ctrl & 0x6000_0000 & !v,
            }
            if w & 3 == 3 {
                if v == 0 {
                    if c.quiet() || w == 3 { self.intr |= 1 << i }
                } else {
                    self.trigger(i, t + 2);
                }
            }
            return;
        }
        match off {
            0x400 | 0x40c | 0x41c | 0x42c | 0x43c => self.intr &= !v,
            0x404 | 0x414 | 0x424 | 0x434 => self.inte[((off - 0x404) >> 4) as usize] = v & 0xffff,
            0x408 | 0x418 | 0x428 | 0x438 => self.intf[((off - 0x408) >> 4) as usize] = v & 0xffff,
            0x450 => for i in 0..16 { if v >> i & 1 != 0 { self.trigger(i, t + 2) } },
            0x464 => for i in 0..16 {
                if v >> i & 1 != 0 && self.ch[i].busy {
                    self.ch[i].busy = false;
                    self.ch[i].count = 0;
                    if !self.ch[i].quiet() { self.intr |= 1 << i }
                    let c = self.ch[i];
                    if e5 && c.en() && c.chain() != i && self.ch[c.chain()].en() && !self.ch[c.chain()].busy {
                        self.retriggers += 1;
                        self.trigger(c.chain(), t + 4);
                    }
                }
            },
            _ => self.secs[(off >> 2) as usize & 1023] = v,
        }
    }
}

fn ready(s: &mut Soc, i: usize, t: u64) -> bool {
    let c = s.dma.ch[i];
    if !c.busy || !c.en() || c.start_at > t { return false }
    match c.treq() {
        0x3f => true,
        TREQ_HSTX => s.hstx.free_slots(t) > 0,
        q @ 0..=23 => {
            let p = &s.pio[(q / 8) as usize];
            let i = (q & 3) as usize;
            if q & 4 == 0 { p.tx_has_room(i) } else { p.rx_has_data(i) }
        }
        q => { s.warn(format!("DMA channel {} waits on unmodelled TREQ {}", i, q)); false }
    }
}

fn wrap(a: u32, inc: u32, ring: u32) -> u32 {
    if ring == 0 { return a.wrapping_add(inc) }
    let m = (1u32 << ring) - 1;
    a & !m | a.wrapping_add(inc) & m
}

/// Issue at most one transfer this cycle; returns the next cycle to look again.
pub fn step(s: &mut Soc, t: u64) -> u64 {
    s.dma.chain_lat = s.p.chain_latency;
    let mut pick = None;
    'o: for hi in [true, false] {
        for k in 0..16 {
            let i = (s.dma.rr + k) & 15;
            if !s.dma.ch[i].busy || (s.dma.ch[i].ctrl >> 1 & 1 != 0) != hi { continue }
            if ready(s, i, t) { pick = Some(i); break 'o }
        }
    }
    let Some(i) = pick else {
        let mut n = NEVER;
        for i in 0..16 {
            let c = s.dma.ch[i];
            if c.busy && c.en() {
                if c.start_at > t { n = n.min(c.start_at) }
                else if c.treq() == TREQ_HSTX { n = n.min(s.hstx.next_slot(t)) }
            }
        }
        return n;
    };
    s.dma.rr = (i + 1) & 15;
    let c = s.dma.ch[i];
    let sz = (c.ctrl >> 2 & 3) as u8;
    let sz = [SZ_B, SZ_H, SZ_W, SZ_W][sz as usize];
    let bytes = 1u32 << sz;
    let mut lat = 0;
    let mut v = if c.read >> 28 == 2 {
        s.dma_touch(c.read, t);
        let o = (c.read - 0x2000_0000) as usize;
        if o + 4 <= s.ram.len() + 3 && o < s.ram.len() {
            let mut b = [0u8; 4];
            for k in 0..bytes as usize { if o + k < s.ram.len() { b[k] = s.ram[o + k] } }
            u32::from_le_bytes(b)
        } else {
            s.warn(format!("DMA{} read past SRAM {:08x}", i, c.read));
            0
        }
    } else {
        let (v, l) = s.dma_read_io(c.read, sz, t);
        lat = l;
        v
    };
    if c.ctrl >> 24 & 1 != 0 {
        v = match sz { SZ_H => (v as u16).swap_bytes() as u32, SZ_W => v.swap_bytes(), _ => v };
    }
    let ring = c.ctrl >> 8 & 15;
    let rs = c.ctrl >> 12 & 1 != 0;
    let step_of = |inc: bool, rev: bool| -> u32 { match (inc, rev) { (true, false) => bytes, (true, true) => bytes.wrapping_neg(), (false, true) => bytes * 2, _ => 0 } };
    let ri = step_of(c.ctrl >> 4 & 1 != 0, c.ctrl >> 5 & 1 != 0);
    let wi = step_of(c.ctrl >> 6 & 1 != 0, c.ctrl >> 7 & 1 != 0);
    {
        let q = &mut s.dma.ch[i];
        q.read = wrap(q.read, ri, if rs { 0 } else { ring });
        q.write = wrap(q.write, wi, if rs { ring } else { 0 });
        q.xfers += 1;
    }
    let endless = c.reload >> 28 == 15;
    let last = !endless && c.count == 1;
    if !endless { s.dma.ch[i].count -= 1 }
    // write side; IO registers replicate narrow data over the 32-bit bus
    let wv = match sz { SZ_B => (v & 0xff) * 0x0101_0101, SZ_H => (v & 0xffff) * 0x1_0001, _ => v };
    match c.write >> 28 {
        2 => {
            s.dma_touch(c.write, t);
            s.write(0, c.write, sz, v, t);
        }
        5 => s.ahb_write(c.write, sz, wv, t),
        _ => s.dma_write_apb(c.write, wv, t),
    }
    if last {
        s.dma.ch[i].busy = false;
        s.dma.complete(i, t);
        if c.reload >> 28 == 1 { s.dma.trigger(i, t + 4) }
        s.dma_irq();
    }
    t + 1 + lat as u64
}
