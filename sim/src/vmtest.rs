//! Script (Pawn VM) tests: `picogpu-sim vm --scenes N`. The scripts are in
//! scripts/vmtest.p; run.py compiles them to out/vmtest.amx.

use super::*;

const MODES: [&str; 3] = ["blocking", "cooperative", "parallel"];
pub const NAMES: [&str; 12] = [
    "language and libraries", "pictures match the host's", "autonomous animation", "SPI latency under load", "frame triggers",
    "endless loops", "faulty scripts", "damaged programs", "separate drawing state", "waiting and overruns", "random stress", "scrambled bytecode",
];

struct Vm {
    k: Sdk,
    load: extern "C" fn(*const u8, u32) -> i32,
    exec: extern "C" fn(*const u8, *const i32, u8),
    sched: extern "C" fn(*const u8, u8),
    unsched: extern "C" fn(*const u8),
    reset: extern "C" fn(),
    mode: extern "C" fn(u8),
    state: extern "C" fn(*mut u8) -> i32,
    named: extern "C" fn(*const u8, u32) -> u32,
    reference: extern "C" fn(i32),
    events: extern "C" fn(*mut [u8; 8], u8) -> i32,
    amx: Vec<u8>,
    errs: Vec<String>,
}

#[derive(Debug, Clone, PartialEq)]
enum Ev { Done(i32), Skipped(u32), Fault(u8), Other(u8) }

fn cstr(s: &str) -> Vec<u8> { let mut v = s.as_bytes().to_vec(); v.push(0); v }

impl Vm {
    fn new(d: &Demo, amx: &str) -> Vm {
        Vm {
            k: Sdk::new(d), load: d.sym("vm_load"), exec: d.sym("vm_exec"), sched: d.sym("vm_schedule"), unsched: d.sym("vm_unschedule"),
            reset: d.sym("vm_reset"), mode: d.sym("vm_mode"), state: d.sym("vm_state"), named: d.sym("vm_named"), reference: d.sym("vm_reference"),
            events: d.sym("sdk_events"), amx: std::fs::read(amx).unwrap_or_else(|e| panic!("cannot read {} (compile it with tools/pawnc.py): {}", amx, e)), errs: vec![],
        }
    }
    fn check(&mut self, ok: bool, what: String) { if !ok && self.errs.len() < 12 { self.errs.push(what) } }
    fn exec(&self, name: &str, a: &[i32]) { (self.exec)(cstr(name).as_ptr(), a.as_ptr(), a.len() as u8) }
    fn sched(&self, name: &str, t: u8) { (self.sched)(cstr(name).as_ptr(), t) }
    fn unsched(&self, name: &str) { (self.unsched)(cstr(name).as_ptr()) }
    fn load(&self) -> bool { (self.load)(self.amx.as_ptr(), self.amx.len() as u32) != 0 }
    fn state(&self) -> [u8; 2] { let mut r = [9; 2]; if (self.state)(r.as_mut_ptr()) == 0 { r = [0xee; 2] } r }
    fn status(&self) -> u8 { self.k.q::<1>(0xE0).map_or(0xee, |r| r[0]) }
    fn events(&self) -> Vec<Ev> {
        let mut b = [[0u8; 8]; 16];
        let n = (self.events)(b.as_mut_ptr(), 16);
        b[..n as usize].iter().map(|e| {
            let p = u32::from_le_bytes(e[4..8].try_into().unwrap());
            match (e[0], e[1]) { (2, 0) => Ev::Done(p as i32), (2, 1) => Ev::Skipped(p), (4, _) if p as u8 == 0x0e => Ev::Fault((p >> 8) as u8), (t, _) => Ev::Other(t) }
        }).collect()
    }
    /// Run a procedure and wait for its result.
    fn call(&self, h: &mut Host, name: &str, a: &[i32]) -> Result<i32, String> {
        self.events();
        self.exec(name, a);
        for _ in 0..4000 {
            for e in self.events() {
                match e { Ev::Done(v) => return Ok(v), Ev::Fault(c) => return Err(format!("fault {}", c)), _ => {} }
            }
            h.delay_us(100);
            if h.hang.is_some() { break }
        }
        Err(format!("no result (status {}, hang {:?})", self.status(), h.hang))
    }
    fn expect(&mut self, h: &mut Host, name: &str, a: &[i32], want: Result<i32, String>) {
        let got = self.call(h, name, a);
        self.check(got == want, format!("{}({:?}) gave {:?}, expected {:?}", name, a, got, want));
    }
    fn start(&mut self, h: &mut Host, profile: u8, mode: u8) {
        (self.k.config)(profile, 1);
        let ok = self.load();
        let st = self.status();
        self.check(ok, format!("profile {:#x}: script not accepted, status {}", profile, st));
        (self.mode)(mode);
        h.delay_us(60_000);
        self.events();
    }
}

fn vram32(h: &Host, off: u32) -> i32 { h.sim.soc.ram_peek32(h.sim.var32("g_vram").unwrap() + off) as i32 }

fn front(h: &Host) -> Vec<u8> {
    let (a, n) = (h.sim.var32("g_fb_front").unwrap() - 0x2000_0000, h.sim.var32("g_fb_size").unwrap());
    h.sim.soc.ram[a as usize..(a + n) as usize].to_vec()
}

/// Everything outside the VM heap that scripts must not touch by accident.
fn arena_sum(h: &Host) -> u64 {
    let mut s = 0xcbf2_9ce4_8422_2325u64;
    let (v, n) = (h.sim.var32("g_vram").unwrap() - 0x2000_0000, h.sim.var32("g_vram_size").unwrap());
    let b = h.sim.var32("g_fb_back").unwrap() - 0x2000_0000;
    let f = h.sim.var32("g_fb_size").unwrap();
    for (a, n) in [(v, n), (b, f)] { for x in &h.sim.soc.ram[a as usize..(a + n) as usize] { s = (s ^ *x as u64).wrapping_mul(0x100_0000_01b3) } }
    s
}

/// Swap buffers and return the picture now on screen.
fn swap_and_get(vm: &Vm, h: &mut Host) -> Vec<u8> {
    vm.k.cmd(0x70, &[]);
    vm.k.q::<1>(0xE1);
    h.delay_us(40_000);
    front(h)
}

