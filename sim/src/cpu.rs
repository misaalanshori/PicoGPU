//! Cortex-M33 core: executes decoded ops, NVIC, exceptions, cycle accounting.
//!
//! Arm does not publish a full M33 cycle table, so costs here are deliberately
//! on the slow side of measured behaviour (no dual issue, 3-cycle taken
//! branches, 2-cycle loads). `Timing::scale_pct` slows a core further for
//! margin sweeps.

use crate::decode::*;
use crate::soc::Soc;

pub const NEVER: u64 = u64::MAX;
const EXC_RETURN_MASK: u32 = 0xffff_ff80;

#[derive(Clone, Copy)]
pub struct Timing {
    pub branch: u32,
    pub load: u32,
    pub irq_entry: u32,
    pub irq_exit: u32,
    /// Extra percentage added to every instruction (0 = nominal).
    pub scale_pct: u32,
}

impl Default for Timing {
    fn default() -> Self {
        Timing { branch: 3, load: 2, irq_entry: 14, irq_exit: 12, scale_pct: 0 }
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
    pub halted: bool, // held in bootrom / reset
    pub t: u64,       // cycle at which the next instruction starts
    pub tm: Timing,
    frac: u32,
    last_line: u32,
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
    pub sys_count: [u64; 2],
    /// CONTROL.nPRIV and the MPU (Armv8-M, 8 regions).
    npriv: bool,
    mpu_ctrl: u32,
    mpu_rnr: u32,
    mpu: [(u32, u32); 8], // RBAR, RLAR
    /// Synchronous exception raised by the current instruction (number, address).
    trap: Option<(u32, u32)>,
    pub faults: u64, // handled script faults
    pub fault_log: Vec<String>,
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
            sleeping: false, halted: true, t: NEVER, tm: Timing::default(), frac: 0, last_line: !0,
            sysregs: Default::default(), instrs: 0, irq_count: [0; 64], isr_cyc: [0; 64], isr_max: [0; 64], isr_t0: vec![], fault: None, cyccnt_base: 0,
            trace: [0; 64], tpos: 0, idle_cycles: 0, sleep_from: 0, sp_min: !0,
            psplim: 0, psp_room: !0, pend_sv: false, pend_st: false, shpr3: 0, syst_csr: 0, syst_rvr: 0, syst_next: NEVER, sys_count: [0; 2],
            npriv: false, mpu_ctrl: 0, mpu_rnr: 0, mpu: [(0, 0); 8], trap: None, faults: 0, fault_log: vec![], prof: None,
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
    }

    fn xpsr(&self) -> u32 {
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
        let mut p = 256;
        for a in &self.active_stack {
            p = p.min(a.1 as i32);
        }
        if self.basepri != 0 { p = p.min(self.basepri as i32) }
        if self.primask { p = p.min(0) }
        if self.faultmask { p = p.min(-1) }
        p
    }

    /// Highest-priority pending, enabled, not-active interrupt that may preempt.
    #[inline(always)]
    pub fn irq_candidate(&self, lines: u64) -> bool {
        ((lines | self.nvic_pend) & self.nvic_en & !self.nvic_active) != 0
    }

