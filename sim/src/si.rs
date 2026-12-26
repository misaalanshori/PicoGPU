//! Signal integrity: analog models of the HDMI lanes and the SPI jumper wires.
//!
//! Lines are solved in the time domain with the method of characteristics
//! (Bergeron): each transmission line end is a Thevenin source whose voltage is
//! the wave that left the other end one propagation delay earlier. That gives
//! reflections, ringing and stub effects without approximation; everything
//! else (driver, pad, resistor, termination) is lumped.

use std::collections::VecDeque;

pub const VDD: f64 = 3.3;
/// Propagation delay of unshielded hook-up wire / of cable, ps per cm.
const PS_PER_CM_WIRE: f64 = 45.0;
const PS_PER_CM_CABLE: f64 = 48.0;

pub struct Rng(pub u64);
impl Rng {
    pub fn u(&mut self) -> f64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 11) as f64 / (1u64 << 53) as f64
    }
    pub fn gauss(&mut self) -> f64 {
        (-2.0 * self.u().max(1e-300).ln()).sqrt() * (std::f64::consts::TAU * self.u()).cos()
    }
}

/// Output resistance of an RP2350 pin (driving HIGH, driving LOW) for a drive
/// setting in mA: the slope of the measured curves in the datasheet, figure 154,
/// for a typical part. The guaranteed limits (table 1683) are 2.5 to 4 times
/// higher, which `spread` covers.
pub fn pin_ohms(ma: u32) -> (f64, f64) {
    match ma { 12 => (22.0, 15.5), 8 => (27.0, 18.5), 4 => (45.0, 30.0), _ => (66.0, 45.0) }
}

/// Lossless line; `a`/`b` hold the wave travelling towards each end.
struct Line { z: f64, to_a: VecDeque<f64>, to_b: VecDeque<f64> }
impl Line {
    fn new(z: f64, delay_ps: f64, dt: f64, v0: f64) -> Line {
        let n = (delay_ps / dt).round().max(1.0) as usize;
        Line { z, to_a: vec![v0; n].into(), to_b: vec![v0; n].into() }
    }
    fn ea(&self) -> f64 { self.to_a[0] }
    fn eb(&self) -> f64 { self.to_b[0] }
    /// Commit node voltages: the outgoing wave is 2v - e.
    fn step(&mut self, va: f64, vb: f64) {
        let ea = self.to_a.pop_front().unwrap();
        let eb = self.to_b.pop_front().unwrap();
        self.to_b.push_back(2.0 * va - ea);
        self.to_a.push_back(2.0 * vb - eb);
    }
}

// ============================================================== TMDS / HDMI

#[derive(Clone, Debug)]
pub struct TmdsCfg {
    pub bit_ps: f64,
    pub rout: (f64, f64), // GPIO output resistance, HIGH and LOW
    pub tr_ps: f64,     // unloaded 10-90 % edge at the pad
    pub c_pad: f64,     // pF
    pub r_series: f64,
    pub l_stub_cm: f64, // GPIO -> resistor
    pub l_wire_cm: f64, // resistor -> HDMI connector
    pub z_wire: f64,    // single-ended impedance of that wiring
    pub cable_m: f64,
    pub r_term: f64,
    pub c_sink: f64,    // pF, connector + ESD + receiver
    pub skew_ps: f64,   // P/N mismatch within a pair
    pub coupling: f64,  // pF per cm between neighbouring wires
    pub rj_ps: f64,     // random jitter, rms, not tracked by the sink
    pub dcd: f64,       // duty-cycle error of the DDR clock, fraction of 2 bits
    pub noise_mv: f64,  // rms differential noise at the sink
}

impl TmdsCfg {
    pub fn new(mbps: f64) -> TmdsCfg {
        TmdsCfg {
            bit_ps: 1e6 / mbps, rout: pin_ohms(12), tr_ps: 900.0, c_pad: 5.0, r_series: 220.0, l_stub_cm: 2.0, l_wire_cm: 3.0, z_wire: 100.0,
            cable_m: 1.5, r_term: 50.0, c_sink: 3.0, skew_ps: 0.0, coupling: 0.15, rj_ps: 25.0, dcd: 0.01, noise_mv: 5.0,
        }
    }
}

