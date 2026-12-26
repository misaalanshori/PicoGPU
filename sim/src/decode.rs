//! Thumb / Thumb-2 (ARMv8-M Mainline + DSP + FPv5-SP) decoder.
//!
//! Instructions are decoded once into a compact `Op` and cached; `cpu.rs`
//! executes them. Anything not recognised decodes to `K::Undef`, which stops
//! the simulation loudly rather than silently doing the wrong thing.

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
#[repr(u8)]
pub enum K {
    None, // not decoded yet
    Undef,
    // data processing; `x` = Alu op
    AluI,  // rd = rn op imm            (imm2: 0 = carry unchanged, 1 = C:=0, 2 = C:=1)
    AluR,  // rd = rn op rm             (no shift)
    AluRS, // rd = rn op shift(rm, ra=type, imm=amount)
    MovI,
    MovR,
    AddI,
    SubI,
    AddR,
    SubR,
    CmpI,
    CmpR,
    ShI,  // rd = shift(rm, ra=type, imm)
    ShR,  // rd = shift(rn, ra=type, reg rm)
    Mvn32, // unused
    MovT,
    AddSpI,
    Adr,
    // loads / stores: x = size code, ra = second reg
    LdI,
    StI,
    LdR,
    StR,
    LdLit,
    LdWb, // imm = signed offset, sf: 1 = pre-index, 0 = post-index
    StWb,
    LdD,
    StD, // sf bit0 = P, bit1 = W
    Ldm,
    Stm, // imm = list, sf bit0 = writeback, bit1 = decrement-before
    LdEx,
    StEx, // x = size, sf bit0 = acquire/release
    ClrEx,
    // branches
    B,
    Bcc,
    Bl,
    Bx,
    Blx,
    Cbz,
    Cbnz,
    Tbb,
    Tbh,
    // hints / system
    It,
    Nop,
    Wfe,
    Wfi,
    Sev,
    Dmb,
    Isb,
    Cps, // imm = bits, sf = 1 disable
    Mrs,
    Msr,
    Svc,
    Bkpt,
    Tt,
    // extend / bitfield / misc
    Ext, // x: 0 sxtb 1 sxth 2 uxtb 3 uxth 4 sxtb16 5 uxtb16; ra = 15 none else add reg; imm = rot
    Ubfx,
    Sbfx,
    Bfi,
    Bfc,
    Clz,
    Rbit,
    Rev,
    Rev16,
    Revsh,
    Ssat,
    Usat,
    // multiply / divide
    Mul,
    Mla,
    Mls,
    Smull,
    Umull,
    Smlal,
    Umlal,
    Umaal,
    Udiv,
    Sdiv,
    SmulXY, // x bit0 = N top, bit1 = M top; ra=15 none
    SmulWY,
    Smmul,
    SimdAdd8, // x: 0 uadd8 1 usub8 2 sadd8 3 ssub8 4 uadd16 5 usub16 6 sadd16 7 ssub16 ; 8 uqadd8 9 uqsub8 10 uhadd8
    Sel,
    // FP single
    VLdr,
    VStr,
    VLdm,
    VStm,
    VMovRS, // core -> S
    VMovSR, // S -> core
    VMov2RS,
    VMov2SR,
    VMrs,
    VMsr,
    VMovI,
    VMov,
    VAbs,
    VNeg,
    VSqrt,
    VAdd,
    VSub,
    VMul,
    VNmul,
    VDiv,
    VMla,
    VMls,
    VNmla,
    VNmls,
    VFma,
    VFms,
    VFnma,
    VFnms,
    VCmp,
    VCmpZ,
    VCvtFromInt, // x = signed
    VCvtToInt,   // x bit0 signed, bit1 round-to-zero; imm = explicit rounding (0 none,1 A,2 N,3 P,4 M)
    VCvtFix,     // x bit0 unsigned, bit1 to-fixed, bit2 = 32-bit ; imm = fbits
    VSel,
    VMaxNm,
    VMinNm,
    VRint, // x: rounding 1 A 2 N 3 P 4 M 5 Z 6 current
    // coprocessors
    Gpioc,  // mcr/mcrr p0
    CopNop, // DCP/RCP housekeeping
}

pub mod alu {
    pub const AND: u8 = 0;
    pub const BIC: u8 = 1;
    pub const ORR: u8 = 2;
    pub const ORN: u8 = 3;
    pub const EOR: u8 = 4;
    pub const ADD: u8 = 8;
    pub const ADC: u8 = 10;
    pub const SBC: u8 = 11;
    pub const SUB: u8 = 13;
    pub const RSB: u8 = 14;
}

#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Op {
    pub k: K,
    pub rd: u8,
    pub rn: u8,
    pub rm: u8,
    pub ra: u8,
    /// Flag setting for ALU ops: 0 never, 1 always, 2 only outside an IT block.
    pub sf: u8,
    pub len: u8,
    pub x: u8,
    pub imm: u32,
    pub imm2: u32,
    // Timing, from the measurements in the RP2350 datasheet, 3.7.4.9.
    /// Core registers this instruction needs in its first cycle.
    pub src: u16,
    /// Core registers whose new value is one cycle late.
    pub late: u16,
    /// Cycles the FPU is occupied; 0 = not an FPU instruction.
    pub focc: u8,
    /// Cycles besides memory accesses and branches.
    pub base: u8,
    pub fl: u16,
}

