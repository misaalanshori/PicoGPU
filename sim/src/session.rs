//! The simulator running on its own thread, for interactive front ends.
//!
//! The front end sends `Cmd`s and reads the newest `Snapshot`; it never touches
//! the running machine, so drawing cannot disturb simulated time.

use crate::cpu::Timing;
use crate::host::{Demo, Host, HostApi, NS};
use crate::monitor::Image;
use crate::probe::{Edges, SpiDecoder, Transfer};
use crate::si::{self, Density, Eye, SpiCfg, SpiSi, TmdsCfg};
use crate::sim::{load_elf, Elf, Sim};
use crate::soc::{Params, FS_PER_MS, FS_PER_US};
use std::collections::{BTreeMap, HashMap, VecDeque};
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};
use std::sync::mpsc::{channel, Receiver, Sender, TryRecvError};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

#[derive(Clone, Debug)]
pub struct Config {
    pub elf: String,
    pub dll: String,
    /// Jumper wire length in cm; None = ideal wires.
    pub wires_cm: Option<f64>,
    /// Serial monitor open on the USB port.
    pub serial: bool,
    pub seed: u64,
    pub paused: bool,
}

#[derive(Clone, Debug, PartialEq)]
pub enum Cmd {
    Run,
    Pause,
    /// Run for this much simulated time (fs), then pause.
    Step(u64),
    /// Fastest allowed speed relative to real time; 0 = as fast as possible.
    Speed(f64),
    /// Show this scene of the demo.
    Scene(usize),
    /// Stay on the scene instead of moving on when its time is up.
    Hold(bool),
    /// Pulse the RESET wire, then configure again.
    ResetPin,
    /// Switch both boards off and on, optionally with other wires.
    PowerCycle,
    Wires(Option<f64>),
    Serial(bool),
    /// Measure the HDMI eye now.
    Eye,
    Quit,
}

#[derive(Clone, Default)]
pub struct CpuView {
    pub r: [u32; 16],
    pub xpsr: u32,
    pub other_sp: u32,
    pub at: String,
    pub state: &'static str,
    pub exception: u32,
    pub instrs: u64,
    /// Busy share since the previous snapshot, 0-1.
    pub load: f64,
    pub irq: Vec<IrqView>,
    pub sp_min: u32,
    /// Where time goes: share of samples per function, largest first.
    pub hot: Vec<(String, f64)>,
}

#[derive(Clone)]
pub struct IrqView { pub irq: usize, pub count: u64, pub mean_us: f64, pub max_us: f64 }

#[derive(Clone, Default)]
pub struct DmaView { pub ch: usize, pub read: u32, pub write: u32, pub count: u32, pub ctrl: u32, pub busy: bool, pub xfers: u64, pub triggers: u64 }

#[derive(Clone, Default)]
pub struct SmView { pub pio: usize, pub sm: usize, pub en: bool, pub pc: u8, pub ins: u16, pub stalled: bool, pub tx: usize, pub rx: usize, pub pushes: u64 }

#[derive(Clone, Default)]
pub struct Video {
    pub locked: bool,
    pub mode: &'static str,
    pub pixel_mhz: f64,
    pub ok: u64,
    pub bad: u64,
    pub refresh_hz: f64,
    pub polarity_ok: bool,
    pub fifo: usize,
    pub words: u64,
    pub underruns: u64,
    pub garbage: u64,
    /// Line and pixel the beam is at, counted from the start of the frame.
    pub beam: (u32, u32),
}

/// Rates over a slice of simulated time, for graphs.
#[derive(Clone, Copy, Default)]
pub struct Sample {
    pub t: u64,
    pub load: [f32; 2],
    /// Least time any word waited in the HSTX FIFO: the distance to a gap in
    /// the picture, ns. NaN while there is no picture.
    pub slack_ns: f32,
    pub miss_per_us: [f32; 2],
    pub contention: f32,
    pub spi_mbyte_s: f32,
}

