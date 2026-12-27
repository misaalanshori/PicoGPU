//! picogpu-sim: run the real firmware ELF and the real demo against each other
//! and check video timing, SPI integrity and behaviour.

mod gaptest;
mod vmtest;

use rp2350::cpu::Timing;
use rp2350::host::{self, Demo, Host};
use rp2350::sim::*;
use rp2350::soc::*;
use rp2350::{monitor, png, si};

#[derive(Clone)]
pub struct Opts {
    pub elf: String,
    pub dll: String,
    pub out: String,
    pub p: Params,
    pub tm: Timing,
    pub serial: bool,
    pub overhead: u64,
    pub seed: u64,
    pub ms: f64,
    pub verbose: bool,
    pub shots: bool,
    pub list: Vec<usize>,
    pub hz: (u32, u32),
    pub miso_ns: i64,
    pub toggle: bool,
    /// The serial monitor is open but never reads.
    pub stuck: bool,
    /// `script`: compiled file, calls to make, procedure to schedule at VBLANK.
    pub amx: String,
    pub calls: Vec<String>,
    pub schedule: Vec<String>,
    pub profile: u8,
    pub prof: String,
    pub mode: u8,
    /// Analog wires: None = ideal.
    pub wires: Option<si::SpiCfg>,
}

fn parse() -> (String, Opts) {
    let a: Vec<String> = std::env::args().skip(1).collect();
    let mut o = Opts {
        elf: "../.pio/build/rp2350_fast/firmware.elf".into(), dll: "out/demo.dll".into(), out: "out".into(), p: Params::default(),
        tm: Timing::default(), serial: true, overhead: 100, seed: 1, ms: 1000.0, verbose: false, shots: false, list: vec![], hz: (0, 0), miso_ns: 0, toggle: false, stuck: false, amx: "out/vmtest.amx".into(), calls: vec![], schedule: vec![], profile: 1, prof: String::new(), mode: 0, wires: None,
    };
    let mut i = 1;
    while i < a.len() {
        let v = || a.get(i + 1).unwrap_or_else(|| panic!("{} needs a value", a[i])).clone();
        match a[i].as_str() {
            "--elf" => { o.elf = v(); i += 1 }
            "--dll" => { o.dll = v(); i += 1 }
            "--out" => { o.out = v(); i += 1 }
            "--amx" => { o.amx = v(); i += 1 }
            "--call" => { o.calls.push(v()); i += 1 }
            "--schedule" => { o.schedule.push(v()); i += 1 }
            "--profile" => { let x = v(); o.profile = u8::from_str_radix(x.trim_start_matches("0x"), 16).unwrap(); i += 1 }
            "--mode" => { o.mode = v().parse().unwrap(); i += 1 }
            "--ms" => { o.ms = v().parse().unwrap(); i += 1 }
            "--seed" => { o.seed = v().parse().unwrap(); i += 1 }
            "--overhead" => { o.overhead = v().parse().unwrap(); i += 1 }
            "--no-replay" => o.tm.replay = false,
            "--prof" => { o.prof = v(); i += 1 }
            "--slow" => { o.tm.scale_pct = v().parse().unwrap(); i += 1 }
            "--flash-extra" => { o.p.flash_extra = v().parse().unwrap(); i += 1 }
            "--dreq" => { o.p.dreq_latency = v().parse().unwrap(); o.p.pio_dreq = o.p.dreq_latency; i += 1 }
            "--cache-seed" => { o.p.cache_seed = v().parse().unwrap(); i += 1 }
            "--bus-priority" => { o.p.bus_priority = Some(u32::from_str_radix(v().trim_start_matches("0x"), 16).unwrap()); i += 1 }
            "--no-e9" => o.p.erratum_e9 = false,
            "--serial-stuck" => o.stuck = true,
            "--chain" => { o.p.chain_latency = v().parse().unwrap(); i += 1 }
            "--wire" => { o.p.wire_delay = v().parse::<u64>().unwrap() * 1_000_000; i += 1 }
            "--scenes" => { o.list = v().split(',').map(|x| x.parse().unwrap()).collect(); i += 1 }
            "--spi-mhz" => { o.hz.0 = (v().parse::<f64>().unwrap() * 1e6) as u32; i += 1 }
            "--read-mhz" => { o.hz.1 = (v().parse::<f64>().unwrap() * 1e6) as u32; i += 1 }
            "--miso-ns" => { o.miso_ns = v().parse().unwrap(); i += 1 }
            "--wires-cm" => { o.wires = Some(si::SpiCfg::new(v().parse().unwrap())); i += 1 }
            "--wire-opt" => {
                // name=value[,name=value]: overrides for --wires-cm
                let w = o.wires.as_mut().expect("--wire-opt needs --wires-cm first");
                for kv in v().split(',') {
                    let (k, x) = kv.split_once('=').unwrap();
                    let x: f64 = x.parse().unwrap();
                    match k {
                        "z0" => w.z0 = x,
                        // given values win over the drive settings the software makes
                        "rhost" => w.fixed_host = Some((x, w.fixed_host.map_or(2.0, |f| f.1))),
                        "trhost" => w.fixed_host = Some((w.fixed_host.map_or(33.0, |f| f.0), x)),
                        "rgpu" => w.fixed_gpu = Some((x, w.fixed_gpu.map_or(4.0, |f| f.1))),
                        "trgpu" => w.fixed_gpu = Some((w.fixed_gpu.map_or(40.0, |f| f.0), x)),
                        "rs" => w.r_series = x, "c" => w.c_load = x, "couple" => w.couple = x, "ground" => w.ground = x, "vhi" => w.vt_hi = x,
                        "vlo" => w.vt_lo = x, "vhost" => w.vt_host = x, "noise" => w.noise_mv = x, "spread" => w.spread = x,
                        _ => panic!("unknown wire option {}", k),
                    }
                }
                i += 1;
            }
            "--toggle-serial" => o.toggle = true,
            "--osr-full" => o.p.osr_full_on_restart = true,
            "--no-e5" => o.p.erratum_e5 = false,
            "--fifo-flush" => o.p.hstx_en0_flushes_fifo = true,
            "--no-serial" => o.serial = false,
            "--shots" => o.shots = true,
            "-v" => o.verbose = true,
            x => panic!("unknown option {}", x),
        }
        i += 1;
    }
    (a.get(0).cloned().unwrap_or("help".into()), o)
}

fn boot(o: &Opts) -> Host {
    let elf = load_elf(&o.elf);
    let mut s = Sim::new(&elf, o.p.clone(), o.tm);
    s.soc.usb.attached = true;
    s.soc.usb.monitor_open = o.serial;
    s.soc.usb.stuck = o.stuck;
    s.soc.ram[0x80000..0x82000].fill(STACK_FILL); // to see later how deep the stacks got
    // Run until Core 0 reaches the main loop (Core 1 launched), at most 8 s.
    while s.now_fs < 8000 * FS_PER_MS && s.fault().is_none() {
        s.run_ms(20.0);
        if s.cpu[1].instrs > 0 { break }
    }
    s.run_ms(20.0);
    let mut h = Host::new(s);
    h.seed(o.seed);
    h.overhead_pct = o.overhead;
    h.hz = o.hz;
    h.miso_sample_delay = o.miso_ns * 1_000_000;
    if let Some(w) = &o.wires {
        let mut s = si::SpiSi::new(w.clone(), o.seed.wrapping_mul(0x9e37_79b9_7f4a_7c15));
        s.set_host_drive(33.0); // ESP32-S3 reset default: 20 mA
        h.si = Some(s);
        h.sim.soc.log_out = true;
    }
    h.attach();
    h.echo = o.verbose;
    h
}

fn shot(h: &mut Host, path: &str) -> Option<monitor::Image> {
    h.sim.soc.hstx.mon.image = None;
    h.sim.soc.hstx.mon.capture_req = true;
    for _ in 0..8 {
        h.t += 17 * FS_PER_MS;
        h.catch_up();
        if h.sim.soc.hstx.mon.image.is_some() { break }
    }
    let im = h.sim.soc.hstx.mon.image.take();
    if let Some(i) = &im { if !path.is_empty() { png::write(path, i.w, i.h, &i.px) } }
    im
}

/// Decode the serial bits on the HSTX pins and compare them with the picture.
fn serial_matches(h: &mut Host) -> Result<usize, String> {
    let im = shot(h, "").ok_or("no picture")?;
    // Into active video, early enough for some whole lines
    for _ in 0..200 { if (100..400).contains(&h.sim.soc.hstx.mon.beam().0) { break } h.delay_us(100) }
    h.sim.soc.hstx.cap.clear();
    h.sim.soc.hstx.cap_len = 5_000;
    h.delay_us(250);
    h.sim.soc.hstx.cap_len = 0;
    let cap = std::mem::take(&mut h.sim.soc.hstx.cap);
    match h.sim.soc.hstx.check_serial(&cap, &im)? { 0 => Err("no complete line captured".into()), n => Ok(n) }
}

/// One line of video health since the counters were last reset.
fn video_line(h: &Host, from: (u64, u64, u64)) -> String {
    let m = &h.sim.soc.hstx.mon;
    let mode = m.mode.map_or("-", |m| m.name);
    format!("{} frames ok {} bad {} underruns {} {}{}", mode, m.ok - from.0, m.bad - from.1, h.sim.soc.hstx.underruns - from.2, if m.locked { "LOCKED" } else { "NO SIGNAL" }, m.deviation.as_ref().map_or(String::new(), |d| format!("  DEVIATION: {}", d)))
}

