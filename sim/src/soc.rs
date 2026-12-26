//! RP2350 system model: memories, bus latencies, XIP cache + QMI, clock tree,
//! GPIO, SIO, timer, resets, bootrom shims. DMA / PIO / HSTX / USB live in
//! their own files and are driven from the event loop here.
//!
//! Time base: `cycle` = clk_sys cycles. Anything in another clock domain
//! (HSTX, SPI host, USB, timer) is kept in femtoseconds and converted.

use crate::cpu::{Cpu, NEVER};
use crate::decode::*;
use crate::dma::Dma;
use crate::hstx::Hstx;
use crate::pio::Pio;
use crate::usb::Usb;
use std::collections::{BTreeMap, VecDeque};

pub const FS_PER_US: u64 = 1_000_000_000;
pub const FS_PER_MS: u64 = 1_000_000_000_000;
pub const RAM_SIZE: usize = 0x82000;

pub const E_HOST: usize = 0;
pub const E_PIO: usize = 1;
pub const E_HSTX: usize = 2;
pub const E_DMA: usize = 3;
pub const E_TIMER: usize = 4;
pub const E_USB: usize = 5;
pub const E_MISC: usize = 6;
pub const NEV: usize = 7;

// GPIO numbers of the host link (must match include/feature_flags.h)
pub const PIN_MOSI: u32 = 0;
pub const PIN_CS: u32 = 1;
pub const PIN_SCK: u32 = 2;
pub const PIN_MISO: u32 = 3;
pub const PIN_DC: u32 = 4;
pub const PIN_BUSY: u32 = 5;
pub const PIN_TE: u32 = 6;
pub const PIN_RESET: u32 = 7;

#[derive(Clone, Copy, Debug)]
pub enum HostEv {
    Pin(u32, bool),
    SampleMiso,
}

/// Knobs for the parts of the chip whose exact behaviour is undocumented, and
/// for margin sweeps.
#[derive(Clone)]
pub struct Params {
    /// Datasheet text says EN=0 stops FIFO pops; it does not say it flushes.
    pub hstx_en0_flushes_fifo: bool,
    /// Model RP2350-E5 (aborting a chained channel re-triggers its partner).
    pub erratum_e5: bool,
    /// Extra cycles added to every flash cache miss.
    pub flash_extra: u32,
    /// DREQ round trip, clk_sys cycles.
    pub dreq_latency: u64,
    /// Chain trigger latency, clk_sys cycles.
    pub chain_latency: u64,
    /// One-way pad + wire delay between host and GPU, fs.
    pub wire_delay: u64,
    /// Alternative reading of SM_RESTART: output shift counter = "full".
    pub osr_full_on_restart: bool,
    /// Flash clock divider the bootrom leaves behind.
    pub boot_clkdiv: u32,
}

impl Default for Params {
    fn default() -> Self {
        Params {
            hstx_en0_flushes_fifo: false,
            erratum_e5: true,
            flash_extra: 0,
            dreq_latency: 5,
            chain_latency: 4,
            wire_delay: 6_000_000, // 6 ns
            osr_full_on_restart: false,
            boot_clkdiv: 3,
        }
    }
}

pub struct Xip {
    tags: Vec<[u32; 2]>,
    lru: Vec<u8>,
    qmi_free: u64,
    next_seq: u32,
    cooldown_until: u64,
    pub hits: [u64; 2],
    pub misses: [u64; 2],
    pub stall: [u64; 2],
}

pub struct Soc {
    pub p: Params,
    pub flash: Vec<u8>,
    pub ram: Vec<u8>,
    ops_flash: Vec<Op>,
    ops_ram: Vec<Op>,
    code_block: Vec<bool>,
    pub apb: Vec<u32>,
    pub irq_lines: [u64; 2],
    pub irq_dirty: bool,
    pub excl: [Option<u32>; 2],
    pub sev: bool,
    pub ev: [u64; NEV],
    pub next_ev: u64,
    pub now: u64,
    // clk_sys mapping
    base_cyc: u64,
    base_fs: u64,
    pub sys_period: u64,
    pub sys_hz: u64,
    pub hstx_hz: u64,
    pll_lock_at: [u64; 2],
    pub xip: Xip,
    bank_dma: [u64; 10],
    bank_cpu: [(u64, u8); 10],
    pub contention: [u64; 2],
    pub dma: Dma,
    pub hstx: Hstx,
    pub pio: [Pio; 3],
    pub usb: Usb,
    // SIO
    pub sio_out: u32,
    pub sio_oe: u32,
    fifo: [VecDeque<u32>; 2], // fifo[i] is read by core i
    fifo_err: [u32; 2],
    doorbell: [u32; 2],
    boot1_step: usize,
    boot1_words: [u32; 3],
    pub core1_start: Option<(u32, u32, u32)>,
    pub core1_reset: bool,
    pub reboot: bool,
    // GPIO
    mask_sio: u32,
    mask_pio: [u32; 3],
    pub mask_hstx: u32,
    mask_in: u32,
    pull_up: u32,
    pub ext_val: u32,
    pub ext_mask: u32,
    pub pins: u32,
    /// (cycle, value) history for the 2-stage input synchroniser.
    pin_hist: VecDeque<(u64, u32)>,
    pin_sync: u32,
    gpio_edges: [u32; 6],
    pub contention_pins: u32,
    pub busy_rises: Vec<u64>,
    pub te_log: Vec<(u64, bool)>,
    /// Edges on pins the GPU drives towards the host (MISO, BUSY, TE), fs.
    pub out_edges: Vec<(u64, u32, bool)>,
    pub log_out: bool,
    // timer
    alarms: [u32; 4],
    armed: u32,
    timer_intr: u32,
    pub host_q: VecDeque<(u64, HostEv)>,
    pub miso_bits: Vec<bool>,
    pub miso_driven: Vec<bool>,
    pub syms: BTreeMap<u32, String>,
    pub sym_addr: std::collections::HashMap<String, u32>,
    pub watchdog_at: u64,
    pub warnings: Vec<String>,
    rom_fns: Vec<u32>,
}

fn blk(a: u32) -> usize {
    ((a - 0x4000_0000) >> 15) as usize
}

fn ix(a: u32) -> usize {
    blk(a) * 1024 + ((a & 0xfff) >> 2) as usize
}

const RESETS: u32 = 0x4002_0000;
const CLOCKS: u32 = 0x4001_0000;
const IO_BANK0: u32 = 0x4002_8000;
const PADS: u32 = 0x4003_8000;
const PLL_SYS: u32 = 0x4005_0000;
const PLL_USB: u32 = 0x4005_8000;
const QMI: u32 = 0x400d_0000;
const TIMER0: u32 = 0x400b_0000;
const HSTX_CTRL: u32 = 0x400c_0000;
const WATCHDOG: u32 = 0x400d_8000;

