//! Ties two cores and the SoC together and advances simulated time.

use crate::cpu::{Cpu, Timing, NEVER};
use crate::soc::{Params, Soc, FS_PER_MS};
use std::collections::BTreeMap;

pub struct Sim {
    pub cpu: [Cpu; 2],
    pub soc: Soc,
    pub now_fs: u64,
    pub reboots: u32,
}

pub struct Elf {
    pub segs: Vec<(u32, Vec<u8>)>, // physical (load) address, data
    pub syms: BTreeMap<u32, String>,
    pub by_name: std::collections::HashMap<String, u32>,
    /// Variables: address, size, name.
    pub objs: Vec<(u32, u32, String)>,
}

pub fn load_elf(path: &str) -> Elf {
    let d = std::fs::read(path).unwrap_or_else(|e| panic!("cannot read {}: {}", path, e));
    let u32_ = |o: usize| u32::from_le_bytes(d[o..o + 4].try_into().unwrap());
    let u16_ = |o: usize| u16::from_le_bytes(d[o..o + 2].try_into().unwrap()) as usize;
    assert_eq!(&d[0..4], b"\x7fELF");
    let (phoff, shoff) = (u32_(28) as usize, u32_(32) as usize);
    let mut segs = vec![];
    for i in 0..u16_(44) {
        let p = phoff + i * 32;
        if u32_(p) == 1 && u32_(p + 16) > 0 {
            let (off, pa, n) = (u32_(p + 4) as usize, u32_(p + 12), u32_(p + 16) as usize);
            segs.push((pa, d[off..off + n].to_vec()));
        }
    }
    let mut syms = BTreeMap::new();
    let mut by_name = std::collections::HashMap::new();
    let mut objs = vec![];
    for i in 0..u16_(48) {
        let s = shoff + i * 40;
        if u32_(s + 4) == 2 {
            let (off, size, link) = (u32_(s + 16) as usize, u32_(s + 20) as usize, u32_(s + 24) as usize);
            let str_off = u32_(shoff + link * 40 + 16) as usize;
            for k in 0..size / 16 {
                let e = off + k * 16;
                let ty = d[e + 12] & 15;
                let n0 = str_off + u32_(e) as usize;
                let n1 = d[n0..].iter().position(|c| *c == 0).unwrap() + n0;
                let name = String::from_utf8_lossy(&d[n0..n1]).to_string();
                if name.is_empty() || name.starts_with('$') { continue }
                let v = u32_(e + 4);
                if ty == 2 { syms.insert(v, name.clone()); }
                if ty == 1 && u32_(e + 8) > 0 { objs.push((v, u32_(e + 8), name.clone())) }
                by_name.insert(name, v);
            }
        }
    }
    objs.sort();
    Elf { segs, syms, by_name, objs }
}

/// WATCHDOG_SCRATCH0 in the register store.
const WD_SCRATCH: usize = ((0x400d_8000 - 0x4000_0000) >> 15) * 1024 + 3;

impl Sim {
    pub fn new(elf: &Elf, p: Params, tm: Timing) -> Sim {
        let mut soc = Soc::new(p);
        let mut used = 0;
        for (a, d) in &elf.segs {
            if a >> 28 == 1 {
                let o = (a & 0xff_ffff) as usize;
                soc.flash[o..o + d.len()].copy_from_slice(d);
                used = used.max(o + d.len());
            }
        }
        soc.image_size(used);
        soc.syms = elf.syms.clone();
        soc.sym_addr = elf.by_name.clone();
        let mut s = Sim { cpu: [Cpu::new(0), Cpu::new(1)], soc, now_fs: 0, reboots: 0 };
        s.cpu[0].tm = tm;
        s.cpu[1].tm = tm;
        s.boot(0);
        s
    }

    fn boot(&mut self, t: u64) {
        let w = |s: &Soc, o: usize| u32::from_le_bytes(s.flash[o..o + 4].try_into().unwrap());
        let (sp, pc) = (w(&self.soc, 0), w(&self.soc, 4));
        self.cpu[0].start(0x1000_0000, sp, pc, t);
        let (id, tm) = (1, self.cpu[1].tm);
        self.cpu[1] = Cpu::new(id);
        self.cpu[1].tm = tm;
    }