fn counters(h: &Host) -> (u64, u64, u64) {
    let m = &h.sim.soc.hstx.mon;
    (m.ok, m.bad, h.sim.soc.hstx.underruns)
}

fn dump(h: &Host, n: usize) {
    println!("    {}", stacks(h));
    for w in h.sim.soc.warnings.iter().take(n) { println!("    warn: {}", w) }
    for e in h.sim.soc.hstx.mon.events.iter().rev().take(n).rev() { println!("    video {:9.3} ms: {}", e.t as f64 / FS_PER_MS as f64, e.what) }
    for (t, g) in h.sim.soc.hstx.underrun_log.iter().take(n) { println!("    underrun at {:.3} ms, gap {:.3} us", *t as f64 / FS_PER_MS as f64, *g as f64 / 1e9) }
    if let Some(f) = h.sim.fault() { println!("    FAULT: {}", f) }
}

/// A firmware that needs no host. `calibrate.py` runs demos with it that are
/// known to work on the board.
fn cmd_run(o: Opts) {
    let mut s = Sim::new(&load_elf(&o.elf), o.p.clone(), o.tm);
    s.soc.usb.attached = true;
    s.soc.usb.monitor_open = o.serial;
    s.soc.hstx.mon.hdmi = true;
    while s.now_fs < 9000 * FS_PER_MS && s.soc.hstx.words == 0 && s.fault().is_none() { s.run_ms(5.0) }
    let (mut row, mut ok) = (String::new(), 0);
    for _ in 0..(o.ms / 100.0).ceil() as usize {
        s.run_ms(100.0);
        row += &format!(" {}", s.soc.hstx.mon.ok - ok);
        ok = s.soc.hstx.mon.ok;
    }
    let (q, m) = (&s.soc.hstx, &s.soc.hstx.mon);
    let mhz = s.soc.sys_hz as f64 / 1e6;
    println!("{} MHz, good frames per 100 ms:{}", mhz, row);
    println!("bad frames {}, invalid commands {}, underruns {}, longest video interrupt {:.1} us, flash misses {} + {}", m.bad, q.bad_cmds, q.underruns, s.cpu[1].isr_max[10] as f64 / mhz, s.soc.xip.misses[0], s.soc.xip.misses[1]);
    for e in m.events.iter().take(8) { println!("  {:8.1} ms: {}", e.t as f64 / FS_PER_MS as f64, e.what) }
    for w in s.soc.warnings.iter().take(8) { println!("  warn: {}", w) }
    if let Some(f) = s.fault() { println!("  FAULT: {}", f) }
    if o.serial { print!("{}", String::from_utf8_lossy(&s.soc.usb.log)) }
    println!("{}", if m.locked && q.bad_cmds + q.underruns == 0 { "PICTURE" } else { "NO PICTURE" });
}

/// Waiting loops are played back instead of interpreted (`cpu/lap.rs`). That
/// must not change anything: run each scene both ways and compare the complete
/// state of the chip and everything that left it.
fn cmd_replay(o: Opts) {
    use std::hash::{Hash, Hasher};
    let mut same = true;
    for scene in if o.list.is_empty() { vec![4] } else { o.list.clone() } {
        let run = |replay: bool| {
            let mut o = o.clone();
            o.tm.replay = replay;
            let mut h = boot(&o);
            h.sim.soc.trace = Some(vec![]);
            let d = Demo::load(&o.dll);
            let api = h.api();
            d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
            d.sym::<extern "C" fn()>("demo_setup")();
            if scene != 0 { d.sym::<extern "C" fn(i32)>("demo_goto")(scene as i32) }
            let step = d.sym::<extern "C" fn()>("demo_loop");
            let (t, w) = (h.t, std::time::Instant::now());
            while h.t < t + (o.ms * FS_PER_MS as f64) as u64 && h.hang.is_none() { step() }
            let speed = (h.t - t) as f64 / 1e15 / w.elapsed().as_secs_f64();
            d.unload();
            let (s, x) = (&h.sim, &mut std::collections::hash_map::DefaultHasher::new());
            (&s.soc.ram, &s.soc.trace, &s.soc.te_log, &s.soc.usb.log, s.soc.contention, s.soc.xip.hits, s.soc.xip.misses).hash(x);
            (s.soc.hstx.min_slack, s.soc.hstx.words, &s.soc.hstx.mon.frame_times, s.soc.peek_registers()).hash(x);
            for c in &s.cpu { (c.r, c.t, c.xpsr(), c.instrs, c.idle_cycles, c.isr_cyc, c.isr_max, c.trace).hash(x) }
            (x.finish(), speed)
        };
        let ((a, slow), (b, fast)) = (run(false), run(true));
        same &= a == b;
        println!("scene {:2}: {} at {:.2}x real time, {:.2}x without replay", scene, if a == b { "identical" } else { "DIFFERENT" }, fast, slow);
    }
    println!("{}", if same { "PASS" } else { "FAIL" });
}

fn cmd_boot(o: Opts) {
    let h = boot(&o);
    println!("{}", String::from_utf8_lossy(&h.sim.soc.usb.log));
    println!("booted at {:.1} ms; clk_sys {} MHz", h.sim.now_fs as f64 / FS_PER_MS as f64, h.sim.soc.sys_hz / 1_000_000);
    dump(&h, 50);
}

/// Run chosen scenes in this process, reporting video and log per scene.
fn cmd_demo(o: Opts) {
    let t0 = std::time::Instant::now();
    let mut h = boot(&o);
    let d = Demo::load(&o.dll);
    let api = h.api();
    d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
    let setup = d.sym::<extern "C" fn()>("demo_setup");
    let step = d.sym::<extern "C" fn()>("demo_loop");
    let goto = d.sym::<extern "C" fn(i32)>("demo_goto");
    let name = d.sym::<extern "C" fn(i32) -> *const i8>("demo_scene_name");
    let nm = |i: usize| unsafe { std::ffi::CStr::from_ptr(name(i as i32)).to_string_lossy().to_string() };
    h.t0 = h.t;
    if !o.prof.is_empty() { for c in h.sim.cpu.iter_mut() { c.prof = Some(Default::default()) } }
    setup();
    if !o.prof.is_empty() {
        // For tools/profile.py: core, address of 16 bytes of code, cycles, and those of them spent waiting for flash
        let mut text = String::new();
        for (k, c) in h.sim.cpu.iter_mut().enumerate() {
            for (pc, (cy, stall)) in c.prof.take().unwrap_or_default() { text += &format!("{} {:08x} {} {}\n", k, pc, cy, stall) }
        }
        std::fs::write(&o.prof, text).unwrap();
    }
    h.sim.soc.hstx.mon.watch = true;
    let list = if o.list.is_empty() { (0..18).collect() } else { o.list.clone() };
    for (k, i) in list.iter().enumerate() {
        let c0 = counters(&h);
        (h.sim.soc.hstx.mon.changed, h.sim.soc.hstx.mon.flicker) = (0, 0);
        if k > 0 || *i != 0 { goto(*i as i32) }
        let end = h.t + (o.ms * FS_PER_MS as f64) as u64;
        let mut loops = 0;
        while h.t < end && h.hang.is_none() { step(); loops += 1; }
        println!("scene {:2} {:18} loops {:4}  {}  new pictures {}{}", i, nm(*i), loops, video_line(&h, c0), h.sim.soc.hstx.mon.changed,
            match h.sim.soc.hstx.mon.flicker { 0..=2 => String::new(), n => format!("  FLICKER in {} frames", n) });
        if o.shots { shot(&mut h, &format!("{}/scene{:02}.png", o.out, i)); }
        if h.hang.is_some() { break }
    }
    println!("sim {:.0} ms, wall {:.1?}, undriven MISO bits {}, TE isr {} (too short {})", h.sim.now_fs as f64 / FS_PER_MS as f64, t0.elapsed(), h.undriven_reads, h.te_isr_calls, h.te_missed_short);
    if !o.verbose { for l in h.log.iter().filter(|l| l.1.contains("Capab") || l.1.contains("Error tests") || l.1.contains("FAIL") || l.1.contains("ctive profile")) { println!("    {}", l.1) } }
    dump(&h, 25);
}

const STACK_FILL: u8 = 0xA5;

/// Deepest use of both stacks: each has a bank of 4 KB, of which Core 1 owns the upper half.
pub fn stacks(h: &Host) -> String {
    let used = |bank: usize| 4096 - h.sim.soc.ram[bank..bank + 4096].iter().position(|b| *b != STACK_FILL).unwrap_or(4096);
    format!("stacks: core 0 {} bytes, core 1 {}", used(0x81000), used(0x80000))
}

/// Longest and mean handler time per interrupt, against the video line time.
fn isr_report(h: &Host) {
    let mhz = h.sim.soc.sys_hz as f64 / 1e6;
    let names = [(0, "TIMER0_0"), (3, "TIMER0_3"), (10, "DMA_IRQ_0"), (11, "DMA_IRQ_1"), (14, "USB"), (17, "PIO1_IRQ_0"), (21, "GPIO"), (46, "USER_0"), (47, "USER_1"), (48, "USER_2"), (49, "USER_3"), (50, "USER_4"), (51, "USER_5")];
    println!("    {}", stacks(h));
    for c in 0..2 {
        for (i, n) in names {
            let k = h.sim.cpu[c].irq_count[i];
            if k > 0 {
                println!("    core{} {:10} {:7} calls, handler mean {:6.2} us, max {:6.2} us", c, n, k,
                    h.sim.cpu[c].isr_cyc[i] as f64 / k as f64 / mhz, h.sim.cpu[c].isr_max[i] as f64 / mhz);
            }
        }
    }
}

