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
use std::collections::{BTreeMap, HashSet, VecDeque};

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

// Bus masters: load/store and instruction ports of both cores, DMA read, write.
pub const M_D0: usize = 0;
pub const M_I0: usize = 2;
pub const M_DMA_R: usize = 4;
pub const M_DMA_W: usize = 5;
// Bus ports: 10 SRAM banks, 2 halves of the flash cache, and one each for all
// fast peripherals (PIO, USB, DMA registers, HSTX FIFO) and all slow ones.
pub const P_XIP: usize = 10;
pub const P_FAST: usize = 12;
pub const P_APB: usize = 13;
const NPORT: usize = 14;
const NSLOT: usize = 64;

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
    /// HSTX FIFO pop until the DMA knows, clk_sys cycles. The FIFO crosses from
    /// clk_hstx to clk_sys.
    pub dreq_latency: u64,
    /// The same for the PIO FIFOs, which run on clk_sys.
    pub pio_dreq: u64,
    /// Extra cycles between a DMA channel being triggered and its first access.
    pub chain_latency: u64,
    /// RP2350-E9 (stepping A2): a floating input that was HIGH stays HIGH.
    pub erratum_e9: bool,
    /// Use this BUS_PRIORITY value whatever the firmware writes.
    pub bus_priority: Option<u32>,
    /// Seed of the flash cache's random replacement.
    pub cache_seed: u64,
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
            dreq_latency: 4,
            pio_dreq: 2,
            chain_latency: 0,
            erratum_e9: true,
            bus_priority: None,
            cache_seed: 1,
            wire_delay: 6_000_000, // 6 ns
            osr_full_on_restart: false,
            boot_clkdiv: 3,
        }
    }
}