#[derive(Clone, Debug, Default)]
pub struct Eye {
    pub height_mv: f64,  // worst inner opening at the best sampling phase
    pub width_ui: f64,   // opening at the receiver threshold, extrapolated to 1e-9
    pub swing_mv: f64,   // single-ended swing at the sink, settled levels
    pub edge_ps: f64,    // 20-80 % rise time at the sink
    pub errors: usize,
    pub bits: usize,
    pub phase: f64,
}

/// Voltage at the sink for one wire driven with `bits` (true = GPIO high).
fn tmds_wire(c: &TmdsCfg, bits: &[bool], edge: &[f64], dt: f64, delay: f64) -> Vec<f64> {
    // run until the last bit has come out of the cable
    let flight = (c.cable_m * 100.0) * PS_PER_CM_CABLE + (c.l_stub_cm + c.l_wire_cm) * PS_PER_CM_WIRE + 3000.0;
    let n = (((bits.len() as f64 + 2.0) * c.bit_ps + flight) / dt) as usize;
    let v0 = VDD; // idle: GPIO high, no current
    let mut stub = Line::new(c.z_wire, c.l_stub_cm * PS_PER_CM_WIRE + 10.0, dt, v0);
    let mut wire = Line::new(c.z_wire, c.l_wire_cm * PS_PER_CM_WIRE + 10.0, dt, v0);
    let mut cable = Line::new(50.0, c.cable_m * 100.0 * PS_PER_CM_CABLE, dt, v0);
    // capacitor companion models (backward Euler): g = C/dt, history = g * v
    let g = |pf: f64| pf / dt; // pF / ps = S
    let (mut va, mut ve, mut vd) = (v0, v0, v0);
    // skin-effect loss: shave a little off three high-frequency bands
    let mut lp = [v0; 3];
    let taus = [1600.0, 320.0, 100.0];
    let k = 0.030 * c.cable_m;
    let mut out = Vec::with_capacity(n);
    let mut i = 0usize;
    let mut src = v0;
    let ramp = VDD * 0.8 / c.tr_ps * dt;
    for s in 0..n {
        let t = s as f64 * dt - delay;
        while i < bits.len() && edge[i] <= t { i += 1 }
        let target = if i == 0 { VDD } else if bits[i - 1] { VDD } else { 0.0 };
        src += (target - src).clamp(-ramp, ramp);
        // pad node: driver, pad C, stub
        let ohms = c.rout.1 + (c.rout.0 - c.rout.1) * src / VDD;
        let (gd, gc, gs) = (1.0 / ohms, g(c.c_pad), 1.0 / stub.z);
        va = (src * gd + va * gc + stub.ea() * gs) / (gd + gc + gs);
        // series resistor between stub end (b) and wire start (c)
        let (eb, ec, zb, zc) = (stub.eb(), wire.ea(), stub.z, wire.z);
        let i_r = (eb - ec) / (zb + zc + c.r_series);
        let vb = eb - i_r * zb;
        let vc = ec + i_r * zc;
        // connector: wire -> cable, half of the sink-side capacitance
        let (g2, g3, gx) = (1.0 / wire.z, 1.0 / cable.z, g(c.c_sink * 0.5));
        vd = (wire.eb() * g2 + cable.ea() * g3 + vd * gx) / (g2 + g3 + gx);
        // sink: 50 ohm to AVcc
        let mut e = cable.eb();
        for (l, tau) in lp.iter_mut().zip(taus) { *l += (e - *l) * dt / tau; }
        for l in lp { e -= k * (cable.eb() - l) }
        let (gt, ge) = (1.0 / c.r_term, g(c.c_sink * 0.5));
        ve = (e / cable.z + VDD * gt + ve * ge) / (1.0 / cable.z + gt + ge);
        stub.step(va, vb);
        wire.step(vc, vd);
        cable.step(vd, ve);
        out.push(ve);
    }
    out
}

/// How often the differential voltage passed through each cell of an eye
/// diagram: `W` columns over two bits, `H` rows from +`TOP_MV` down to -`TOP_MV`.
#[derive(Clone)]
pub struct Density { pub n: Vec<u32> }
impl Density {
    pub const W: usize = 240;
    pub const H: usize = 160;
    pub const TOP_MV: f64 = 800.0;
    fn add(&mut self, ui: f64, mv: f64) {
        let y = (1.0 - mv / Self::TOP_MV) * 0.5 * Self::H as f64;
        if y < 0.0 || y >= Self::H as f64 { return }
        let x = (ui.rem_euclid(2.0) * 0.5 * Self::W as f64) as usize;
        self.n[y as usize * Self::W + x.min(Self::W - 1)] += 1;
    }
}