impl Soc {
    pub fn new(p: Params) -> Soc {
        let mut s = Soc {
            flash: vec![0xff; 0x20_0000],
            ram: vec![0; RAM_SIZE],
            ops_flash: vec![EMPTY; 0x4_0000],
            ops_ram: vec![EMPTY; RAM_SIZE / 2],
            code_block: vec![false; RAM_SIZE >> 6],
            apb: vec![0; 48 * 1024],
            irq_lines: [0; 2],
            irq_dirty: false,
            excl: [None; 2],
            sev: false,
            ev: [NEVER; NEV],
            next_ev: NEVER,
            now: 0,
            base_cyc: 0,
            base_fs: 0,
            sys_period: 1_000_000_000_000_000 / 12_000_000,
            sys_hz: 12_000_000,
            hstx_hz: 0,
            pll_lock_at: [NEVER; 2],
            xip: Xip { tags: vec![[!0; 2]; 1024], lru: vec![0; 1024], qmi_free: 0, next_seq: !0, cooldown_until: 0, hits: [0; 2], misses: [0; 2], stall: [0; 2] },
            bank_dma: [NEVER; 10],
            bank_cpu: [(NEVER, 0); 10],
            contention: [0; 2],
            dma: Dma::new(),
            hstx: Hstx::new(),
            pio: [Pio::new(0), Pio::new(1), Pio::new(2)],
            usb: Usb::new(),
            sio_out: 0,
            sio_oe: 0,
            fifo: [VecDeque::new(), VecDeque::new()],
            fifo_err: [0; 2],
            doorbell: [0; 2],
            boot1_step: 0,
            boot1_words: [0; 3],
            core1_start: None,
            core1_reset: false,
            reboot: false,
            mask_sio: 0,
            mask_pio: [0; 3],
            mask_hstx: 0,
            mask_in: 0,
            pull_up: 0,
            ext_val: 0,
            ext_mask: 0,
            pins: 0,
            pin_hist: VecDeque::new(),
            pin_sync: 0,
            gpio_edges: [0; 6],
            contention_pins: 0,
            busy_rises: vec![],
            te_log: vec![],
            out_edges: vec![],
            log_out: false,
            alarms: [0; 4],
            armed: 0,
            timer_intr: 0,
            host_q: VecDeque::new(),
            miso_bits: vec![],
            miso_driven: vec![],
            syms: BTreeMap::new(),
            sym_addr: Default::default(),
            watchdog_at: NEVER,
            warnings: vec![],
            rom_fns: vec![],
            p,
        };
        for g in 0..48 {
            s.apb[ix(IO_BANK0) + g * 2 + 1] = 0x1f;
            s.apb[ix(PADS) + 1 + g] = 0x116;
        }
        s.apb[ix(RESETS)] = 0x1fff_ffff;
        // EBh quad read with command prefix, as left by the RP2350 bootrom.
        s.apb[ix(QMI + 0x0c)] = 1 << 30 | 2 << 28 | 7 << 12 | 2 << 8 | s.p.boot_clkdiv;
        s.apb[ix(HSTX_CTRL)] = 0x1005_0600;
        s.apb[ix(HSTX_CTRL + 0x24)] = 0x0100_0100;
        for b in [PLL_SYS, PLL_USB] { s.apb[ix(b)] = 1; s.apb[ix(b + 4)] = 0x2d; s.apb[ix(b + 12)] = 0x7_7000; }
        s.apb[ix(0x4000_0000)] = 0x2000_4927; // SYSINFO chip id
        s
    }

    // ---------------------------------------------------------------- time

    #[inline(always)]
    pub fn fs(&self, cyc: u64) -> u64 {
        self.base_fs + (cyc - self.base_cyc) * self.sys_period
    }
    #[inline(always)]
    pub fn cyc(&self, fs: u64) -> u64 {
        if fs == NEVER { return NEVER }
        if fs <= self.base_fs { return self.base_cyc }
        self.base_cyc + (fs - self.base_fs + self.sys_period - 1) / self.sys_period
    }
    pub fn rebase(&mut self, cyc: u64, fs: u64) {
        self.base_cyc = cyc;
        self.base_fs = fs;
        self.now = cyc;
    }
    pub fn ms(&self, cyc: u64) -> f64 {
        self.fs(cyc) as f64 / FS_PER_MS as f64
    }
    pub fn us_now(&self, cyc: u64) -> u64 {
        self.fs(cyc) / FS_PER_US
    }

    #[inline(always)]
    pub fn sched(&mut self, e: usize, at: u64) {
        self.ev[e] = at;
        self.next_ev = self.ev.iter().copied().min().unwrap();
    }
    #[inline(always)]
    pub fn poke(&mut self, e: usize, at: u64) {
        if at < self.ev[e] {
            self.ev[e] = at;
            if at < self.next_ev { self.next_ev = at }
        }
    }

    pub fn sym(&self, a: u32) -> String {
        match self.syms.range(..=(a | 1)).next_back() {
            Some((s, n)) => format!("{}+{:x}", n, a.wrapping_sub(*s & !1)),
            None => format!("{:08x}", a),
        }
    }

    fn update_clocks(&mut self, t: u64) {
        let pll = |s: &Soc, b: u32, i: usize| -> u64 {
            let pwr = s.apb[ix(b + 4)];
            if pwr & 0x21 != 0 || s.pll_lock_at[i] == NEVER { return 0 }
            let refdiv = (s.apb[ix(b)] & 63).max(1) as u64;
            let vco = 12_000_000 / refdiv * (s.apb[ix(b + 8)] & 0xfff) as u64;
            let pr = s.apb[ix(b + 12)];
            vco / ((pr >> 16 & 7).max(1) as u64 * (pr >> 12 & 7).max(1) as u64)
        };
        let ps = pll(self, PLL_SYS, 0);
        let pu = pll(self, PLL_USB, 1);
        let r = |s: &Soc, o: u32| s.apb[ix(CLOCKS + o)];
        let sys_ctl = r(self, 0x3c);
        let mut sys = 12_000_000;
        if sys_ctl & 1 != 0 {
            sys = match sys_ctl >> 5 & 7 { 0 => ps, 1 => pu, _ => 12_000_000 };
            let d = r(self, 0x40) >> 16;
            if d > 1 { sys /= d as u64 }
        }
        if sys == 0 {
            self.warnings.push("clk_sys stopped (PLL off while selected)".into());
            sys = 12_000_000;
        }
        let hc = r(self, 0x54);
        let mut h = if hc & 0x800 == 0 { 0 } else { match hc >> 5 & 7 { 0 => sys, 1 => ps, 2 => pu, _ => 0 } };
        let d = r(self, 0x58) >> 16;
        if d > 1 { h /= d as u64 }
        if h != self.hstx_hz {
            self.hstx_hz = h;
            let fs = self.fs(t);
            self.hstx.set_clock(h, fs);
            let at = self.cyc(self.hstx.next_fs());
            self.sched(E_HSTX, at);
        }
        if sys != self.sys_hz {
            let fs = self.fs(t);
            self.base_cyc = t;
            self.base_fs = fs;
            self.sys_hz = sys;
            self.sys_period = 1_000_000_000_000_000 / sys;
            let h = self.cyc(self.hstx.next_fs());
            self.sched(E_HSTX, h);
            let h = self.host_q.front().map_or(NEVER, |e| self.cyc(e.0));
            self.sched(E_HOST, h);
            let u = self.cyc(self.usb.next_fs);
            self.sched(E_USB, u);
            self.arm_timer(t);
        }
    }

