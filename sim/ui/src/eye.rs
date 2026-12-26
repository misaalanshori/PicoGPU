//! HDMI eye diagrams at the monitor's end of the cable, from the bits the chip
//! really sends and the wire model.

use crate::display::picture;
use crate::theme::*;
use crate::Viewer;
use gpui::{prelude::*, *};
use rp2350::session::{Cmd, EyeShot};
use rp2350::si::Density;
use std::sync::Arc;

const LANES: [&str; 4] = ["Clock", "Lane 0, blue and sync", "Lane 1, green", "Lane 2, red"];

pub fn draw(d: &Density) -> Arc<RenderImage> {
    let max = d.n.iter().copied().max().unwrap_or(1).max(1) as f32;
    // one hue, dark = never, light = often; logarithmic, rare paths matter
    let s = [(0x19, 0x19, 0x19), (0x0f, 0x4a, 0x96), (0x25, 0x7d, 0xe0), (0x84, 0xb9, 0xf3), (0xe6, 0xf1, 0xfe)];
    let px: Vec<u32> = d.n.iter().map(|n| {
        if *n == 0 { return PANEL }
        let x = (0.12 + 0.88 * (*n as f32).ln_1p() / max.ln_1p()) * 4.0;
        let i = (x as usize).min(3);
        let f = x - i as f32;
        let m = |a: i32, b: i32| (a as f32 + (b - a) as f32 * f) as u32;
        m(s[i].0, s[i + 1].0) << 16 | m(s[i].1, s[i + 1].1) << 8 | m(s[i].2, s[i + 1].2)
    }).collect();
    picture(Density::W as u32, Density::H as u32, &px)
}

fn diagram(img: Arc<RenderImage>) -> impl IntoElement {
    canvas(|_, _, _| (), move |b, _, w, cx| {
        let s = rect(b.origin.x + px(44.), b.origin.y, b.size.width - px(44.), b.size.height - px(16.));
        let _ = w.paint_image(s, s, Corners::default(), img, 0, false);
        let y_of = |mv: f64| s.origin.y + s.size.height * ((1.0 - mv / Density::TOP_MV) * 0.5) as f32;
        let x_of = |ui: f32| s.origin.x + s.size.width * (ui / 2.0);
        for mv in [-600.0, 0.0, 600.0] {
            w.paint_quad(fill(rect(s.origin.x, y_of(mv), s.size.width, px(1.)), alpha(TEXT, 0.12)));
            let t = format!("{:.0}", mv);
            let n = text_width(w, &t, 11., ".SystemUIFont");
            text(w, cx, s.origin.x - n - px(6.), y_of(mv) - px(7.), t, 11., DIM);
        }
        // The area a DVI sink needs clear: +-75 mV from 0.3 to 0.7 bit.
        for bit in [0.0f32, 1.0] {
            let mut p = PathBuilder::stroke(px(1.5));
            p.move_to(point(x_of(bit + 0.25), y_of(0.0)));
            for (u, v) in [(0.30, 75.0), (0.70, 75.0), (0.75, 0.0), (0.70, -75.0), (0.30, -75.0), (0.25, 0.0)] { p.line_to(point(x_of(bit + u), y_of(v))) }
            if let Ok(p) = p.build() { w.paint_path(p, rgb(WARN)) }
        }
        for (u, t) in [(0.5f32, "bit n"), (1.5, "bit n+1")] { let n = text_width(w, t, 11., ".SystemUIFont"); text(w, cx, x_of(u) - n / 2., s.origin.y + s.size.height + px(1.), t, 11., DIM); }
    }).size_full()
}

fn verdict(e: &EyeShot, l: usize) -> (u32, &'static str) {
    let x = &e.eyes[l];
    if x.height_mv < 150.0 || x.width_ui < 0.2 { (BAD, "a DVI sink fails here") } else if x.height_mv < 300.0 || x.width_ui < 0.4 { (WARN, "little margin") } else { (GOOD, "open") }
}

impl Viewer {
    pub fn eye_panel(&self, cx: &mut Context<Self>) -> impl IntoElement {
        let top = div().flex().items_center().gap_3()
            .child(button("measure", if self.eye_wait { "Measuring…" } else { "Measure now" }, false).on_click(cx.listener(|v, _, _, cx| { v.eye_wait = true; v.session.send(Cmd::Eye); cx.notify() })))
            .child(div().text_size(px(12.)).text_color(rgb(DIM)).child("220 Ω resistors, 5 cm of wiring, 1.5 m cable. Yellow: the area a DVI monitor needs clear."));
        let Some(e) = &self.eye else {
            return div().flex().flex_col().gap_3().size_full().child(top).child(div().text_size(px(13.)).text_color(rgb(DIM)).child("Takes the bits now on the HSTX pins through the wire model and shows what arrives at the monitor. Needs a picture on screen."));
        };
        let edge = e.eyes[1].edge_ps / (1e6 / e.mbps);
        div().flex().flex_col().gap_2().size_full().child(top)
            .child(div().flex().gap_6().child(stat("Speed", format!("{:.0} Mbit/s", e.mbps))).child(stat("Swing", format!("{:.0} mV", e.eyes[1].swing_mv))).child(stat("DVI allows", "400–600 mV"))
                .child(stat("Edge", format!("{:.2} bit", edge))).child(stat("DVI allows", "0.40 bit")))
            .child(div().flex().flex_wrap().flex_1().min_h_0().children((0..4).map(|l| {
                let (c, s) = verdict(e, l);
                div().flex().flex_col().w(relative(0.5)).h(relative(0.5)).p_1().gap_1()
                    .child(div().flex().items_center().gap_3().text_size(px(12.)).child(LANES[l]).child(state(c, s)).child(div().text_color(rgb(DIM)).child(format!("{:.0} mV × {:.2} bit", e.eyes[l].height_mv, e.eyes[l].width_ui))))
                    .child(div().flex_1().min_h_0().child(diagram(self.eye_img[l].clone())))
            })))
    }
}
