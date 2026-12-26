//! Cortex-M33 core: executes decoded ops, NVIC, exceptions, cycle accounting.
//!
//! Instruction timing follows the measurements in the RP2350 datasheet (3.7.4.9
//! "Execution timing"): results that arrive a cycle late, folded branches, the
//! FPU running beside the core, and a prefetcher about two words ahead of
//! execution whose bus accesses compete with everything else. Exception entry
//! and exit are not given there; see `Timing`. `scale_pct` slows a core further
//! for margin sweeps.

use crate::decode::*;
use crate::soc::Soc;

mod lap;

pub const NEVER: u64 = u64::MAX;
const EXC_RETURN_MASK: u32 = 0xffff_ff80;

#[derive(Clone, Copy)]
pub struct Timing {
    /// Exception entry, exit and direct hand-over from one to the next. Neither
    /// Arm nor Raspberry Pi gives numbers for this chip; 12 is what Arm quotes
    /// for its other cores of this class.
    pub irq_entry: u32,
    pub irq_exit: u32,
    pub irq_chain: u32,
    /// Extra percentage added to every instruction (0 = nominal).
    pub scale_pct: u32,
    /// Play back waiting loops instead of interpreting them (see `lap`).
    pub replay: bool,
}

impl Default for Timing {
    fn default() -> Self {
        Timing { irq_entry: 14, irq_exit: 12, irq_chain: 8, scale_pct: 0, replay: true }
    }
}

/// A synchronous exception raised by the current instruction.
#[derive(Clone, Copy, Debug)]
struct Trap { exc: u32, addr: u32, cfsr: u32 }

// CFSR bits
const IACCVIOL: u32 = 1;
const DACCVIOL: u32 = 1 << 1;
const MMARVALID: u32 = 1 << 7;
const IBUSERR: u32 = 1 << 8;
const PRECISERR: u32 = 1 << 9;
const BFARVALID: u32 = 1 << 15;
const INVSTATE: u32 = 1 << 17;
const STKOF: u32 = 1 << 20;
const UNALIGNED: u32 = 1 << 24;
const DIVBYZERO: u32 = 1 << 25;

fn cfsr_name(b: u32) -> &'static str {
    match b & !(MMARVALID | BFARVALID) {
        IACCVIOL => "memory protection: instruction fetch", DACCVIOL => "memory protection: data access", IBUSERR => "bus error on instruction fetch",
        PRECISERR => "bus error on data access", INVSTATE => "jump to an address without the Thumb bit", STKOF => "stack overflow", UNALIGNED => "unaligned access",
        DIVBYZERO => "division by zero", _ => "fault",
    }
}

pub struct Cpu {
    pub id: usize,
    pub r: [u32; 16],
    pub n: bool,
    pub z: bool,
    pub c: bool,
    pub v: bool,
    pub q: bool,
    pub ge: u8,
    pub it: u8,
    pub s: [u32; 32],
    pub fpscr: u32,
    pub fpca: bool,
    pub primask: bool,
    pub faultmask: bool,
    pub basepri: u8,
    pub control_spsel: bool,
    pub other_sp: u32, // banked PSP
    pub ipsr: u32,
    pub vtor: u32,
    pub nvic_en: u64,
    pub nvic_pend: u64,
    pub nvic_active: u64,
    pub prio: [u8; 64],
    pub active_stack: Vec<(u32, u8)>, // (exception number, priority)
    pub event: bool,
    pub sleeping: bool,
    pub wfi: bool,
    pub halted: bool, // held in bootrom / reset
    pub t: u64,       // cycle at which the next instruction starts
    pub tm: Timing,
    frac: u32,
    // Prefetcher: ready time of the words around the PC, next word to request,
    // and when the instruction bus can take another address.
    fw: [u64; 4],
    fnext: u32,
    ibus: u64,
    /// Word being executed and when that began; words up to two ahead of it
    /// are requested from then on.
    fcur: u32,
    fcur_t: u64,
    // Pipeline state left by the previous instruction.
    late: u16,
    prev16: bool,
    prev_free: bool, // may have a branch or NOP folded into it
    prev_sets: bool,
    prev_stack: bool,
    paired: bool,
    folded: bool,
    /// The branch depends on flags the instruction before it sets.
    held: bool,
    fpu_free: u64,
    fp_late: u32,
    fp_ready: u64,
    fp_flags: u64,
    fp_mac: bool,
    pub sysregs: std::collections::HashMap<u32, u32>,
    pub instrs: u64,
    pub irq_count: [u64; 64],
    pub isr_cyc: [u64; 64],
    pub isr_max: [u64; 64],
    isr_t0: Vec<u64>,
    pub fault: Option<String>,
    pub cyccnt_base: u64,
    /// Ring of recent PCs for post-mortem reports.
    pub trace: [u32; 64],
    pub tpos: usize,
    pub idle_cycles: u64,
    pub sleep_from: u64,
    pub sp_min: u32, // main stack
    /// Process stack, used by scripts: limit register and least room left.
    pub psplim: u32,
    pub psp_room: u32,
    /// PendSV and SysTick.
    pend_sv: bool,
    pend_st: bool,
    shpr3: u32,
    syst_csr: u32,
    syst_rvr: u32,
    syst_next: u64,
    syst_flag: bool,
    pub sys_count: [u64; 2],
    msplim: u32,
    ccr: u32,
    cpacr: u32,
    shpr1: u32,
    shpr2: u32,
    shcsr: u32,
    cfsr: u32,
    mmfar: u32,
    bfar: u32,
    demcr: u32,
    dwt_ctrl: u32,
    actlr: u32,
    scr: u32,
    /// FP registers of the interrupted code still to be written to the stack.
    lazy_fp: bool,
    /// Registers before the current instruction, for unprivileged code whose
    /// faults are handled: a faulting instruction must leave no trace.
    saved: ([u32; 16], u8),
    /// CONTROL.nPRIV and the MPU (Armv8-M, 8 regions).
    npriv: bool,
    mpu_ctrl: u32,
    mpu_rnr: u32,
    mpu: [(u32, u32); 8], // RBAR, RLAR
    trap: Option<Trap>,
    pub faults: u64, // handled script faults
    pub fault_log: Vec<String>,
    lap: lap::Lap,
    /// Cycles and flash wait cycles per 16 bytes of code, when profiling.
    pub prof: Option<std::collections::HashMap<u32, (u64, u64)>>,
}

#[inline(always)]
fn adc(a: u32, b: u32, c: bool) -> (u32, bool, bool) {
    let u = a as u64 + b as u64 + c as u64;
    let r = u as u32;
    (r, u >> 32 != 0, ((a ^ r) & (b ^ r)) >> 31 != 0)
}

#[inline(always)]
fn shift(v: u32, ty: u8, n: u32, c: bool) -> (u32, bool) {
    if n == 0 && ty != 4 {
        return (v, c);
    }
    match ty {
        0 => if n < 32 { (v << n, v >> (32 - n) & 1 != 0) } else if n == 32 { (0, v & 1 != 0) } else { (0, false) },
        1 => if n < 32 { (v >> n, v >> (n - 1) & 1 != 0) } else if n == 32 { (0, v >> 31 != 0) } else { (0, false) },
        2 => if n < 32 { ((v as i32 >> n) as u32, v >> (n - 1) & 1 != 0) } else { ((v as i32 >> 31) as u32, v >> 31 != 0) },
        3 => { let r = v.rotate_right(n & 31); (r, r >> 31 != 0) }
        _ => ((c as u32) << 31 | v >> 1, v & 1 != 0),
    }
}

fn round_f(x: f32, m: u8) -> f32 {
    match m {
        1 => x.round(),
        3 => x.ceil(),
        4 => x.floor(),
        5 => x.trunc(),
        _ => x.round_ties_even(),
    }
}

impl Cpu {
    pub fn new(id: usize) -> Cpu {
        Cpu {
            id, r: [0; 16], n: false, z: false, c: false, v: false, q: false, ge: 0, it: 0, s: [0; 32], fpscr: 0,
            fpca: false, primask: false, faultmask: false, basepri: 0, control_spsel: false, other_sp: 0, ipsr: 0,
            vtor: 0, nvic_en: 0, nvic_pend: 0, nvic_active: 0, prio: [0; 64], active_stack: vec![], event: false,
            sleeping: false, wfi: false, halted: true, t: NEVER, tm: Timing::default(), frac: 0, fw: [0; 4], fnext: 0, ibus: 0, fcur: !0, fcur_t: 0, late: 0, prev16: false, prev_free: false, prev_sets: false, prev_stack: false, paired: false, folded: false, held: false,
            fpu_free: 0, fp_late: 0, fp_ready: 0, fp_flags: 0, fp_mac: false,
            sysregs: Default::default(), instrs: 0, irq_count: [0; 64], isr_cyc: [0; 64], isr_max: [0; 64], isr_t0: vec![], fault: None, cyccnt_base: 0,
            trace: [0; 64], tpos: 0, idle_cycles: 0, sleep_from: 0, sp_min: !0,
            psplim: 0, psp_room: !0, pend_sv: false, pend_st: false, shpr3: 0, syst_csr: 0, syst_rvr: 0, syst_next: NEVER, syst_flag: false, sys_count: [0; 2],
            msplim: 0, ccr: 0x201, cpacr: 0, shpr1: 0, shpr2: 0, shcsr: 0, cfsr: 0, mmfar: 0, bfar: 0, demcr: 0, dwt_ctrl: 0, actlr: 0, scr: 0, lazy_fp: false, saved: ([0; 16], 0),
            npriv: false, mpu_ctrl: 0, mpu_rnr: 0, mpu: [(0, 0); 8], trap: None, faults: 0, fault_log: vec![], lap: Default::default(), prof: None,
        }
    }

    pub fn start(&mut self, vtor: u32, sp: u32, pc: u32, t: u64) {
        let (id, tm) = (self.id, self.tm);
        *self = Cpu::new(id);
        self.tm = tm;
        self.vtor = vtor;
        self.r[13] = sp;
        self.r[14] = 0xffff_ffff;
        self.r[15] = pc & !1;
        self.halted = false;
        self.t = t;
        self.refetch(pc & !1, t, 1);
    }

    // ------------------------------------------------------------ prefetcher

    /// Request the words up to two ahead of the current one that are still
    /// outstanding, unless a branch redirects the prefetcher at `limit`.
    #[inline(always)]
    fn prefetch(&mut self, soc: &mut Soc, limit: u64) {
        while self.fnext.wrapping_sub(self.fcur) <= 8 {
            let s = self.ibus.max(self.fcur_t);
            if s >= limit { break }
            self.request(soc, s);
        }
    }

