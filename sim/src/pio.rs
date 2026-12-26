//! PIO block (RP2350 version 1), stepped one clk_sys cycle at a time while any
//! state machine is runnable. Datasheet chapter 11. Features without a model
//! (neighbouring blocks, RX FIFO as storage, sticky outputs, input bypass) are
//! reported when a program uses them.

use std::collections::VecDeque;

#[derive(Default, Clone)]
pub struct Sm {
    pub en: bool,
    pub pc: u8,
    x: u32,
    y: u32,
    isr: u32,
    isr_n: u32,
    osr: u32,
    osr_n: u32,
    delay: u32,
    /// Instruction to run instead of the program's next one, and whether it was
    /// written to SMx_INSTR (true) or came from OUT/MOV EXEC.
    forced: Option<(u16, bool)>,
    irq_wait: bool,
    /// The last IN shifted, but its autopush is still waiting for room.
    push_due: bool,
    phase: u32,
    pub tx: VecDeque<u32>,
    pub rx: VecDeque<u32>,
    /// When the DMA learns about each freed TX slot and each RX word.
    tx_seen: VecDeque<u64>,
    rx_seen: VecDeque<u64>,
    clkdiv: u32,
    exec: u32,
    shift: u32,
    pinc: u32,
    pub stalled: bool,
    pub pushes: u64,
}

pub struct Pio {
    pub id: usize,
    pub mem: [u16; 32],
    pub sm: [Sm; 4],
    pub irq: u32,
    pub out: u32,
    pub oe: u32,
    inte: [u32; 2],
    intf: [u32; 2],
    fdebug: u32,
    bypass: u32,
    pub osr_full_on_restart: bool,
    /// Cycles until a FIFO change is visible to the DMA.
    pub dreq_lat: u64,
    now: u64,
    pub notes: Vec<&'static str>,
}

#[derive(PartialEq)]
enum R { Done, Stall }

impl Pio {
    pub fn new(id: usize) -> Pio {
        let mut sm: [Sm; 4] = Default::default();
        for s in sm.iter_mut() {
            s.clkdiv = 0x1_0000;
            s.exec = 0x1f000;
            s.shift = 0xc0000;
            s.pinc = 0x1400_0000;
            s.osr_n = 32;
        }
        Pio { id, mem: [0; 32], sm, irq: 0, out: 0, oe: 0, inte: [0; 2], intf: [0; 2], fdebug: 0, bypass: 0, osr_full_on_restart: false, dreq_lat: 2, now: 0, notes: vec![] }
    }

    fn depth(s: &Sm) -> (usize, usize) {
        match s.shift >> 30 { 1 => (8, 0), 2 => (0, 8), 3 => (0, 0), _ => (4, 4) }
    }
    pub fn tx_has_room(&self, i: usize) -> bool { self.sm[i].tx.len() < Self::depth(&self.sm[i]).0 }
    /// Free TX slots and RX words the DMA knows about at `t`.
    pub fn tx_room(&mut self, i: usize, t: u64) -> usize {
        let d = Self::depth(&self.sm[i]).0;
        let s = &mut self.sm[i];
        while s.tx_seen.front().map_or(false, |x| *x <= t) { s.tx_seen.pop_front(); }
        d.saturating_sub(s.tx.len() + s.tx_seen.len())
    }
    pub fn rx_ready(&self, i: usize, t: u64) -> usize { self.sm[i].rx_seen.iter().take_while(|x| **x <= t).count() }
    /// Next time a request that is already on its way arrives.
    pub fn next_request(&self, q: usize, t: u64) -> u64 {
        let s = &self.sm[q & 3];
        (if q & 4 == 0 { &s.tx_seen } else { &s.rx_seen }).iter().copied().find(|x| *x > t).unwrap_or(u64::MAX)
    }
    fn pop_tx(&mut self, i: usize) -> Option<u32> {
        let v = self.sm[i].tx.pop_front();
        if v.is_some() { let at = self.now + self.dreq_lat; self.sm[i].tx_seen.push_back(at) }
        v
    }
    fn push_rx(&mut self, i: usize) {
        let at = self.now + self.dreq_lat;
        let s = &mut self.sm[i];
        s.rx.push_back(s.isr);
        s.rx_seen.push_back(at);
        s.pushes += 1;
        s.isr = 0;
        s.isr_n = 0;
        s.push_due = false;
    }
    fn refill(&mut self, i: usize) {
        let s = &self.sm[i];
        let th = match s.shift >> 25 & 31 { 0 => 32, n => n };
        if s.shift >> 17 & 1 != 0 && s.osr_n >= th {
            if let Some(v) = self.pop_tx(i) { self.sm[i].osr = v; self.sm[i].osr_n = 0 }
        }
    }
    pub fn idle(&self) -> bool { !self.sm.iter().any(|s| s.en || s.forced.is_some()) }

