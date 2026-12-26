//! Memory: a picture of all 520 KB of SRAM, the regions in it, and a hex view
//! of SRAM, flash or the peripheral registers.

use crate::display::picture;
use crate::theme::*;
use crate::Viewer;
use gpui::{prelude::*, *};
use rp2350::session::Snapshot;
use rp2350::sim::Elf;
use std::cell::Cell;
use std::rc::Rc;
use std::sync::Arc;

pub const RAM: u32 = 0x2000_0000;
const ROW: u32 = 640; // bytes per line of the map: a multiple of every frame width
const BLOCK: usize = 64; // granularity of the activity display

#[derive(Clone, Copy, PartialEq)]
pub enum Space { Sram, Flash, Registers }

#[derive(Clone)]
pub struct Region { pub name: String, pub at: u32, pub len: u32, pub depth: u8 }

pub struct Memory {
    pub space: Space,
    pub activity: bool,
    pub selected: Option<(u32, u32)>,
    pub scroll: UniformListScrollHandle,
    old: Arc<Vec<u8>>,
    /// Recent writes per block, fading out.
    heat: Vec<f32>,
    pub map: Option<Arc<RenderImage>>,
    area: Rc<Cell<Bounds<Pixels>>>,
    pub pointer: Option<Point<Pixels>>,
    fresh: Option<Arc<Vec<u8>>>, // SRAM before the last change, for the hex view
    regs_old: Arc<Vec<(u32, u32)>>,
    flash: Arc<Vec<u8>>,
    names: Vec<(u32, &'static str)>,
}

fn ramp(k: f32) -> u32 {
    // one hue, dark (nothing) to light (just written)
    let s = [(0x19, 0x19, 0x19), (0x0e, 0x3d, 0x7e), (0x23, 0x70, 0xcd), (0x6a, 0xab, 0xf1), (0xcc, 0xe3, 0xfd)];
    let x = k.clamp(0.0, 1.0) * 4.0;
    let i = (x as usize).min(3);
    let f = x - i as f32;
    let m = |a: i32, b: i32| (a as f32 + (b - a) as f32 * f) as u32;
    m(s[i].0, s[i + 1].0) << 16 | m(s[i].1, s[i + 1].1) << 8 | m(s[i].2, s[i + 1].2)
}

impl Memory {
    pub fn new(elf: &Elf) -> Memory {
        let end = elf.segs.iter().filter(|s| s.0 >> 28 == 1).map(|s| s.0 - 0x1000_0000 + s.1.len() as u32).max().unwrap_or(0) as usize;
        let mut flash = vec![0xff; (end + 15) & !15];
        for (a, d) in elf.segs.iter().filter(|s| s.0 >> 28 == 1) { let o = (a - 0x1000_0000) as usize; flash[o..o + d.len()].copy_from_slice(d) }
        let names = include_str!("registers.txt").lines().filter(|l| !l.starts_with('#')).filter_map(|l| { let (a, n) = l.split_once(' ')?; Some((u32::from_str_radix(a, 16).ok()?, n)) }).collect();
        Memory {
            space: Space::Sram, activity: false, selected: None, scroll: UniformListScrollHandle::new(), old: Default::default(), heat: vec![0.0; 0x82000 / BLOCK], map: None, area: Default::default(), pointer: None, fresh: None,
            regs_old: Default::default(), flash: Arc::new(flash), names,
        }
    }