/// Try a script: run procedures, show results, messages and the picture.
pub fn cmd_script(o: Opts) {
    let mut h = boot(&o);
    let d = Demo::load(&o.dll);
    let api = h.api();
    d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
    d.sym::<extern "C" fn()>("sdk_hal_init")();
    let vm = Vm::new(&d, &o.amx);
    let h = &mut h;
    (vm.k.config)(o.profile, 1);
    if vm.load() {
        println!("loaded, {}% of the VM heap used", vm.state()[1]);
        (vm.mode)(o.mode);
        if o.verbose { for c in h.sim.cpu.iter_mut() { c.prof = Some(Default::default()) } }
        for c in &o.calls {
            let mut p = c.split(',');
            let name = p.next().unwrap();
            let a: Vec<i32> = p.map(|x| x.parse().unwrap_or_else(|_| panic!("{}: arguments must be numbers", c))).collect();
            let t = h.t;
            let r = vm.call(h, name, &a);
            println!("{}({}) -> {}   [{:.2} ms]", name, a.iter().map(|x| x.to_string()).collect::<Vec<_>>().join(", "),
                match r { Ok(v) => v.to_string(), Err(e) => e }, (h.t - t) as f64 / FS_PER_MS as f64);
        }
        for (i, c) in h.sim.cpu.iter_mut().enumerate() {
            let Some(p) = c.prof.take() else { continue };
            let mut by: std::collections::HashMap<String, (u64, u64)> = Default::default();
            for (pc, (cy, wait)) in p { let e = by.entry(h.sim.soc.sym(pc).split('+').next().unwrap().to_string()).or_default(); e.0 += cy; e.1 += wait }
            let mut v: Vec<_> = by.into_iter().collect();
            v.sort_by_key(|x| std::cmp::Reverse(x.1.0));
            let total: u64 = v.iter().map(|x| x.1.0).sum();
            println!("core {}: {} cycles", i, total);
            for (n, (cy, wait)) in v.iter().take(22) { println!("  {:5.1}%  {:32} {:9} cycles, {:3}% waiting for flash", *cy as f64 * 100.0 / total as f64, n, cy, wait * 100 / cy.max(&1)) }
        }
        for s in &o.schedule { vm.sched(s, 0) }
        let c0 = counters(h);
        h.delay_us((o.ms * 1000.0) as u64);
        println!("{}", video_line(h, c0));
        for e in vm.events() { println!("event: {:?}", e) }
        let png = format!("{}/script.png", o.out);
        if shot(h, &png).is_some() { println!("picture: {}", png) }
    } else {
        println!("the GPU refused the script (status {:#04x})", vm.status());
        h.delay_us(20_000);
    }
    let log = String::from_utf8_lossy(&h.sim.soc.usb.log).to_string();
    for l in log.lines().filter(|l| l.contains("[script]") || l.contains("[vm]")) { println!("{}", l) }
    for f in h.sim.cpu.iter().flat_map(|c| &c.fault_log) { println!("protection fault: {}", f) }
    dump(h, 0);
}