    // ---------------------------------------------------------------- memory

    #[inline(always)]
    fn bank(a: u32) -> usize {
        let o = a & 0xfffff;
        if o < 0x40000 { (o >> 2 & 3) as usize } else if o < 0x80000 { 4 + (o >> 2 & 3) as usize } else if o < 0x81000 { 8 } else { 9 }
    }

    /// One wait state when another master used the same SRAM bank this cycle.
    #[inline(always)]
    fn bank_wait(&mut self, core: usize, a: u32, t: u64) -> u32 {
        let b = Self::bank(a);
        let mut w = 0;
        if self.bank_dma[b] == t { w += 1 }
        let c = self.bank_cpu[b];
        if c.0 == t && c.1 as usize != core { w += 1 }
        self.bank_cpu[b] = (t + w as u64, core as u8);
        self.contention[core] += w as u64;
        w
    }

    pub fn dma_touch(&mut self, a: u32, t: u64) {
        if a >> 28 == 2 {
            self.bank_dma[Self::bank(a)] = t;
        }
    }

    /// XIP lookup. Returns added stall cycles (0 on a hit).
    fn xip_access(&mut self, core: usize, a: u32, t: u64, cached: bool) -> u32 {
        let off = a & 0x3ff_ffff;
        let line = off >> 3;
        let set = (line & 1023) as usize;
        if cached {
            for w in 0..2 {
                if self.xip.tags[set][w] == line {
                    self.xip.lru[set] = w as u8 ^ 1;
                    self.xip.hits[core] += 1;
                    return 0;
                }
            }
        }
        self.xip.misses[core] += 1;
        let tm = self.apb[ix(QMI + 0x0c)];
        let div = match tm & 0xff { 0 => 256, d => d } as u64;
        let cooldown = (tm >> 30 & 3) as u64 * 64;
        let mut s = t.max(self.xip.qmi_free);
        let addr = line * 8;
        let seq = addr == self.xip.next_seq && s <= self.xip.cooldown_until && addr & 1023 != 0;
        if seq {
            s += 16 * div;
        } else {
            // deselect, select, 8 SCK command + 6 addr + 2 mode + 4 dummy + 16 data
            s += (tm >> 12 & 31) as u64 + div / 2 + div / 2 + 36 * div;
        }
        let done = s + (tm >> 8 & 7) as u64 / 2 + 4 + self.p.flash_extra as u64;
        self.xip.qmi_free = s;
        self.xip.next_seq = addr + 8;
        self.xip.cooldown_until = s + cooldown;
        if cached {
            let w = self.xip.lru[set] as usize & 1;
            self.xip.tags[set][w] = line;
            self.xip.lru[set] = w as u8 ^ 1;
        }
        let st = (done - t) as u32;
        self.xip.stall[core] += st as u64;
        st
    }

    pub fn flush_xip(&mut self) {
        for t in self.xip.tags.iter_mut() { *t = [!0; 2] }
    }

    #[inline(always)]
    pub fn fetch_cost(&mut self, core: usize, pc: u32, t: u64) -> u32 {
        if pc >> 28 == 1 {
            self.xip_access(core, pc, t, pc & 0x0c00_0000 == 0)
        } else {
            // Code in SRAM is fetched over the system bus, which data shares.
            1 + self.bank_wait(core, pc, t)
        }
    }

    #[inline(always)]
    pub fn fetch16(&self, pc: u32) -> u16 {
        if pc >> 28 == 1 {
            let o = (pc & 0x3ff_ffff) as usize;
            if o + 1 < self.flash.len() { u16::from_le_bytes([self.flash[o], self.flash[o + 1]]) } else { 0 }
        } else {
            let o = (pc.wrapping_sub(0x2000_0000)) as usize;
            if o + 1 < RAM_SIZE { u16::from_le_bytes([self.ram[o], self.ram[o + 1]]) } else { 0 }
        }
    }

    #[inline(always)]
    pub fn op_at(&self, pc: u32) -> &Op {
        if pc >> 28 == 1 {
            &self.ops_flash[((pc & 0x3ff_ffff) >> 1) as usize & 0x3_ffff]
        } else {
            let o = (pc.wrapping_sub(0x2000_0000) >> 1) as usize;
            if o < self.ops_ram.len() { &self.ops_ram[o] } else { &EMPTY }
        }
    }

    pub fn put_op(&mut self, pc: u32, o: Op) {
        if pc >> 28 == 1 {
            self.ops_flash[((pc & 0x3ff_ffff) >> 1) as usize & 0x3_ffff] = o;
        } else {
            let i = (pc.wrapping_sub(0x2000_0000) >> 1) as usize;
            if i < self.ops_ram.len() {
                self.ops_ram[i] = o;
                self.code_block[i >> 5] = true;
                self.code_block[((i + 1) >> 5).min((RAM_SIZE >> 6) - 1)] = true;
            }
        }
    }

    pub fn ram_peek32(&self, a: u32) -> u32 {
        let o = a.wrapping_sub(0x2000_0000) as usize;
        if o + 4 > RAM_SIZE { return 0 }
        u32::from_le_bytes(self.ram[o..o + 4].try_into().unwrap())
    }

    pub fn ram_poke32(&mut self, a: u32, v: u32) {
        let o = a.wrapping_sub(0x2000_0000) as usize;
        if o + 4 <= RAM_SIZE { self.ram_store(o, 2, v) }
    }

