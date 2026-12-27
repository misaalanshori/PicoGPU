//! Events, video memory, display list limits, and the profiles that collect commands.
//! `picogpu-sim gaps --scenes N`
use super::*;

const NAMES: [&str; 6] = ["events", "named memory", "display list limits", "collecting keeps the order", "collecting draws in VBLANK", "collecting, frames and scripts"];

struct Gpu { k: Sdk, events: extern "C" fn(*mut u8, u8) -> i32, named: extern "C" fn(*const u8, u32) -> u32, errs: Vec<String> }

impl Gpu {
    fn new(d: &Demo) -> Gpu { Gpu { k: Sdk::new(d), events: d.sym("sdk_events"), named: d.sym("vm_named"), errs: vec![] } }
    fn check(&mut self, ok: bool, what: String) { if !ok && self.errs.len() < 12 { self.errs.push(what) } }
    fn status(&self) -> u8 { self.k.q::<1>(0xE0).map_or(0xEE, |r| r[0]) }
    fn used(&self) -> u32 { self.k.q::<4>(0xE3).map_or(u32::MAX, u32::from_le_bytes) }
    fn free(&self) -> u32 { self.k.q::<4>(0xE2).map_or(u32::MAX, u32::from_le_bytes) }
    /// Type and payload of everything in the event buffer
    fn events(&self) -> Vec<(u8, u32)> {
        let mut b = [0u8; 128];
        let n = (self.events)(b.as_mut_ptr(), 16) as usize;
        (0..n.min(16)).map(|i| (b[8 * i], u32::from_le_bytes(b[8 * i + 4..8 * i + 8].try_into().unwrap()))).collect()
    }
    fn alloc(&self, name: &str, n: u32) -> u32 { (self.named)(format!("{}\0", name).as_ptr(), n) }
    fn release(&self, name: &str) { self.k.cmd(0x83, &hash(name).to_le_bytes()) }
    fn upload(&self, at: u32, n: usize, v: u8) { let b = vec![v; n]; (self.k.upload)(at, b.as_ptr(), n as u32) }
    fn rect(&self, x: u32, y: u32, w: u32, h: u32, c: u16) { self.k.cmd(0x30, &p16(&[0x05], &[x as u16, y as u16, w as u16, h as u16, c])) }
}

fn hash(s: &str) -> u32 { s.bytes().fold(0x811c_9dc5u32, |a, b| (a ^ b as u32).wrapping_mul(0x0100_0193)) }
fn p16(head: &[u8], v: &[u16]) -> Vec<u8> { let mut p = head.to_vec(); for x in v { p.extend(x.to_le_bytes()) } p }
fn list(slot: u8, at: u32, max: u32) -> Vec<u8> { let mut p = vec![slot]; p.extend(at.to_le_bytes()); p.extend(max.to_le_bytes()); p }