    #[inline(always)]
    fn request(&mut self, soc: &mut Soc, s: u64) {
        let a = self.fnext;
        let w = soc.fetch_wait(self.id, a, s);
        let done = s + 1 + w as u64;
        if self.lap.rec { self.lap.fetched(a, s as i64 - self.t as i64, w) }
        self.fw[(a >> 2 & 3) as usize] = done;
        self.ibus = done;
        self.fnext = a.wrapping_add(4);
    }

    /// The program continues at `pc` at time `t`, which allows `lead` cycles
    /// for fetching it. An access already on the bus has to finish first.
    fn refetch(&mut self, pc: u32, t: u64, lead: u64) {
        self.fnext = pc & !3;
        self.fcur = !0;
        self.fcur_t = t.saturating_sub(lead);
    }

    /// Time at which the instruction at `pc` can start, given its bytes must
    /// have arrived.
    #[inline(always)]
    fn fetch(&mut self, soc: &mut Soc, pc: u32, len: u8, t: u64) -> u64 {
        let w = pc & !3;
        if w != self.fcur {
            if self.fcur == !0 {
                // first word after a branch
                self.fcur = w;
                let s = self.ibus.max(self.fcur_t);
                self.request(soc, s);
            } else {
                self.prefetch(soc, u64::MAX);
                self.fcur = w;
            }
            self.fcur_t = t.max(self.fw[(w >> 2 & 3) as usize]);
        }
        let mut t = t.max(self.fw[(w >> 2 & 3) as usize]);
        if len == 4 && pc & 2 != 0 {
            let n = w.wrapping_add(4);
            if self.fnext.wrapping_sub(n) as i32 <= 0 {
                let s = self.ibus.max(self.fcur_t);
                self.request(soc, s);
            }
            t = t.max(self.fw[(n >> 2 & 3) as usize]);
        }
        t
    }

    pub fn xpsr(&self) -> u32 {
        (self.n as u32) << 31 | (self.z as u32) << 30 | (self.c as u32) << 29 | (self.v as u32) << 28
            | (self.q as u32) << 27 | (self.ge as u32) << 16 | 1 << 24 | self.ipsr
            | ((self.it as u32 & 3) << 25) | ((self.it as u32 >> 2) << 10)
    }

    fn set_xpsr(&mut self, x: u32) {
        self.n = x >> 31 & 1 != 0;
        self.z = x >> 30 & 1 != 0;
        self.c = x >> 29 & 1 != 0;
        self.v = x >> 28 & 1 != 0;
        self.q = x >> 27 & 1 != 0;
        self.ge = (x >> 16 & 15) as u8;
        self.it = ((x >> 25 & 3) | (x >> 10 & 63) << 2) as u8;
    }

    #[inline(always)]
    fn cond(&self, c: u8) -> bool {
        let r = match c >> 1 {
            0 => self.z,
            1 => self.c,
            2 => self.n,
            3 => self.v,
            4 => self.c && !self.z,
            5 => self.n == self.v,
            6 => self.n == self.v && !self.z,
            _ => return true,
        };
        r ^ (c & 1 != 0)
    }

    fn cur_prio(&self) -> i32 {
        let mut p = self.cur_prio_unmasked();
        if self.primask { p = p.min(0) }
        p
    }

    fn cur_prio_unmasked(&self) -> i32 {
        let mut p = 256;
        for a in &self.active_stack {
            p = p.min(a.1 as i32);
        }
        if self.basepri != 0 { p = p.min(self.basepri as i32) }
        if self.faultmask { p = p.min(-1) }
        p
    }

    /// Highest-priority pending, enabled, not-active interrupt that may preempt.
    #[inline(always)]
    pub fn irq_candidate(&self) -> bool {
        self.nvic_pend & self.nvic_en & !self.nvic_active != 0
    }

    /// Interrupt inputs set the pending bit while HIGH, or on a rising edge
    /// while the handler runs; only entry or software clears it.
    #[inline(always)]
    pub fn latch(&mut self, lines: u64, edges: u64) {
        self.nvic_pend |= edges | lines & !self.nvic_active;
    }

    /// Would WFE (or WFI, which ignores PRIMASK) end now?
    pub fn wakes(&self, wfi: bool) -> bool {
        let mut c = self.cur_prio();
        if wfi && self.primask { c = self.cur_prio_unmasked() }
        self.pick_below(c).is_some()
    }

    /// Exception number to take now, if any. Lowest priority value first, then
    /// lowest number.
    fn pick(&self) -> Option<u32> { self.pick_below(self.cur_prio()) }

    fn pick_below(&self, cur: i32) -> Option<u32> {
        let mut p = self.nvic_pend & self.nvic_en & !self.nvic_active;
        let mut best: Option<(u8, u32)> = None;
        for (pend, exc, shift) in [(self.pend_sv, 14, 16), (self.pend_st, 15, 24)] {
            let pr = (self.shpr3 >> shift) as u8;
            if pend && (pr as i32) < cur && best.map_or(true, |b| pr < b.0) { best = Some((pr, exc)) }
        }
        while p != 0 {
            let i = p.trailing_zeros();
            p &= p - 1;
            let pr = self.prio[i as usize];
            if (pr as i32) < cur && best.map_or(true, |b| pr < b.0) {
                best = Some((pr, 16 + i));
            }
        }
        best.map(|b| b.1)
    }

    /// Priority of a system exception.
    fn sys_prio(&self, exc: u32) -> u8 {
        match exc {
            4..=7 => (self.shpr1 >> ((exc - 4) * 8)) as u8,
            11 => (self.shpr2 >> 24) as u8,
            14 => (self.shpr3 >> 16) as u8,
            _ => (self.shpr3 >> 24) as u8,
        }
    }

    fn enter(&mut self, soc: &mut Soc, mut exc: u32, chained: bool) {
        self.lap.rec = false;
        let fp = self.fpca;
        let frame = if fp { 26 } else { 8 };
        let thread = self.active_stack.is_empty();
        let on_psp = self.control_spsel && thread;
        let mut sp = self.r[13].wrapping_sub(frame * 4);
        let align = sp & 4 != 0;
        sp &= !7;
        let limit = if on_psp { self.psplim } else { self.msplim };
        let over = sp < limit;
        if over {
            // No room for the frame: nothing is written, the stack pointer stops
            // at its limit, and a UsageFault takes over.
            if !on_psp || self.shcsr >> 18 & 1 == 0 { return self.die(soc, format!("stack overflow on exception entry: sp {:#x}, limit {:#x}", sp, limit)) }
            sp = limit;
            exc = 6;
            self.cfsr |= STKOF;
        } else {
            let x = self.xpsr() | (align as u32) << 9;
            let regs = [self.r[0], self.r[1], self.r[2], self.r[3], self.r[12], self.r[14], self.r[15], x];
            for (i, v) in regs.iter().enumerate() { soc.ram_poke32(sp + i as u32 * 4, *v) }
            if fp {
                // Lazy stacking: the space is reserved now and filled when the
                // handler first uses the FPU. Storing at once gives the same
                // result; the time is charged when it is due (`lazy_fp`).
                for i in 0..16 { soc.ram_poke32(sp + 32 + i * 4, self.s[i as usize]) }
                soc.ram_poke32(sp + 96, self.fpscr);
                self.lazy_fp = true;
            }
            if on_psp { self.note_psp(sp) }
        }
        let mut lr = 0xffff_ffe1u32 | (!fp as u32) << 4 | (thread as u32) << 3;
        if on_psp {
            lr |= 4;
            std::mem::swap(&mut self.other_sp, &mut sp);
            self.control_spsel = false;
        }
        self.r[13] = sp;
        self.r[14] = lr;
        self.fpca = false;
        self.it = 0;
        self.ipsr = exc;
        let prio = if exc < 16 {
            match exc {
                4..=7 => self.faults += 1,
                14 => { self.pend_sv = false; self.sys_count[0] += 1 }
                15 => { self.pend_st = false; self.sys_count[1] += 1 }
                _ => {}
            }
            self.sys_prio(exc)
        } else {
            let irq = (exc - 16) as usize;
            self.nvic_pend &= !(1u64 << irq);
            self.nvic_active |= 1u64 << irq;
            self.irq_count[irq] += 1;
            self.prio[irq]
        };
        self.active_stack.push((exc, prio));
        self.isr_t0.push(self.t);
        let (vec, lat) = soc.read(self.id, self.vtor + exc * 4, SZ_W, self.t);
        self.t += (if chained { self.tm.irq_chain } else { self.tm.irq_entry } + lat) as u64;
        self.event = true;
        soc.excl_local[self.id] = false;
        self.late = 0;
        self.r[15] = vec & !1;
        self.refetch(vec & !1, self.t, 1);
        if vec & 1 == 0 { self.die(soc, format!("exception vector {} is {:#010x}: no Thumb bit", exc, vec)) }
    }

    fn exc_return(&mut self, soc: &mut Soc, lr: u32) {
        let (exc, _) = self.active_stack.pop().expect("exception return with no active exception");
        // Integrity checks: the frame must belong to the mode returned to.
        let thread = self.active_stack.is_empty();
        if (lr >> 3 & 1 != 0) != thread || lr & 0x61 != 0x61 || lr >> 2 & 1 != 0 && !thread {
            return self.die(soc, format!("invalid EXC_RETURN {:#010x} (INVPC)", lr));
        }
        let d = self.t - self.isr_t0.pop().unwrap_or(self.t);
        if exc >= 16 {
            let i = (exc - 16) as usize;
            self.nvic_active &= !(1u64 << i);
            self.isr_cyc[i] += d;
            self.isr_max[i] = self.isr_max[i].max(d);
        }
        if lr & 4 != 0 {
            self.control_spsel = true;
            std::mem::swap(&mut self.other_sp, &mut self.r[13]);
        }
        let sp = self.r[13];
        let rd = |i: u32| soc.ram_peek32(sp + i * 4);
        self.r[0] = rd(0);
        self.r[1] = rd(1);
        self.r[2] = rd(2);
        self.r[3] = rd(3);
        self.r[12] = rd(4);
        self.r[14] = rd(5);
        self.r[15] = rd(6) & !1;
        let x = rd(7);
        let fp = lr & 0x10 == 0;
        if fp {
            for i in 0..16 {
                self.s[i as usize] = rd(8 + i);
            }
            self.fpscr = rd(24);
            // Registers that never left the FPU need not come back.
            if !self.lazy_fp { self.t += 17 }
            self.lazy_fp = false;
        }
        self.fpca = fp;
        self.set_xpsr(x);
        self.ipsr = self.active_stack.last().map_or(0, |a| a.0);
        self.r[13] = sp + if fp { 104 } else { 32 } + if x >> 9 & 1 != 0 { 4 } else { 0 };
        self.event = true;
        self.faultmask = false;
        soc.excl_local[self.id] = false;
        self.late = 0;
        if x >> 24 & 1 == 0 { return self.die(soc, format!("exception return to {:#010x} without the Thumb bit", self.r[15])) }
        // Another exception waiting: go straight there, skipping the unstacking.
        self.latch(soc.irq_lines[self.id], std::mem::take(&mut soc.irq_edges[self.id]));
        if let Some(e) = self.pick() { return self.enter(soc, e, true) }
        self.t += self.tm.irq_exit as u64;
        self.refetch(self.r[15], self.t, 1);
    }

