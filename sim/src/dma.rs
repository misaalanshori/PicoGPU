//! RP2350 DMA: 16 channels behind one pipeline. Every cycle the scheduler may
//! issue one transfer; it then passes a read address phase, a read data phase, a
//! write address phase and a write data phase, each of which can be held up by
//! the bus. Requests from peripherals are counted as credits, so transfers under
//! way are never issued twice. Datasheet 12.6; errata RP2350-E5 and E8.

use crate::cpu::NEVER;
use crate::decode::{SZ_B, SZ_H, SZ_W};
use crate::soc::{Soc, M_DMA_R, M_DMA_W};
use std::collections::VecDeque;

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
    /// What to do at the end of the sequence, taken over when it started.
    mode: u32,
    aborting: bool,
}

/// A transfer in the pipeline.
#[derive(Clone, Copy)]
struct Fly { ch: usize, src: u32, dst: u32, sz: u8, v: u32, last: bool, treq: u32, at: u64 }

/// Transfers the pipeline holds at most.
const DEPTH: usize = 6;

pub struct Dma {
    pub ch: [Ch; 16],
    pub intr: u32,
    inte: [u32; 4],
    intf: [u32; 4],
    pub secs: Vec<u32>,
    /// Scheduler: position in the pass over the high-priority channels, and the
    /// next low-priority channel in line.
    hi: usize,
    lo: usize,
    reads: VecDeque<Fly>,
    writes: VecDeque<Fly>,
    rd_free: u64,
    wr_free: u64,
    /// Channel that completed the most recent write.
    last_writer: Option<usize>,
    /// Transfers issued per request signal that the FIFO level does not show yet.
    used: [u8; 64],
    /// Cycles added to accesses that lost their bus slot after the fact.
    pub owed: [u64; 2],
    pub retriggers: u64,
    /// Busy channels, and those of them with high priority.
    active: u16,
    high: u16,
    pub notes: Vec<&'static str>,
    chain_lat: u64,
}

pub const TREQ_HSTX: u32 = 52;

impl Ch {
    fn en(&self) -> bool { self.ctrl & 1 != 0 }
    pub fn treq(&self) -> u32 { self.ctrl >> 17 & 63 }
    fn chain(&self) -> usize { (self.ctrl >> 13 & 15) as usize }
    fn quiet(&self) -> bool { self.ctrl >> 23 & 1 != 0 }
    fn high(&self) -> bool { self.ctrl >> 1 & 1 != 0 }
    fn size(&self) -> u8 { [SZ_B, SZ_H, SZ_W, SZ_W][(self.ctrl >> 2 & 3) as usize] }
    /// Address steps of the read and the write side.
    fn steps(&self) -> (u32, u32) {
        let b = 1u32 << self.size();
        let f = |inc: u32, rev: u32| match (self.ctrl >> inc & 1, self.ctrl >> rev & 1) { (1, 0) => b, (1, 1) => b.wrapping_neg(), (0, 1) => b * 2, _ => 0 };
        (f(4, 5), f(6, 7))
    }
    /// Ring size in address bits for (read, write).
    fn rings(&self) -> (u32, u32) {
        let r = self.ctrl >> 8 & 15;
        if self.ctrl >> 12 & 1 != 0 { (0, r) } else { (r, 0) }
    }
}

impl Dma {
    pub fn new() -> Dma {
        Dma {
            ch: [Ch::default(); 16], intr: 0, inte: [0; 4], intf: [0; 4], secs: vec![0; 1024], hi: 0, lo: 0, reads: VecDeque::new(), writes: VecDeque::new(), rd_free: 0, wr_free: 0,
            last_writer: None, used: [0; 64], owed: [0; 2], retriggers: 0, active: 0, high: 0, notes: vec![], chain_lat: 0,
        }
    }

    pub fn ints(&self, i: usize) -> u32 {
        (self.intr | self.intf[i]) & self.inte[i]
    }

