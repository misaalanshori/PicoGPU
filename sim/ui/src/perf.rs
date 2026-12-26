//! Graphs over the last seconds of simulated time, one measure per graph.

use crate::theme::*;
use crate::Viewer;
use gpui::{prelude::*, *};
use rp2350::session::Sample;
use std::cell::Cell;
use std::rc::Rc;

pub struct Graph { title: &'static str, unit: &'static str, series: &'static [(&'static str, u32)], get: fn(&Sample) -> [f32; 2], top: Option<f32>, limit: Option<(f32, &'static str)> }

const GRAPHS: [Graph; 4] = [
    Graph { title: "Processor load", unit: "%", series: &[("Core 0", BLUE), ("Core 1", ORANGE)], get: |s| [s.load[0] * 100.0, s.load[1] * 100.0], top: Some(100.0), limit: None },
    Graph { title: "Video margin: least time a word waited in the HSTX FIFO", unit: "ns", series: &[("Margin", BLUE)], get: |s| [s.slack_ns, 0.0], top: None, limit: Some((0.0, "picture breaks at 0")) },
    Graph { title: "Flash cache misses", unit: "per ms", series: &[("Core 0", BLUE), ("Core 1", ORANGE)], get: |s| [s.miss_per_us[0] * 1000.0, s.miss_per_us[1] * 1000.0], top: None, limit: None },
    Graph { title: "SPI traffic", unit: "KB/s", series: &[("Traffic", BLUE)], get: |s| [s.spi_mbyte_s * 1000.0, 0.0], top: None, limit: None },
];

/// Round up to 1, 2 or 5 times a power of ten.
fn nice(v: f32) -> f32 {
    if v <= 0.0 { return 1.0 }
    let p = 10f32.powf(v.log10().floor());
    for k in [1.0, 2.0, 5.0, 10.0] { if v <= k * p { return k * p } }
    v
}

fn plot(g: &'static Graph, data: Rc<Vec<Sample>>, cursor: Option<Point<Pixels>>, area: Rc<Cell<Bounds<Pixels>>>) -> impl IntoElement {
    canvas(move |b, _, _| area.set(b), move |b, _, w, cx| {
        let (l, r, t, bot) = (b.origin.x + px(52.), b.origin.x + b.size.width - px(10.), b.origin.y + px(6.), b.origin.y + b.size.height - px(18.));
        if data.len() < 2 || r <= l { return }
        let max = data.iter().flat_map(|s| (g.get)(s)).fold(0.0, f32::max);
        let top = g.top.unwrap_or(nice(max));
        let y_of = |v: f32| bot - (bot - t) * (v / top).clamp(0.0, 1.0);
        for k in 0..=2 {
            let v = top * k as f32 / 2.0;
            w.paint_quad(fill(rect(l, y_of(v), r - l, px(1.)), rgb(GRID)));
            let s = if top >= 10.0 { format!("{:.0}", v) } else { format!("{:.1}", v) };
            let n = text_width(w, &s, 11., ".SystemUIFont");
            text(w, cx, l - n - px(8.), y_of(v) - px(7.), s, 11., DIM);
        }
        let (from, to) = (data[0].t as f64, data[data.len() - 1].t as f64);
        let x_of = |t: u64| l + (r - l) * ((t as f64 - from) / (to - from).max(1.0)) as f32;
        for (k, (_, color)) in g.series.iter().enumerate() {
            let mut p = PathBuilder::stroke(px(2.));
            let mut on = false; // a gap where there is nothing to measure
            for s in data.iter() {
                let v = (g.get)(s)[k];
                if v.is_nan() { on = false; continue }
                let at = point(x_of(s.t), y_of(v));
                if on { p.line_to(at) } else { p.move_to(at); on = true }
            }
            if let Ok(p) = p.build() { w.paint_path(p, rgb(*color)) }
        }
        text(w, cx, l, bot + px(3.), format!("{:.2} s", from / 1e15), 11., DIM);
        let s = format!("{:.2} s", to / 1e15);
        let n = text_width(w, &s, 11., ".SystemUIFont");
        text(w, cx, r - n, bot + px(3.), s, 11., DIM);
        if let Some((_, s)) = g.limit { let n = text_width(w, s, 11., ".SystemUIFont"); text(w, cx, (l + r) / 2. - n / 2., bot + px(3.), s, 11., DIM); }
        if let Some(c) = cursor.filter(|c| b.contains(c) && c.x >= l && c.x <= r) {
            let i = data.partition_point(|s| x_of(s.t) < c.x).min(data.len() - 1);
            let x = x_of(data[i].t);
            w.paint_quad(fill(rect(x, t, px(1.), bot - t), alpha(TEXT, 0.4)));
            let v = (g.get)(&data[i]);
            let s = g.series.iter().enumerate().map(|(k, (n, _))| if v[k].is_nan() { format!("{} –", n) } else { format!("{} {:.1} {}", n, v[k], g.unit) }).collect::<Vec<_>>().join("   ");
            let s = format!("{:.3} s   {}", data[i].t as f64 / 1e15, s);
            for (k, (_, color)) in g.series.iter().enumerate().filter(|(k, _)| !v[*k].is_nan()) { let y = y_of(v[k]); w.paint_quad(quad(rect(x - px(5.), y - px(5.), px(10.), px(10.)), px(5.), rgb(*color), px(2.), rgb(PANEL), BorderStyle::Solid)) }
            let n = text_width(w, &s, 12., ".SystemUIFont") + px(16.);
            let tx = if x + n + px(10.) > r { x - n - px(10.) } else { x + px(10.) };
            w.paint_quad(quad(rect(tx, t, n, px(20.)), px(3.), rgb(0x333333), px(0.), transparent_black(), BorderStyle::default()));
            text(w, cx, tx + px(8.), t + px(2.), s, 12., TEXT);
        }
    }).size_full()
}

impl Viewer {
    pub fn perf_panel(&self, cx: &mut Context<Self>) -> impl IntoElement {
        let data = Rc::new(self.snap.history.clone());
        div().id("perf").flex().flex_wrap().size_full().on_mouse_move(cx.listener(|v, e: &MouseMoveEvent, _, cx| { v.perf_cursor = Some(e.position); cx.notify() }))
            .children(GRAPHS.iter().map(|g| {
                div().flex().flex_col().w(relative(0.5)).h(relative(0.5)).p_1()
                    .child(div().flex().items_center().gap_4().child(div().text_size(px(12.)).child(format!("{}, {}", g.title, g.unit)))
                        .when(g.series.len() > 1, |d| d.children(g.series.iter().map(|(n, c)| state(*c, *n)))))
                    .child(div().flex_1().min_h_0().child(plot(g, data.clone(), self.perf_cursor, Default::default())))
            }))
    }
}