/// Configure one profile per list entry and keep drawing on it.
fn cmd_profiles(o: Opts) {
    let mut h = boot(&o);
    let d = Demo::load(&o.dll);
    let api = h.api();
    d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
    d.sym::<extern "C" fn()>("sdk_hal_init")();
    let config = d.sym::<extern "C" fn(u8, u8)>("sdk_config");
    let send = d.sym::<extern "C" fn(u8, *const u8, u16)>("sdk_send");
    let query = d.sym::<extern "C" fn(u8, *const u8, u16, *mut u8, u32) -> i32>("sdk_query");
    let mut last = (0, 0, 0);
    for id in &o.list {
        let t = h.t;
        config(*id as u8, 0);
        let took = (h.t - t) as f64 / FS_PER_MS as f64;
        let c0 = counters(&h);
        let end = h.t + (o.ms * FS_PER_MS as f64) as u64;
        let mut n = 0u32;
        while h.t < end && h.hang.is_none() {
            // frame: begin, clear, some text and shapes, end
            send(0x12, std::ptr::null(), 0);
            let c = (n * 37) as u8;
            send(0x31, [c, c].as_ptr(), 2);
            let mut p = vec![10, 0, 10, 0, 0, 255, 255, 2];
            p.extend(b"PicoGPU sim\0");
            send(0x60, p.as_ptr(), p.len() as u16);
            send(0x13, std::ptr::null(), 0);
            n += 1;
        }
        let health = format!("{}  underrun slack {:.0} ns", video_line(&h, c0), std::mem::replace(&mut h.sim.soc.hstx.min_slack, u64::MAX) as f64 / 1e6);
        // an answered query means that all queued drawing is done
        let mut r = [0u8; 1];
        query(0xE1, std::ptr::null(), 0, r.as_mut_ptr(), 1);
        h.delay_us(20_000);
        let serial = match serial_matches(&mut h) { Ok(n) => format!("pins decode to {} correct lines", n), Err(e) => format!("FAIL: serial data: {}", e) };
        println!("profile {:#04x}: config {:6.2} ms  {}  {}", id, took, health, serial);
        if o.shots { shot(&mut h, &format!("{}/profile{:02x}.png", o.out, id)); }
        last = c0;
    }
    let _ = last;
    isr_report(&h);
    if o.verbose { println!("{}", String::from_utf8_lossy(&h.sim.soc.usb.log)) }
    let mut why = std::collections::BTreeMap::new();
    for e in &h.sim.soc.hstx.mon.events { *why.entry(e.what.clone()).or_insert(0) += 1 }
    for (k, v) in why.iter().take(12) { println!("    {:4}x {}", v, k) }
    dump(&h, if o.verbose { 40 } else { 0 });
}

/// SDK entry points for scripted tests.
struct Sdk {
    query: extern "C" fn(u8, *const u8, u16, *mut u8, u32) -> i32,
    send: extern "C" fn(u8, *const u8, u16),
    config: extern "C" fn(u8, u8),
    upload: extern "C" fn(u32, *const u8, u32),
    reset_pin: extern "C" fn(),
    wait: extern "C" fn(u32) -> i32,
}

impl Sdk {
    fn new(d: &Demo) -> Sdk {
        Sdk { query: d.sym("sdk_query"), send: d.sym("sdk_send"), config: d.sym("sdk_config"), upload: d.sym("sdk_upload"), reset_pin: d.sym("sdk_reset_pin"), wait: d.sym("sdk_wait") }
    }
    fn q<const N: usize>(&self, op: u8) -> Option<[u8; N]> {
        let mut r = [0u8; N];
        if (self.query)(op, std::ptr::null(), 0, r.as_mut_ptr(), N as u32) != 0 { Some(r) } else { None }
    }
    fn cmd(&self, op: u8, p: &[u8]) { (self.send)(op, p.as_ptr(), p.len() as u16) }
}

/// What GET_CAPABILITIES must answer.
const CAPS: u32 = 0xfdf867;

struct Rng(u64);
impl Rng {
    fn n(&mut self, m: u64) -> u64 { self.0 ^= self.0 << 13; self.0 ^= self.0 >> 7; self.0 ^= self.0 << 17; self.0 % m }
}

/// Compare what the monitor shows with the framebuffer being scanned out.
fn picture_matches(h: &mut Host, w: u32, hgt: u32, bpp: u32, mono: bool) -> Result<(), String> {
    let im = shot(h, "").ok_or("no picture")?;
    if !im.valid { return Err("captured frame was invalid".into()) }
    let fb = h.sim.var32("g_fb_front").unwrap() - 0x2000_0000;
    let (sx, sy) = (im.w / w, im.h / hgt);
    let exp = |v: u32, n: u32| { let mut o = v << (8 - n); let mut s = n; while s < 8 { o |= o >> s; s *= 2 } o & 255 };
    for y in 0..im.h {
        for x in 0..im.w {
            let i = (y / sy) * w + x / sx;
            let c = if bpp == 8 {
                let v = h.sim.soc.ram[(fb + i) as usize] as u32;
                if mono { v << 16 | v << 8 | v } else { exp(v >> 5, 3) << 16 | exp(v >> 2 & 7, 3) << 8 | exp(v & 3, 2) }
            } else {
                let o = (fb + i * 2) as usize;
                let v = h.sim.soc.ram[o] as u32 | (h.sim.soc.ram[o + 1] as u32) << 8;
                exp(v >> 11, 5) << 16 | exp(v >> 5 & 63, 6) << 8 | exp(v & 31, 5)
            };
            let got = im.px[(y * im.w + x) as usize];
            if got != c { return Err(format!("pixel {},{} shows {:06x}, framebuffer has {:06x}", x, y, got, c)) }
        }
    }
    Ok(())
}

const PROFILES: [(u8, u32, u32, u32); 6] = [(0x01, 320, 240, 8), (0x02, 640, 480, 8), (0x03, 320, 180, 8), (0x04, 640, 360, 8), (0x11, 320, 240, 16), (0x12, 320, 180, 16)];

/// Every resolution with every kind of pixel it has: ID, size, scale, bits, signal.
const MODES: [(u8, u32, u32, u32, u32, &str); 32] = [
    (0x01, 320, 240, 2, 8, "640x480p60"), (0x02, 640, 480, 1, 8, "640x480p60"), (0x03, 320, 180, 4, 8, "1280x720p60"), (0x04, 640, 360, 2, 8, "1280x720p60"),
    (0x05, 640, 360, 2, 8, "1280x720p60"), (0x06, 848, 480, 1, 8, "848x480p60"), (0x07, 400, 300, 2, 8, "800x600p60"), (0x08, 512, 384, 2, 8, "1024x768p60"),
    (0x09, 640, 480, 1, 8, "640x480p60"), (0x0a, 640, 360, 2, 8, "1280x720p60"), (0x0b, 848, 480, 1, 8, "848x480p60"),
    (0x11, 320, 240, 2, 16, "640x480p60"), (0x12, 320, 180, 4, 16, "1280x720p60"), (0x13, 640, 360, 2, 16, "1280x720p60"), (0x14, 400, 300, 2, 16, "800x600p60"),
    (0x15, 512, 384, 2, 16, "1024x768p60"), (0x16, 424, 240, 2, 16, "848x480p60"), (0x17, 480, 270, 4, 16, "1920x1080p30"),
    (0x18, 512, 384, 2, 16, "1024x768p60"),
    (0x21, 640, 480, 1, 4, "640x480p60"), (0x22, 800, 600, 1, 4, "800x600p60"), (0x23, 1024, 768, 1, 4, "1024x768p60"), (0x24, 1280, 720, 1, 4, "1280x720p60"),
    (0x51, 1280, 720, 1, 2, "1280x720p60"), (0x52, 1280, 720, 1, 2, "1280x720p60"), (0x53, 1024, 768, 1, 2, "1024x768p60"), (0x54, 1600, 900, 1, 2, "1600x900p60"),
    (0x55, 1680, 1050, 1, 2, "1680x1050p60"), (0x61, 1920, 1080, 1, 1, "1920x1080p60"), (0x62, 1920, 1080, 1, 1, "1920x1080p30"), (0x63, 1280, 720, 1, 1, "1280x720p60"),
    (0x64, 2560, 1440, 1, 1, "2560x1440p30"),
];