    /// Start channel `i` in the cycle after `at`.
    fn trigger(&mut self, i: usize, at: u64) {
        let lat = self.chain_lat;
        let c = &mut self.ch[i];
        if !c.en() || c.busy { return }
        c.count = c.reload & 0x0fff_ffff;
        c.mode = c.reload >> 28;
        c.triggers += 1;
        if c.count == 0 {
            // Ends at once, without a bus access. The chain is tied to a write
            // completing, so it only happens if this channel did the last one.
            let c = *c;
            if !c.quiet() { self.intr |= 1 << i }
            if c.chain() != i {
                if self.last_writer == Some(i) { self.trigger(c.chain(), at + 1) }
                else { self.notes.push("CHAIN_TO of a zero-length DMA transfer does not fire (RP2350-E8)") }
            }
            return;
        }
        c.busy = true;
        c.start_at = at + 1 + lat;
        self.index(i);
    }

    /// Keep the scheduler's masks in step with a channel's state.
    fn index(&mut self, i: usize) {
        let (c, b) = (&self.ch[i], 1u16 << i);
        self.active &= !b;
        self.high &= !b;
        if c.busy && c.en() && !c.aborting && (c.count > 0) { self.active |= b; if c.high() { self.high |= b } }
    }

    fn complete(&mut self, i: usize, at: u64) {
        let c = self.ch[i];
        self.ch[i].busy = false;
        self.index(i);
        if !c.quiet() { self.intr |= 1 << i }
        if c.chain() != i { self.trigger(c.chain(), at) }
        if c.mode == 1 { self.trigger(i, at) }
    }

    fn flying(&self, i: usize) -> u32 { self.reads.iter().chain(&self.writes).filter(|f| f.ch == i).count() as u32 }

    /// An aborted channel comes to rest once nothing of it is in flight.
    fn settle(&mut self, i: usize, at: u64, e5: bool) {
        if !self.ch[i].aborting || self.flying(i) != 0 { return }
        let c = &mut self.ch[i];
        c.aborting = false;
        c.busy = false;
        c.count = 0;
        let to = c.chain();
        self.index(i);
        if e5 && to != i && self.last_writer == Some(i) && self.ch[to].en() && !self.ch[to].busy {
            self.retriggers += 1;
            self.trigger(to, at);
        }
    }

    pub fn peek(&self, off: u32) -> u32 {
        if off < 0x400 {
            let i = (off >> 6) as usize;
            let c = &self.ch[i];
            let (rs, ws) = c.steps();
            let (rr, wr) = c.rings();
            // Address registers run ahead of the bus. The value read is corrected
            // for that, except for channels that wrap.
            let nr = self.reads.iter().filter(|f| f.ch == i).count() as u32;
            let nw = nr + self.writes.iter().filter(|f| f.ch == i).count() as u32;
            // word index -> (read, write, count, ctrl) per alias
            return match off >> 2 & 15 {
                0 | 5 | 10 | 15 => if rr == 0 { c.read.wrapping_sub(rs.wrapping_mul(nr)) } else { c.read },
                1 | 6 | 11 | 13 => if wr == 0 { c.write.wrapping_sub(ws.wrapping_mul(nw)) } else { c.write },
                2 | 7 | 9 | 14 => if c.busy { c.count + if c.mode == 15 { 0 } else { nw } | c.mode << 28 } else { c.reload & 0xf000_0000 },
                _ => c.ctrl | (c.busy as u32) << 26,
            };
        }
        match off {
            0x400 => self.intr,
            0x404 | 0x414 | 0x424 | 0x434 => self.inte[((off - 0x404) >> 4) as usize],
            0x408 | 0x418 | 0x428 | 0x438 => self.intf[((off - 0x408) >> 4) as usize],
            0x40c | 0x41c | 0x42c | 0x43c => self.ints(((off - 0x40c) >> 4) as usize),
            0x464 => (0..16).map(|i| (self.ch[i].aborting as u32) << i).sum(),
            0x468 => 16,
            _ => self.secs[(off >> 2) as usize & 1023],
        }
    }
    pub fn read(&self, off: u32) -> u32 { self.peek(off) }