pub fn cmd_gaps(o: Opts) {
    let which = o.list.first().copied().unwrap_or(0);
    let d = Demo::load(&o.dll);
    let mut g = Gpu::new(&d);
    // In a box: the demo keeps a pointer to the host
    let start = |id: u8, vm: u8| {
        let mut h = Box::new(boot(&o));
        let api = h.api();
        d.sym::<extern "C" fn(*const host::HostApi)>("demo_bind")(&api);
        d.sym::<extern "C" fn()>("sdk_hal_init")();
        d.sym::<extern "C" fn(u8, u8)>("sdk_config")(id, vm);
        h.delay_us(60_000);
        h
    };
    let mut h;
    let info = match which {
        0 => { h = start(1, 0); events(&mut g, &mut h) }
        1 => { h = start(1, 0); memory(&mut g) }
        2 => { h = start(1, 0); limits(&mut g, &mut h) }
        3 => {
            // The same commands on the profile that draws at once and on the one that collects
            let n = (o.ms * 2.0) as u32;
            h = start(0x02, 0);
            let (want, used) = random_commands(&mut g, &mut h, o.seed, n);
            if let Some(f) = h.sim.fault() { g.errs.push(f.clone()) }
            h = start(0x09, 0);
            let (got, used2) = random_commands(&mut g, &mut h, o.seed, n);
            let differ = used.iter().zip(&used2).position(|(a, b)| a != b);
            g.check(differ.is_none() && used.len() == used2.len(), format!("answer {:?} of {} to GET_VRAM_USED and VRAM_ALLOC_NAMED: {:?} and {:?}", differ, used.len(), differ.map(|i| used[i]), differ.map(|i| used2[i])));
            let bad: Vec<usize> = (0..want.len()).filter(|i| want[*i] != got[*i]).collect();
            g.check(bad.is_empty(), format!("{} pixels differ, the first at {},{}", bad.len(), bad.first().unwrap_or(&0) % 640, bad.first().unwrap_or(&0) / 640));
            let blank = want.iter().all(|v| *v == want[0]);
            g.check(!blank, "the picture is empty".into());
            format!("{} commands", n)
        }
        4 => { h = start(0x09, 0); in_vblank(&mut g, &mut h) }
        _ => { h = start(0x09, 1); frames(&mut g, &mut h, &d, &o) }
    };
    if let Some(f) = h.sim.fault() { g.errs.insert(0, f.clone()) }
    if let Some(f) = &h.hang { g.errs.push(format!("host gave up: {}", f)) }
    if h.sim.reboots != 0 { g.errs.push(format!("{} reboots", h.sim.reboots)) }
    if h.sim.soc.hstx.underruns != 0 { g.errs.push(format!("{} HSTX underruns", h.sim.soc.hstx.underruns)) }
    println!("{} gaps {}: {}", if g.errs.is_empty() { "PASS" } else { "FAIL" }, NAMES[which.min(5)], info);
    for e in &g.errs { println!("    {}", e) }
    if !g.errs.is_empty() { std::process::exit(1) }
}

fn events(g: &mut Gpu, h: &mut Host) -> String {
    g.events();
    // VRAM: once when less than 20% is free, and again only after there was more
    let size = g.free();
    let name = |i: u32| format!("part{}", i);
    let part = size / 10;
    for i in 0..8 { g.alloc(&name(i), part); }
    let e = g.events();
    g.check(e.is_empty(), format!("80% used: {:x?}", e));
    g.alloc("more", part / 2);
    let (e, free) = (g.events(), g.free());
    g.check(e == [(3, free)], format!("85% used, {} bytes free: {:x?}", free, e));
    g.alloc("still more", part / 2);
    let e = g.events();
    g.check(e.is_empty(), format!("90% used: {:x?}", e));
    g.release("still more"); g.release("more"); g.release(&name(7));
    g.upload(size - 100, 100, 1);
    let e = g.events();
    g.check(e == [(3, 0)], format!("full again: {:x?}", e));

    // Errors name the command
    g.k.cmd(0xFE, &[]);
    g.k.cmd(0x21, &[]);
    g.k.cmd(0x30, &[0x77, 0, 0]);
    let e = g.events();
    g.check(e == [(4, 0xFE01), (4, 0x210A), (4, 0x77_3001)], format!("three mistakes: {:x?}", e));
    // The same one again and again is one event, until it has been read
    for _ in 0..30 { g.k.cmd(0x21, &[]) }
    g.k.cmd(0x12, &[]); g.k.cmd(0x13, &[]);
    h.delay_us(20_000);
    let e = g.events();
    g.check(e.len() == 2 && e[0] == (4, 0x210A) && e[1].0 == 1, format!("30 times the same mistake, and a frame: {:x?}", e));
    g.k.cmd(0x21, &[]);
    let e = g.events();
    g.check(e == [(4, 0x210A)], format!("and later: {:x?}", e));
    // A host that rarely asks: frames make room, and what got lost is counted
    for i in 0..40 {
        g.k.cmd(0x12, &[]); g.k.cmd(0x13, &[]);
        if i == 30 { g.k.cmd(0xFD, &[]) }
    }
    g.k.cmd(0xFC, &[]);
    g.status();
    let e = g.events();
    let count = |t: u8| e.iter().filter(|e| e.0 == t).count() as u32;
    let lost = e.iter().find(|e| e.0 == 0xFF).map_or(0, |e| e.1);
    g.check(e.len() == 16 && count(0xFF) == 1 && e.contains(&(4, 0xFD01)) && e.contains(&(4, 0xFC01)) && count(1) + 2 + lost == 42,
        format!("40 frames and two mistakes: {} frames, {} lost, {:x?}", count(1), lost, e));
    // "No such name" is an answer, not a mistake; what works is not reported
    let mut r = [0u8; 4];
    (g.k.query)(0x82, hash("nobody").to_le_bytes().as_ptr(), 4, r.as_mut_ptr(), 4);
    g.rect(0, 0, 10, 10, 3);
    let e = g.events();
    g.check(e.is_empty(), format!("nothing wrong: {:x?}", e));
    // Inside of a display list
    (g.k.config)(1, 0);
    h.delay_us(60_000);
    g.events();
    g.k.cmd(0x84, &list(0, 0, 64));
    g.rect(0, 0, 10, 10, 3);
    g.k.cmd(0x51, &[0; 3]);
    g.k.cmd(0x85, &[]);
    let e = g.events();
    g.check(e.is_empty(), format!("while recording: {:x?}", e));
    g.k.cmd(0x86, &[0]);
    let st = g.status();
    let e = g.events();
    g.check(e == [(4, 0x5103)] && st == 0, format!("replaying: {:x?}, status {}", e, st));
    // A packet with a flipped bit
    let mut once = true;
    h.glitch = Some(Box::new(move |n| { let hit = once && n > 20; if hit { once = false } hit }));
    g.rect(0, 0, 10, 10, 3);
    h.glitch = None;
    let e = g.events();
    g.check(e.len() == 1 && e[0].0 == 4 && matches!(e[0].1, 2 | 3), format!("damaged packet: {:x?}", e));
    "each reported once".into()
}

