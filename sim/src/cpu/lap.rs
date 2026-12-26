//! Replay of waiting loops.
//!
//! Most of the time the firmware waits for the next frame in a loop that does
//! the same thing hundreds of thousands of times. Interpreting every round is
//! what makes the simulator slow, so a round ("lap") that ends in exactly the
//! state it began in is recorded and played back.
//!
//! Playing back changes no result. Before each instruction the same things are
//! checked as in `step`: pending interrupts, lost bus slots, and whether its
//! fetches still hit the cache and wait as long for the bus. Its load really
//! happens.
//! At the first difference the registers are put back as they were before (or
//! after) that instruction and the interpreter carries on from there.
//! `picogpu-sim replay` compares both ways of running.

use super::*;

/// Longest lap worth recording, in instructions, and most fetches in one.
const MAX: usize = 48;
const FETCHES: usize = 6;

/// What the instructions of a lap can change. Times are relative to the start
/// of the instruction, so that laps can be compared.
#[derive(Clone, Copy)]
struct Mark {
    r: [u32; 16],
    late: u16,
    bits: u16,
    fnext: u32,
    fcur: u32,
    fw: [i64; 4],
    ibus: i64,
    fcur_t: i64,
}

impl PartialEq for Mark {
    fn eq(&self, o: &Mark) -> bool {
        // fetched words that are already there count the same, however old
        let there = |m: &Mark| m.fw.map(|x| x.max(0));
        (self.r, self.late, self.bits, self.fnext, self.fcur, self.ibus, self.fcur_t) == (o.r, o.late, o.bits, o.fnext, o.fcur, o.ibus, o.fcur_t) && there(self) == there(o)
    }
}

#[derive(Clone, Copy, Default)]
struct Load { addr: u32, sz: u8, rd: u8, at: u32, v: u32, w: u32 }

#[derive(Clone, Copy, Default)]
struct Step {
    pc: u32,
    cy: u32,
    fetches: u8,
    /// Is there a load, and has it been seen?
    loads: bool,
    done: bool,
    /// Address, time and wait states; a loop can be in its own way.
    fetch: [(u32, i32, u32); FETCHES],
    load: Load,
    /// Registers read, and registers read or written.
    src: u16,
    regs: u16,
}

/// Loops that were tried: rounds to let pass before the next attempt.
#[derive(Clone, Copy, Default)]
struct Seen { pc: u32, wait: u16, fails: u8 }

pub(super) struct Lap {
    /// Playing back; the registers in `Cpu` are out of date meanwhile.
    pub on: bool,
    /// Recording.
    pub rec: bool,
    /// `steps` is a complete lap.
    valid: bool,
    at: usize,
    head: u32,
    steps: Vec<Step>,
    marks: Vec<Mark>,
    seen: [Seen; 64],
}

impl Default for Lap {
    fn default() -> Lap { Lap { on: false, rec: false, valid: false, at: 0, head: 0, steps: vec![], marks: vec![], seen: [Seen::default(); 64] } }
}

impl Lap {
    /// Not a lap that can be repeated: try again later, less and less often.
    fn fail(&mut self) {
        self.rec = false;
        self.valid = false;
        let s = &mut self.seen[(self.head >> 1 & 63) as usize];
        s.fails = (s.fails + 1).min(10);
        s.wait = 1 << s.fails;
    }

    pub fn fetched(&mut self, a: u32, at: i64, wait: u32) {
        let Some(s) = self.steps.last_mut() else { return };
        if a >> 26 != 4 || s.fetches as usize == FETCHES { return self.fail() }
        s.fetch[s.fetches as usize] = (a, at as i32, wait);
        s.fetches += 1;
    }

    pub fn loaded(&mut self, addr: u32, sz: u8, at: u32, v: u32, w: u32) {
        let Some(s) = self.steps.last_mut() else { return };
        s.load = Load { addr, sz, rd: s.load.rd, at, v, w };
        s.done = true;
    }