    pub fn update(&mut self, snap: &Snapshot, visible: bool) -> Option<Arc<RenderImage>> {
        if snap.ram.is_empty() { return None }
        if self.old.len() == snap.ram.len() {
            for ((h, a), b) in self.heat.iter_mut().zip(self.old.chunks(BLOCK)).zip(snap.ram.chunks(BLOCK)) { *h = if a != b { 1.0 } else { *h * 0.9 } }
        }
        if self.old != snap.ram { self.fresh = Some(std::mem::replace(&mut self.old, snap.ram.clone())) }
        self.regs_old = snap.regs.clone();
        if !visible { return None }
        let n = snap.ram.len() as u32;
        let rows = n.div_ceil(ROW);
        let mut px = vec![PANEL; (ROW * rows) as usize];
        if self.activity {
            for (i, p) in px.iter_mut().enumerate().take(n as usize) { *p = ramp(self.heat[i / BLOCK].powf(1.5)) }
        } else {
            // every byte as the RGB332 pixel it would be
            for (p, b) in px.iter_mut().zip(snap.ram.iter()) {
                let v = *b as u32;
                *p = ((v >> 5) * 255 / 7) << 16 | ((v >> 2 & 7) * 255 / 7) << 8 | (v & 3) * 85;
            }
        }
        self.map.replace(picture(ROW, rows, &px))
    }

    pub fn len(&self, snap: &Snapshot) -> usize {
        match self.space { Space::Sram => snap.ram.len() / 16, Space::Flash => self.flash.len() / 16, Space::Registers => snap.regs.len() }
    }

    pub fn jump(&mut self, a: u32, len: u32) {
        self.space = if a >> 28 == 1 { Space::Flash } else { Space::Sram };
        self.selected = Some((a, len));
        self.scroll.scroll_to_item(((a & 0x0fff_ffff) / 16) as usize, ScrollStrategy::Top);
    }

    /// Address shown at a point of the map.
    pub fn address_at(&self, p: Point<Pixels>) -> Option<u32> {
        let b = self.area.get();
        if !b.contains(&p) { return None }
        let (fx, fy) = ((p.x - b.origin.x) / b.size.width, (p.y - b.origin.y) / b.size.height);
        let a = (fy * 0x82000u32.div_ceil(ROW) as f32) as u32 * ROW + (fx * ROW as f32) as u32;
        (a < 0x82000).then_some(RAM + a)
    }

    /// Hex rows for the list.
    pub fn rows(&self, snap: &Snapshot, range: std::ops::Range<usize>) -> Vec<Div> {
        let line = || div().font_family(MONO).text_size(px(12.)).h(px(18.)).px_3().whitespace_nowrap();
        if self.space == Space::Registers {
            return range.filter_map(|i| snap.regs.get(i)).map(|(a, v)| {
                let name = self.names.binary_search_by_key(a, |n| n.0).map_or("", |i| self.names[i].1);
                line().flex().child(div().w(px(90.)).text_color(rgb(DIM)).child(format!("{:08X}", a))).child(div().w(px(250.)).truncate().child(name)).child(div().w(px(90.)).child(format!("{:08X}", v)))
                    .child(div().text_color(rgb(FAINT)).child(format!("{}", v)))
            }).collect();
        }
        let (data, base) = if self.space == Space::Sram { (&snap.ram, RAM) } else { (&self.flash, 0x1000_0000) };
        range.map(|i| {
            let o = i * 16;
            let Some(d) = data.get(o..o + 16) else { return line() };
            let a = base + o as u32;
            let mut s = format!("{:08X}  ", a);
            let mut marks = vec![(0..8, HighlightStyle { color: Some(rgb(DIM).into()), ..Default::default() })];
            let was = self.fresh.as_ref().filter(|_| base == RAM).and_then(|f| f.get(o..o + 16));
            for (k, b) in d.iter().enumerate() {
                let from = s.len();
                s += &format!("{:02X}", b);
                // bytes that just changed; zero is dimmed so that content stands out
                if was.map_or(false, |w| w[k] != *b) { marks.push((from..s.len(), HighlightStyle { color: Some(rgb(0x111111).into()), background_color: Some(rgb(0xfbb315).into()), ..Default::default() })) }
                else if *b == 0 { marks.push((from..s.len(), HighlightStyle { color: Some(rgb(FAINT).into()), ..Default::default() })) }
                s += if k == 7 { "  " } else { " " };
            }
            s += " ";
            s.extend(d.iter().map(|b| if (32..127).contains(b) { *b as char } else { '·' }));
            let on = self.selected.map_or(false, |(at, n)| a + 16 > at && a < at + n);
            line().when(on, |d| d.bg(rgb(0x20303f))).child(StyledText::new(s).with_highlights(marks))
        }).collect()
    }

