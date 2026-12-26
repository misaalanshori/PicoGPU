//! HSTX: 8-word FIFO, command expander, serialiser. Emits pixel-clock runs into
//! the virtual monitor. The generated TMDS clock only advances while data is
//! shifting (see HSTX_CTRL_CSR docs), so a FIFO underrun is a real gap in the
//! TMDS clock, and is reported as such.

use crate::cpu::NEVER;
use crate::monitor::Monitor;
use std::collections::VecDeque;

#[derive(Clone, Copy, PartialEq, Debug)]
enum St { Cmd, RepeatWord(bool, u32), Raw(u32), Tmds(u32) }

pub struct Hstx {
    pub fifo: VecDeque<u32>,
    pushed: VecDeque<u64>,
    /// Shortest time any word sat in the FIFO before the serialiser needed it:
    /// the distance to an underrun.
    pub min_slack: u64,
    seen: VecDeque<u64>, // cycles at which popped slots become visible to DREQ
    pub wof: bool,
    pub en: bool,
    csr: u32,
    bit: [u32; 8],
    expand_shift: u32,
    expand_tmds: u32,
    st: St,
    pub t_fs: u64, // when the shifter next needs a word
    waiting: bool, // needs a word but the FIFO is empty
    pix_fs: u64,   // one pixel (CLKDIV hstx cycles)
    hz: u64,
    ever: bool,
    pub underruns: u64,
    pub underrun_log: Vec<(u64, u64)>,
    pub bad_cmds: u64,
    pub overflows: u64,
    pub words: u64,
    pub min_level: usize,
    pub mon: Monitor,
    /// Record the 10-bit symbols of all three lanes until this many are held.
    pub cap_len: usize,
    pub cap: Vec<[u16; 3]>,
    enc: [crate::si::TmdsEnc; 3],
}

impl Hstx {
    pub fn new() -> Hstx {
        Hstx {
            fifo: VecDeque::new(), pushed: VecDeque::new(), min_slack: u64::MAX, seen: VecDeque::new(), wof: false, en: false, csr: 0x1005_0600, bit: [0; 8],
            expand_shift: 0x0100_0100, expand_tmds: 0, st: St::Cmd, t_fs: NEVER, waiting: true, pix_fs: 0, hz: 0,
            ever: false, underruns: 0, underrun_log: vec![], bad_cmds: 0, overflows: 0, words: 0, min_level: 8,
            mon: Monitor::new(), cap_len: 0, cap: vec![], enc: Default::default(),
        }
    }

    pub fn reset(&mut self, fs: u64) {
        self.fifo.clear();
        self.pushed.clear();
        self.seen.clear();
        self.csr = 0x1005_0600;
        self.bit = [0; 8];
        self.expand_shift = 0x0100_0100;
        self.expand_tmds = 0;
        self.disable(fs, true);
    }

    fn disable(&mut self, fs: u64, flush: bool) {
        if self.en || self.ever { self.mon.signal_off(fs, "HSTX disabled") }
        self.en = false;
        self.ever = false;
        self.waiting = true;
        self.t_fs = NEVER;
        self.st = St::Cmd;
        if flush { self.fifo.clear(); self.pushed.clear() }
    }

    pub fn set_clock(&mut self, hz: u64, fs: u64) {
        self.hz = hz;
        self.recalc(fs);
    }

    fn recalc(&mut self, fs: u64) {
        let div = match self.csr >> 28 { 0 => 16, d => d } as u64;
        let old = self.pix_fs;
        self.pix_fs = if self.hz == 0 { 0 } else { 1_000_000_000_000_000 * div / self.hz };
        if old != self.pix_fs {
            if self.en && self.ever { self.mon.clock_change(fs) }
            self.mon.pix_fs = self.pix_fs;
            if self.pix_fs == 0 { self.t_fs = NEVER; self.waiting = true }
            else if self.en && !self.fifo.is_empty() && self.waiting { self.t_fs = fs; self.waiting = false }
        }
    }