#[derive(Clone, Default)]
pub struct Snapshot {
    pub fs: u64,
    pub paused: bool,
    /// Simulated time per real time, lately.
    pub speed: f64,
    pub sys_mhz: f64,
    pub hstx_mhz: f64,
    pub reboots: u32,
    pub fault: Option<String>,
    pub scene: usize,
    pub cpu: [CpuView; 2],
    pub video: Video,
    pub image: Option<Arc<Image>>,
    pub dma: Vec<DmaView>,
    pub sm: Vec<SmView>,
    pub xip: [(u64, u64); 2],
    pub ram: Arc<Vec<u8>>,
    /// Peripheral registers by address, read without side effects.
    pub regs: Arc<Vec<(u32, u32)>>,
    pub pins: u32,
    pub edges: Option<Edges>,
    /// Settings and recent driver edges of the wire model, when it is on.
    pub wire: Option<Arc<(SpiCfg, Vec<si::Edge>)>>,
    pub transfers: Arc<Vec<Transfer>>,
    pub transfers_seen: u64,
    pub history: Vec<Sample>,
    pub usb_log: Arc<String>,
    pub host_log: Arc<Vec<(u64, String)>>,
    pub events: Arc<Vec<(u64, String)>>,
    pub wires_cm: Option<f64>,
    pub serial: bool,
    pub hold: bool,
}

/// One measurement of the HDMI lanes at the monitor's end of the cable.
pub struct EyeShot {
    pub fs: u64,
    pub mbps: f64,
    pub eyes: [Eye; 4],
    pub density: Vec<Density>,
    /// The first 10-bit symbols on lanes 0-2.
    pub symbols: Vec<[u16; 3]>,
}

pub struct Session {
    tx: Sender<Cmd>,
    snap: Arc<Mutex<Arc<Snapshot>>>,
    seq: Arc<AtomicU64>,
    eye: Arc<Mutex<Option<Arc<EyeShot>>>>,
    pub elf: Arc<Elf>,
    pub scenes: Arc<Mutex<Vec<String>>>,
    thread: Option<std::thread::JoinHandle<()>>,
}

impl Session {
    pub fn start(cfg: Config) -> Session {
        let (tx, rx) = channel();
        let snap: Arc<Mutex<Arc<Snapshot>>> = Default::default();
        let (seq, eye, scenes) = (Arc::new(AtomicU64::new(0)), Arc::new(Mutex::new(None)), Arc::new(Mutex::new(vec![])));
        let elf = Arc::new(load_elf(&cfg.elf));
        let w = Worker { out: Out { snap: snap.clone(), seq: seq.clone(), eye: eye.clone() }, elf: elf.clone(), scenes: scenes.clone() };
        // The firmware recurses little, but the demo runs on this stack too.
        let thread = std::thread::Builder::new().name("simulator".into()).stack_size(16 << 20).spawn(move || w.run(cfg, rx)).unwrap();
        Session { tx, snap, seq, eye, elf, scenes, thread: Some(thread) }
    }
    pub fn send(&self, c: Cmd) { let _ = self.tx.send(c); }
    pub fn snapshot(&self) -> Arc<Snapshot> { self.snap.lock().unwrap().clone() }
    /// Changes whenever a new snapshot or eye is available.
    pub fn seq(&self) -> u64 { self.seq.load(Relaxed) }
    pub fn eye(&self) -> Option<Arc<EyeShot>> { self.eye.lock().unwrap().clone() }
}

impl Drop for Session {
    fn drop(&mut self) {
        self.send(Cmd::Quit);
        if let Some(t) = self.thread.take() { let _ = t.join(); }
    }
}

#[derive(Clone)]
struct Out {
    snap: Arc<Mutex<Arc<Snapshot>>>,
    seq: Arc<AtomicU64>,
    eye: Arc<Mutex<Option<Arc<EyeShot>>>>,
}

struct Worker { out: Out, elf: Arc<Elf>, scenes: Arc<Mutex<Vec<String>>> }