    fn intr(&self) -> u32 {
        let mut v = (self.irq & 0xff) << 8;
        for i in 0..4 {
            if !self.sm[i].rx.is_empty() { v |= 1 << i }
            if self.tx_has_room(i) { v |= 16 << i }
        }
        v
    }
    pub fn ints(&self, n: usize) -> u32 { (self.intr() | self.intf[n]) & self.inte[n] }

    pub fn peek(&self, off: u32) -> u32 {
        match off {
            0x000 => (0..4).map(|i| (self.sm[i].en as u32) << i).sum(),
            0x004 => {
                let mut v = 0;
                for i in 0..4 {
                    let (td, rd) = Self::depth(&self.sm[i]);
                    if self.sm[i].rx.len() >= rd { v |= 1 << i }
                    if self.sm[i].rx.is_empty() { v |= 1 << (8 + i) }
                    if self.sm[i].tx.len() >= td { v |= 1 << (16 + i) }
                    if self.sm[i].tx.is_empty() { v |= 1 << (24 + i) }
                }
                v
            }
            0x008 => self.fdebug,
            0x00c => (0..4).map(|i| ((self.sm[i].tx.len().min(15) as u32) | (self.sm[i].rx.len().min(15) as u32) << 4) << (i * 8)).sum(),
            0x030 => self.irq,
            0x038 => self.bypass,
            0x03c => self.out,
            0x040 => self.oe,
            0x044 => 1 << 28 | 32 << 16 | 4 << 8 | 4,
            0x048..=0x0c7 => self.mem[((off - 0x48) / 4) as usize] as u32,
            0x0c8..=0x127 => {
                let s = &self.sm[((off - 0xc8) / 0x18) as usize];
                match (off - 0xc8) % 0x18 {
                    0 => s.clkdiv,
                    4 => s.exec | ((s.stalled && matches!(s.forced, Some((_, true)))) as u32) << 31,
                    8 => s.shift,
                    12 => s.pc as u32,
                    16 => self.mem[s.pc as usize & 31] as u32,
                    _ => s.pinc,
                }
            }
            0x16c => self.intr(),
            0x170 | 0x17c => self.inte[(off == 0x17c) as usize],
            0x174 | 0x180 => self.intf[(off == 0x180) as usize],
            0x178 | 0x184 => self.ints((off == 0x184) as usize),
            _ => 0,
        }
    }

    pub fn read(&mut self, off: u32) -> u32 {
        if (0x20..0x30).contains(&off) {
            let i = ((off - 0x20) / 4) as usize;
            self.sm[i].rx_seen.pop_front();
            return self.sm[i].rx.pop_front().unwrap_or_else(|| { self.fdebug |= 1 << (8 + i); 0 });
        }
        self.peek(off)
    }

    pub fn write(&mut self, off: u32, v: u32) {
        match off {
            0x000 => { if v >> 24 & 7 != 0 { self.notes.push("PIO control of neighbouring blocks is not modelled") } for i in 0..4 {
                if v >> (8 + i) & 1 != 0 { self.sm[i].phase = 0 }
                if v >> (4 + i) & 1 != 0 {
                    let full = self.osr_full_on_restart;
                    let s = &mut self.sm[i];
                    s.isr = 0; s.isr_n = 0; s.osr_n = if full { 0 } else { 32 }; s.delay = 0; s.forced = None; s.irq_wait = false; s.stalled = false; s.push_due = false;
                }
                self.sm[i].en = v >> i & 1 != 0;
            } }
            0x008 => self.fdebug &= !v,
            0x010..=0x01f => {
                let i = ((off - 0x10) / 4) as usize;
                if self.tx_has_room(i) { self.sm[i].tx.push_back(v) } else { self.fdebug |= 1 << (16 + i) }
            }
            0x030 => self.irq &= !v,
            0x034 => self.irq |= v & 0xff,
            0x038 => { self.bypass = v; if v != 0 { self.notes.push("PIO INPUT_SYNC_BYPASS is not modelled: inputs still take 2 cycles") } }
            0x168 if v != 0 => self.notes.push("PIO GPIOBASE is not modelled"),
            0x048..=0x0c7 => self.mem[((off - 0x48) / 4) as usize] = v as u16,
            0x0c8..=0x127 => {
                let i = ((off - 0xc8) / 0x18) as usize;
                let s = &mut self.sm[i];
                match (off - 0xc8) % 0x18 {
                    0 => s.clkdiv = v,
                    4 => {
                        s.exec = v & 0x7fff_ffff;
                        if v >> 17 & 3 != 0 { self.notes.push("PIO OUT_STICKY / INLINE_OUT_EN is not modelled") }
                    }
                    8 => {
                        if (s.shift ^ v) >> 30 != 0 { s.tx.clear(); s.rx.clear(); s.tx_seen.clear(); s.rx_seen.clear() }
                        s.shift = v;
                        if v >> 14 & 3 != 0 { self.notes.push("PIO RX FIFO put/get mode is not modelled") }
                    }
                    16 => s.forced = Some((v as u16, true)),
                    20 => s.pinc = v,
                    _ => {}
                }
            }
            0x170 | 0x17c => self.inte[(off == 0x17c) as usize] = v & 0xffff,
            0x174 | 0x180 => self.intf[(off == 0x180) as usize] = v & 0xffff,
            _ => {}
        }
    }