    #[inline(always)]
    fn ram_store(&mut self, o: usize, sz: u8, v: u32) {
        match sz {
            SZ_W => self.ram[o..o + 4].copy_from_slice(&v.to_le_bytes()),
            SZ_H => self.ram[o..o + 2].copy_from_slice(&(v as u16).to_le_bytes()),
            _ => self.ram[o] = v as u8,
        }
        if self.code_block[o >> 6] {
            let b = o >> 6;
            for i in b * 32..(b + 1) * 32 { self.ops_ram[i] = EMPTY }
            self.code_block[b] = false;
        }
    }

    #[inline(always)]
    fn ext(v: u32, a: u32, sz: u8) -> u32 {
        match sz {
            SZ_W => v,
            SZ_B => v >> ((a & 3) * 8) & 0xff,
            SZ_H => v >> ((a & 2) * 8) & 0xffff,
            SZ_SB => (v >> ((a & 3) * 8)) as i8 as i32 as u32,
            _ => (v >> ((a & 2) * 8)) as i16 as i32 as u32,
        }
    }

    /// CPU / DMA data read. Returns (value, wait states).
    #[inline(always)]
    pub fn read(&mut self, core: usize, a: u32, sz: u8, t: u64) -> (u32, u32) {
        if a >> 28 == 2 {
            let o = (a - 0x2000_0000) as usize;
            let w = self.bank_wait(core, a, t);
            if o + 4 <= RAM_SIZE {
                let v = u32::from_le_bytes(self.ram[o..o + 4].try_into().unwrap());
                return (match sz { SZ_W => v, SZ_B => v & 0xff, SZ_H => v & 0xffff, SZ_SB => v as i8 as i32 as u32, _ => v as i16 as i32 as u32 }, w);
            }
            if o < RAM_SIZE { return (self.ram[o] as u32, w) }
            self.warn(format!("core{} read past SRAM {:08x}", core, a));
            return (0, 0);
        }
        self.read_slow(core, a, sz, t)
    }

    fn read_slow(&mut self, core: usize, a: u32, sz: u8, t: u64) -> (u32, u32) {
        match a >> 28 {
            0 => (if a == 0x16 { 0x101 } else { 0 }, 0),
            1 => {
                let w = self.xip_access(core, a, t, a & 0x0c00_0000 == 0);
                let o = (a & 0x3ff_ffff) as usize;
                let mut b = [0u8; 4];
                for i in 0..4 { b[i] = *self.flash.get(o + i).unwrap_or(&0xff) }
                (Self::ext(u32::from_le_bytes(b), 0, sz), w)
            }
            4 => {
                self.sync(t);
                (Self::ext(self.apb_read(a & !3, t), a, sz), 3)
            }
            5 => {
                self.sync(t);
                (Self::ext(self.ahb_read(a & !3, t), a, sz), 1)
            }
            0xd => (Self::ext(self.sio_read(core, a & !3, t), a, sz), 0),
            _ => {
                self.warn(format!("core{} read of unmapped {:08x}", core, a));
                (0, 0)
            }
        }
    }

    #[inline(always)]
    pub fn write(&mut self, core: usize, a: u32, sz: u8, v: u32, t: u64) -> u32 {
        if a >> 28 == 2 {
            let o = (a - 0x2000_0000) as usize;
            if o + 4 <= RAM_SIZE || o < RAM_SIZE && sz != SZ_W {
                let w = self.bank_wait(core, a, t);
                self.ram_store(o, sz, v);
                let other = core ^ 1;
                if self.excl[other] == Some(a & !7) { self.excl[other] = None }
                return w;
            }
            self.warn(format!("core{} write past SRAM {:08x}", core, a));
            return 0;
        }
        self.write_slow(core, a, sz, v, t)
    }

    fn write_slow(&mut self, core: usize, a: u32, sz: u8, v: u32, t: u64) -> u32 {
        // IO registers ignore access width: narrow data is replicated.
        let v = match sz { SZ_B => (v & 0xff) * 0x0101_0101, SZ_H => (v & 0xffff) * 0x1_0001, _ => v };
        match a >> 28 {
            4 => { self.sync(t); self.apb_write(a & !3, v, t); 3 }
            5 => { self.sync(t); self.ahb_write(a, sz, v, t); 1 }
            0xd => { self.sio_write(core, a & !3, v, t); 0 }
            1 => {
                if a >> 24 == 0x18 || a >> 24 == 0x1b { self.flush_xip(); return 1 }
                self.warn(format!("core{} write to flash {:08x}", core, a));
                0
            }
            0 if a < 0x8000 => 0, // ROM ignores writes (TinyUSB pokes a NULL EP0 control pointer)
            _ => { self.warn(format!("core{} write of {:08x} to unmapped {:08x}", core, v, a)); 0 }
        }
    }

    /// DMA reads outside SRAM. Runs inside the event loop, so must not sync().
    pub fn dma_read_io(&mut self, a: u32, sz: u8, t: u64) -> (u32, u32) {
        match a >> 28 {
            1 => self.read_slow(0, a, sz, t),
            4 => (Self::ext(self.apb_read(a & !3, t), a, sz), 3),
            5 => (Self::ext(self.ahb_read(a & !3, t), a, sz), 0),
            _ => { self.warn(format!("DMA read of unmapped {:08x}", a)); (0, 0) }
        }
    }
    pub fn dma_write_apb(&mut self, a: u32, v: u32, t: u64) {
        if a >> 28 == 4 { self.apb_write(a & !3, v, t) } else { self.warn(format!("DMA write to unmapped {:08x}", a)) }
    }

    pub fn warn(&mut self, s: String) {
        if self.warnings.len() < 200 { self.warnings.push(format!("{:.4} ms: {}", self.ms(self.now), s)) }
    }

    /// Bring devices up to date with a CPU access that lands mid-instruction.
    #[inline(always)]
    fn sync(&mut self, t: u64) {
        while self.next_ev <= t {
            let e = self.next_ev;
            self.process(e);
        }
        self.now = t;
    }

    // ---------------------------------------------------------------- APB