    /// Exception number to take now, if any. Lowest priority value first, then
    /// lowest number.
    fn pick(&self, lines: u64) -> Option<u32> {
        let mut p = (lines | self.nvic_pend) & self.nvic_en & !self.nvic_active;
        let cur = self.cur_prio();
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

    fn enter(&mut self, soc: &mut Soc, exc: u32) {
        let fp = self.fpca;
        let frame = if fp { 26 } else { 8 };
        let mut sp = self.r[13] - frame * 4;
        let align = sp & 4 != 0;
        sp &= !7;
        let x = self.xpsr() | (align as u32) << 9;
        let regs = [self.r[0], self.r[1], self.r[2], self.r[3], self.r[12], self.r[14], self.r[15], x];
        for (i, v) in regs.iter().enumerate() {
            soc.ram_poke32(sp + i as u32 * 4, *v);
        }
        if fp {
            // Lazy stacking: hardware reserves the space and fills it only if the
            // handler uses FP. We store eagerly (same result) but charge nothing.
            for i in 0..16 {
                soc.ram_poke32(sp + 32 + i * 4, self.s[i as usize]);
            }
            soc.ram_poke32(sp + 96, self.fpscr);
        }
        let thread = self.active_stack.is_empty();
        if self.control_spsel && thread { self.check_psp(soc, sp) }
        let mut lr = 0xffff_ffe1u32 | (!fp as u32) << 4 | (thread as u32) << 3;
        if self.control_spsel && thread {
            lr |= 4;
            std::mem::swap(&mut self.other_sp, &mut sp);
            self.control_spsel = false;
        }
        self.r[13] = sp;
        self.r[14] = lr;
        self.fpca = false;
        self.it = 0;
        self.ipsr = exc;
        let prio = match exc {
            4..=7 => { self.faults += 1; 0 }
            11 => 0,
            14 => { self.pend_sv = false; self.sys_count[0] += 1; (self.shpr3 >> 16) as u8 }
            15 => { self.pend_st = false; self.sys_count[1] += 1; (self.shpr3 >> 24) as u8 }
            _ => {
                let irq = (exc - 16) as usize;
                self.nvic_pend &= !(1u64 << irq);
                self.nvic_active |= 1u64 << irq;
                self.irq_count[irq] += 1;
                self.prio[irq]
            }
        };
        self.active_stack.push((exc, prio));
        let (vec, lat) = soc.read(self.id, self.vtor + exc * 4, SZ_W, self.t);
        self.r[15] = vec & !1;
        self.last_line = !0;
        self.isr_t0.push(self.t);
        self.t += (self.tm.irq_entry + lat) as u64;
        self.event = true;
        soc.excl[self.id] = None;
    }

    fn exc_return(&mut self, soc: &mut Soc, lr: u32) {
        let (exc, _) = self.active_stack.pop().expect("exception return with no active exception");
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
        }
        self.fpca = fp;
        self.set_xpsr(x);
        self.ipsr = self.active_stack.last().map_or(0, |a| a.0);
        self.r[13] = sp + if fp { 104 } else { 32 } + if x >> 9 & 1 != 0 { 4 } else { 0 };
        self.last_line = !0;
        self.t += self.tm.irq_exit as u64;
        self.event = true;
        self.faultmask = false;
        soc.excl[self.id] = None;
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
        if !ok && self.trap.is_none() { self.trap = Some((4, a)) }
        ok
    }

    /// Scripts have a stack limit; crossing it is a fault on the real chip.
    #[inline(always)]
    fn check_psp(&mut self, soc: &Soc, sp: u32) {
        let room = sp.wrapping_sub(self.psplim);
        if sp < self.psplim { self.die(soc, format!("script stack overflow: sp {:#x}, limit {:#x}", sp, self.psplim)) }
        else if self.psplim != 0 && room < self.psp_room { self.psp_room = room }
    }

    fn ppb_read(&mut self, a: u32, lines: u64) -> u32 {
        let half = |v: u64, i: u32| (v >> ((i & 1) * 32)) as u32;
        match a & 0xffff {
            0x1004 => (self.t - self.cyccnt_base) as u32,
            0xe004 => 1,
            0xe010 => self.syst_csr,
            0xe014 => self.syst_rvr,
            0xe018 => if self.syst_next == NEVER { 0 } else { self.syst_next.saturating_sub(self.t) as u32 },
            0xe100..=0xe104 | 0xe180..=0xe184 => half(self.nvic_en, (a & 7) >> 2),
            0xe200..=0xe204 | 0xe280..=0xe284 => half(self.nvic_pend | lines, (a & 7) >> 2),
            0xe300..=0xe304 => half(self.nvic_active, (a & 7) >> 2),
            0xe400..=0xe43c => { let i = (a & 0x3f) as usize; u32::from_le_bytes(self.prio[i..i + 4].try_into().unwrap()) }
            0xed00 => 0x411f_d210,
            0xed04 => self.ipsr | (self.pend_sv as u32) << 28 | (self.pend_st as u32) << 26,
            0xed08 => self.vtor,
            0xed20 => self.shpr3,
            0xed90 => 8 << 8,
            0xed94 => self.mpu_ctrl,
            0xed98 => self.mpu_rnr,
            0xed9c => self.mpu[self.mpu_rnr as usize].0,
            0xeda0 => self.mpu[self.mpu_rnr as usize].1,
            _ => *self.sysregs.get(&a).unwrap_or(&0),
        }
    }