    pub fn write(&mut self, off: u32, v: u32, t: u64, e5: bool) {
        if off < 0x400 {
            let i = (off >> 6) as usize;
            let c = &mut self.ch[i];
            let quiet = c.quiet();
            let w = off >> 2 & 15;
            match w {
                0 | 5 | 10 | 15 => c.read = v,
                1 | 6 | 11 | 13 => c.write = v,
                2 | 7 | 9 | 14 => c.reload = v,
                _ => { c.ctrl = v & 0x03ff_ffff | c.ctrl & 0x6000_0000 & !v; self.index(i) }
            }
            if w & 3 == 3 {
                // writing 0 to a trigger register is a null trigger
                if v == 0 { if quiet { self.intr |= 1 << i } } else { self.trigger(i, t) }
            }
            return;
        }
        match off {
            0x400 | 0x40c | 0x41c | 0x42c | 0x43c => self.intr &= !v,
            0x404 | 0x414 | 0x424 | 0x434 => self.inte[((off - 0x404) >> 4) as usize] = v & 0xffff,
            0x408 | 0x418 | 0x428 | 0x438 => self.intf[((off - 0x408) >> 4) as usize] = v & 0xffff,
            0x450 => for i in 0..16 { if v >> i & 1 != 0 { self.trigger(i, t) } },
            0x464 => for i in 0..16 {
                if v >> i & 1 != 0 && self.ch[i].busy {
                    self.ch[i].aborting = true;
                    self.index(i);
                    self.settle(i, t, e5);
                }
            },
            0x440..=0x44c => { self.notes.push("DMA pacing timers are not modelled"); self.secs[(off >> 2) as usize] = v }
            0x454 if v & 1 != 0 => self.notes.push("the DMA sniffer is not modelled"),
            _ => self.secs[(off >> 2) as usize & 1023] = v,
        }
    }
}

/// Does the channel have a request, not counting those already being served?
fn ready(s: &mut Soc, i: usize, t: u64) -> bool {
    let c = s.dma.ch[i];
    if c.start_at > t { return false }
    let q = c.treq();
    let used = s.dma.used[q as usize] as usize;
    match q {
        0x3f => true,
        TREQ_HSTX => s.hstx.free_slots(t) > used,
        0..=23 => {
            let p = &mut s.pio[(q / 8) as usize];
            let i = (q & 3) as usize;
            (if q & 4 == 0 { p.tx_room(i, t) } else { p.rx_ready(i, t) }) > used
        }
        q => { s.warn(format!("DMA channel {} waits on unmodelled TREQ {}", i, q)); s.dma.ch[i].aborting = true; s.dma.index(i); false }
    }
}

fn wrap(a: u32, inc: u32, ring: u32) -> u32 {
    if ring == 0 { return a.wrapping_add(inc) }
    let m = (1u32 << ring) - 1;
    a & !m | a.wrapping_add(inc) & m
}

/// In each round all high-priority channels come first, then a single
/// low-priority one.
fn pick(s: &mut Soc, t: u64) -> Option<usize> {
    let (h, l) = (s.dma.high, s.dma.active & !s.dma.high);
    for _pass in 0..2 {
        let mut m = if s.dma.hi < 16 { h >> s.dma.hi << s.dma.hi } else { 0 };
        while m != 0 {
            let i = m.trailing_zeros() as usize;
            m &= m - 1;
            if ready(s, i, t) { s.dma.hi = i + 1; return Some(i) }
        }
        s.dma.hi = 0;
        let mut m = l.rotate_right(s.dma.lo as u32);
        while m != 0 {
            let i = (m.trailing_zeros() as usize + s.dma.lo) & 15;
            m &= m - 1;
            if ready(s, i, t) { s.dma.lo = (i + 1) & 15; return Some(i) }
        }
        if h == 0 { break }
    }
    None
}

