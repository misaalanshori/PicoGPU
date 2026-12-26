//! Logic analyser: the eight wires between host and GPU, with decoded packets
//! and, when the wire model is on, the voltages at the receiving end.

use crate::theme::{self, *};
use gpui::{prelude::*, *};
use rp2350::probe::{op_name, Edges, Transfer};
use rp2350::session::Snapshot;
use rp2350::si::SpiSi;
use rp2350::soc::*;
use std::cell::Cell;
use std::rc::Rc;
use std::sync::Arc;

/// (name, GPIO, driven by the GPU)
pub const WIRES: [(&str, u32, bool); 8] =
    [("CS", PIN_CS, false), ("SCK", PIN_SCK, false), ("MOSI", PIN_MOSI, false), ("MISO", PIN_MISO, true), ("BUSY", PIN_BUSY, true), ("TE", PIN_TE, true), ("RESET", PIN_RESET, false), ("D/C", PIN_DC, false)];

const GUTTER: f32 = 112.0;
const RULER: f32 = 20.0;

pub struct Signals {
    /// Simulated time per pixel, fs.
    pub scale: f64,
    /// Time at the right edge, unless following the simulation.
    pub end: u64,
    pub follow: bool,
    pub analog: bool,
    pub cursor: Option<Point<Pixels>>,
    pub mark: Option<u64>,
    drag: Option<(Point<Pixels>, u64)>,
    area: Rc<Cell<Bounds<Pixels>>>,
}

impl Signals {
    pub fn new() -> Signals {
        Signals { scale: 2.0e10, end: 0, follow: true, analog: true, cursor: None, mark: None, drag: None, area: Rc::new(Cell::new(Bounds::default())) }
    }

    fn width(&self) -> f64 { (f32::from(self.area.get().size.width) - GUTTER).max(100.0) as f64 }
    fn right(&self, now: u64) -> u64 { if self.follow { now } else { self.end } }
    fn time_at(&self, x: Pixels, now: u64) -> u64 {
        let left = self.right(now) as f64 - self.width() * self.scale;
        (left + (f32::from(x - self.area.get().origin.x) - GUTTER) as f64 * self.scale).max(0.0) as u64
    }

    pub fn zoom(&mut self, factor: f64, at: Option<Pixels>, now: u64) {
        let x = at.unwrap_or(self.area.get().origin.x + px(GUTTER + self.width() as f32 / 2.0));
        let t = self.time_at(x, now) as f64;
        let old = self.scale;
        self.scale = (self.scale * factor).clamp(2.0e4, 2.0e12); // 20 ps to 2 ms per pixel
        if !self.follow || at.is_some() && self.scale < old {
            // keep the time under the pointer where it is
            let from_right = self.width() - (f32::from(x - self.area.get().origin.x) - GUTTER) as f64;
            self.end = (t + from_right * self.scale).max(0.0) as u64;
            if self.follow && self.end < now { self.follow = false }
        }
    }

    /// Show a span with some room on both sides.
    pub fn show(&mut self, t0: u64, t1: u64) {
        let len = (t1.saturating_sub(t0)).max(1000) as f64;
        self.scale = (len * 1.15 / self.width()).clamp(2.0e4, 2.0e12);
        self.end = t1 + (len * 0.075) as u64;
        self.follow = false;
    }

    pub fn scroll(&mut self, e: &ScrollEvent, now: u64) {
        let d = e.delta.pixel_delta(px(20.));
        if e.modifiers.shift || d.x.abs() > d.y.abs() {
            let dx = if e.modifiers.shift { f32::from(d.y) } else { f32::from(d.x) };
            self.pan(-dx as f64 * 2.0, now);
        } else { self.zoom(1.25f64.powf(-f32::from(d.y) as f64 / 20.0), Some(e.position.x), now) }
    }
    pub fn pan(&mut self, pixels: f64, now: u64) {
        self.end = (self.right(now) as f64 + pixels * self.scale).clamp(0.0, now as f64) as u64;
        self.follow = self.end >= now;
    }
    pub fn press(&mut self, p: Point<Pixels>, now: u64) { self.drag = Some((p, self.right(now))) }
    pub fn release(&mut self, p: Point<Pixels>, now: u64) {
        if let Some((from, _)) = self.drag.take() {
            // a click without movement sets the reference for measurements
            if (p.x - from.x).abs() < px(3.) { let t = self.time_at(p.x, now); self.mark = if self.mark == Some(t) { None } else { Some(t) } }
        }
    }
    pub fn moved(&mut self, p: Point<Pixels>, held: bool, now: u64) {
        self.cursor = Some(p);
        if !held { self.drag = None }
        if let Some((from, end)) = self.drag {
            let dx = f32::from(p.x - from.x) as f64;
            if dx.abs() >= 3.0 { self.end = (end as f64 - dx * self.scale).clamp(0.0, now as f64) as u64; self.follow = false }
        }
    }