    /// Permission check. what: 0 = read, 1 = write, 2 = execute.
    #[inline(always)]
    fn allowed(&mut self, soc: &Soc, a: u32, what: u8) -> bool {
        let user = self.npriv && self.ipsr == 0;
        if self.mpu_ctrl & 1 == 0 {
            if user { self.die(soc, format!("unprivileged code runs without memory protection (access to {:#010x})", a)) }
            return true;
        }
        self.check_mpu(soc, a, what, user)
    }

    fn check_mpu(&mut self, soc: &Soc, a: u32, what: u8, user: bool) -> bool {
        let mut hit = None;
        for (rbar, rlar) in self.mpu {
            if rlar & 1 != 0 && a >= rbar & !31 && a <= rlar | 31 {
                if hit.is_some() { self.die(soc, format!("overlapping MPU regions at {:#010x}", a)); return true }
                hit = Some(rbar);
            }
        }
        let ok = match hit {
            None => !user && self.mpu_ctrl & 4 != 0,
            Some(b) => match (b >> 1 & 3, what) {
                (_, 2) => b & 1 == 0 && (!user || b >> 1 & 1 != 0),
                (0, _) => !user,
                (1, _) => true,
                (2, 0) => !user,
                (3, 0) => true,
                _ => false,
            },
        };
        if !ok && self.trap.is_none() {
            self.trap = Some(Trap { exc: 4, addr: a, cfsr: if what == 2 { IACCVIOL } else { DACCVIOL | MMARVALID } })
        }
        ok
    }

    fn note_psp(&mut self, sp: u32) {
        let room = sp.wrapping_sub(self.psplim);
        if self.psplim != 0 && room < self.psp_room { self.psp_room = room }
    }

    fn user(&self) -> bool { self.npriv && self.ipsr == 0 }

    fn fault(&mut self, exc: u32, cfsr: u32, addr: u32) {
        if self.trap.is_none() { self.trap = Some(Trap { exc, addr, cfsr }) }
    }

    /// The stack pointer must stay at or above the limit of the stack in use.
    #[inline(always)]
    fn below_limit(&mut self, sp: u32) -> bool {
        let lim = if self.control_spsel { self.psplim } else { self.msplim };
        if sp < lim { self.fault(6, STKOF, sp); return true }
        false
    }

    fn syst_scale(&self, soc: &Soc) -> u64 {
        // CLKSOURCE = 0 counts the 1 us tick, 1 counts clk_sys
        if self.syst_csr & 4 != 0 { 1 } else { soc.sys_hz / 1_000_000 }
    }
    fn syst_arm(&mut self, soc: &Soc) {
        // A reload value of 0 stops the timer.
        self.syst_next = if self.syst_csr & 1 == 0 || self.syst_rvr == 0 { NEVER } else { self.t + (self.syst_rvr as u64 + 1) * self.syst_scale(soc) };
    }
    fn syst_tick(&mut self, soc: &Soc) {
        if self.t >= self.syst_next {
            self.syst_flag = true;
            if self.syst_csr & 2 != 0 { self.pend_st = true }
            let step = (self.syst_rvr as u64 + 1) * self.syst_scale(soc);
            self.syst_next = if self.syst_rvr == 0 { NEVER } else { (self.syst_next + step).max(self.t + 1) };
        }
    }
    fn cyccnt_on(&self) -> bool { self.demcr >> 24 & 1 != 0 && self.dwt_ctrl & 1 != 0 }

    fn ppb_read(&mut self, soc: &mut Soc, a: u32) -> u32 {
        let half = |v: u64, i: u32| (v >> ((i & 1) * 32)) as u32;
        if a >> 16 != 0xe000 { return *self.sysregs.get(&a).unwrap_or(&0) }
        match a & 0xffff {
            0x1000 => self.dwt_ctrl | 4 << 28,
            0x1004 => if self.cyccnt_on() { (self.t - self.cyccnt_base) as u32 } else { self.cyccnt_base as u32 },
            0xe004 => 1,
            0xe008 => self.actlr,
            0xe010 => self.syst_csr | (std::mem::take(&mut self.syst_flag) as u32) << 16,
            0xe014 => self.syst_rvr,
            0xe018 => if self.syst_next == NEVER { 0 } else { (self.syst_next.saturating_sub(self.t) / self.syst_scale(soc).max(1)) as u32 & 0xff_ffff },
            0xe01c => 0xc000_0000,
            0xe100..=0xe104 | 0xe180..=0xe184 => half(self.nvic_en, (a & 7) >> 2),
            0xe200..=0xe204 | 0xe280..=0xe284 => half(self.nvic_pend, (a & 7) >> 2),
            0xe300..=0xe304 => half(self.nvic_active, (a & 7) >> 2),
            0xe400..=0xe43c => { let i = (a & 0x3f) as usize; u32::from_le_bytes(self.prio[i..i + 4].try_into().unwrap()) }
            0xed00 => 0x411f_d210,
            0xed04 => {
                let next = self.pick_below(256).unwrap_or(0);
                self.ipsr | ((self.active_stack.len() <= 1) as u32) << 11 | next << 12 | ((next >= 16) as u32) << 22 | (self.pend_sv as u32) << 28 | (self.pend_st as u32) << 26
            }
            0xed08 => self.vtor,
            0xed0c => 0xfa05_0000,
            0xed10 => self.scr,
            0xed14 => self.ccr,
            0xed18 => self.shpr1,
            0xed1c => self.shpr2,
            0xed20 => self.shpr3,
            0xed24 => self.shcsr,
            0xed28 => self.cfsr,
            0xed34 => self.mmfar,
            0xed38 => self.bfar,
            0xed88 => self.cpacr,
            0xed90 => 8 << 8,
            0xed94 => self.mpu_ctrl,
            0xed98 => self.mpu_rnr,
            0xed9c | 0xeda4 | 0xedac | 0xedb4 => self.mpu[self.mpu_slot(a, 0xed9c)].0,
            0xeda0 | 0xeda8 | 0xedb0 | 0xedb8 => self.mpu[self.mpu_slot(a, 0xeda0)].1,
            0xedfc => self.demcr,
            _ => *self.sysregs.get(&a).unwrap_or(&0),
        }
    }

    /// Region behind MPU_RBAR/RLAR (offset 0) or their aliases A1-A3.
    fn mpu_slot(&self, a: u32, first: u32) -> usize {
        match ((a & 0xffff) - first) / 8 { 0 => self.mpu_rnr as usize, n => ((self.mpu_rnr & !3) + n) as usize & 7 }
    }

    fn ppb_write(&mut self, soc: &mut Soc, a: u32, sz: u8, v: u32) {
        const IRQS: u64 = (1 << 52) - 1;
        let set = |r: u64, i: u32, v: u32| r | (v as u64) << ((i & 1) * 32);
        let clr = |r: u64, i: u32, v: u32| r & !((v as u64) << ((i & 1) * 32));
        let i = (a & 7) >> 2;
        if a & 0xffff_ffc0 == 0xe000_e400 {
            let k = (a & 0x3f) as usize;
            match sz {
                SZ_W => self.prio[k & !3..(k & !3) + 4].copy_from_slice(&(v & 0xf0f0_f0f0).to_le_bytes()),
                SZ_H => self.prio[k & !1..(k & !1) + 2].copy_from_slice(&(v as u16 & 0xf0f0).to_le_bytes()),
                _ => self.prio[k] = v as u8 & 0xf0,
            }
            return;
        }
        // Narrow writes change only their bytes; for write-1 registers the
        // others are written as 0.
        let (v, a) = if sz == SZ_W { (v, a) } else {
            let sh = (a & 3) * 8;
            let m = if sz == SZ_B { 0xffu32 } else { 0xffff } << sh;
            let old = if matches!(a & 0xfffc, 0xe010 | 0xe014 | 0xed08..=0xed24 | 0xed88 | 0xed94..=0xedb8 | 0xedfc) { self.ppb_read(soc, a & !3) } else { 0 };
            (old & !m | v << sh & m, a & !3)
        };
        if a >> 16 != 0xe000 { self.sysregs.insert(a, v); return }
        match a & 0xffff {
            0x1000 => { let was = self.cyccnt_on(); self.dwt_ctrl = v & 0x0fff_ffff; self.cyccnt_switch(was) }
            0x1004 => self.cyccnt_base = if self.cyccnt_on() { self.t.wrapping_sub(v as u64) } else { v as u64 },
            0xe008 => self.actlr = v,
            0xe100..=0xe107 => self.nvic_en = set(self.nvic_en, i, v) & IRQS,
            0xe180..=0xe187 => self.nvic_en = clr(self.nvic_en, i, v),
            0xe200..=0xe207 => self.nvic_pend = set(self.nvic_pend, i, v) & IRQS,
            // an input that is still HIGH sets the bit again at once
            0xe280..=0xe287 => self.nvic_pend = clr(self.nvic_pend, i, v),
            0xe010 => {
                let start = v & 1 != 0 && self.syst_csr & 1 == 0;
                self.syst_csr = v & 7;
                if start || v & 1 == 0 { self.syst_arm(soc) }
            }
            0xe014 => self.syst_rvr = v & 0xff_ffff,
            0xe018 => { self.syst_flag = false; self.syst_arm(soc) }
            0xed04 => {
                if v >> 28 & 1 != 0 { self.pend_sv = true }
                if v >> 27 & 1 != 0 { self.pend_sv = false }
                if v >> 26 & 1 != 0 { self.pend_st = true }
                if v >> 25 & 1 != 0 { self.pend_st = false }
            }
            0xed08 => self.vtor = v & !0x7f,
            0xed0c => if v >> 16 == 0x05fa && v & 4 != 0 { self.die(soc, "SYSRESETREQ: resets only this core, not modelled".into()) },
            0xed10 => { self.scr = v & 0x1e; if v & 2 != 0 { soc.warn("SLEEPONEXIT is not modelled".into()) } }
            0xed14 => self.ccr = v,
            0xed18 => self.shpr1 = v & 0xf0f0_f0f0,
            0xed1c => self.shpr2 = v & 0xf000_0000,
            0xed20 => self.shpr3 = v & 0xf0f0_00f0,
            0xed24 => self.shcsr = v,
            0xed28 => self.cfsr &= !v,
            0xed2c => {} // HFSR: write 1 to clear, never set (a HardFault stops the run)
            0xed34 => self.mmfar = v,
            0xed38 => self.bfar = v,
            0xed88 => self.cpacr = v,
            0xed94 => self.mpu_ctrl = v & 7,
            0xed98 => self.mpu_rnr = v & 7,
            0xed9c | 0xeda4 | 0xedac | 0xedb4 => { let k = self.mpu_slot(a, 0xed9c); self.mpu[k].0 = v }
            0xeda0 | 0xeda8 | 0xedb0 | 0xedb8 => { let k = self.mpu_slot(a, 0xeda0); self.mpu[k].1 = v & !16 }
            0xedfc => { let was = self.cyccnt_on(); self.demcr = v; self.cyccnt_switch(was) }
            // memory attributes, SAU, FP context control: stored, no effect here
            0xedc0 | 0xedc4 | 0xedd0..=0xede8 | 0xef34..=0xef3c | 0xed8c => { self.sysregs.insert(a, v); }
            _ => { soc.unmodelled(a, "written"); self.sysregs.insert(a, v); }
        }
    }

