//! USB device controller plus a tiny host: enumerates the CDC serial port,
//! optionally opens it (DTR), and drains bulk IN data like a serial monitor.

use crate::cpu::NEVER;
use crate::decode::{SZ_H, SZ_W};
use std::collections::VecDeque;

const MS: u64 = 1_000_000_000_000;
const US: u64 = 1_000_000_000;

#[derive(Clone, Copy, PartialEq, Debug)]
enum H { Off, WaitPullup, Reset, Setup, DataIn, StatusOut, StatusIn, Run }

pub struct Usb {
    pub dp: Vec<u8>,
    regs: Vec<u32>,
    pub next_fs: u64,
    pub attached: bool,
    pub monitor_open: bool,
    want_open: Option<bool>,
    h: H,
    script: VecDeque<[u8; 8]>,
    cur: [u8; 8],
    got: u32,
    sof: u32,
    next_sof: u64,
    pub log: Vec<u8>,
    pub configured: bool,
    /// clk_usb runs at 48 MHz; anything else and nothing works.
    pub clock_ok: bool,
    /// The serial monitor holds the port open but does not read from it.
    pub stuck: bool,
}

impl Usb {
    pub fn new() -> Usb {
        let mut regs = vec![0; 1024];
        regs[0x40 / 4] = 4; // PHY isolated until software clears it
        Usb {
            dp: vec![0; 4096], regs, next_fs: NEVER, attached: false, monitor_open: false, want_open: None, h: H::Off,
            script: VecDeque::new(), cur: [0; 8], got: 0, sof: 0, next_sof: 0, log: vec![], configured: false, clock_ok: false, stuck: false,
        }
    }

    pub fn reset(&mut self) {
        let (a, m, c, st) = (self.attached, self.monitor_open, self.clock_ok, self.stuck);
        let log = std::mem::take(&mut self.log);
        *self = Usb::new();
        self.attached = a;
        self.monitor_open = m;
        self.clock_ok = c;
        self.stuck = st;
        self.log = log;
    }

    pub fn dpram32(&self, o: u32) -> u32 {
        let o = o as usize & 0xffc;
        u32::from_le_bytes(self.dp[o..o + 4].try_into().unwrap())
    }
    fn set32(&mut self, o: usize, v: u32) { self.dp[o..o + 4].copy_from_slice(&v.to_le_bytes()) }
    pub fn dpram_write(&mut self, o: usize, sz: u8, v: u32) {
        match sz { SZ_W => self.set32(o & !3, v), SZ_H => self.dp[o..o + 2].copy_from_slice(&(v as u16).to_le_bytes()), _ => self.dp[o] = v as u8 }
    }

    pub fn ints(&self) -> u32 {
        let ss = self.regs[0x50 / 4];
        let mut v = 0;
        if self.regs[0x58 / 4] != 0 { v |= 1 << 4 }
        if ss >> 17 & 1 != 0 { v |= 1 << 16 }
        if ss >> 19 & 1 != 0 { v |= 1 << 12 }
        if self.regs[0x8c / 4] >> 17 & 1 != 0 { v |= 1 << 17 }
        (v | self.regs[0x94 / 4]) & self.regs[0x90 / 4]
    }

    pub fn peek(&self, off: u32) -> u32 {
        match off {
            0x98 => self.ints(),
            0x64 => self.regs[0x60 / 4],
            _ => self.regs[off as usize / 4 & 1023],
        }
    }
    pub fn reg_read(&mut self, off: u32) -> u32 {
        if off == 0x48 { self.regs[0x8c / 4] &= !(1 << 17); return self.sof & 0x7ff }
        self.peek(off & 0xffc)
    }
    pub fn reg_write(&mut self, off: u32, n: u32, v: u32, alias: u32, fs: u64) {
        match off {
            0x50 | 0x58 => {
                // write-1-to-clear, normally through the CLR alias
                if alias == 0 || alias == 3 { self.regs[off as usize / 4] &= !v }
            }
            0x4c => {
                let was = self.regs[0x4c / 4] >> 16 & 1;
                self.regs[0x4c / 4] = n;
                if was == 0 && n >> 16 & 1 != 0 && self.attached && self.h == H::Off {
                    self.h = H::WaitPullup;
                    self.next_fs = fs + 100 * MS; // the host debounces a new device
                }
            }
            _ => self.regs[off as usize / 4 & 1023] = n,
        }
    }

    /// Open or close the serial monitor (DTR).
    pub fn set_monitor(&mut self, open: bool) { self.want_open = Some(open) }

    fn next_setup(&mut self) {
        match self.script.pop_front() {
            Some(s) => {
                self.cur = s;
                self.got = 0;
                self.dp[0..8].copy_from_slice(&s);
                self.regs[0x50 / 4] |= 1 << 17;
                let len = u16::from_le_bytes([s[6], s[7]]);
                self.h = if s[0] & 0x80 != 0 { H::DataIn } else if len != 0 { H::Setup } else { H::StatusIn };
            }
            None => self.h = H::Run,
        }
    }