    /// Go to the next or previous transfer.
    pub fn step(&mut self, snap: &Snapshot, forward: bool) {
        let mid = self.right(snap.fs) as f64 - self.width() * self.scale / 2.0;
        let t = &snap.transfers;
        let x = if forward { t.iter().find(|t| t.t0 as f64 > mid) } else { t.iter().rev().find(|t| (t.t1 as f64) < mid) };
        if let Some(x) = x { self.show(x.t0, x.t1) }
    }

    pub fn canvas(&self, snap: &Arc<Snapshot>) -> impl IntoElement {
        let (area, snap) = (self.area.clone(), snap.clone());
        let v = View { right: self.right(snap.fs), scale: self.scale, cursor: self.cursor, mark: self.mark, analog: self.analog };
        canvas(move |b, _, _| area.set(b), move |b, _, w, cx| v.paint(b, &snap, w, cx)).size_full()
    }
}

struct View { right: u64, scale: f64, cursor: Option<Point<Pixels>>, mark: Option<u64>, analog: bool }

/// Bytes of a transfer with the times of their first and last bit.
fn bytes(e: &Edges, x: &Transfer, t1: u64) -> Vec<(u64, u64, u8, u8)> {
    let (mut v, mut pins, mut n, mut a, mut b, mut from) = (vec![], e.level(x.t0), 0, 0u8, 0u8, 0);
    for (t, p) in e.range(x.t0, t1.min(x.t1), 60_000) {
        if (p & !pins) >> PIN_SCK & 1 != 0 {
            if n == 0 { from = t }
            a = a << 1 | (p >> PIN_MOSI & 1) as u8;
            b = b << 1 | (p >> PIN_MISO & 1) as u8;
            n += 1;
            if n == 8 { v.push((from, t, a, b)); n = 0 }
        }
        pins = p;
    }
    v
}

pub fn describe(x: &Transfer) -> String {
    if let Some((ok, p, crc)) = &x.reply {
        let s: Vec<String> = p.iter().take(8).map(|b| format!("{:02X}", b)).collect();
        return format!("{} {}{}", if *ok { "reply" } else { "rejected, error" }, s.join(" "), if *crc { "" } else { "  CRC wrong" });
    }
    match x.commands.len() {
        0 if x.bytes == 0 => "nothing sent".into(),
        0 => "no valid packet".into(),
        1 => op_name(x.commands[0].op).to_string(),
        n => format!("{} + {} more", op_name(x.commands[0].op), n - 1),
    }
}

impl View {
    fn paint(&self, b: Bounds<Pixels>, snap: &Snapshot, w: &mut Window, cx: &mut App) {
        let Some(e) = &snap.edges else { return };
        w.with_content_mask(Some(ContentMask { bounds: b, ..Default::default() }), |w| self.draw(b, snap, e, w, cx));
    }