/// What a pixel of a format looks like on the monitor, which spreads the bits that it
/// gets over the whole range.
fn shown(format: u8, palette: &[u16], v: u16) -> u32 {
    let wide = |v: u32, bits: u32| { let mut o = v << (8 - bits); let mut n = bits; while n < 8 { o |= o >> n; n *= 2 } o & 0xff };
    let rgb565 = |c: u16| { let c = c as u32; wide(c >> 11, 5) << 16 | wide(c >> 5 & 63, 6) << 8 | wide(c & 31, 5) };
    let mix = |r: u32, g: u32, b: u32| rgb565((((r * 31 + 127) / 255) << 11 | ((g * 63 + 127) / 255) << 5 | (b * 31 + 127) / 255) as u16);
    let k = v as u32;
    match format {
        0x00 => wide(k >> 5, 3) << 16 | wide(k >> 2 & 7, 3) << 8 | wide(k & 3, 2),
        0x01 => k * 0x010101,
        0x10 => rgb565(v),
        0x20 => mix((k >> 3) * 255, (k >> 1 & 3) * 85, (k & 1) * 255),
        0x21 => mix(k * 17, k * 17, k * 17),
        0x51 => mix(k * 85, k * 85, k * 85),
        0x61 => mix(k * 255, k * 255, k * 255),
        // Sent with 8 bits: exact greys, or RGB332
        0x62 => {
            let grey = |c: u16| { let (r, g, b) = ((c >> 11) as i32, (c >> 6 & 31) as i32, (c & 31) as i32); r == b && (g - r).abs() <= 1 };
            let c = palette[k as usize] as u32;
            if grey(palette[0]) && grey(palette[1]) { wide(c >> 5 & 63, 6) * 0x010101 }
            else { wide(((c >> 11) * 7 + 15) / 31, 3) << 16 | wide(((c >> 5 & 63) * 7 + 31) / 63, 3) << 8 | wide(((c & 31) * 3 + 15) / 31, 2) }
        }
        _ => rgb565(palette[k as usize]),
    }
}

/// Shapes in every pixel format of a profile must arrive on the monitor, also while
/// the GPU is as busy as it can be, and with sound where there is room for it.
fn cmd_modes(o: Opts) {
    let mut failed = false;
    for &i in &o.list {
        let (id, w, hgt, scale, bpp, signal) = MODES[i];
        let mut h = boot(&o);
        let d = Demo::load(&o.dll);
        let api = h.api();
        d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
        d.sym::<extern "C" fn()>("sdk_hal_init")();
        let k = Sdk::new(&d);
        let mut errs: Vec<String> = vec![];
        let mut r = Rng(o.seed | 1);
        (k.config)(id, 0);
        if k.q::<1>(0xE0) != Some([0]) || k.q::<1>(0xE1) != Some([id]) { println!("FAIL mode {:#04x}: SYSTEM_CONFIG fails", id); failed = true; continue }
        let vram = u32::from_le_bytes(k.q::<4>(0xE2).unwrap_or_default());
        let formats: &[u8] = match bpp { 16 => &[0x10], 8 => &[0x00, 0x01, 0x02, 0x00], 4 => &[0x20, 0x21, 0x22], 2 => &[0x51, 0x52], _ => &[0x61, 0x62, 0x61] };
        // Commands only wait there; more of them than the GPU can draw would pile up
        let collects = matches!(id, 0x09..=0x0b | 0x18);
        let mut slack = u64::MAX;
        for (round, &f) in formats.iter().enumerate() {
            if round > 0 { k.cmd(0x14, &[f]) }
            let index = matches!(f, 0x02 | 0x22 | 0x52 | 0x62);
            let palette: Vec<u16> = (0..1u32 << bpp.min(8)).map(|_| r.n(65536) as u16).collect();
            if index { let mut p = vec![0u8]; for c in &palette { p.extend(c.to_le_bytes()) } k.cmd(0x18, &p) }
            if k.q::<1>(0xE0) != Some([0]) { errs.push(format!("format {:#04x} is refused", f)); continue }
            let mask = ((1u32 << bpp) - 1) as u16;
            let mut canvas = vec![0u16; (w * hgt) as usize];
            k.cmd(0x31, &[0, 0]);
            for _ in 0..120 {
                let (rw, rh) = (1 + r.n(w as u64 / 2) as u32, 1 + r.n(hgt as u64 / 3) as u32);
                let (x, y, c) = (r.n((w - rw) as u64) as u32, r.n((hgt - rh) as u64) as u32, r.n(65536) as u16 & mask);
                let mut p = vec![0x05u8];
                for v in [x, y, rw, rh] { p.extend((v as u16).to_le_bytes()) }
                p.extend(c.to_le_bytes());
                k.cmd(0x30, &p);
                for yy in y..y + rh { canvas[(yy * w + x) as usize..(yy * w + x + rw) as usize].fill(c) }
            }
            k.cmd(0x13, &[]);
            k.q::<1>(0xE0);
            h.delay_us(120_000);
            let c0 = counters(&h);
            h.sim.soc.hstx.min_slack = u64::MAX;
            for busy in [false, true] {
                let what = format!("format {:#04x}{}", f, if busy { ", busy" } else { "" });
                h.sim.soc.hstx.mon.image = None;
                h.sim.soc.hstx.mon.capture_req = true;
                for _ in 0..200 {
                    // Copied onto itself the picture stays the same
                    if busy { let mut p = vec![]; for v in [0, 0, w, hgt, 0, 0] { p.extend((v as u16).to_le_bytes()) } p.push(0); k.cmd(0x33, &p); k.q::<1>(0xE0); if collects { h.delay_us(4000) } } else { h.delay_us(1000) }
                    if h.sim.soc.hstx.mon.image.is_some() { break }
                }
                let Some(im) = h.sim.soc.hstx.mon.image.take() else { errs.push(format!("{}: no picture", what)); continue };
                if o.shots && !busy { png::write(&format!("{}/mode{:02x}_{:02x}.png", o.out, id, f), im.w, im.h, &im.px) }
                if !im.valid { errs.push(format!("{}: the captured frame was invalid", what)) }
                if (im.w, im.h) != (w * scale, hgt * scale) { errs.push(format!("{}: picture of {}x{}", what, im.w, im.h)); continue }
                let bad: Vec<u32> = (0..im.w * im.h).filter(|n| im.px[*n as usize] != shown(f, &palette, canvas[(n / im.w / scale * w + n % im.w / scale) as usize])).collect();
                if let Some(n) = bad.first() {
                    errs.push(format!("{}: {} wrong pixels, the first at {},{}: {:06x} instead of {:06x}", what, bad.len(), n % im.w, n / im.w, im.px[*n as usize], shown(f, &palette, canvas[(n / im.w / scale * w + n % im.w / scale) as usize])));
                }
            }
            slack = slack.min(h.sim.soc.hstx.min_slack);
            let c1 = counters(&h);
            if c1.1 != c0.1 || c1.2 != c0.2 { errs.push(format!("format {:#04x}: {} bad frames, {} underruns", f, c1.1 - c0.1, c1.2 - c0.2)) }
        }
        match h.sim.soc.hstx.mon.mode { Some(m) if m.name == signal => {} m => errs.push(format!("the signal is {:?}", m.map(|m| m.name))) }
        if let Some(x) = &h.sim.soc.hstx.mon.deviation { errs.push(x.clone()) }
        if let Err(e) = serial_matches(&mut h) { errs.push(format!("serial data: {}", e)) }
        if let Some(f) = h.sim.fault() { errs.push(format!("{}", f)) }
        errs.extend(h.sim.soc.warnings.iter().take(3).cloned());
        failed |= !errs.is_empty();
        println!("{} mode {:#04x}: {}x{}, {} bits, {}, VRAM {}, slack {:.0} ns", if errs.is_empty() { "PASS" } else { "FAIL" }, id, w, hgt, bpp, signal, vram, slack as f64 / 1e6);
        for e in &errs { println!("     {}", e) }
        if o.verbose || !errs.is_empty() { isr_report(&h) }
        if !errs.is_empty() { dump(&h, 6) }
    }
    if failed { std::process::exit(1) }
}