pub const EMPTY: Op = Op { k: K::None, rd: 0, rn: 0, rm: 0, ra: 0, sf: 0, len: 2, x: 0, imm: 0, imm2: 0, src: 0, late: 0, focc: 0, base: 0, fl: 0 };

// timing flags
/// B, B<cond> or BX LR: can be dual-issued with the instruction before it.
pub const FL_FOLD: u16 = 1;
pub const FL_COND: u16 = 2;
pub const FL_SETS: u16 = 4;
pub const FL_STACK: u16 = 8; // PUSH or POP
/// NOP or IT directly followed by a 16-bit instruction: takes no time.
pub const FL_FREE: u16 = 16;
pub const FL_NOP: u16 = 32;
/// Multiply-accumulate on the FPU.
pub const FL_FMAC: u16 = 64;
pub const FL_BACK: u16 = 128; // branch to an earlier address: the end of a loop

// memory size codes
pub const SZ_B: u8 = 0;
pub const SZ_H: u8 = 1;
pub const SZ_W: u8 = 2;
pub const SZ_SB: u8 = 3;
pub const SZ_SH: u8 = 4;

fn op(k: K, len: u8) -> Op {
    Op { k, len, ..EMPTY }
}

/// ThumbExpandImm: returns (value, carry action)
fn expand_imm(i12: u32) -> (u32, u32) {
    if i12 >> 10 == 0 {
        let b = i12 & 0xff;
        let v = match (i12 >> 8) & 3 {
            0 => b,
            1 => b << 16 | b,
            2 => b << 24 | b << 8,
            _ => b << 24 | b << 16 | b << 8 | b,
        };
        (v, 0)
    } else {
        let v = (0x80 | (i12 & 0x7f)).rotate_right(i12 >> 7);
        (v, if v >> 31 == 1 { 2 } else { 1 })
    }
}

pub fn is32(h: u16) -> bool {
    (h >> 11) >= 0b11101
}

/// `h2` is the halfword after `h1`, whether or not it belongs to the instruction.
pub fn decode(h1: u16, h2: u16, pc: u32) -> Op {
    let mut o = if is32(h1) { dec32(h1 as u32, h2 as u32, pc) } else { dec16(h1 as u32, pc) };
    timing(&mut o, !is32(h1) && !is32(h2));
    if matches!(o.k, K::B | K::Bcc) && o.imm <= pc { o.fl |= FL_BACK }
    o
}

/// FP registers an FPU instruction reads, and those whose new value is late.
/// The accumulator of a multiply-accumulate is its destination.
pub fn fp_regs(o: &Op) -> (u32, u32) {
    let f = |r: u8| 1u32 << (r & 31);
    let list = |from: u8, n: u32| (((1u64 << n) - 1) as u32) << (from & 31);
    match o.k {
        K::VLdr => (0, list(o.rd, 1 + o.x as u32)),
        K::VStr => (list(o.rd, 1 + o.x as u32), 0),
        K::VLdm => (0, if o.imm > 0 { f(o.rd + o.imm as u8 - 1) } else { 0 }),
        K::VStm => (list(o.rd, o.imm.min(32)), 0),
        K::VMov2SR => (f(o.rm) | f(o.rm + 1), 0),
        K::VMov | K::VMovSR => (f(o.rm), 0),
        K::VAbs | K::VNeg | K::VRint | K::VCvtFromInt | K::VCvtToInt | K::VSqrt => (f(o.rm), f(o.rd)),
        K::VCvtFix => (f(o.rd), f(o.rd)),
        K::VCmp => (f(o.rd) | f(o.rm), 0),
        K::VCmpZ => (f(o.rd), 0),
        K::VMovRS | K::VMov2RS | K::VMsr | K::VMrs | K::VMovI => (0, 0),
        _ => (f(o.rn) | f(o.rm), f(o.rd)),
    }
}

