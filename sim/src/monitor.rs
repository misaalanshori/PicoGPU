//! Virtual DVI sink. Measures every line and frame from decoded TMDS control
//! symbols and declares a frame valid only when all timing is exact, the TMDS
//! clock never paused, and the pins are driven correctly. Real monitors are
//! more forgiving; if this one stays locked, timing is not the problem.
//!
//! Sync signals that differ from the standard without disturbing the picture
//! (`deviation`) do not cost the lock: firmware 25818a1 changed VSYNC 16 pixels
//! early, and a real monitor showed it steadily. The tests reject them anyway.

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Mode {
    pub name: &'static str,
    pub w: u32,
    pub h: u32,
    pub htot: u32,
    pub hsw: u32,
    pub hoff: u32, // hsync leading edge -> first active pixel
    pub vtot: u32,
    pub vsw: u32,
    pub voff: u32, // vsync leading line -> first active line
    pub positive: (bool, bool), // hsync, vsync
    pub khz: u32,
}

/// Data island symbols. On lane 0, bits 0 and 1 of the value are HSYNC and VSYNC.
const TERC4: [u32; 16] = [0x29c, 0x263, 0x2e4, 0x2e2, 0x171, 0x11e, 0x18e, 0x13c, 0x2cc, 0x139, 0x19c, 0x2c6, 0x28e, 0x271, 0x163, 0x2c3];

pub const M480: Mode = Mode { name: "640x480p60", w: 640, h: 480, htot: 800, hsw: 96, hoff: 144, vtot: 525, vsw: 2, voff: 35, positive: (false, false), khz: 25_175 };
pub const M720: Mode = Mode { name: "1280x720p60", w: 1280, h: 720, htot: 1650, hsw: 40, hoff: 260, vtot: 750, vsw: 5, voff: 25, positive: (true, true), khz: 74_250 };
/// Reduced blanking: 160 pixels around every line.
const fn reduced(name: &'static str, w: u32, h: u32, vsw: u32, voff: u32, khz: u32) -> Mode {
    Mode { name, w, h, htot: w + 160, hsw: 32, hoff: 112, vtot: h + voff + 3, vsw, voff, positive: (true, false), khz }
}
/// CTA-861 for 1080p30, VESA DMT for those up to 1024x768, VESA CVT for the others.
pub const MODES: [Mode; 10] = [
    M480,
    M720,
    Mode { name: "1920x1080p30", w: 1920, h: 1080, htot: 2200, hsw: 44, hoff: 192, vtot: 1125, vsw: 5, voff: 41, positive: (true, true), khz: 74_250 },
    Mode { name: "800x600p60", w: 800, h: 600, htot: 1056, hsw: 128, hoff: 216, vtot: 628, vsw: 4, voff: 27, positive: (true, true), khz: 40_000 },
    Mode { name: "848x480p60", w: 848, h: 480, htot: 1088, hsw: 112, hoff: 224, vtot: 517, vsw: 8, voff: 31, positive: (true, true), khz: 33_750 },
    // The standard has a back porch of 160 pixels and 65 MHz. With 156 at 64.8 MHz lines and
    // frames take as long as they should.
    Mode { name: "1024x768p60", w: 1024, h: 768, htot: 1340, hsw: 136, hoff: 292, vtot: 806, vsw: 6, voff: 35, positive: (false, false), khz: 65_000 },
    reduced("1920x1080p60", 1920, 1080, 5, 28, 138_500),
    reduced("1600x900p60", 1600, 900, 5, 23, 97_750),
    reduced("1680x1050p60", 1680, 1050, 6, 27, 119_000),
    reduced("2560x1440p30", 2560, 1440, 5, 18, 119_250),
];

/// What an HDMI sink reads from the blanking: preambles, guard bands, packets.
#[derive(Default)]
pub struct Packets {
    /// Consecutive pixels of a preamble: 1 = data island, 2 = video.
    preamble: (u8, u32),
    /// Position in a data island, guard bands included.
    at: Option<u32>,
    sym: [[u8; 3]; 32],
    video_guard: u32,
    pub errors: Vec<String>,
    /// By packet type.
    pub count: std::collections::BTreeMap<u8, u64>,
    pub audio: Vec<[i16; 2]>,
    /// (N, CTS) of the audio clock.
    pub acr: Option<(u32, u32)>,
    /// Position in the block of 192 samples, once known.
    block: Option<u32>,
}

