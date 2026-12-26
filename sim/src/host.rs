//! ESP32-S3 side of the link. The demo application and the host SDK are the
//! real sources, compiled natively into a DLL; its Arduino / HAL calls land
//! here and turn into pin waveforms against the emulated RP2350.

use crate::si::{Edge, SpiSi};
use crate::sim::Sim;
use crate::soc::*;
use std::ffi::c_void;

pub const NS: u64 = 1_000_000;

#[repr(C)]
pub struct HostApi {
    ctx: *mut c_void,
    digital_write: extern "C" fn(*mut c_void, i32, i32),
    digital_read: extern "C" fn(*mut c_void, i32) -> i32,
    delay_us: extern "C" fn(*mut c_void, u32),
    micros: extern "C" fn(*mut c_void) -> u64,
    spi: extern "C" fn(*mut c_void, *const u8, *mut u8, u32, u32, i32),
    log: extern "C" fn(*mut c_void, *const u8, u32),
    attach_te: extern "C" fn(*mut c_void, Option<extern "C" fn()>),
    drive_cap: extern "C" fn(*mut c_void, i32, i32),
    spend_ns: extern "C" fn(*mut c_void, u32),
}

/// SCK (low, high) phase in fs for a requested clock, as Arduino-ESP32 sets it
/// up: 80 MHz / ((pre + 1) * (n + 1)), rounded down, with the edge placed at
/// (n + 1) / 2 so that odd dividers are lopsided. Which phase is the short one
/// is not documented; it is taken to be the high phase, the harder case here.
pub fn esp32_clock(hz: u32) -> (u64, u64) {
    const APB: u64 = 80_000_000;
    const FS: u64 = 1_000_000_000_000_000;
    if hz as u64 >= APB { return (FS / APB / 2, FS / APB / 2) }
    let mut best = (0u64, 1u64, 1u64); // freq, pre + 1, n + 1
    for n in 2..=64u64 {
        for pre in 1..=16u64 {
            let f = APB / (pre * n);
            if f <= hz as u64 && f > best.0 { best = (f, pre, n) }
        }
    }
    let tick = FS / APB * best.1;
    let high = best.2 / 2 * tick;
    (best.2 * tick - high, high)
}

pub struct Host {
    pub sim: Sim,
    pub t: u64,
    /// Scales every ESP32 software overhead (percent), for speed sweeps.
    pub overhead_pct: u64,
    rng: u64,
    pub jitter: bool,
    te_isr: Option<extern "C" fn()>,
    te_seen: usize,
    pub te_missed_short: u32,
    pub te_isr_calls: u64,
    pub log: Vec<(u64, String)>,
    linebuf: String,
    pub echo: bool,
    pub t0: u64,
    pub spi_bytes: u64,
    pub hang: Option<String>,
    /// Host hard deadline; when passed, HAL calls stop advancing.
    pub deadline: u64,
    /// Extra MISO sampling delay at the ESP32, fs (positive = later).
    pub miso_sample_delay: i64,
    /// Bit positions to corrupt (noise injection): flips MOSI on that bit index.
    pub glitch: Option<Box<dyn FnMut(u64) -> bool>>,
    pub bitno: u64,
    mosi: bool,
    pub undriven_reads: u64,
    /// Override the SPI clock the demo asks for (write, read), Hz.
    pub hz: (u32, u32),
    /// Analog model of the jumper wires; None = ideal wires.
    pub si: Option<SpiSi>,
    /// Called from inside long waits, for interactive front ends. Returns the
    /// simulated time at which it wants to be called next.
    pub tick: Option<Tick>,
    pub tick_at: u64,
}

pub type Tick = Box<dyn FnMut(&mut Host) -> u64>;

// ESP32 GPIO numbers used by the demo -> RP2350 GPIOs
fn map(pin: i32) -> Option<u32> {
    Some(match pin { 11 => PIN_MOSI, 12 => PIN_SCK, 13 => PIN_MISO, 10 => PIN_CS, 9 => PIN_DC, 8 => PIN_BUSY, 3 => PIN_TE, 4 => PIN_RESET, _ => return None })
}