/// Work out the operands and latencies that decide how long `o` takes.
fn timing(o: &mut Op, next16: bool) {
    let g = |r: u8| if r < 15 { 1u16 << r } else { 0 };
    let (rd, rn, rm, ra) = (g(o.rd), g(o.rn), g(o.rm), g(o.ra));
    o.base = 1;
    // A shifted operand other than LSL #0-#3, or a rotated immediate.
    let complex = match o.k {
        K::AluRS => !(o.ra == 0 && o.imm <= 3),
        K::AluI | K::AddI | K::SubI | K::CmpI => o.imm2 != 0,
        _ => false,
    };
    match o.k {
        K::AluI | K::AddI | K::SubI => { o.src = rn; if complex { o.late = rd } }
        K::AluR | K::AddR | K::SubR => o.src = rn | rm,
        K::AluRS => { o.src = rn | rm; if complex { o.late = rd } }
        K::MovR | K::ShI | K::Clz | K::Rbit | K::Rev | K::Rev16 | K::Revsh => o.src = rm,
        K::CmpI | K::Ubfx | K::Sbfx | K::Ssat | K::Usat | K::Cbz | K::Cbnz | K::Msr => o.src = rn,
        K::CmpR | K::ShR | K::SimdAdd8 | K::Tbb | K::Tbh => o.src = rn | rm,
        K::Sel => { o.src = rn | rm; o.late = rd }
        K::MovT | K::Bfc => o.src = rd,
        K::Bfi => o.src = rn | rd,
        K::Ext => o.src = rm | ra,
        K::LdI | K::LdWb => { o.src = rn; o.late = rd }
        K::LdR => { o.src = rn | rm; o.late = rd }
        K::LdLit => o.late = rd,
        K::LdD => { o.src = rn; o.late = ra }
        K::LdEx => { o.src = rn; o.late = rd }
        K::StI | K::StWb | K::StD | K::StEx | K::Stm => o.src = rn,
        K::StR => o.src = rn | rm,
        K::Ldm => { o.src = rn; if o.imm != 0 && o.imm >> 15 == 0 { o.late = 1 << (31 - o.imm.leading_zeros()) } }
        K::Bx | K::Blx => o.src = rm,
        // The accumulator is needed a cycle later than the factors, so it
        // never waits.
        K::Mul | K::Mla | K::Mls | K::SmulXY | K::SmulWY | K::Smmul => { o.src = rn | rm; o.late = rd }
        K::Smull | K::Umull | K::Smlal | K::Umlal | K::Umaal => { o.src = rn | rm; o.late = rd | ra }
        K::Udiv | K::Sdiv => { o.src = rn | rm; o.late = rd }
        K::Gpioc => o.src = rd | if o.sf == 1 { rn } else { 0 },
        K::CopNop => if o.x == 1 { o.late = rd } else { o.src = rd },
        // FPU; its registers: see `fp_regs`
        K::VLdr | K::VStr | K::VLdm | K::VStm => { o.src = rn; o.focc = 1 }
        K::VMovRS | K::VMsr => { o.src = rd; o.focc = 1 }
        K::VMovSR => { o.late = rd; o.focc = 1 }
        K::VMov2RS => { o.src = rd | rn; o.focc = 2 }
        K::VMov2SR => { o.focc = 2; o.base = 2 }
        K::VMrs => { o.focc = 1; if o.rd != 15 { o.late = rd } }
        K::VMovI | K::VMov | K::VAbs | K::VNeg | K::VRint | K::VCvtFromInt | K::VCvtToInt | K::VCvtFix | K::VAdd | K::VSub | K::VMul | K::VNmul
            | K::VMaxNm | K::VMinNm | K::VSel | K::VCmp | K::VCmpZ => o.focc = 1,
        K::VSqrt | K::VDiv => o.focc = 14,
        K::VMla | K::VMls | K::VNmla | K::VNmls | K::VFma | K::VFms | K::VFnma | K::VFnms => { o.focc = 3; o.fl |= FL_FMAC }
        K::Dmb => o.base = 3,
        K::Isb => o.base = 4,
        K::Mrs => o.base = 2,
        _ => {}
    }
    if o.k == K::Msr { o.base = 2 }
    // Counted per access or by the branch rules instead.
    if matches!(o.k, K::LdI | K::LdWb | K::LdR | K::LdLit | K::LdD | K::LdEx | K::StI | K::StWb | K::StR | K::StD | K::StEx | K::Ldm | K::Stm
        | K::VLdr | K::VStr | K::VLdm | K::VStm | K::B | K::Bcc | K::Bl | K::Bx | K::Blx | K::Cbz | K::Cbnz | K::Tbb | K::Tbh)
        || matches!(o.k, K::MovR | K::AddR) && o.rd == 15 { o.base = 0 }
    let sets = matches!(o.k, K::AluI | K::AluR | K::AluRS | K::MovI | K::MovR | K::AddI | K::SubI | K::AddR | K::SubR | K::ShI | K::ShR | K::Mul) && o.sf != 0
        || matches!(o.k, K::CmpI | K::CmpR);
    if sets {
        o.fl |= FL_SETS;
        // With flags the extra cycle is always taken, so nothing is late.
        if complex { o.base = 2; o.late = 0 }
    }
    match o.k {
        K::B => o.fl |= FL_FOLD,
        K::Bcc => o.fl |= FL_FOLD | FL_COND,
        K::Bx if o.rm == 14 => o.fl |= FL_FOLD,
        K::Ldm | K::Stm if o.rn == 13 => o.fl |= FL_STACK,
        K::Nop if o.len == 2 => o.fl |= FL_NOP | if next16 { FL_FREE } else { 0 },
        K::It if next16 => o.fl |= FL_FREE,
        _ => {}
    }
}