impl Packets {
    fn error(&mut self, e: String) { if self.errors.len() < 20 { self.errors.push(e) } }

    /// n pixels of the symbols in w, outside of active video.
    fn raw(&mut self, n: u32, w: u32) {
        let (l0, l1, l2) = (w & 0x3ff, w >> 10 & 0x3ff, w >> 20 & 0x3ff);
        if let Some(at) = self.at {
            if n != 1 { self.error("data island cut short".into()); self.at = None; return }
            let v = |s: u32| TERC4.iter().position(|x| *x == s).map(|x| x as u8);
            if at < 2 || at >= 34 {
                if l1 != 0x133 || l2 != 0x133 || v(l0).map_or(true, |x| x & 12 != 12) { self.error(format!("guard band wrong at pixel {} of a data island", at)) }
            } else {
                match (v(l0), v(l1), v(l2)) {
                    (Some(a), Some(b), Some(c)) => self.sym[at as usize - 2] = [a, b, c],
                    _ => self.error("data island holds a symbol that is not TERC4".into()),
                }
            }
            self.at = if at == 35 { self.decode(); None } else { Some(at + 1) };
            return;
        }
        if l0 == 0x2cc && l1 == 0x133 && l2 == 0x2cc {
            if self.preamble.0 == 2 && self.preamble.1 < 8 || self.preamble.0 != 2 && self.video_guard == 0 { self.error("video guard band without its preamble".into()) }
            self.video_guard += n;
            self.preamble = (0, 0);
            return;
        }
        self.video_guard = 0;
        if self.preamble.0 == 1 && l1 == 0x133 {
            if self.preamble.1 < 8 { self.error(format!("data island after a preamble of {} pixels", self.preamble.1)) }
            self.preamble = (0, 0);
            self.at = Some(0);
            return self.raw(n, w);
        }
        let kind = match (l1, l2) { (0x0ab, 0x0ab) => 1, (0x0ab, 0x354) => 2, (0x354, 0x354) => 0, _ => { self.error(format!("control codes {:03x} and {:03x} on lanes 1 and 2", l1, l2)); 0 } };
        self.preamble = if kind == self.preamble.0 { (kind, self.preamble.1 + n) } else { (kind, n) };
    }

    fn video(&mut self) {
        if self.video_guard != 2 { self.error(format!("active video after {} pixels of guard band", self.video_guard)) }
        self.video_guard = 0;
        self.preamble = (0, 0);
    }