/// Everything the DMA does in cycle `t`; returns the next cycle to look again.
pub fn step(s: &mut Soc, t: u64) -> u64 {
    s.dma.chain_lat = s.p.chain_latency;
    // write data phases that end now
    s.dma.owed[1] = match s.dma.writes.front_mut() { Some(f) => { f.at += s.dma.owed[1]; s.dma.wr_free += s.dma.owed[1]; 0 } None => 0 };
    while s.dma.writes.front().map_or(false, |f| f.at <= t) {
        let f = s.dma.writes.pop_front().unwrap();
        s.dma.last_writer = Some(f.ch);
        if f.treq & 63 == TREQ_HSTX || f.treq < 24 && f.treq & 4 == 0 { s.dma.used[f.treq as usize] -= 1 }
        s.dma_write(f.dst, f.sz, f.v, t);
        if f.last { s.dma.complete(f.ch, t) }
        let e5 = s.p.erratum_e5;
        s.dma.settle(f.ch, t, e5);
        s.dma_irq();
    }
    // read data phases that end now
    s.dma.owed[0] = match s.dma.reads.front_mut() { Some(f) => { f.at += s.dma.owed[0]; s.dma.rd_free += s.dma.owed[0]; 0 } None => 0 };
    while s.dma.reads.front().map_or(false, |f| f.at <= t) {
        let mut f = s.dma.reads.pop_front().unwrap();
        if f.treq < 24 && f.treq & 4 != 0 { s.dma.used[f.treq as usize] -= 1 }
        f.v = s.dma_read(f.src, f.sz, t);
        if s.dma.ch[f.ch].ctrl >> 24 & 1 != 0 { f.v = match f.sz { SZ_H => (f.v as u16).swap_bytes() as u32, SZ_W => f.v.swap_bytes(), _ => f.v } }
        // through the data FIFO, then the write address phase
        let a = (t + 1).max(s.dma.wr_free);
        let w = s.dma_wait(M_DMA_W, f.dst, f.sz, a) as u64;
        f.at = a + 1 + w;
        s.dma.wr_free = f.at;
        s.dma.writes.push_back(f);
    }
    // issue
    let mut issued = false;
    if s.dma.reads.len() + s.dma.writes.len() < DEPTH {
        if let Some(i) = pick(s, t) {
            issued = true;
            let c = s.dma.ch[i];
            let q = c.treq();
            if q != 0x3f { s.dma.used[q as usize] += 1 }
            let a = (t + 1).max(s.dma.rd_free);
            let w = s.dma_wait(M_DMA_R, c.read, c.size(), a) as u64;
            let last = c.mode != 15 && c.count == 1;
            s.dma.reads.push_back(Fly { ch: i, src: c.read, dst: c.write, sz: c.size(), v: 0, last, treq: q, at: a + 1 + w });
            s.dma.rd_free = a + 1 + w;
            let ((rs, ws), (rr, wr)) = (c.steps(), c.rings());
            let q = &mut s.dma.ch[i];
            q.read = wrap(q.read, rs, rr);
            q.write = wrap(q.write, ws, wr);
            q.xfers += 1;
            if c.mode != 15 { q.count -= 1; if q.count == 0 { s.dma.index(i) } }
        }
    }
    if !s.dma.notes.is_empty() { for n in std::mem::take(&mut s.dma.notes) { s.warn(n.into()) } }
    if issued { return t + 1 }
    let mut n = NEVER;
    for f in [s.dma.writes.front(), s.dma.reads.front()].into_iter().flatten() { n = n.min(f.at) }
    let room = s.dma.reads.len() + s.dma.writes.len() < DEPTH;
    let mut m = if room { s.dma.active } else { 0 };
    while m != 0 {
        let i = m.trailing_zeros() as usize;
        m &= m - 1;
        let c = s.dma.ch[i];
        if c.start_at > t { n = n.min(c.start_at) }
        else {
            // a request already on its way
            let q = c.treq();
            if q == TREQ_HSTX { n = n.min(s.hstx.next_slot(t)) }
            else if q < 24 { n = n.min(s.pio[(q / 8) as usize].next_request((q & 7) as usize, t)) }
        }
    }
    n.max(t + 1)
}