impl Host {
    pub fn new(sim: Sim) -> Host {
        Host {
            t: sim.now_fs, sim, overhead_pct: 100, rng: 0x9e37_79b9_7f4a_7c15, jitter: true, te_isr: None, te_seen: 0, te_missed_short: 0,
            te_isr_calls: 0, log: vec![], linebuf: String::new(), echo: false, t0: 0, spi_bytes: 0, hang: None, deadline: u64::MAX,
            miso_sample_delay: 0, glitch: None, bitno: 0, mosi: false, undriven_reads: 0, hz: (0, 0), si: None, tick: None, tick_at: 0,
        }
    }

    pub fn seed(&mut self, s: u64) { self.rng = s.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1 }
    fn rand(&mut self, n: u64) -> u64 {
        self.rng ^= self.rng << 13;
        self.rng ^= self.rng >> 7;
        self.rng ^= self.rng << 17;
        self.rng % n.max(1)
    }

    /// Spend ESP32 CPU time (ns on average, scaled and jittered). The figures in
    /// this file were measured on an ESP32-S3 at 240 MHz with Arduino 2.0.17
    /// (the demo's benchmark, [HOST] lines).
    pub fn spend(&mut self, ns: u64) {
        let mut d = ns * self.overhead_pct / 100;
        if self.jitter { let j = self.rand(d / 4 + 1); d = d - d / 8 + j }
        self.t += d * NS;
    }

    pub fn attach(&mut self) {
        let s = &mut self.sim.soc;
        s.ext_mask = 1 << PIN_MOSI | 1 << PIN_CS | 1 << PIN_SCK | 1 << PIN_DC | 1 << PIN_RESET;
        s.ext_val = 1 << PIN_CS | 1 << PIN_DC | 1 << PIN_RESET;
        let now = s.now;
        s.update_pins(now);
        self.t = self.sim.now_fs;
    }

    /// Advance the GPU, pausing for `tick` whenever it is due.
    fn run_sim(&mut self, to: u64) {
        while self.tick.is_some() && self.tick_at < to {
            if self.tick_at > self.sim.now_fs { self.sim.run_until(self.tick_at) }
            let mut f = self.tick.take().unwrap();
            self.tick_at = f(self).max(self.sim.now_fs + 1);
            self.tick = Some(f);
            if self.hang.is_some() { return }
        }
        self.sim.run_until(to);
    }

    pub fn catch_up(&mut self) {
        if self.hang.is_some() { return } // the run is over; let the host code finish quickly
        let w = self.sim.soc.p.wire_delay;
        if self.t > w { let t = self.t - w; if t > self.sim.now_fs { self.run_sim(t) } }
        if self.sim.fault().is_some() && self.hang.is_none() { self.hang = Some("GPU fault".into()) }
        if self.t > self.deadline && self.hang.is_none() {
            let at: Vec<String> = self.sim.cpu.iter().map(|c| {
                let mut v: Vec<String> = c.trace.iter().map(|p| self.sim.soc.sym(*p).split('+').next().unwrap().to_string()).collect();
                v.sort();
                v.dedup();
                v.join(" ")
            }).collect();
            self.hang = Some(format!("no progress; core 0 in {}; core 1 in {}", at[0], at[1]));
        }
        // TE interrupts: the ESP32 input synchroniser needs a pulse of >= 2 APB clocks.
        while self.te_seen < self.sim.soc.te_log.len() {
            let (t, up) = self.sim.soc.te_log[self.te_seen];
            if up {
                match self.sim.soc.te_log.get(self.te_seen + 1) {
                    Some((e, _)) if e - t < 40 * NS => self.te_missed_short += 1,
                    None if self.sim.now_fs - t < 40 * NS => break,
                    _ => if let Some(f) = self.te_isr { self.te_isr_calls += 1; f() },
                }
            }
            self.te_seen += 1;
        }
    }