    fn decode(&mut self) {
        let mut head = 0u32;
        let mut sub = [0u64; 4];
        for (i, s) in self.sym.iter().enumerate() {
            head |= (s[0] as u32 >> 2 & 1) << i;
            if (s[0] >> 3 & 1 == 0) != (i == 0) { self.error("start bit of a packet wrong".into()); break }
            for (k, b) in sub.iter_mut().enumerate() { *b |= ((s[1] >> k & 1) as u64) << (2 * i) | ((s[2] >> k & 1) as u64) << (2 * i + 1) }
        }
        // BCH code, x^8 + x^7 + x^6 + 1, least significant bit first
        let ecc = |v: u64, bits: u32| (0..bits).fold(0u8, |c, i| c >> 1 ^ if (c ^ (v >> i) as u8) & 1 != 0 { 0x83 } else { 0 });
        if ecc(head as u64, 24) != (head >> 24) as u8 || sub.iter().any(|s| ecc(*s, 56) != (s >> 56) as u8) { return self.error("checksum of a packet wrong".into()) }
        let h = head.to_le_bytes();
        *self.count.entry(h[0]).or_default() += 1;
        let b: Vec<[u8; 8]> = sub.iter().map(|s| s.to_le_bytes()).collect();
        match h[0] {
            0x01 => {
                self.acr = Some(((b[0][4] as u32 & 15) << 16 | (b[0][5] as u32) << 8 | b[0][6] as u32, (b[0][1] as u32 & 15) << 16 | (b[0][2] as u32) << 8 | b[0][3] as u32));
                if b.iter().any(|x| *x != b[0]) { self.error("copies in the audio clock packet differ".into()) }
            }
            0x02 => for s in 0..4 {
                if h[1] >> s & 1 == 0 { continue }
                let x = b[s];
                for (k, o) in [(0, 0), (3, 4)] {
                    let ones = (0..3).map(|i| x[k + i].count_ones()).sum::<u32>() + (x[6] >> o & 15).count_ones();
                    if ones & 1 != 0 { self.error("parity of an audio sample wrong".into()) }
                }
                let start = h[2] >> (4 + s) & 1 != 0;
                if let Some(p) = self.block { if start != (p == 0) { self.error("start of an audio block misplaced".into()) } }
                if start { self.block = Some(0) }
                self.block = self.block.map(|p| (p + 1) % 192);
                self.audio.push([i16::from_le_bytes([x[1], x[2]]), i16::from_le_bytes([x[4], x[5]])]);
            }
            0x82..=0x84 => {
                let len = h[2] as usize & 31;
                let sum = (0..=len).fold(h[0].wrapping_add(h[1]).wrapping_add(h[2]), |s, i| s.wrapping_add(b[i / 7][i % 7]));
                if sum != 0 { self.error(format!("checksum of InfoFrame {:02x} wrong", h[0])) }
            }
            _ => {}
        }
    }
}

#[derive(Clone, Debug)]
pub struct Event {
    pub t: u64,
    pub what: String,
}

#[derive(Default, Clone)]
pub struct Image {
    pub w: u32,
    pub h: u32,
    pub px: Vec<u32>,
    pub t: u64,
    pub valid: bool,
}

pub struct Monitor {
    pub pix_fs: u64,
    pub lanes_ok: bool,
    pub pads_ok: bool,
    /// Accept HDMI framing (preambles, guard bands, data islands), not only DVI.
    pub hdmi: bool,
    pub packets: Packets,
    connected: bool,
    pos: u64,
    hs: bool,
    vs: bool,
    hs_idle: Option<bool>,
    vs_idle: bool,
    // current line
    line_start: Option<u64>,
    hs_end: u64,
    act_start: u64,
    act_n: u32,
    // current frame
    in_frame: bool,
    lines: u32,
    vs_lines: u32,
    act_lines: u32,
    first_act: u32,
    vs_prev: bool,
    problem: Option<String>,
    pub mode: Option<Mode>,
    pub ok: u64,
    pub bad: u64,
    pub run_ok: u64,
    pub locked: bool,
    pub events: Vec<Event>,
    pub last_frame: u64,
    pub first_ok: u64,
    /// Longest stretch without a valid frame while locked was expected.
    pub capture_req: bool,
    pub capturing: bool,
    cur: Image,
    pub image: Option<Image>,
    pub polarity_ok: bool,
    pub garbage_syms: u64,
    /// Last way in which the sync signals differed from the standard.
    pub deviation: Option<String>,
    /// HSTX registers produce valid TMDS.
    pub csr_ok: bool,
    /// Frame start times, for refresh-rate checks.
    pub frame_times: Vec<u64>,
    /// Compare each picture with the two before it?
    pub watch: bool,
    /// Pictures that differed from the one before, and those that were like the
    /// one before that again: a scene drawn into only one of two buffers.
    pub changed: u64,
    pub flicker: u64,
    blocks: [Vec<u32>; 3],
}

const GRID: (u32, u32) = (32, 24);

impl Monitor {
    pub fn new() -> Monitor {
        Monitor {
            pix_fs: 0, lanes_ok: false, pads_ok: false, hdmi: false, packets: Packets::default(), connected: false, pos: 0, hs: false, vs: false, hs_idle: None,
            vs_idle: false, line_start: None, hs_end: 0, act_start: 0, act_n: 0, in_frame: false, lines: 0, vs_lines: 0,
            act_lines: 0, first_act: 0, vs_prev: false, problem: None, mode: None, ok: 0, bad: 0, run_ok: 0, locked: false,
            events: vec![], last_frame: 0, first_ok: 0, capture_req: false, capturing: false, cur: Image::default(), image: None,
            polarity_ok: true, garbage_syms: 0, deviation: None, csr_ok: true, frame_times: vec![],
            watch: false, changed: 0, flicker: 0, blocks: Default::default(),
        }
    }