    pub fn map_canvas(&self, regions: &[Region]) -> impl IntoElement {
        let (img, sel) = (self.map.clone(), self.selected.filter(|s| s.0 >> 28 == 2));
        let frames: Vec<Region> = regions.iter().filter(|r| r.len >= 4096).cloned().collect();
        let (area, at) = (self.area.clone(), self.pointer.and_then(|p| Some((p, self.address_at(p)?))));
        let name = at.and_then(|(_, a)| regions.iter().filter(|r| a >= r.at && a < r.at + r.len).max_by_key(|r| r.depth)).map(|r| r.name.clone());
        canvas(move |b, _, _| area.set(b), move |b, _, w, cx| {
            let Some(i) = img else { return };
            let rows = 0x82000u32.div_ceil(ROW);
            let s = Bounds { origin: b.origin, size: b.size };
            let _ = w.paint_image(s, s, Corners::default(), i, 0, false);
            let y_of = |a: u32| s.origin.y + s.size.height * ((a - RAM) as f32 / ROW as f32 / rows as f32);
            for r in &frames { w.paint_quad(fill(rect(s.origin.x, y_of(r.at), s.size.width, px(1.)), alpha(TEXT, 0.35))) }
            if let Some((a, n)) = sel {
                let (y0, y1) = (y_of(a), y_of(a + n));
                w.paint_quad(outline(rect(s.origin.x, y0, s.size.width, (y1 - y0).max(px(3.))), rgb(WARN), BorderStyle::Solid));
            }
            if let Some((p, a)) = at {
                let t = format!("{:08X}  {}", a, name.as_deref().unwrap_or("not used"));
                let n = text_width(w, &t, 12., ".SystemUIFont") + px(16.);
                let x = (p.x + px(10.)).min(b.origin.x + b.size.width - n);
                let y = if p.y - b.origin.y > px(30.) { p.y - px(28.) } else { p.y + px(12.) };
                w.paint_quad(quad(rect(x, y, n, px(20.)), px(3.), rgb(0x333333), px(0.), transparent_black(), BorderStyle::default()));
                text(w, cx, x + px(8.), y + px(2.), t, 12., TEXT);
            }
        }).size_full()
    }
}

/// The parts of SRAM worth telling apart, from the firmware's own symbols and
/// the pointers it holds right now.
pub fn regions(snap: &Snapshot, elf: &Elf) -> Vec<Region> {
    let word = |n: &str| elf.by_name.get(n).and_then(|a| { let o = a.wrapping_sub(RAM) as usize; snap.ram.get(o..o + 4) }).map_or(0, |b| u32::from_le_bytes(b.try_into().unwrap()));
    let obj = |n: &str| elf.objs.iter().find(|o| o.2 == n).map(|o| (o.0, o.1));
    let mut v = vec![];
    let mut add = |name: &str, at: u32, len: u32, depth: u8| if at >> 28 == 2 && len > 0 && at + len <= RAM + 0x82000 { v.push(Region { name: name.into(), at, len, depth }) };
    let data_end = elf.by_name.get("__bss_start__").copied().unwrap_or(RAM);
    add("Code and data copied from flash", RAM, data_end - RAM, 0);
    if let Some((a, n)) = obj("s_ring") { add("SPI receive buffer", a, n, 0) }
    if let Some((a, n)) = obj("_arena_backing") { add("Graphics memory", a, n, 0) }
    let size = word("g_fb_size");
    let (f, b) = (word("g_fb_front"), word("g_fb_back"));
    add("Frame on screen", f, size, 1);
    if b != f { add("Frame being drawn", b, size, 1) }
    add("Sprite memory (VRAM)", word("g_vram"), word("g_vram_size"), 1);
    if let Some((a, n)) = obj("s_blocks") { add("Video DMA list", a, n, 0) }
    if let Some((a, _)) = obj("s_blocks").map(|(a, n)| (a + n, 0)) { let e = elf.by_name.get("__bss_end__").copied().unwrap_or(a); if e > a { add("Variables", a, e - a, 0) } }
    add("Stack, core 1", RAM + 0x80000, 0x1000, 0);
    add("Stack, core 0", RAM + 0x81000, 0x1000, 0);
    v.sort_by_key(|r| (r.at, r.depth));
    v
}

impl Viewer {
    pub fn memory_panel(&mut self, cx: &mut Context<Self>) -> impl IntoElement {
        let regions = regions(&self.snap, &self.session.elf);
        let space = self.memory.space;
        let n = self.memory.len(&self.snap);
        let list = |s: Space, name: &'static str, cx: &mut Context<Self>| button(name, name, space == s).on_click(cx.listener(move |v, _, _, cx| { v.memory.space = s; v.memory.selected = None; cx.notify() }));
        div().flex().flex_col().size_full().gap_2()
            .child(div().flex().gap_3().h(relative(0.46)).min_h(px(170.))
                .child(div().flex().flex_col().flex_1().min_w_0()
                    .child(div().flex().items_center().justify_between().pb_1()
                        .child(heading("All 520 KB of SRAM, 640 bytes per line"))
                        .child(div().flex().gap_1()
                            .child(button("content", "Content", !self.memory.activity).on_click(cx.listener(|v, _, _, cx| { v.memory.activity = false; v.redraw_memory(cx) })))
                            .child(button("activity", "Writes", self.memory.activity).on_click(cx.listener(|v, _, _, cx| { v.memory.activity = true; v.redraw_memory(cx) })))))
                    .child(div().id("map").flex_1().min_h_0().cursor_pointer().child(self.memory.map_canvas(&regions))
                        .on_mouse_move(cx.listener(|v, e: &MouseMoveEvent, _, cx| { v.memory.pointer = Some(e.position); cx.notify() }))
                        .on_hover(cx.listener(|v, on: &bool, _, cx| if !on { v.memory.pointer = None; cx.notify() }))
                        .on_click(cx.listener(|v, e: &ClickEvent, _, cx| if let Some(a) = v.memory.address_at(e.position()) { v.memory.jump(a & !15, 16); cx.notify() }))))
                .child(div().id("regions").flex().flex_col().w(px(250.)).flex_none().overflow_y_scroll()
                    .child(heading("Regions"))
                    .children(regions.into_iter().enumerate().map(|(i, r)| {
                        let on = self.memory.selected == Some((r.at, r.len));
                        let (at, len) = (r.at, r.len);
                        div().id(("region", i)).flex().justify_between().gap_2().px_2().py(px(2.)).rounded_sm().text_size(px(12.)).cursor_pointer().when(on, |d| d.bg(rgb(0x20303f))).hover(|s| s.bg(rgb(RAISED)))
                            .child(div().truncate().pl(px(r.depth as f32 * 12.0)).child(r.name)).child(div().flex_none().text_color(rgb(DIM)).child(if len >= 10240 { format!("{} KB", len / 1024) } else { format!("{} B", len) }))
                            .on_click(cx.listener(move |v, _, _, cx| { v.memory.jump(at, len); cx.notify() }))
                    }))))
            .child(div().flex().items_center().gap_1().child(list(Space::Sram, "SRAM", cx)).child(list(Space::Flash, "Flash", cx)).child(list(Space::Registers, "Registers", cx))
                .child(div().pl_3().text_size(px(11.)).text_color(rgb(DIM)).child(if space == Space::Sram { "Marked bytes changed since the last update" } else { "" })))
            .child(div().flex_1().min_h_0().bg(rgb(BG)).rounded_sm()
                .child(uniform_list("hex", n, cx.processor(|v: &mut Viewer, range, _, _| v.memory.rows(&v.snap, range))).track_scroll(&self.memory.scroll).size_full()))
    }
}