    fn apb_read(&mut self, a: u32, t: u64) -> u32 {
        let base = a & !0x7fff;
        let off = a & 0xfff;
        match base {
            RESETS if off == 8 => !self.apb[ix(RESETS)] & 0x1fff_ffff,
            CLOCKS => match off {
                0x38 => 1 << (self.apb[ix(CLOCKS + 0x30)] & 3),
                0x44 => 1 << (self.apb[ix(CLOCKS + 0x3c)] & 1),
                0x5c | 0x50 | 0x68 | 0x74 => 1,
                _ => self.apb[ix(a & !0x3000)],
            },
            0x4001_8000 if off == 0xc => 0x01ff_ffff,
            0x4004_8000 if off == 4 => 0x8000_1000, // XOSC stable
            PLL_SYS | PLL_USB if off == 0 => {
                let i = (base == PLL_USB) as usize;
                let l = self.pll_lock_at[i] != NEVER && self.fs(t) >= self.pll_lock_at[i];
                self.apb[ix(base)] & 0x7fff_ffff | (l as u32) << 31
            }
            TIMER0 => match off {
                0x04 | 0x0c | 0x28 => self.us_now(t) as u32,
                0x00 | 0x08 | 0x24 => (self.us_now(t) >> 32) as u32,
                0x20 => self.armed,
                0x3c => self.timer_intr,
                0x40 => self.apb[ix(a & !0x3000)],
                0x48 => (self.timer_intr | self.apb[ix(TIMER0 + 0x44)]) & self.apb[ix(TIMER0 + 0x40)],
                0x10..=0x1c => self.alarms[((off - 0x10) / 4) as usize],
                _ => self.apb[ix(a & !0x3000)],
            },
            IO_BANK0 => self.io_read(off),
            0x4010_0000 => match off {
                0x0c => self.apb[ix(a & !0x3000)] & 0x7fff,
                0x2c => self.apb[ix(a & !0x3000)] | 1 << 16,
                _ => self.apb[ix(a & !0x3000)],
            },
            0x4010_8000 => self.apb[ix(a & !0x3000)] | if off % 12 == 0 { 2 } else { 0 },
            0x400e_0000 if off >= 0x808 => 1, // BOOTLOCKs: claim always succeeds
            WATCHDOG => match off {
                8 => 0,
                _ => self.apb[ix(a & !0x3000)],
            },
            0x4000_0000 if off == 0 => 0x2000_4927,
            _ => self.apb[ix(a & !0x3000)],
        }
    }

    fn apb_write(&mut self, a: u32, v: u32, t: u64) {
        let alias = a >> 12 & 3;
        let a = a & !0x3000;
        let base = a & !0x7fff;
        let off = a & 0xfff;
        let i = ix(a);
        let raw = if base == TIMER0 && off == 0x3c { 0 } else { self.apb[i] };
        let n = match alias { 0 => v, 1 => raw ^ v, 2 => raw | v, _ => raw & !v };
        match base {
            RESETS if off == 0 => {
                let newly = n & !raw;
                self.apb[i] = n;
                if newly >> 3 & 1 != 0 {
                    for o in 0..12 { self.apb[ix(HSTX_CTRL) + o] = 0 }
                    self.apb[ix(HSTX_CTRL)] = 0x1005_0600;
                    self.apb[ix(HSTX_CTRL + 0x24)] = 0x0100_0100;
                    let fs = self.fs(t);
                    self.hstx.reset(fs);
                    self.sched(E_HSTX, NEVER);
                    self.poke(E_DMA, t + 1);
                }
                for (k, b) in [PLL_SYS, PLL_USB].iter().enumerate() {
                    if newly >> (14 + k) & 1 != 0 {
                        self.apb[ix(*b)] = 1;
                        self.apb[ix(*b + 4)] = 0x2d;
                        self.apb[ix(*b + 8)] = 0;
                        self.apb[ix(*b + 12)] = 0x7_7000;
                        self.pll_lock_at[k] = NEVER;
                        self.update_clocks(t);
                    }
                }
                if newly >> 28 & 1 != 0 { self.usb.reset() }
                for k in 0..3 { if newly >> (11 + k) & 1 != 0 { self.pio[k] = Pio::new(k) } }
                if newly >> 2 & 1 != 0 { self.dma = Dma::new() }
                return;
            }
            0x4001_8000 if off == 4 => {
                self.apb[i] = n;
                if n >> 24 & 1 != 0 { self.core1_reset = true; self.boot1_step = 0; }
                return;
            }
            PLL_SYS | PLL_USB => {
                self.apb[i] = n;
                let k = (base == PLL_USB) as usize;
                let pwr = self.apb[ix(base + 4)];
                if pwr & 0x21 != 0 { self.pll_lock_at[k] = NEVER }
                else if self.pll_lock_at[k] == NEVER {
                    let refdiv = (self.apb[ix(base)] & 63).max(1) as u64;
                    let vco = 12_000_000 / refdiv * (self.apb[ix(base + 8)] & 0xfff) as u64;
                    if vco == 0 {
                        // feedback divider not programmed yet
                    } else if (750_000_000..=1_600_000_000).contains(&vco) {
                        self.pll_lock_at[k] = self.fs(t) + 60 * FS_PER_US;
                    } else {
                        self.warn(format!("PLL{} VCO {} MHz outside 750-1600 MHz: never locks", k, vco / 1_000_000));
                    }
                }
                self.update_clocks(t);
                return;
            }
            CLOCKS => { self.apb[i] = n; self.update_clocks(t); return }
            IO_BANK0 => { self.io_write(off, n, v, alias, t); return }
            PADS => { self.apb[i] = n; self.update_masks(t); return }
            TIMER0 => {
                match off {
                    0x10..=0x1c => {
                        let k = ((off - 0x10) / 4) as usize;
                        self.alarms[k] = n;
                        self.armed |= 1 << k;
                        self.arm_timer(t);
                    }
                    0x20 => { self.armed &= !v; self.arm_timer(t) }
                    0x3c => self.timer_intr &= !v,
                    _ => self.apb[i] = n,
                }
                self.timer_irq();
                return;
            }
            HSTX_CTRL => {
                self.apb[i] = n;
                let fs = self.fs(t);
                self.hstx.reg_write(off, n, fs, self.p.hstx_en0_flushes_fifo);
                let at = self.cyc(self.hstx.next_fs());
                self.sched(E_HSTX, at);
                self.poke(E_DMA, t + 1);
                return;
            }
            WATCHDOG => {
                match off {
                    0 => {
                        self.apb[i] = n & 0x7fff_ffff;
                        if n >> 31 != 0 { self.reboot = true }
                        self.watchdog_at = if n >> 30 & 1 != 0 { self.fs(t) + self.apb[ix(WATCHDOG + 4)] as u64 * FS_PER_US } else { NEVER };
                    }
                    4 => {
                        self.apb[i] = n & 0xff_ffff;
                        if self.apb[ix(WATCHDOG)] >> 30 & 1 != 0 { self.watchdog_at = self.fs(t) + (n & 0xff_ffff) as u64 * FS_PER_US }
                    }
                    _ => self.apb[i] = n,
                }
                let w = self.cyc(self.watchdog_at);
                self.sched(E_MISC, w);
                return;
            }
            _ => {}
        }
        self.apb[i] = n;
    }

    // ---------------------------------------------------------------- AHB