fn dec16(h: u32, pc: u32) -> Op {
    let r = |s: u32| ((h >> s) & 7) as u8;
    let mut o = op(K::Undef, 2);
    match h >> 12 {
        0 | 1 => {
            let t = (h >> 11) & 3;
            if t != 3 {
                let mut imm = (h >> 6) & 31;
                o.rd = r(0);
                o.rm = r(3);
                o.sf = 2;
                if t == 0 && imm == 0 {
                    o.k = K::MovR;
                    return o;
                }
                if imm == 0 {
                    imm = 32;
                }
                o.k = K::ShI;
                o.ra = t as u8;
                o.imm = imm;
            } else {
                o.rd = r(0);
                o.rn = r(3);
                o.rm = r(6);
                o.imm = (h >> 6) & 7;
                o.sf = 2;
                o.k = [K::AddR, K::SubR, K::AddI, K::SubI][((h >> 9) & 3) as usize];
            }
        }
        2 | 3 => {
            o.rd = r(8);
            o.rn = r(8);
            o.imm = h & 0xff;
            o.sf = 2;
            o.k = [K::MovI, K::CmpI, K::AddI, K::SubI][((h >> 11) & 3) as usize];
        }
        4 => {
            if h & 0x800 != 0 {
                o.k = K::LdLit;
                o.rd = r(8);
                o.x = SZ_W;
                o.imm = (pc.wrapping_add(4) & !3).wrapping_add((h & 0xff) * 4);
            } else if h & 0x400 == 0 {
                o.rd = r(0);
                o.rn = r(0);
                o.rm = r(3);
                o.sf = 2;
                o.k = K::AluR;
                match (h >> 6) & 15 {
                    0 => o.x = alu::AND,
                    1 => o.x = alu::EOR,
                    2 => { o.k = K::ShR; o.ra = 0 }
                    3 => { o.k = K::ShR; o.ra = 1 }
                    4 => { o.k = K::ShR; o.ra = 2 }
                    5 => o.x = alu::ADC,
                    6 => o.x = alu::SBC,
                    7 => { o.k = K::ShR; o.ra = 3 }
                    8 => { o.x = alu::AND; o.rd = 15; o.sf = 1 }
                    9 => { o.k = K::AluI; o.x = alu::RSB; o.rn = r(3); o.imm = 0 }
                    10 => { o.k = K::CmpR }
                    11 => { o.x = alu::ADD; o.rd = 15; o.sf = 1 }
                    12 => o.x = alu::ORR,
                    13 => { o.k = K::Mul }
                    14 => o.x = alu::BIC,
                    _ => { o.x = alu::ORN; o.rn = 15 }
                }
            } else {
                let rdn = (r(0) | ((h >> 4) & 8) as u8) as u8;
                let rm = ((h >> 3) & 15) as u8;
                match (h >> 8) & 3 {
                    0 => { o.k = K::AddR; o.rd = rdn; o.rn = rdn; o.rm = rm }
                    1 => { o.k = K::CmpR; o.rn = rdn; o.rm = rm }
                    2 => { o.k = K::MovR; o.rd = rdn; o.rm = rm }
                    _ => { o.k = if h & 0x80 != 0 { K::Blx } else { K::Bx }; o.rm = rm }
                }
            }
        }
        5 => {
            o.rd = r(0);
            o.rn = r(3);
            o.rm = r(6);
            let (k, x) = [
                (K::StR, SZ_W), (K::StR, SZ_H), (K::StR, SZ_B), (K::LdR, SZ_SB),
                (K::LdR, SZ_W), (K::LdR, SZ_H), (K::LdR, SZ_B), (K::LdR, SZ_SH),
            ][((h >> 9) & 7) as usize];
            o.k = k;
            o.x = x;
        }
        6 | 7 | 8 => {
            o.rd = r(0);
            o.rn = r(3);
            let i = (h >> 6) & 31;
            let (x, sh) = match h >> 12 { 6 => (SZ_W, 2), 7 => (SZ_B, 0), _ => (SZ_H, 1) };
            o.k = if h & 0x800 != 0 { K::LdI } else { K::StI };
            o.x = x;
            o.imm = i << sh;
        }
        9 => {
            o.rd = r(8);
            o.rn = 13;
            o.x = SZ_W;
            o.imm = (h & 0xff) * 4;
            o.k = if h & 0x800 != 0 { K::LdI } else { K::StI };
        }
        10 => {
            o.rd = r(8);
            if h & 0x800 != 0 {
                o.k = K::AddI;
                o.rn = 13;
                o.imm = (h & 0xff) * 4;
            } else {
                o.k = K::Adr;
                o.imm = (pc.wrapping_add(4) & !3).wrapping_add((h & 0xff) * 4);
            }
        }
        11 => match (h >> 8) & 15 {
            0 => {
                o.k = if h & 0x80 != 0 { K::SubI } else { K::AddI };
                o.rd = 13;
                o.rn = 13;
                o.imm = (h & 0x7f) * 4;
            }
            1 | 3 | 9 | 11 => {
                o.k = if h & 0x800 != 0 { K::Cbnz } else { K::Cbz };
                o.rn = r(0);
                o.imm = pc.wrapping_add(4).wrapping_add(((h >> 9) & 1) << 6 | ((h >> 3) & 31) << 1);
            }
            2 => {
                o.k = K::Ext;
                o.rd = r(0);
                o.rm = r(3);
                o.ra = 15;
                o.x = [1, 0, 3, 2][((h >> 6) & 3) as usize];
            }
            4 | 5 => {
                o.k = K::Stm;
                o.rn = 13;
                o.sf = 3;
                o.imm = (h & 0xff) | ((h >> 8) & 1) << 14;
            }
            12 | 13 => {
                o.k = K::Ldm;
                o.rn = 13;
                o.sf = 1;
                o.imm = (h & 0xff) | ((h >> 8) & 1) << 15;
            }
            6 => {
                if h & 0xffe8 == 0xb660 {
                    o.k = K::Cps;
                    o.sf = ((h >> 4) & 1) as u8;
                    o.imm = h & 3;
                }
            }
            10 => {
                o.rd = r(0);
                o.rm = r(3);
                match (h >> 6) & 3 {
                    0 => o.k = K::Rev,
                    1 => o.k = K::Rev16,
                    3 => o.k = K::Revsh,
                    _ => {}
                }
            }
            14 => {
                o.k = K::Bkpt;
                o.imm = h & 0xff;
            }
            15 => {
                if h & 15 != 0 {
                    o.k = K::It;
                    o.imm = h & 0xff;
                } else {
                    o.k = match (h >> 4) & 15 { 2 => K::Wfe, 3 => K::Wfi, 4 => K::Sev, _ => K::Nop };
                }
            }
            _ => {}
        },
        12 => {
            o.rn = r(8);
            o.imm = h & 0xff;
            if h & 0x800 != 0 {
                o.k = K::Ldm;
                o.sf = if o.imm >> o.rn & 1 == 1 { 0 } else { 1 };
            } else {
                o.k = K::Stm;
                o.sf = 1;
            }
        }
        13 => {
            let c = (h >> 8) & 15;
            if c == 15 {
                o.k = K::Svc;
            } else if c != 14 {
                o.k = K::Bcc;
                o.x = c as u8;
                o.imm = pc.wrapping_add(4).wrapping_add(((h & 0xff) as i8 as i32 as u32) << 1);
            }
        }
        14 => {
            o.k = K::B;
            o.imm = pc.wrapping_add(4).wrapping_add((((h & 0x7ff) << 21) as i32 >> 20) as u32);
        }
        _ => {}
    }
    o
}