/// Sound over HDMI: what the sink decodes from the packets must be what the host
/// sent, without a gap, at the right rate, while the GPU draws. Without new
/// samples there is silence, and the picture stays.
fn cmd_audio(o: Opts) {
    const CASES: [(u8, u16, u8); 13] = [
        (0x02, 48000, 1), (0x02, 44100, 2), (0x01, 32000, 2), (0x11, 48000, 2), (0x04, 48000, 1), (0x12, 44100, 2), (0x03, 32000, 1),
        (0x06, 48000, 2), (0x23, 48000, 1), (0x22, 48000, 2), (0x54, 48000, 1), (0x61, 48000, 2), (0x62, 48000, 1),
    ];
    let mut failed = false;
    for &i in &o.list {
        let (id, rate, ch) = CASES[i];
        let slow = if id == 0x62 { 2 } else { 1 };  // 30 frames per second
        let mut h = boot(&o);
        let d = Demo::load(&o.dll);
        let api = h.api();
        d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
        d.sym::<extern "C" fn()>("sdk_hal_init")();
        let k = Sdk::new(&d);
        let mut errs: Vec<String> = vec![];
        (k.config)(id, 0);
        h.sim.soc.hstx.mon.hdmi = true;
        // Every other case has its buffer in VRAM
        let vram = u32::from_le_bytes(k.q::<4>(0xE2).unwrap_or_default());
        let bytes = if i % 2 == 1 { 2048u32 << (i / 2) } else { 0 };
        let audio_in = |offset: u32, bytes: u32| { let mut p = vec![rate as u8, (rate >> 8) as u8, ch]; p.extend(offset.to_le_bytes()); p.extend(bytes.to_le_bytes()); p };
        for (offset, bytes) in [(vram - 1020, 1024), (2, 1024), (0, 3000), (0, 512), (0, 131072), (u32::MAX - 1023, 1024), (0, 0)] {
            k.cmd(0xB0, &audio_in(offset, bytes));
            if k.q::<1>(0xE0) == Some([0]) { errs.push(format!("AUDIO_CONFIG accepts {} bytes at {} of {}", bytes, offset, vram)) }
        }
        if bytes != 0 { k.cmd(0xB0, &audio_in(vram - bytes, bytes)) } else { k.cmd(0xB0, &[rate as u8, (rate >> 8) as u8, ch]) }
        if k.q::<1>(0xE0) != Some([0]) { errs.push("AUDIO_CONFIG failed".into()) }
        h.delay_us(80_000 * slow);
        if !h.sim.soc.hstx.mon.locked { errs.push("no lock 80 ms after AUDIO_CONFIG".into()) }
        h.sim.soc.hstx.mon.packets.errors.clear();
        h.sim.soc.hstx.mon.packets.audio.clear();
        let (t0, bad0) = (h.sim.now_fs, h.sim.soc.hstx.mon.bad);

        let state = |k: &Sdk| k.q::<8>(0xEC).map(|r| (u16::from_le_bytes([r[0], r[1]]) as usize, u16::from_le_bytes([r[2], r[3]]) as usize, u32::from_le_bytes([r[4], r[5], r[6], r[7]]))).unwrap_or((0, 0, 99));
        let capacity = state(&k).1;
        if bytes != 0 && capacity != bytes as usize / 2 / ch as usize { errs.push(format!("buffer for {} samples in {} bytes", capacity, bytes)) }
        let mut sent: Vec<[i16; 2]> = vec![];
        let mut r = Rng(o.seed | 1);
        let end = h.t + (o.ms.min(400.0) * FS_PER_MS as f64) as u64;
        while h.t < end {
            let (queued, _, _) = state(&k);
            let mut p = vec![];
            for _ in 0..(capacity - queued).min(480) {
                // never both 0, so that silence is recognised
                let l = (r.n(65535) as i16).wrapping_add(1) | 1;
                let s = [l, if ch == 2 { r.n(65536) as i16 } else { l }];
                sent.push(s);
                for c in 0..ch as usize { p.extend(s[c].to_le_bytes()) }
            }
            if !p.is_empty() { k.cmd(0xB1, &p) }
            // drawing in between, up to several ms of it
            for _ in 0..r.n(4) { let c = r.n(65536) as u16; k.cmd(0x31, &c.to_le_bytes()) }
            h.delay_us(r.n(3000));
        }
        let (queued, _, underruns) = state(&k);
        let m = &h.sim.soc.hstx.mon;
        let secs = (h.sim.now_fs - t0) as f64 / 1e15;
        let heard = m.packets.audio.len() as f64 / secs;
        if (heard - rate as f64).abs() > rate as f64 * 0.01 { errs.push(format!("{:.0} samples per second", heard)) }
        let got: Vec<[i16; 2]> = m.packets.audio.iter().skip_while(|s| **s == [0, 0]).copied().collect();
        if got.len() + 1000 < (secs * rate as f64) as usize { errs.push(format!("only {} samples heard", got.len())) }
        if let Some(i) = got.iter().zip(&sent).position(|(a, b)| a != b) { errs.push(format!("sample {} of {} is {:?} instead of {:?}", i, got.len(), got[i], sent[i])) }
        if underruns != 0 { errs.push(format!("{} underruns", underruns)) }
        match m.packets.acr {
            Some((n, cts)) => { let f = 1e15 / m.pix_fs as f64 * n as f64 / (128 * cts) as f64; if (f - rate as f64).abs() > rate as f64 * 1e-3 { errs.push(format!("audio clock of {:.1} Hz (N {}, CTS {})", f, n, cts)) } }
            None => errs.push("no audio clock".into()),
        }
        let frames = secs * 60.0 / slow as f64;
        let te = h.sim.soc.te_log.iter().filter(|(t, up)| *up && *t > t0).count();
        if (te as f64 - frames).abs() > 2.0 { errs.push(format!("{} TE pulses in {:.0} frames", te, frames)) }
        for t in [0x82u8, 0x84] { let n = m.packets.count.get(&t).copied().unwrap_or(0); if (n as f64) < frames - 2.0 { errs.push(format!("InfoFrame {:02x} came {} times in {:.0} frames", t, n, frames)) } }
        let (played, silent) = (got.len(), capacity as f64 / rate as f64);

        // The host stops: the rest is played, then silence
        h.delay_us((silent * 1e6) as u64 + 60_000 * slow);
        let after = state(&k);
        if after.0 >= 4 || after.2 != 1 { errs.push(format!("after the last sample: {} queued, {} underruns", after.0, after.2)) }
        let m = &h.sim.soc.hstx.mon;
        if m.packets.audio.iter().rev().take(200).any(|s| *s != [0, 0]) { errs.push("no silence after the last sample".into()) }
        if !m.locked || m.bad != bad0 { errs.push(format!("{} bad frames, locked: {}", m.bad - bad0, m.locked)) }
        errs.extend(m.packets.errors.iter().cloned());
        let slack = h.sim.soc.hstx.min_slack;

        // Core 1 does not react for three frames: that may be heard, but not seen
        let (bad1, good1) = (h.sim.soc.hstx.mon.bad, h.sim.soc.hstx.mon.ok);
        let te1 = h.sim.soc.te_log.len();
        h.sim.cpu[1].primask = true;
        h.delay_us(50_000 * slow);
        h.sim.cpu[1].primask = false;
        h.delay_us(70_000 * slow);
        let te = (h.sim.soc.te_log.len() - te1) / 2;
        if te > 5 { errs.push(format!("Core 1 still reacted: {} TE pulses in 7 frames", te)) }
        let m = &h.sim.soc.hstx.mon;
        if m.bad != bad1 || m.ok < good1 + 6 { errs.push(format!("{} bad and {} good frames while Core 1 did not react", m.bad - bad1, m.ok - good1)) }

        // The host is restarted: RESET while the sound is on, then the same again
        (k.reset_pin)();
        (k.wait)(100);
        (k.config)(id, 0);
        h.sim.soc.hstx.mon.hdmi = false;
        h.delay_us(80_000 * slow);
        let te0 = h.sim.soc.te_log.len();
        h.delay_us(40_000 * slow);
        if h.sim.soc.te_log.len() < te0 + 4 { errs.push("no TE pulses after RESET: Core 1 is stuck".into()) }
        h.sim.soc.hstx.mon.hdmi = true;
        k.cmd(0xB0, &[rate as u8, (rate >> 8) as u8, ch]);
        k.q::<1>(0xE0);
        h.delay_us(80_000 * slow);
        if !h.sim.soc.hstx.mon.locked { errs.push(format!("no lock after RESET and AUDIO_CONFIG: {}", h.sim.soc.hstx.mon.events.last().map_or("", |e| &e.what))) }

        // Without sound it is DVI again
        k.cmd(0xB0, &[0, 0, 1]);
        k.q::<1>(0xE0);
        h.sim.soc.hstx.mon.hdmi = false;
        h.delay_us(80_000 * slow);
        if !h.sim.soc.hstx.mon.locked { errs.push("no DVI lock after switching the sound off".into()) }
        let c0 = counters(&h);
        let te0 = h.sim.soc.te_log.len();
        h.delay_us(40_000 * slow);
        if h.sim.soc.te_log.len() < te0 + 4 { errs.push("no TE pulses after switching the sound off: Core 1 is stuck".into()) }
        errs.extend(h.hang.iter().map(|x| format!("HANG {}", x)));
        errs.extend(h.sim.fault().iter().map(|f| format!("FAULT: {}", f)));
        errs.extend(h.sim.soc.warnings.iter().take(3).map(|w| format!("warn: {}", w)));
        println!("{} sound: profile {:#04x}, {} Hz, {} channels: {} samples heard, {} left, buffer {}, FIFO slack {:.0} ns, {}", if errs.is_empty() { "PASS" } else { "FAIL" }, id, rate, ch, played, queued, capacity, slack as f64 / 1e6, video_line(&h, c0));
        if o.verbose { isr_report(&h) }
        for e in &errs { println!("    {}", e) }
        failed |= !errs.is_empty();
    }
    if failed { std::process::exit(1) }
}