    fn ahb_read(&mut self, a: u32, t: u64) -> u32 {
        match a >> 20 {
            0x500 => self.dma.read(a & 0xfff),
            0x501 => if a & 0x10000 == 0 { self.usb.dpram32(a & 0xfff) } else { self.usb.reg_read(a & 0xfff) },
            0x502..=0x504 => {
                let k = ((a >> 20) - 0x502) as usize;
                let v = self.pio[k].read(a & 0xfff);
                self.poke(E_PIO, t + 1);
                self.pio_irq(k);
                v
            }
            0x506 => if a & 0xfff == 0 { self.hstx.stat() } else { 0 },
            _ => 0,
        }
    }

    pub fn ahb_write(&mut self, a: u32, sz: u8, v: u32, t: u64) {
        let alias = a >> 12 & 3;
        let off = a & 0xffc;
        match a >> 20 {
            0x500 => {
                let raw = if alias == 0 { 0 } else { self.dma.peek(off) };
                let n = match alias { 0 => v, 1 => raw ^ v, 2 => raw | v, _ => raw & !v };
                self.dma.write(off, n, t, self.p.erratum_e5);
                self.dma_irq();
                self.poke(E_DMA, t + 1);
            }
            0x501 => {
                if a & 0x10000 == 0 {
                    self.usb.dpram_write((a & 0xfff) as usize, sz, v);
                } else {
                    let raw = self.usb.peek(off);
                    let n = match alias { 0 => v, 1 => raw ^ v, 2 => raw | v, _ => raw & !v };
                    let fs = self.fs(t);
                    self.usb.reg_write(off, n, v, alias, fs);
                    let u = self.cyc(self.usb.next_fs);
                    self.sched(E_USB, u);
                }
                self.usb_irq();
            }
            0x502..=0x504 => {
                let k = ((a >> 20) - 0x502) as usize;
                let raw = if alias == 0 { 0 } else { self.pio[k].peek(off) };
                let n = match alias { 0 => v, 1 => raw ^ v, 2 => raw | v, _ => raw & !v };
                self.pio[k].osr_full_on_restart = self.p.osr_full_on_restart;
                self.pio[k].write(off, n);
                self.poke(E_PIO, t + 1);
                self.poke(E_DMA, t + 1);
                self.pio_irq(k);
                self.update_pins(t);
            }
            0x506 => if off == 4 { self.hstx_push(v, t) } else { self.hstx.wof = false },
            _ => {}
        }
    }

    pub fn hstx_push(&mut self, v: u32, t: u64) {
        let fs = self.fs(t);
        self.hstx.push(v, fs);
        let at = self.cyc(self.hstx.next_fs());
        self.poke(E_HSTX, at.max(t));
    }

    // ---------------------------------------------------------------- IRQ lines

    fn set_line(&mut self, irq: u32, on: bool) {
        for c in 0..2 { self.set_line_core(c, irq, on) }
    }
    fn set_line_core(&mut self, c: usize, irq: u32, on: bool) {
        let b = 1u64 << irq;
        let n = if on { self.irq_lines[c] | b } else { self.irq_lines[c] & !b };
        if n != self.irq_lines[c] {
            self.irq_lines[c] = n;
            self.irq_dirty = true;
        }
    }
    pub fn dma_irq(&mut self) {
        for i in 0..4 {
            let on = self.dma.ints(i) != 0;
            self.set_line(10 + i as u32, on);
        }
    }
    pub fn pio_irq(&mut self, k: usize) {
        for i in 0..2 {
            let on = self.pio[k].ints(i) != 0;
            self.set_line(15 + k as u32 * 2 + i as u32, on);
        }
    }
    fn usb_irq(&mut self) {
        let on = self.usb.ints() != 0;
        self.set_line(14, on);
    }
    fn timer_irq(&mut self) {
        let s = (self.timer_intr | self.apb[ix(TIMER0 + 0x44)]) & self.apb[ix(TIMER0 + 0x40)];
        for i in 0..4 { self.set_line(i, s >> i & 1 != 0) }
    }

    fn arm_timer(&mut self, t: u64) {
        let now = self.us_now(t);
        let mut best = NEVER;
        for i in 0..4 {
            if self.armed >> i & 1 != 0 {
                let d = self.alarms[i].wrapping_sub(now as u32) as u64;
                let d = if d == 0 { 1 << 32 } else { d };
                best = best.min((now + d) * FS_PER_US);
            }
        }
        let b = self.cyc(best);
        self.sched(E_TIMER, b);
    }

    // ---------------------------------------------------------------- GPIO

    fn update_masks(&mut self, t: u64) {
        let (mut sio, mut pio, mut h, mut inp, mut pu) = (0, [0; 3], 0, 0, 0);
        for g in 0..30 {
            let b = 1u32 << g;
            let pad = self.apb[ix(PADS) + 1 + g];
            let iso = pad >> 8 & 1 != 0;
            if !iso {
                match self.apb[ix(IO_BANK0) + g * 2 + 1] & 31 {
                    5 => sio |= b,
                    6 => pio[0] |= b,
                    7 => pio[1] |= b,
                    8 => pio[2] |= b,
                    0 if (12..20).contains(&g) => h |= b,
                    _ => {}
                }
                if pad >> 6 & 1 != 0 { inp |= b }
            }
            if pad >> 3 & 1 != 0 { pu |= b }
        }
        self.mask_sio = sio;
        self.mask_pio = pio;
        self.mask_in = inp;
        self.pull_up = pu;
        if h != self.mask_hstx {
            self.mask_hstx = h;
            let fs = self.fs(t);
            // fast slew + 12 mA on every lane?
            let mut ok = true;
            for g in 12..20 {
                let pad = self.apb[ix(PADS) + 1 + g];
                if pad & 1 == 0 || pad >> 4 & 3 != 3 { ok = false }
            }
            self.hstx.set_connected(h == 0xff000, ok, fs);
        } else if h == 0xff000 {
            let ok = (12..20).all(|g| { let p = self.apb[ix(PADS) + 1 + g]; p & 1 != 0 && p >> 4 & 3 == 3 });
            self.hstx.mon.pads_ok = ok;
        }
        self.update_pins(t);
    }