fn dec32(a: u32, b: u32, pc: u32) -> Op {
    let mut o = op(K::Undef, 4);
    let rn = (a & 15) as u8;
    let rd = ((b >> 8) & 15) as u8;
    let rt = ((b >> 12) & 15) as u8;
    let rm = (b & 15) as u8;
    match (a >> 11) & 3 {
        1 => {
            if a & 0x400 != 0 {
                return cop(a, b, o);
            }
            if a & 0x200 != 0 {
                // data processing (shifted register)
                let s = ((a >> 4) & 1) as u8;
                let amt = ((b >> 12) & 7) << 2 | ((b >> 6) & 3);
                let mut ty = ((b >> 4) & 3) as u8;
                let mut imm = amt;
                if amt == 0 {
                    match ty {
                        1 | 2 => imm = 32,
                        3 => ty = 4, // RRX
                        _ => {}
                    }
                }
                o.rd = rd;
                o.rn = rn;
                o.rm = rm;
                o.ra = ty;
                o.imm = imm;
                o.sf = s;
                let noshift = ty == 0 && imm == 0;
                let c = ((a >> 5) & 15) as u8;
                if c == 6 {
                    return o; // PKH: not emitted by our toolchain
                }
                if c == 2 && rn == 15 {
                    // MOV / shift immediate
                    if noshift { o.k = K::MovR } else { o.k = K::ShI }
                    return o;
                }
                o.x = c;
                if rd == 15 && s == 1 && matches!(c, 0 | 4 | 8 | 13) {
                    // TST/TEQ/CMN/CMP keep rd = 15 = discard
                }
                if noshift && c == alu::ADD && rd != 15 { o.k = K::AddR }
                else if noshift && c == alu::SUB && rd != 15 { o.k = K::SubR }
                else if noshift && c == alu::SUB && s == 1 { o.k = K::CmpR }
                else { o.k = if noshift { K::AluR } else { K::AluRS } }
                return o;
            }
            if a & 0x40 == 0 {
                // LDM/STM
                let w = ((a >> 5) & 1) as u8;
                let l = a & 0x10 != 0;
                o.rn = rn;
                o.imm = b & 0xdfff;
                match (a >> 7) & 3 {
                    1 => o.sf = w,
                    2 => o.sf = w | 2,
                    _ => return o,
                }
                o.k = if l { K::Ldm } else { K::Stm };
                return o;
            }
            // dual / exclusive / table branch
            let p = (a >> 8) & 1;
            let u = (a >> 7) & 1;
            let w = (a >> 5) & 1;
            let l = a & 0x10 != 0;
            o.rn = rn;
            o.rd = rt;
            if p == 0 && w == 0 {
                if u == 0 {
                    o.x = SZ_W;
                    o.imm = (b & 0xff) * 4;
                    if l { o.k = K::LdEx; }
                    else if rt == 15 { o.k = K::Tt; o.rd = rd; }
                    else { o.k = K::StEx; o.ra = rd; }
                    return o;
                }
                let sub = (b >> 4) & 15;
                o.x = [SZ_B, SZ_H, SZ_W, SZ_W][(sub & 3) as usize];
                match (l, sub >> 2) {
                    (true, 0) => { o.k = if sub & 1 == 1 { K::Tbh } else { K::Tbb }; o.rm = rm; }
                    (_, 1) | (_, 3) => {
                        if sub & 3 == 3 { return o; }
                        if l { o.k = K::LdEx } else { o.k = K::StEx; o.ra = rm }
                    }
                    (_, 2) => { o.k = if l { K::LdI } else { K::StI }; }
                    _ => {}
                }
                return o;
            }
            o.k = if l { K::LdD } else { K::StD };
            o.ra = rd;
            let off = (b & 0xff) * 4;
            o.imm = if u == 1 { off } else { off.wrapping_neg() };
            o.sf = (p | w << 1) as u8;
            o
        }
        2 => {
            if b & 0x8000 == 0 {
                let i12 = ((a >> 10) & 1) << 11 | ((b >> 12) & 7) << 8 | (b & 0xff);
                o.rd = rd;
                o.rn = rn;
                if a & 0x200 == 0 {
                    let (v, c) = expand_imm(i12);
                    let s = ((a >> 4) & 1) as u8;
                    let opc = ((a >> 5) & 15) as u8;
                    o.imm = v;
                    o.imm2 = c;
                    o.sf = s;
                    o.x = opc;
                    o.k = K::AluI;
                    if opc == 2 && rn == 15 { o.k = K::MovI }
                    else if opc == alu::ADD && rd != 15 { o.k = K::AddI }
                    else if opc == alu::SUB && rd != 15 { o.k = K::SubI }
                    else if opc == alu::SUB && s == 1 { o.k = K::CmpI }
                    return o;
                }
                let imm3_2 = ((b >> 12) & 7) << 2 | ((b >> 6) & 3);
                match (a >> 4) & 31 {
                    0 => {
                        if rn == 15 { o.k = K::Adr; o.imm = (pc.wrapping_add(4) & !3).wrapping_add(i12); }
                        else { o.k = K::AddI; o.imm = i12; }
                    }
                    10 => {
                        if rn == 15 { o.k = K::Adr; o.imm = (pc.wrapping_add(4) & !3).wrapping_sub(i12); }
                        else { o.k = K::SubI; o.imm = i12; }
                    }
                    4 => { o.k = K::MovI; o.imm = (a & 15) << 12 | i12; }
                    12 => { o.k = K::MovT; o.imm = (a & 15) << 12 | i12; }
                    c @ (16 | 18 | 24 | 26) => {
                        if c & 2 != 0 && imm3_2 == 0 { return o; } // SSAT16 / USAT16
                        o.k = if c < 20 { K::Ssat } else { K::Usat };
                        o.x = if c & 2 != 0 { 2 } else { 0 };
                        o.imm = imm3_2;
                        o.imm2 = b & 31;
                    }
                    20 => { o.k = K::Sbfx; o.imm = imm3_2; o.imm2 = (b & 31) + 1; }
                    28 => { o.k = K::Ubfx; o.imm = imm3_2; o.imm2 = (b & 31) + 1; }
                    22 => {
                        o.k = if rn == 15 { K::Bfc } else { K::Bfi };
                        o.imm = imm3_2;
                        o.imm2 = (b & 31).wrapping_sub(imm3_2).wrapping_add(1);
                    }
                    _ => {}
                }
                return o;
            }
            // branches and misc control
            let s = (a >> 10) & 1;
            let j1 = (b >> 13) & 1;
            let j2 = (b >> 11) & 1;
            if b & 0x4000 != 0 || b & 0x1000 != 0 {
                // BL or B.W (T4)
                let i1 = !(j1 ^ s) & 1;
                let i2 = !(j2 ^ s) & 1;
                let off = s << 24 | i1 << 23 | i2 << 22 | (a & 0x3ff) << 12 | (b & 0x7ff) << 1;
                let off = ((off << 7) as i32 >> 7) as u32;
                o.k = if b & 0x4000 != 0 { K::Bl } else { K::B };
                o.imm = pc.wrapping_add(4).wrapping_add(off);
                return o;
            }
            let c = (a >> 6) & 15;
            if c < 14 {
                let off = s << 20 | j2 << 19 | j1 << 18 | (a & 0x3f) << 12 | (b & 0x7ff) << 1;
                let off = ((off << 11) as i32 >> 11) as u32;
                o.k = K::Bcc;
                o.x = c as u8;
                o.imm = pc.wrapping_add(4).wrapping_add(off);
                return o;
            }
            match (a >> 4) & 0x7f {
                0x38 | 0x39 => { o.k = K::Msr; o.rn = rn; o.imm = b & 0xff; o.imm2 = b >> 10 & 3; }
                0x3e | 0x3f => { o.k = K::Mrs; o.rd = rd; o.imm = b & 0xff; }
                0x3a => {
                    o.k = match b & 0xff { 2 => K::Wfe, 3 => K::Wfi, 4 => K::Sev, _ => K::Nop };
                }
                0x3b => {
                    o.k = match (b >> 4) & 15 { 2 => K::ClrEx, 4 | 5 => K::Dmb, 6 => K::Isb, _ => K::Undef };
                }
                _ => {}
            }
            o
        }
        _ => {
            if a & 0x400 != 0 {
                return cop(a, b, o);
            }
            if a & 0x200 == 0 {
                // load/store single
                let size = (a >> 5) & 3;
                let l = a & 0x10 != 0;
                let signed = a & 0x100 != 0;
                if size == 3 { return o; }
                o.rd = rt;
                o.rn = rn;
                o.x = match (size, signed) { (0, false) => SZ_B, (1, false) => SZ_H, (2, _) => SZ_W, (0, true) => SZ_SB, _ => SZ_SH };
                if l && rt == 15 && size != 2 {
                    o.k = K::Nop; // PLD / PLI
                    return o;
                }
                if l && rn == 15 {
                    let i = b & 0xfff;
                    o.k = K::LdLit;
                    let base = pc.wrapping_add(4) & !3;
                    o.imm = if a & 0x80 != 0 { base.wrapping_add(i) } else { base.wrapping_sub(i) };
                    return o;
                }
                if a & 0x80 != 0 {
                    o.k = if l { K::LdI } else { K::StI };
                    o.imm = b & 0xfff;
                    return o;
                }
                if b & 0x800 == 0 {
                    if b & 0x7c0 != 0 { return o; }
                    o.k = if l { K::LdR } else { K::StR };
                    o.rm = rm;
                    o.imm = (b >> 4) & 3;
                    return o;
                }
                let p = (b >> 10) & 1;
                let u = (b >> 9) & 1;
                let w = (b >> 8) & 1;
                let off = if u == 1 { b & 0xff } else { (b & 0xff).wrapping_neg() };
                o.imm = off;
                if w == 0 {
                    o.k = if l { K::LdI } else { K::StI };
                    if p == 1 && u == 1 { o.k = K::Undef } // LDRT / STRT
                } else {
                    o.k = if l { K::LdWb } else { K::StWb };
                    o.sf = p as u8;
                }
                return o;
            }
            if a & 0x100 == 0 {
                // data processing (register)
                o.rd = rd;
                o.rn = rn;
                o.rm = rm;
                if b & 0xf000 != 0xf000 { return o; }
                let o1 = (a >> 4) & 15;
                let o2 = (b >> 4) & 15;
                if o1 & 8 == 0 && o2 == 0 {
                    o.k = K::ShR;
                    o.ra = (o1 >> 1) as u8;
                    o.sf = (o1 & 1) as u8;
                } else if o1 & 8 == 0 && o2 & 8 != 0 {
                    o.k = K::Ext;
                    o.ra = rn;
                    o.imm = (o2 & 3) * 8;
                    o.x = match o1 { 0 => 1, 1 => 3, 2 => 4, 3 => 5, 4 => 0, 5 => 2, _ => return op(K::Undef, 4) };
                } else if o1 & 8 != 0 && o2 & 8 == 0 {
                    let key = (o1 & 7, o2);
                    o.k = K::SimdAdd8;
                    o.x = match key {
                        (0, 4) => 0, (4, 4) => 1, (0, 0) => 2, (4, 0) => 3,
                        (1, 4) => 4, (5, 4) => 5, (1, 0) => 6, (5, 0) => 7,
                        (0, 5) => 8, (4, 5) => 9, (0, 6) => 10,
                        _ => return op(K::Undef, 4),
                    };
                } else {
                    match (o1 & 7, o2 & 3) {
                        (1, 0) => o.k = K::Rev,
                        (1, 1) => o.k = K::Rev16,
                        (1, 2) => o.k = K::Rbit,
                        (1, 3) => o.k = K::Revsh,
                        (3, 0) => o.k = K::Clz,
                        (2, 0) => o.k = K::Sel,
                        _ => {}
                    }
                }
                return o;
            }
            // multiply
            o.rd = rd;
            o.rn = rn;
            o.rm = rm;
            o.ra = rt;
            let o1 = (a >> 4) & 7;
            let o2 = (b >> 4) & 15;
            if a & 0x80 == 0 {
                match (o1, o2) {
                    (0, 0) => o.k = if rt == 15 { K::Mul } else { K::Mla },
                    (0, 1) => o.k = K::Mls,
                    (1, 0..=3) => { o.k = K::SmulXY; o.x = ((o2 >> 1) & 1 | (o2 & 1) << 1) as u8; }
                    (3, 0 | 1) => { o.k = K::SmulWY; o.x = (o2 & 1) as u8; }
                    (5, 0 | 1) => { o.k = K::Smmul; o.x = (o2 & 1) as u8; }
                    _ => {}
                }
            } else {
                o.k = match (o1, o2) {
                    (0, 0) => K::Smull,
                    (1, 15) => K::Sdiv,
                    (2, 0) => K::Umull,
                    (3, 15) => K::Udiv,
                    (4, 0) => K::Smlal,
                    (6, 0) => K::Umlal,
                    (6, 6) => K::Umaal,
                    _ => K::Undef,
                };
            }
            o
        }
    }
}