    fn ppb_write(&mut self, a: u32, sz: u8, v: u32) {
        let set = |r: u64, i: u32, v: u32| r | (v as u64) << ((i & 1) * 32);
        let clr = |r: u64, i: u32, v: u32| r & !((v as u64) << ((i & 1) * 32));
        let i = (a & 7) >> 2;
        match a & 0xffff {
            0x1004 => self.cyccnt_base = self.t - v as u64,
            0xe100..=0xe107 => self.nvic_en = set(self.nvic_en, i, v),
            0xe180..=0xe187 => self.nvic_en = clr(self.nvic_en, i, v),
            0xe200..=0xe207 => self.nvic_pend = set(self.nvic_pend, i, v),
            0xe280..=0xe287 => self.nvic_pend = clr(self.nvic_pend, i, v),
            0xe400..=0xe43f => {
                let k = (a & 0x3f) as usize;
                if sz == SZ_W { self.prio[k & !3..(k & !3) + 4].copy_from_slice(&(v & 0xf0f0_f0f0).to_le_bytes()) }
                else { self.prio[k] = v as u8 & 0xf0 }
            }
            0xe010 => {
                if v & 1 != 0 && self.syst_csr & 1 == 0 { self.syst_next = self.t + self.syst_rvr as u64 + 1 }
                if v & 1 == 0 { self.syst_next = NEVER }
                self.syst_csr = v & 7;
            }
            0xe014 => self.syst_rvr = v & 0xff_ffff,
            0xe018 => if self.syst_next != NEVER { self.syst_next = self.t + self.syst_rvr as u64 + 1 },
            0xed04 => {
                if v >> 28 & 1 != 0 { self.pend_sv = true }
                if v >> 27 & 1 != 0 { self.pend_sv = false }
                if v >> 26 & 1 != 0 { self.pend_st = true }
                if v >> 25 & 1 != 0 { self.pend_st = false }
            }
            0xed08 => self.vtor = v,
            0xed94 => self.mpu_ctrl = v & 7,
            0xed98 => self.mpu_rnr = v & 7,
            0xed9c => self.mpu[self.mpu_rnr as usize].0 = v,
            0xeda0 => self.mpu[self.mpu_rnr as usize].1 = v & !16,
            0xed20..=0xed23 => {
                let sh = (a & 3) * 8;
                let m = if sz == SZ_W { !0 } else { 0xffu32 << sh };
                self.shpr3 = (self.shpr3 & !m | v << sh & m) & 0xf0f0_00f0;
            }
            _ => { self.sysregs.insert(a & !3, v); }
        }
    }