    fn cyccnt_switch(&mut self, was: bool) {
        if was != self.cyccnt_on() { self.cyccnt_base = self.t.wrapping_sub(self.cyccnt_base) }
    }

    pub fn wake(&mut self, t: u64) {
        if self.sleeping {
            self.sleeping = false;
            let w = t.max(self.sleep_from);
            self.idle_cycles += w - self.sleep_from;
            self.t = w + 4;
        }
    }

    fn sleep(&mut self, wfi: bool) {
        self.sleeping = true;
        self.wfi = wfi;
        self.sleep_from = self.t + 1;
        // SysTick keeps running and is the only wake-up of the core's own.
        self.t = self.syst_next;
    }

    /// An interrupt became pending while asleep.
    pub fn sleeper_wakes(&self) -> bool {
        self.wakes(self.wfi) || !self.wfi && self.scr >> 4 & 1 != 0 && self.nvic_pend != 0
    }

    fn die(&mut self, soc: &Soc, msg: String) {
        let mut s = format!("core{} @{:08x} t={} cyc ({:.3} ms): {}", self.id, self.r[15], self.t, soc.ms(self.t), msg);
        s += &format!("\n  regs {:08x?}\n  recent:", self.r);
        for i in 0..64 {
            let pc = self.trace[(self.tpos + i) & 63];
            if i >= 40 { s += &format!(" {}", soc.sym(pc)); }
        }
        self.fault = Some(s);
        self.t = NEVER;
        self.halted = true;
    }

    #[inline(always)]
    fn setnz(&mut self, v: u32) {
        self.n = v >> 31 != 0;
        self.z = v == 0;
    }

    /// BX, BLX, LDR PC, POP PC: bit 0 of the address says Thumb and must be set.
    #[inline(always)]
    fn branch(&mut self, soc: &mut Soc, to: u32, cy: &mut u32, load: bool) {
        if to & EXC_RETURN_MASK == EXC_RETURN_MASK && !self.active_stack.is_empty() {
            self.exc_return(soc, to);
            return;
        }
        if to & 1 == 0 { self.fault(6, INVSTATE, to) }
        self.jump(soc, to, cy, load);
    }

    /// Any taken branch: 2 cycles, one more when the address came from memory,
    /// one less when it was issued together with the instruction before it.
    #[inline(always)]
    fn jump(&mut self, soc: &mut Soc, to: u32, cy: &mut u32, load: bool) {
        self.r[15] = to & !1;
        *cy += 2 + load as u32 - (self.folded && !self.held) as u32;
        let at = self.t + *cy as u64;
        // Directly after PUSH or POP the target arrives a cycle sooner.
        let lead = 1 + self.prev_stack as u64;
        self.prefetch(soc, at - lead);
        self.refetch(self.r[15], at, lead);
    }

    /// Execute one instruction (or take one interrupt).
    #[inline]
    pub fn step(&mut self, soc: &mut Soc) {
        self.latch(soc.irq_lines[self.id], std::mem::take(&mut soc.irq_edges[self.id]));
        if self.t >= self.syst_next { self.syst_tick(soc) }
        if self.sleeping {
            if !self.sleeper_wakes() { self.t = self.syst_next; return }
            let t = self.t;
            self.wake(t);
        }
        if self.irq_candidate() || self.pend_sv || self.pend_st {
            if let Some(e) = self.pick() {
                self.enter(soc, e, false);
                return;
            }
        }
        // Accesses that lost their slot to a higher-priority master afterwards.
        let owed = std::mem::take(&mut soc.owed[self.id]);
        self.t += owed as u64;
        let pc = self.r[15];
        let user = self.user();
        if user {
            self.saved = (self.r, self.it);
            if !self.allowed(soc, pc, 2) { return self.take_trap(soc, pc) }
        }
        let mut o = *soc.op_at(pc);
        if o.k == K::None {
            if pc < 0x8000 { soc.rom_call(self); let (pc, t) = (self.r[15], self.t); if t != NEVER { self.refetch(pc, t, 1) } return }
            if !soc.executable(pc) { self.fault(5, IBUSERR, pc); return self.take_trap(soc, pc) }
            o = decode(soc.fetch16(pc), soc.fetch16(pc + 2), pc);
            soc.put_op(pc, o);
        }
        if self.lap.rec { self.note(pc, &o, owed) }
        // branched to? (decides what can be issued together with it)
        let arrived = self.fcur == !0;
        let start = self.fetch(soc, pc, o.len, self.t);
        let stall = (start - self.t) as u32;
        let mut cy = stall + (o.src & self.late != 0) as u32;
        self.late = 0;
        self.trace[self.tpos & 63] = pc;
        self.tpos = (self.tpos + 1) & 63;
        self.instrs += 1;
        self.r[15] = pc + o.len as u32;
        if !self.control_spsel && self.r[13] < self.sp_min { self.sp_min = self.r[13] }

        // Dual issue: a branch or NOP can go together with a 16-bit instruction
        // before it, a NOP or IT with a 16-bit instruction after it.
        let paired = std::mem::take(&mut self.paired);
        let can = self.prev16 && self.prev_free && !paired;
        self.folded = o.fl & FL_FOLD != 0 && can;
        self.held = o.fl & FL_COND != 0 && self.prev_sets;
        let mut base = o.base as u32;
        if o.fl & (FL_NOP | FL_FREE) != 0 {
            if o.fl & FL_NOP != 0 && can { self.folded = true; base = 0 }
            else if o.fl & FL_FREE != 0 && !paired { self.paired = true; base = 0 }
        }

        let in_it = self.it & 15 != 0;
        let mut run = true;
        if in_it {
            let c = self.it >> 4;
            self.it = if self.it & 7 == 0 { 0 } else { self.it & 0xe0 | (self.it << 1) & 0x1f };
            run = self.cond(c);
        }
        if run {
            cy += base;
            if o.focc != 0 { cy += self.fpu(soc, &o, cy - base) }
            self.exec(soc, &o, pc, in_it, &mut cy);
            self.late = o.late;
            if o.focc != 0 && matches!(o.k, K::VLdr | K::VLdm) { self.fpu_free = self.t + cy as u64; self.fp_ready = self.fpu_free + 1 }
        } else {
            cy += 1;
        }
        self.prev_free = (!arrived || pc & 3 == 0) && !self.folded && !paired;
        self.prev16 = o.len == 2 && self.fcur != !0; // not across a taken branch
        self.prev_sets = o.fl & FL_SETS != 0;
        self.prev_stack = o.fl & FL_STACK != 0;
        if let Some(p) = &mut self.prof { let e = p.entry(pc & !15).or_default(); e.0 += cy as u64; e.1 += stall as u64 }
        if self.lap.rec { self.lap.finished(cy) }
        self.finish(cy);
        if self.control_spsel { let sp = self.r[13]; if self.trap.is_none() && !self.below_limit(sp) { self.note_psp(sp) } }
        else if self.msplim != 0 { let sp = self.r[13]; self.below_limit(sp); }
        if self.trap.is_some() { return self.take_trap(soc, pc) }
        if o.fl & FL_BACK != 0 && self.r[15] == o.imm && self.tm.replay { self.head() }
    }

    /// Wait for the FPU and hand it the instruction. Returns the cycles waited.
    #[inline(always)]
    fn fpu(&mut self, soc: &mut Soc, o: &Op, cy: u32) -> u32 {
        if self.cpacr >> 20 & 3 != 3 { self.die(soc, "FPU used but not enabled on this core".into()); return 0 }
        let now = self.t + cy as u64;
        let mut at = now.max(self.fpu_free);
        // An accumulator produced by the previous multiply-accumulate is
        // forwarded without the extra cycle.
        let (mut src, dst) = fp_regs(o);
        if o.fl & FL_FMAC != 0 && !self.fp_mac { src |= dst }
        if src & self.fp_late != 0 { at = at.max(self.fp_ready) }
        if o.k == K::VMrs { at = at.max(self.fp_flags) }
        // First use of the FPU by a handler: now the interrupted code's
        // registers go to the stack.
        if self.lazy_fp { self.lazy_fp = false; at += 17 }
        self.fpu_free = at + o.focc as u64;
        self.fp_ready = self.fpu_free + 1;
        self.fp_late = dst;
        self.fp_mac = o.fl & FL_FMAC != 0;
        if matches!(o.k, K::VCmp | K::VCmpZ) { self.fp_flags = at + 2 }
        self.fpca = true;
        (at - now) as u32
    }

    /// Enter the handler for a fault or SVC raised by the instruction at pc.
    #[cold]
    fn take_trap(&mut self, soc: &mut Soc, pc: u32) {
        let Some(t) = self.trap.take() else { return };
        self.lap.rec = false;
        if self.halted { return }
        if t.exc == 11 {
            if self.sys_prio(11) as i32 >= self.cur_prio() { return self.die(soc, "SVC cannot preempt here: HardFault".into()) }
            return self.enter(soc, 11, false);
        }
        self.cfsr |= t.cfsr;
        if t.cfsr & MMARVALID != 0 { self.mmfar = t.addr }
        if t.cfsr & BFARVALID != 0 { self.bfar = t.addr }
        let enabled = self.shcsr >> (12 + t.exc) & 1 != 0;
        if !self.user() || !enabled {
            self.r[15] = pc;
            return self.die(soc, format!("{} at {:#010x} in firmware code", cfsr_name(t.cfsr), t.addr));
        }
        // The instruction must look as if it never ran. A jump without the Thumb
        // bit did run; the fault belongs to its target.
        if t.cfsr != INVSTATE {
            (self.r, self.it) = self.saved;
            self.r[15] = pc;
            self.refetch(pc, self.t, 1);
        }
        if t.cfsr == STKOF { let l = self.psplim; if self.control_spsel { self.r[13] = self.r[13].max(l) } }
        if self.fault_log.len() < 20 { self.fault_log.push(format!("core{} {}: {} {:#010x}", self.id, soc.sym(pc), cfsr_name(t.cfsr), t.addr)) }
        self.enter(soc, t.exc, false);
    }

