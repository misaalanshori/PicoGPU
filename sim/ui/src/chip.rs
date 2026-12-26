//! State of the chip: both cores, DMA, PIO, HSTX and the flash cache.

use crate::theme::*;
use crate::Viewer;
use gpui::{prelude::*, *};
use rp2350::session::{CpuView, Snapshot};

fn irq_name(i: usize) -> String {
    match i { 0..=3 => format!("Timer alarm {}", i), 10..=13 => format!("DMA {}", i - 10), 14 => "USB".into(), 15..=20 => format!("PIO{} line {}", (i - 15) / 2, (i - 15) % 2), 21 => "GPIO".into(), 46..=51 => format!("Software {}", i - 46), 25 => "Core FIFO".into(), 26 => "Doorbell".into(), n => format!("IRQ {}", n) }
}

/// Horizontal share bar with its label and one number.
fn share(label: String, v: f64, color: u32) -> Div {
    div().flex().items_center().gap_2().text_size(px(12.)).py(px(1.))
        .child(div().w(px(178.)).flex_none().truncate().font_family(MONO).text_size(px(11.)).child(label))
        .child(div().flex_1().h(px(8.)).child(div().h_full().w(relative(v.clamp(0.0, 1.0) as f32)).rounded_r(px(3.)).bg(rgb(color))))
        .child(div().w(px(34.)).flex_none().text_right().text_color(rgb(DIM)).child(format!("{:.0}%", v * 100.0)))
}

fn core(i: usize, c: &CpuView, mhz: f64) -> impl IntoElement {
    let color = if c.state == "fault" { BAD } else if c.state.starts_with("sleep") || c.state.starts_with("held") { FAINT } else { GOOD };
    let series = if i == 0 { BLUE } else { ORANGE };
    let reg = |n: &str, v: u32| div().w(px(116.)).child(format!("{:<4}{:08X}", n, v));
    let top = if i == 0 { 0x2008_2000u32 } else { 0x2008_1000 };
    div().flex().flex_col().flex_1().min_w_0().gap_2()
        .child(div().flex().items_center().gap_3().child(div().text_size(px(14.)).font_weight(FontWeight::SEMIBOLD).child(format!("Core {}", i))).child(state(color, c.state)))
        .child(div().flex().flex_wrap().gap_x_6().gap_y_1()
            .child(stat("Load", format!("{:.0}%", c.load * 100.0))).child(stat("Instructions", count(c.instrs))).child(stat("Clock", format!("{:.0} MHz", mhz)))
            .child(stat("Stack used", if c.sp_min == !0 { "–".into() } else { format!("{} B", top.saturating_sub(c.sp_min)) })))
        .child(div().text_size(px(12.)).child(div().truncate().font_family(MONO).child(format!("at {}", c.at))))
        .child(div().flex().flex_wrap().font_family(MONO).text_size(px(11.)).text_color(rgb(0xc8c8c8))
            .children((0..13).map(|k| reg(&format!("R{}", k), c.r[k]))).child(reg("SP", c.r[13])).child(reg("LR", c.r[14])).child(reg("PC", c.r[15])).child(reg("PSR", c.xpsr)).child(reg("SP2", c.other_sp)))
        .child(div().flex().flex_col().child(heading("Where the time goes")).children(c.hot.iter().take(7).map(|(n, v)| share(n.clone(), *v, series))))
        .child(div().flex().flex_col().child(heading("Interrupts"))
            .child(row(vec![(110., "Source".into()), (64., "Count".into()), (74., "Average".into()), (80., "Longest".into())], DIM))
            .children(c.irq.iter().map(|q| row(vec![(110., irq_name(q.irq).into()), (64., count(q.count).into()), (74., format!("{:.2} µs", q.mean_us).into()), (80., format!("{:.2} µs", q.max_us).into())], TEXT))))
}

/// PIO instruction in the assembler's notation.
pub fn pio_text(i: u16) -> String {
    let i = i as u32;
    let n = i & 31;
    let cnt = if n == 0 { 32 } else { n };
    match i >> 13 {
        0 => format!("jmp {}{}", ["", "!x, ", "x--, ", "!y, ", "y--, ", "x!=y, ", "pin, ", "!osre, "][(i >> 5 & 7) as usize], n),
        1 => format!("wait {} {} {}", i >> 7 & 1, ["gpio", "pin", "irq", "jmppin"][(i >> 5 & 3) as usize], n),
        2 => format!("in {}, {}", ["pins", "x", "y", "null", "?", "?", "isr", "osr"][(i >> 5 & 7) as usize], cnt),
        3 => format!("out {}, {}", ["pins", "x", "y", "null", "pindirs", "pc", "isr", "exec"][(i >> 5 & 7) as usize], cnt),
        4 if i & 0x10 != 0 => "mov rxfifo".into(),
        4 => format!("{}{}{}", if i & 0x80 != 0 { "pull" } else { "push" }, if i & 0x40 != 0 { if i & 0x80 != 0 { " ifempty" } else { " iffull" } } else { "" }, if i & 0x20 != 0 { " block" } else { " noblock" }),
        5 => format!("mov {}, {}{}", ["pins", "x", "y", "pindirs", "exec", "pc", "isr", "osr"][(i >> 5 & 7) as usize], ["", "~", "::", "?"][(i >> 3 & 3) as usize], ["pins", "x", "y", "null", "?", "status", "isr", "osr"][(i & 7) as usize]),
        6 => format!("irq {} {}", if i & 0x40 != 0 { "clear" } else if i & 0x20 != 0 { "wait" } else { "set" }, n & 7),
        _ => format!("set {}, {}", ["pins", "x", "y", "?", "pindirs", "?", "?", "?"][(i >> 5 & 7) as usize], n),
    }
}