    pub fn finished(&mut self, cy: u32) {
        let Some(s) = self.steps.last_mut() else { return };
        s.cy = cy;
        if s.loads != s.done { self.fail() }
    }
}

impl Cpu {
    fn mark(&self) -> Mark {
        let rel = |x: u64| x as i64 - self.t as i64;
        Mark {
            r: self.r, late: self.late, fnext: self.fnext, fcur: self.fcur,
            bits: self.n as u16 | (self.z as u16) << 1 | (self.c as u16) << 2 | (self.v as u16) << 3 | (self.prev16 as u16) << 4 | (self.prev_free as u16) << 5
                | (self.prev_sets as u16) << 6 | (self.prev_stack as u16) << 7 | (self.paired as u16) << 8,
            fw: self.fw.map(rel), ibus: rel(self.ibus), fcur_t: rel(self.fcur_t),
        }
    }

    /// Stop playing back before instruction `k`, which starts now.
    fn leave(&mut self, k: usize) {
        let m = self.lap.marks[k];
        let abs = |x: i64| (self.t as i64 + x) as u64;
        (self.ibus, self.fcur_t) = (abs(m.ibus), abs(m.fcur_t));
        self.fw = m.fw.map(abs);
        (self.r, self.late, self.fnext, self.fcur) = (m.r, m.late, m.fnext, m.fcur);
        let b = |i: u16| m.bits >> i & 1 != 0;
        (self.n, self.z, self.c, self.v) = (b(0), b(1), b(2), b(3));
        (self.prev16, self.prev_free, self.prev_sets, self.prev_stack, self.paired) = (b(4), b(5), b(6), b(7), b(8));
        self.lap.on = false;
    }

    /// Bring the registers up to date for a look from outside.
    pub fn settle(&mut self) { if self.lap.on { self.leave(self.lap.at) } }

    pub fn replaying(&self) -> bool { self.lap.on }

    /// A backward branch to the current address was taken.
    pub(super) fn head(&mut self) {
        let pc = self.r[15];
        // Memory protection and stack limits are not checked while playing back.
        if self.npriv || self.mpu_ctrl != 0 || self.control_spsel || self.msplim != 0 || self.tm.scale_pct != 0 || self.prof.is_some() { self.lap.rec = false; return }
        if self.lap.rec {
            // an inner loop is part of the lap
            if pc != self.lap.head { return }
            self.lap.rec = false;
            if self.lap.marks.is_empty() || self.mark() != self.lap.marks[0] { return self.lap.fail() }
            self.lap.seen[(pc >> 1 & 63) as usize].fails = 0;
            (self.lap.valid, self.lap.on, self.lap.at) = (true, true, 0);
            return;
        }
        if self.lap.valid && pc == self.lap.head {
            if self.mark() == self.lap.marks[0] { (self.lap.on, self.lap.at) = (true, 0) } else { self.record(pc) }
            return;
        }
        let s = &mut self.lap.seen[(pc >> 1 & 63) as usize];
        if s.pc != pc { *s = Seen { pc, wait: 1, fails: 0 } }
        else if s.wait > 0 { s.wait -= 1 }
        else { self.record(pc) }
    }

    fn record(&mut self, pc: u32) {
        self.lap.valid = false;
        self.lap.head = pc;
        self.lap.steps.clear();
        self.lap.marks.clear();
        self.lap.rec = true;
    }