    pub fn reg_write(&mut self, off: u32, v: u32, fs: u64, flush: bool) {
        match off {
            0 => {
                let en = v & 1 != 0;
                self.csr = v;
                self.recalc(fs);
                if self.en && !en { self.disable(fs, flush) }
                if !self.en && en {
                    if v & 2 == 0 { self.bad_cmds += 1 }
                    self.en = true;
                    self.st = St::Cmd;
                    if !self.fifo.is_empty() && self.pix_fs != 0 { self.t_fs = fs; self.waiting = false } else { self.waiting = true; self.t_fs = NEVER }
                }
            }
            0x04..=0x20 => { self.bit[((off - 4) / 4) as usize] = v; self.check_lanes() }
            0x24 => self.expand_shift = v,
            0x28 => self.expand_tmds = v,
            _ => {}
        }
    }

    /// GP12/13 clock pair, then D0, D1, D2 pairs, P/N inverted copies.
    fn check_lanes(&mut self) {
        let clk = self.bit[0] >> 17 & 1 != 0 && self.bit[1] >> 17 & 1 != 0 && (self.bit[0] ^ self.bit[1]) >> 16 & 1 != 0;
        let mut ok = clk;
        for l in 0..3u32 {
            let (n, p) = (self.bit[2 + l as usize * 2], self.bit[3 + l as usize * 2]);
            let want = l * 10 | (l * 10 + 1) << 8;
            if p & 0x1f1f != want || n & 0x1f1f != want || (n ^ p) >> 16 & 1 == 0 { ok = false }
        }
        self.mon.lanes_ok = ok;
    }

    pub fn set_connected(&mut self, on: bool, pads_ok: bool, fs: u64) {
        self.mon.pads_ok = pads_ok;
        self.mon.set_connected(on, fs);
    }

    pub fn stat(&self) -> u32 {
        self.fifo.len() as u32 | (self.fifo.len() >= 8) as u32 * 0x100 | (self.fifo.is_empty()) as u32 * 0x200 | (self.wof) as u32 * 0x400
    }

    pub fn push(&mut self, v: u32, fs: u64) {
        if self.fifo.len() >= 8 { self.wof = true; self.overflows += 1; return }
        self.fifo.push_back(v);
        self.pushed.push_back(fs);
        self.words += 1;
        if self.waiting && self.en && self.pix_fs != 0 {
            // Data arrives after the shifter ran dry.
            if self.ever {
                let gap = fs.saturating_sub(self.t_fs);
                self.underruns += 1;
                if self.underrun_log.len() < 1000 { self.underrun_log.push((self.t_fs, gap)) }
                self.mon.stall(fs, gap);
            }
            self.waiting = false;
            self.t_fs = fs;
        }
    }

    pub fn next_fs(&self) -> u64 {
        if self.waiting || !self.en { NEVER } else { self.t_fs }
    }

    pub fn pop_seen(&mut self, at: u64) {
        for x in self.seen.iter_mut() { if *x == NEVER { *x = at } }
    }

    pub fn free_slots(&mut self, t: u64) -> usize {
        while let Some(&x) = self.seen.front() { if x <= t { self.seen.pop_front(); } else { break } }
        8usize.saturating_sub(self.fifo.len() + self.seen.len())
    }
    pub fn next_slot(&self, t: u64) -> u64 {
        self.seen.front().copied().filter(|x| *x > t && *x != NEVER).unwrap_or(NEVER)
    }

    fn pop(&mut self) -> Option<u32> {
        let v = self.fifo.pop_front();
        if let Some(p) = self.pushed.pop_front() {
            if self.ever { self.min_slack = self.min_slack.min(self.t_fs.saturating_sub(p)) }
        }
        if v.is_some() {
            self.seen.push_back(NEVER);
            if self.ever { self.min_level = self.min_level.min(self.fifo.len()) }
        }
        v
    }

    fn cap_raw(&mut self, w: u32, n: u32) {
        if self.cap.len() >= self.cap_len { return }
        for e in self.enc.iter_mut() { e.control() }
        for _ in 0..n { self.cap.push([w as u16 & 0x3ff, (w >> 10) as u16 & 0x3ff, (w >> 20) as u16 & 0x3ff]) }
    }