fn cop(a: u32, b: u32, mut o: Op) -> Op {
    let cp = (b >> 8) & 15;
    if cp == 10 || cp == 11 {
        return vfp(a, b, o);
    }
    if cp == 0 {
        // GPIO coprocessor: MCRR p0,#op,Rt,Rt2,CRm  /  MCR p0,#op,Rt,c0,CRm
        if a & 0xfff0 == 0xec40 {
            o.k = K::Gpioc;
            o.rd = ((b >> 12) & 15) as u8;
            o.rn = (a & 15) as u8;
            o.x = ((b >> 4) & 15) as u8;
            o.imm = b & 15;
            o.sf = 1;
        } else if a & 0xff10 == 0xee00 && b & 0x10 != 0 {
            o.k = K::Gpioc;
            o.rd = ((b >> 12) & 15) as u8;
            o.x = ((a >> 5) & 7) as u8;
            o.imm = b & 15;
            o.sf = 0;
        }
        return o;
    }
    if cp == 4 || cp == 5 || cp == 7 {
        // DCP status reset (runtime init) and RCP canaries: no architectural
        // effect that this firmware depends on. DCP arithmetic is rejected.
        if cp == 7 || a & 0xef00 == 0xee00 && b & 0x10 != 0 {
            o.k = K::CopNop;
            o.rd = ((b >> 12) & 15) as u8;
            o.x = ((a >> 4) & 1) as u8;
        }
    }
    o
}

