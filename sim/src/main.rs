//! picogpu-sim: run the real firmware ELF and the real demo against each other
//! and check video timing, SPI integrity and behaviour.

mod cpu;
mod decode;
mod dma;
mod host;
mod hstx;
mod monitor;
mod pio;
mod png;
mod sim;
mod soc;
mod usb;

use cpu::Timing;
use host::{Demo, Host};
use sim::*;
use soc::*;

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
}

fn parse() -> (String, Opts) {
    let a: Vec<String> = std::env::args().skip(1).collect();
    let mut o = Opts {
        elf: "../.pio/build/rp2350_fast/firmware.elf".into(), dll: "out/demo.dll".into(), out: "out".into(), p: Params::default(),
        tm: Timing::default(), serial: true, overhead: 100, seed: 1, ms: 1000.0, verbose: false, shots: false, list: vec![],
    };
    let mut i = 1;
    while i < a.len() {
        let v = || a.get(i + 1).unwrap_or_else(|| panic!("{} needs a value", a[i])).clone();
        match a[i].as_str() {
            "--elf" => { o.elf = v(); i += 1 }
            "--dll" => { o.dll = v(); i += 1 }
            "--out" => { o.out = v(); i += 1 }
            "--ms" => { o.ms = v().parse().unwrap(); i += 1 }
            "--seed" => { o.seed = v().parse().unwrap(); i += 1 }
            "--overhead" => { o.overhead = v().parse().unwrap(); i += 1 }
            "--slow" => { o.tm.scale_pct = v().parse().unwrap(); i += 1 }
            "--flash-extra" => { o.p.flash_extra = v().parse().unwrap(); i += 1 }
            "--dreq" => { o.p.dreq_latency = v().parse().unwrap(); i += 1 }
            "--chain" => { o.p.chain_latency = v().parse().unwrap(); i += 1 }
            "--wire" => { o.p.wire_delay = v().parse::<u64>().unwrap() * 1_000_000; i += 1 }
            "--scenes" => { o.list = v().split(',').map(|x| x.parse().unwrap()).collect(); i += 1 }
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
    // Run until Core 0 reaches the main loop (Core 1 launched), at most 8 s.
    while s.now_fs < 8000 * FS_PER_MS && s.fault().is_none() {
        s.run_ms(20.0);
        if s.cpu[1].instrs > 0 { break }
    }
    s.run_ms(20.0);
    let mut h = Host::new(s);
    h.seed(o.seed);
    h.overhead_pct = o.overhead;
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

/// One line of video health since the counters were last reset.
fn video_line(h: &Host, from: (u64, u64, u64)) -> String {
    let m = &h.sim.soc.hstx.mon;
    let mode = m.mode.map_or("-", |m| m.name);
    format!("{} frames ok {} bad {} underruns {} {}", mode, m.ok - from.0, m.bad - from.1, h.sim.soc.hstx.underruns - from.2, if m.locked { "LOCKED" } else { "NO SIGNAL" })
}

fn counters(h: &Host) -> (u64, u64, u64) {
    let m = &h.sim.soc.hstx.mon;
    (m.ok, m.bad, h.sim.soc.hstx.underruns)
}

fn dump(h: &Host, n: usize) {
    for w in h.sim.soc.warnings.iter().take(n) { println!("    warn: {}", w) }
    for e in h.sim.soc.hstx.mon.events.iter().rev().take(n).rev() { println!("    video {:9.3} ms: {}", e.t as f64 / FS_PER_MS as f64, e.what) }
    if let Some(f) = h.sim.fault() { println!("    FAULT: {}", f) }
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
    setup();
    let list = if o.list.is_empty() { (0..17).collect() } else { o.list.clone() };
    for (k, i) in list.iter().enumerate() {
        let c0 = counters(&h);
        if k > 0 || *i != 0 { goto(*i as i32) }
        let end = h.t + (o.ms * FS_PER_MS as f64) as u64;
        let mut loops = 0;
        while h.t < end && h.hang.is_none() { step(); loops += 1; }
        println!("scene {:2} {:18} loops {:4}  {}", i, nm(*i), loops, video_line(&h, c0));
        if o.shots { shot(&mut h, &format!("{}/scene{:02}.png", o.out, i)); }
        if h.hang.is_some() { break }
    }
    println!("sim {:.0} ms, wall {:.1?}, undriven MISO bits {}, TE isr {} (too short {})", h.sim.now_fs as f64 / FS_PER_MS as f64, t0.elapsed(), h.undriven_reads, h.te_isr_calls, h.te_missed_short);
    if !o.verbose { for l in h.log.iter().filter(|l| l.1.contains("Capab") || l.1.contains("Error tests") || l.1.contains("FAIL") || l.1.contains("ctive profile")) { println!("    {}", l.1) } }
    dump(&h, 25);
}

/// Longest and mean handler time per interrupt, against the video line time.
fn isr_report(h: &Host) {
    let mhz = h.sim.soc.sys_hz as f64 / 1e6;
    let names = [(0, "TIMER0_0"), (3, "TIMER0_3"), (10, "DMA_IRQ_0"), (11, "DMA_IRQ_1"), (14, "USB"), (17, "PIO1_IRQ_0"), (21, "GPIO")];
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
        println!("profile {:#04x}: config {:6.2} ms  {}", id, took, video_line(&h, c0));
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

fn main() {
    let (c, o) = parse();
    match c.as_str() {
        "boot" => cmd_boot(o),
        "demo" => cmd_demo(o),
        "profiles" => cmd_profiles(o),
        _ => println!("usage: picogpu-sim boot|demo [options]"),
    }
}