    fn cap_pixel(&mut self, w: u32) {
        if self.cap.len() >= self.cap_len { return }
        let e = self.expand_tmds;
        let mut s = [0u16; 3];
        for l in 0..3 {
            let f = e >> (l * 8);
            let b = w.rotate_right(f & 31) as u8 & !(((1u16 << (7 - (f >> 5 & 7))) - 1) as u8);
            s[l] = self.enc[l].encode(b);
        }
        self.cap.push(s);
    }

    fn colour(&self, w: u32) -> u32 {
        let lane = |rot: u32, nb: u32| -> u32 {
            let b = w.rotate_right(rot) & 0xff;
            let n = nb + 1;
            let v = b & !((1u32 << (8 - n)) - 1);
            // replicate MSBs for display so full scale reads as 255
            let mut o = v;
            let mut s = n;
            while s < 8 { o |= v >> s; s *= 2 }
            o & 0xff
        };
        let e = self.expand_tmds;
        let b = lane(e & 31, e >> 5 & 7);
        let g = lane(e >> 8 & 31, e >> 13 & 7);
        let r = lane(e >> 16 & 31, e >> 21 & 7);
        r << 16 | g << 8 | b
    }

    /// Consume everything due at or before `now`. Returns true if words were popped.
    pub fn run(&mut self, now: u64) -> bool {
        let mut any = false;
        while self.en && !self.waiting && self.t_fs <= now {
            let Some(w) = self.pop() else {
                // Ran dry: hold here until the next push.
                self.waiting = true;
                break;
            };
            any = true;
            // Output has begun once pixels are shifting; before that an empty
            // FIFO is just start-up, not a gap.
            if self.st != St::Cmd { self.ever = true }
            match self.st {
                St::Cmd => {
                    let n = match w & 0xfff { 0 => 4096, n => n };
                    match w >> 12 & 15 {
                        0 => self.st = St::Raw(n),
                        1 => self.st = St::RepeatWord(false, n),
                        2 => self.st = St::Tmds(n),
                        3 => self.st = St::RepeatWord(true, n),
                        15 => {}
                        _ => { self.bad_cmds += 1; self.mon.garbage(self.t_fs) }
                    }
                }
                St::RepeatWord(tm, n) => {
                    if tm { let c = self.colour(w); self.mon.pixels(self.t_fs, n, c) } else { self.mon.raw(self.t_fs, n, w); self.cap_raw(w, n) }
                    self.t_fs += n as u64 * self.pix_fs;
                    self.st = St::Cmd;
                }
                St::Raw(n) => {
                    let k = match self.expand_shift >> 8 & 31 { 0 => 32, k => k }.min(n);
                    let sh = self.expand_shift & 31;
                    let mut v = w;
                    for j in 0..k { self.mon.raw(self.t_fs + j as u64 * self.pix_fs, 1, v); v = v.rotate_right(sh) }
                    self.t_fs += k as u64 * self.pix_fs;
                    self.st = if n > k { St::Raw(n - k) } else { St::Cmd };
                }
                St::Tmds(n) => {
                    let k = match self.expand_shift >> 24 & 31 { 0 => 32, k => k }.min(n);
                    let sh = self.expand_shift >> 16 & 31;
                    let mut v = w;
                    if self.cap.len() < self.cap_len { let mut x = w; for _ in 0..k { self.cap_pixel(x); x = x.rotate_right(sh) } }
                    if !self.mon.capturing { self.mon.pixels(self.t_fs, k, 0) } else { for j in 0..k {
                        let c = self.colour(v);
                        self.mon.pixels(self.t_fs + j as u64 * self.pix_fs, 1, c);
                        v = v.rotate_right(sh);
                    } }
                    self.t_fs += k as u64 * self.pix_fs;
                    self.st = if n > k { St::Tmds(n - k) } else { St::Cmd };
                }
            }
        }
        any
    }
}