/// Simulate the four pairs side by side (clock, D0, D1, D2) and measure each eye.
pub fn tmds_eyes(c: &TmdsCfg, lanes: &[Vec<bool>; 4], seed: u64) -> [Eye; 4] {
    eyes(c, lanes, seed, None)
}

/// The same, with a picture of each eye. Bit centres are at 0.5 and 1.5.
pub fn tmds_eyes_drawn(c: &TmdsCfg, lanes: &[Vec<bool>; 4], seed: u64) -> ([Eye; 4], Vec<Density>) {
    let mut d = vec![Density { n: vec![0; Density::W * Density::H] }; 4];
    let e = eyes(c, lanes, seed, Some(&mut d));
    (e, d)
}

fn eyes(c: &TmdsCfg, lanes: &[Vec<bool>; 4], seed: u64, mut draw: Option<&mut Vec<Density>>) -> [Eye; 4] {
    let mut rng = Rng(seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
    let nb = lanes[0].len();
    let dt = (c.bit_ps / 100.0).clamp(8.0, 20.0);
    // All lanes share clk_hstx, so they share its jitter and duty-cycle error.
    let edge: Vec<f64> = (0..nb).map(|i| {
        let d = if i & 1 == 1 { c.dcd * 2.0 * c.bit_ps } else { 0.0 };
        i as f64 * c.bit_ps + d + c.rj_ps * rng.gauss().clamp(-4.5, 4.5) + 200.0
    }).collect();
    // GP12..19 order: CK-, CK+, D0-, D0+, D1-, D1+, D2-, D2+
    let mut w: Vec<Vec<f64>> = vec![];
    for l in lanes {
        let inv: Vec<bool> = l.iter().map(|b| !*b).collect();
        w.push(tmds_wire(c, &inv, &edge, dt, 0.0));
        w.push(tmds_wire(c, l, &edge, dt, c.skew_ps));
    }
    // Capacitive coupling between neighbours over the unshielded part. The
    // victim sees its line impedance in parallel with the source network.
    let cm = c.coupling * (c.l_wire_cm + c.l_stub_cm) * 1e-12;
    let kx = cm * 0.5 * (c.z_wire * 50.0 / (c.z_wire + 50.0)) / (dt * 1e-12);
    let base = w.clone();
    for i in 0..8usize {
        for j in [i.wrapping_sub(1), i + 1] {
            if j < 8 { for s in 1..w[i].len() { w[i][s] += kx * (base[j][s] - base[j][s - 1]) } }
        }
    }
    let mut res: [Eye; 4] = Default::default();
    for p in 0..4 {
        let diff: Vec<f64> = (0..w[0].len()).map(|s| (w[p * 2 + 1][s] - w[p * 2][s]) * 1000.0).collect();
        let spb = c.bit_ps / dt;
        let skip = 40usize;
        // Fine-tune the delay around the known flight time by correlating with
        // the sent bits. Bits are taken from the whole capture: blanking alone
        // repeats every 10 bits and would match at several delays.
        let flight = 200.0 + c.cable_m * 100.0 * PS_PER_CM_CABLE + (c.l_stub_cm + c.l_wire_cm) * PS_PER_CM_WIRE;
        let (from, to) = ((flight - 0.5 * c.bit_ps) / dt, (flight + 1.5 * c.bit_ps + c.tr_ps) / dt);
        let (mut best, mut bd) = (f64::MIN, 0usize);
        for d in (from.max(0.0) as usize..to as usize).step_by((spb / 16.0).max(1.0) as usize) {
            let mut sum = 0.0;
            for i in (skip..nb - 12).step_by(13) {
                let s = (i as f64 * spb) as usize + d;
                if s < diff.len() { sum += if lanes[p][i] { diff[s] } else { -diff[s] } }
            }
            if sum > best { best = sum; bd = d }
        }
        let mut e = Eye { bits: nb - skip - 12, ..Default::default() };
        let noise = 6.0 * c.noise_mv;
        let at = |i: usize, ph: f64| -> f64 {
            let x = i as f64 * spb + bd as f64 + ph * spb;
            let k = x as usize;
            if k + 1 >= diff.len() { return 0.0 }
            let f = x - k as f64;
            diff[k] * (1.0 - f) + diff[k + 1] * f
        };
        // inner opening versus phase
        const N: usize = 100;
        let mut open = [f64::MAX; N + 1];
        for (q, o) in open.iter_mut().enumerate() {
            let ph = q as f64 / N as f64 - 0.5;
            for i in skip..nb - 12 {
                let v = at(i, ph);
                *o = o.min(if lanes[p][i] { v } else { -v });
            }
            *o -= noise;
        }
        // random jitter beyond the ~4 sigma this run contains, out to 6 sigma
        let extra = 2.0 * 2.0 * c.rj_ps / c.bit_ps;
        let th = 75.0;
        let ctr = (0..=N).max_by(|a, b| open[*a].total_cmp(&open[*b])).unwrap();
        let (mut lo, mut hi) = (ctr, ctr);
        while lo > 0 && open[lo - 1] > th { lo -= 1 }
        while hi < N && open[hi + 1] > th { hi += 1 }
        let mid = (lo + hi) / 2;
        e.width_ui = if open[ctr] > th { ((hi - lo) as f64 / N as f64 - extra).max(0.0) } else { 0.0 };
        e.height_mv = 2.0 * open[mid];
        e.phase = mid as f64 / N as f64 - 0.5;
        if let Some(d) = &mut draw {
            // Several points per sample, so that steep edges leave no holes. The
            // receiver samples in the middle of the opening: that is 0.5.
            for i in (skip as f64 * spb) as usize + bd..((nb - 12) as f64 * spb) as usize + bd {
                if i + 1 >= diff.len() { break }
                for q in 0..4 {
                    let f = q as f64 / 4.0;
                    let mv = diff[i] * (1.0 - f) + diff[i + 1] * f + c.noise_mv * rng.gauss();
                    d[p].add((i as f64 + f - bd as f64) / spb + 0.5 - e.phase, mv);
                }
            }
        }
        for i in skip..nb - 12 {
            let v = at(i, e.phase) + c.noise_mv * rng.gauss();
            if (v > 0.0) != lanes[p][i] { e.errors += 1 }
        }
        // Settled levels by Ohm's law; ringing is not part of the swing.
        let low = VDD * (c.rout.1 + c.r_series) / (c.rout.1 + c.r_series + c.r_term);
        e.swing_mv = (VDD - low) * 1000.0;
        // Median time from 20 to 80 % of the swing over all rising edges.
        let (lo20, hi80) = (low + 0.2 * (VDD - low), low + 0.8 * (VDD - low));
        let one = &w[p * 2 + 1];
        let (mut from, mut rises) = (None, vec![]);
        for s in 400..one.len() {
            if one[s - 1] < lo20 && one[s] >= lo20 { from = Some(s) }
            if one[s] < lo20 { from = None }
            if one[s - 1] < hi80 && one[s] >= hi80 { if let Some(f) = from.take() { rises.push((s - f) as f64 * dt) } }
        }
        rises.sort_by(|a, b| a.total_cmp(b));
        e.edge_ps = rises.get(rises.len() / 2).copied().unwrap_or(0.0);
        res[p] = e;
    }
    res
}

/// DVI 1.0 TMDS encoder (one lane), as implemented by the HSTX expander.
#[derive(Default, Clone, Copy)]
pub struct TmdsEnc { cnt: i32 }
impl TmdsEnc {
    pub fn control(&mut self) { self.cnt = 0 }
    pub fn encode(&mut self, d: u8) -> u16 {
        let n1 = d.count_ones();
        let xnor = n1 > 4 || (n1 == 4 && d & 1 == 0);
        let mut q = (d & 1) as u16;
        for i in 1..8 {
            let b = (q >> (i - 1) & 1) ^ (d as u16 >> i & 1) ^ xnor as u16;
            q |= b << i;
        }
        let q8 = !xnor as u16;
        let ones = (q & 0xff).count_ones() as i32;
        let bal = ones - (8 - ones);
        if self.cnt == 0 || bal == 0 {
            let o = if q8 == 1 { q } else { !q & 0xff };
            self.cnt += if q8 == 1 { bal } else { -bal };
            (q8 ^ 1) << 9 | q8 << 8 | o
        } else if (self.cnt > 0) == (bal > 0) {
            self.cnt += 2 * q8 as i32 - bal;
            1 << 9 | q8 << 8 | (!q & 0xff)
        } else {
            self.cnt += bal - 2 * (q8 ^ 1) as i32;
            q8 << 8 | q
        }
    }
}

// ===================================================================== SPI

/// Jumper-wire link between two 3.3 V chips.
#[derive(Clone, Debug)]
pub struct SpiCfg {
    pub len_cm: f64,
    pub z0: f64,        // loose wire over a shared ground return
    pub rout_host: f64, // ESP32 output resistance (falls with drive strength)
    pub tr_host_ns: f64,
    pub rout_gpu: (f64, f64), // driving HIGH, LOW
    pub tr_gpu_ns: f64,
    pub r_series: f64,  // optional resistor at the driver
    pub c_load: f64,    // pF: pad + header/breadboard
    pub couple: f64,    // neighbour coupling, ns of dV/dt per 10 cm
    pub ground: f64,    // shared-ground bounce, ns of dV/dt per 10 cm
    pub vt_hi: f64,     // GPU input thresholds (Schmitt)
    pub vt_lo: f64,
    pub vt_host: f64,   // ESP32 input threshold
    pub noise_mv: f64,  // rms, wideband
    /// Process spread of both drivers: 1 = typical, < 1 = stronger.
    pub spread: f64,
    /// Values given explicitly, which drive settings must not replace.
    pub fixed_host: Option<(f64, f64)>, // ohms, edge ns
    pub fixed_gpu: Option<(f64, f64)>,
}

impl SpiCfg {
    pub fn new(len_cm: f64) -> SpiCfg {
        SpiCfg {
            len_cm, z0: 150.0, rout_host: 30.0, tr_host_ns: 2.0, rout_gpu: pin_ohms(4), tr_gpu_ns: 1.5, r_series: 0.0, c_load: 9.0,
            couple: 0.12, ground: 0.06, vt_hi: 1.75, vt_lo: 1.35, vt_host: 1.65, noise_mv: 25.0, spread: 1.0, fixed_host: None, fixed_gpu: None,
        }
    }
}

const DT: f64 = 0.1; // ns
const TAIL: usize = 4000; // longest response kept: 400 ns

/// Response at the far end to a unit step at the driver, sampled every DT ns.
/// `clamp`: the input's ground diode catches overshoot beyond 0.6 V. RP2350
/// GPIOs are 5 V tolerant, so there is no such diode for rising edges.
fn step_response(rout: f64, tr: f64, z0: f64, len_cm: f64, c_pf: f64, clamp: bool) -> Vec<f64> {
    let dt = DT / 4.0;
    let mut l = Line::new(z0, len_cm * PS_PER_CM_WIRE / 1000.0, dt, 0.0);
    let (mut v, mut out) = (0.0f64, vec![]);
    let gc = c_pf / 1000.0 / dt; // pF / ns = mS -> S
    for s in 0..TAIL * 4 {
        let src = (s as f64 * dt / (tr / 0.8)).min(1.0);
        let va = (src / rout + l.ea() / l.z) / (1.0 / rout + 1.0 / l.z);
        let (i, g) = (l.eb() / l.z + v * gc, 1.0 / l.z + gc);
        v = i / g;
        let lim = 1.0 + 0.6 / VDD;
        if clamp && v > lim { v = (i + lim / 25.0) / (g + 1.0 / 25.0) }
        l.step(va, v);
        if s % 4 == 3 { out.push(v) }
    }
    out
}

/// Peak overshoot and the deepest dip after first reaching 1, for reports.
pub fn ringing(c: &SpiCfg) -> (f64, f64) {
    let r = step_response(c.rout_host + c.r_series, c.tr_host_ns, c.z0, c.len_cm, c.c_load, false);
    let top = r.iter().cloned().fold(0.0, f64::max);
    let i = r.iter().position(|v| *v >= 1.0).unwrap_or(r.len() - 1);
    (top * VDD, r[i..].iter().cloned().fold(f64::MAX, f64::min) * VDD)
}

/// One transition on a wire: (time ns, wire, rising).
pub type Edge = (f64, usize, bool);

pub struct SpiSi {
    pub c: SpiCfg,
    /// Step responses: [host rising, host falling, GPU rising, GPU falling].
    own: [Vec<f64>; 4],
    der: [Vec<f64>; 4], // their slopes, per ns: what neighbours pick up
    /// Recent edges in time order, each with all wire levels after it.
    hist: Vec<(Edge, u8)>,
    base: u8, // levels before the first entry
    tail: usize, // responses are flat from here on
    seen: u8,
    rng: Rng,
    pub extra_edges: u64,
    /// Glitches per wire: edges received minus edges sent.
    pub glitches: [i64; 8],
}

/// Idle levels: CS, D/C and RESET high.
const IDLE: u8 = 1 << 1 | 1 << 4 | 1 << 7;

fn gpu_driven(w: usize) -> usize { (w == 3 || w == 5 || w == 6) as usize }

impl SpiSi {
    /// Wires are indexed by RP2350 GPIO (0 MOSI, 1 CS, 2 SCK, 3 MISO, 4 DC,
    /// 5 BUSY, 6 TE, 7 RESET), assumed to run side by side in that order.
    pub fn new(c: SpiCfg, seed: u64) -> SpiSi {
        let mut s = SpiSi { der: Default::default(), own: Default::default(), hist: vec![], base: IDLE, tail: 0, seen: IDLE, rng: Rng(seed | 1), extra_edges: 0, glitches: [0; 8], c };
        s.rebuild();
        s
    }

    /// Recompute the responses after a drive setting changed.
    pub fn rebuild(&mut self) {
        let c = &self.c;
        let h = |f| step_response(c.rout_host + c.r_series, c.tr_host_ns, c.z0, c.len_cm, c.c_load, f);
        let g = |f: bool| step_response(if f { c.rout_gpu.1 } else { c.rout_gpu.0 }, c.tr_gpu_ns, c.z0, c.len_cm, c.c_load, f);
        let own = [h(false), h(true), g(false), g(true)];
        let d = |r: &Vec<f64>| -> Vec<f64> { (0..r.len()).map(|i| (r[i] - if i == 0 { 0.0 } else { r[i - 1] }) / DT).collect() };
        self.der = [d(&own[0]), d(&own[1]), d(&own[2]), d(&own[3])];
        self.tail = own.iter().map(|r| r.iter().rposition(|v| (1.0 - v).abs() > 2e-3).map_or(1, |i| i + 2)).max().unwrap().min(TAIL);
        self.own = own;
    }

    pub fn set_host_drive(&mut self, ohm: f64) {
        self.c.rout_host = ohm * self.c.spread;
        // weaker drivers also switch more slowly into the same load
        self.c.tr_host_ns = (1.5 + ohm / 45.0) * self.c.spread;
        if let Some((r, t)) = self.c.fixed_host { self.c.rout_host = r; self.c.tr_host_ns = t }
        self.rebuild();
    }

    pub fn set_gpu_drive(&mut self, ma: u32, fast: bool) {
        let (hi, lo) = pin_ohms(ma);
        let (r, t) = match self.c.fixed_gpu {
            Some((r, t)) => ((r, r), t),
            None => ((hi * self.c.spread, lo * self.c.spread), if fast { 1.5 } else { 4.0 } * self.c.spread),
        };
        if r != self.c.rout_gpu || t != self.c.tr_gpu_ns {
            self.c.rout_gpu = r;
            self.c.tr_gpu_ns = t;
            self.rebuild();
        }
    }

    fn couple(&self, from: usize, to: usize) -> f64 {
        (self.c.ground + if from.abs_diff(to) == 1 { self.c.couple } else { 0.0 }) * self.c.len_cm / 10.0
    }

    /// Voltage at the far end of a wire. `hi` = number of entries at or before t.
    #[inline]
    fn volts(&self, wire: usize, t: f64, hi: usize) -> f64 {
        let lv = if hi == 0 { self.base } else { self.hist[hi - 1].1 };
        let mut v = if lv >> wire & 1 != 0 { VDD } else { 0.0 };
        for &((te, w, up), _) in self.hist[..hi].iter().rev() {
            let k = ((t - te) / DT) as usize;
            if k >= self.tail { break }
            let s = if up { VDD } else { -VDD };
            let g = gpu_driven(w) * 2 + !up as usize;
            if w == wire { v -= s * (1.0 - self.own[g][k]) } else { v += s * self.der[g][k] * self.couple(w, wire) }
        }
        v
    }

    pub fn level(&self, wire: usize) -> bool { self.hist.last().map_or(self.base, |h| h.1) >> wire & 1 != 0 }

    /// Add edges and drop those whose effect has died away.
    pub fn note(&mut self, e: &[Edge]) {
        if e.is_empty() { return }
        let from = e.iter().map(|x| x.0).fold(f64::MAX, f64::min) - 30_000.0;
        let cut = self.hist.partition_point(|x| x.0 .0 < from);
        if cut > 0 { self.base = self.hist[cut - 1].1; self.hist.drain(..cut); }
        self.hist.extend(e.iter().map(|x| (*x, 0)));
        self.hist.sort_by(|a, b| a.0 .0.total_cmp(&b.0 .0));
        let mut lv = self.base;
        for h in self.hist.iter_mut() {
            if h.0 .2 { lv |= 1 << h.0 .1 } else { lv &= !(1 << h.0 .1) }
            h.1 = lv;
        }
    }

    /// How long after an edge on this wire, and after an edge on any other, its
    /// input could still cross a threshold. Outside both windows its own
    /// residual ringing is under half the margin and the crosstalk of two
    /// simultaneous edges under a quarter each, so nothing can happen.
    fn windows(&self, wire: usize) -> (f64, f64) {
        let margin = (VDD - self.c.vt_lo).min(self.c.vt_hi) - 5.0 * self.c.noise_mv / 1000.0;
        if margin <= 0.0 { return (f64::MAX, f64::MAX) }
        let last = |r: &[f64], f: &dyn Fn(f64) -> bool| r.iter().rposition(|v| f(*v)).map_or(0.0, |i| (i + 1) as f64 * DT);
        let g = gpu_driven(wire) * 2;
        let own = (0..2).map(|k| last(&self.own[g + k], &|v| (1.0 - v).abs() * VDD > margin / 2.0)).fold(0.0, f64::max);
        let mut any = 0.0f64;
        for w in (0..8).filter(|w| *w != wire) {
            let k = self.couple(w, wire) * VDD;
            for d in 0..2 { any = any.max(last(&self.der[gpu_driven(w) * 2 + d], &|v| v.abs() * k > margin / 4.0)) }
        }
        (own + 1.0, if any > 0.0 { any + 1.0 } else { 0.0 })
    }

    /// Edges the GPU's Schmitt inputs see on `wires` between two times.
    pub fn receive(&mut self, wires: &[usize], t0: f64, t1: f64) -> Vec<Edge> {
        const STEP: f64 = 0.25;
        let mut out = vec![];
        for &w in wires {
            let (own_win, any_win) = self.windows(w);
            let own: Vec<f64> = self.hist.iter().filter(|h| h.0 .1 == w).map(|h| h.0 .0).collect();
            let mut o = own.partition_point(|x| *x <= t0);
            let mut hi = self.hist.partition_point(|x| x.0 .0 <= t0);
            let (mut na, mut nb, mut left) = (0.0, self.rng.gauss(), 0);
            let mut t = t0;
            while t < t1 {
                while o < own.len() && own[o] <= t { o += 1 }
                while hi < self.hist.len() && self.hist[hi].0 .0 <= t { hi += 1 }
                let quiet = |last: Option<f64>, win: f64| last.map_or(true, |x| t - x > win);
                if quiet(o.checked_sub(1).map(|i| own[i]), own_win) && quiet(hi.checked_sub(1).map(|i| self.hist[i].0 .0), any_win) && own_win != f64::MAX {
                    // Nothing can happen before the next edge that matters.
                    let next = if any_win > 0.0 { self.hist.get(hi).map(|h| h.0 .0) } else { own.get(o).copied() };
                    match next { Some(n) => { t = n.max(t + 1e-3) } None => break }
                    continue;
                }
                if left == 0 { na = nb; nb = self.rng.gauss(); left = 4 }
                let f = left as f64 / 4.0;
                left -= 1;
                let v = self.volts(w, t, hi) + (na * f + nb * (1.0 - f)) * self.c.noise_mv / 1000.0;
                let was = self.seen >> w & 1 != 0;
                let now = if was { v > self.c.vt_lo } else { v > self.c.vt_hi };
                if now != was { self.seen ^= 1 << w; out.push((t, w, now)) }
                t += STEP;
            }
        }
        out.sort_by(|a, b| a.0.total_cmp(&b.0));
        out
    }

    /// Level the ESP32 reads on a wire the GPU drives (MISO, BUSY) at time `t`.
    pub fn sample(&mut self, wire: usize, t: f64) -> bool {
        self.wave(wire, t) + self.rng.gauss() * self.c.noise_mv / 1000.0 > self.c.vt_host
    }

    /// Driver edges of the last moments, enough to draw what the wires do.
    pub fn recent(&self) -> Vec<Edge> { self.hist.iter().map(|h| h.0).collect() }

    /// Voltage at the receiving end of a wire, without noise.
    pub fn wave(&self, wire: usize, t: f64) -> f64 {
        let hi = self.hist.partition_point(|x| x.0 .0 <= t);
        self.volts(wire, t, hi)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Short clean wires must deliver exactly the edges that were sent.
    #[test]
    fn clean_link_is_transparent() {
        let mut si = SpiSi::new(SpiCfg::new(3.0), 1);
        let (mut e, mut last) = (vec![], false);
        for i in 0..400 {
            let t = 1000.0 + i as f64 * 50.0;
            let bit = i * 7 % 3 == 0;
            if bit != last { e.push((t, 0, bit)); last = bit }
            e.push((t + 25.0, 2, true));
            e.push((t + 50.0, 2, false));
        }
        si.note(&e);
        let out = si.receive(&[0, 1, 2, 4, 7], 999.0, 1000.0 + 400.0 * 50.0 + 60.0);
        for w in [0, 2] {
            let a: Vec<_> = e.iter().filter(|x| x.1 == w).collect();
            let b: Vec<_> = out.iter().filter(|x| x.1 == w).collect();
            assert_eq!(a.len(), b.len(), "wire {}", w);
            for (x, y) in a.iter().zip(&b) { assert!(x.2 == y.2 && (0.0..6.0).contains(&(y.0 - x.0)), "{:?} -> {:?}", x, y) }
        }
        assert_eq!(out.len(), e.len());
    }

    /// Settled levels must follow Ohm's law, whatever the lines in between.
    #[test]
    fn dc_levels() {
        let c = TmdsCfg { cable_m: 1.0, l_wire_cm: 20.0, z_wire: 140.0, ..TmdsCfg::new(100.0) };
        let mut bits = vec![false; 40];
        bits.extend(vec![true; 40]);
        let edge: Vec<f64> = (0..80).map(|i| i as f64 * c.bit_ps).collect();
        let w = tmds_wire(&c, &bits, &edge, 20.0, 0.0);
        let at = |bit: f64| w[(bit * c.bit_ps / 20.0) as usize];
        let low = VDD * (c.rout.1 + c.r_series) / (c.rout.1 + c.r_series + c.r_term);
        assert!((at(39.0) - low).abs() < 0.005, "{} vs {}", at(39.0), low);
        assert!((at(79.0) - VDD).abs() < 0.005);
    }

    /// Matched source, open far end: arrives after one delay at full height, no ringing.
    #[test]
    fn matched_line_does_not_ring() {
        let r = step_response(100.0, 0.05, 100.0, 100.0, 0.0, false);
        let k = |ns: f64| r[(ns / DT) as usize];
        assert!(k(4.2).abs() < 0.01, "too early: {}", k(4.2));
        assert!((k(5.0) - 1.0).abs() < 0.01, "{}", k(5.0));
        assert!(r[60..].iter().all(|v| (v - 1.0).abs() < 0.01));
    }

    /// Mismatched source: first step is 2*Z/(Z+R), next reflection known exactly.
    #[test]
    fn reflections_follow_the_bounce_diagram() {
        let (r0, z) = (25.0, 150.0);
        let r = step_response(r0, 0.05, z, 100.0, 0.0, false);
        let g = (r0 - z) / (r0 + z);
        let a = 2.0 * z / (z + r0);
        assert!((r[(7.0 / DT) as usize] - a).abs() < 0.01);
        assert!((r[(16.0 / DT) as usize] - (a + a * g)).abs() < 0.01);
        // 400 ns is over 40 round trips: the ringing is gone
        assert!((r[TAIL - 1] - 1.0).abs() < 1.8 * g.abs().powi(40) + 0.01);
    }

    /// Every encoded byte decodes back and the running disparity stays bounded.
    #[test]
    fn tmds_round_trip() {
        let mut e = TmdsEnc::default();
        let mut r = Rng(1234567);
        let mut dc = 0i32;
        for i in 0..20_000 {
            let d = if i < 256 { i as u8 } else { (r.u() * 256.0) as u8 };
            let q = e.encode(d);
            dc += 2 * q.count_ones() as i32 - 10;
            assert!(dc.abs() <= 12, "disparity {}", dc);
            let m = if q >> 9 & 1 == 1 { !q & 0xff } else { q & 0xff };
            let mut o = (m & 1) as u8;
            for b in 1..8 { let x = (m >> b ^ m >> (b - 1)) & 1; o |= ((if q >> 8 & 1 == 1 { x } else { x ^ 1 }) as u8) << b }
            assert_eq!(o, d);
        }
    }
}