    pub fn wake(&mut self, t: u64) {
        if self.sleeping {
            self.sleeping = false;
            let w = t.max(self.sleep_from);
            self.idle_cycles += w - self.sleep_from;
            self.t = w + 4;
        }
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

    #[inline(always)]
    fn branch(&mut self, soc: &mut Soc, to: u32, cy: &mut u32) {
        if to & EXC_RETURN_MASK == EXC_RETURN_MASK && !self.active_stack.is_empty() {
            self.exc_return(soc, to);
            return;
        }
        self.r[15] = to & !1;
        *cy += self.tm.branch - 1;
    }

    /// Execute one instruction (or take one interrupt).
    #[inline]
    pub fn step(&mut self, soc: &mut Soc) {
        let lines = soc.irq_lines[self.id];
        if self.t >= self.syst_next {
            self.syst_next += self.syst_rvr as u64 + 1;
            if self.syst_csr & 2 != 0 { self.pend_st = true }
        }
        if self.irq_candidate(lines) || self.pend_sv || self.pend_st {
            if let Some(e) = self.pick(lines) {
                self.enter(soc, e);
                return;
            }
        }
        let pc = self.r[15];
        if pc < 0x8000 {
            soc.rom_call(self);
            return;
        }
        let mut cy = 1u32;
        if self.npriv && self.ipsr == 0 && !self.allowed(soc, pc, 2) { return self.take_trap(soc, pc) }
        // Instruction fetch. Flash is fetched through the XIP cache in 8-byte lines.
        let line = pc >> 3;
        if line != self.last_line {
            self.last_line = line;
            cy += soc.fetch_cost(self.id, pc, self.t);
        }
        let o = *soc.op_at(pc);
        let o = if o.k == K::None {
            let h1 = soc.fetch16(pc);
            let h2 = if is32(h1) { soc.fetch16(pc + 2) } else { 0 };
            let d = decode(h1, h2, pc);
            soc.put_op(pc, d);
            d
        } else {
            o
        };
        if o.len == 4 && (pc + 2) >> 3 != line {
            self.last_line = (pc + 2) >> 3;
            cy += soc.fetch_cost(self.id, pc + 2, self.t + cy as u64);
        }
        self.trace[self.tpos & 63] = pc;
        self.tpos = (self.tpos + 1) & 63;
        self.instrs += 1;
        self.r[15] = pc + o.len as u32;
        if self.control_spsel { self.check_psp(soc, self.r[13]) }
        else if self.r[13] < self.sp_min { self.sp_min = self.r[13] }
        let in_it = self.it & 15 != 0;
        if in_it {
            let c = self.it >> 4;
            self.it = if self.it & 7 == 0 { 0 } else { self.it & 0xe0 | (self.it << 1) & 0x1f };
            if !self.cond(c) {
                self.finish(cy);
                return;
            }
        }
        let fetch = cy - 1;
        let fp = self.fpca;
        self.exec(soc, &o, pc, in_it, &mut cy);
        if self.fpca && !fp && self.sysregs.get(&0xe000_ed88).copied().unwrap_or(0) >> 20 & 3 != 3 {
            self.die(soc, "FPU used but not enabled on this core".into());
        }
        if let Some(p) = &mut self.prof { let e = p.entry(pc & !15).or_default(); e.0 += cy as u64; e.1 += fetch as u64 }
        self.finish(cy);
        if self.trap.is_some() { self.take_trap(soc, pc) }
    }

    /// Enter the handler for a fault or SVC raised by the instruction at pc.
    #[cold]
    fn take_trap(&mut self, soc: &mut Soc, pc: u32) {
        let (exc, addr) = self.trap.take().unwrap();
        if exc != 11 {
            let enabled = self.sysregs.get(&0xe000_ed24).copied().unwrap_or(0) >> 16 & 7 == 7;
            if !self.npriv || self.ipsr != 0 || !enabled {
                self.r[15] = pc;
                return self.die(soc, format!("memory protection fault at {:#010x} in firmware code", addr));
            }
            self.r[15] = pc;
            if self.fault_log.len() < 20 { self.fault_log.push(format!("core{} {} accessed {:#010x}", self.id, soc.sym(pc), addr)) }
        }
        self.enter(soc, exc);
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

    #[inline(always)]
    fn ld(&mut self, soc: &mut Soc, addr: u32, sz: u8, cy: &mut u32) -> u32 {
        if (self.npriv || self.mpu_ctrl != 0) && !self.allowed(soc, addr, 0) { return 0 }
        if addr >= 0xe000_0000 {
            *cy += 1;
            let v = self.ppb_read(addr & !3, soc.irq_lines[self.id]);
            return match sz { SZ_W => v, SZ_B => v >> ((addr & 3) * 8) & 0xff, _ => v >> ((addr & 2) * 8) & 0xffff };
        }
        let (v, l) = soc.read(self.id, addr, sz, self.t + *cy as u64 - 1);
        *cy += self.tm.load - 1 + l;
        v
    }

    #[inline(always)]
    fn st(&mut self, soc: &mut Soc, addr: u32, sz: u8, v: u32, cy: &mut u32) {
        if (self.npriv || self.mpu_ctrl != 0) && !self.allowed(soc, addr, 1) { return }
        if addr >= 0xe000_0000 {
            self.ppb_write(addr, sz, v);
            return;
        }
        *cy += soc.write(self.id, addr, sz, v, self.t + *cy as u64 - 1);
    }

    #[inline(always)]
    fn load_reg(&mut self, soc: &mut Soc, rt: u8, v: u32, cy: &mut u32) {
        if rt == 15 { self.branch(soc, v, cy) } else { self.r[rt as usize] = v }
    }

    #[inline(always)]
    fn f(&self, i: u8) -> f32 {
        f32::from_bits(self.s[i as usize])
    }

    #[inline(always)]
    fn setf(&mut self, i: u8, v: f32) {
        self.s[i as usize] = if v.is_nan() { 0x7fc0_0000 } else { v.to_bits() };
        self.fpca = true;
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
                if rd == 15 { self.branch(soc, v, cy); return; }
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
                if rd == 15 { self.branch(soc, v, cy); return; }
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
                    let x = self.ld(soc, a, SZ_W, cy);
                    let y = self.ld(soc, a.wrapping_add(4), SZ_W, cy);
                    *cy -= self.tm.load - 1;
                    self.r[rd] = x;
                    self.r[o.ra as usize] = y;
                } else {
                    let (x, y) = (self.r[rd], self.r[o.ra as usize]);
                    self.st(soc, a, SZ_W, x, cy);
                    *cy += 1;
                    self.st(soc, a.wrapping_add(4), SZ_W, y, cy);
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
                    if (self.npriv || self.mpu_ctrl != 0) && !self.allowed(soc, a, 0) { return }
                    let (v, w) = soc.read(self.id, a, SZ_W, self.t + *cy as u64);
                    *cy += 1 + w;
                    a = a.wrapping_add(4);
                    if i == 15 { newpc = Some(v) } else { self.r[i] = v }
                }
                if let Some(p) = newpc { self.branch(soc, p, cy) }
            }
            K::Stm => {
                let cnt = o.imm.count_ones();
                let b = self.r[rn];
                let mut a = if o.sf & 2 != 0 { b.wrapping_sub(cnt * 4) } else { b };
                let wb = if o.sf & 2 != 0 { a } else { b.wrapping_add(cnt * 4) };
                let mut l = o.imm;
                while l != 0 {
                    let i = l.trailing_zeros() as usize;
                    l &= l - 1;
                    let v = self.r[i];
                    if (self.npriv || self.mpu_ctrl != 0) && !self.allowed(soc, a, 1) { return }
                    *cy += 1 + soc.write(self.id, a, SZ_W, v, self.t + *cy as u64);
                    a = a.wrapping_add(4);
                }
                if o.sf & 1 != 0 { self.r[rn] = wb }
            }
            K::LdEx => {
                let a = self.r[rn].wrapping_add(o.imm);
                let v = self.ld(soc, a, o.x, cy);
                soc.excl[self.id] = Some(a & !7);
                self.r[rd] = v;
            }
            K::StEx => {
                let a = self.r[rn].wrapping_add(o.imm);
                let ok = soc.excl[self.id] == Some(a & !7);
                soc.excl[self.id] = None;
                if ok { self.st(soc, a, o.x, self.r[rd], cy) }
                *cy += 1;
                self.r[o.ra as usize] = !ok as u32;
            }
            K::ClrEx => soc.excl[self.id] = None,
            K::B => self.branch(soc, o.imm, cy),
            K::Bcc => if self.cond(o.x) { self.branch(soc, o.imm, cy) },
            K::Bl => {
                self.r[14] = self.r[15] | 1;
                self.branch(soc, o.imm, cy);
            }
            K::Bx => { let t = rv!(rm); self.branch(soc, t, cy) }
            K::Blx => {
                let t = self.r[rm];
                self.r[14] = self.r[15] | 1;
                self.branch(soc, t, cy);
            }
            K::Cbz => if self.r[rn] == 0 { self.branch(soc, o.imm, cy) },
            K::Cbnz => if self.r[rn] != 0 { self.branch(soc, o.imm, cy) },
            K::Tbb | K::Tbh => {
                let b = rv!(rn);
                let i = self.r[rm];
                let v = if o.k == K::Tbb { self.ld(soc, b.wrapping_add(i), SZ_B, cy) } else { self.ld(soc, b.wrapping_add(i * 2), SZ_H, cy) };
                self.branch(soc, pc + 4 + v * 2, cy);
            }
            K::It => self.it = o.imm as u8,
            K::Nop => {}
            K::Wfe => {
                if self.event || self.syst_next != NEVER { self.event = false }
                else { self.sleeping = true; self.sleep_from = self.t + 1; self.t = NEVER; }
            }
            K::Wfi => {
                if !self.irq_candidate(soc.irq_lines[self.id]) {
                    self.sleeping = true; self.sleep_from = self.t + 1; self.t = NEVER;
                }
            }
            K::Sev => { soc.sev = true; self.event = true }
            K::Dmb => *cy += 2,
            K::Isb => { *cy += 3; self.last_line = !0 }
            K::Cps => {
                if o.imm & 2 != 0 { self.primask = o.sf == 1 }
                if o.imm & 1 != 0 { self.faultmask = o.sf == 1 }
            }
            K::Mrs => {
                self.r[rd] = match o.imm {
                    0..=7 => self.xpsr() & 0xf80f_01ff,
                    8 => if self.control_spsel { self.other_sp } else { self.r[13] },
                    9 => if self.control_spsel { self.r[13] } else { self.other_sp },
                    11 => self.psplim,
                    16 => self.primask as u32,
                    17 | 18 => self.basepri as u32,
                    19 => self.faultmask as u32,
                    20 => self.npriv as u32 | (self.control_spsel as u32) << 1 | (self.fpca as u32) << 2,
                    _ => 0,
                };
                *cy += 1;
            }
            K::Msr => {
                let v = self.r[rn];
                match o.imm {
                    0..=3 => { self.n = v >> 31 & 1 != 0; self.z = v >> 30 & 1 != 0; self.c = v >> 29 & 1 != 0; self.v = v >> 28 & 1 != 0; }
                    8 => if self.control_spsel { self.other_sp = v & !3 } else { self.r[13] = v & !3 },
                    9 => if self.control_spsel { self.r[13] = v & !3 } else { self.other_sp = v & !3 },
                    11 => self.psplim = v & !7,
                    16 => self.primask = v & 1 != 0,
                    17 => self.basepri = v as u8,
                    18 => if v != 0 && (self.basepri == 0 || (v as u8) < self.basepri) { self.basepri = v as u8 },
                    19 => self.faultmask = v & 1 != 0,
                    20 if self.npriv && self.ipsr == 0 => {} // ignored
                    20 => {
                        self.npriv = v & 1 != 0;
                        let s = v & 2 != 0;
                        if self.ipsr == 0 && s != self.control_spsel { self.control_spsel = s; std::mem::swap(&mut self.r[13], &mut self.other_sp) }
                    }
                    _ => {}
                }
                *cy += 1;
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
            K::Mla => { self.r[rd] = self.r[rn].wrapping_mul(self.r[rm]).wrapping_add(self.r[o.ra as usize]); *cy += 1 }
            K::Mls => { self.r[rd] = self.r[o.ra as usize].wrapping_sub(self.r[rn].wrapping_mul(self.r[rm])); *cy += 1 }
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
                *cy += 1;
            }
            K::Udiv | K::Sdiv => {
                let (a, b) = (self.r[rn], self.r[rm]);
                self.r[rd] = if b == 0 { 0 }
                    else if o.k == K::Udiv { a / b }
                    else { (a as i32).wrapping_div(b as i32) as u32 };
                *cy += 2 + (32 - (a.leading_zeros().min(b.leading_zeros()))) / 4;
            }
            K::SmulXY | K::SmulWY => {
                let b = if o.x >> (if o.k == K::SmulXY { 1 } else { 0 }) & 1 != 0 { self.r[rm] >> 16 } else { self.r[rm] } as i16 as i64;
                let p = if o.k == K::SmulXY {
                    (if o.x & 1 != 0 { self.r[rn] >> 16 } else { self.r[rn] }) as i16 as i64 * b
                } else {
                    (self.r[rn] as i32 as i64 * b) >> 16
                };
                self.r[rd] = (p as u32).wrapping_add(if o.ra == 15 { 0 } else { self.r[o.ra as usize] });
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
                let v = self.ld(soc, a, SZ_W, cy);
                self.s[rd] = v;
                if o.x == 1 { let w = self.ld(soc, a + 4, SZ_W, cy); self.s[rd + 1] = w }
                self.fpca = true;
            }
            K::VStr => {
                let a = self.r[rn].wrapping_add(o.imm);
                self.st(soc, a, SZ_W, self.s[rd], cy);
                if o.x == 1 { *cy += 1; self.st(soc, a + 4, SZ_W, self.s[rd + 1], cy) }
            }
            K::VLdm | K::VStm => {
                let b = self.r[rn];
                let db = o.sf & 2 != 0;
                let mut a = if db { b.wrapping_sub(o.imm * 4) } else { b };
                if o.sf & 1 != 0 { self.r[rn] = if db { a } else { b.wrapping_add(o.imm * 4) } }
                for i in 0..o.imm as usize {
                    if o.k == K::VLdm {
                        if (self.npriv || self.mpu_ctrl != 0) && !self.allowed(soc, a, 0) { return }
                        let (v, w) = soc.read(self.id, a, SZ_W, self.t + *cy as u64);
                        self.s[rd + i] = v;
                        *cy += 1 + w;
                    } else {
                        if (self.npriv || self.mpu_ctrl != 0) && !self.allowed(soc, a, 1) { return }
                        *cy += 1 + soc.write(self.id, a, SZ_W, self.s[rd + i], self.t + *cy as u64);
                    }
                    a = a.wrapping_add(4);
                }
                self.fpca = true;
            }
            K::VMovRS => { self.s[rm] = self.r[rd]; self.fpca = true }
            K::VMovSR => self.r[rd] = self.s[rm],
            K::VMov2RS => { self.s[rm] = self.r[rd]; self.s[rm + 1] = self.r[rn]; self.fpca = true; *cy += 1 }
            K::VMov2SR => { self.r[rd] = self.s[rm]; self.r[rn] = self.s[rm + 1]; *cy += 1 }
            K::VMrs => {
                if rd == 15 {
                    let f = self.fpscr;
                    self.n = f >> 31 & 1 != 0; self.z = f >> 30 & 1 != 0; self.c = f >> 29 & 1 != 0; self.v = f >> 28 & 1 != 0;
                } else { self.r[rd] = self.fpscr }
            }
            K::VMsr => self.fpscr = self.r[rd],
            K::VMovI => { self.s[rd] = o.imm; self.fpca = true }
            K::VMov => { self.s[rd] = self.s[rm]; self.fpca = true }
            K::VAbs => { self.s[rd] = self.s[rm] & 0x7fff_ffff; self.fpca = true }
            K::VNeg => { self.s[rd] = self.s[rm] ^ 0x8000_0000; self.fpca = true }
            K::VSqrt => { let v = self.f(o.rm).sqrt(); self.setf(o.rd, v); *cy += 13 }
            K::VAdd => { let v = self.f(o.rn) + self.f(o.rm); self.setf(o.rd, v) }
            K::VSub => { let v = self.f(o.rn) - self.f(o.rm); self.setf(o.rd, v) }
            K::VMul => { let v = self.f(o.rn) * self.f(o.rm); self.setf(o.rd, v) }
            K::VNmul => { let v = -(self.f(o.rn) * self.f(o.rm)); self.setf(o.rd, v) }
            K::VDiv => { let v = self.f(o.rn) / self.f(o.rm); self.setf(o.rd, v); *cy += 13 }
            K::VMla => { let v = self.f(o.rd) + self.f(o.rn) * self.f(o.rm); self.setf(o.rd, v); *cy += 2 }
            K::VMls => { let v = self.f(o.rd) - self.f(o.rn) * self.f(o.rm); self.setf(o.rd, v); *cy += 2 }
            K::VNmla => { let v = -self.f(o.rd) - self.f(o.rn) * self.f(o.rm); self.setf(o.rd, v); *cy += 2 }
            K::VNmls => { let v = -self.f(o.rd) + self.f(o.rn) * self.f(o.rm); self.setf(o.rd, v); *cy += 2 }
            K::VFma => { let v = self.f(o.rn).mul_add(self.f(o.rm), self.f(o.rd)); self.setf(o.rd, v); *cy += 2 }
            K::VFms => { let v = (-self.f(o.rn)).mul_add(self.f(o.rm), self.f(o.rd)); self.setf(o.rd, v); *cy += 2 }
            K::VFnma => { let v = (-self.f(o.rn)).mul_add(self.f(o.rm), -self.f(o.rd)); self.setf(o.rd, v); *cy += 2 }
            K::VFnms => { let v = self.f(o.rn).mul_add(self.f(o.rm), -self.f(o.rd)); self.setf(o.rd, v); *cy += 2 }
            K::VCmp | K::VCmpZ => {
                let a = self.f(o.rd);
                let b = if o.k == K::VCmpZ { 0.0 } else { self.f(o.rm) };
                let f = if a.is_nan() || b.is_nan() { 3 } else if a == b { 6 } else if a < b { 8 } else { 2 };
                self.fpscr = self.fpscr & 0x0fff_ffff | f << 28;
                self.fpca = true;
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
                self.fpca = true;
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
                self.fpca = true;
            }
            K::VSel => {
                let c = match o.x { 0 => self.z, 1 => self.v, 2 => self.n == self.v, _ => !self.z && self.n == self.v };
                self.s[rd] = if c { self.s[rn] } else { self.s[rm] };
            }
            K::VMaxNm => { let v = self.f(o.rn).max(self.f(o.rm)); self.setf(o.rd, v) }
            K::VMinNm => { let v = self.f(o.rn).min(self.f(o.rm)); self.setf(o.rd, v) }
            K::VRint => { let v = round_f(self.f(o.rm), o.x); self.setf(o.rd, v) }
            K::Gpioc => {
                let (a, b) = (self.r[rd], self.r[rn]);
                soc.gpioc(o.x, o.imm, a, if o.sf == 1 { Some(b) } else { None }, self.t);
            }
            K::CopNop => if o.x == 1 && rd != 15 { self.r[rd] = 0 },
            K::Svc => self.trap = Some((11, 0)),
            K::Bkpt => self.die(soc, format!("bkpt #{}", o.imm)),
            _ => {
                let h = (soc.fetch16(pc), soc.fetch16(pc + 2));
                self.r[15] = pc;
                self.die(soc, format!("unimplemented instruction {:04x} {:04x} ({:?}) in {}", h.0, h.1, o.k, soc.sym(pc)));
            }
        }
    }
}