    /// Push driver edges through the wires and hand the GPU what its inputs see.
    fn drive_analog(&mut self, edges: &[Edge], settle_ns: f64) {
        let si = self.si.as_mut().unwrap();
        let t0 = edges[0].0 - 0.2;
        si.note(edges);
        let t1 = edges.last().unwrap().0 + settle_ns;
        let out = si.receive(&[0, 1, 2, 4, 7], t0, t1);
        for e in edges { si.glitches[e.1] -= 1 }
        for e in &out { si.glitches[e.1] += 1 }
        si.extra_edges += (out.len() as u64).saturating_sub(edges.len() as u64);
        for (t, w, up) in out { self.sim.soc.push_host((t * NS as f64) as u64, HostEv::Pin(w as u32, up)) }
    }

    fn pin(&mut self, p: u32, v: bool) {
        if self.si.is_some() {
            self.collect_gpu_edges();
            // writing the level a pin already has is not an edge
            if self.si.as_ref().unwrap().level(p as usize) == v { return }
            let e = (self.t as f64 / NS as f64, p as usize, v);
            self.drive_analog(&[e], 250.0);
            self.t += 250 * NS; // GPIO writes are at least this far apart
            return;
        }
        let at = self.t + self.sim.soc.p.wire_delay;
        self.sim.soc.push_host(at, HostEv::Pin(p, v));
    }

    pub fn dwrite(&mut self, pin: i32, v: bool) {
        self.spend(260);
        if let Some(p) = map(pin) { self.pin(p, v) }
        self.catch_up();
    }

    pub fn dread(&mut self, pin: i32) -> bool {
        self.spend(230);
        self.catch_up();
        if self.hang.is_some() { return false } // BUSY LOW: nothing to wait for any more
        let Some(p) = map(pin) else { return false };
        if self.si.is_some() {
            self.collect_gpu_edges();
            let t = (self.t - self.sim.soc.p.wire_delay) as f64 / NS as f64;
            return self.si.as_mut().unwrap().sample(p as usize, t);
        }
        self.sim.soc.pins >> p & 1 != 0
    }

    /// Mode-0, MSB-first transfer the way Arduino-ESP32 does it: a transaction
    /// preamble, then the 64-byte hardware FIFO refilled by software.
    pub fn spi(&mut self, tx: Option<&[u8]>, mut rx: Option<&mut [u8]>, len: usize, hz: u32, per_byte: bool) {
        let (low, high) = match if rx.is_some() { self.hz.1 } else { self.hz.0 } {
            0 => esp32_clock(hz),
            f => { let h = 1_000_000_000_000_000 / f as u64 / 2; (h, h) }
        };
        let w = self.sim.soc.p.wire_delay;
        self.spend(if per_byte { 500 } else { 300 });
        let chunk = if per_byte { 1 } else { 64 };
        let mut i = 0;
        while i < len {
            let n = chunk.min(len - i);
            self.spend(if per_byte { 500 } else { 1140 + 17 * n as u64 });
            self.sim.soc.miso_bits.clear();
            self.sim.soc.miso_driven.clear();
            let mut t = self.t;
            if self.si.is_some() {
                self.spi_analog(&tx, &mut rx, i, n, (low, high));
                i += n;
                continue;
            }
            for b in 0..n {
                let v = tx.map_or(0, |x| x[i + b]);
                for k in (0..8).rev() {
                    let mut bit = v >> k & 1 != 0;
                    self.bitno += 1;
                    if let Some(g) = &mut self.glitch { if g(self.bitno) { bit = !bit } }
                    self.sim.soc.push_host(t + w, HostEv::Pin(PIN_MOSI, bit));
                    let rise = t + low;
                    if rx.is_some() {
                        self.sim.soc.push_host((rise as i64 - w as i64 + self.miso_sample_delay) as u64, HostEv::SampleMiso);
                    }
                    self.sim.soc.push_host(rise + w, HostEv::Pin(PIN_SCK, true));
                    self.sim.soc.push_host(rise + high + w, HostEv::Pin(PIN_SCK, false));
                    t = rise + high;
                }
            }
            self.t = t;
            self.run_sim(t + w);
            if let Some(r) = rx.as_deref_mut() {
                let bits = std::mem::take(&mut self.sim.soc.miso_bits);
                for b in 0..n {
                    let mut v = 0u8;
                    for k in 0..8 { v = v << 1 | *bits.get(b * 8 + k).unwrap_or(&false) as u8 }
                    r[i + b] = v;
                }
                self.undriven_reads += self.sim.soc.miso_driven.iter().filter(|d| !**d).count() as u64;
            }
            i += n;
        }
        self.t = self.t.max(self.sim.now_fs);
        self.spi_bytes += len as u64;
        self.spend(if per_byte { 400 } else { 180 });
        self.catch_up();
    }

