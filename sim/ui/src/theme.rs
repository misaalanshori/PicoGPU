//! Colours, fonts and the small widgets every panel uses.

use gpui::{prelude::*, *};

pub const BG: u32 = 0x111111;
pub const PANEL: u32 = 0x191919;
pub const RAISED: u32 = 0x242424;
pub const LINE: u32 = 0x2e2e2e;
pub const GRID: u32 = 0x262626;
pub const TEXT: u32 = 0xefefef;
pub const DIM: u32 = 0x9c9c9c;
pub const FAINT: u32 = 0x6a6a6a;
// series colours, in the order they are assigned
pub const BLUE: u32 = 0x338ced;
pub const ORANGE: u32 = 0xe76624;
// states; always next to a word
pub const GOOD: u32 = 0x0aac23;
pub const WARN: u32 = 0xfbb315;
pub const BAD: u32 = 0xdc3c3d;

pub const MONO: &str = if cfg!(windows) { "Consolas" } else { "monospace" };

pub fn alpha(c: u32, a: f32) -> Hsla {
    let mut h: Hsla = rgb(c).into();
    h.a = a;
    h
}

/// Text painted directly into a canvas.
pub fn text(w: &mut Window, cx: &mut App, x: Pixels, y: Pixels, s: impl Into<SharedString>, size: f32, color: u32) -> Pixels {
    text_in(w, cx, x, y, s, size, color, ".SystemUIFont")
}
pub fn mono(w: &mut Window, cx: &mut App, x: Pixels, y: Pixels, s: impl Into<SharedString>, size: f32, color: u32) -> Pixels {
    text_in(w, cx, x, y, s, size, color, MONO)
}
fn text_in(w: &mut Window, cx: &mut App, x: Pixels, y: Pixels, s: impl Into<SharedString>, size: f32, color: u32, family: &'static str) -> Pixels {
    let s: SharedString = s.into();
    if s.is_empty() { return px(0.) }
    let run = TextRun { len: s.len(), font: font(family), color: rgb(color).into(), background_color: None, underline: None, strikethrough: None };
    let l = w.text_system().shape_line(s, px(size), &[run], None);
    let _ = l.paint(point(x, y), px(size * 1.3), TextAlign::Left, None, w, cx);
    l.width
}
pub fn text_width(w: &mut Window, s: &str, size: f32, family: &'static str) -> Pixels {
    let run = TextRun { len: s.len(), font: font(family), color: rgb(TEXT).into(), background_color: None, underline: None, strikethrough: None };
    w.text_system().shape_line(s.to_string().into(), px(size), &[run], None).width
}

pub fn rect(x: Pixels, y: Pixels, w: Pixels, h: Pixels) -> Bounds<Pixels> { Bounds { origin: point(x, y), size: size(w, h) } }

/// A clickable label. `on` marks the selected one of a group.
pub fn button(id: impl Into<ElementId>, label: impl Into<SharedString>, on: bool) -> Stateful<Div> {
    div().id(id).flex_none().px_2().py(px(3.)).rounded_sm().text_size(px(12.)).cursor_pointer()
        .bg(rgb(if on { 0x1757ac } else { RAISED })).text_color(rgb(TEXT))
        .hover(move |s| s.bg(rgb(if on { 0x1b64be } else { 0x333333 }))).child(label.into())
}

pub fn heading(s: impl Into<SharedString>) -> Div { div().text_size(px(12.)).text_color(rgb(DIM)).pb_1().child(s.into()) }

/// Label above, value below.
pub fn stat(label: impl Into<SharedString>, value: impl Into<SharedString>) -> Div {
    div().flex().flex_col().flex_none().min_w(px(84.))
        .child(div().text_size(px(11.)).text_color(rgb(DIM)).child(label.into()))
        .child(div().text_size(px(15.)).font_weight(FontWeight::SEMIBOLD).child(value.into()))
}

/// A coloured dot with a word next to it; the word carries the meaning.
pub fn state(color: u32, label: impl Into<SharedString>) -> Div {
    div().flex().flex_none().items_center().gap_1p5().text_size(px(12.))
        .child(div().size(px(8.)).rounded_full().bg(rgb(color))).child(label.into())
}

/// One row of a table with fixed column widths; the last column takes the rest.
pub fn row(cells: Vec<(f32, SharedString)>, color: u32) -> Div {
    let n = cells.len();
    div().flex().w_full().text_size(px(12.)).text_color(rgb(color)).children(cells.into_iter().enumerate().map(move |(i, (w, s))| {
        let d = div().truncate().pr_2().child(s);
        if i + 1 == n { d.flex_1().min_w_0() } else { d.w(px(w)).flex_none() }
    }))
}

/// A number with its unit, short enough for a tile.
pub fn time(fs: u64) -> String {
    let ns = fs as f64 / 1e6;
    if ns < 1000.0 { format!("{:.1} ns", ns) } else if ns < 1e6 { format!("{:.2} µs", ns / 1e3) } else if ns < 1e9 { format!("{:.3} ms", ns / 1e6) } else { format!("{:.3} s", ns / 1e9) }
}
pub fn count(n: u64) -> String {
    match n { 0..=9999 => n.to_string(), 10_000..=999_999 => format!("{:.1}K", n as f64 / 1e3), 1_000_000..=999_999_999 => format!("{:.1}M", n as f64 / 1e6), _ => format!("{:.1}G", n as f64 / 1e9) }
}