/// Random profile switches, heavy drawing, uploads, queries with known
/// answers, RESET pulses and wire noise. Every check must hold throughout.
fn cmd_stress(o: Opts) {
    let t0 = std::time::Instant::now();
    let mut h = boot(&o);
    let d = Demo::load(&o.dll);
    let api = h.api();
    d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
    d.sym::<extern "C" fn()>("sdk_hal_init")();
    let k = Sdk::new(&d);
    let mut r = Rng(o.seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
    let mut errs: Vec<String> = vec![];
    let (mut switches, mut queries, mut pics, mut resets, mut frames) = (0, 0u32, 0, 0, 0);
    let end = h.t + (o.ms * FS_PER_MS as f64) as u64;
    let mut bad0 = 0;
    'run: while h.t < end {
        let (id, w, hgt, bpp) = PROFILES[r.n(6) as usize];
        (k.config)(id, 0);
        switches += 1;
        let mono = bpp == 8 && r.n(4) == 0;
        k.cmd(0x14, &[if bpp == 16 { 0x10 } else { mono as u8 }]);
        // settle: 3 good frames to lock
        h.delay_us(70_000);
        if !h.sim.soc.hstx.mon.locked { errs.push(format!("profile {:#x}: no lock 70 ms after switch", id)) }
        let c0 = counters(&h);
        for _ in 0..2 + r.n(6) {
            frames += 1;
            if o.toggle && r.n(2) == 0 { let on = r.n(2) == 0; h.sim.soc.usb.set_monitor(on) }
            k.cmd(0x12, &[]);
            for _ in 0..1 + r.n(25) {
                let c = r.n(65536) as u16;
                let (x, y) = (r.n(w as u64) as i16, r.n(hgt as u64) as i16);
                let (x2, y2) = (r.n(w as u64) as i16, r.n(hgt as u64) as i16);
                let mut p = vec![];
                let put = |p: &mut Vec<u8>, v: &[i16]| for q in v { p.extend(q.to_le_bytes()) };
                match r.n(9) {
                    0 => k.cmd(0x31, &c.to_le_bytes()),
                    1 => { p.push(0x02); put(&mut p, &[x, y, x2, y2]); p.push(1 + r.n(5) as u8); p.extend(c.to_le_bytes()); k.cmd(0x30, &p) }
                    2 => { p.push(0x09); put(&mut p, &[x, y, r.n(120) as i16]); p.extend(c.to_le_bytes()); k.cmd(0x30, &p) }
                    3 => { put(&mut p, &[x / 2, y]); p.push(0); p.extend(c.to_le_bytes()); p.push(1 + r.n(3) as u8); p.extend(b"The quick brown fox 0123456789\0"); k.cmd(0x60, &p) }
                    4 => { p.push(0x05); put(&mut p, &[x, y, x2, y2]); p.extend(c.to_le_bytes()); k.cmd(0x30, &p) }
                    5 => { let n = 1 + r.n(9000) as usize; let b: Vec<u8> = (0..n).map(|i| (i as u64 ^ c as u64) as u8).collect(); (k.upload)(r.n(50_000) as u32, b.as_ptr(), n as u32) }
                    6 => { queries += 1; if k.q::<1>(0xE1) != Some([id]) { errs.push(format!("GET_PROFILE wrong on {:#x}", id)) } }
                    7 => { queries += 1; let v = k.q::<4>(0xE7).map(u32::from_le_bytes); if v != Some(CAPS) { errs.push(format!("GET_CAPABILITIES -> {:x?}", v)) } }
                    _ => { queries += 1; k.cmd(0xFE, &[]); if k.q::<1>(0xE0) != Some([1]) { errs.push("status after bad opcode wrong".into()) } }
                }
            }
            k.cmd(0x13, &[]);
            if h.hang.is_some() || errs.len() > 10 { break 'run }
        }
        let c1 = counters(&h);
        if c1.1 != c0.1 || c1.2 != c0.2 { errs.push(format!("profile {:#x}: {} bad frames, {} underruns while drawing", id, c1.1 - c0.1, c1.2 - c0.2)) }
        // let the last flip land, then compare the picture with memory
        if k.q::<1>(0xE1).is_none() { errs.push("no answer before picture check".into()) }
        h.delay_us(20_000);
        pics += 1;
        if let Err(e) = picture_matches(&mut h, w, hgt, bpp, mono) { errs.push(format!("profile {:#x} ({}): {}", id, if mono { "mono" } else { "colour" }, e)) }
        if r.n(4) == 0 {
            resets += 1;
            // RESET with work still queued
            for _ in 0..r.n(6) { k.cmd(0x31, &[r.n(256) as u8, 0]) }
            (k.reset_pin)();
            if (k.wait)(2000) == 0 { errs.push("BUSY stuck after RESET".into()) }
            let p = k.q::<1>(0xE1);
            if p != Some([0xff]) { errs.push(format!("profile after RESET: {:x?}", p)) }
        }
        bad0 = h.sim.soc.hstx.mon.bad;
    }
    let _ = bad0;
    if h.sim.soc.contention_pins != 0 { errs.push(format!("pins driven from both ends: {:#x}", h.sim.soc.contention_pins)) }
    if h.undriven_reads != 0 { errs.push(format!("{} MISO bits read while the GPU was not driving", h.undriven_reads)) }
    if let Some(d) = &h.sim.soc.hstx.mon.deviation { errs.push(d.clone()) }
    if h.sim.reboots != 0 { errs.push(format!("{} reboots", h.sim.reboots)) }
    if let Some(f) = h.sim.fault() { errs.push(f.clone()) }
    for w in h.sim.soc.warnings.iter().take(5) { errs.push(format!("warning: {}", w)) }
    println!("{} seed {:3}: {} switches, {} frames drawn, {} queries, {} pictures, {} resets | underrun slack {:.0} ns, stack {}/{} B | sim {:.1} s wall {:.1} s",
        if errs.is_empty() { "PASS" } else { "FAIL" }, o.seed, switches, frames, queries, pics, resets, h.sim.soc.hstx.min_slack as f64 / 1e6, 0x2008_2000 - h.sim.cpu[0].sp_min, 0x2008_1000 - h.sim.cpu[1].sp_min,
        h.sim.now_fs as f64 / 1e15, t0.elapsed().as_secs_f64());
    for e in errs.iter().take(8) { println!("    {}", e) }
    if !errs.is_empty() { std::process::exit(1) }
}

/// Scripted fault scenarios; `--scenes N` picks one.
fn cmd_faults(o: Opts) {
    let which = o.list.first().copied().unwrap_or(0);
    let name = ["power-up together, serial open", "power-up together, serial closed", "MOSI bit errors", "extra SCK edges", "GPU core 0 frozen", "host ignores responses", "wires float while the host boots", "a command never ends"][which];
    let mut errs: Vec<String> = vec![];
    let mut info = String::new();
    let mut h = if which < 2 || which == 6 {
        let elf = load_elf(&o.elf);
        let mut s = Sim::new(&elf, o.p.clone(), o.tm);
        s.soc.usb.attached = true;
        s.soc.usb.monitor_open = which == 0;
        s.run_ms(1.0);
        if which == 6 {
            // An unpowered ESP32 leaves its pins floating: they pick up noise,
            // or sit HIGH because of erratum E9. Only CS and RESET have pull-ups.
            let mut r = Rng(o.seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
            let soft = 1 << PIN_MOSI | 1 << PIN_SCK | 1 << PIN_DC;
            for i in 0..60_000u64 {
                s.soc.ext_mask = soft;
                s.soc.ext_val = if i < 20_000 { soft } else { r.n(1 << 8) as u32 & soft };
                let now = s.soc.now;
                s.soc.update_pins(now);
                let until = s.now_fs + (1 + r.n(80)) * FS_PER_US;
                s.run_until(until);
            }
        }
        let mut h = Host::new(s);
        h.seed(o.seed);
        h.attach();
        h
    } else { boot(&o) };
    h.echo = o.verbose;
    let d = Demo::load(&o.dll);
    let api = h.api();
    d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
    let k = Sdk::new(&d);
    let mut r = Rng(o.seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
    if which < 2 || which == 6 {
        d.sym::<extern "C" fn()>("demo_setup")();
        for _ in 0..20 { d.sym::<extern "C" fn()>("demo_loop")() }
        for want in ["Firmware version: 1.", &format!("Capabilities: 0x{:08X}", CAPS), "Active profile: 0x01"] {
            if !h.log.iter().any(|l| l.1.contains(want)) { errs.push(format!("log lacks '{}'", want)) }
        }
        info = format!("up after {:.0} ms", h.log.iter().find(|l| l.1.contains("ready")).map_or(0.0, |l| l.0 as f64 / FS_PER_MS as f64));
    } else {
        d.sym::<extern "C" fn()>("sdk_hal_init")();
        (k.config)(1, 0);
        h.delay_us(80_000);
    }
    let c0 = counters(&h);
    let text = b"\x0a\0\x0a\0\0\xff\0\x01noise test\0";
    match which {
        2 => {
            // one flipped bit in ~2000: most larger packets arrive damaged
            let mut g = Rng(o.seed | 1);
            h.glitch = Some(Box::new(move |_| g.n(2000) == 0));
            let (mut good, mut n) = (0, 0);
            for i in 0..400u32 {
                k.cmd(0x31, &[i as u8, 0]);
                k.cmd(0x60, text);
                if i % 20 == 0 { let b = vec![i as u8; 3000]; (k.upload)(0, b.as_ptr(), 3000) }
                n += 1;
                if k.q::<4>(0xE7).map(u32::from_le_bytes) == Some(CAPS) { good += 1 }
                if h.hang.is_some() { break }
            }
            h.glitch = None;
            info = format!("{} of {} queries answered correctly during noise", good, n);
            if good < n * 9 / 10 { errs.push("queries not recovering".into()) }
        }
        3 => for i in 0..200u32 {
            // stray clock edges, deselected and mid-packet
            let sel = i % 2 == 0;
            if sel { h.dwrite(10, false) }
            for _ in 0..1 + r.n(7) { h.dwrite(12, true); h.dwrite(12, false) }
            if sel { h.dwrite(10, true) }
            h.delay_us(30);
            k.cmd(0x31, &[i as u8, 0]);
            if k.q::<4>(0xE7).map(u32::from_le_bytes) != Some(CAPS) { errs.push(format!("query {} wrong after glitch (selected: {})", i, sel)) }
            if errs.len() > 4 { break }
        },
        4 => {
            // Trap Core 0 in "b ." with interrupts still working.
            h.sim.soc.ram_poke32(0x2007_fff0, 0xe7fe_e7fe);
            h.sim.cpu[0].r[15] = 0x2007_fff0;
            h.sim.cpu[0].it = 0;
            let t = h.t;
            (k.reset_pin)();
            let ready = d.sym::<extern "C" fn(u32) -> i32>("sdk_ready")(15000);
            info = format!("recovered in {:.0} ms with {} reboot(s)", (h.t - t) as f64 / FS_PER_MS as f64, h.sim.reboots);
            if ready == 0 { errs.push("GPU never came back".into()) }
            if h.sim.reboots != 1 { errs.push("expected exactly one watchdog reboot".into()) }
            (k.config)(1, 0);
            h.delay_us(80_000);
        }
        5 => for i in 0..200u32 {
            k.cmd(0xE7, &[]); // ask, never read the answer
            k.cmd(0x31, &[i as u8, 0]);
            if i % 10 == 0 && k.q::<1>(0xE1) != Some([1]) { errs.push(format!("query {} wrong", i)) }
        },
        7 => {
            // Trap Core 0 in the middle of a command, and do nothing about it
            for i in 0..200_000 {
                if i % 50 == 0 { k.cmd(0x31, &[i as u8, 0]) }
                if h.sim.var32("s_since") != Some(0) { break }
                h.delay_us(1);
            }
            if h.sim.var32("s_since") == Some(0) { errs.push("never seen in a command".into()) }
            h.sim.soc.ram_poke32(0x2007_fff0, 0xe7fe_e7fe);
            h.sim.cpu[0].r[15] = 0x2007_fff0;
            h.sim.cpu[0].it = 0;
            let t = h.t;
            while h.sim.reboots == 0 && h.t < t + 12_000 * FS_PER_MS { h.delay_us(10_000) }
            info = format!("restarted itself after {:.1} s", (h.t - t) as f64 / FS_PER_MS as f64 / 1e3);
            if h.sim.reboots != 1 { errs.push(format!("{} reboots", h.sim.reboots)) }
            if d.sym::<extern "C" fn(u32) -> i32>("sdk_ready")(15000) == 0 { errs.push("GPU never came back".into()) }
            if k.q::<1>(0xE1) != Some([0xFF]) { errs.push("the GPU has a profile".into()) }
            (k.config)(1, 0);
            h.delay_us(2_500_000);
            if !String::from_utf8_lossy(&h.sim.soc.usb.log).contains("RESTARTED: command 0x31, 2 bytes") { errs.push(format!("the log does not name the command: {:?}", String::from_utf8_lossy(&h.sim.soc.usb.log).chars().rev().take(300).collect::<String>().chars().rev().collect::<String>())) }
        }
        _ => {}
    }
    for _ in 0..50 { if k.q::<4>(0xE7).map(u32::from_le_bytes) != Some(CAPS) { errs.push("link not clean afterwards".into()); break } }
    h.delay_us(60_000);
    let c1 = counters(&h);
    if which != 4 && which != 7 && which > 1 && which != 6 && (c1.1 != c0.1 || c1.2 != c0.2) { errs.push(format!("{} bad frames, {} underruns", c1.1 - c0.1, c1.2 - c0.2)) }
    if !h.sim.soc.hstx.mon.locked { errs.push("no video".into()) }
    if let Some(f) = h.sim.fault() { errs.push(f.clone()) }
    println!("{} {:34} {}", if errs.is_empty() { "PASS" } else { "FAIL" }, name, info);
    for e in errs.iter().take(6) { println!("    {}", e) }
    if !errs.is_empty() { std::process::exit(1) }
}

/// Bit error test of the SPI link through analog wires: raw packets, counted
/// one by one, with the SDK's retries out of the picture.
fn cmd_link(o: Opts) {
    let mut h = boot(&o);
    let d = Demo::load(&o.dll);
    let api = h.api();
    d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
    d.sym::<extern "C" fn()>("sdk_hal_init")();
    let k = Sdk::new(&d);
    let hz = h.hz;
    if hz.0 != 0 && !o.toggle {
        // SET_LINK_CLOCK, at a clock that always works. --toggle-serial: do not say it
        h.hz.0 = 2_000_000;
        k.cmd(0x19, &hz.0.to_le_bytes());
        k.q::<1>(0xE0);
        h.hz = hz;
    }
    (k.config)(1, 0);
    let mut r = Rng(o.seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
    let (mut lost, mut n, mut reads_bad, mut reads) = (0, 0, 0, 0);
    let end = h.t + (o.ms * FS_PER_MS as f64) as u64;
    while h.t < end && h.hang.is_none() {
        // A unique value in VRAM proves this exact packet arrived intact.
        let len = 200 + r.n(400) as usize;
        let b: Vec<u8> = (0..len).map(|_| r.n(256) as u8).collect();
        (k.upload)(0, b.as_ptr(), len as u32);
        n += 1;
        reads += 1;
        if k.q::<1>(0xE1) != Some([1]) { reads_bad += 1 }
        let base = h.sim.var32("g_vram").unwrap_or(0);
        let o0 = base.wrapping_sub(0x2000_0000) as usize;
        if h.sim.soc.ram.get(o0..o0 + len) != Some(&b[..]) { lost += 1 }
    }
    let w = h.si.as_ref().map_or(si::SpiCfg::new(0.0), |s| s.c.clone());
    let (top, dip) = si::ringing(&w);
    let g = h.si.as_ref().map_or([0; 8], |s| s.glitches);
    println!("{:5.0} cm  peak {:.2} V dip {:.2} V  glitches sck {} mosi {} cs {} reset {}  uploads lost {:4}/{:<4} queries failed {:3}/{}", w.len_cm, top, dip,
        g[2], g[0], g[1], g[7], lost, n, reads_bad, reads);
}

/// Run the demo's own boot link test, then check its verdict against real
/// traffic at the clocks it chose and at the ones it was configured for.
fn cmd_linktest(o: Opts) {
    let mut h = boot(&o);
    let d = Demo::load(&o.dll);
    let api = h.api();
    d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
    d.sym::<extern "C" fn()>("demo_setup")();
    let rep = d.sym::<extern "C" fn(i32) -> u32>("link_result");
    let (maxw, maxr, w, r, stable) = (rep(0), rep(1), rep(2), rep(3), rep(4) != 0);
    let k = Sdk::new(&d);
    let set = d.sym::<extern "C" fn(u32, u32)>("hal_clock");
    let probe = d.sym::<extern "C" fn(*const u8, u16) -> i32>("sdk_probe");
    let mut rng = Rng(o.seed.wrapping_mul(0x51ab_3c7d_9e37_79b9) | 1);
    // Ground truth: uploads compared byte by byte in the GPU's memory, and
    // single-shot reads, with data the link test never used.
    let mut truth = |h: &mut Host, w: u32, r: u32| -> (u32, u32) {
        set(2_000_000, 2_000_000);
        (k.config)(1, 0);
        set(w, r);
        let (mut lost, mut bad) = (0, 0);
        for _ in 0..60 {
            let b: Vec<u8> = (0..1500).map(|_| rng.n(256) as u8).collect();
            (k.upload)(0, b.as_ptr(), 1500);
            if probe(std::ptr::null(), 0) != 0 { bad += 1 }
            let o0 = h.sim.var32("g_vram").unwrap_or(0).wrapping_sub(0x2000_0000) as usize;
            if h.sim.soc.ram.get(o0..o0 + 1500) != Some(&b[..]) { lost += 1 }
        }
        (lost, bad)
    };
    let used = truth(&mut h, w, r);
    let conf = truth(&mut h, 20_000_000, 8_000_000);
    if o.verbose { for l in h.log.iter().filter(|l| l.1.contains("[LINK]")) { println!("  {}", l.1) } }
    let m = |f: u32| f as f64 / 1e6;
    let ready = maxw > 0 && maxr > 0 && stable;
    let honest = if ready { used == (0, 0) } else { true };
    let missed = ready && w == 20_000_000 && conf != (0, 0);
    println!("{} max {:4.1}/{:4.1} MHz, uses {:4.1}/{:4.1} | at chosen clock lost {}/60 reads bad {}/60 | at 20/8 lost {}/60 bad {}/60 | {}",
        if honest && !missed && h.sim.fault().is_none() { "PASS" } else { "FAIL" }, m(maxw), m(maxr), m(w), m(r), used.0, used.1, conf.0, conf.1,
        if maxw == 0 || maxr == 0 { "reported BROKEN" } else if !stable { "reported UNSTABLE" } else if w < 20_000_000 || r < 8_000_000 { "reported SLOW" } else { "reported GOOD" });
    if !(honest && !missed) { std::process::exit(1) }
}

/// Eye diagrams of the real HSTX bitstream through the resistor network,
/// wiring and cable.
fn cmd_eye(o: Opts) {
    let o_seed = o.seed;
    let mut h = boot(&o);
    let d = Demo::load(&o.dll);
    let api = h.api();
    d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
    d.sym::<extern "C" fn()>("demo_setup")();
    let config = d.sym::<extern "C" fn(u8, u8)>("sdk_config");
    let lp = d.sym::<extern "C" fn()>("demo_loop");
    for (id, name) in [(0x01u8, "480p"), (0x03, "720p")] {
        config(id, 0);
        for _ in 0..6 { lp() }
        // start in active video so the capture holds picture and blanking
        h.delay_us(6_000);
        h.sim.soc.hstx.cap.clear();
        h.sim.soc.hstx.cap_len = 2600;
        h.delay_us(200);
        h.sim.soc.hstx.cap_len = 0;
        let sym = h.sim.soc.hstx.cap[..2600].to_vec();
        let mut lanes: [Vec<bool>; 4] = Default::default();
        for s in &sym {
            for b in 0..10 {
                lanes[0].push(b < 5);
                for l in 0..3 { lanes[l + 1].push(s[l] >> b & 1 != 0) }
            }
        }
        let mhz = h.sim.soc.hstx_hz as f64 / 1e6;
        println!("{}: clk_hstx {:.0} MHz, {}", name, mhz, if mhz > 150.0 { format!("{:.1}x the 150 MHz it is rated for", mhz / 150.0) } else { "within its 150 MHz rating".into() });
        let base = si::TmdsCfg::new(1e10 / h.sim.soc.hstx.mon.pix_fs as f64);
        let mut rows: Vec<(String, si::TmdsCfg)> = vec![];
        let mut show = |label: &str, c: si::TmdsCfg| rows.push((label.to_string(), c));
        show("nominal: 220R, 2+3 cm wiring, 1.5 m cable", base.clone());
        for cm in [5.0, 10.0, 15.0, 20.0, 30.0] { show(&format!("{} cm loose wire before the HDMI plug", cm), si::TmdsCfg { l_wire_cm: cm, z_wire: 130.0, coupling: 0.3, ..base.clone() }) }
        for cm in [5.0, 10.0, 20.0] { show(&format!("{} cm wire between Pico and resistor", cm), si::TmdsCfg { l_stub_cm: cm, z_wire: 130.0, coupling: 0.3, ..base.clone() }) }
        for r in [150.0, 270.0, 330.0, 470.0] { show(&format!("{} ohm resistors", r), si::TmdsCfg { r_series: r, ..base.clone() }) }
        for tr in [500.0, 1500.0, 2200.0, 3000.0] { show(&format!("pin edge {:.1} ns", tr / 1000.0), si::TmdsCfg { tr_ps: tr, ..base.clone() }) }
        for s in [100.0, 200.0, 300.0] { show(&format!("P/N outputs {:.0} ps apart (HSTX allows 300)", s), si::TmdsCfg { skew_ps: s, ..base.clone() }) }
        for x in [2.0, 2.6] { show(&format!("pins {}x weaker than typical", x), si::TmdsCfg { rout: (base.rout.0 * x, base.rout.1 * x), ..base.clone() }) }
        for m in [3.0, 5.0, 10.0] { show(&format!("{} m cable", m), si::TmdsCfg { cable_m: m, ..base.clone() }) }
        for j in [50.0, 100.0, 150.0] { show(&format!("{} ps rms clock jitter", j), si::TmdsCfg { rj_ps: j, ..base.clone() }) }
        for d in [0.03, 0.06, 0.1] { show(&format!("clock duty cycle off by {:.0}%", d * 100.0), si::TmdsCfg { dcd: d, ..base.clone() }) }
        show("P/N wires 3 cm different in length", si::TmdsCfg { skew_ps: 135.0, ..base.clone() });
        show("bad build: 15 cm loose, 3 m, 60 ps, 4% duty", si::TmdsCfg { l_wire_cm: 15.0, z_wire: 130.0, coupling: 0.3, cable_m: 3.0, rj_ps: 60.0, dcd: 0.04, tr_ps: 1300.0, ..base.clone() });
        let res: Vec<_> = std::thread::scope(|t| {
            let lanes = &lanes;
            let hs: Vec<_> = rows.iter().map(|(_, c)| t.spawn(move || si::tmds_eyes(c, lanes, o_seed))).collect();
            hs.into_iter().map(|h| h.join().unwrap()).collect()
        });
        for ((label, c), e) in rows.iter().zip(&res) {
            let w = e.iter().map(|x| x.width_ui).fold(f64::MAX, f64::min);
            let g = e.iter().map(|x| x.height_mv).fold(f64::MAX, f64::min);
            let err: usize = e[1..].iter().map(|x| x.errors).sum();
            // DVI 1.0: a sink needs 150 mV over 0.4 bits (figure 4-7).
            let verdict = if g < 150.0 || w < 0.2 { "FAILS" } else if g < 300.0 || w < 0.4 { "marginal" } else { "ok" };
            // Limits a compliant source keeps (tables 4-3 to 4-5). Breaking
            // them does not mean the picture fails, only that it is not
            // guaranteed with every monitor.
            let (swing, edge) = (e[1].swing_mv, e[1..].iter().map(|x| x.edge_ps).fold(0.0, f64::max) / c.bit_ps);
            let mut over = vec![];
            if !(400.0..=600.0).contains(&swing) { over.push(format!("swing {:.0} mV", swing)) }
            if !(37.0..=300.0).contains(&(swing / 2.0)) { over.push(format!("common mode -{:.0} mV", swing / 2.0)) }
            if edge > 0.4 { over.push(format!("edge {:.2} bit", edge)) }
            if 12.0 * c.rj_ps / c.bit_ps > 0.25 { over.push(format!("jitter {:.2} bit", 12.0 * c.rj_ps / c.bit_ps)) }
            if c.skew_ps / c.bit_ps > 0.15 { over.push(format!("skew {:.2} bit", c.skew_ps / c.bit_ps)) }
            let note = if over.is_empty() { String::new() } else { format!("  [outside DVI: {}]", over.join(", ")) };
            println!("{} {:44} eye {:5.0} mV x {:.2} UI  swing {:3.0} mV  edge {:4.0} ps  errors {:5}  {}{}", name, label, g, w, swing, e[1].edge_ps, err, verdict, note);
        }
    }
}

/// Run a bare-metal program until it sets `isa_done`, then print the words of
/// `isa_result` (see isa.py).
fn cmd_isa(o: Opts) {
    let elf = load_elf(&o.elf);
    let mut s = Sim::new(&elf, o.p.clone(), o.tm);
    while s.var32("isa_done") != Some(1) && s.fault().is_none() && s.now_fs < 200_000 * FS_PER_MS { s.run_ms(100.0) }
    if let Some(f) = s.fault() { println!("{}", f); std::process::exit(1) }
    let n = elf.objs.iter().find(|x| x.2 == "isa_result").map_or(0, |x| x.1 / 4);
    for i in 0..n { println!("{:08x}", s.soc.ram_peek32(elf.by_name["isa_result"] + i * 4)) }
}

/// Drive a session the way the viewer does: every command, checked by its effect.
fn cmd_session(o: Opts) {
    use rp2350::session::*;
    let s = Session::start(Config { elf: o.elf.clone(), dll: o.dll.clone(), wires_cm: None, serial: true, seed: o.seed, paused: false });
    let wait = |what: &str, done: &dyn Fn(&Snapshot) -> bool| {
        let t = std::time::Instant::now();
        while !done(&s.snapshot()) {
            if t.elapsed().as_secs() > 60 { println!("FAIL: {}", what); std::process::exit(1) }
            std::thread::sleep(std::time::Duration::from_millis(5));
        }
        println!("  {:6.1} s  {}", t.elapsed().as_secs_f64(), what);
    };
    wait("picture", &|v| v.video.locked && v.image.as_ref().map_or(false, |i| i.valid));
    s.send(Cmd::Pause);
    wait("pause", &|v| v.paused);
    let t0 = s.snapshot().fs;
    s.send(Cmd::Step(16_667 * FS_PER_US));
    wait("step by one frame", &|v| v.paused && v.fs == t0 + 16_667 * FS_PER_US);
    s.send(Cmd::Hold(true));
    s.send(Cmd::Scene(6));
    s.send(Cmd::Run);
    wait("scene 6", &|v| v.scene == 6 && v.hold && v.transfers.len() > 50);
    let v = s.snapshot();
    let bad = v.transfers.iter().filter(|t| t.stray_bits != 0 || t.junk != 0 && t.reply.is_none() && !t.commands.is_empty() || t.commands.iter().any(|c| !c.crc_ok)).count();
    if bad > 0 { println!("FAIL: {} of {} transfers decoded with errors", bad, v.transfers.len()); std::process::exit(1) }
    s.send(Cmd::Eye);
    let t = std::time::Instant::now();
    while s.eye().is_none() { if t.elapsed().as_secs() > 60 { println!("FAIL: no eye diagram"); std::process::exit(1) } std::thread::sleep(std::time::Duration::from_millis(20)) }
    println!("          eye {:.0} mV x {:.2} bit", s.eye().unwrap().eyes[1].height_mv, s.eye().unwrap().eyes[1].width_ui);
    let now = s.snapshot().fs;
    s.send(Cmd::Wires(Some(20.0)));
    wait("restart with 20 cm wires", &|v| v.wires_cm == Some(20.0) && v.fs < now && v.video.locked && v.wire.is_some());
    s.send(Cmd::ResetPin);
    wait("RESET", &|v| v.events.iter().filter(|e| e.1.contains("LOCKED")).count() >= 2);
    let v = s.snapshot();
    println!("{}", if v.fault.is_none() && v.reboots == 0 && v.video.underruns == 0 { "PASS" } else { "FAIL: firmware trouble" });
}

fn main() {
    let (c, o) = parse();
    match c.as_str() {
        "boot" => cmd_boot(o),
        "run" => cmd_run(o),
        "replay" => cmd_replay(o),
        "demo" => cmd_demo(o),
        "profiles" => cmd_profiles(o),
        "modes" => cmd_modes(o),
        "stress" => cmd_stress(o),
        "audio" => cmd_audio(o),
        "faults" => cmd_faults(o),
        "gaps" => gaptest::cmd_gaps(o),
        "link" => cmd_link(o),
        "eye" => cmd_eye(o),
        "linktest" => cmd_linktest(o),
        "vm" => vmtest::cmd_vm(o),
        "script" => vmtest::cmd_script(o),
        "isa" => cmd_isa(o),
        "session" => cmd_session(o),
        "shapes" => vmtest::cmd_shapes(o),
        _ => println!("usage: picogpu-sim boot|run|replay|demo|profiles|modes|stress|audio|faults|gaps|link|eye|linktest|vm [options]"),
    }
}