    pub fn update_pins(&mut self, t: u64) {
        let mut drv = self.sio_oe & self.mask_sio;
        let mut val = self.sio_out & drv;
        for k in 0..3 {
            let d = self.pio[k].oe & self.mask_pio[k];
            drv |= d;
            val |= self.pio[k].out & d;
        }
        let clash = drv & self.ext_mask & (val ^ self.ext_val);
        if clash & !self.contention_pins != 0 {
            self.contention_pins |= clash;
            self.warn(format!("bus contention: GPU and host both drive pins {:#x}", clash));
        }
        let undriven = !(drv | self.ext_mask);
        let v = val | self.ext_val & self.ext_mask & !drv | self.pull_up & undriven;
        if v != self.pins {
            let ch = v ^ self.pins;
            self.pins = v;
            let vis = v & self.mask_in;
            if self.log_out {
                let f = self.fs(t);
                for p in [PIN_MISO, PIN_BUSY, PIN_TE] { if ch >> p & 1 != 0 { self.out_edges.push((f, p, v >> p & 1 != 0)) } }
            }
            self.pin_hist.push_back((t + 2, vis));
            self.poke(E_PIO, t + 2);
            if ch >> PIN_BUSY & 1 != 0 && v >> PIN_BUSY & 1 != 0 { let f = self.fs(t); self.busy_rises.push(f); if self.busy_rises.len() > 4096 { self.busy_rises.drain(..2048); } }
            if ch >> PIN_TE & 1 != 0 { let f = self.fs(t); self.te_log.push((f, v >> PIN_TE & 1 != 0)) }
            // edge interrupts
            let up = ch & v & self.mask_in;
            let dn = ch & !v & self.mask_in;
            if up | dn != 0 {
                for g in 0..30u32 {
                    if (up | dn) >> g & 1 != 0 {
                        let b = if up >> g & 1 != 0 { 8 } else { 4 };
                        self.gpio_edges[(g / 8) as usize] |= b << (g % 8 * 4);
                    }
                }
            }
            self.gpio_irq();
        }
    }

    fn gpio_intr(&self, i: usize) -> u32 {
        let mut v = self.gpio_edges[i];
        for g in 0..8 {
            let p = i * 8 + g;
            if p < 30 { v |= if (self.pins & self.mask_in) >> p & 1 != 0 { 2 } else { 1 } << (g * 4) }
        }
        v
    }

    fn gpio_irq(&mut self) {
        for c in 0..2usize {
            let mut on = false;
            for i in 0..4 {
                let inte = self.apb[ix(IO_BANK0 + 0x248 + c as u32 * 0x48) + i];
                if inte != 0 && self.gpio_intr(i) & inte != 0 { on = true }
            }
            self.set_line_core(c, 21, on);
        }
    }

    fn io_read(&self, off: u32) -> u32 {
        let i = (off & 0x1c) as usize;
        match off {
            0x000..=0x17f if off & 4 == 0 => (self.pins >> (off / 8).min(31) & 1) << 17,
            0x230..=0x247 => self.gpio_intr(((off - 0x230) / 4) as usize),
            0x278..=0x28f => { let k = ((off - 0x278) / 4) as usize; self.gpio_intr(k) & self.apb[ix(IO_BANK0 + 0x248) + k] }
            0x2c0..=0x2d7 => { let k = ((off - 0x2c0) / 4) as usize; self.gpio_intr(k) & self.apb[ix(IO_BANK0 + 0x290) + k] }
            _ => { let _ = i; self.apb[ix(IO_BANK0 + off)] }
        }
    }

    fn io_write(&mut self, off: u32, n: u32, v: u32, alias: u32, t: u64) {
        if (0x230..0x248).contains(&off) {
            if alias != 3 { self.gpio_edges[((off - 0x230) / 4) as usize] &= !(v & 0xcccc_cccc) }
        } else {
            self.apb[ix(IO_BANK0 + off)] = n;
            if off < 0x180 { self.update_masks(t) }
        }
        self.gpio_irq();
    }

    /// (drive mA, fast slew) configured for a pad.
    pub fn pad_drive(&self, g: usize) -> (u32, bool) {
        let p = self.apb[ix(PADS) + 1 + g];
        ([2, 4, 8, 12][(p >> 4 & 3) as usize], p & 1 != 0)
    }

    /// Pin values after the two-flop synchroniser.
    #[inline(always)]
    pub fn synced_pins(&mut self, t: u64) -> u32 {
        while let Some(&(c, v)) = self.pin_hist.front() {
            if c > t { break }
            self.pin_sync = v;
            self.pin_hist.pop_front();
        }
        self.pin_sync
    }

    pub fn gpioc(&mut self, op: u8, crm: u32, a: u32, b: Option<u32>, t: u64) {
        let reg = if crm & 4 != 0 { &mut self.sio_oe } else { &mut self.sio_out };
        let hi = crm & 1 != 0;
        if op < 4 {
            if hi { return }
            match op { 0 => *reg = a, 1 => *reg ^= a, 2 => *reg |= a, _ => *reg &= !a }
        } else {
            if a >= 32 { return }
            let m = 1u32 << a;
            let on = b.map_or(true, |x| x & 1 != 0);
            match op {
                4 => if on { *reg |= m } else { *reg &= !m },
                5 => if on { *reg ^= m },
                6 => if on { *reg |= m },
                _ => if on { *reg &= !m },
            }
        }
        self.update_pins(t);
    }

    // ---------------------------------------------------------------- SIO

    fn sio_read(&mut self, core: usize, a: u32, t: u64) -> u32 {
        match a & 0xfff {
            0x000 => core as u32,
            0x004 => { self.sync(t); self.synced_pins(t) }
            0x010 => self.sio_out,
            0x030 => self.sio_oe,
            0x050 => (!self.fifo[core].is_empty()) as u32 | ((self.fifo[core ^ 1].len() < 4) as u32) << 1 | self.fifo_err[core],
            0x058 => {
                let v = self.fifo[core].pop_front();
                if v.is_none() { self.fifo_err[core] |= 8 }
                self.fifo_irq();
                v.unwrap_or(0)
            }
            0x188 => self.doorbell[core],
            0x180 => self.doorbell[core ^ 1],
            0x1b0 => self.us_now(t) as u32,
            0x1b4 => (self.us_now(t) >> 32) as u32,
            0x100..=0x17f => 1,
            _ => 0,
        }
    }

    fn fifo_irq(&mut self) {
        for c in 0..2 {
            let on = !self.fifo[c].is_empty() || self.fifo_err[c] != 0;
            self.set_line_core(c, 25, on);
        }
    }