    fn reboot(&mut self) {
        self.reboots += 1;
        let t = self.soc.now;
        let fs = self.soc.fs(t);
        let old = std::mem::replace(&mut self.soc, Soc::new(Params::default()));
        let mut n = Soc::new(old.p.clone());
        n.rebase(t, fs);
        // A watchdog reset keeps SRAM and the scratch registers.
        n.ram = old.ram;
        n.reason = old.reason;
        n.apb[WD_SCRATCH..WD_SCRATCH + 8].copy_from_slice(&old.apb[WD_SCRATCH..WD_SCRATCH + 8]);
        let image = old.flash.iter().rposition(|b| *b != 0xff).map_or(0, |i| i + 1);
        n.flash = old.flash;
        n.image_size(image);
        n.syms = old.syms;
        n.sym_addr = old.sym_addr;
        n.ext_mask = old.ext_mask;
        n.ext_val = old.ext_val;
        n.te_log = old.te_log;
        n.busy_rises = old.busy_rises;
        n.trace = old.trace;
        n.log_out = old.log_out;
        n.miso_bits = old.miso_bits;
        n.miso_driven = old.miso_driven;
        n.warnings = old.warnings;
        n.usb.attached = old.usb.attached;
        n.usb.monitor_open = old.usb.monitor_open;
        n.usb.log = old.usb.log;
        n.hstx.mon = old.hstx.mon;
        n.hstx.mon.signal_off(fs, "chip reset");
        n.hstx.mon.set_connected(false, fs);
        for (f, e) in old.host_q { n.push_host(f, e) }
        self.soc = n;
        self.boot(t + 60_000); // bootrom ~5 ms at 12 MHz
    }

    #[cold]
    fn attention(&mut self) {
        let t = self.soc.now;
        if self.soc.reboot { self.reboot(); return }
        if self.soc.core1_reset {
            self.soc.core1_reset = false;
            let tm = self.cpu[1].tm;
            self.cpu[1] = Cpu::new(1);
            self.cpu[1].tm = tm;
        }
        if let Some((v, sp, pc)) = self.soc.core1_start.take() {
            let at = if self.cpu[0].t == NEVER { t } else { self.cpu[0].t } + 200;
            self.cpu[1].start(v, sp, pc, at);
        }
        if self.soc.sev {
            self.soc.sev = false;
            let at = self.cpu[0].t.min(self.cpu[1].t).min(if t == 0 { NEVER } else { u64::MAX });
            let at = if at == NEVER { t } else { at };
            for c in self.cpu.iter_mut() {
                c.event = true;
                if c.sleeping && !c.wfi { c.event = false; c.wake(at) }
            }
        }
        if self.soc.irq_dirty {
            self.soc.irq_dirty = false;
            for i in 0..2 {
                if self.cpu[i].sleeping {
                    let e = std::mem::take(&mut self.soc.irq_edges[i]);
                    self.cpu[i].latch(self.soc.irq_lines[i], e);
                    if self.cpu[i].sleeper_wakes() { self.cpu[i].wake(t) }
                }
            }
        }
    }

    #[inline(always)]
    fn needs_attention(&self) -> bool {
        self.soc.irq_dirty || self.soc.sev || self.soc.core1_start.is_some() || self.soc.core1_reset || self.soc.reboot
    }

    /// Advance simulated time to `fs`.
    pub fn run_until(&mut self, fs: u64) {
        'outer: loop {
            let period = self.soc.sys_period;
            let target = self.soc.cyc(fs);
            loop {
                if self.soc.sys_period != period { continue 'outer }
                let ne = self.soc.next_ev;
                let (t0, t1) = (self.cpu[0].t, self.cpu[1].t);
                let (i, tc, other) = if t0 <= t1 { (0, t0, t1) } else { (1, t1, t0) };
                if ne <= tc {
                    if ne > target { break 'outer }
                    self.soc.process(ne);
                } else {
                    if tc > target { break 'outer }
                    let lim = other.min(target);
                    let (cpu, soc) = (&mut self.cpu[i], &mut self.soc);
                    loop {
                        soc.now = cpu.t;
                        if !(cpu.replaying() && cpu.replay(soc, lim)) { cpu.step(soc) }
                        if cpu.t > lim || soc.next_ev <= cpu.t || soc.irq_dirty || soc.sev || soc.sys_period != period { break }
                    }
                }
                if self.needs_attention() { self.attention() }
            }
        }
        for c in &mut self.cpu { c.settle() }
        self.now_fs = fs;
        let n = self.now_fs;
        self.soc.hstx.mon.timeout(n);
    }

    pub fn run_ms(&mut self, ms: f64) {
        let t = self.now_fs + (ms * FS_PER_MS as f64) as u64;
        self.run_until(t);
    }

    pub fn fault(&self) -> Option<&String> {
        self.cpu[0].fault.as_ref().or(self.cpu[1].fault.as_ref())
    }

    pub fn var32(&self, name: &str) -> Option<u32> {
        self.soc.sym_addr.get(name).map(|a| self.soc.ram_peek32(*a))
    }
}