fn memory(g: &mut Gpu) -> String {
    let size = g.free();
    // Freed memory comes back, however often
    for i in 0..50 {
        let n = format!("asset{}", i);
        let at = g.alloc(&n, 100 * 1024);
        g.check(at == 0 && g.used() == 100 * 1024, format!("round {}: at {:#x}, {} used", i, at, g.used()));
        g.release(&n);
        g.check(g.used() == 0 && g.free() == size, format!("round {}: {} used after freeing", i, g.used()));
    }
    // Gaps: the first one that is large enough
    let (a, b, c, d) = (g.alloc("a", 1000), g.alloc("b", 500), g.alloc("c", 300), g.alloc("d", 700));
    g.check((a, b, c, d) == (0, 1000, 1500, 1800), format!("in a row: {} {} {} {}", a, b, c, d));
    g.release("b");
    g.check(g.used() == 2500, format!("a gap in the middle: {} used", g.used()));
    let (e, f) = (g.alloc("e", 501), g.alloc("f", 400));
    g.check((e, f) == (2500, 1000), format!("too large for the gap: {}, fits: {}", e, f));
    g.release("a"); g.release("f");
    let i = g.alloc("i", 1500);
    g.check(i == 0, format!("two gaps next to each other are one: {}", i));
    g.check(g.alloc("i", 5) == 0, "the same name again gives the same place".into());
    // Data that the host has placed by itself stays untouched
    let own = g.used();
    g.upload(own, 200, 9);
    g.upload(1500, 300, 9); // into c: that is no data of its own
    let j = g.alloc("j", 50);
    g.check(j == own + 200, format!("behind the host's data: {} instead of {}", j, own + 200));
    g.release("c"); g.release("j");
    g.check(g.used() == own + 200, format!("the host's data counts: {}", g.used()));
    let k = g.alloc("k", 300);
    g.check(k == own + 200, format!("not in front of the host's data: {}", k));
    // Sizes that overflow when added
    for n in [u32::MAX, u32::MAX - own, 0x8000_0000, size] {
        let at = g.alloc("huge", n);
        let st = g.status();
        g.check(at == u32::MAX && st == 4, format!("{:#x} bytes: at {:#x}, status {}", n, at, st));
    }
    let rest = g.free();
    let at = g.alloc("rest", rest);
    g.check(at == size - rest && g.free() == 0, format!("exactly the rest: at {}, {} free", at, g.free()));
    "gaps are found, the host's data is safe".into()
}

