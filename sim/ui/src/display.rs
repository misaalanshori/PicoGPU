//! The HDMI monitor: what a sink connected to the board would show.

use crate::theme::*;
use gpui::{prelude::*, *};
use image::{Frame, RgbaImage};
use rp2350::session::Snapshot;
use std::sync::Arc;

/// GPUI wants BGRA; `px` holds 0xRRGGBB.
pub fn picture(w: u32, h: u32, px: &[u32]) -> Arc<RenderImage> {
    let mut v = Vec::with_capacity(px.len() * 4);
    for p in px { v.extend_from_slice(&[*p as u8, (*p >> 8) as u8, (*p >> 16) as u8, 255]) }
    Arc::new(RenderImage::new(vec![Frame::new(RgbaImage::from_raw(w, h, v).expect("picture size"))]))
}

/// Largest rectangle of the given shape inside `b`.
pub fn fit(b: Bounds<Pixels>, w: f32, h: f32) -> Bounds<Pixels> {
    let k = (f32::from(b.size.width) / w).min(f32::from(b.size.height) / h);
    let (nw, nh) = (px(w * k), px(h * k));
    rect(b.origin.x + (b.size.width - nw) / 2., b.origin.y + (b.size.height - nh) / 2., nw, nh)
}

pub fn screen(snap: &Arc<Snapshot>, img: Option<Arc<RenderImage>>) -> impl IntoElement {
    let snap = snap.clone();
    canvas(|_, _, _| (), move |b, _, w, cx| {
        let v = &snap.video;
        let (iw, ih) = snap.image.as_ref().map_or((640.0, 480.0), |i| (i.w as f32, i.h as f32));
        let s = fit(b, iw, ih);
        w.paint_quad(fill(b, rgb(0x0b0b0b)));
        w.paint_quad(fill(s, rgb(0x000000)));
        let note = if !v.locked {
            // what the monitor last complained about
            let why = snap.events.iter().rev().find(|e| e.1.starts_with("bad frame") || e.1.starts_with("SIGNAL LOST")).map(|e| e.1.clone()).unwrap_or_else(|| "nothing is connected to the pins yet".into());
            Some(("No signal", why))
        } else if img.is_none() { Some(("Signal found", "waiting for a complete picture".into())) } else { None };
        match (note, img) {
            (None, Some(i)) => { let _ = w.paint_image(s, s, Corners::default(), i, 0, false); }
            (Some((a, why)), _) => {
                let (y, c) = (s.origin.y + s.size.height / 2. - px(20.), s.origin.x + s.size.width / 2.);
                let n = text_width(w, a, 18., ".SystemUIFont");
                text(w, cx, c - n / 2., y, a, 18., TEXT);
                let n = text_width(w, &why, 12., ".SystemUIFont");
                text(w, cx, c - n / 2., y + px(28.), why, 12., DIM);
            }
            _ => {}
        }
        // while paused, mark the line being sent
        if snap.paused && v.locked {
            let (total, skip) = if ih > 480.0 { (750.0, 25.0) } else { (525.0, 35.0) };
            let line = v.beam.0 as f32 - skip;
            if line >= 0.0 && line < ih && v.beam.0 as f32 <= total {
                let y = s.origin.y + s.size.height * (line / ih);
                w.paint_quad(fill(rect(s.origin.x, y, s.size.width, px(1.)), alpha(WARN, 0.9)));
            }
        }
    }).size_full()
}

pub fn facts(snap: &Snapshot) -> impl IntoElement {
    let v = &snap.video;
    let link = v.pixel_mhz * 10.0;
    div().flex().flex_wrap().gap_x_6().gap_y_2()
        .child(stat("Mode", v.mode))
        .child(stat("Refresh", if v.refresh_hz > 0.0 { format!("{:.2} Hz", v.refresh_hz) } else { "–".into() }))
        .child(stat("Pixel clock", if v.pixel_mhz > 0.0 { format!("{:.2} MHz", v.pixel_mhz) } else { "–".into() }))
        .child(stat("Per lane", if link > 0.0 { format!("{:.0} Mbit/s", link) } else { "–".into() }))
        .child(stat("Good frames", count(v.ok)))
        .child(stat("Bad frames", count(v.bad)))
        .child(stat("FIFO underruns", count(v.underruns)))
        .child(stat("Beam at", format!("line {}, px {}", v.beam.0, v.beam.1)))
}