    fn draw(&self, b: Bounds<Pixels>, snap: &Snapshot, e: &Edges, w: &mut Window, cx: &mut App) {
        let left = b.origin.x + px(GUTTER);
        let cols = f32::from(b.size.width - px(GUTTER)).max(1.0) as i32;
        let t0 = self.right as f64 - cols as f64 * self.scale;
        let x_of = |t: u64| left + px(((t as f64 - t0) / self.scale) as f32);
        let bottom = b.origin.y + b.size.height;

        // ruler: a round step at least 90 px wide
        let mut step = 1e6f64;
        while step / self.scale < 90.0 { step *= 10.0 }
        for f in [5.0, 2.0] { if step / f / self.scale >= 90.0 { step /= f; break } }
        let mut k = (t0.max(0.0) / step).ceil();
        while k * step < self.right as f64 {
            let x = x_of((k * step) as u64);
            w.paint_quad(fill(rect(x, b.origin.y + px(RULER), px(1.), b.size.height), rgb(GRID)));
            let digits = if step >= 1e12 { 0 } else { (12.0 - step.log10()).ceil() as usize };
            text(w, cx, x + px(4.), b.origin.y + px(3.), format!("{:.*} ms", digits.min(6), k * step / 1e12), 11., DIM);
            k += 1.0;
        }

        // the transfers in view get their own row
        let plot = ContentMask { bounds: rect(left, b.origin.y, px(cols as f32), b.size.height), ..Default::default() };
        let rows = WIRES.len() as f32 + 1.0;
        let row_h = ((f32::from(b.size.height) - RULER) / rows).clamp(16.0, 40.0);
        let y0 = b.origin.y + px(RULER);
        w.with_content_mask(Some(plot), |w| self.packets(rect(left, y0, px(cols as f32), px(row_h)), snap, e, t0, w, cx));
        text(w, cx, b.origin.x + px(10.), y0 + px(row_h / 2.0 - 8.0), "Packets", 12., DIM);

        // Voltages only make sense when an edge takes several pixels, and the
        // model only remembers the last moments; otherwise show logic levels.
        let analog = if self.analog && self.scale < 2.0e6 { snap.wire.as_ref().filter(|x| x.1.first().map_or(false, |e| e.0 * 1e6 <= t0)).map(|x| { let mut s = SpiSi::new(x.0.clone(), 1); s.note(&x.1); s }) } else { None };

        for (r, (name, pin, gpu)) in WIRES.iter().enumerate() {
            let y = y0 + px(row_h * (r as f32 + 1.0));
            let (hi, lo) = (y + px(row_h * 0.22), y + px(row_h * 0.86));
            let color = if *gpu { ORANGE } else { BLUE };
            w.paint_quad(fill(rect(b.origin.x, y, b.size.width, px(1.)), rgb(GRID)));
            w.paint_quad(fill(rect(b.origin.x + px(10.), y + px(row_h / 2.0 - 4.0), px(3.), px(12.)), rgb(color)));
            text(w, cx, b.origin.x + px(18.), y + px(row_h / 2.0 - 7.0), *name, 12., TEXT);
            text(w, cx, b.origin.x + px(66.), y + px(row_h / 2.0 - 6.0), format!("GP{}", pin), 11., FAINT);

            if let Some(s) = &analog {
                let mut p = PathBuilder::stroke(px(1.5));
                let mut on = false;
                let swing = f32::from(lo - hi);
                for c in 0..=cols * 2 {
                    let t = (t0 + c as f64 * 0.5 * self.scale) / 1e6;
                    if t * 1e6 > snap.fs as f64 { break }
                    let v = s.wave(*pin as usize, t) as f32 / 3.3;
                    let at = point(left + px(c as f32 * 0.5), lo - px(swing * v));
                    if on { p.line_to(at) } else { p.move_to(at); on = true }
                }
                if let Ok(p) = p.build() { w.paint_path(p, rgb(color)) }
                continue;
            }
            let mask = 1u32 << pin;
            let mut run: Option<(i32, u8)> = None; // start column, 0 low, 1 high, 2 changing
            let flush = |w: &mut Window, from: i32, to: i32, kind: u8| {
                let (x, n) = (left + px(from as f32), px((to - from) as f32));
                match kind {
                    0 => w.paint_quad(fill(rect(x, lo - px(1.5), n, px(1.5)), alpha(color, 0.75))),
                    1 => { w.paint_quad(fill(rect(x, hi, n, lo - hi), alpha(color, 0.10))); w.paint_quad(fill(rect(x, hi, n, px(1.5)), rgb(color))) }
                    _ => w.paint_quad(fill(rect(x, hi, n, lo - hi), alpha(color, if to - from <= 2 { 1.0 } else { 0.55 }))),
                }
            };
            let start = e.start().unwrap_or(0) as f64;
            for c in 0..cols {
                let (a, z) = (t0 + c as f64 * self.scale, t0 + (c + 1) as f64 * self.scale);
                let kind = if a < start || a > snap.fs as f64 { 3 } else if e.changed(a as u64, z as u64) & mask != 0 { 2 } else { (e.level(z as u64) & mask != 0) as u8 };
                match run { Some((_, k)) if k == kind => {} Some((f, k)) => { if k != 3 { flush(w, f, c, k) } run = Some((c, kind)) } None => run = Some((c, kind)) }
            }
            if let Some((f, k)) = run { if k != 3 { flush(w, f, cols, k) } }
        }

        if let Some(m) = self.mark {
            let x = x_of(m);
            if x >= left { w.paint_quad(fill(rect(x, y0, px(1.), bottom - y0), rgb(WARN))) }
        }
        if let Some(c) = self.cursor.filter(|c| b.contains(c) && c.x >= left) {
            w.paint_quad(fill(rect(c.x, y0, px(1.), bottom - y0), alpha(TEXT, 0.5)));
            let t = (t0 + f32::from(c.x - left) as f64 * self.scale).max(0.0) as u64;
            let mut s = format!("{:.6} ms", t as f64 / 1e12);
            if let Some(m) = self.mark { s += &format!("   Δ {}{}", if t < m { "-" } else { "" }, theme::time(t.abs_diff(m))) }
            let r = ((f32::from(c.y - y0) / row_h) as i32 - 1).clamp(-1, 7);
            if let (Some(s2), true) = (&analog, r >= 0) { s += &format!("   {} {:.2} V", WIRES[r as usize].0, s2.wave(WIRES[r as usize].1 as usize, t as f64 / 1e6)) }
            let n = text_width(w, &s, 12., ".SystemUIFont") + px(16.);
            let x = if c.x + n + px(8.) > b.origin.x + b.size.width { c.x - n - px(8.) } else { c.x + px(8.) };
            w.paint_quad(quad(rect(x, b.origin.y + px(1.), n, px(19.)), px(3.), rgb(0x333333), px(0.), transparent_black(), BorderStyle::default()));
            text(w, cx, x + px(8.), b.origin.y + px(2.), s, 12., TEXT);
        }
    }