    /// Returns (cycles until something can happen, 0 = nothing until an input
    /// changes; irq state changed; pins changed; FIFO moved).
    pub fn step(&mut self, pins: u32, now: u64) -> (u32, bool, bool, bool) {
        // Cycles since the last call in which every state machine was either
        // counting down a delay or waiting for an input.
        let gone = (now - self.now).min(u32::MAX as u64) as u32;
        self.now = now;
        let mut wait = u32::MAX;
        let (o0, e0, i0) = (self.out, self.oe, self.irq);
        let (mut set, mut clr) = (0, 0);
        let mut run = false;
        let mut fifo = false;
        for i in 0..4 {
            let instr = matches!(self.sm[i].forced, Some((_, true)));
            if !self.sm[i].en && !instr { continue }
            // Clock divider, 16.8 bits. Instructions written by software ignore it.
            let div = self.sm[i].clkdiv >> 8;
            if div != 0x100 {
                run = true;
                if !instr {
                    let div = if div >> 8 == 0 { 0x100_0000 } else { div };
                    self.sm[i].phase += 0x100;
                    if self.sm[i].phase < div { continue }
                    self.sm[i].phase -= div;
                }
            }
            let n = (self.sm[i].tx.len(), self.sm[i].rx.len());
            if self.sm[i].delay > 0 && !instr {
                let step = if div == 0x100 { gone.max(1) } else { 1 };
                self.sm[i].delay = self.sm[i].delay.saturating_sub(step);
                self.refill(i);
                wait = wait.min(self.sm[i].delay + 1);
                if self.sm[i].tx.len() != n.0 { fifo = true }
                continue;
            }
            let forced = self.sm[i].forced.take();
            let ins = forced.map_or(self.mem[self.sm[i].pc as usize & 31], |f| f.0) as u32;
            let r = self.exec1(i, ins, pins, forced, &mut set, &mut clr);
            self.side_set(i, ins);
            let s = &mut self.sm[i];
            match r {
                R::Done => { s.stalled = false; wait = wait.min(s.delay + 1) }
                R::Stall => {
                    if forced.is_some() && s.forced.is_none() { s.forced = forced }
                    // OUT refill counts as progress
                    if (s.tx.len(), s.rx.len()) != n { run = true }
                    s.stalled = true;
                }
            }
            let s = &self.sm[i];
            if (s.tx.len(), s.rx.len()) != n { fifo = true }
        }
        // Flags change at the end of the cycle; setting wins over clearing.
        self.irq = self.irq & !clr | set;
        if fifo || run || self.irq != i0 { wait = 1 }
        (if wait == u32::MAX { 0 } else { wait }, self.irq != i0 || fifo, self.out != o0 || self.oe != e0, fifo)
    }

    /// Side-set happens in the first cycle even if the instruction stalls, and
    /// wins over OUT or SET on the same pin.
    fn side_set(&mut self, i: usize, ins: u32) {
        let (exec, pinc) = (self.sm[i].exec, self.sm[i].pinc);
        let ss_n = (pinc >> 29).min(5);
        if ss_n == 0 { return }
        let opt = exec >> 30 & 1;
        let v = (ins >> 8 & 31) >> (5 - ss_n);
        if opt != 0 && v >> (ss_n - 1) & 1 == 0 { return }
        let n = ss_n - opt;
        let (val, base) = (v & ((1 << n) - 1), pinc >> 10 & 31);
        if exec >> 29 & 1 != 0 { Self::put_pins(&mut self.oe, base, n, val) } else { Self::put_pins(&mut self.out, base, n, val) }
    }