/// What the demo loop has to do between frames, set from inside `tick`.
#[derive(Default)]
struct Todo { scene: Option<usize>, reset: bool, restart: bool, quit: bool }

/// How often the simulation looks up, in simulated time.
const SLICE: u64 = 100 * FS_PER_US;
const SAMPLE: u64 = 10 * FS_PER_MS;
const PUBLISH: Duration = Duration::from_millis(16);

struct Driver {
    rx: Receiver<Cmd>,
    out: Out,
    cfg: Config,
    todo: Arc<Mutex<Todo>>,
    scene: Arc<AtomicU64>,
    paused: bool,
    stop_at: u64,
    speed: f64,
    hold: bool,
    // pacing and speed measurement
    pace: (Instant, u64),
    meter: (Instant, u64, f64),
    last_out: Instant,
    // accumulated views
    edges: Edges,
    spi: SpiDecoder,
    transfers: VecDeque<Transfer>,
    seen: u64,
    history: VecDeque<Sample>,
    prev: Counters,
    prev_out: Counters,
    next_sample: u64,
    slack: u64,
    hot: [HashMap<u32, f64>; 2],
    want_eye: bool,
    image: Option<Arc<Image>>,
    names: HashMap<u32, String>,
}

#[derive(Clone, Copy, Default)]
struct Counters { t: u64, cyc: u64, idle: [u64; 2], miss: [u64; 2], cont: u64, spi: u64 }

fn counters(h: &Host) -> Counters {
    let s = &h.sim;
    // Time asleep right now is not in idle_cycles yet.
    let idle = |i: usize| { let c = &s.cpu[i]; c.idle_cycles + if c.sleeping { s.soc.now.saturating_sub(c.sleep_from) } else if c.halted { s.soc.now } else { 0 } };
    Counters { t: s.now_fs, cyc: s.soc.now, idle: [idle(0), idle(1)], miss: s.soc.xip.misses, cont: s.soc.contention[0] + s.soc.contention[1], spi: h.spi_bytes }
}

fn loads(a: &Counters, b: &Counters) -> [f64; 2] {
    let d = b.cyc.saturating_sub(a.cyc).max(1) as f64;
    [0, 1].map(|i| (1.0 - b.idle[i].saturating_sub(a.idle[i]) as f64 / d).clamp(0.0, 1.0))
}

impl Driver {
    fn command(&mut self, h: &mut Host, c: Cmd) {
        let now = h.sim.now_fs;
        match c {
            Cmd::Run => { self.paused = false; self.stop_at = u64::MAX; self.repace(now) }
            Cmd::Pause => self.paused = true,
            Cmd::Step(d) => { self.paused = false; self.stop_at = now + d; self.repace(now) }
            Cmd::Speed(x) => { self.speed = x; self.repace(now) }
            Cmd::Scene(i) => self.todo.lock().unwrap().scene = Some(i),
            Cmd::Hold(x) => self.hold = x,
            Cmd::ResetPin => self.todo.lock().unwrap().reset = true,
            Cmd::Wires(w) => { self.cfg.wires_cm = w; self.end(h) }
            Cmd::PowerCycle => self.end(h),
            Cmd::Serial(x) => { self.cfg.serial = x; h.sim.soc.usb.set_monitor(x) }
            Cmd::Eye => { self.want_eye = true; h.sim.soc.hstx.cap.clear(); h.sim.soc.hstx.cap_len = EYE_SYMS }
            Cmd::Quit => { self.todo.lock().unwrap().quit = true; h.hang = Some("quit".into()) }
        }
    }

    fn end(&mut self, h: &mut Host) {
        self.todo.lock().unwrap().restart = true;
        h.hang = Some("power off".into());
    }

    fn repace(&mut self, now: u64) {
        self.pace = (Instant::now(), now);
        self.meter = (Instant::now(), now, self.meter.2);
    }