fn vfp(a: u32, b: u32, mut o: Op) -> Op {
    if (b >> 8) & 15 == 11 && !(a & 0xff00 == 0xec00 || a & 0xff00 == 0xed00) {
        return o; // double precision arithmetic: not present on the M33 FPU
    }
    let dbl = (b >> 8) & 1;
    let vd = (((b >> 12) & 15) << 1 | (a >> 6) & 1) as u8;
    let vn = ((a & 15) << 1 | (b >> 7) & 1) as u8;
    let vm = ((b & 15) << 1 | (b >> 5) & 1) as u8;
    let vdd = (((b >> 12) & 15) | ((a >> 6) & 1) << 4) as u8;
    let rn = (a & 15) as u8;
    if a & 0xfe00 == 0xec00 {
        // load/store & 2-reg moves
        if a & 0xffe0 == 0xec40 {
            o.rd = ((b >> 12) & 15) as u8;
            o.rn = rn;
            o.rm = if dbl == 1 { ((b & 15) * 2) as u8 } else { vm };
            o.k = if a & 0x10 != 0 { K::VMov2SR } else { K::VMov2RS };
            return o;
        }
        let p = (a >> 8) & 1;
        let u = (a >> 7) & 1;
        let w = (a >> 5) & 1;
        let l = a & 0x10 != 0;
        let imm8 = b & 0xff;
        o.rn = rn;
        o.rd = if dbl == 1 { vdd * 2 } else { vd };
        if p == 1 && w == 0 {
            o.k = if l { K::VLdr } else { K::VStr };
            o.x = dbl as u8;
            let off = imm8 * 4;
            o.imm = if u == 1 { off } else { off.wrapping_neg() };
            return o;
        }
        o.k = if l { K::VLdm } else { K::VStm };
        o.imm = imm8 & !dbl; // number of single registers
        o.sf = (w | (p << 1)) as u8;
        return o;
    }
    if a & 0xff00 == 0xee00 {
        if b & 0x10 != 0 {
            let l = a & 0x10 != 0;
            let rt = ((b >> 12) & 15) as u8;
            match (a >> 5) & 7 {
                0 => {
                    o.k = if l { K::VMovSR } else { K::VMovRS };
                    o.rd = rt;
                    o.rm = vn;
                }
                7 if a & 15 == 1 => {
                    o.k = if l { K::VMrs } else { K::VMsr };
                    o.rd = rt;
                }
                _ => {}
            }
            return o;
        }
        o.rd = vd;
        o.rn = vn;
        o.rm = vm;
        let neg = b & 0x40 != 0;
        let sel = ((a >> 7) & 1) << 2 | (a >> 4) & 3;
        o.k = match sel {
            0 => if neg { K::VMls } else { K::VMla },
            1 => if neg { K::VNmla } else { K::VNmls },
            2 => if neg { K::VNmul } else { K::VMul },
            3 => if neg { K::VSub } else { K::VAdd },
            4 => K::VDiv,
            5 => if neg { K::VFnma } else { K::VFnms },
            6 => if neg { K::VFms } else { K::VFma },
            _ => {
                if !neg {
                    let i = (a & 15) << 4 | (b & 15);
                    let s = (i >> 7) & 1;
                    let e6 = (i >> 6) & 1;
                    let e = (e6 ^ 1) << 7 | (if e6 == 1 { 0x1f } else { 0 }) << 2 | (i >> 4) & 3;
                    o.imm = s << 31 | e << 23 | (i & 15) << 19;
                    K::VMovI
                } else {
                    let hi = b & 0x80 != 0;
                    match a & 15 {
                        0 => if hi { K::VAbs } else { K::VMov },
                        1 => if hi { K::VSqrt } else { K::VNeg },
                        4 => K::VCmp,
                        5 => K::VCmpZ,
                        6 => { o.x = if hi { 5 } else { 6 }; K::VRint }
                        7 if !hi => { o.x = 6; K::VRint }
                        8 => { o.x = hi as u8; K::VCvtFromInt }
                        12 => { o.x = (hi as u8) << 1; K::VCvtToInt }
                        13 => { o.x = 1 | (hi as u8) << 1; K::VCvtToInt }
                        c @ (10 | 11 | 14 | 15) => {
                            let sx = hi as u32;
                            let i5 = (b & 15) << 1 | (b >> 5) & 1;
                            o.imm = (if sx == 1 { 32 } else { 16 }) - i5;
                            o.x = ((c & 1) | ((c >> 2) & 1) << 1 | sx << 2) as u8;
                            K::VCvtFix
                        }
                        _ => K::Undef,
                    }
                }
            }
        };
        return o;
    }
    if a & 0xff00 == 0xfe00 {
        o.rd = vd;
        o.rn = vn;
        o.rm = vm;
        if a & 0x80 == 0 {
            o.k = K::VSel;
            o.x = ((a >> 4) & 3) as u8;
        } else if a & 0x30 == 0 {
            o.k = if b & 0x40 != 0 { K::VMinNm } else { K::VMaxNm };
        } else if a & 0x3c == 0x3c {
            o.k = K::VCvtToInt;
            o.x = 2 | (b >> 7) as u8 & 1;
            o.imm = (a & 3) + 1;
        } else if a & 0x3c == 0x38 {
            o.k = K::VRint;
            o.x = ((a & 3) + 1) as u8;
        }
    }
    o
}