    fn log(&mut self, t: u64, what: String) {
        if self.events.len() < 5000 { self.events.push(Event { t, what }) }
    }

    fn lose(&mut self, t: u64, why: &str) {
        if self.locked {
            self.locked = false;
            self.log(t, format!("SIGNAL LOST: {}", why));
        }
        self.run_ok = 0;
    }

    fn deviate(&mut self, t: u64, what: String) {
        if self.deviation.as_ref() != Some(&what) { self.log(t, format!("sync deviates from CTA-861: {}", what)); self.deviation = Some(what) }
    }

    fn fail(&mut self, why: String) {
        if self.problem.is_none() { self.problem = Some(why) }
    }

    fn resync(&mut self) {
        self.hs_idle = None;
        self.line_start = None;
        self.in_frame = false;
        self.act_n = 0;
        self.problem = None;
        self.capturing = false;
        self.mode = None;
    }

    pub fn signal_off(&mut self, t: u64, why: &str) {
        self.lose(t, why);
        self.resync();
    }

    pub fn set_connected(&mut self, on: bool, t: u64) {
        if on != self.connected {
            self.connected = on;
            if !on { self.lose(t, "HSTX pins disconnected") }
            self.resync();
        }
    }

    pub fn clock_change(&mut self, t: u64) {
        self.lose(t, "TMDS clock changed while running");
        self.resync();
    }

    pub fn stall(&mut self, t: u64, gap: u64) {
        self.fail(format!("HSTX FIFO underrun: TMDS clock stopped for {:.0} ns", gap as f64 / 1e6));
        if self.locked { self.lose(t, &format!("HSTX FIFO underrun ({:.0} ns clock gap)", gap as f64 / 1e6)) }
    }

    pub fn garbage(&mut self, t: u64) {
        self.garbage_syms += 1;
        self.fail("garbage HSTX command".into());
        self.lose(t, "pixel data executed as HSTX commands");
    }

    pub fn timeout(&mut self, now: u64) {
        if self.locked && now.saturating_sub(self.last_frame) > 40_000_000_000_000 {
            self.lose(now, "no complete frame for 40 ms");
        }
    }

    fn end_line(&mut self, end: u64, t: u64) {
        let Some(st) = self.line_start else { return };
        let len = (end - st) as u32;
        let hsw = (self.hs_end.max(st) - st) as u32;
        if self.mode.is_none() && self.pix_fs != 0 {
            let khz = 1_000_000_000_000 / self.pix_fs;
            // Two of them have the same clock
            for m in MODES {
                if (khz as i64 - m.khz as i64).abs() * 1000 < m.khz as i64 * 5 && (self.mode.is_none() || m.htot == len) { self.mode = Some(m) }
            }
            if self.mode.is_none() { self.fail(format!("pixel clock {} kHz matches no mode", khz)) }
        }
        let vs = self.vs_prev != self.vs_idle;
        if let Some(m) = self.mode {
            if len != m.htot { self.fail(format!("line of {} px, expected {}", len, m.htot)) }
            if hsw != m.hsw { self.fail(format!("hsync {} px wide, expected {}", hsw, m.hsw)) }
            if self.act_n > 0 {
                if self.act_n != m.w { self.fail(format!("{} active px, expected {}", self.act_n, m.w)) }
                if (self.act_start - st) as u32 != m.hoff { self.fail(format!("active starts {} px after hsync, expected {}", self.act_start - st, m.hoff)) }
            }
        }
        if self.in_frame {
            if self.act_n > 0 {
                if self.act_lines == 0 { self.first_act = self.lines }
                self.act_lines += 1;
            }
            self.lines += 1;
            if vs { self.vs_lines += 1 }
            if self.lines > 2000 { self.fail("no vsync".into()); self.end_frame(t) }
        }
        self.act_n = 0;
    }