    fn tick(&mut self, h: &mut Host) -> u64 {
        self.collect(h);
        loop {
            // commands: wait for them while paused, otherwise just look
            loop {
                match self.rx.try_recv() {
                    Ok(c) => self.command(h, c),
                    Err(TryRecvError::Empty) => break,
                    Err(TryRecvError::Disconnected) => { self.command(h, Cmd::Quit); break }
                }
            }
            if h.hang.is_some() { break }
            if h.sim.now_fs >= self.stop_at { self.paused = true; self.stop_at = u64::MAX }
            if !self.paused { break }
            self.publish(h);
            match self.rx.recv() { Ok(c) => self.command(h, c), Err(_) => self.command(h, Cmd::Quit) }
        }
        if self.last_out.elapsed() >= PUBLISH { self.publish(h) }
        if self.speed > 0.0 {
            // sleep off any lead over the requested speed
            let due = (h.sim.now_fs.saturating_sub(self.pace.1)) as f64 / 1e15 / self.speed;
            let lead = due - self.pace.0.elapsed().as_secs_f64();
            if lead > 0.002 { std::thread::sleep(Duration::from_secs_f64(lead.min(0.05))) }
            // after falling behind, do not race to catch up
            if lead < -0.25 { self.repace(h.sim.now_fs) }
        }
        (h.sim.now_fs + SLICE).min(self.stop_at)
    }

    /// Fold what happened since the last call into the accumulated views.
    fn collect(&mut self, h: &mut Host) {
        if let Some(v) = &mut h.sim.soc.trace {
            for (t, p) in v.drain(..) {
                self.edges.push(t, p);
                if let Some(x) = self.spi.feed(t, p) {
                    self.seen += 1;
                    self.transfers.push_back(x);
                    if self.transfers.len() > 2000 { self.transfers.pop_front(); }
                }
            }
        }
        for i in 0..2 {
            let c = &h.sim.cpu[i];
            if !c.sleeping && !c.halted { *self.hot[i].entry(c.r[15] & !1).or_default() += 1.0 }
        }
        self.slack = self.slack.min(h.sim.soc.hstx.min_slack);
        h.sim.soc.hstx.min_slack = u64::MAX;
        if h.sim.now_fs >= self.next_sample {
            let c = counters(h);
            let us = (c.t - self.prev.t).max(1) as f64 / FS_PER_US as f64;
            let l = loads(&self.prev, &c);
            let rate = |a: u64, b: u64| (b.saturating_sub(a) as f64 / us) as f32;
            self.history.push_back(Sample {
                t: c.t,
                load: [l[0] as f32, l[1] as f32],
                slack_ns: if self.slack == u64::MAX { f32::NAN } else { self.slack as f32 / NS as f32 },
                miss_per_us: [rate(self.prev.miss[0], c.miss[0]), rate(self.prev.miss[1], c.miss[1])],
                contention: rate(self.prev.cont, c.cont),
                spi_mbyte_s: rate(self.prev.spi, c.spi),
            });
            if self.history.len() > 600 { self.history.pop_front(); }
            for m in &mut self.hot { m.retain(|_, v| { *v *= 0.97; *v > 0.05 }) }
            self.prev = c;
            self.slack = u64::MAX;
            self.next_sample = h.sim.now_fs + SAMPLE;
        }
        if let Some(i) = h.sim.soc.hstx.mon.image.take() { self.image = Some(Arc::new(i)) }
        if self.want_eye && h.sim.soc.hstx.cap.len() >= EYE_SYMS {
            self.want_eye = false;
            h.sim.soc.hstx.cap_len = 0;
            let sym = std::mem::take(&mut h.sim.soc.hstx.cap);
            let (out, fs, mbps) = (self.out.clone(), h.sim.now_fs, 1e10 / h.sim.soc.hstx.mon.pix_fs.max(1) as f64);
            std::thread::spawn(move || {
                let shot = measure_eye(sym, fs, mbps);
                *out.eye.lock().unwrap() = Some(Arc::new(shot));
                out.seq.fetch_add(1, Relaxed);
            });
        }
    }