    #[inline(always)]
    fn finish(&mut self, cy: u32) {
        if self.t != NEVER {
            if self.tm.scale_pct != 0 {
                self.frac += cy * self.tm.scale_pct;
                self.t += (cy + self.frac / 100) as u64;
                self.frac %= 100;
            } else {
                self.t += cy as u64;
            }
        }
    }

    /// Extra bus transfers an unaligned access is split into; a fault where
    /// splitting is not allowed.
    #[cold]
    fn split(&mut self, soc: &Soc, addr: u32, sz: u8, what: u8, cy: &mut u32) -> bool {
        if self.ccr >> 3 & 1 != 0 || !matches!(addr >> 28, 0 | 1 | 2) { self.fault(6, UNALIGNED, addr); return false }
        // Measured on the chip: a load fetches the one or two words it touches; a
        // store becomes aligned bytes and halfwords.
        *cy += match (what, sz == SZ_W && addr & 1 != 0) { (0, _) => (addr & 3 != 1 || sz == SZ_W) as u32, (_, odd) => 1 + odd as u32 };
        let last = addr.wrapping_add(if sz == SZ_W { 3 } else { 1 });
        !(self.npriv || self.mpu_ctrl != 0) || self.allowed(soc, last, what)
    }

    #[inline(always)]
    fn ld(&mut self, soc: &mut Soc, addr: u32, sz: u8, cy: &mut u32) -> u32 {
        if addr >= 0xe000_0000 {
            if self.user() { self.fault(5, PRECISERR | BFARVALID, addr); return 0 }
            *cy += 2;
            let v = self.ppb_read(soc, addr & !3);
            return match sz { SZ_W => v, SZ_B => v >> ((addr & 3) * 8) & 0xff, _ => v >> ((addr & 2) * 8) & 0xffff };
        }
        if (self.npriv || self.mpu_ctrl != 0) && !self.allowed(soc, addr, 0) { return 0 }
        let m = [0, 1, 3, 0, 1][sz as usize];
        if addr & m != 0 && !self.split(soc, addr, sz, 0, cy) { return 0 }
        let (v, w) = soc.read(self.id, addr, sz, self.t + *cy as u64);
        if self.lap.rec { if addr & m == 0 { self.lap.loaded(addr, sz, *cy, v, w) } }
        *cy += 1 + w;
        if soc.bus_err { soc.bus_err = false; self.fault(5, PRECISERR | BFARVALID, addr) }
        v
    }

    #[inline(always)]
    fn st(&mut self, soc: &mut Soc, addr: u32, sz: u8, v: u32, cy: &mut u32) {
        if addr >= 0xe000_0000 {
            if self.user() { return self.fault(5, PRECISERR | BFARVALID, addr) }
            *cy += 1;
            self.ppb_write(soc, addr, sz, v);
            return;
        }
        if (self.npriv || self.mpu_ctrl != 0) && !self.allowed(soc, addr, 1) { return }
        let m = [0, 1, 3, 0, 1][sz as usize];
        if addr & m != 0 && !self.split(soc, addr, sz, 1, cy) { return }
        *cy += 1 + soc.write(self.id, addr, sz, v, self.t + *cy as u64);
        if soc.bus_err { soc.bus_err = false; self.fault(5, PRECISERR | BFARVALID, addr) }
    }

    /// Double, multiple, FP and exclusive accesses must be word-aligned.
    #[inline(always)]
    fn ldw(&mut self, soc: &mut Soc, addr: u32, cy: &mut u32) -> u32 {
        if addr & 3 != 0 { self.fault(6, UNALIGNED, addr); return 0 }
        self.ld(soc, addr, SZ_W, cy)
    }
    #[inline(always)]
    fn stw(&mut self, soc: &mut Soc, addr: u32, v: u32, cy: &mut u32) {
        if addr & 3 != 0 { return self.fault(6, UNALIGNED, addr) }
        self.st(soc, addr, SZ_W, v, cy)
    }

    #[inline(always)]
    fn load_reg(&mut self, soc: &mut Soc, rt: u8, v: u32, cy: &mut u32) {
        if rt == 15 { if self.trap.is_none() { self.branch(soc, v, cy, true) } } else { self.r[rt as usize] = v }
    }

    #[inline(always)]
    fn f(&self, i: u8) -> f32 {
        f32::from_bits(self.s[i as usize])
    }

    #[inline(always)]
    fn setf(&mut self, i: u8, v: f32) {
        self.s[i as usize] = if v.is_nan() { 0x7fc0_0000 } else { v.to_bits() };
    }

    #[inline(always)]
    fn base(&self, rn: u8, pc: u32) -> u32 {
        if rn == 15 { (pc + 4) & !3 } else { self.r[rn as usize] }
    }

    fn alu(&mut self, x: u8, a: u32, b: u32, shc: bool, sf: bool, rd: u8) {
        let r;
        match x {
            alu::AND => r = a & b,
            alu::BIC => r = a & !b,
            alu::ORR => r = a | b,
            alu::ORN => r = a | !b,
            alu::EOR => r = a ^ b,
            _ => {
                let (v, c, o) = match x {
                    alu::ADD => adc(a, b, false),
                    alu::ADC => adc(a, b, self.c),
                    alu::SBC => adc(a, !b, self.c),
                    alu::SUB => adc(a, !b, true),
                    alu::RSB => adc(!a, b, true),
                    _ => panic!("bad alu op {}", x),
                };
                if sf {
                    self.setnz(v);
                    self.c = c;
                    self.v = o;
                }
                if rd != 15 { self.r[rd as usize] = v }
                return;
            }
        }
        if sf {
            self.setnz(r);
            self.c = shc;
        }
        if rd != 15 { self.r[rd as usize] = r }
    }