    /// The GPU's own edges (MISO, BUSY, TE) travel the same bundle of wires.
    fn collect_gpu_edges(&mut self) {
        let (ma, fast) = self.sim.soc.pad_drive(3);
        self.si.as_mut().unwrap().set_gpu_drive(ma, fast);
        let own: Vec<Edge> = self.sim.soc.out_edges.drain(..).map(|(f, p, up)| (f as f64 / NS as f64, p as usize, up)).collect();
        self.si.as_mut().unwrap().note(&own);
    }

    /// One FIFO chunk with analog wires: MOSI and SCK as waveforms, MISO sampled
    /// from the waveform produced by the GPU's actual output edges.
    fn spi_analog(&mut self, tx: &Option<&[u8]>, rx: &mut Option<&mut [u8]>, i: usize, n: usize, (low, high): (u64, u64)) {
        let ns = |fs: u64| fs as f64 / NS as f64;
        let mut e: Vec<Edge> = vec![];
        let mut last = self.mosi;
        let mut t = self.t;
        let mut rises = vec![];
        for b in 0..n {
            let v = tx.map_or(0, |x| x[i + b]);
            for k in (0..8).rev() {
                let bit = v >> k & 1 != 0;
                if bit != last { e.push((ns(t), 0, bit)); last = bit }
                e.push((ns(t + low), 2, true));
                e.push((ns(t + low + high), 2, false));
                rises.push(t + low);
                t += low + high;
            }
        }
        self.mosi = last;
        self.collect_gpu_edges();
        // CPU work between chunks leaves the last edge time to arrive
        self.drive_analog(&e, 250.0);
        self.t = t + 250 * NS;
        self.run_sim(self.t);
        self.collect_gpu_edges();
        if let Some(r) = rx.as_deref_mut() {
            let si = self.si.as_mut().unwrap();
            let oe = &mut self.sim.soc.miso_oe;
            for (q, rise) in rises.iter().enumerate() {
                let at = (*rise as i64 + self.miso_sample_delay) as u64;
                if !oe.iter().rev().find(|x| x.0 <= at).map_or(false, |x| x.1) { self.undriven_reads += 1 }
                let bit = si.sample(3, ns(at));
                let b = &mut r[i + q / 8];
                *b = *b << 1 | bit as u8;
            }
            if oe.len() > 64 { oe.drain(..oe.len() - 8); }
        }
    }

    pub fn delay_us(&mut self, us: u64) {
        self.t += us * FS_PER_US;
        self.catch_up();
    }