    fn publish(&mut self, h: &mut Host) {
        let now = h.sim.now_fs;
        let wall = self.meter.0.elapsed().as_secs_f64();
        if wall > 0.5 { self.meter = (Instant::now(), now, (now - self.meter.1) as f64 / 1e15 / wall) }
        let c = counters(h);
        let l = loads(&self.prev_out, &c);
        self.prev_out = c;
        let s = &h.sim;
        let mhz = s.soc.sys_hz as f64 / 1e6;
        let cpu = [0, 1].map(|i| {
            let c = &s.cpu[i];
            let mut by: BTreeMap<&str, f64> = BTreeMap::new();
            for pc in self.hot[i].keys() {
                if !self.names.contains_key(pc) { let n = s.soc.sym(*pc); self.names.insert(*pc, n.split('+').next().unwrap().to_string()); }
            }
            for (pc, v) in &self.hot[i] { *by.entry(&self.names[pc]).or_default() += v }
            let sum: f64 = by.values().sum::<f64>().max(1e-9);
            let mut hot: Vec<(String, f64)> = by.into_iter().map(|(k, v)| (k.to_string(), v / sum)).collect();
            hot.sort_by(|a, b| b.1.total_cmp(&a.1));
            hot.truncate(14);
            CpuView {
                r: c.r, xpsr: c.xpsr(), other_sp: c.other_sp, at: s.soc.sym(c.r[15]), exception: c.ipsr, instrs: c.instrs, load: l[i], sp_min: c.sp_min, hot,
                state: if c.fault.is_some() { "fault" } else if c.halted { "held in reset" } else if c.sleeping { "sleeping (WFE/WFI)" } else if c.ipsr != 0 { "handling an exception" } else { "running" },
                irq: (0..64).filter(|k| c.irq_count[*k] > 0).map(|k| IrqView { irq: k, count: c.irq_count[k], mean_us: c.isr_cyc[k] as f64 / c.irq_count[k] as f64 / mhz, max_us: c.isr_max[k] as f64 / mhz }).collect(),
            }
        });
        let m = &s.soc.hstx.mon;
        let ft = &m.frame_times;
        let refresh = if ft.len() > 10 && m.locked { 10e15 / (ft[ft.len() - 1] - ft[ft.len() - 11]) as f64 } else { 0.0 };
        let video = Video {
            locked: m.locked, mode: m.mode.map_or("no signal", |x| x.name), pixel_mhz: if m.pix_fs == 0 { 0.0 } else { 1e9 / m.pix_fs as f64 }, ok: m.ok, bad: m.bad, refresh_hz: refresh,
            polarity_ok: m.polarity_ok, fifo: s.soc.hstx.fifo.len(), words: s.soc.hstx.words, underruns: s.soc.hstx.underruns, garbage: m.garbage_syms, beam: m.beam(),
        };
        let mut events: Vec<(u64, String)> = m.events.iter().rev().take(400).map(|e| (e.t, e.what.clone())).collect();
        events.extend(s.soc.warnings.iter().map(|w| {
            // warnings carry their time as text: "12.3456 ms: ..."
            let (t, x) = w.split_once(" ms: ").unwrap_or(("0", w));
            ((t.trim().parse::<f64>().unwrap_or(0.0) * FS_PER_MS as f64) as u64, x.to_string())
        }));
        events.extend(s.cpu.iter().flat_map(|c| c.fault_log.iter().map(|f| (now, f.clone()))));
        events.sort_by_key(|e| e.0);
        let snap = Snapshot {
            fs: now, paused: self.paused, speed: self.meter.2, sys_mhz: mhz, hstx_mhz: s.soc.hstx_hz as f64 / 1e6, reboots: s.reboots, fault: s.fault().cloned(), scene: self.scene.load(Relaxed) as usize,
            cpu, video, image: self.image.clone(), xip: [0, 1].map(|i| (s.soc.xip.hits[i], s.soc.xip.misses[i])),
            dma: s.soc.dma.ch.iter().enumerate().map(|(i, c)| DmaView { ch: i, read: c.read, write: c.write, count: c.count, ctrl: c.ctrl, busy: c.busy, xfers: c.xfers, triggers: c.triggers }).collect(),
            sm: s.soc.pio.iter().flat_map(|p| p.sm.iter().enumerate().map(move |(i, m)| SmView { pio: p.id, sm: i, en: m.en, pc: m.pc, ins: p.mem[m.pc as usize & 31], stalled: m.stalled, tx: m.tx.len(), rx: m.rx.len(), pushes: m.pushes })).collect(),
            ram: Arc::new(s.soc.ram.clone()), regs: Arc::new(s.soc.peek_registers()), pins: s.soc.pins, edges: Some(self.edges.clone()), wire: h.si.as_ref().map(|s| Arc::new((s.c.clone(), s.recent()))), transfers: Arc::new(self.transfers.iter().rev().take(400).rev().cloned().collect()), transfers_seen: self.seen,
            history: self.history.iter().copied().collect(), usb_log: Arc::new(tail(&s.soc.usb.log)), host_log: Arc::new(h.log.iter().rev().take(2000).rev().cloned().collect()),
            events: Arc::new(events), wires_cm: self.cfg.wires_cm, serial: self.cfg.serial, hold: self.hold,
        };
        *self.out.snap.lock().unwrap() = Arc::new(snap);
        self.out.seq.fetch_add(1, Relaxed);
        self.last_out = Instant::now();
        // the monitor redraws at the pace the viewer can show
        h.sim.soc.hstx.mon.capture_req = true;
    }
}