pub fn cmd_vm(o: Opts) {
    let t0 = std::time::Instant::now();
    let which = o.list.first().copied().unwrap_or(0);
    let mut h = boot(&o);
    let d = Demo::load(&o.dll);
    let api = h.api();
    d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
    d.sym::<extern "C" fn()>("sdk_hal_init")();
    let mut vm = Vm::new(&d, &o.amx);
    let mut r = Rng(o.seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
    let h = &mut h;
    let info = match which {
        0 => language(&mut vm, h),
        1 => pictures(&mut vm, h, &o),
        2 => autonomous(&mut vm, h, &o),
        3 => latency(&mut vm, h),
        4 => frame_triggers(&mut vm, h),
        5 => endless(&mut vm, h),
        6 => faulty(&mut vm, h),
        7 => damaged(&mut vm, h, &mut r),
        8 => drawing_state(&mut vm, h),
        9 => waiting(&mut vm, h),
        10 => stress(&mut vm, h, &mut r, &o),
        _ => scrambled(&mut vm, h, &mut r),
    };
    let s = &h.sim;
    let mut errs = std::mem::take(&mut vm.errs);
    if s.soc.hstx.underruns != 0 { errs.push(format!("{} HSTX underruns", s.soc.hstx.underruns)) }
    if s.reboots != 0 { errs.push(format!("{} reboots", s.reboots)) }
    if s.soc.contention_pins != 0 { errs.push(format!("pins driven from both ends: {:#x}", s.soc.contention_pins)) }
    if h.undriven_reads != 0 { errs.push(format!("{} MISO bits read while the GPU was not driving", h.undriven_reads)) }
    if let Some(f) = s.fault() { errs.insert(0, f.clone()) }
    if let Some(f) = &h.hang { errs.push(format!("host gave up: {}", f)) }
    for w in s.soc.warnings.iter().take(5) { errs.push(format!("warning: {}", w)) }
    let room = s.cpu.iter().map(|c| c.psp_room).min().unwrap();
    println!("{} vm {}: {} | underrun slack {:.0} ns, stacks used {}/{}/{} B | sim {:.1} s wall {:.1} s", if errs.is_empty() { "PASS" } else { "FAIL" }, NAMES[which.min(11)], info,
        s.soc.hstx.min_slack as f64 / 1e6, 0x2008_2000 - s.cpu[0].sp_min, 0x2008_1000 - s.cpu[1].sp_min, if room > 4096 { 0 } else { 4096 - room }, s.now_fs as f64 / 1e15, t0.elapsed().as_secs_f64());
    for e in errs.iter().take(12) { println!("    {}", e) }
    if o.verbose { println!("{}", String::from_utf8_lossy(&s.soc.usb.log)) }
    if !errs.is_empty() { std::process::exit(1) }
}

fn language(vm: &mut Vm, h: &mut Host) -> String {
    // Order of errors before anything is loaded
    (vm.k.config)(1, 0);
    vm.check(vm.state() == [0, 0], format!("state without heap: {:?}", vm.state()));
    vm.exec("main", &[]);
    vm.check(vm.status() == 6, format!("exec without heap: status {}", vm.status()));
    vm.check(!vm.load(), "loaded without a heap".into());
    (vm.k.config)(1, 1);
    vm.check(vm.state() == [1, 0], format!("state with empty heap: {:?}", vm.state()));
    vm.exec("main", &[]);
    vm.check(vm.status() == 6, format!("exec without script: status {}", vm.status()));
    for mode in 0..3u8 {
        vm.start(h, 1, mode);
        let st = vm.state();
        vm.check(st[0] == 2 && st[1] > 10 && st[1] < 100, format!("state after loading: {:?}", st));
        vm.expect(h, "main", &[], Ok(4242));
        vm.expect(h, "add3", &[1, 2, 3], Ok(123));
        vm.expect(h, "add3", &[-1, 0, 100000], Ok(99900));
        vm.expect(h, "eight", &[80, 7, 60, 5, 40, 3, 20, 1], Ok(184));
        for i in 1..4 { vm.expect(h, "count", &[], Ok(i)) }
        // Each call must run exactly once, wherever in a time slice it ends
        let mut want = 3;
        for i in 0..if mode == 0 { 100 } else { 1500 } {
            vm.events();
            vm.exec("count_after", &[i % 750]);
            want += 1;
            let mut ev = vec![];
            for _ in 0..40 { ev = vm.events(); if !ev.is_empty() { break } h.delay_us(20) }
            vm.check(ev == vec![Ev::Done(want)], format!("{}: call {} gave {:?}, expected {}", MODES[mode as usize], i, ev, want));
            if let Some(Ev::Done(v)) = ev.first() { want = *v }
        }
        for f in ["language", "conditions", "strings", "floats"] { vm.expect(h, f, &[], Ok(0)) }
        vm.exec("no_such_function", &[]);
        vm.check(vm.status() == 3, format!("unknown function: status {}", vm.status()));
        vm.k.cmd(0x91, b"add3\0\x01\x02\x03");
        vm.check(vm.status() == 3, "partial argument accepted".into());
        vm.k.cmd(0x91, b"add3");
        vm.check(vm.status() == 3, "unterminated name accepted".into());
        vm.k.cmd(0x93, b"tick\0\x03");
        vm.check(vm.status() == 3, "bad trigger accepted".into());
        vm.k.cmd(0x17, &[3]);
        vm.check(vm.status() == 3, "bad mode accepted".into());
        // several in a row keep their order
        vm.events();
        for i in 0..6 { vm.exec("add3", &[i, i, i]) }
        h.delay_us(20_000);
        let want: Vec<Ev> = (0..6).map(|i| Ev::Done(i * 111)).collect();
        let got = vm.events();
        vm.check(got == want, format!("{}: queued calls gave {:?}", MODES[mode as usize], got));
    }
    vm.exec("hello", &[]);
    h.delay_us(30_000);
    let log = String::from_utf8_lossy(&h.sim.soc.usb.log).to_string();
    vm.check(log.contains("[script] hello from Pawn, 7"), "Log() did not reach the serial port".into());
    (vm.reset)();
    vm.check(vm.state() == [1, 0], "VM_RESET did not unload".into());
    "all results right in all modes".into()
}

fn pictures(vm: &mut Vm, h: &mut Host, o: &Opts) -> String {
    let mut n = 0;
    for (id, w, _, bpp) in PROFILES {
        let mode = (n % 3) as u8;
        vm.start(h, id, mode);
        (vm.named)(cstr("asset").as_ptr(), 2048);
        (vm.reference)(0);
        (vm.reference)(1);
        let a = swap_and_get(vm, h);
        vm.expect(h, "shapes", &[], Ok(0));
        vm.expect(h, "blits", &[], Ok(0));
        let b = swap_and_get(vm, h);
        let bad: Vec<usize> = (0..a.len()).filter(|i| a[*i] != b[*i]).collect();
        let px = |i: usize| { let p = i as u32 / (bpp / 8); (p % w, p / w) };
        vm.check(bad.is_empty(), format!("profile {:#x} ({}): {} bytes differ, first at {:?}", id, MODES[mode as usize], bad.len(), bad.first().map(|i| px(*i))));
        vm.check(a.iter().collect::<std::collections::HashSet<_>>().len() > 15, format!("profile {:#x}: reference picture is nearly empty", id));
        if o.shots { shot(h, &format!("{}/vm_profile{:02x}.png", o.out, id)); }
        n += 1;
    }
    format!("{} profiles", n)
}

fn autonomous(vm: &mut Vm, h: &mut Host, o: &Opts) -> String {
    let mut out = vec![];
    for (profile, mode) in [(1u8, 0u8), (1, 1), (1, 2), (0x12, 0), (0x12, 2), (0x11, 1)] {
        vm.start(h, profile, mode);
        vm.sched("tick", 0);
        h.delay_us(30_000);
        let c0 = counters(h);
        let (t0, v0, b0) = (vram32(h, 0), h.sim.var32("s_vblanks").unwrap(), h.spi_bytes);
        // The host does nothing at all for 0.4 s.
        let mut pics = std::collections::HashSet::new();
        for _ in 0..24 { h.delay_us(16_683); pics.insert(front(h)); }
        let (ticks, frames) = (vram32(h, 0) - t0, (h.sim.var32("s_vblanks").unwrap() - v0) as i32);
        vm.check((ticks - frames).abs() <= 1 && frames > 20, format!("profile {:#x} {}: {} ticks in {} frames", profile, MODES[mode as usize], ticks, frames));
        vm.check(pics.len() > 20, format!("only {} different pictures", pics.len()));
        vm.check(h.spi_bytes == b0, "the host used SPI".into());
        let c1 = counters(h);
        vm.check(c1.1 == c0.1, format!("{} bad frames", c1.1 - c0.1));
        out.push(format!("{}/{}", ticks, frames));
        if o.shots { shot(h, &format!("{}/vm_tick{:02x}_{}.png", o.out, profile, mode)); }
        // A state update once per second is all it needs.
        vm.exec("set_speed", &[7]);
        h.delay_us(40_000);
        let p0 = (vram32(h, 0), vram32(h, 4));
        h.delay_us(100_000);
        let p1 = (vram32(h, 0), vram32(h, 4));
        vm.check(((p1.1 - p0.1 + 1000) % 1000) == ((p1.0 - p0.0) * 7) % 1000, format!("speed update ignored: {:?} -> {:?}", p0, p1));
        vm.unsched("tick");
        h.delay_us(20_000);
        let t = vram32(h, 0);
        h.delay_us(60_000);
        vm.check(vram32(h, 0) == t, "still ticking after unschedule".into());
        let ev = vm.events();
        vm.check(!ev.iter().any(|e| matches!(e, Ev::Fault(_) | Ev::Skipped(_))), format!("{:?}", ev));
        // Several at once, removing one leaves the others alone
        for f in ["vram_ticks", "background", "overlay"] { vm.sched(f, 0) }
        vm.unsched("background");
        h.delay_us(10_000);
        let a = vram32(h, 8);
        h.delay_us(100_000);
        let n = vram32(h, 8) - a;
        vm.check((5..=7).contains(&n), format!("{} ticks in 100 ms after removing another procedure", n));
        (vm.unsched)(std::ptr::null());
        h.delay_us(20_000);
        let a = vram32(h, 8);
        h.delay_us(50_000);
        vm.check(vram32(h, 8) == a, "still ticking after unscheduling everything".into());
    }
    format!("ticks/frames {}", out.join(" "))
}

/// Time for one GET_STATUS round trip, worst of n.
fn worst_query(vm: &mut Vm, h: &mut Host, n: usize) -> (f64, f64) {
    let (mut worst, mut sum) = (0u64, 0u64);
    for i in 0..n {
        h.delay_us(37 + (i as u64 * 13) % 50);
        let t = h.t;
        let ok = vm.k.q::<1>(0xE0).is_some();
        vm.check(ok, "query failed under load".into());
        worst = worst.max(h.t - t);
        sum += h.t - t;
    }
    (worst as f64 / 1e9, sum as f64 / n as f64 / 1e9)
}

fn latency(vm: &mut Vm, h: &mut Host) -> String {
    let mut out = vec![];
    vm.start(h, 1, 0);
    let idle = worst_query(vm, h, 200);
    out.push(format!("idle {:.0} us", idle.0));
    for mode in [1u8, 2] {
        for f in ["work", "draw_work"] {
            vm.start(h, 1, mode);
            vm.exec(f, &[100_000_000]);
            h.delay_us(5_000);
            let q = worst_query(vm, h, 400);
            out.push(format!("{} {} {:.0} us", MODES[mode as usize], f, q.0));
            // 60x60 rectangles are drawn in one go; plain code can be stopped anywhere
            let limit = if f == "work" { 100.0 } else { 250.0 };
            vm.check(q.0 < limit, format!("{} {}: a query took {:.0} us (mean {:.0}, idle {:.0})", MODES[mode as usize], f, q.0, q.1, idle.0));
            // host drawing goes on, and shows what it should
            for i in 0..12u8 {
                vm.k.cmd(0x12, &[]);
                vm.k.cmd(0x31, &[i * 17, i]);
                vm.k.cmd(0x60, b"\x0a\0\xc8\0\0\xff\xff\x01still here\0");
                vm.k.cmd(0x13, &[]);
            }
            vm.check(vm.state()[0] == 2, "state wrong under load".into());
            (vm.reset)();
            vm.check(vm.state()[0] == 1, "VM_RESET did not stop it".into());
            (vm.mode)(0);
            vm.k.q::<1>(0xE1);
            h.delay_us(40_000);
            if let Err(e) = picture_matches(h, 320, 240, 8, false) { vm.check(false, e) }
        }
    }
    // the same work gives the same result however often it is interrupted
    let mut res = vec![];
    for mode in 0..3u8 {
        vm.start(h, 1, mode);
        vm.exec("work", &[60_000]);
        for _ in 0..200 { vm.k.q::<1>(0xE0); }
        h.delay_us(150_000);
        res.push(vram32(h, 12));
        vm.check(vm.events().contains(&Ev::Done(77)), format!("{}: work did not finish", MODES[mode as usize]));
    }
    let mut x = 1i32;
    for _ in 0..60_000 { x = x.wrapping_mul(1103515245).wrapping_add(12345) }
    vm.check(res.iter().all(|r| *r == x), format!("results differ between modes: {:x?}, expected {:x}", res, x));
    out.join(", ")
}

fn frame_triggers(vm: &mut Vm, h: &mut Host) -> String {
    let mut frames = 0;
    for mode in 0..3u8 {
        vm.start(h, 1, mode);
        vm.sched("background", 1);
        vm.sched("overlay", 2);
        for i in 0..40u32 {
            vm.k.cmd(0x12, &[]);
            if mode != 0 { h.delay_us(3000) } // runs alongside: give the background time
            let x = (100 + i) as u8;
            vm.k.cmd(0x30, &[5, x, 0, 100, 0, 20, 0, 20, 0, 0x1c, 0]);
            vm.k.cmd(0x30, &[5, 5, 0, 5, 0, 60, 0, 60, 0, 0xfc, 0]);
            vm.k.cmd(0x13, &[]);
            vm.k.q::<1>(0xE1);
            h.delay_us(17_000);
            let f = front(h);
            let px = |x: u32, y: u32| f[(y * 320 + x) as usize];
            let got = [px(300, 200), px(x as u32 + 5, 105), px(50, 50), px(15, 15)];
            vm.check(got == [0x03, 0x1c, 0xfc, 0xe0], format!("{} frame {}: layers wrong: {:02x?}", MODES[mode as usize], i, got));
            frames += 1;
        }
        let ev = vm.events();
        vm.check(!ev.iter().any(|e| matches!(e, Ev::Fault(_) | Ev::Skipped(_))), format!("{:?}", ev));
        // Two procedures on one trigger, and the wrong trigger for a known one
        vm.sched("vram_ticks", 2);
        vm.check(vm.status() == 0, "third schedule refused".into());
        vm.sched("vram_ticks", 0);
        vm.check(vm.status() == 3, "trigger changed without unscheduling".into());
        let a = vram32(h, 8);
        for _ in 0..5 { vm.k.cmd(0x12, &[]); vm.k.cmd(0x13, &[]) }
        vm.k.q::<1>(0xE1);
        vm.check(vram32(h, 8) - a == 5, format!("{}: {} runs for 5 frames", MODES[mode as usize], vram32(h, 8) - a));
    }
    format!("{} frames, layers always complete", frames)
}

fn endless(vm: &mut Vm, h: &mut Host) -> String {
    let mut out = vec![];
    for f in ["runaway", "runaway_draw"] {
        // Blocking: stopped by the time limit, reported, and the VM is usable again
        vm.start(h, 1, 0);
        let t = h.t;
        vm.exec(f, &[]);
        let st = vm.status();
        let ms = (h.t - t) as f64 / FS_PER_MS as f64;
        vm.check(st == 0x0e && ms > 240.0 && ms < 300.0, format!("{} blocking: status {} after {:.0} ms", f, st, ms));
        let ev = vm.events();
        vm.check(ev == vec![Ev::Fault(0x40)], format!("{} blocking: events {:?}", f, ev));
        vm.expect(h, "add3", &[1, 2, 3], Ok(123));
        // Scheduled: fails once, then is out of the way
        vm.sched(f, 0);
        h.delay_us(400_000);
        vm.check(vm.events() == vec![Ev::Fault(0x40)], format!("{} scheduled: wrong events", f));
        let w = worst_query(vm, h, 20).0;
        vm.check(w < 200.0, format!("queries still slow: {:.0} us", w));
        vm.expect(h, "add3", &[1, 2, 3], Ok(123));

        for mode in 1..3u8 {
            let m = MODES[mode as usize];
            // VM_RESET, then a fresh start
            vm.start(h, 1, mode);
            vm.exec(f, &[]);
            h.delay_us(30_000);
            vm.check(vm.k.q::<1>(0xE1) == Some([1]), format!("{} {}: GPU does not answer", f, m));
            (vm.reset)();
            vm.check(vm.state() == [1, 0], format!("{} {}: still loaded after VM_RESET", f, m));
            vm.check(vm.load(), format!("{} {}: cannot load again", f, m));
            vm.expect(h, "add3", &[4, 5, 6], Ok(456));
            // Loading over it
            vm.exec(f, &[]);
            h.delay_us(3_000);
            vm.check(vm.load(), format!("{} {}: cannot load over a running script", f, m));
            vm.expect(h, "count", &[], Ok(1));
            // Profile switch
            vm.exec(f, &[]);
            h.delay_us(3_000);
            vm.start(h, 0x12, mode);
            vm.expect(h, "count", &[], Ok(1));
            // Mode changes while it runs, ending in blocking mode, which stops it
            vm.exec(f, &[]);
            for m2 in [3 - mode, mode, 3 - mode, mode] {
                h.delay_us(2_000);
                (vm.mode)(m2);
                vm.check(vm.status() == 0, "mode change refused".into());
            }
            let t = h.t;
            (vm.mode)(0);
            let st = vm.status();
            vm.check(st == 0x0e, format!("{} {}: status {} after switching to blocking", f, m, st));
            vm.check(((h.t - t) as f64) < 300.0 * FS_PER_MS as f64, "switching to blocking took too long".into());
            vm.expect(h, "add3", &[1, 2, 3], Ok(123));
        }
        // RESET pin while it runs
        for mode in 0..3u8 {
            vm.start(h, 1, mode);
            vm.exec(f, &[]);
            h.delay_us(20_000);
            let t = h.t;
            (vm.k.reset_pin)();
            let ok = (vm.k.wait)(2000);
            let p = vm.k.q::<1>(0xE1);
            let ms = (h.t - t) as f64 / FS_PER_MS as f64;
            vm.check(ok != 0 && p == Some([0xff]) && ms < 60.0, format!("{} {}: RESET took {:.1} ms, profile {:x?}", f, MODES[mode as usize], ms, p));
            out.push(format!("{:.1}", ms));
        }
    }
    format!("RESET during a loop takes {} ms", out.join(" "))
}

fn faulty(vm: &mut Vm, h: &mut Host) -> String {
    let cases: [(&str, &[i32], u8); 16] = [("deep", &[], 3), ("bad_index", &[4], 4), ("bad_index", &[-1], 4), ("divide", &[0], 11), ("bad_format", &[], 25),
        ("bad_setarg", &[], 5), ("bad_vram", &[], 4), ("bad_blit", &[], 4), ("bad_blit2", &[], 5), ("bad_copy", &[], 5),
        ("ref_write", &[-100_000], 5), ("ref_write", &[30_000_000], 5), ("ref_read", &[-20_000], 5), ("idx_write", &[-100_000], 5), ("idx_write", &[-6000], 5), ("idx_write", &[100_000], 5)];
    let mut n = 0;
    for mode in 0..3u8 {
        vm.start(h, 1, mode);
        for i in 0..3u8 { (vm.k.upload)(i as u32 * 5000, vec![i + 1; 5000].as_ptr(), 5000) }
        vm.expect(h, "count", &[], Ok(1));
        for (f, a, e) in cases {
            let before = arena_sum(h);
            vm.expect(h, f, a, Err(format!("fault {}", e)));
            vm.check(arena_sum(h) == before, format!("{} wrote outside the VM heap", f));
            vm.expect(h, "divide", &[8], Ok(125));
            n += 1;
        }
        let r = vm.call(h, "bad_string", &[]);
        vm.check(r.is_ok(), format!("unterminated string: {:?}", r));
        vm.expect(h, "bad_index", &[3], Ok(0));
        // Globals survive faults
        vm.expect(h, "count", &[], Ok(2));
        // A scheduled one is taken off the schedule, others go on
        vm.sched("bad_vram", 0);
        vm.sched("vram_ticks", 0);
        h.delay_us(100_000);
        let ev = vm.events();
        vm.check(ev == vec![Ev::Fault(4)], format!("{}: scheduled fault gave {:?}", MODES[mode as usize], ev));
        let a = vram32(h, 8);
        h.delay_us(50_000);
        vm.check(vram32(h, 8) > a, "other procedures stopped too".into());
    }
    let log = String::from_utf8_lossy(&h.sim.soc.usb.log).to_string();
    vm.check(log.contains("bad_index stopped at code offset") && log.contains("array index out of bounds"), "fault not explained on the serial port".into());
    format!("{} faults contained", n)
}

fn damaged(vm: &mut Vm, h: &mut Host, r: &mut Rng) -> String {
    vm.start(h, 1, 0);
    let good = vm.amx.clone();
    let chunk = |vm: &Vm, off: u32, last: bool, d: &[u8]| {
        let mut p = vec![0u8];
        p.extend(off.to_le_bytes());
        p.extend((d.len() as u32).to_le_bytes());
        p.push(last as u8);
        p.extend(d);
        vm.k.cmd(0x90, &p);
        vm.status()
    };
    // Missing, repeated and misplaced chunks; continuing without a start
    let parts: Vec<(u32, &[u8])> = good.chunks(4000).scan(0u32, |o, c| { let at = *o; *o += c.len() as u32; Some((at, c)) }).collect();
    let last = parts.len() - 1;
    let send = |vm: &Vm, i: usize| chunk(vm, parts[i].0, i == last, parts[i].1);
    send(vm, 0);
    vm.check(send(vm, 2) == 3 && vm.state()[0] == 1, "missing chunk not noticed".into());
    vm.check(send(vm, 1) == 3, "chunk without a start accepted".into());
    send(vm, 0);
    send(vm, 1);
    send(vm, 2);
    vm.check(send(vm, 1) == 3 && vm.state()[0] == 1, "misplaced chunk accepted".into());
    let mut st = 0;
    for i in 0..=last { st |= send(vm, i); if i != last { st |= send(vm, i) } }
    vm.check(st == 0 && vm.state()[0] == 2, format!("every chunk twice: status {}", st));
    vm.expect(h, "main", &[], Ok(4242));
    // Too large, unknown function
    vm.amx = good.clone();
    vm.amx[24..28].copy_from_slice(&60_000i32.to_le_bytes());
    vm.check(!vm.load() && vm.status() != 0, "program larger than the heap accepted".into());
    vm.amx = good.clone();
    let at = good.windows(10).position(|w| w == b"FillScreen").unwrap();
    vm.amx[at..at + 10].copy_from_slice(b"FillScreem");
    h.delay_us(20_000); // the GPU drops text that does not fit into the USB buffer: let it drain
    vm.check(!vm.load(), "unknown function accepted".into());
    h.delay_us(5_000);
    let log = String::from_utf8_lossy(&h.sim.soc.usb.log).to_string();
    vm.check(log.contains("unknown function FillScreem"), "unknown function not named on the serial port".into());
    // Random damage that a correct CRC does not reveal: in the header and
    // tables, or cut short. The GPU may refuse or run it, but must survive.
    let cod = i32::from_le_bytes(good[12..16].try_into().unwrap()) as u64;
    let mut accepted = 0;
    for i in 0..150 {
        vm.amx = good.clone();
        if i % 5 == 0 { vm.amx.truncate(1 + r.n(good.len() as u64 - 1) as usize) }
        else { for _ in 0..1 + r.n(3) { let k = r.n(cod) as usize; vm.amx[k] = r.n(256) as u8 } }
        let off = vm.amx.len();
        let st = if off <= 4000 { chunk(vm, 0, true, &vm.amx) } else {
            let d = vm.amx.clone();
            let mut p = 0;
            let mut st = 0;
            while p < d.len() { let n = (d.len() - p).min(4000); st = chunk(vm, p as u32, p + n == d.len(), &d[p..p + n]); p += n }
            st
        };
        if st == 0 { accepted += 1; vm.exec("main", &[]); }
        vm.check(vm.k.q::<1>(0xE1) == Some([1]), format!("GPU gone after damaged program {}", i));
        if h.hang.is_some() || h.sim.fault().is_some() { break }
    }
    // Bit errors on the wire while loading: the SDK repeats the upload
    vm.amx = good;
    let mut g = Rng(r.n(1 << 40) | 1);
    h.glitch = Some(Box::new(move |_| g.n(100_000) == 0));
    let mut ok = 0;
    for _ in 0..12 { if vm.load() { ok += 1 } }
    h.glitch = None;
    vm.check(ok == 12, format!("only {} of 12 noisy uploads succeeded", ok));
    vm.check(vm.load(), "good program refused afterwards".into());
    vm.expect(h, "language", &[], Ok(0));
    format!("150 damaged programs ({} harmless), {} of 12 noisy uploads recovered", accepted, ok)
}

/// Random changes to the bytecode and data of a program. It may do anything it
/// likes to itself, but the GPU has to stay in charge.
fn scrambled(vm: &mut Vm, h: &mut Host, r: &mut Rng) -> String {
    vm.start(h, 1, 1);
    let good = vm.amx.clone();
    let word = |i: usize| i32::from_le_bytes(good[i..i + 4].try_into().unwrap()) as u64;
    let (cod, dat) = (word(12), word(16));
    let fs = ["shapes", "blits", "strings", "floats", "language", "tick", "conditions", "deep", "count", "bad_string", "frames", "work", "leaky_state"];
    let (mut loaded, mut faults, mut done) = (0, 0, 0);
    for i in 0..70 {
        vm.amx = good.clone();
        let range = if i % 4 == 3 { (dat, good.len() as u64) } else { (cod, dat) };
        for _ in 0..1 + r.n(if i % 2 == 0 { 4 } else { 60 }) {
            let k = (range.0 + r.n(range.1 - range.0)) as usize;
            // whole instructions and operands, or single bytes
            if r.n(2) == 0 { vm.amx[k] = r.n(256) as u8 } else { let k = k & !3; let v = [r.n(180) as u32, r.n(1u64 << 32) as u32, r.n(200) as u32 * 4, !(r.n(5000) as u32)][r.n(4) as usize]; vm.amx[k..k + 4].copy_from_slice(&v.to_le_bytes()) }
        }
        h.deadline = h.t + 3000 * FS_PER_MS;
        let ok = vm.load();
        if ok {
            loaded += 1;
            (vm.mode)(1 + r.n(2) as u8);
            for _ in 0..5 { vm.exec(fs[r.n(fs.len() as u64) as usize], &[r.n(50) as i32]) }
            h.delay_us(6_000);
            for e in vm.events() { match e { Ev::Fault(_) => faults += 1, Ev::Done(_) => done += 1, _ => {} } }
        }
        let ok = vm.k.q::<1>(0xE1) == Some([1]) && vm.k.q::<4>(0xE7).map(u32::from_le_bytes) == Some(CAPS);
        vm.check(ok, format!("GPU gone after program {}", i));
        if h.hang.is_some() || h.sim.fault().is_some() { break }
    }
    h.deadline = u64::MAX;
    vm.amx = good;
    vm.start(h, 1, 0);
    vm.expect(h, "language", &[], Ok(0));
    vm.expect(h, "strings", &[], Ok(0));
    format!("seed: 70 programs, {} loaded, {} calls finished, {} stopped, {} by memory protection", loaded, done, faults, h.sim.cpu.iter().map(|c| c.faults).sum::<u64>())
}

fn drawing_state(vm: &mut Vm, h: &mut Host) -> String {
    for mode in 0..3u8 {
        let mut want = vec![];
        for with_script in [false, true] {
            vm.start(h, 1, mode);
            // The host works with settings of its own
            vm.k.cmd(0x31, &[0x25, 0]);
            vm.k.cmd(0x20, &[20, 0, 20, 0, 200, 0, 100, 0]); // clip
            vm.k.cmd(0x15, &[0]);
            for i in 0..6u8 {
                if with_script { for _ in 0..3 { vm.exec("leaky_state", &[]) } }
                vm.k.cmd(0x30, &[5, i * 30, 0, 10, 0, 25, 0, 200, 0, 0xe0 + i, 0]);
            }
            vm.k.cmd(0x21, &[]);
            let st = vm.status();
            vm.check(st == 0, format!("clip stack disturbed: status {}", st));
            vm.k.cmd(0x30, &[5, 0, 1, 200, 0, 30, 0, 30, 0, 0x1c, 0]);
            if with_script { vm.expect(h, "leaky_state", &[], Ok(0)) }
            let p = swap_and_get(vm, h);
            if with_script { let n = p.iter().zip(&want).filter(|(a, b): &(&u8, &u8)| a != b).count(); vm.check(n == 0, format!("{}: {} pixels differ", MODES[mode as usize], n)) } else { want = p }
        }
        // The script starts clean even if the host has a clip set
        vm.k.cmd(0x20, &[20, 0, 20, 0, 5, 0, 5, 0]);
        vm.expect(h, "leaky_state", &[], Ok(0));
        vm.expect(h, "show", &[0x77], Ok(0));
        h.delay_us(40_000);
        let f = front(h);
        vm.check(f.iter().all(|p| *p == 0x77), format!("{}: script drawing was clipped", MODES[mode as usize]));
    }
    "host and script do not see each other's settings".into()
}

fn waiting(vm: &mut Vm, h: &mut Host) -> String {
    let mut out = vec![];
    for mode in 0..3u8 {
        let m = MODES[mode as usize];
        vm.start(h, 1, mode);
        let r = vm.call(h, "nap", &[60]);
        vm.check(matches!(r, Ok(60..=62)), format!("{}: sleep 60 took {:?} ms", m, r));
        let r = vm.call(h, "frames", &[10]);
        vm.check(matches!(r, Ok(10..=12)), format!("{}: 10 buffer flips took {:?} frames", m, r));
        // Longer than a frame: triggers are skipped and that is reported once
        if mode > 0 {
            vm.sched("tick", 0);
            vm.exec("nap", &[80]);
            h.delay_us(150_000);
            let ev = vm.events();
            let k = ev.iter().filter(|e| matches!(e, Ev::Skipped(_))).count();
            vm.check(k == 1, format!("{}: {:?}", m, ev));
            vm.unsched("tick");
            // A procedure that never returns, but waits politely
            vm.exec("forever", &[]);
            h.delay_us(20_000);
            let a = vram32(h, 16);
            let q = worst_query(vm, h, 100).0;
            h.delay_us(100_000);
            let n = vram32(h, 16) - a;
            vm.check((5..=8).contains(&n), format!("{}: {} rounds in 100 ms", m, n));
            vm.check(q < 100.0, format!("{}: query took {:.0} us while a script waits", m, q));
            // More calls than the queue holds are refused, not lost silently
            let mut st = 0;
            for _ in 0..9 { vm.exec("count", &[]); st = vm.status() }
            vm.check(st == 0x0f, format!("{}: ninth queued call gave status {}", m, st));
        }
        out.push(m);
    }
    "sleep, WaitVblank, overruns and a full queue behave".into()
}

fn stress(vm: &mut Vm, h: &mut Host, r: &mut Rng, o: &Opts) -> String {
    let end = h.t + (o.ms * FS_PER_MS as f64) as u64;
    let (mut rounds, mut calls, mut faults, mut queries, mut resets) = (0, 0u32, 0u32, 0u32, 0);
    let fs = ["tick", "vram_ticks", "background", "overlay", "shapes", "leaky_state", "show_name"];
    while h.t < end && h.hang.is_none() && vm.errs.len() < 8 {
        let (id, w, hgt, bpp) = PROFILES[r.n(6) as usize];
        let mode = r.n(3) as u8;
        rounds += 1;
        vm.start(h, id, mode);
        let c0 = counters(h);
        let mut count = 0;
        let mut hist: Vec<String> = vec![format!("{:#x}/{}", id, mode)];
        for f in fs { if r.n(3) == 0 { vm.sched(f, r.n(3) as u8) } }
        for _ in 0..10 + r.n(30) {
            let what = r.n(13);
            hist.push(what.to_string());
            match what {
                0 => vm.exec("shapes", &[]),
                1 => vm.exec("work", &[r.n(20_000) as i32]),
                2 => vm.exec("draw_work", &[r.n(20) as i32]),
                3 => { let c: &[(&str, &[i32])] = &[("bad_index", &[9]), ("deep", &[]), ("divide", &[0]), ("bad_vram", &[])]; let (f, a) = c[r.n(4) as usize]; vm.exec(f, a); faults += 1 }
                4 => { let n = 1 + r.n(6000) as usize; let b: Vec<u8> = vec![count as u8; n]; (vm.k.upload)(2000 + r.n(40_000) as u32, b.as_ptr(), n as u32) }
                5 => { vm.k.cmd(0x12, &[]); vm.k.cmd(0x31, &[r.n(256) as u8, r.n(256) as u8]); vm.k.cmd(0x60, b"\x0a\0\x0a\0\0\xff\xff\x02stress\0"); vm.k.cmd(0x13, &[]) }
                6 => { queries += 1; let ok = vm.k.q::<1>(0xE1) == Some([id]); vm.check(ok, "GET_PROFILE wrong".into()) }
                7 => { queries += 1; let ok = vm.k.q::<4>(0xE7).map(u32::from_le_bytes) == Some(CAPS); vm.check(ok, "GET_CAPABILITIES wrong".into()) }
                8 => { queries += 1; let ok = vm.state()[0] == 2; vm.check(ok, "script gone".into()) }
                9 => { let f = fs[r.n(7) as usize]; if r.n(2) == 0 { vm.unsched(f) } else { vm.sched(f, r.n(3) as u8) } }
                10 => { let m = r.n(3) as u8; hist.push(format!("mode{}", m)); (vm.mode)(m) }
                11 => h.delay_us(r.n(20_000)),
                _ => { let v = [r.n(1000) as i32, r.n(1000) as i32, r.n(1000) as i32]; vm.exec("add3", &v); calls += 1 }
            }
            count += 1;
        }
        // Everything must have come to rest or be stoppable, and still compute correctly
        (vm.unsched)(std::ptr::null());
        h.delay_us(200_000);
        // A flood fill over a whole screen the host has just cleared takes long
        let idle = |h: &Host| h.sim.var32("s_queue_in") == h.sim.var32("s_queue_out") && h.sim.soc.ram[(h.sim.soc.sym_addr["s_running"] - 0x2000_0000) as usize] == 0;
        for _ in 0..40 { if idle(h) { break } h.delay_us(50_000) }
        vm.check(idle(h), format!("scripts still running after 2 s: {}", hist.join(" ")));
        vm.events();
        vm.expect(h, "strings", &[], Ok(0));
        vm.expect(h, "eight", &[80, 7, 60, 5, 40, 3, 20, 1], Ok(184));
        let c1 = counters(h);
        vm.check(c1.1 == c0.1, format!("profile {:#x}: {} bad frames", id, c1.1 - c0.1));
        vm.k.q::<1>(0xE1);
        h.delay_us(20_000);
        if let Err(e) = picture_matches(h, w, hgt, bpp, false) { vm.check(false, format!("profile {:#x}: {}", id, e)) }
        if r.n(3) == 0 {
            resets += 1;
            vm.exec("work", &[1_000_000]);
            (vm.k.reset_pin)();
            let ok = (vm.k.wait)(2000) != 0 && vm.k.q::<1>(0xE1) == Some([0xff]);
            vm.check(ok, "no recovery after RESET".into());
        }
    }
    format!("seed {}: {} rounds, {} calls, {} faults, {} queries, {} resets", o.seed, rounds, calls, faults, queries, resets)
}

/// Drawing commands with random arguments: opcode, sub-opcode, layout
/// (h = coordinate, s = size or radius, b = byte, c = colour, o = VRAM offset).
const DRAWS: [(u8, u8, &str); 30] = [
    (0x30, 0x01, "hhc"), (0x30, 0x02, "hhhhbc"), (0x30, 0x03, "hhhhbbc"), (0x30, 0x04, "hhssbc"), (0x30, 0x05, "hhssc"), (0x30, 0x06, "hhssbbc"),
    (0x30, 0x07, "hhssbc"), (0x30, 0x08, "hhsbc"), (0x30, 0x09, "hhsc"), (0x30, 0x0a, "hhssbc"), (0x30, 0x0b, "hhssc"), (0x30, 0x0c, "hhshhbc"),
    (0x30, 0x0d, "hhhhhhc"), (0x30, 0x0e, "hhhhhhc"), (0x30, 0x0f, "hhchhchhc"), (0x30, 0x10, "p"), (0x30, 0x11, "hhhhhhbc"), (0x30, 0x12, "hhhhhhhhbc"),
    (0x30, 0x13, "hhsscc1"), (0x30, 0x13, "hhsscc0"), (0x30, 0x14, "hhc"), (0x31, 0, "c"), (0x32, 0, "hhsshh0"), (0x34, 0, "oobbsshh"), (0x35, 0, "hh0c"),
    (0x51, 0, "hhssobc"), (0x52, 0, "osSbbhhss"), (0x53, 0, "hhsso"), (0x60, 0, "t"), (0x33, 0, "cc"),
];

fn random_draw(r: &mut Rng, k: usize, w: u32, extreme: bool) -> (u8, Vec<u8>) {
    let (op, sub, f) = DRAWS[k];
    let mut p = if op == 0x30 { vec![sub] } else { vec![] };
    let wild = [i16::MIN, i16::MIN + 1, -16384, -1, 0, 1, 255, 16383, 16384, 32000, i16::MAX - 1, i16::MAX];
    // Versions up to 1.1.0 overflowed for large ellipses and for captures that
    // begin right of the screen, and mirrored sprites instead of rotating them
    // by 90 degrees; stay clear of all three when comparing.
    let small = op == 0x30 && (sub == 0x0a || sub == 0x0b);
    let coord = |r: &mut Rng| if !extreme { if op == 0x53 { r.n(w as u64 + 40) as i16 - 40 } else { r.n(w as u64 + 160) as i16 - 80 } } else if r.n(3) == 0 { r.n(65536) as u16 as i16 } else { wild[r.n(12) as usize] };
    let size = |r: &mut Rng| if !extreme { r.n(if small { 150 } else { w as u64 / 2 }) as i16 } else if r.n(3) == 0 { r.n(65536) as u16 as i16 } else { wild[r.n(12) as usize] };
    if f == "p" {
        let n = 3 + r.n(10) as u8;
        p.extend([n, r.n(256) as u8, r.n(256) as u8]);
        for _ in 0..2 * n { let v = coord(r); p.extend(v.to_le_bytes()) }
        return (op, p);
    }
    if f == "t" {
        for _ in 0..2 { let v = coord(r); p.extend(v.to_le_bytes()) }
        p.extend([0, r.n(256) as u8, r.n(256) as u8, if extreme { r.n(256) as u8 } else { r.n(7) as u8 }]);
        p.extend(&b"Hello, PicoGPU! 0123456789 The quick brown fox\0"[..]);
        return (op, p);
    }
    for c in f.chars() {
        match c {
            'h' => { let v = coord(r); p.extend(v.to_le_bytes()) }
            's' | 'S' => { let v = size(r); p.extend(v.to_le_bytes()) }
            'c' => p.extend([r.n(256) as u8, r.n(256) as u8]),
            'b' => p.push(if extreme { [0, 1, 128, 254, 255][r.n(5) as usize] } else { r.n(20) as u8 & if op == 0x51 { !1 } else { !0 } }),
            'o' => { let v = if extreme { [0u32, 5000, 100_000, 0xffff_fff0, 0xffff_ffff, r.n(1u64 << 32) as u32][r.n(6) as usize] } else { r.n(20_000) as u32 }; p.extend(v.to_le_bytes()) }
            _ => p.push(c as u8 - b'0'),
        }
    }
    (op, p)
}

/// Render targets, blended rectangles, images and letters: half of them possible,
/// so that they do not all end at the parameter checks.
fn random_image(r: &mut Rng, k: usize) -> (u8, Vec<u8>) {
    let wild = [i16::MIN, -16384, -1, 0, 1, 255, 640, 16384, i16::MAX];
    let any = |r: &mut Rng| if r.n(3) == 0 { r.n(65536) as u16 as i16 } else { wild[r.n(9) as usize] };
    let near = |r: &mut Rng| r.n(700) as i16 - 100;
    let good = r.n(2) == 0;
    let mut p: Vec<u8> = vec![];
    let offset = if good { r.n(40_000) as u32 & !3 } else { [0u32, 5000, 70_001, 0xffff_fff0, r.n(1u64 << 32) as u32][r.n(5) as usize] };
    match k {
        0 => {
            let (w, h) = if good { (1 + r.n(150) as i16, 1 + r.n(60) as i16) } else { (any(r), any(r)) };
            p.extend(offset.to_le_bytes());
            for v in [w, h] { p.extend(v.to_le_bytes()) }
            p.push([0u8, 0x10, 0x40][r.n(if good { 2 } else { 3 }) as usize]);
            (0x23, p)
        }
        1 => {
            for _ in 0..5 { let v = if good { near(r) } else { any(r) }; p.extend(v.to_le_bytes()) }
            p.push(r.n(256) as u8);
            (0x36, p)
        }
        2 => {
            for _ in 0..4 { let v = if r.n(2) == 0 { near(r) } else { any(r) }; p.extend(v.to_le_bytes()) }
            let format = [0u8, 0x10, 0x11, 0x40, 0x41][r.n(5) as usize];
            let (w, h) = if good { (1 + r.n(100) as i16, 1 + r.n(60) as i16) } else { (any(r), any(r)) };
            let stride = if good { w * 2 + 2 * r.n(3) as i16 } else { any(r) };
            p.extend(offset.to_le_bytes());
            for v in [w, h, stride] { p.extend(v.to_le_bytes()) }
            let flags = r.n(256) as u8;
            p.extend([format, flags, r.n(256) as u8, r.n(256) as u8, r.n(256) as u8]);
            if flags & 0x80 != 0 { for _ in 0..6 { let v = if good { r.n(400_000) as i32 - 200_000 } else { r.n(1u64 << 32) as u32 as i32 }; p.extend(v.to_le_bytes()) } }
            (0x54, p)
        }
        _ => {
            p.extend([r.n(256) as u8, r.n(256) as u8, r.n(256) as u8, 0x40 + r.n(2) as u8]);
            for _ in 0..r.n(30) {
                for _ in 0..2 { let v = if r.n(2) == 0 { near(r) } else { any(r) }; p.extend(v.to_le_bytes()) }
                p.extend([r.n(256) as u8, r.n(256) as u8]);
                p.extend(offset.wrapping_add(r.n(3000) as u32).to_le_bytes());
            }
            (0x61, p)
        }
    }
}

/// `shapes`: print a checksum of the back buffer after every few random
/// drawing commands, to compare two firmware versions with each other.
/// `shapes --toggle-serial`: extreme arguments instead; every command must
/// finish within a second and leave memory outside the picture alone.
pub fn cmd_shapes(o: Opts) {
    let mut h = boot(&o);
    let d = Demo::load(&o.dll);
    let api = h.api();
    d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
    d.sym::<extern "C" fn()>("sdk_hal_init")();
    let k = Sdk::new(&d);
    let h = &mut h;
    let mut r = Rng(o.seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
    let extreme = o.toggle;
    // The first six profiles, then all others
    let all: Vec<_> = PROFILES.iter().copied().chain(super::MODES.iter().map(|m| (m.0, m.1, m.2, m.4)).filter(|m| !PROFILES.iter().any(|p| p.0 == m.0))).collect();
    let (id, w, hgt, bpp) = all[o.seed as usize % if extreme { all.len() } else { 6 }];
    (k.config)(id, extreme as u8);
    let scripts = k.q::<1>(0xE0) == Some([0]);
    if !scripts { (k.config)(id, 0) }  // no memory for them
    let tiles: Vec<u8> = (0..40_000u32).map(|i| (i * 7 + i / 61) as u8).collect();
    (k.upload)(0, tiles.as_ptr(), tiles.len() as u32);
    k.q::<1>(0xE1);
    let end = h.t + (o.ms * FS_PER_MS as f64) as u64;
    let mut worst = vec![0u64; DRAWS.len()];
    let (mut block, mut errs) = (0, vec![]);
    while h.t < end && h.hang.is_none() && errs.len() < 5 {
        if !extreme {
            k.cmd(0x31, &[r.n(256) as u8, r.n(256) as u8]);
            k.cmd(0x15, &[if r.n(3) == 0 { r.n(3) as u8 } else { 0 }]);
            k.cmd(0x22, &[if r.n(3) == 0 { r.n(4) as u8 } else { 0 }]);
            k.cmd(0xA1, &[(r.n(4) == 0) as u8]);
            let clip = r.n(3) == 0;
            if clip { let mut p = vec![]; for _ in 0..2 { p.extend((r.n(w as u64) as i16 - 30).to_le_bytes()) } for _ in 0..2 { p.extend((r.n(w as u64) as i16).to_le_bytes()) } k.cmd(0x20, &p) }
            for _ in 0..3 { let i = r.n(DRAWS.len() as u64) as usize; let (op, p) = random_draw(&mut r, i, w, false); k.cmd(op, &p); if o.verbose { k.q::<1>(0xE1); let b = h.sim.var32("g_fb_back").unwrap() - 0x2000_0000; println!("  {:02x} {:02x?} {:x}", op, p, h.sim.soc.ram[b as usize..(b + w * hgt * bpp / 8) as usize].iter().fold(7u64, |s, x| s.wrapping_mul(31).wrapping_add(*x as u64))) } }
            if clip { k.cmd(0x21, &[]) }
            k.q::<1>(0xE1);
            let b = h.sim.var32("g_fb_back").unwrap() - 0x2000_0000;
            let mut s = 0xcbf2_9ce4_8422_2325u64;
            for x in &h.sim.soc.ram[b as usize..(b + w * hgt * bpp / 8) as usize] { s = (s ^ *x as u64).wrapping_mul(0x100_0000_01b3) }
            println!("{:#x} {} {:016x}", id, block, s);
        } else {
            let i = block % (DRAWS.len() + 6);
            let (op, p) = if i < DRAWS.len() { random_draw(&mut r, i, w, true) } else { random_image(&mut r, 1 + i % 3) };
            // Sometimes off-screen; one that is refused leaves the screen as it is
            if r.n(4) == 0 { let (op, p) = random_image(&mut r, 0); k.cmd(op, &p) }
            // what lies behind the video memory: the VM heap, unused here
            // and in front of it: the other picture, and the lists of the video output
            let var = |h: &Host, n: &str| h.sim.var32(n).unwrap() - 0x2000_0000;
            let (back, front) = (h.sim.var32("g_screen_back"), h.sim.var32("g_fb_front"));
            let sum = |h: &Host| {
                let mut areas = vec![(var(h, "s_blocks"), 600u32)];
                if scripts { areas.push((var(h, "s_heap"), h.sim.var32("s_heap_size").unwrap().min(50_000))) }
                if front != back { areas.push((var(h, "g_fb_front"), 50_000)) }
                let mut s = 0u64;
                for (a, n) in areas { for x in &h.sim.soc.ram[a as usize..(a + n) as usize] { s = s.wrapping_mul(31).wrapping_add(*x as u64) } }
                s
            };
            let before = sum(h);
            if o.verbose { println!("{:02x} {:02x?}", op, p) }
            h.deadline = h.t + (1000 * w as u64 * hgt as u64 / 1_000_000).max(1000) * FS_PER_MS;
            let t = h.t;
            k.cmd(op, &p);
            let ok = k.q::<1>(0xE1) == Some([id]);
            if i < DRAWS.len() { worst[i] = worst[i].max(h.t - t) }
            k.cmd(0x23, &[]);
            k.q::<1>(0xE1);
            h.deadline = u64::MAX;
            if !ok || h.hang.is_some() { errs.push(format!("{:02x?} {:02x?} did not finish: {:?}", op, p, h.hang)) }
            if sum(h) != before { errs.push(format!("{:02x?} {:02x?} wrote outside its memory", op, p)) }
        }
        block += 1;
    }
    if let Some(f) = h.sim.fault() { errs.push(f.clone()) }
    if extreme {
        println!("{}", super::stacks(h));
        let mut v: Vec<(u64, String)> = worst.iter().zip(DRAWS).map(|(t, d)| (*t, format!("{:02x}/{:02x}", d.0, d.1))).collect();
        v.sort();
        v.reverse();
        println!("{} extreme shapes, seed {}: {} commands on profile {:#x}, slowest {}", if errs.is_empty() { "PASS" } else { "FAIL" }, o.seed, block, id,
            v.iter().take(5).map(|(t, n)| format!("{} {:.0} ms", n, *t as f64 / FS_PER_MS as f64)).collect::<Vec<_>>().join(", "));
        for e in &errs { println!("    {}", &e[..e.len().min(400)]) }
        if !errs.is_empty() { std::process::exit(1) }
    }
}