    fn sio_write(&mut self, core: usize, a: u32, v: u32, t: u64) {
        match a & 0xfff {
            0x010 => self.sio_out = v,
            0x018 => self.sio_out |= v,
            0x020 => self.sio_out &= !v,
            0x028 => self.sio_out ^= v,
            0x030 => self.sio_oe = v,
            0x038 => self.sio_oe |= v,
            0x040 => self.sio_oe &= !v,
            0x048 => self.sio_oe ^= v,
            0x050 => { self.fifo_err[core] = 0; self.fifo_irq(); return }
            0x054 => {
                if core == 0 && self.boot1_step < 6 { self.boot1_fifo(v) }
                else if self.fifo[core ^ 1].len() < 4 { self.fifo[core ^ 1].push_back(v) }
                else { self.fifo_err[core] |= 4 }
                self.fifo_irq();
                return;
            }
            0x180 => { self.doorbell[core ^ 1] |= v; let on = self.doorbell[core ^ 1] != 0; self.set_line_core(core ^ 1, 26, on); return }
            0x18c => { self.doorbell[core] &= !v; let on = self.doorbell[core] != 0; self.set_line_core(core, 26, on); return }
            _ => return,
        }
        self.update_pins(t);
    }

    /// Core 1 bootrom launch handshake: 0, 0, 1, vtor, sp, entry (each echoed).
    fn boot1_fifo(&mut self, v: u32) {
        let ok = match self.boot1_step { 0 | 1 => v == 0, 2 => v == 1, _ => true };
        if !ok { self.boot1_step = if v == 0 { 1 } else { 0 } }
        else {
            if self.boot1_step >= 3 { self.boot1_words[self.boot1_step - 3] = v }
            self.boot1_step += 1;
        }
        self.fifo[0].push_back(v);
        self.sev = true;
        if self.boot1_step == 6 {
            let w = self.boot1_words;
            self.core1_start = Some((w[0], w[1], w[2]));
        }
    }

    // ---------------------------------------------------------------- bootrom

    pub fn rom_call(&mut self, cpu: &mut Cpu) {
        let pc = cpu.r[15];
        let ret = cpu.r[14];
        if pc == 0x100 {
            // rom_table_lookup(code, mask)
            let code = cpu.r[0];
            let i = self.rom_fns.iter().position(|c| *c == code).unwrap_or_else(|| { self.rom_fns.push(code); self.rom_fns.len() - 1 });
            cpu.r[0] = 0x200 + i as u32 * 4 + 1;
        } else if pc >= 0x200 && ((pc - 0x200) / 4) < self.rom_fns.len() as u32 {
            let code = self.rom_fns[((pc - 0x200) / 4) as usize];
            match code {
                0x5253 => cpu.r[0] = 0, // 'S','R' bootrom_state_reset
                0x5347 => {
                    // get_sys_info(buf, words, CHIP_INFO)
                    let b = cpu.r[0];
                    for (i, w) in [cpu.r[2], 0, 0x1234_5678, 0x9abc_def0].iter().enumerate() { self.ram_poke32(b + i as u32 * 4, *w) }
                    cpu.r[0] = 4;
                }
                0x4252 => { self.reboot = true; cpu.r[0] = 0 }
                _ => {
                    cpu.fault = Some(format!("core{} called unmodelled bootrom function '{}{}' from {}", cpu.id, (code & 0xff) as u8 as char, (code >> 8) as u8 as char, self.sym(ret)));
                    cpu.t = NEVER;
                    cpu.halted = true;
                    return;
                }
            }
        } else {
            cpu.fault = Some(format!("core{} jumped into ROM at {:08x} from {} (t={:.3} ms)", cpu.id, pc, self.sym(ret), self.ms(cpu.t)));
            cpu.t = NEVER;
            cpu.halted = true;
            return;
        }
        cpu.r[15] = ret & !1;
        cpu.t += 60;
    }

    // ---------------------------------------------------------------- events

    pub fn push_host(&mut self, fs: u64, e: HostEv) {
        self.host_q.push_back((fs, e));
        let f = self.host_q.front().unwrap().0;
        let c = self.cyc(f);
        self.sched(E_HOST, c);
    }

    pub fn process(&mut self, t: u64) {
        self.now = t;
        if self.ev[E_HOST] <= t {
            while let Some(&(fs, e)) = self.host_q.front() {
                if self.cyc(fs) > t { break }
                self.host_q.pop_front();
                match e {
                    HostEv::Pin(p, v) => {
                        if v { self.ext_val |= 1 << p } else { self.ext_val &= !(1 << p) }
                        self.update_pins(t);
                    }
                    HostEv::SampleMiso => {
                        self.miso_bits.push(self.pins >> PIN_MISO & 1 != 0);
                        let drv = (self.sio_oe & self.mask_sio | self.pio[1].oe & self.mask_pio[1]) >> PIN_MISO & 1 != 0;
                        self.miso_driven.push(drv);
                    }
                }
            }
            let c = self.host_q.front().map_or(NEVER, |e| self.cyc(e.0));
            self.sched(E_HOST, c);
        }
        if self.ev[E_PIO] <= t {
            self.sched(E_PIO, NEVER);
            let pins = self.synced_pins(t);
            let mut again = false;
            let mut moved = false;
            for k in 0..3 {
                if self.pio[k].idle() { continue }
                let (a, irq, out, fifo) = self.pio[k].step(pins);
                again |= a;
                moved |= fifo;
                if irq { self.pio_irq(k) }
                if out { self.update_pins(t) }
            }
            if moved { self.poke(E_DMA, t + 1) }
            if again { self.poke(E_PIO, t + 1) }
            if let Some(&(c, _)) = self.pin_hist.front() { self.poke(E_PIO, c) }
        }
        if self.ev[E_HSTX] <= t {
            let fs = self.fs(t);
            let pops = self.hstx.run(fs);
            let at = self.cyc(self.hstx.next_fs());
            self.sched(E_HSTX, at);
            if pops {
                self.hstx.pop_seen(t + self.p.dreq_latency);
                self.poke(E_DMA, t + self.p.dreq_latency);
            }
        }
        if self.ev[E_DMA] <= t {
            let nx = crate::dma::step(self, t);
            self.sched(E_DMA, nx);
        }
        if self.ev[E_TIMER] <= t {
            let now = self.us_now(t) as u32;
            for i in 0..4 {
                if self.armed >> i & 1 != 0 && now.wrapping_sub(self.alarms[i]) < 0x8000_0000 {
                    self.armed &= !(1 << i);
                    self.timer_intr |= 1 << i;
                }
            }
            self.timer_irq();
            self.arm_timer(t);
        }
        if self.ev[E_USB] <= t {
            let fs = self.fs(t);
            self.usb.run(fs);
            let u = self.cyc(self.usb.next_fs);
            self.sched(E_USB, u);
            self.usb_irq();
        }
        if self.ev[E_MISC] <= t {
            self.sched(E_MISC, NEVER);
            if self.fs(t) >= self.watchdog_at { self.reboot = true; self.warn("watchdog reboot".into()) }
        }
    }
}