    pub fn api(&mut self) -> HostApi {
        extern "C" fn dw(c: *mut c_void, p: i32, v: i32) { unsafe { (*(c as *mut Host)).dwrite(p, v != 0) } }
        extern "C" fn dr(c: *mut c_void, p: i32) -> i32 { unsafe { (*(c as *mut Host)).dread(p) as i32 } }
        extern "C" fn du(c: *mut c_void, u: u32) { unsafe { let h = &mut *(c as *mut Host); h.spend(840); h.delay_us(u as u64) } }
        extern "C" fn ns(c: *mut c_void, n: u32) { unsafe { (*(c as *mut Host)).spend(n as u64) } }
        extern "C" fn mi(c: *mut c_void) -> u64 { unsafe { let h = &mut *(c as *mut Host); h.spend(60); (h.t - h.t0) / FS_PER_US } }
        extern "C" fn sp(c: *mut c_void, tx: *const u8, rx: *mut u8, n: u32, hz: u32, pb: i32) {
            unsafe {
                let h = &mut *(c as *mut Host);
                let t = if tx.is_null() { None } else { Some(std::slice::from_raw_parts(tx, n as usize)) };
                let r = if rx.is_null() { None } else { Some(std::slice::from_raw_parts_mut(rx, n as usize)) };
                h.spi(t, r, n as usize, hz, pb != 0);
            }
        }
        extern "C" fn lg(c: *mut c_void, p: *const u8, n: u32) {
            unsafe {
                let h = &mut *(c as *mut Host);
                h.spend(2000);
                let s = String::from_utf8_lossy(std::slice::from_raw_parts(p, n as usize)).to_string();
                h.linebuf += &s;
                while let Some(i) = h.linebuf.find('\n') {
                    let l: String = h.linebuf.drain(..=i).collect();
                    let l = l.trim_end().to_string();
                    if h.echo { println!("  [{:9.3} ms] {}", h.t as f64 / FS_PER_MS as f64, l) }
                    h.log.push((h.t, l));
                }
            }
        }
        extern "C" fn at(c: *mut c_void, f: Option<extern "C" fn()>) {
            unsafe { let h = &mut *(c as *mut Host); h.catch_up(); h.te_seen = h.sim.soc.te_log.len(); h.te_isr = f }
        }
        extern "C" fn dc(c: *mut c_void, _pin: i32, cap: i32) {
            // Datasheet: 40 mA at 0.66 V drop for the strongest setting, i.e.
            // 16.5 ohm; the weaker ones are 20, 10 and 5 mA.
            unsafe { if let Some(s) = &mut (*(c as *mut Host)).si { s.set_host_drive([132.0, 66.0, 33.0, 16.5][cap as usize & 3]) } }
        }
        HostApi { drive_cap: dc, ctx: self as *mut Host as *mut c_void, digital_write: dw, digital_read: dr, delay_us: du, micros: mi, spi: sp, log: lg, attach_te: at, spend_ns: ns }
    }
}

#[link(name = "kernel32")]
extern "system" {
    fn LoadLibraryA(name: *const u8) -> *mut c_void;
    fn GetProcAddress(h: *mut c_void, name: *const u8) -> *mut c_void;
    fn GetLastError() -> u32;
    fn FreeLibrary(h: *mut c_void) -> i32;
}

pub struct Demo {
    h: *mut c_void,
}

impl Demo {
    pub fn load(path: &str) -> Demo {
        let p = std::fs::canonicalize(path).unwrap_or_else(|e| panic!("{}: {}", path, e));
        let s = p.to_string_lossy().trim_start_matches(r"\\?\").to_string() + "\0";
        let h = unsafe { LoadLibraryA(s.as_ptr()) };
        assert!(!h.is_null(), "LoadLibrary({}) failed: {}", path, unsafe { GetLastError() });
        Demo { h }
    }
    /// Unload, so that loading again starts with fresh global state. No
    /// function obtained from `sym` may be called afterwards.
    pub fn unload(self) { unsafe { FreeLibrary(self.h); } }
    pub fn sym<T: Copy>(&self, name: &str) -> T {
        let n = format!("{}\0", name);
        let p = unsafe { GetProcAddress(self.h, n.as_ptr()) };
        assert!(!p.is_null(), "demo DLL has no {}", name);
        unsafe { std::mem::transmute_copy(&p) }
    }
}

#[cfg(test)]
mod tests {
    use super::esp32_clock;

    #[test]
    fn esp32_divider_steps() {
        let f = |hz| { let (l, h) = esp32_clock(hz); (1_000_000_000_000_000 / (l + h), 100 * h / (l + h)) };
        assert_eq!(f(20_000_000), (20_000_000, 50));
        assert_eq!(f(24_000_000), (20_000_000, 50)); // rounds down
        assert_eq!(f(8_000_000), (8_000_000, 50));
        assert_eq!(f(16_000_000).1, 40); // divide by 5
        assert_eq!(f(26_666_666).1, 33); // divide by 3
        assert_eq!(f(40_000_000), (40_000_000, 50));
    }
}