/// The end of the serial log. It grows without limit and is copied for every
/// snapshot.
fn tail(log: &[u8]) -> String {
    let mut l = &log[log.len().saturating_sub(100_000)..];
    if l.len() < log.len() { l = &l[l.iter().position(|b| *b == b'\n').map_or(0, |i| i + 1)..] }
    String::from_utf8_lossy(l).to_string()
}

const EYE_SYMS: usize = 1600;

fn measure_eye(sym: Vec<[u16; 3]>, fs: u64, mbps: f64) -> EyeShot {
    let mut lanes: [Vec<bool>; 4] = Default::default();
    for s in &sym {
        for b in 0..10 {
            lanes[0].push(b < 5);
            for l in 0..3 { lanes[l + 1].push(s[l] >> b & 1 != 0) }
        }
    }
    let (eyes, density) = si::tmds_eyes_drawn(&TmdsCfg::new(mbps), &lanes, 1);
    EyeShot { fs, mbps, eyes, density, symbols: sym }
}

impl Worker {
    fn run(self, mut cfg: Config, mut rx: Receiver<Cmd>) {
        let (mut speed, mut hold, mut paused) = (1.0, false, cfg.paused);
        let mut first = None;
        loop {
            let mut sim = Sim::new(&self.elf, Params::default(), Timing::default());
            sim.soc.usb.attached = true;
            sim.soc.usb.monitor_open = cfg.serial;
            sim.soc.trace = Some(vec![]);
            let mut h = Host::new(sim);
            h.seed(cfg.seed);
            if let Some(cm) = cfg.wires_cm {
                let mut s = SpiSi::new(SpiCfg::new(cm), cfg.seed.wrapping_mul(0x9e37_79b9_7f4a_7c15));
                s.set_host_drive(33.0); // ESP32-S3 reset default: 20 mA
                h.si = Some(s);
                h.sim.soc.log_out = true;
            }
            h.attach();
            let (todo, scene): (Arc<Mutex<Todo>>, Arc<AtomicU64>) = Default::default();
            // The driver owns the command queue while the machine runs and
            // hands it back afterwards.
            let now = Instant::now();
            let d = Driver {
                rx, out: self.out.clone(), cfg: cfg.clone(), todo: todo.clone(), scene: scene.clone(), paused, stop_at: u64::MAX, speed, hold,
                pace: (now, 0), meter: (now, 0, 0.0), last_out: now - PUBLISH, edges: Edges::new(1 << 20), spi: Default::default(), transfers: VecDeque::new(), seen: 0,
                history: VecDeque::new(), prev: Default::default(), prev_out: Default::default(), next_sample: SAMPLE, slack: u64::MAX, hot: Default::default(), want_eye: false, image: None, names: HashMap::new(),
            };
            let d = Arc::new(Mutex::new(d));
            let t = d.clone();
            h.tick = Some(Box::new(move |h| t.lock().unwrap().tick(h)));
            // From here on the demo changes the host behind our back, through the
            // pointer in `api`. So this function must not hold a reference to it
            // while the demo runs, only a pointer.
            let demo = Demo::load(&cfg.dll);
            let p = Box::into_raw(Box::new(h));
            let api = unsafe { (*p).api() };
            demo.sym::<extern "C" fn(*const HostApi)>("demo_bind")(&api);
            self.play(&demo, p, &d, &todo, &scene, first.take());
            let mut h = unsafe { Box::from_raw(p) };
            // Stopped: power cycle, quit, or a fault that stays on show.
            let mut fault = h.sim.fault().is_some();
            while fault && !todo.lock().unwrap().quit && !todo.lock().unwrap().restart {
                let mut g = d.lock().unwrap();
                g.paused = true;
                g.publish(&mut h);
                match g.rx.recv() { Ok(c) => g.command(&mut h, c), Err(_) => return }
                fault = h.sim.fault().is_some();
            }
            demo.unload();
            h.tick = None;
            let done = todo.lock().unwrap().quit;
            first = Some(scene.load(Relaxed) as usize).filter(|s| *s > 0);
            drop(h);
            let g = Arc::try_unwrap(d).ok().expect("tick dropped with the host").into_inner().unwrap();
            (rx, cfg, speed, hold, paused) = (g.rx, g.cfg, g.speed, g.hold, false);
            if done { return }
        }
    }