    fn end_frame(&mut self, t: u64) {
        if let Some(m) = self.mode {
            if self.lines != m.vtot { let l = self.lines; self.fail(format!("frame of {} lines, expected {}", l, m.vtot)) }
            if self.vs_lines != m.vsw { let l = self.vs_lines; self.fail(format!("vsync {} lines, expected {}", l, m.vsw)) }
            if self.act_lines != m.h { let l = self.act_lines; self.fail(format!("{} active lines, expected {}", l, m.h)) }
            else if self.first_act != m.voff { let l = self.first_act; self.fail(format!("active video starts on line {}, expected {}", l, m.voff)) }
            let hp = self.hs_idle == Some(false);
            let vp = !self.vs_idle;
            self.polarity_ok = (hp, vp) == m.positive;
            if !self.polarity_ok {
                let what = { let s = |p: bool| if p { '+' } else { '-' }; format!("{} sent with {}H/{}V sync, the standard wants {}/{}", m.name, s(hp), s(vp), s(m.positive.0), s(m.positive.1)) };
                self.deviate(t, what);
            }
        }
        self.finish_frame(t);
    }

    fn finish_frame(&mut self, t: u64) {
        if !self.csr_ok { self.fail("HSTX_CTRL_CSR does not produce 10-bit symbols".into()) }
        if !self.lanes_ok { self.fail("TMDS lane mapping wrong".into()) }
        if !self.pads_ok { self.fail("HSTX pads not fast-slew/12mA".into()) }
        if !self.connected { self.fail("pins not connected".into()) }
        self.last_frame = t;
        if self.capturing {
            self.cur.t = t;
            self.cur.valid = self.problem.is_none();
            self.image = Some(std::mem::take(&mut self.cur));
            self.capturing = false;
        }
        match self.problem.take() {
            None => {
                self.ok += 1;
                self.run_ok += 1;
                if self.watch { self.compare() }
                if self.run_ok == 3 && !self.locked {
                    self.locked = true;
                    let m = self.mode.unwrap();
                    self.first_ok = t;
                    self.log(t, format!("LOCKED {} at {:.3} MHz", m.name, 1e9 / self.pix_fs as f64));
                }
            }
            Some(p) => {
                self.bad += 1;
                self.lose(t, &p);
                if self.run_ok == 0 && self.bad < 40 { self.log(t, format!("bad frame: {}", p)) }
            }
        }
        if self.frame_times.len() < 100_000 { self.frame_times.push(t) }
    }

    fn compare(&mut self) {
        let [new, last, older] = &self.blocks;
        if new.len() == last.len() && new.len() == older.len() {
            let changed = new.iter().zip(last).filter(|(a, b)| a != b).count();
            let back = new.iter().zip(last).zip(older).filter(|((a, b), c)| a != b && a == c).count();
            self.changed += (changed > 0) as u64;
            self.flicker += (changed > 12 && back * 4 > changed * 3) as u64;
        }
        self.blocks.rotate_right(1);
    }

    /// Does anybody look at this line's colours? Decoding them takes time.
    #[inline]
    pub fn wants_colour(&self) -> bool { self.capturing || self.watch && self.act_lines % 3 == 0 }

    /// Checksum of the picture in a coarse grid, without the demo's status bar at
    /// the bottom and from every third line.
    fn note(&mut self, n: u32, c: u32) {
        let Some(m) = self.mode else { return };
        if self.act_lines == 0 && self.act_n == 0 { self.blocks[0] = vec![0; (GRID.0 * GRID.1) as usize] }
        if self.blocks[0].is_empty() || self.act_lines % 3 != 0 || self.act_lines >= m.h * 15 / 16 || self.act_n + n > m.w { return }
        let (row, w) = (self.act_lines * GRID.1 / m.h * GRID.0, m.w / GRID.0);
        let (mut x, end) = (self.act_n, self.act_n + n);
        while x < end {
            let to = ((x / w + 1) * w).min(end);
            let b = &mut self.blocks[0][(row + x / w) as usize];
            *b = b.rotate_left(5).wrapping_add((c ^ to - x).wrapping_mul(0x9e37_79b1));
            x = to;
        }
    }