fn limits(g: &mut Gpu, h: &mut Host) -> String {
    let size = g.free();
    let base = h.sim.var32("g_vram").unwrap();
    for (at, max, ok) in [(0, u32::MAX - 9, false), (0, u32::MAX, false), (16, 0xFFFF_FFE6, false), (u32::MAX, 16, false), (size, 0, false), (size - 9, 0, false),
                          (0, size - 9, false), (0, size - 10, true), (size - 10, 0, true), (size - 74, 64, true), (size - 73, 64, false)] {
        g.k.cmd(0x84, &list(0, at, max));
        let st = g.status();
        g.check((st == 0) == ok, format!("{:#x} bytes at {:#x}: status {}", max, at, st));
        if st == 0 { g.k.cmd(0x85, &[]) }
    }
    // Fill one at the very end of VRAM, and look behind it
    let behind = |h: &Host| (0..256).map(|i| h.sim.soc.ram_peek32(base + size + 4 * i)).collect::<Vec<_>>();
    let before = behind(h);
    g.k.cmd(0x84, &list(1, size - 74, 64));
    for _ in 0..20 { g.rect(0, 0, 20, 20, 0x1c) }
    let full = g.status();
    g.k.cmd(0x85, &[]);
    g.k.cmd(0x86, &[1]);
    let ran = g.status();
    g.check(full == 7 && ran == 0, format!("a full list: status {}, replay {}", full, ran));
    h.delay_us(1000);
    g.check(behind(h) == before, "written behind VRAM".into());
    // A header that claims more than there is
    g.upload(size - 74 + 6, 2, 0xFF);
    g.k.cmd(0x86, &[1]);
    let st = g.status();
    g.check(st == 3, format!("damaged header: status {}", st));
    "nothing outside of VRAM".into()
}