pub struct Xip {
    tags: Vec<[u32; 2]>,
    rng: u64,
    /// Each half of the cache (odd / even lines) is one bus port. A miss holds
    /// it until the line has arrived, for hits by others too.
    busy: [u64; 2],
    qmi_free: u64,
    /// Divider in use: a new one takes effect with the next flash transfer.
    div: u64,
    next_seq: u32,
    selected_until: u64,
    chain: bool,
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
    /// Rising edges the cores have not looked at yet.
    pub irq_edges: [u64; 2],
    pub irq_dirty: bool,
    /// Global exclusive monitor: 16-byte granule and size reserved by each core.
    excl: [Option<(u32, u8)>; 2],
    /// Local monitors, cleared by exceptions and CLREX.
    pub excl_local: [bool; 2],
    /// The last CPU access failed on the bus.
    pub bus_err: bool,
    unmodelled: HashSet<u32>,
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
    /// Who uses each port in each cycle, for a window of cycles.
    slots: Vec<(u64, u8)>,
    /// Bus priority per master: for memories, and for the peripheral ports.
    prio: [[bool; 6]; 2],
    /// Cycles cores have to add for accesses displaced after the fact.
    pub owed: [u32; 2],
    apb_free: u64,
    pub contention: [u64; 2],
    pub dma: Dma,
    pub hstx: Hstx,
    pub pio: [Pio; 3],
    pub usb: Usb,
    // SIO
    pub sio_out: u32,
    pub sio_oe: u32,
    spinlocks: u32,
    fifo: [VecDeque<u32>; 2], // fifo[i] is read by core i
    fifo_err: [u32; 2],
    doorbell: [u32; 2],
    boot1_step: usize,
    boot1_words: [u32; 3],
    pub core1_start: Option<(u32, u32, u32)>,
    pub core1_reset: bool,
    pub reboot: bool,
    pub reason: u32,
    pub usb_hz: u64,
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
    pin_vis: u32,
    gpio_edges: [u32; 6],
    pub contention_pins: u32,
    pub busy_rises: Vec<u64>,
    pub te_log: Vec<(u64, bool)>,
    /// Edges on pins the GPU drives towards the host (MISO, BUSY, TE), fs.
    pub out_edges: Vec<(u64, u32, bool)>,
    pub log_out: bool,
    /// When MISO started and stopped being driven (with `log_out`).
    pub miso_oe: Vec<(u64, bool)>,
    /// Every change of the pins (fs, levels), for a logic analyser.
    pub trace: Option<Vec<(u64, u32)>>,
    // timer: microseconds counted before `tick_fs`, when its tick started
    tick_us: u64,
    tick_fs: Option<u64>,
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

/// Highest SCK of the flash on the Pico 2 board (W25Q32).
const FLASH_MAX_HZ: u64 = 133_000_000;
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
const BUSCTRL: u32 = 0x4006_8000;
const TICKS: u32 = 0x4010_8000;

impl Soc {
    pub fn new(p: Params) -> Soc {
        let mut s = Soc {
            flash: vec![0xff; 0x20_0000],
            ram: vec![0; RAM_SIZE],
            ops_flash: vec![],
            ops_ram: vec![EMPTY; RAM_SIZE / 2],
            code_block: vec![false; RAM_SIZE >> 6],
            apb: vec![0; 48 * 1024],
            irq_lines: [0; 2],
            irq_edges: [0; 2],
            irq_dirty: false,
            excl: [None; 2],
            excl_local: [false; 2],
            bus_err: false,
            unmodelled: HashSet::new(),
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
            xip: Xip { tags: vec![[!0; 2]; 1024], rng: p.cache_seed | 1, busy: [0; 2], qmi_free: 0, div: p.boot_clkdiv as u64, next_seq: !0, selected_until: 0, chain: false, hits: [0; 2], misses: [0; 2], stall: [0; 2] },
            slots: vec![(NEVER, 0); NPORT * NSLOT],
            prio: [[false; 6]; 2],
            owed: [0; 2],
            apb_free: 0,
            contention: [0; 2],
            dma: Dma::new(),
            hstx: Hstx::new(),
            pio: [Pio::new(0), Pio::new(1), Pio::new(2)],
            usb: Usb::new(),
            sio_out: 0,
            sio_oe: 0,
            spinlocks: 0,
            fifo: [VecDeque::new(), VecDeque::new()],
            fifo_err: [0; 2],
            doorbell: [0; 2],
            boot1_step: 0,
            boot1_words: [0; 3],
            core1_start: None,
            core1_reset: false,
            reboot: false,
            reason: 0,
            usb_hz: 0,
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
            pin_vis: 0,
            gpio_edges: [0; 6],
            contention_pins: 0,
            busy_rises: vec![],
            te_log: vec![],
            out_edges: vec![],
            log_out: false,
            miso_oe: vec![],
            trace: None,
            tick_us: 0,
            tick_fs: None,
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
        // prefix 8 bits serial, then all quad: address, 8-bit suffix, 16 dummy bits, data
        s.apb[ix(QMI + 0x10)] = 4 << 16 | 2 << 14 | 1 << 12 | 2 << 8 | 2 << 6 | 2 << 4 | 2 << 2;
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
    /// TIMER0, which only counts while its tick generator runs.
    pub fn us_now(&self, cyc: u64) -> u64 {
        self.tick_us + self.tick_fs.map_or(0, |t| self.fs(cyc).saturating_sub(t) / FS_PER_US)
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
            if pwr & 0x29 != 0 || s.pll_lock_at[i] == NEVER { return 0 }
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
        h /= (match r(self, 0x58) >> 16 & 3 { 0 => 4, d => d }) as u64;
        let uc = r(self, 0x60);
        self.usb_hz = if uc & 0x800 == 0 { 0 } else { (match uc >> 5 & 7 { 0 => pu, 1 => ps, 3 => 12_000_000, _ => 0 }) / (match r(self, 0x64) >> 16 & 15 { 0 => 16, d => d }) as u64 };
        self.usb.clock_ok = self.usb_hz == 48_000_000;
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
            let sck = sys / self.xip.div;
            if sck > FLASH_MAX_HZ { self.warn(format!("flash clocked at {} MHz, above its {} MHz: clk_sys went up before the new QMI divider was in effect", sck / 1_000_000, FLASH_MAX_HZ / 1_000_000)) }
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

    /// Reserve `port` for one access of `who` at cycle `t` or as soon after as
    /// arbitration allows. Returns the wait in cycles.
    ///
    /// Accesses are not always seen in time order (a core runs a whole
    /// instruction at once), so a master with priority may take a slot another
    /// already has; that one moves back and pays later.
    pub fn claim(&mut self, port: usize, who: usize, t: u64) -> u32 {
        let mut c = t;
        loop {
            let s = &mut self.slots[port * NSLOT + (c as usize & (NSLOT - 1))];
            if s.0 != c { *s = (c, who as u8); break }
            let other = s.1 as usize;
            let p = &self.prio[(port >= P_FAST) as usize];
            if p[who] && !p[other] {
                s.1 = who as u8;
                let w = 1 + self.claim(port, other, c + 1);
                if other < 4 { self.owed[other & 1] += w; self.contention[other & 1] += w as u64 } else { self.dma.owed[other - 4] += w as u64 }
                break;
            }
            c += 1;
        }
        let w = (c - t) as u32;
        if who < 4 { self.contention[who & 1] += w as u64 }
        w
    }

    /// Decode BUS_PRIORITY. By erratum RP2350-E27 the peripheral ports have the
    /// signals mixed up.
    fn set_priority(&mut self) {
        let v = self.p.bus_priority.unwrap_or(self.apb[ix(BUSCTRL)]);
        let (c0, c1, dr, dw) = (v & 1 != 0, v >> 4 & 1 != 0, v >> 8 & 1 != 0, v >> 12 & 1 != 0);
        self.prio = [[c0, c1, c0, c1, dr, dw], [c1, dr, false, false, dw, c0]];
    }

    /// Wait states of an access to memory-mapped flash.
    fn xip_wait(&mut self, who: usize, a: u32, bytes: u32, t: u64) -> u32 {
        let core = who & 1;
        let line = (a & 0x3ff_ffff) >> 3;
        let half = (line & 1) as usize;
        let mut s = t.max(self.xip.busy[half]);
        s += self.claim(P_XIP + half, who, s) as u64;
        let cached = a & 0x0c00_0000 == 0;
        let set = (line & 1023) as usize;
        if cached && self.xip.tags[set].contains(&line) {
            self.xip.hits[core] += 1;
            return (s - t) as u32;
        }
        self.xip.misses[core] += 1;
        let done = if cached { self.qmi_read(line * 8, 8, s) } else { self.qmi_read(a & 0x3ff_ffff, bytes, s) };
        self.xip.busy[half] = done + 1;
        if cached {
            // replacement is random, once both ways are in use
            let w = if let Some(w) = self.xip.tags[set].iter().position(|t| *t == !0) { w } else {
                self.xip.rng ^= self.xip.rng << 13;
                self.xip.rng ^= self.xip.rng >> 7;
                self.xip.rng ^= self.xip.rng << 17;
                (self.xip.rng >> 32) as usize & 1
            };
            self.xip.tags[set][w] = line;
        }
        self.xip.stall[core] += done - t;
        (done - t) as u32
    }

    /// Can this core push the others aside on the memory ports?
    pub fn core_first(&self, core: usize) -> bool { self.prio[0][core] }

    /// Repeat instruction fetches, given as address, time from `t` and wait
    /// states, if all of them hit the cache and wait as long again. Otherwise
    /// change nothing.
    #[inline(always)]
    pub fn fetch_again(&mut self, core: usize, f: &[(u32, i32, u32)], t: u64) -> bool {
        let who = M_I0 + core;
        let slot = |a: u32, c: u64| (P_XIP + (a >> 3 & 1) as usize) * NSLOT + (c as usize & (NSLOT - 1));
        for (a, d, w) in f {
            let (line, c) = ((a & 0x3ff_ffff) >> 3, (t as i64 + *d as i64) as u64);
            if self.xip.busy[(line & 1) as usize] > c || !self.xip.tags[(line & 1023) as usize].contains(&line) { return false }
            if (0..*w as u64).any(|i| self.slots[slot(*a, c + i)].0 != c + i) || self.slots[slot(*a, c + *w as u64)].0 == c + *w as u64 { return false }
        }
        for (a, d, w) in f {
            let c = (t as i64 + *d as i64) as u64 + *w as u64;
            self.slots[slot(*a, c)] = (c, who as u8);
            self.contention[core] += *w as u64;
        }
        self.xip.hits[core] += f.len() as u64;
        true
    }

    /// One transfer on the flash bus; returns when its data is available.
    fn qmi_read(&mut self, addr: u32, bytes: u32, t: u64) -> u64 {
        let tm = self.apb[ix(QMI + 0x0c)];
        let f = self.apb[ix(QMI + 0x10)];
        self.xip.div = match tm & 0xff { 0 => 256, d => d } as u64;
        let div = self.xip.div;
        let width = |sh: u32| 1u64 << (f >> sh & 3).min(2);
        let data = bytes as u64 * 8 / width(8);
        let page = match tm >> 28 & 3 { 0 => 0, 1 => 256, 2 => 1024, _ => 4096 };
        let cooldown = (tm >> 30 & 3) as u64 * 64;
        let half = (div + 1) / 2;
        // `qmi_free` is the last falling clock edge of the transfer before, and
        // `selected_until` when its chip select goes high unless more follows.
        let mut s = t.max(self.xip.qmi_free);
        if s <= self.xip.selected_until && addr == self.xip.next_seq && self.xip.chain {
            s += data * div;
        } else {
            let high = if self.xip.chain { self.xip.selected_until.min(s + 1) } else { self.xip.selected_until };
            let head = (f >> 12 & 1) as u64 * 8 / width(0) + 24 / width(2) + (f >> 14 & 3) as u64 * 4 / width(4) + (f >> 16 & 7) as u64 * 4 / width(6);
            s = s.max(high + half + (tm >> 12 & 31) as u64) + (head + data) * div;
        }
        self.xip.qmi_free = s;
        self.xip.next_seq = addr + bytes;
        self.xip.chain = cooldown != 0 && (page == 0 || (addr + bytes) % page != 0);
        self.xip.selected_until = s + half + if self.xip.chain { cooldown } else { 0 };
        // Data is captured on the rising edge of the last clock (datasheet
        // 12.14.3), RXDELAY half cycles later. Then the way back through the
        // cache to the bus, which is an estimate.
        s - div / 2 + (tm >> 8 & 7) as u64 / 2 + 4 + self.p.flash_extra as u64
    }

    pub fn flush_xip(&mut self) {
        for t in self.xip.tags.iter_mut() { *t = [!0; 2] }
    }

    /// Wait states of an instruction fetch.
    #[inline(always)]
    pub fn fetch_wait(&mut self, core: usize, a: u32, t: u64) -> u32 {
        match a >> 28 {
            2 => self.claim(Self::bank(a), M_I0 + core, t),
            1 => self.xip_wait(M_I0 + core, a, 4, t),
            _ => 0,
        }
    }

    pub fn executable(&self, pc: u32) -> bool {
        match pc >> 28 {
            1 => ((pc & 0x3ff_ffff) as usize) < self.flash.len(),
            2 => ((pc - 0x2000_0000) as usize) < RAM_SIZE,
            _ => false,
        }
    }

    pub fn load_exclusive(&mut self, core: usize, a: u32, sz: u8) {
        self.excl_local[core] = true;
        self.excl[core] = if a >> 28 == 2 { Some((a & !15, sz)) } else { None };
    }

    /// (did it succeed, does the store happen)
    pub fn store_exclusive(&mut self, core: usize, a: u32, sz: u8) -> (bool, bool) {
        let local = std::mem::take(&mut self.excl_local[core]);
        if !local { return (false, false) }
        let g = self.excl[core].take();
        // Outside SRAM an exclusive store always reports failure but is done.
        if a >> 28 != 2 { return (false, true) }
        let ok = g == Some((a & !15, sz));
        (ok, ok)
    }

    /// Another master wrote here: reservations of the cores on it are lost.
    #[inline(always)]
    fn break_reservation(&mut self, core: usize, a: u32) {
        if let Some((g, _)) = self.excl[core] { if g == a & !15 { self.excl[core] = None } }
    }

    /// Say once per register that the simulator has no model behind it.
    pub fn unmodelled(&mut self, a: u32, how: &str) {
        if self.unmodelled.insert(a) { self.warn(format!("register {:#010x} {}, but it is not modelled", a, how)) }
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
            self.ops_flash.get(((pc & 0x3ff_ffff) >> 1) as usize).unwrap_or(&EMPTY)
        } else {
            let o = (pc.wrapping_sub(0x2000_0000) >> 1) as usize;
            if o < self.ops_ram.len() { &self.ops_ram[o] } else { &EMPTY }
        }
    }

    /// Make room for decoded instructions of an image of `bytes` in flash.
    pub fn image_size(&mut self, bytes: usize) { self.ops_flash = vec![EMPTY; bytes / 2 + 2] }

    pub fn put_op(&mut self, pc: u32, o: Op) {
        if pc >> 28 == 1 {
            if let Some(x) = self.ops_flash.get_mut(((pc & 0x3ff_ffff) >> 1) as usize) { *x = o }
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
            if o < RAM_SIZE {
            let w = self.claim(Self::bank(a), core, t);
            if o + 4 <= RAM_SIZE {
                let v = u32::from_le_bytes(self.ram[o..o + 4].try_into().unwrap());
                return (match sz { SZ_W => v, SZ_B => v & 0xff, SZ_H => v & 0xffff, SZ_SB => v as i8 as i32 as u32, _ => v as i16 as i32 as u32 }, w);
            }
            let mut b = [0u8; 4];
            for k in 0..RAM_SIZE - o { b[k] = self.ram[o + k] }
            return (Self::ext(u32::from_le_bytes(b), 0, sz), w);
            }
            self.bus_err = true;
            return (0, 0);
        }
        self.read_slow(core, a, sz, t)
    }

    /// Wait for the shared port of the fast peripherals, or for the bridge to
    /// the slow ones, which is busy for the whole access.
    fn io_wait(&mut self, who: usize, a: u32, write: bool, t: u64) -> u32 {
        if a >> 28 == 5 { return self.claim(P_FAST, who, t) }
        let mut s = t.max(self.apb_free);
        s += self.claim(P_APB, who, s) as u64;
        let mut n = if write { 3 } else { 2 };
        // These sit behind a clock domain crossing.
        match a & !0x7fff {
            HSTX_CTRL => if self.hstx_hz == 0 {
                self.bus_err = true;
                self.warn(format!("access to HSTX_CTRL {:#x} while clk_hstx is stopped: the bus hangs for 65535 cycles and faults", a));
            } else { n += 3 + (4 * self.sys_hz / self.hstx_hz) as u32 },
            0x400a_0000 | 0x4010_0000 | 0x4012_0000 | 0x4013_0000 => n += 8,
            _ => {}
        }
        self.apb_free = s + n as u64 + 1;
        (s - t) as u32 + n
    }

    fn read_slow(&mut self, core: usize, a: u32, sz: u8, t: u64) -> (u32, u32) {
        match a >> 28 {
            0 if a < 0x8000 => (if a == 0x16 { 0x101 } else { 0 }, 0),
            1 => {
                let w = self.xip_wait(core, a, 1 << (sz % 3), t);
                (Self::ext(self.flash32(a), 0, sz), w)
            }
            4 => {
                let w = self.io_wait(core, a, false, t);
                self.sync(t + w as u64);
                (Self::ext(self.apb_read(a & !0x4003, t), a, sz), w)
            }
            5 => {
                let w = self.io_wait(core, a, false, t);
                self.sync(t + w as u64);
                (Self::ext(self.ahb_read(a & !0x4003, t), a, sz), w)
            }
            0xd => (Self::ext(self.sio_read(core, a & !3, t), a, sz), 0),
            _ => { self.bus_err = true; (0, 0) }
        }
    }

    fn flash32(&self, a: u32) -> u32 {
        let o = (a & 0x3ff_ffff) as usize;
        let mut b = [0u8; 4];
        for i in 0..4 { b[i] = *self.flash.get(o + i).unwrap_or(&0xff) }
        u32::from_le_bytes(b)
    }

    #[inline(always)]
    pub fn write(&mut self, core: usize, a: u32, sz: u8, v: u32, t: u64) -> u32 {
        if a >> 28 == 2 {
            let o = (a - 0x2000_0000) as usize;
            if o + 4 <= RAM_SIZE || o < RAM_SIZE && sz != SZ_W {
                let w = self.claim(Self::bank(a), core, t);
                self.ram_store(o, sz, v);
                self.break_reservation(core ^ 1, a);
                return w;
            }
            self.bus_err = true;
            return 0;
        }
        self.write_slow(core, a, sz, v, t)
    }

    /// IO registers ignore the access width: narrow data is repeated over the
    /// word, or zero-extended in place when address bit 14 is set.
    fn io_lanes(a: u32, sz: u8, v: u32) -> u32 {
        let pad = a >> 14 & 1 != 0 && a >> 28 != 0xd;
        match sz {
            SZ_B if pad => (v & 0xff) << ((a & 3) * 8),
            SZ_H if pad => (v & 0xffff) << ((a & 2) * 8),
            SZ_B => (v & 0xff) * 0x0101_0101,
            SZ_H => (v & 0xffff) * 0x1_0001,
            _ => v,
        }
    }

    fn write_slow(&mut self, core: usize, a: u32, sz: u8, v: u32, t: u64) -> u32 {
        let v = Self::io_lanes(a, sz, v);
        match a >> 28 {
            4 => { let w = self.io_wait(core, a, true, t); self.sync(t + w as u64); if !self.bus_err { self.apb_write(a & !0x4003, v, t + w as u64) } w }
            5 => { let w = self.io_wait(core, a, true, t); self.sync(t + w as u64); self.ahb_write(a & !0x4000, sz, v, t + w as u64); w }
            0xd => { self.sio_write(core, a & !3, v, t); 0 }
            1 => {
                if a >> 26 == 6 { self.xip_maintain(a); return 1 }
                self.warn(format!("core{} write to flash {:08x}", core, a));
                self.bus_err = true;
                0
            }
            0 if a < 0x8000 => 0, // ROM ignores writes (TinyUSB pokes a NULL EP0 control pointer)
            _ => { self.bus_err = true; 0 }
        }
    }

    /// Cache maintenance: the low address bits select the operation.
    fn xip_maintain(&mut self, a: u32) {
        let line = (a & 0x3ff_ffff) >> 3;
        let set = (line & 1023) as usize;
        match a & 7 {
            0 => self.xip.tags[set][(a >> 13 & 1) as usize] = !0,
            2 => for t in self.xip.tags[set].iter_mut() { if *t == line { *t = !0 } },
            1 | 3 => {} // clean: this flash is never written through the cache
            _ => self.warn(format!("cache maintenance operation {} is not modelled", a & 7)),
        }
    }

    /// DMA read. The caller has already arbitrated for the port.
    pub fn dma_read(&mut self, a: u32, sz: u8, t: u64) -> u32 {
        match a >> 28 {
            2 if ((a - 0x2000_0000) as usize) + 4 <= RAM_SIZE + 3 && ((a - 0x2000_0000) as usize) < RAM_SIZE => {
                let o = (a - 0x2000_0000) as usize & !((1 << sz) - 1);
                let mut b = [0u8; 4];
                b[..1 << sz].copy_from_slice(&self.ram[o..o + (1 << sz)]);
                u32::from_le_bytes(b)
            }
            1 => Self::ext(self.flash32(a), 0, sz),
            4 => Self::ext(self.apb_read(a & !0x4003, t), a, sz),
            5 => Self::ext(self.ahb_read(a & !0x4003, t), a, sz),
            _ => { self.warn(format!("DMA read of unmapped {:08x}", a)); 0 }
        }
    }

    pub fn dma_write(&mut self, a: u32, sz: u8, v: u32, t: u64) {
        match a >> 28 {
            2 if ((a - 0x2000_0000) as usize) + (1 << sz) <= RAM_SIZE => {
                self.ram_store((a - 0x2000_0000) as usize & !((1 << sz) - 1), sz, v);
                self.break_reservation(0, a);
                self.break_reservation(1, a);
            }
            4 => self.apb_write(a & !0x4003, Self::io_lanes(a, sz, v), t),
            5 => self.ahb_write(a & !0x4000, sz, Self::io_lanes(a, sz, v), t),
            _ => self.warn(format!("DMA write to unmapped {:08x}", a)),
        }
    }

    /// Arbitrate for a DMA access at cycle `t` and return its wait states.
    pub fn dma_wait(&mut self, who: usize, a: u32, sz: u8, t: u64) -> u32 {
        match a >> 28 {
            2 => self.claim(Self::bank(a), who, t),
            1 => self.xip_wait(who, a, 1 << sz, t),
            4 | 5 => self.io_wait(who, a, who == M_DMA_W, t),
            _ => 0,
        }
    }

    pub fn divided_by_zero(&mut self, pc: u32) {
        if self.unmodelled.insert(pc) { self.warn(format!("division by zero in {}", self.sym(pc))) }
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

    fn apb_read(&mut self, a: u32, t: u64) -> u32 { self.apb_value(a, t) }
    fn apb_peek(&self, a: u32) -> u32 { self.apb_value(a, self.now) }
    fn apb_value(&self, a: u32, t: u64) -> u32 {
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
            TICKS => { let v = self.apb[ix(a & !0x3000)]; if off % 12 == 0 { v & 1 | (v & 1) << 1 } else { v } }
            0x400e_0000 if off >= 0x808 => 1, // BOOTLOCKs: claim always succeeds
            WATCHDOG => match off {
                8 => self.reason,
                _ => self.apb[ix(a & !0x3000)],
            },
            0x4000_0000 if off == 0 => 0x2000_4927,
            BUSCTRL if off == 4 => 1,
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
                if newly >> 28 & 1 != 0 { self.usb.reset(); self.usb_irq() }
                for k in 0..3 { if newly >> (11 + k) & 1 != 0 { self.pio[k] = Pio::new(k); self.pio_irq(k) } }
                if newly >> 2 & 1 != 0 { self.dma = Dma::new(); self.dma_irq() }
                self.update_pins(t);
                return;
            }
            0x4001_8000 if off == 4 => {
                self.apb[i] = n;
                if n >> 24 & 1 != 0 { self.core1_reset = true; self.boot1_step = 0; }
                else if raw >> 24 & 1 != 0 {
                    // Released: the bootrom empties core 1's mailbox and says so.
                    self.fifo[1].clear();
                    self.fifo[0].push_back(0);
                    self.sev = true;
                    self.fifo_irq();
                }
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
                    let fb = self.apb[ix(base + 8)] & 0xfff;
                    if fb == 0 {
                        // feedback divider not programmed yet
                    } else if !(16..=320).contains(&fb) {
                        self.warn(format!("PLL{} feedback divider {} outside 16-320", k, fb));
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
            BUSCTRL if off == 0 => { self.apb[i] = n; self.set_priority(); return }
            TICKS => {
                self.apb[i] = n;
                if off == 0x18 {
                    let us = self.us_now(t);
                    if n & 1 != 0 && self.tick_fs.is_none() {
                        self.tick_fs = Some(self.fs(t));
                        if self.apb[ix(TICKS + 0x1c)] != 12 { self.warn(format!("TIMER0 tick is {} cycles of a 12 MHz clock, not 1 us", self.apb[ix(TICKS + 0x1c)])) }
                    } else if n & 1 == 0 { self.tick_us = us; self.tick_fs = None }
                    self.arm_timer(t);
                }
                return;
            }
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
                for n in std::mem::take(&mut self.hstx.notes) { self.warn(n.into()) }
                let at = self.cyc(self.hstx.next_fs());
                self.sched(E_HSTX, at);
                self.poke(E_DMA, t + 1);
                return;
            }
            WATCHDOG => {
                match off {
                    0 => {
                        self.apb[i] = n & 0x7fff_ffff;
                        if n >> 31 != 0 { self.reboot = true; self.reason = 2 }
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
            // Peripherals nothing stands behind: they only store what is written.
            0x4007_0000..=0x400a_ffff | 0x400b_8000 | 0x400f_8000 | 0x4012_0000 => self.unmodelled(a, "written"),
            _ => {}
        }
        self.apb[i] = n;
    }

    // ---------------------------------------------------------------- AHB

    fn ahb_read(&mut self, a: u32, t: u64) -> u32 {
        match a >> 20 {
            0x500 => self.dma.read(a & 0xfff),
            0x501 => if a & 0x10000 == 0 { self.usb.dpram32(a & 0xfff) } else {
                let v = self.usb.reg_read(a & 0xfff);
                self.usb_irq(); // reading SOF_RD clears the interrupt
                v
            },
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
                self.pio[k].dreq_lat = self.p.pio_dreq;
                self.pio[k].write(off, n);
                self.poke(E_PIO, t + 1);
                self.poke(E_DMA, t + 1);
                self.pio_irq(k);
                self.update_pins(t);
            }
            0x506 => if off == 4 { self.hstx_push(v, t) } else if v >> 10 & 1 != 0 { self.hstx.wof = false },
            _ => {}
        }
    }

    pub fn hstx_push(&mut self, v: u32, t: u64) {
        let fs = self.fs(t);
        self.hstx.push(v, fs);
        if !self.hstx.notes.is_empty() { for n in std::mem::take(&mut self.hstx.notes) { self.warn(n.into()) } }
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
            self.irq_edges[c] |= n & !self.irq_lines[c];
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
        let Some(start) = self.tick_fs else { return self.sched(E_TIMER, NEVER) };
        for i in 0..4 {
            if self.armed >> i & 1 != 0 {
                let d = self.alarms[i].wrapping_sub(now as u32) as u64;
                let d = if d == 0 { 1 << 32 } else { d };
                best = best.min(start + (now + d - self.tick_us) * FS_PER_US);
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
            // OD (bit 7) switches the driver off whatever the function says
            let od = pad >> 7 & 1 != 0;
            if !iso {
                match if od { 31 } else { self.apb[ix(IO_BANK0) + g * 2 + 1] & 31 } {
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
        if self.log_out {
            let on = drv >> PIN_MISO & 1 != 0;
            if self.miso_oe.last().map_or(false, |x| x.1) != on { let f = self.fs(t); self.miso_oe.push((f, on)) }
        }
        // A floating input keeps its level if it was HIGH (RP2350-E9), and is
        // taken as LOW otherwise.
        let float = if self.p.erratum_e9 { self.pins & self.mask_in } else { 0 };
        let v = val | self.ext_val & self.ext_mask & !drv | (self.pull_up | float) & undriven;
        if v & self.mask_in != self.pin_vis {
            self.pin_vis = v & self.mask_in;
            self.pin_hist.push_back((t + 2, self.pin_vis));
            self.poke(E_PIO, t + 2);
        }
        if v != self.pins {
            let ch = v ^ self.pins;
            self.pins = v;
            if self.trace.is_some() { let f = self.fs(t); self.trace.as_mut().unwrap().push((f, v)) }
            if self.log_out {
                let f = self.fs(t);
                for p in [PIN_MISO, PIN_BUSY, PIN_TE] { if ch >> p & 1 != 0 { self.out_edges.push((f, p, v >> p & 1 != 0)) } }
            }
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

    /// Registers of the blocks this firmware uses, read without side effects.
    pub fn peek_registers(&self) -> Vec<(u32, u32)> {
        let mut v = vec![];
        for (base, n) in [(CLOCKS, 0x68), (RESETS, 0x0c), (IO_BANK0, 0x100), (PADS, 0x84), (PLL_SYS, 0x10), (PLL_USB, 0x10), (TIMER0, 0x4c), (HSTX_CTRL, 0x2c), (QMI, 0x20), (WATCHDOG, 0x2c)] {
            v.extend((0..n).step_by(4).map(|o| (base + o, self.apb_peek(base + o))));
        }
        v.extend((0..0x440).step_by(4).map(|o| (0x5000_0000 + o, self.dma.peek(o))));
        for k in 0..3 { v.extend((0..0x188).step_by(4).filter(|o| !(0x10..0x30).contains(o)).map(|o| (0x5020_0000 + k * 0x10_0000 + o, self.pio[k as usize].peek(o)))) }
        v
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
        if op >= 8 {
            // Rt is written to the whole register selected by Rt2; 0 is this bank
            if b != Some(0) { return }
            match op { 8 => *reg = a, 9 => *reg ^= a, 10 => *reg |= a, _ => *reg &= !a }
        } else if op < 4 {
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
            0x188 | 0x18c => self.doorbell[core],
            0x180 | 0x184 => self.doorbell[core ^ 1],
            0x1b0 => self.us_now(t) as u32,
            0x1b4 => (self.us_now(t) >> 32) as u32,
            0x05c => self.spinlocks,
            o @ 0x100..=0x17f => {
                let b = 1 << ((o - 0x100) / 4);
                let free = self.spinlocks & b == 0;
                self.spinlocks |= b;
                if free { b } else { 0 }
            }
            0x008 | 0x00c | 0x014..=0x02c | 0x034..=0x04c => 0,
            _ => { self.unmodelled(a, "read"); 0 }
        }
    }

    fn fifo_irq(&mut self) {
        for c in 0..2 {
            let on = !self.fifo[c].is_empty() || self.fifo_err[c] != 0;
            self.set_line_core(c, 25, on);
        }
    }

    fn sio_write(&mut self, core: usize, a: u32, v: u32, t: u64) {
        // RP2350-E2: writes at 0x180-0x1fc also release the spinlock 0x80 below
        if (0x100..0x200).contains(&(a & 0xfff)) { self.spinlocks &= !(1 << ((a & 0x7f) / 4)) }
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
            0x184 => { self.doorbell[core ^ 1] &= !v; let on = self.doorbell[core ^ 1] != 0; self.set_line_core(core ^ 1, 26, on); return }
            0x188 => { self.doorbell[core] |= v; let on = self.doorbell[core] != 0; self.set_line_core(core, 26, on); return }
            0x18c => { self.doorbell[core] &= !v; let on = self.doorbell[core] != 0; self.set_line_core(core, 26, on); return }
            0x100..=0x17f | 0x014 | 0x01c | 0x024 | 0x02c | 0x034 | 0x03c | 0x044 | 0x04c => return,
            _ => { self.unmodelled(a, "written"); return }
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
        // keep time order; a MISO sample may be due before edges already queued
        let i = self.host_q.iter().rposition(|x| x.0 <= fs).map_or(0, |i| i + 1);
        self.host_q.insert(i, (fs, e));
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
            let mut again = u32::MAX;
            let mut moved = false;
            for k in 0..3 {
                if self.pio[k].idle() { continue }
                let (a, irq, out, fifo) = self.pio[k].step(pins, t);
                if !self.pio[k].notes.is_empty() { for n in std::mem::take(&mut self.pio[k].notes) { self.warn(n.into()) } }
                if a != 0 { again = again.min(a) }
                moved |= fifo;
                if irq { self.pio_irq(k) }
                if out { self.update_pins(t) }
            }
            if moved { self.poke(E_DMA, t + self.p.pio_dreq) }
            if again != u32::MAX { self.poke(E_PIO, t + again as u64) }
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
            self.sched(E_DMA, NEVER);
            let nx = crate::dma::step(self, t);
            self.poke(E_DMA, nx);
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
            if self.fs(t) >= self.watchdog_at { self.reboot = true; self.reason = 1; self.warn("watchdog reboot".into()) }
        }
    }
}