    fn start_frame(&mut self) {
        self.in_frame = true;
        self.lines = 0;
        self.vs_lines = 0;
        self.act_lines = 0;
        self.first_act = 0;
        if self.capture_req {
            if let Some(m) = self.mode {
                self.capture_req = false;
                self.capturing = true;
                self.cur = Image { w: m.w, h: m.h, px: vec![0xff00ff; (m.w * m.h) as usize], t: 0, valid: false };
            }
        }
    }

    #[inline]
    pub fn raw(&mut self, t: u64, n: u32, w: u32) {
        if self.hdmi { self.packets.raw(n, w) }
        let (hs, vs) = match w & 0x3ff {
            0x354 => (false, false),
            0x0ab => (true, false),
            0x154 => (false, true),
            0x2ab => (true, true),
            // the guard band before video leaves the sync levels as they are
            0x2cc if self.hdmi && w >> 10 & 0x3ff == 0x133 => { self.pos += n as u64; return }
            v if self.hdmi && TERC4.contains(&v) => { let k = TERC4.iter().position(|x| *x == v).unwrap(); (k & 1 != 0, k & 2 != 0) }
            _ => {
                self.garbage_syms += 1;
                self.fail("invalid control symbol".into());
                self.pos += n as u64;
                return;
            }
        };
        // CTL0-3 must be LOW outside of HDMI data islands and their preambles.
        if !self.hdmi && (w >> 10 & 0x3ff != 0x354 || w >> 20 & 0x3ff != 0x354) { self.fail("lanes 1/2 do not carry control code 00".into()) }
        // Sinks count lines at HSYNC; VSYNC has to change together with it.
        if self.hs_idle.is_some() && vs != self.vs && !(hs != self.hs && Some(hs) != self.hs_idle) {
            let after = self.line_start.map_or(0, |s| self.pos - s);
            // counted from the nearer edge
            let (n, how) = match self.mode { Some(m) if after > m.htot as u64 / 2 => (m.htot as u64 - after, "before"), _ => (after, "after") };
            self.deviate(t, format!("VSYNC changes {} px {} HSYNC instead of with it", n, how));
        }
        if let Some(idle) = self.hs_idle {
            if hs != self.hs {
                if hs != idle {
                    // hsync leading edge: a line ends here
                    self.end_line(self.pos, t);
                    let was = self.vs_prev != self.vs_idle;
                    let is = vs != self.vs_idle;
                    if is && !was {
                        if self.in_frame { self.end_frame(t) } else { self.problem = None }
                        self.start_frame();
                    }
                    self.vs_prev = vs;
                    self.line_start = Some(self.pos);
                    self.hs_end = self.pos;
                } else {
                    self.hs_end = self.pos;
                }
            }
        }
        self.hs = hs;
        self.vs = vs;
        self.pos += n as u64;
    }

    #[inline]
    pub fn pixels(&mut self, _t: u64, n: u32, c: u32) {
        if self.act_n == 0 {
            if self.hdmi { self.packets.video() }
            self.act_start = self.pos;
            if self.hs_idle.is_none() {
                // Sync is at its idle level right before active video.
                self.hs_idle = Some(self.hs);
                self.vs_idle = self.vs;
                self.vs_prev = self.vs;
            }
        } else if self.act_start + self.act_n as u64 != self.pos {
            self.fail("active video interrupted".into());
        }
        if self.capturing && self.act_lines < self.cur.h {
            let y = self.act_lines;
            for x in self.act_n..(self.act_n + n).min(self.cur.w) { self.cur.px[(y * self.cur.w + x) as usize] = c }
        }
        if self.watch { self.note(n, c) }
        self.act_n += n;
        self.pos += n as u64;
    }

    pub fn total(&self) -> u64 { self.ok + self.bad }

    /// Line and pixel being received, counted from the start of the frame.
    pub fn beam(&self) -> (u32, u32) { (self.lines, self.line_start.map_or(0, |s| (self.pos - s) as u32)) }
}