    fn packets(&self, b: Bounds<Pixels>, snap: &Snapshot, e: &Edges, t0: f64, w: &mut Window, cx: &mut App) {
        let x_of = |t: u64| b.origin.x + px(((t as f64 - t0) / self.scale) as f32);
        let (top, h) = (b.origin.y + px(2.), b.size.height - px(4.));
        let first = snap.transfers.partition_point(|x| (x.t1 as f64) < t0);
        let mut last = b.origin.x - px(10.);
        for x in snap.transfers[first..].iter().take_while(|x| x.t0 < self.right) {
            let (x0, x1) = (x_of(x.t0).max(b.origin.x), x_of(x.t1).min(b.origin.x + b.size.width));
            if x1 - last < px(1.) { continue } // several transfers in one pixel
            last = x1;
            let bad = x.stray_bits != 0 || x.commands.iter().any(|c| !c.crc_ok) || x.reply.as_ref().map_or(false, |r| !r.2);
            let n = (x1 - x0).max(px(1.));
            w.paint_quad(quad(rect(x0, top, n, h), px(2.), rgb(if bad { 0x5a2020 } else { 0x2c3640 }), px(0.), transparent_black(), BorderStyle::default()));
            // one box per byte when there is room for its value
            let per_byte = (x.t1 - x.t0) as f64 / x.bytes.max(1) as f64 / self.scale;
            if per_byte >= 34.0 {
                for (a, z, mo, mi) in bytes(e, x, self.right) {
                    let (a, z) = (x_of(a), x_of(z));
                    if z < b.origin.x || a > b.origin.x + b.size.width { continue }
                    w.paint_quad(quad(rect(a, top, z - a, h), px(2.), rgb(0x3a4856), px(0.), transparent_black(), BorderStyle::default()));
                    let v = if x.commands.is_empty() { mi } else { mo };
                    mono(w, cx, a + (z - a) / 2. - px(7.), top + h / 2. - px(8.), format!("{:02X}", v), 12., TEXT);
                }
            } else {
                let s = describe(x);
                if text_width(w, &s, 11., ".SystemUIFont") + px(8.) < n { text(w, cx, x0 + px(5.), top + h / 2. - px(7.), s, 11., TEXT); }
            }
        }
    }
}
