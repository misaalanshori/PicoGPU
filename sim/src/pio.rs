//! PIO block (RP2350 version 1), stepped one clk_sys cycle at a time while any
//! state machine is runnable. Only integer clock dividers of 1 are supported,
//! which is what the SPI slave uses.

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
    forced: Option<u16>,
    irq_wait: bool,
    pub tx: VecDeque<u32>,
    pub rx: VecDeque<u32>,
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
}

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
        Pio { id, mem: [0; 32], sm, irq: 0, out: 0, oe: 0, inte: [0; 2], intf: [0; 2], fdebug: 0, bypass: 0, osr_full_on_restart: false }
    }

    fn depth(s: &Sm) -> (usize, usize) {
        match s.shift >> 30 { 1 => (8, 0), 2 => (0, 8), _ => (4, 4) }
    }
    pub fn tx_has_room(&self, i: usize) -> bool { self.sm[i].tx.len() < Self::depth(&self.sm[i]).0 }
    pub fn rx_has_data(&self, i: usize) -> bool { !self.sm[i].rx.is_empty() }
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
                    4 => s.exec | (s.stalled as u32) << 31,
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
            return self.sm[i].rx.pop_front().unwrap_or_else(|| { self.fdebug |= 1 << (8 + i); 0 });
        }
        self.peek(off)
    }

    pub fn write(&mut self, off: u32, v: u32) {
        match off {
            0x000 => for i in 0..4 {
                if v >> (4 + i) & 1 != 0 {
                    let full = self.osr_full_on_restart;
                    let s = &mut self.sm[i];
                    s.isr = 0; s.isr_n = 0; s.osr_n = if full { 0 } else { 32 }; s.delay = 0; s.forced = None; s.irq_wait = false; s.stalled = false;
                }
                self.sm[i].en = v >> i & 1 != 0;
            },
            0x008 => self.fdebug &= !v,
            0x010..=0x01f => {
                let i = ((off - 0x10) / 4) as usize;
                if self.tx_has_room(i) { self.sm[i].tx.push_back(v) } else { self.fdebug |= 1 << (16 + i) }
            }
            0x030 => self.irq &= !v,
            0x034 => self.irq |= v & 0xff,
            0x038 => self.bypass = v,
            0x048..=0x0c7 => self.mem[((off - 0x48) / 4) as usize] = v as u16,
            0x0c8..=0x127 => {
                let i = ((off - 0xc8) / 0x18) as usize;
                let s = &mut self.sm[i];
                match (off - 0xc8) % 0x18 {
                    0 => { s.clkdiv = v; assert!(v >> 16 == 1 && v & 0xff00 == 0, "PIO clkdiv {:#x} not modelled", v) }
                    4 => s.exec = v,
                    8 => {
                        if (s.shift ^ v) >> 30 != 0 { s.tx.clear(); s.rx.clear() }
                        s.shift = v;
                    }
                    16 => s.forced = Some(v as u16),
                    20 => s.pinc = v,
                    _ => {}
                }
            }
            0x170 | 0x17c => self.inte[(off == 0x17c) as usize] = v & 0xffff,
            0x174 | 0x180 => self.intf[(off == 0x180) as usize] = v & 0xffff,
            _ => {}
        }
    }

    /// Returns (still runnable, irq state changed, pins changed, FIFO moved).
    pub fn step(&mut self, pins: u32) -> (bool, bool, bool, bool) {
        let (o0, e0, i0) = (self.out, self.oe, self.irq);
        let mut run = false;
        let mut fifo = false;
        for i in 0..4 {
            if !self.sm[i].en && self.sm[i].forced.is_none() { continue }
            if self.sm[i].delay > 0 && self.sm[i].forced.is_none() { self.sm[i].delay -= 1; run = true; continue }
            let n = (self.sm[i].tx.len(), self.sm[i].rx.len());
            let forced = self.sm[i].forced.take();
            let ins = forced.unwrap_or(self.mem[self.sm[i].pc as usize & 31]);
            let r = self.exec1(i, ins, pins, forced.is_some());
            let s = &mut self.sm[i];
            match r {
                R::Done => { s.stalled = false; run = true }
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
        if fifo { run = true }
        (run || self.irq != i0, self.irq != i0 || fifo, self.out != o0 || self.oe != e0, fifo)
    }

    fn put_pins(dst: &mut u32, base: u32, n: u32, v: u32) {
        for k in 0..n {
            let p = (base + k) & 31;
            *dst = *dst & !(1 << p) | (v >> k & 1) << p;
        }
    }

    fn exec1(&mut self, i: usize, ins: u16, pins: u32, forced: bool) -> R {
        let ins = ins as u32;
        let (exec, shift, pinc) = (self.sm[i].exec, self.sm[i].shift, self.sm[i].pinc);
        // side-set / delay split
        let ss_n = pinc >> 29;
        let f = ins >> 8 & 31;
        let opt = exec >> 30 & 1;
        let delay = f & ((1 << (5 - ss_n)) - 1);
        if ss_n > 0 {
            let v = f >> (5 - ss_n);
            let on = opt == 0 || v >> (ss_n - 1) & 1 != 0;
            if on {
                let n = ss_n - opt;
                let val = v & ((1 << n) - 1);
                let base = pinc >> 10 & 31;
                if exec >> 29 & 1 != 0 { Self::put_pins(&mut self.oe, base, n, val) } else { Self::put_pins(&mut self.out, base, n, val) }
            }
        }
        let in_base = pinc >> 15 & 31;
        let in_cnt = shift & 31;
        let in_mask = if in_cnt == 0 { !0 } else { (1u32 << in_cnt) - 1 };
        let in_pins = pins.rotate_right(in_base) & in_mask;
        let push_th = match shift >> 20 & 31 { 0 => 32, n => n };
        let pull_th = match shift >> 25 & 31 { 0 => 32, n => n };
        let autopull = shift >> 17 & 1 != 0;
        let autopush = shift >> 16 & 1 != 0;
        let (td, rd) = Self::depth(&self.sm[i]);
        let _ = td;
        let op = ins >> 13;
        let mut next: Option<u8> = None;
        // background autopull on non-OUT cycles
        if autopull && op != 3 && self.sm[i].osr_n >= pull_th {
            if let Some(v) = self.sm[i].tx.pop_front() { self.sm[i].osr = v; self.sm[i].osr_n = 0 }
        }
        let irq_ix = |x: u32| -> u32 { if x & 0x10 != 0 { x & 4 | (x + i as u32) & 3 } else { x & 7 } };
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
                if ins >> 5 & 3 == 2 && pol == 1 { self.irq &= !(1 << irq_ix(idx)) }
            }
            2 => {
                let n = match ins & 31 { 0 => 32, n => n };
                if autopush && s.isr_n >= push_th {
                    // a previous push is blocked on a full FIFO
                    if s.rx.len() >= rd { self.fdebug |= 1 << i; return R::Stall }
                    s.rx.push_back(s.isr); s.pushes += 1; s.isr = 0; s.isr_n = 0;
                } else {
                    let v = match ins >> 5 & 7 { 0 => in_pins, 1 => s.x, 2 => s.y, 6 => s.isr, 7 => s.osr, _ => 0 };
                    let v = if n == 32 { v } else { v & ((1 << n) - 1) };
                    if shift >> 18 & 1 != 0 { s.isr = if n == 32 { v } else { s.isr >> n | v << (32 - n) } }
                    else { s.isr = if n == 32 { v } else { s.isr << n | v } }
                    s.isr_n = (s.isr_n + n).min(32);
                    if autopush && s.isr_n >= push_th {
                        if s.rx.len() >= rd { self.fdebug |= 1 << i; return R::Stall }
                        s.rx.push_back(s.isr); s.pushes += 1; s.isr = 0; s.isr_n = 0;
                    }
                }
            }
            3 => {
                let n = match ins & 31 { 0 => 32, n => n };
                if autopull && s.osr_n >= pull_th {
                    if let Some(v) = s.tx.pop_front() { s.osr = v; s.osr_n = 0 } else { self.fdebug |= 1 << (24 + i) }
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
                if autopull && s.osr_n >= pull_th {
                    if let Some(v) = s.tx.pop_front() { s.osr = v; s.osr_n = 0 }
                }
                let (ob, on) = (pinc & 31, pinc >> 20 & 63);
                match ins >> 5 & 7 {
                    0 => Self::put_pins(&mut self.out, ob, on, v),
                    1 => s.x = v,
                    2 => s.y = v,
                    4 => Self::put_pins(&mut self.oe, ob, on, v),
                    5 => next = Some((v & 31) as u8),
                    6 => { s.isr = v; s.isr_n = n }
                    7 => s.forced = Some(v as u16),
                    _ => {}
                }
            }
            4 => {
                if ins >> 4 & 1 != 0 { panic!("PIO rxfifo put/get not modelled") }
                let blk = ins >> 5 & 1 != 0;
                let iff = ins >> 6 & 1 != 0;
                if ins >> 7 & 1 == 0 {
                    if !(iff && s.isr_n < push_th) {
                        if s.rx.len() >= rd {
                            self.fdebug |= 1 << i;
                            if blk { return R::Stall }
                        } else { s.rx.push_back(s.isr); s.pushes += 1 }
                        s.isr = 0; s.isr_n = 0;
                    }
                } else if !(iff && s.osr_n < pull_th) {
                    match s.tx.pop_front() {
                        Some(v) => { s.osr = v; s.osr_n = 0 }
                        None => {
                            self.fdebug |= 1 << (24 + i);
                            if blk { return R::Stall }
                            s.osr = s.x; s.osr_n = 0;
                        }
                    }
                }
            }
            5 => {
                let v = match ins & 7 {
                    0 => in_pins, 1 => s.x, 2 => s.y, 3 => 0, 5 => if exec >> 5 & 3 == 0 && s.tx.len() < (exec & 31) as usize { !0 } else { 0 },
                    6 => s.isr, 7 => s.osr, _ => 0,
                };
                let v = match ins >> 3 & 3 { 0 => v, 1 => !v, _ => v.reverse_bits() };
                let (ob, on) = (pinc & 31, pinc >> 20 & 63);
                match ins >> 5 & 7 {
                    0 => Self::put_pins(&mut self.out, ob, on, v),
                    1 => s.x = v,
                    2 => s.y = v,
                    3 => Self::put_pins(&mut self.oe, ob, on, v),
                    4 => s.forced = Some(v as u16),
                    5 => next = Some((v & 31) as u8),
                    6 => { s.isr = v; s.isr_n = 0 }
                    _ => { s.osr = v; s.osr_n = 0 }
                }
            }
            6 => {
                let k = irq_ix(ins & 31);
                if ins >> 6 & 1 != 0 { self.irq &= !(1 << k) }
                else if ins >> 5 & 1 != 0 {
                    if !s.irq_wait { self.irq |= 1 << k; s.irq_wait = true; return R::Stall }
                    if self.irq >> k & 1 != 0 { return R::Stall }
                    s.irq_wait = false;
                } else { self.irq |= 1 << k }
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
        let s = &mut self.sm[i];
        if let Some(p) = next { s.pc = p }
        else if !forced {
            let top = (exec >> 12 & 31) as u8;
            s.pc = if s.pc == top { (exec >> 7 & 31) as u8 } else { (s.pc + 1) & 31 };
        }
        s.delay = delay;
        R::Done
    }
}