    /// While recording: the interpreter is about to execute `o`.
    #[cold]
    pub(super) fn note(&mut self, pc: u32, o: &Op, owed: u32) {
        let loads = matches!(o.k, K::LdI | K::LdR | K::LdLit);
        let ok = match o.k {
            K::LdI | K::LdR | K::LdLit | K::MovI | K::MovR | K::AddI | K::SubI | K::AddR | K::SubR | K::ShI | K::Adr | K::MovT | K::Ext | K::Ubfx => o.rd < 13,
            K::AluI | K::AluR | K::AluRS => o.rd < 13 || o.rd == 15, // 15: only sets flags
            K::Bx => self.r[o.rm as usize] >> 28 == 1,
            K::CmpI | K::CmpR | K::B | K::Bcc | K::Bl | K::Cbz | K::Cbnz | K::Nop | K::Dmb => true,
            _ => false,
        };
        if !ok || owed != 0 || pc >> 26 != 4 || self.lap.steps.len() == MAX { return self.lap.fail() }
        let dst = match o.k { K::Bl => 1 << 14, K::CmpI | K::CmpR | K::B | K::Bcc | K::Bx | K::Cbz | K::Cbnz | K::Nop | K::Dmb => 0, _ => 1u16 << o.rd };
        let m = self.mark();
        self.lap.marks.push(m);
        self.lap.steps.push(Step { pc, loads, load: Load { rd: o.rd, ..Default::default() }, src: o.src, regs: o.src | dst, ..Default::default() });
    }

    /// Play back until `lim` or the next event. False: something is different,
    /// interpret the next instruction.
    pub fn replay(&mut self, soc: &mut Soc, lim: u64) -> bool {
        let (id, mut k, mut t) = (self.id, self.lap.at, self.t);
        self.latch(soc.irq_lines[id], std::mem::take(&mut soc.irq_edges[id]));
        if self.irq_candidate() || self.pend_sv || self.pend_st || t >= self.syst_next || soc.owed[id] != 0 || soc.core_first(id) {
            self.leave(k);
            return false;
        }
        // Until then nothing can interfere, except through a load.
        let stop = soc.next_ev.min(self.syst_next).min(lim.saturating_add(1));
        let n = self.lap.steps.len();
        loop {
            soc.now = t;
            let s = &self.lap.steps[k];
            if !soc.fetch_again(id, &s.fetch[..s.fetches as usize], t) {
                self.t = t;
                self.leave(k);
                return false;
            }
            self.trace[self.tpos & 63] = s.pc;
            self.tpos = (self.tpos + 1) & 63;
            self.instrs += 1;
            let start = t;
            t += s.cy as u64;
            if s.loads {
                let l = &s.load;
                let (v, w) = soc.read(id, l.addr, l.sz, start + l.at as u64);
                if v != l.v || w != l.w || soc.bus_err {
                    self.t = t;
                    self.changed(soc, k, v, w);
                    return true;
                }
                // reading a peripheral lets it catch up first
                if l.addr >> 28 > 2 { k += 1; break }
            }
            k += 1;
            if k == n { k = 0 }
            if t >= stop { break }
        }
        self.t = t;
        self.lap.at = if k == n { 0 } else { k };
        true
    }

    /// The load of instruction `k` returned something else, or took longer.
    #[cold]
    fn changed(&mut self, soc: &mut Soc, k: usize, v: u32, w: u32) {
        let Step { pc, load: l, src, .. } = self.lap.steps[k];
        self.leave((k + 1) % self.lap.steps.len());
        self.r[l.rd as usize] = v;
        self.t = self.t + w as u64 - l.w as u64;
        if soc.bus_err {
            soc.bus_err = false;
            self.fault(5, PRECISERR | BFARVALID, l.addr);
            return self.take_trap(soc, pc);
        }
        // Typically a timer that moved on. If no instruction up to here cares
        // for the old value, only the rest of the lap has to be recorded again.
        let before = self.lap.steps[..k].iter().fold(src, |a, s| a | s.regs);
        if w == l.w && before >> l.rd & 1 == 0 {
            self.lap.steps.truncate(k + 1);
            self.lap.marks.truncate(k + 1);
            self.lap.steps[k].load.v = v;
            for m in &mut self.lap.marks { m.r[l.rd as usize] = v }
            (self.lap.valid, self.lap.rec) = (false, true);
        }
    }
}