    fn put_pins(dst: &mut u32, base: u32, n: u32, v: u32) {
        for k in 0..n {
            let p = (base + k) & 31;
            *dst = *dst & !(1 << p) | (v >> k & 1) << p;
        }
    }

    fn exec1(&mut self, i: usize, ins: u32, pins: u32, forced: Option<(u16, bool)>, set: &mut u32, clr: &mut u32) -> R {
        let (exec, shift, pinc) = (self.sm[i].exec, self.sm[i].shift, self.sm[i].pinc);
        let ss_n = (pinc >> 29).min(5);
        let delay = ins >> 8 & 31 & ((1 << (5 - ss_n)) - 1);
        let in_base = pinc >> 15 & 31;
        let in_cnt = shift & 31;
        let in_mask = if in_cnt == 0 { !0 } else { (1u32 << in_cnt) - 1 };
        let in_pins = pins.rotate_right(in_base) & in_mask;
        let push_th = match shift >> 20 & 31 { 0 => 32, n => n };
        let pull_th = match shift >> 25 & 31 { 0 => 32, n => n };
        let autopull = shift >> 17 & 1 != 0;
        let autopush = shift >> 16 & 1 != 0;
        let rd = Self::depth(&self.sm[i]).1;
        let op = ins >> 13;
        let mut next: Option<u8> = None;
        // On instructions other than OUT an empty OSR is refilled in the
        // background, at the end of the cycle.
        let mut refill = op != 3;
        let irq_ix = |x: u32| -> u32 { if x & 0x18 == 0x10 { x & 4 | (x + i as u32) & 3 } else { x & 7 } };
        if (op == 6 || op == 1 && ins >> 5 & 3 == 2) && ins >> 3 & 1 != 0 { self.notes.push("PIO IRQ flags of neighbouring blocks are not modelled") }
        let s = &mut self.sm[i];
        match op {
            0 => {
                let t = match ins >> 5 & 7 {
                    0 => true,
                    1 => s.x == 0,
                    2 => { let r = s.x != 0; s.x = s.x.wrapping_sub(1); r }
                    3 => s.y == 0,
                    4 => { let r = s.y != 0; s.y = s.y.wrapping_sub(1); r }
                    5 => s.x != s.y,
                    6 => pins >> (exec >> 24 & 31) & 1 != 0,
                    _ => s.osr_n < pull_th,
                };
                if t { next = Some((ins & 31) as u8) }
            }
            1 => {
                let pol = ins >> 7 & 1;
                let idx = ins & 31;
                let lvl = match ins >> 5 & 3 {
                    0 => pins >> idx & 1,
                    1 => in_pins >> idx & 1,
                    2 => { let k = irq_ix(idx); self.irq >> k & 1 }
                    _ => pins >> ((exec >> 24 & 31) + (idx & 3)) & 1,
                };
                if lvl != pol { return R::Stall }
                if ins >> 5 & 3 == 2 && pol == 1 { *clr |= 1 << irq_ix(idx) }
            }
            2 => {
                let n = match ins & 31 { 0 => 32, n => n };
                if !s.push_due {
                    let v = match ins >> 5 & 7 { 0 => in_pins, 1 => s.x, 2 => s.y, 6 => s.isr, 7 => s.osr, _ => 0 };
                    let v = if n == 32 { v } else { v & ((1 << n) - 1) };
                    if shift >> 18 & 1 != 0 { s.isr = if n == 32 { v } else { s.isr >> n | v << (32 - n) } }
                    else { s.isr = if n == 32 { v } else { s.isr << n | v } }
                    s.isr_n = (s.isr_n + n).min(32);
                    s.push_due = autopush && s.isr_n >= push_th;
                }
                if s.push_due {
                    if s.rx.len() >= rd { self.fdebug |= 1 << i; return R::Stall }
                    self.push_rx(i);
                }
            }
            3 => {
                let n = match ins & 31 { 0 => 32, n => n };
                if autopull && s.osr_n >= pull_th {
                    if s.tx.is_empty() { self.fdebug |= 1 << (24 + i) } else { self.refill(i) }
                    return R::Stall;
                }
                let v = if shift >> 19 & 1 != 0 {
                    let v = if n == 32 { s.osr } else { s.osr & ((1 << n) - 1) };
                    s.osr = if n == 32 { 0 } else { s.osr >> n };
                    v
                } else {
                    let v = if n == 32 { s.osr } else { s.osr >> (32 - n) };
                    s.osr = if n == 32 { 0 } else { s.osr << n };
                    v
                };
                s.osr_n = (s.osr_n + n).min(32);
                refill = true;
                let (ob, on) = (pinc & 31, pinc >> 20 & 63);
                match ins >> 5 & 7 {
                    0 => Self::put_pins(&mut self.out, ob, on, v),
                    1 => s.x = v,
                    2 => s.y = v,
                    4 => Self::put_pins(&mut self.oe, ob, on, v),
                    5 => next = Some((v & 31) as u8),
                    6 => { s.isr = v; s.isr_n = n }
                    7 => s.forced = Some((v as u16, false)),
                    _ => {}
                }
            }
            4 => {
                if ins >> 4 & 1 != 0 { self.notes.push("PIO MOV to/from the RX FIFO is not modelled"); return R::Stall }
                let blk = ins >> 5 & 1 != 0;
                let iff = ins >> 6 & 1 != 0;
                if ins >> 7 & 1 == 0 {
                    if !(iff && s.isr_n < push_th) {
                        if s.rx.len() >= rd {
                            self.fdebug |= 1 << i;
                            if blk { return R::Stall }
                            s.isr = 0; s.isr_n = 0;
                        } else { self.push_rx(i) }
                    }
                } else {
                    // With autopull, PULL only makes sure that the OSR is full.
                    refill = false;
                    if !(iff && s.osr_n < pull_th || autopull && s.osr_n < pull_th) {
                        if s.tx.is_empty() {
                            if blk { self.fdebug |= 1 << (24 + i); return R::Stall }
                            s.osr = s.x;
                        } else { let v = self.pop_tx(i).unwrap(); self.sm[i].osr = v }
                        self.sm[i].osr_n = 0;
                    }
                }
            }
            5 => {
                let v = match ins & 7 {
                    0 => in_pins, 1 => s.x, 2 => s.y, 3 => 0, 5 => {
                        let n = (exec & 31) as usize;
                        let on = match exec >> 5 & 3 { 0 => s.tx.len() < n, 1 => s.rx.len() < n, 2 => self.irq >> (n & 7) & 1 != 0, _ => false };
                        if exec >> 5 & 3 == 2 && n >= 8 { self.notes.push("PIO IRQ flags of neighbouring blocks are not modelled") }
                        if on { !0 } else { 0 }
                    }
                    6 => s.isr, 7 => s.osr, _ => 0,
                };
                let v = match ins >> 3 & 3 { 0 => v, 1 => !v, _ => v.reverse_bits() };
                let (ob, on) = (pinc & 31, pinc >> 20 & 63);
                match ins >> 5 & 7 {
                    0 => Self::put_pins(&mut self.out, ob, on, v),
                    1 => s.x = v,
                    2 => s.y = v,
                    3 => Self::put_pins(&mut self.oe, ob, on, v),
                    4 => s.forced = Some((v as u16, false)),
                    5 => next = Some((v & 31) as u8),
                    6 => { s.isr = v; s.isr_n = 0 }
                    _ => { s.osr = v; s.osr_n = 0; refill = false }
                }
            }
            6 => {
                let k = irq_ix(ins & 31);
                if ins >> 6 & 1 != 0 { *clr |= 1 << k }
                else if ins >> 5 & 1 != 0 {
                    if !s.irq_wait { *set |= 1 << k; s.irq_wait = true; return R::Stall }
                    if self.irq >> k & 1 != 0 { return R::Stall }
                    s.irq_wait = false;
                } else { *set |= 1 << k }
            }
            _ => {
                let v = ins & 31;
                let (sb, sn) = (pinc >> 5 & 31, pinc >> 26 & 7);
                match ins >> 5 & 7 {
                    0 => Self::put_pins(&mut self.out, sb, sn, v),
                    1 => s.x = v,
                    2 => s.y = v,
                    4 => Self::put_pins(&mut self.oe, sb, sn, v),
                    _ => {}
                }
            }
        }
        if refill { self.refill(i) }
        let s = &mut self.sm[i];
        if let Some(p) = next { s.pc = p }
        else if forced.is_none() {
            let top = (exec >> 12 & 31) as u8;
            s.pc = if s.pc == top { (exec >> 7 & 31) as u8 } else { (s.pc + 1) & 31 };
        }
        // Delays on instructions written to SMx_INSTR are ignored.
        if !matches!(forced, Some((_, true))) { s.delay = delay }
        R::Done
    }
}