    fn exec(&mut self, soc: &mut Soc, o: &Op, pc: u32, in_it: bool, cy: &mut u32) {
        let (rd, rn, rm) = (o.rd as usize, o.rn as usize, o.rm as usize);
        let sf = o.sf == 1 || (o.sf == 2 && !in_it);
        macro_rules! rv { ($i:expr) => { if $i == 15 { pc + 4 } else { self.r[$i] } }; }
        match o.k {
            K::MovI => {
                self.r[rd] = o.imm;
                if sf {
                    self.setnz(o.imm);
                    if o.imm2 != 0 { self.c = o.imm2 == 2 }
                }
            }
            K::MovR => {
                let v = rv!(rm);
                if rd == 15 { self.jump(soc, v, cy, false); return; }
                self.r[rd] = v;
                if sf { self.setnz(v) }
            }
            K::AddI => {
                let a = self.r[rn];
                let (v, c, ov) = adc(a, o.imm, false);
                self.r[rd] = v;
                if sf { self.setnz(v); self.c = c; self.v = ov }
            }
            K::SubI => {
                let a = self.r[rn];
                let (v, c, ov) = adc(a, !o.imm, true);
                self.r[rd] = v;
                if sf { self.setnz(v); self.c = c; self.v = ov }
            }
            K::AddR => {
                let (v, c, ov) = adc(rv!(rn), rv!(rm), false);
                if rd == 15 { self.jump(soc, v, cy, false); return; }
                self.r[rd] = v;
                if sf { self.setnz(v); self.c = c; self.v = ov }
            }
            K::SubR => {
                let (v, c, ov) = adc(self.r[rn], !self.r[rm], true);
                self.r[rd] = v;
                if sf { self.setnz(v); self.c = c; self.v = ov }
            }
            K::CmpI => {
                let (v, c, ov) = adc(self.r[rn], !o.imm, true);
                self.setnz(v); self.c = c; self.v = ov;
            }
            K::CmpR => {
                let (v, c, ov) = adc(rv!(rn), !rv!(rm), true);
                self.setnz(v); self.c = c; self.v = ov;
            }
            K::AluI => {
                let a = if rn == 15 { 0 } else { self.r[rn] };
                let c = if o.imm2 == 0 { self.c } else { o.imm2 == 2 };
                self.alu(o.x, a, o.imm, c, sf, o.rd);
            }
            K::AluR => {
                let a = if rn == 15 { 0 } else { self.r[rn] };
                let c = self.c;
                self.alu(o.x, a, self.r[rm], c, sf, o.rd);
            }
            K::AluRS => {
                let a = if rn == 15 { 0 } else { self.r[rn] };
                let (b, c) = shift(self.r[rm], o.ra, o.imm, self.c);
                self.alu(o.x, a, b, c, sf, o.rd);
            }
            K::ShI => {
                let (v, c) = shift(self.r[rm], o.ra, o.imm, self.c);
                self.r[rd] = v;
                if sf { self.setnz(v); self.c = c }
            }
            K::ShR => {
                let (v, c) = shift(self.r[rn], o.ra, self.r[rm] & 0xff, self.c);
                self.r[rd] = v;
                if sf { self.setnz(v); self.c = c }
            }
            K::MovT => self.r[rd] = self.r[rd] & 0xffff | o.imm << 16,
            K::Adr => self.r[rd] = o.imm,
            K::LdI => {
                let a = self.base(o.rn, pc).wrapping_add(o.imm);
                let v = self.ld(soc, a, o.x, cy);
                self.load_reg(soc, o.rd, v, cy);
            }
            K::StI => {
                let a = self.r[rn].wrapping_add(o.imm);
                self.st(soc, a, o.x, self.r[rd], cy);
            }
            K::LdR => {
                let a = self.r[rn].wrapping_add(self.r[rm] << o.imm);
                let v = self.ld(soc, a, o.x, cy);
                self.load_reg(soc, o.rd, v, cy);
            }
            K::StR => {
                let a = self.r[rn].wrapping_add(self.r[rm] << o.imm);
                self.st(soc, a, o.x, self.r[rd], cy);
            }
            K::LdLit => {
                let v = self.ld(soc, o.imm, o.x, cy);
                self.load_reg(soc, o.rd, v, cy);
            }
            K::LdWb => {
                let b = self.r[rn];
                let e = b.wrapping_add(o.imm);
                let v = self.ld(soc, if o.sf == 1 { e } else { b }, o.x, cy);
                self.r[rn] = e;
                self.load_reg(soc, o.rd, v, cy);
            }
            K::StWb => {
                let b = self.r[rn];
                let e = b.wrapping_add(o.imm);
                let v = self.r[rd];
                self.st(soc, if o.sf == 1 { e } else { b }, o.x, v, cy);
                self.r[rn] = e;
            }
            K::LdD | K::StD => {
                let b = self.base(o.rn, pc);
                let e = b.wrapping_add(o.imm);
                let a = if o.sf & 1 != 0 { e } else { b };
                if o.k == K::LdD {
                    let x = self.ldw(soc, a, cy);
                    let y = self.ldw(soc, a.wrapping_add(4), cy);
                    self.r[rd] = x;
                    self.r[o.ra as usize] = y;
                } else {
                    let (x, y) = (self.r[rd], self.r[o.ra as usize]);
                    self.stw(soc, a, x, cy);
                    self.stw(soc, a.wrapping_add(4), y, cy);
                }
                if o.sf & 2 != 0 { self.r[rn] = e }
            }
            K::Ldm => {
                let cnt = o.imm.count_ones();
                let b = self.r[rn];
                let mut a = if o.sf & 2 != 0 { b.wrapping_sub(cnt * 4) } else { b };
                let wb = if o.sf & 2 != 0 { a } else { b.wrapping_add(cnt * 4) };
                let mut l = o.imm;
                let mut newpc = None;
                if o.sf & 1 != 0 { self.r[rn] = wb }
                while l != 0 {
                    let i = l.trailing_zeros() as usize;
                    l &= l - 1;
                    let v = self.ldw(soc, a, cy);
                    if self.trap.is_some() { return }
                    a = a.wrapping_add(4);
                    if i == 15 { newpc = Some(v) } else { self.r[i] = v }
                }
                if let Some(p) = newpc { self.branch(soc, p, cy, true) }
            }
            K::Stm => {
                let cnt = o.imm.count_ones();
                let b = self.r[rn];
                let mut a = if o.sf & 2 != 0 { b.wrapping_sub(cnt * 4) } else { b };
                let wb = if o.sf & 2 != 0 { a } else { b.wrapping_add(cnt * 4) };
                let mut l = o.imm;
                if rn == 13 && self.below_limit(wb) { return }
                while l != 0 {
                    let i = l.trailing_zeros() as usize;
                    l &= l - 1;
                    let v = self.r[i];
                    self.stw(soc, a, v, cy);
                    if self.trap.is_some() { return }
                    a = a.wrapping_add(4);
                }
                if o.sf & 1 != 0 { self.r[rn] = wb }
            }
            K::LdEx => {
                let a = self.r[rn].wrapping_add(o.imm);
                if a & [0, 1, 3][o.x as usize] != 0 { return self.fault(6, UNALIGNED, a) }
                let v = self.ld(soc, a, o.x, cy);
                soc.load_exclusive(self.id, a, o.x);
                self.r[rd] = v;
            }
            K::StEx => {
                let a = self.r[rn].wrapping_add(o.imm);
                if a & [0, 1, 3][o.x as usize] != 0 { return self.fault(6, UNALIGNED, a) }
                let (ok, store) = soc.store_exclusive(self.id, a, o.x);
                if store { self.st(soc, a, o.x, self.r[rd], cy) } else { *cy += 1 }
                *cy += 1;
                self.r[o.ra as usize] = !ok as u32;
            }
            K::ClrEx => soc.excl_local[self.id] = false,
            K::B => self.jump(soc, o.imm, cy, false),
            K::Bcc => if self.cond(o.x) { self.jump(soc, o.imm, cy, false) } else { *cy += !self.folded as u32 },
            K::Bl => {
                self.r[14] = self.r[15] | 1;
                self.jump(soc, o.imm, cy, false);
            }
            K::Bx => { let t = rv!(rm); self.branch(soc, t, cy, false) }
            K::Blx => {
                let t = self.r[rm];
                self.r[14] = self.r[15] | 1;
                self.branch(soc, t, cy, false);
            }
            K::Cbz | K::Cbnz => if (self.r[rn] == 0) == (o.k == K::Cbz) { self.jump(soc, o.imm, cy, false) } else { *cy += 1 },
            K::Tbb | K::Tbh => {
                let b = rv!(rn);
                let i = self.r[rm];
                let v = if o.k == K::Tbb { self.ld(soc, b.wrapping_add(i), SZ_B, cy) } else { self.ld(soc, b.wrapping_add(i * 2), SZ_H, cy) };
                if self.trap.is_none() { self.jump(soc, pc + 4 + v * 2, cy, true) }
            }
            K::It => self.it = o.imm as u8,
            K::Nop => {}
            K::Wfe => if self.event { self.event = false } else { self.sleep(false) },
            K::Wfi => if !self.wakes(true) { self.sleep(true) },
            K::Sev => { soc.sev = true; self.event = true }
            K::Dmb => {}
            K::Isb => { let (pc, t) = (self.r[15], self.t + *cy as u64); self.refetch(pc, t, 1) }
            K::Cps => if !self.user() {
                if o.imm & 2 != 0 { self.primask = o.sf == 1 }
                if o.imm & 1 != 0 { self.faultmask = o.sf == 1 }
            },
            K::Mrs => {
                let user = self.user();
                self.r[rd] = match o.imm {
                    0..=7 => {
                        let x = self.xpsr();
                        (if o.imm & 4 == 0 { x & 0xf80f_0000 } else { 0 }) | if o.imm & 1 != 0 && !user { x & 0x1ff } else { 0 }
                    }
                    20 => self.npriv as u32 | (self.control_spsel as u32) << 1 | (self.fpca as u32) << 2,
                    _ if user => 0,
                    8 => if self.control_spsel { self.other_sp } else { self.r[13] },
                    9 => if self.control_spsel { self.r[13] } else { self.other_sp },
                    10 => self.msplim,
                    11 => self.psplim,
                    16 => self.primask as u32,
                    17 | 18 => self.basepri as u32,
                    19 => self.faultmask as u32,
                    x => { soc.warn(format!("MRS of special register {} is not modelled", x)); 0 }
                };
            }
            K::Msr => {
                let v = self.r[rn];
                match o.imm {
                    0..=3 => {
                        if o.imm2 & 2 != 0 { self.n = v >> 31 & 1 != 0; self.z = v >> 30 & 1 != 0; self.c = v >> 29 & 1 != 0; self.v = v >> 28 & 1 != 0; self.q = v >> 27 & 1 != 0 }
                        if o.imm2 & 1 != 0 { self.ge = (v >> 16 & 15) as u8 }
                    }
                    20 => {
                        self.fpca = v & 4 != 0;
                        if !self.user() {
                            self.npriv = v & 1 != 0;
                            let s = v & 2 != 0;
                            if self.ipsr == 0 && s != self.control_spsel { self.control_spsel = s; std::mem::swap(&mut self.r[13], &mut self.other_sp) }
                        }
                    }
                    _ if self.user() => {} // ignored
                    8 => if self.control_spsel { self.other_sp = v & !3 } else { self.r[13] = v & !3 },
                    9 => if self.control_spsel { self.r[13] = v & !3 } else { self.other_sp = v & !3 },
                    10 => self.msplim = v & !7,
                    11 => self.psplim = v & !7,
                    16 => self.primask = v & 1 != 0,
                    17 => self.basepri = v as u8 & 0xf0,
                    18 => { let v = v as u8 & 0xf0; if v != 0 && (self.basepri == 0 || v < self.basepri) { self.basepri = v } }
                    19 => self.faultmask = v & 1 != 0,
                    x => soc.warn(format!("MSR to special register {} is not modelled", x)),
                }
            }
            K::Tt => self.r[rd] = 1 << 22, // address is Secure
            K::Ext => {
                let v = self.r[rm].rotate_right(o.imm);
                let e = match o.x {
                    0 => v as i8 as i32 as u32,
                    1 => v as i16 as i32 as u32,
                    2 => v & 0xff,
                    3 => v & 0xffff,
                    4 => (v as i8 as i16 as u16) as u32 | ((v >> 16) as i8 as i16 as u16 as u32) << 16,
                    _ => v & 0x00ff_00ff,
                };
                self.r[rd] = if o.ra == 15 { e }
                    else if o.x < 4 { self.r[o.ra as usize].wrapping_add(e) }
                    else {
                        let a = self.r[o.ra as usize];
                        (a.wrapping_add(e) & 0xffff) | ((a >> 16).wrapping_add(e >> 16) & 0xffff) << 16
                    };
            }
            K::Ubfx => self.r[rd] = (self.r[rn] >> o.imm) & (((1u64 << o.imm2) - 1) as u32),
            K::Sbfx => self.r[rd] = ((self.r[rn] << (32 - o.imm - o.imm2)) as i32 >> (32 - o.imm2)) as u32,
            K::Bfi | K::Bfc => {
                let m = (((1u64 << o.imm2) - 1) as u32) << o.imm;
                let v = if o.k == K::Bfc { 0 } else { self.r[rn] << o.imm };
                self.r[rd] = self.r[rd] & !m | v & m;
            }
            K::Clz => self.r[rd] = self.r[rm].leading_zeros(),
            K::Rbit => self.r[rd] = self.r[rm].reverse_bits(),
            K::Rev => self.r[rd] = self.r[rm].swap_bytes(),
            K::Rev16 => self.r[rd] = self.r[rm].swap_bytes().rotate_right(16),
            K::Revsh => self.r[rd] = (self.r[rm] as u16).swap_bytes() as i16 as i32 as u32,
            K::Ssat | K::Usat => {
                let (v, _) = shift(self.r[rn], o.x, if o.x == 2 && o.imm == 0 { 32 } else { o.imm }, false);
                let v = v as i32 as i64;
                let (lo, hi) = if o.k == K::Ssat { (-(1i64 << o.imm2), (1i64 << o.imm2) - 1) } else { (0, (1i64 << o.imm2) - 1) };
                let r = v.clamp(lo, hi);
                if r != v { self.q = true }
                self.r[rd] = r as u32;
            }
            K::Mul => {
                let v = self.r[rn].wrapping_mul(self.r[rm]);
                self.r[rd] = v;
                if sf { self.setnz(v) }
            }
            K::Mla => self.r[rd] = self.r[rn].wrapping_mul(self.r[rm]).wrapping_add(self.r[o.ra as usize]),
            K::Mls => self.r[rd] = self.r[o.ra as usize].wrapping_sub(self.r[rn].wrapping_mul(self.r[rm])),
            K::Smull | K::Umull | K::Smlal | K::Umlal | K::Umaal => {
                let (a, b) = (self.r[rn], self.r[rm]);
                let (lo, hi) = (o.ra as usize, rd);
                let old = (self.r[hi] as u64) << 32 | self.r[lo] as u64;
                let s = (a as i32 as i64).wrapping_mul(b as i32 as i64) as u64;
                let u = a as u64 * b as u64;
                let r = match o.k {
                    K::Smull => s,
                    K::Umull => u,
                    K::Smlal => old.wrapping_add(s),
                    K::Umlal => old.wrapping_add(u),
                    _ => u + self.r[hi] as u64 + self.r[lo] as u64,
                };
                self.r[lo] = r as u32;
                self.r[hi] = (r >> 32) as u32;
            }
            K::Udiv | K::Sdiv => {
                let (a, b) = (self.r[rn], self.r[rm]);
                if b == 0 {
                    if self.ccr >> 4 & 1 != 0 { return self.fault(6, DIVBYZERO, pc) }
                    // The core just returns 0, but C code never means that.
                    if !self.user() { soc.divided_by_zero(pc) }
                }
                self.r[rd] = if b == 0 { 0 }
                    else if o.k == K::Udiv { a / b }
                    else { (a as i32).wrapping_div(b as i32) as u32 };
                // n = distance between the leading ones of the magnitudes
                let (a, b) = if o.k == K::Sdiv { ((a as i32).unsigned_abs(), (b as i32).unsigned_abs()) } else { (a, b) };
                let n = b.leading_zeros() as i32 - a.leading_zeros() as i32;
                *cy += if n < 0 { 1 } else { 3 + n as u32 / 4 };
            }
            K::SmulXY | K::SmulWY => {
                let b = if o.x >> (if o.k == K::SmulXY { 1 } else { 0 }) & 1 != 0 { self.r[rm] >> 16 } else { self.r[rm] } as i16 as i64;
                let p = if o.k == K::SmulXY {
                    (if o.x & 1 != 0 { self.r[rn] >> 16 } else { self.r[rn] }) as i16 as i64 * b
                } else {
                    (self.r[rn] as i32 as i64 * b) >> 16
                };
                let acc = if o.ra == 15 { 0 } else { self.r[o.ra as usize] };
                let (v, over) = (p as i32).overflowing_add(acc as i32);
                if over { self.q = true }
                self.r[rd] = v as u32;
            }
            K::Smmul => {
                let mut p = self.r[rn] as i32 as i64 * self.r[rm] as i32 as i64;
                if o.ra != 15 { p = p.wrapping_add((self.r[o.ra as usize] as i64) << 32) }
                if o.x == 1 { p = p.wrapping_add(0x8000_0000) }
                self.r[rd] = (p >> 32) as u32;
            }
            K::SimdAdd8 => {
                let (a, b) = (self.r[rn], self.r[rm]);
                let mut r = 0u32;
                let mut ge = 0u8;
                match o.x {
                    0 | 1 | 2 | 3 | 8 | 9 | 10 => for i in 0..4 {
                        let (x, y) = ((a >> (i * 8)) as u8, (b >> (i * 8)) as u8);
                        let (v, g) = match o.x {
                            0 => (x.wrapping_add(y), x as u32 + y as u32 >= 256),
                            1 => (x.wrapping_sub(y), x >= y),
                            2 => ((x as i8).wrapping_add(y as i8) as u8, x as i8 as i32 + y as i8 as i32 >= 0),
                            3 => ((x as i8).wrapping_sub(y as i8) as u8, x as i8 as i32 - y as i8 as i32 >= 0),
                            8 => (x.saturating_add(y), self.ge >> i & 1 != 0),
                            9 => (x.saturating_sub(y), self.ge >> i & 1 != 0),
                            _ => (((x as u32 + y as u32) >> 1) as u8, self.ge >> i & 1 != 0),
                        };
                        r |= (v as u32) << (i * 8);
                        ge |= (g as u8) << i;
                    },
                    _ => for i in 0..2 {
                        let (x, y) = ((a >> (i * 16)) as u16, (b >> (i * 16)) as u16);
                        let (v, g) = match o.x {
                            4 => (x.wrapping_add(y), x as u32 + y as u32 >= 65536),
                            5 => (x.wrapping_sub(y), x >= y),
                            6 => (x.wrapping_add(y), x as i16 as i32 + y as i16 as i32 >= 0),
                            _ => (x.wrapping_sub(y), x as i16 as i32 - y as i16 as i32 >= 0),
                        };
                        r |= (v as u32) << (i * 16);
                        ge |= (g as u8 * 3) << (i * 2);
                    },
                }
                self.r[rd] = r;
                self.ge = ge;
            }
            K::Sel => {
                let mut m = 0u32;
                for i in 0..4 { if self.ge >> i & 1 != 0 { m |= 0xff << (i * 8) } }
                self.r[rd] = self.r[rn] & m | self.r[rm] & !m;
            }
            // ---------------------------------------------------------- FP
            K::VLdr => {
                let a = self.base(o.rn, pc).wrapping_add(o.imm);
                let v = self.ldw(soc, a, cy);
                let w = if o.x == 1 { self.ldw(soc, a.wrapping_add(4), cy) } else { 0 };
                if self.trap.is_some() { return }
                self.s[rd] = v;
                if o.x == 1 { self.s[rd + 1] = w }
            }
            K::VStr => {
                let a = self.r[rn].wrapping_add(o.imm);
                self.stw(soc, a, self.s[rd], cy);
                if o.x == 1 { self.stw(soc, a.wrapping_add(4), self.s[rd + 1], cy) }
            }
            K::VLdm | K::VStm => {
                let b = self.r[rn];
                let db = o.sf & 2 != 0;
                let mut a = if db { b.wrapping_sub(o.imm * 4) } else { b };
                let wb = if db { a } else { b.wrapping_add(o.imm * 4) };
                if rn == 13 && db && self.below_limit(wb) { return }
                for i in 0..o.imm as usize {
                    if o.k == K::VLdm {
                        let v = self.ldw(soc, a, cy);
                        if self.trap.is_some() { return }
                        self.s[rd + i] = v;
                    } else {
                        self.stw(soc, a, self.s[rd + i], cy);
                        if self.trap.is_some() { return }
                    }
                    a = a.wrapping_add(4);
                }
                if o.sf & 1 != 0 { self.r[rn] = wb }
            }
            K::VMovRS => { self.s[rm] = self.r[rd] }
            K::VMovSR => self.r[rd] = self.s[rm],
            K::VMov2RS => { self.s[rm] = self.r[rd]; self.s[rm + 1] = self.r[rn] }
            K::VMov2SR => { self.r[rd] = self.s[rm]; self.r[rn] = self.s[rm + 1] }
            K::VMrs => {
                if rd == 15 {
                    let f = self.fpscr;
                    self.n = f >> 31 & 1 != 0; self.z = f >> 30 & 1 != 0; self.c = f >> 29 & 1 != 0; self.v = f >> 28 & 1 != 0;
                } else { self.r[rd] = self.fpscr }
            }
            K::VMsr => self.fpscr = self.r[rd],
            K::VMovI => { self.s[rd] = o.imm }
            K::VMov => { self.s[rd] = self.s[rm] }
            K::VAbs => { self.s[rd] = self.s[rm] & 0x7fff_ffff }
            K::VNeg => { self.s[rd] = self.s[rm] ^ 0x8000_0000 }
            K::VSqrt => { let v = self.f(o.rm).sqrt(); self.setf(o.rd, v) }
            K::VAdd => { let v = self.f(o.rn) + self.f(o.rm); self.setf(o.rd, v) }
            K::VSub => { let v = self.f(o.rn) - self.f(o.rm); self.setf(o.rd, v) }
            K::VMul => { let v = self.f(o.rn) * self.f(o.rm); self.setf(o.rd, v) }
            K::VNmul => { let v = -(self.f(o.rn) * self.f(o.rm)); self.setf(o.rd, v) }
            K::VDiv => { let v = self.f(o.rn) / self.f(o.rm); self.setf(o.rd, v) }
            K::VMla => { let v = self.f(o.rd) + self.f(o.rn) * self.f(o.rm); self.setf(o.rd, v) }
            K::VMls => { let v = self.f(o.rd) - self.f(o.rn) * self.f(o.rm); self.setf(o.rd, v) }
            K::VNmla => { let v = -self.f(o.rd) - self.f(o.rn) * self.f(o.rm); self.setf(o.rd, v) }
            K::VNmls => { let v = -self.f(o.rd) + self.f(o.rn) * self.f(o.rm); self.setf(o.rd, v) }
            K::VFma => { let v = self.f(o.rn).mul_add(self.f(o.rm), self.f(o.rd)); self.setf(o.rd, v) }
            K::VFms => { let v = (-self.f(o.rn)).mul_add(self.f(o.rm), self.f(o.rd)); self.setf(o.rd, v) }
            K::VFnma => { let v = (-self.f(o.rn)).mul_add(self.f(o.rm), -self.f(o.rd)); self.setf(o.rd, v) }
            K::VFnms => { let v = self.f(o.rn).mul_add(self.f(o.rm), -self.f(o.rd)); self.setf(o.rd, v) }
            K::VCmp | K::VCmpZ => {
                let a = self.f(o.rd);
                let b = if o.k == K::VCmpZ { 0.0 } else { self.f(o.rm) };
                let f = if a.is_nan() || b.is_nan() { 3 } else if a == b { 6 } else if a < b { 8 } else { 2 };
                self.fpscr = self.fpscr & 0x0fff_ffff | f << 28;
            }
            K::VCvtFromInt => {
                let v = self.s[rm];
                let v = if o.x == 1 { v as i32 as f32 } else { v as f32 };
                self.setf(o.rd, v);
            }
            K::VCvtToInt => {
                let mut v = self.f(o.rm);
                v = if o.imm != 0 { round_f(v, o.imm as u8) } else if o.x & 2 != 0 { v.trunc() } else { round_f(v, 0) };
                self.s[rd] = if o.x & 1 != 0 { v as i32 as u32 } else { v as u32 };
            }
            K::VCvtFix => {
                let sc = (o.imm as f32).exp2();
                if o.x & 2 != 0 {
                    let v = self.f(o.rd) * sc;
                    self.s[rd] = match o.x & 5 { 0 => v as i16 as i32 as u32, 1 => v as u16 as u32, 4 => v as i32 as u32, _ => v as u32 };
                } else {
                    let r = self.s[rd];
                    let v = match o.x & 5 { 0 => r as i16 as f32, 1 => r as u16 as f32, 4 => r as i32 as f32, _ => r as f32 };
                    self.setf(o.rd, v / sc);
                }
            }
            K::VSel => {
                let c = match o.x { 0 => self.z, 1 => self.v, 2 => self.n == self.v, _ => !self.z && self.n == self.v };
                self.s[rd] = if c { self.s[rn] } else { self.s[rm] };
            }
            K::VMaxNm => { let v = self.f(o.rn).max(self.f(o.rm)); self.setf(o.rd, v) }
            K::VMinNm => { let v = self.f(o.rn).min(self.f(o.rm)); self.setf(o.rd, v) }
            K::VRint => { let v = round_f(self.f(o.rm), o.x); self.setf(o.rd, v) }
            K::Gpioc => {
                if self.cpacr & 3 != 3 { return self.die(soc, "GPIO coprocessor used but not enabled on this core".into()) }
                let (a, b) = (self.r[rd], self.r[rn]);
                soc.gpioc(o.x, o.imm, a, if o.sf == 1 { Some(b) } else { None }, self.t);
            }
            K::CopNop => if o.x == 1 && rd != 15 { self.r[rd] = 0 },
            K::Svc => self.fault(11, 0, 0),
            K::Bkpt => self.die(soc, format!("bkpt #{}", o.imm)),
            _ => {
                let h = (soc.fetch16(pc), soc.fetch16(pc + 2));
                self.r[15] = pc;
                self.die(soc, format!("unimplemented instruction {:04x} {:04x} ({:?}) in {}", h.0, h.1, o.k, soc.sym(pc)));
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::soc::Params;

    /// Run machine code from SRAM until it reaches its end; returns the cycles
    /// taken. r9 points to data in another group of banks.
    fn run(code: &[u16]) -> (u64, Cpu) {
        let mut soc = Soc::new(Params::default());
        for (i, h) in code.iter().enumerate() {
            let a = 0x2000_0000 + i as u32 / 2 * 4;
            let old = soc.ram_peek32(a);
            soc.ram_poke32(a, if i % 2 == 0 { *h as u32 } else { old | (*h as u32) << 16 });
        }
        let mut c = Cpu::new(0);
        c.start(0, 0x2007_0000, 0x2000_0001, 1000);
        c.cpacr = 0xf << 20;
        c.r[9] = 0x2004_0010;
        let end = 0x2000_0000 + code.len() as u32 * 2;
        for _ in 0..10_000 {
            if c.r[15] == end { return (c.t - 1000, c) }
            c.step(&mut soc);
            assert!(c.fault.is_none(), "{}", c.fault.unwrap());
        }
        panic!("did not reach the end");
    }

    /// The worked examples and rules of the RP2350 datasheet, 3.7.4.9.
    #[test]
    fn datasheet_cycle_counts() {
        let cases: &[(&str, &[u16], u64)] = &[
        // nop; movs r5,#100; 1: subs r5,r5,#1; bne 1b  -- p131; the leading NOP only aligns it and is free
        ("delay_loop_aligned", &[0xbf00, 0x2564, 0x3d01, 0xd1fd], 299),
        // movs r5,#100; 1: subs r5,r5,#1; bne 1b  -- p131
        ("delay_loop_unaligned", &[0x2564, 0x3d01, 0xd1fd, 0xbf00], 300),
        // movs r5,#100; 1: subs r5,r5,#1; mov r1,r2; bne 1b  -- p131-132
        ("delay_loop_filled", &[0x2564, 0x3d01, 0x4611, 0xd1fc], 300),
        // mla r0,r1,r2,r3; mla r3,r1,r2,r0; mla r0,r1,r2,r3; mla r3,r1,r2,r0  -- p129: one per cycle
        ("mla_chain", &[0xfb01, 0x3002, 0xfb01, 0x0302, 0xfb01, 0x3002, 0xfb01, 0x0302], 4),
        // umlal r0,r1,r4,r5; umlal r2,r3,r6,r7; umlal r0,r1,r4,r5; umlal r2,r3,r6,r7  -- p129
        ("umlal_chain", &[0xfbe4, 0x0105, 0xfbe6, 0x2307, 0xfbe4, 0x0105, 0xfbe6, 0x2307], 4),
        // add.w r2,r0,r1,lsl #23; mla r3,r4,r5,r2; mov r6,r3  -- p130: completes in 4 cycles
        ("add_mla_mov", &[0xeb00, 0x52c1, 0xfb04, 0x2305, 0x461e, 0xbf00], 4),
        // and.w r0,r1,r2,lsl #4; mov r3,r4  -- p129: no penalty
        ("shift_no_use", &[0xea01, 0x1002, 0x4623, 0xbf00], 2),
        // and.w r0,r1,r2,lsl #4; mov r3,r0  -- p129: penalty
        ("shift_use", &[0xea01, 0x1002, 0x4603, 0xbf00], 3),
        // ands.w r0,r1,r2,lsl #4; mov r3,r4  -- p129: penalty
        ("shift_flags", &[0xea11, 0x1002, 0x4623, 0xbf00], 3),
        // add.w r0,r1,r2,lsl #3; mov r3,r0  -- p129: LSL #0-3 are simple
        ("shift_simple", &[0xeb01, 0x00c2, 0x4603, 0xbf00], 2),
        // ldr r0,[r9]; add.w r1,r0,r2  -- p128: penalty
        ("load_use", &[0xf8d9, 0x0000, 0xeb00, 0x0102], 3),
        // ldr r0,[r9]; add.w r1,r3,r2  -- p128
        ("load_no_use", &[0xf8d9, 0x0000, 0xeb03, 0x0102], 2),
        // ldmia.w r9,{r0-r3}; add.w r5,r3,r4  -- p130: last register is late
        ("ldm_last", &[0xe899, 0x000f, 0xeb03, 0x0504], 6),
        // ldmia.w r9,{r0-r3}; add.w r5,r0,r4  -- p130
        ("ldm_first", &[0xe899, 0x000f, 0xeb00, 0x0504], 5),
        // stmia.w r9,{r0-r3}; add.w r5,r0,r4  -- p130: one cycle per register
        ("stm", &[0xe889, 0x000f, 0xeb00, 0x0504], 5),
        // ldr.w r0,[r9]; str.w r0,[r9,#8]  -- p130: stored data is no source operand
        ("store_data_late", &[0xf8d9, 0x0000, 0xf8c9, 0x0008], 2),
        // vadd.f32 s0,s0,s2; vadd.f32 s0,s0,s3; vadd.f32 s0,s0,s4; vadd.f32 s0,s0,s5  -- p132: two cycles each; the last result is not waited for
        ("vadd_chain", &[0xee30, 0x0a01, 0xee30, 0x0a21, 0xee30, 0x0a02, 0xee30, 0x0a22], 7),
        // vadd.f32 s0,s0,s2; vadd.f32 s1,s1,s3; vadd.f32 s0,s0,s4; vadd.f32 s1,s1,s5  -- p133: one per cycle
        ("vadd_interleaved", &[0xee30, 0x0a01, 0xee70, 0x0aa1, 0xee30, 0x0a02, 0xee70, 0x0aa2], 4),
        // vfma.f32 s0,s2,s3; vfma.f32 s0,s4,s5; vfma.f32 s0,s6,s7; vadd.f32 s8,s9,s10  -- p133: every three cycles
        ("vfma_chain", &[0xeea1, 0x0a21, 0xeea2, 0x0a22, 0xeea3, 0x0a23, 0xee34, 0x4a85], 10),
        // vdiv.f32 s0,s1,s2; add.w r0,r1,r2; add.w r0,r1,r2; vadd.f32 s4,s5,s6  -- p133: the FPU is busy for 14, the core is not
        ("vdiv_overlap", &[0xee80, 0x0a81, 0xeb01, 0x0002, 0xeb01, 0x0002, 0xee32, 0x2a83], 15),
        // vdiv.f32 s0,s1,s2; vadd.f32 s4,s0,s6  -- p133: plus one cycle of result delay
        ("vdiv_use", &[0xee80, 0x0a81, 0xee30, 0x2a03], 16),
        // movs r1,#1; movs r2,#100; udiv r0,r1,r2; mov.w r3,r4  -- p130: quotient 0 takes 2
        ("udiv_small", &[0x2101, 0x2264, 0xfbb1, 0xf0f2, 0xea4f, 0x0304], 5),
        // mov.w r1,#256; movs r2,#1; udiv r0,r1,r2; mov.w r3,r4  -- p130: 4 + 8/4
        ("udiv_n8", &[0xf44f, 0x7180, 0x2201, 0xfbb1, 0xf0f2, 0xea4f, 0x0304, 0xbf00], 9),
        // mov.w r1,#256; movs r2,#1; udiv r0,r1,r2; mov.w r3,r0  -- p130: plus result delay
        ("udiv_use", &[0xf44f, 0x7180, 0x2201, 0xfbb1, 0xf0f2, 0xea4f, 0x0300, 0xbf00], 10),
        // movs r0,#1; nop; nop; nop; nop; nop  -- p132: like branches not taken, alternately 0 and 1
        ("nops", &[0x2001, 0xbf00, 0xbf00, 0xbf00, 0xbf00, 0xbf00], 3),
        // movs r0,#1; cmp r0,#2; itt eq; addeq r1,r1,#1; addeq r1,r1,#1  -- p132: IT before a 16-bit instruction is free, failed ones take 1
        ("it_fail", &[0x2001, 0x2802, 0xbf04, 0x3101, 0x3101, 0xbf00], 4),
        // bl 1f; b.w 2f; 1: bx lr; 2:  -- p131: 2 + 2 + 2; folding after a taken branch is not assumed
        ("bl_bx", &[0xf000, 0xf802, 0xf000, 0xb801, 0x4770, 0xbf00], 6),
        // push {r4,lr}; add r3,pc,#8; adds r3,#1; str r3,[sp,#4]; pop {r4,pc}; nop; nop; nop  -- p131: 2+1+1+1, a load of 2 registers plus 3, two NOPs
        ("pop_pc", &[0xb510, 0xa302, 0x3301, 0x9301, 0xbd10, 0xbf00, 0xbf00, 0xbf00], 11),
        // b 1f; nop; nop; 1: add.w r0,r0,#1  -- p131: U = 1
        ("unaligned_target", &[0xe001, 0xbf00, 0xbf00, 0xf100, 0x0001, 0xbf00], 4),
        // vcmp.f32 s0,s1; vmrs apsr_nzcv,fpscr  -- flags are a late result
        ("vmrs", &[0xeeb4, 0x0a60, 0xeef1, 0xfa10], 3),
        ];
        let mut bad = vec![];
        for (name, code, want) in cases {
            // padding to a whole word is not part of the example
            let n = if code.last() == Some(&0xbf00) && !name.starts_with("nops") && *name != "pop_pc" { code.len() - 1 } else { code.len() };
            let got = run(&code[..n]).0;
            if got != *want { bad.push(format!("{}: {} cycles, datasheet says {}", name, got, want)) }
        }
        assert!(bad.is_empty(), "\n{}", bad.join("\n"));
    }
}