/// Everything that draws, with settings, uploads, lists and frames in between. Returns the
/// picture, and what the GPU said about VRAM on the way.
fn random_commands(g: &mut Gpu, h: &mut Host, seed: u64, n: u32) -> (Vec<u8>, Vec<u32>) {
    let mut r = Rng(seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
    let k = &g.k;
    let mut said = vec![];
    let (mut names, mut top) = (0, 30_000u32);
    let (mut clips, mut recording, mut listed) = (0, 0, false);
    k.cmd(0x31, &[0x25, 0]);
    let sprites: Vec<u8> = (0..16384).map(|_| r.n(256) as u8).collect();
    (k.upload)(0, sprites.as_ptr(), sprites.len() as u32);
    for _ in 0..n {
        let (x, y) = (r.n(700) as u16, r.n(520) as u16);
        let (w, hh, c) = (1 + r.n(120) as u16, 1 + r.n(90) as u16, r.n(256) as u16);
        let at = 64 * r.n(100) as u32;
        let sprite = |f: u8, w: u16, hh: u16| { let mut p = p16(&[], &[x, y, w, hh]); p.extend(at.to_le_bytes()); p.push(f); p.extend(c.to_le_bytes()); p };
        match r.n(30) {
            0..=5 => k.cmd(0x30, &p16(&[0x05], &[x, y, w, hh, c])),
            6 => k.cmd(0x30, &p16(&[0x09], &[x, y, w / 2, c])),
            7 => { let mut p = p16(&[0x02], &[x, y, x.wrapping_sub(w), y + hh]); p.push(1 + (c & 3) as u8); p.extend(c.to_le_bytes()); k.cmd(0x30, &p) }
            8 => { let mut p = p16(&[], &[x, y]); p.push(0); p.extend(c.to_le_bytes()); p.push(1 + (w & 1) as u8); p.extend(b"order\0"); k.cmd(0x60, &p) }
            9 | 10 => { let (a, b) = (1 + r.n(60) as u16, 1 + r.n(60) as u16); k.cmd(0x51, &sprite(r.n(32) as u8, a, b)) }
            // New pixels for sprites that may be waiting to be drawn
            11 | 12 => { let len = 64 * (1 + r.n(40)) as usize; let b: Vec<u8> = (0..len).map(|_| r.n(256) as u8).collect(); (k.upload)(at, b.as_ptr(), len as u32) }
            13 if clips < 8 && recording == 0 => { k.cmd(0x20, &p16(&[], &[x / 2, y / 2, 200 + w, 200 + hh])); clips += 1 }
            14 | 15 if clips > 0 && recording == 0 => { k.cmd(0x21, &[]); clips -= 1 }
            16 if recording == 0 => k.cmd(0x22, &[r.n(4) as u8]),
            17 if recording == 0 => k.cmd(0x15, &[r.n(3) as u8]),
            18 if recording == 0 => { k.cmd(0xA0, &c.to_le_bytes()); k.cmd(0xA1, &[r.n(2) as u8]) }
            19 => { let mut p = p16(&[], &[x / 2, y / 2, w, hh, r.n(500) as u16, r.n(400) as u16]); p.push(0); k.cmd(0x32, &p) }
            20 => { let mut p = p16(&[], &[x / 2, y / 2, 1 + r.n(50) as u16, 1 + r.n(50) as u16]); p.extend(at.to_le_bytes()); k.cmd(0x53, &p) }
            21 => { let mut p = p16(&[], &[x, y]); p.extend([w as u8, hh as u8, 0]); p.extend((0..w as u32 * hh as u32).map(|i| (i * 7 + c as u32) as u8)); if p.len() <= 4096 { k.cmd(0x50, &p) } }
            22 => { let mut p = p16(&[], &[x, y, w, hh, c]); p.push(r.n(256) as u8); k.cmd(0x36, &p) }
            23 if recording == 0 => { k.cmd(0x84, &list(0, 20_000, 2000)); recording = 1 + r.n(6) }
            24 if listed && recording == 0 => k.cmd(0x86, &[0]),
            25 if r.n(4) == 0 => { let mut p = p16(&[], &[(r.n(41) as i16 - 20) as u16, (r.n(41) as i16 - 20) as u16]); p.push(r.n(2) as u8); p.extend(c.to_le_bytes()); k.cmd(0x35, &p) }
            26 if recording == 0 => k.cmd(0x12, &[]),
            27 if recording == 0 => k.cmd([0x13, 0x13, 0x13, 0x70, 0x71][r.n(5) as usize], &[]),
            // Off-screen, with a list, and back
            28 if recording == 0 && clips == 0 => {
                let mut p = 4096u32.to_le_bytes().to_vec(); p.extend(p16(&[], &[64, 64])); p.push(0);
                k.cmd(0x23, &p);
                k.cmd(0x30, &p16(&[0x05], &[x % 60, y % 60, w, hh, c]));
                k.cmd(0x23, &[]);
            }
            // Placed where the GPU says that there is room, as the demos do
            29 if recording == 0 => {
                let at = if top < 100_000 { g.used() } else { 30_000 };
                top = at + 700;
                let b = [c as u8; 600];
                match r.n(3) {
                    0 => (k.upload)(at, b.as_ptr(), 600),
                    1 => { let mut p = p16(&[], &[x / 2, y / 2, 30, 20]); p.extend(at.to_le_bytes()); k.cmd(0x53, &p) }
                    _ => { names += 1; said.push(g.alloc(&format!("n{}", names % 40), 300)); if names > 20 { g.release(&format!("n{}", (names - 20) % 40)) } }
                }
                said.push(at);
                said.push(g.used());
            }
            _ => {}
        }
        // Time for a VBLANK, now and then, also while recording
        if r.n(12) == 0 { h.delay_us(r.n(6000)) }
        if recording > 0 { recording -= 1; if recording == 0 { k.cmd(0x85, &[]); listed = true } }
        if h.hang.is_some() || h.sim.fault().is_some() { break }
    }
    if recording > 0 { k.cmd(0x85, &[]) }
    k.cmd(0x13, &[]);
    h.delay_us(60_000);
    let fb = h.sim.var32("g_fb_front").unwrap() as usize - 0x2000_0000;
    (h.sim.soc.ram[fb..fb + 640 * 480].to_vec(), said)
}

/// What the monitor shows, and what the framebuffer holds, at every moment
fn in_vblank(g: &mut Gpu, h: &mut Host) -> String {
    let fb = h.sim.var32("g_fb_front").unwrap() as usize - 0x2000_0000;
    let at = |h: &Host, x: usize, y: usize| h.sim.soc.ram[fb + y * 640 + x];
    g.k.cmd(0x31, &[0, 0]);
    h.delay_us(40_000);
    // Without BEGIN_FRAME: at the next VBLANK, whenever that is
    let mut waited = vec![];
    for i in 1..12u16 {
        h.delay_us(1700 * i as u64);
        g.rect(300, 300, 8, 8, i);
        let t = h.t;
        while at(h, 303, 303) != i as u8 && h.t < t + 40 * FS_PER_MS { h.delay_us(50) }
        waited.push((h.t - t) as f64 / FS_PER_MS as f64);
    }
    let longest = waited.iter().cloned().fold(0.0, f64::max);
    g.check(longest < 17.5 && waited.iter().any(|w| *w > 4.0), format!("a shape appears after {:.1?} ms", waited));
    // In a frame: nothing until END_FRAME, then all of it
    g.k.cmd(0x12, &[]);
    for i in 0..20 { g.rect(20 * i, 100, 16, 16, 0xe0) }
    h.delay_us(60_000);
    let early = (0..20).filter(|i| at(h, 20 * i + 3, 103) == 0xe0).count();
    g.check(early == 0, format!("{} of 20 shapes drawn before END_FRAME", early));
    let st = g.status();
    g.k.cmd(0x13, &[]);
    let t = h.t;
    while at(h, 383, 103) != 0xe0 && h.t < t + 40 * FS_PER_MS { h.delay_us(20) }
    let late = (h.t - t) as f64 / FS_PER_MS as f64;
    g.check(late < 17.5 && st == 0, format!("drawn {:.1} ms after END_FRAME, status {}", late, st));
    // A box that moves: erased and drawn again in every frame, slowly, with a pause in
    // between. Every picture on the monitor must show exactly one whole box.
    let (mut shown, mut broken) = (0, 0);
    let mut old = 40u32;
    g.k.cmd(0x31, &[0, 0]);
    for i in 0..40u32 {
        let x = 40 + (i * 37) % 500;
        g.k.cmd(0x12, &[]);
        g.rect(old, 200, 40, 40, 0);
        h.delay_us(3000);
        g.rect(x, 200, 40, 40, 0xff);
        g.k.cmd(0x13, &[]);
        old = x;
        if i < 2 { continue }
        h.sim.soc.hstx.mon.image = None;
        h.sim.soc.hstx.mon.capture_req = true;
        let t = h.t;
        while h.sim.soc.hstx.mon.image.is_none() && h.t < t + 60 * FS_PER_MS { h.delay_us(500) }
        let Some(im) = h.sim.soc.hstx.mon.image.take() else { continue };
        let white = (200..240).map(|y| (0..640).filter(|x| im.px[y * 640 + x] == 0xff_ffff).count()).collect::<Vec<_>>();
        shown += 1;
        if white.iter().any(|n| *n != 40) { broken += 1 }
    }
    g.check(shown > 30 && broken == 0, format!("{} of {} pictures without one whole box", broken, shown));
    // As fast as the display
    let t = h.t;
    for i in 0..30u16 { g.k.cmd(0x12, &[]); g.k.cmd(0x31, &[i as u8, 0]); g.rect(10, 10, 50, 50, i); g.k.cmd(0x13, &[]) }
    g.status(); // answered after all of them
    let ms = (h.t - t) as f64 / FS_PER_MS as f64 / 30.0;
    g.check(ms > 14.0 && ms < 17.5, format!("{:.1} ms per frame", ms));
    // More than the queue holds: drawn all the same
    g.k.cmd(0x12, &[]);
    g.k.cmd(0x31, &[0, 0]);
    for i in 0..3000u32 { g.rect(i % 80 * 8, i / 80 * 8, 7, 7, 0x1c) }
    g.k.cmd(0x13, &[]);
    h.delay_us(40_000);
    let there = (0..3000).filter(|i| at(h, i % 80 * 8 + 3, i / 80 * 8 + 3) == 0x1c).count();
    let e = g.events();
    g.check(there == 3000 && !e.iter().any(|e| e.0 == 4), format!("{} of 3000 shapes, {:x?}", there, e));
    // Shapes that wait when a recording begins are drawn, and not recorded
    g.k.cmd(0x31, &[0, 0]);
    g.k.cmd(0x12, &[]);
    g.rect(500, 400, 20, 20, 0x55);
    g.k.cmd(0x13, &[]);
    g.k.cmd(0x84, &list(3, 0, 500));
    h.delay_us(20_000);
    g.rect(540, 400, 20, 20, 0x66);
    h.delay_us(20_000);
    g.k.cmd(0x85, &[]);
    let (a, b) = (at(h, 505, 405), at(h, 545, 405));
    g.check(a == 0x55 && b == 0, format!("while recording: {:#x} waited, {:#x} was recorded", a, b));
    g.k.cmd(0x31, &[0, 0]);
    g.k.cmd(0x86, &[3]);
    h.delay_us(40_000);
    let (a, b) = (at(h, 505, 405), at(h, 545, 405));
    g.check(a == 0 && b == 0x66, format!("the list draws {:#x} and {:#x}", a, b));
    // A change of the profile, a reset and other profiles forget the queue
    g.k.cmd(0x12, &[]);
    g.rect(0, 0, 640, 480, 0xff);
    (g.k.config)(0x02, 0);
    h.delay_us(60_000);
    let fb2 = h.sim.var32("g_fb_front").unwrap() as usize - 0x2000_0000;
    g.check(h.sim.soc.ram[fb2..fb2 + 640 * 480].iter().all(|v| *v == 0), "the new profile shows shapes of the old one".into());
    g.rect(5, 5, 4, 4, 0x77);
    g.status();
    g.check(h.sim.soc.ram[fb2 + 6 * 640 + 6] == 0x77, "0x02 does not draw at once".into());
    format!("after at most {:.1} ms, {} pictures whole, {:.1} ms per frame", longest, shown, ms)
}

/// END_FRAME: scripts come after the host's drawing, and so do the event and the numbers
fn frames(g: &mut Gpu, h: &mut Host, d: &Demo, o: &Opts) -> String {
    let fb = h.sim.var32("g_fb_front").unwrap() as usize - 0x2000_0000;
    let load = d.sym::<extern "C" fn(*const u8, u32) -> i32>("vm_load");
    let schedule = d.sym::<extern "C" fn(*const u8, u8)>("vm_schedule");
    let amx = std::fs::read(&o.amx).expect("vmtest.amx");
    g.k.cmd(0x16, &[1]);
    for mode in 0..3u8 {
        g.k.cmd(0x17, &[mode]);
        g.check(load(amx.as_ptr(), amx.len() as u32) != 0, "the script does not load".into());
        // overlay(): a red square on top of whatever the host has drawn
        schedule(b"overlay\0".as_ptr(), 2);
        let st = g.status();
        g.check(st == 0, format!("mode {}: schedule status {}", mode, st));
        g.events();
        for i in 0..5u8 {
            g.k.cmd(0x12, &[]);
            g.k.cmd(0x31, &[0x40 + i, 0]);
            g.k.cmd(0x13, &[]);
            let e = g.events();
            g.check(!e.iter().any(|e| e.0 == 1), format!("mode {}: complete before it was drawn", mode));
            h.delay_us(25_000);
            let e = g.events();
            g.check(e.iter().filter(|e| e.0 == 1).count() == 1, format!("mode {}: events {:x?}", mode, e));
            let (host, script) = (h.sim.soc.ram[fb + 300 * 640 + 300], h.sim.soc.ram[fb + 15 * 640 + 15]);
            g.check(host == 0x40 + i && script == 0xe0, format!("mode {}: the host's pixel is {:#x}, the script's {:#x}", mode, host, script));
        }
        // SwapBuffers() in a script does not finish the host's frame
        g.k.cmd(0x94, b"\0");
        g.k.cmd(0x12, &[]);
        g.rect(300, 300, 8, 8, 0x77);
        let mut p = b"show\0".to_vec();
        p.extend(0x11i32.to_le_bytes());
        g.k.cmd(0x91, &p);
        h.delay_us(40_000);
        let early = h.sim.soc.ram[fb + 303 * 640 + 303];
        g.k.cmd(0x13, &[]);
        h.delay_us(25_000);
        let late = h.sim.soc.ram[fb + 303 * 640 + 303];
        g.check(early == 0x11 && late == 0x77, format!("mode {}: a script in the middle of a frame: {:#x}, then {:#x}", mode, early, late));
        g.k.cmd(0x92, &[]);
    }
    let s = g.k.q::<8>(0xE8).unwrap_or_default();
    let (ms, frames) = (u16::from_le_bytes([s[0], s[1]]), u32::from_le_bytes([s[4], s[5], s[6], s[7]]));
    g.check(ms < 5 && frames == 18, format!("statistics: {} ms, {} frames", ms, frames));
    "scripts draw on top, 18 frames counted".into()
}