    /// The ESP32's program: the demo's setup and loop, as on the real board.
    fn play(&self, demo: &Demo, h: *mut Host, d: &Arc<Mutex<Driver>>, todo: &Arc<Mutex<Todo>>, scene: &AtomicU64, first: Option<usize>) {
        let count = demo.sym::<extern "C" fn() -> i32>("demo_scene_count")() as usize;
        let name = demo.sym::<extern "C" fn(i32) -> *const i8>("demo_scene_name");
        *self.scenes.lock().unwrap() = (0..count).map(|i| unsafe { std::ffi::CStr::from_ptr(name(i as i32)).to_string_lossy().to_string() }).collect();
        let goto = demo.sym::<extern "C" fn(i32)>("demo_goto");
        let at = demo.sym::<extern "C" fn() -> i32>("demo_scene");
        let step = demo.sym::<extern "C" fn()>("demo_loop");
        let stopped = || unsafe { (*h).hang.is_some() };
        demo.sym::<extern "C" fn()>("demo_setup")();
        if let Some(s) = first { if !stopped() { goto(s as i32) } }
        while !stopped() {
            let before = at();
            scene.store(before as u64, Relaxed);
            step();
            let (jump, reset) = { let mut t = todo.lock().unwrap(); (t.scene.take(), std::mem::take(&mut t.reset)) };
            if stopped() { break }
            if reset {
                demo.sym::<extern "C" fn()>("sdk_reset_pin")();
                demo.sym::<extern "C" fn(u32) -> i32>("sdk_wait")(3000);
                demo.sym::<extern "C" fn(u8, u8)>("sdk_config")(1, 0);
                goto(before);
            }
            if let Some(s) = jump { goto(s.min(count - 1) as i32) }
            else if at() != before && d.lock().unwrap().hold { goto(before) }
        }
    }
}