    /// Take one IN buffer if the device armed it.
    fn take_in(&mut self, ep: usize) -> Option<Vec<u8>> {
        let bc = 0x80 + ep * 8;
        let v = self.dpram32(bc as u32);
        let ctl = if ep == 0 { 0 } else { self.dpram32((ep * 8) as u32) };
        let base = if ep == 0 { 0x100 } else { ctl as usize & 0xffc0 };
        let dbl = ctl >> 30 & 1 != 0;
        if v >> 10 & 1 == 0 && !(dbl && v >> 26 & 1 != 0) { return None }
        let mut out = vec![];
        let mut n = v;
        if v >> 10 & 1 != 0 {
            let l = v as usize & 0x3ff;
            out.extend_from_slice(&self.dp[base..base + l]);
            n &= !(1 << 10 | 1 << 15);
        }
        if dbl && v >> 26 & 1 != 0 {
            let l = (v >> 16) as usize & 0x3ff;
            out.extend_from_slice(&self.dp[base + 64..base + 64 + l]);
            n &= !(1 << 26 | 1 << 31);
        }
        self.set32(bc, n);
        self.regs[0x58 / 4] |= 1 << (ep * 2);
        Some(out)
    }

    fn give_out(&mut self, ep: usize, data: &[u8]) -> bool {
        let bc = 0x84 + ep * 8;
        let v = self.dpram32(bc as u32);
        if v >> 10 & 1 == 0 { return false }
        let base = if ep == 0 { 0x100 } else { self.dpram32((ep * 8 + 4) as u32) as usize & 0xffc0 };
        self.dp[base..base + data.len()].copy_from_slice(data);
        self.set32(bc, v & !(0x3ff | 1 << 10) | data.len() as u32 | 1 << 15);
        self.regs[0x58 / 4] |= 2 << (ep * 2);
        true
    }

    pub fn run(&mut self, fs: u64) {
        // MAIN_CTRL: controller enabled, PHY no longer isolated
        if !self.clock_ok || self.regs[0x40 / 4] & 5 != 1 { self.next_fs = if self.h == H::Off { NEVER } else { fs + MS / 4 }; return }
        if fs >= self.next_sof && !matches!(self.h, H::Off | H::WaitPullup | H::Reset) {
            self.sof += 1;
            self.next_sof = fs + MS;
            self.regs[0x8c / 4] |= 1 << 17;
        }
        match self.h {
            H::Off => { self.next_fs = NEVER; return }
            H::WaitPullup => {
                self.regs[0x50 / 4] |= 1 << 19 | 1 << 16;
                self.h = H::Reset;
                self.next_fs = fs + 60 * MS; // 50 ms of reset, 10 ms to recover
                return;
            }
            H::Reset => {
                self.next_sof = fs + MS;
                self.script = [
                    [0x80, 6, 0, 1, 0, 0, 18, 0],
                    [0x00, 5, 7, 0, 0, 0, 0, 0],
                    [0x80, 6, 0, 1, 0, 0, 18, 0],
                    [0x80, 6, 0, 2, 0, 0, 255, 0],
                    [0x00, 9, 1, 0, 0, 0, 0, 0],
                    [0x21, 0x20, 0, 0, 0, 0, 7, 0],
                    [0x21, 0x22, 0, 0, 0, 0, 0, 0],
                ].into();
                if self.monitor_open { self.want_open = Some(true) }
                self.next_setup();
            }
            H::DataIn => if let Some(d) = self.take_in(0) {
                self.got += d.len() as u32;
                let want = u16::from_le_bytes([self.cur[6], self.cur[7]]) as u32;
                if d.len() < 64 || self.got >= want { self.h = H::StatusOut }
            },
            H::StatusOut => if self.give_out(0, &[]) { self.next_setup() },
            H::Setup => if self.give_out(0, &[0x00, 0xc2, 0x01, 0, 0, 0, 8]) { self.h = H::StatusIn },
            H::StatusIn => if self.take_in(0).is_some() {
                if self.cur[1] == 9 { self.configured = true }
                self.next_setup();
            },
            H::Run => {
                if let Some(o) = self.want_open.take() {
                    self.monitor_open = o;
                    self.script.push_back([0x21, 0x22, o as u8 * 3, 0, 0, 0, 0, 0]);
                    self.next_setup();
                } else if self.monitor_open && !self.stuck {
                    for ep in 1..8 {
                        let c = self.dpram32(ep as u32 * 8);
                        if c >> 31 != 0 && c >> 26 & 3 == 2 {
                            if let Some(d) = self.take_in(ep) { self.log.extend_from_slice(&d) }
                        }
                    }
                }
            }
        }
        // 19 bulk packets of 64 bytes fit in a millisecond; two are taken at once
        let step = if self.h == H::Run && !self.monitor_open { MS } else { 105 * US };
        self.next_fs = (fs + step).min(self.next_sof.max(fs + US));
    }
}