fn target(a: u32) -> String {
    match a >> 20 { 0x200 => format!("SRAM {:05X}", a & 0xf_ffff), 0x500 => format!("DMA ch {}", (a & 0xfff) >> 6), 0x502..=0x504 => format!("PIO{} FIFO", (a >> 20) - 0x502), 0x506 => "HSTX FIFO".into(), _ => format!("{:08X}", a) }
}

impl Viewer {
    pub fn cores_panel(&self) -> impl IntoElement {
        let s = &self.snap;
        div().id("cores").flex().gap_6().size_full().overflow_y_scroll().child(core(0, &s.cpu[0], s.sys_mhz)).child(core(1, &s.cpu[1], s.sys_mhz))
    }

    pub fn blocks_panel(&self) -> impl IntoElement {
        let s: &Snapshot = &self.snap;
        let treq = |c: u32| match c >> 17 & 63 { 0x3f => "none".to_string(), 52 => "HSTX".into(), q @ 0..=23 => format!("PIO{} {}{}", q / 8, if q & 4 == 0 { "TX" } else { "RX" }, q & 3), q => q.to_string() };
        let cells: Div = div().flex().gap(px(3.)).children((0..8).map(|i| div().w(px(26.)).h(px(18.)).rounded_sm().bg(rgb(if i < s.video.fifo { BLUE } else { RAISED }))));
        let hit = |x: (u64, u64)| if x.0 + x.1 == 0 { "–".to_string() } else { format!("{:.2}%", x.0 as f64 * 100.0 / (x.0 + x.1) as f64) };
        let used: Vec<_> = s.dma.iter().filter(|c| c.triggers > 0 || c.busy).collect();
        div().id("blocks").flex().flex_col().gap_4().size_full().overflow_y_scroll()
            .child(div().flex().flex_col().child(heading("DMA channels in use"))
                .child(row(vec![(28., "Ch".into()), (88., "State".into()), (110., "Reads".into()), (110., "Writes".into()), (72., "Left".into()), (74., "Paced by".into()), (74., "Then".into()), (80., "Transfers".into())], DIM))
                .children(used.iter().map(|c| {
                    let chain = c.ctrl >> 13 & 15;
                    let left = if c.count >= 0x0fff_ff00 { "endless".into() } else { c.count.to_string() };
                    row(vec![(28., c.ch.to_string().into()), (88., if c.busy { "active".into() } else { "idle".into() }), (110., target(c.read).into()), (110., target(c.write).into()), (72., left.into()), (74., treq(c.ctrl).into()),
                        (74., if chain as usize == c.ch { "stop".into() } else { format!("start {}", chain).into() }), (80., count(c.xfers).into())], TEXT)
                })))
            .child(div().flex().flex_col().child(heading("PIO state machines"))
                .child(row(vec![(70., "Machine".into()), (88., "State".into()), (150., "Instruction".into()), (60., "PC".into()), (90., "TX FIFO".into()), (90., "RX FIFO".into()), (90., "Words in".into())], DIM))
                .children(s.sm.iter().filter(|m| m.en || m.pushes > 0).map(|m| row(vec![(70., format!("PIO{} {}", m.pio, m.sm).into()), (88., if !m.en { "off".into() } else if m.stalled { "waiting".into() } else { "running".into() }), (150., pio_text(m.ins).into()),
                    (60., m.pc.to_string().into()), (90., m.tx.to_string().into()), (90., m.rx.to_string().into()), (90., count(m.pushes).into())], TEXT))))
            .child(div().flex().flex_col().gap_1().child(heading("HSTX output FIFO, 8 words")).child(cells)
                .child(div().flex().gap_6().pt_1().child(stat("Words sent", count(s.video.words))).child(stat("Clock", format!("{:.0} MHz", s.hstx_mhz))).child(stat("Rated for", "150 MHz"))))
            .child(div().flex().flex_col().child(heading("Flash cache, 16 KB"))
                .child(div().flex().gap_6().child(stat("Hits, core 0", hit(s.xip[0]))).child(stat("Hits, core 1", hit(s.xip[1]))).child(stat("Misses, core 0", count(s.xip[0].1))).child(stat("Misses, core 1", count(s.xip[1].1)))))
    }
}
