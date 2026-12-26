//! PicoGPU viewer: runs the real firmware on the simulated chip and shows the
//! picture on the monitor, the wires, memory and the state of the chip, live.

mod chip;
mod display;
mod eye;
mod memory;
mod perf;
mod signals;
#[cfg(feature = "shots")]
mod shots;
mod theme;

use gpui::{prelude::*, *};
use rp2350::session::{Cmd, Config, EyeShot, Session, Snapshot};
use signals::{describe, Signals};
use std::sync::Arc;
use std::time::Duration;
use theme::*;

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Side { Memory, Cores, Blocks, Eye }
#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Bottom { Signals, Packets, Graphs, Serial, Host, Events }

pub struct Viewer {
    pub session: Session,
    pub snap: Arc<Snapshot>,
    seq: u64,
    screen: Option<Arc<RenderImage>>,
    screen_t: Option<u64>,
    side: Side,
    bottom: Bottom,
    signals: Signals,
    pub memory: memory::Memory,
    pub eye: Option<Arc<EyeShot>>,
    pub eye_img: Vec<Arc<RenderImage>>,
    pub eye_wait: bool,
    pub perf_cursor: Option<Point<Pixels>>,
    speed: f64,
    log: UniformListScrollHandle,
    lines: Vec<(Option<u64>, SharedString)>,
    focus: FocusHandle,
}

/// Upper limits; how fast it really gets depends on this PC.
const SPEEDS: [(&str, f64); 4] = [("Real time", 1.0), ("1/10", 0.1), ("1/100", 0.01), ("1/1000", 0.001)];
const LINE: u64 = 31_746_000_000; // one line of 640x480p60, fs
const WIRE_CHOICES: [(&str, Option<f64>); 4] = [("Ideal", None), ("10 cm", Some(10.0)), ("20 cm", Some(20.0)), ("30 cm", Some(30.0))];

impl Viewer {
    pub fn new(cfg: Config, w: &mut Window, cx: &mut Context<Self>) -> Viewer {
        let session = Session::start(cfg);
        cx.spawn_in(w, async move |this, cx| loop {
            cx.background_executor().timer(Duration::from_millis(16)).await;
            if this.update_in(cx, |v, w, cx| v.refresh(w, cx)).is_err() { break }
        }).detach();
        let focus = cx.focus_handle();
        focus.focus(w, cx);
        Viewer {
            memory: memory::Memory::new(&session.elf), snap: session.snapshot(), session, seq: 0, screen: None, screen_t: None, side: Side::Memory, bottom: Bottom::Signals, signals: Signals::new(),
            eye: None, eye_img: vec![], eye_wait: false, perf_cursor: None, speed: 1.0, log: UniformListScrollHandle::new(), lines: vec![], focus,
        }
    }

    /// Take over the newest state of the simulation.
    pub fn refresh(&mut self, w: &mut Window, cx: &mut Context<Self>) {
        let seq = self.session.seq();
        if seq == self.seq { return }
        self.seq = seq;
        self.snap = self.session.snapshot();
        if let Some(i) = &self.snap.image {
            if self.screen_t != Some(i.t) {
                self.screen_t = Some(i.t);
                if let Some(old) = self.screen.replace(display::picture(i.w, i.h, &i.px)) { let _ = w.drop_image(old); }
            }
        }
        if let Some(old) = self.memory.update(&self.snap, self.side == Side::Memory) { let _ = w.drop_image(old); }
        let eye = self.session.eye();
        if eye.as_ref().map(|e| e.fs) != self.eye.as_ref().map(|e| e.fs) {
            self.eye_wait = false;
            self.eye_img = eye.iter().flat_map(|e| e.density.iter().map(eye::draw)).collect();
            self.eye = eye;
        }
        self.update_lines();
        cx.notify();
    }

    fn redraw_memory(&mut self, cx: &mut Context<Self>) { self.memory.update(&self.snap.clone(), true); cx.notify() }

    /// Text of the visible log; keeps the end in view while it grows.
    fn update_lines(&mut self) {
        let s = &self.snap;
        let (n, end) = (self.lines.len(), self.log.is_scrolled_to_end().unwrap_or(true));
        self.lines = match self.bottom {
            Bottom::Serial => s.usb_log.lines().map(|l| (None, l.trim_end().to_string().into())).collect(),
            Bottom::Host => s.host_log.iter().map(|(t, l)| (Some(*t), l.clone().into())).collect(),
            Bottom::Events => s.events.iter().map(|(t, l)| (Some(*t), l.clone().into())).collect(),
            _ => return,
        };
        if self.lines.len() != n && (end || n == 0) { self.log.scroll_to_bottom() }
    }

    pub fn set_side(&mut self, s: Side) { self.side = s; if s == Side::Memory { self.memory.update(&self.snap.clone(), true); } }
    pub fn set_bottom(&mut self, b: Bottom) { self.bottom = b; self.lines.clear(); self.update_lines() }

    fn toggle_run(&mut self) { self.session.send(if self.snap.paused { Cmd::Run } else { Cmd::Pause }) }

    fn key(&mut self, e: &KeyDownEvent, _: &mut Window, cx: &mut Context<Self>) {
        match e.keystroke.key.as_str() {
            "space" => self.toggle_run(),
            "l" => self.session.send(Cmd::Step(LINE)),
            "f" => self.session.send(Cmd::Step(LINE * 525)),
            "left" => self.signals.step(&self.snap.clone(), false),
            "right" => self.signals.step(&self.snap.clone(), true),
            "=" | "+" => self.signals.zoom(0.5, None, self.snap.fs),
            "-" => self.signals.zoom(2.0, None, self.snap.fs),
            "end" => self.signals.follow = true,
            _ => return,
        }
        cx.notify();
    }

    fn toolbar(&self, cx: &mut Context<Self>) -> impl IntoElement {
        let s = &self.snap;
        let names = self.session.scenes.lock().unwrap().clone();
        let n = names.len().max(1);
        let name: SharedString = names.get(s.scene).cloned().unwrap_or_else(|| "starting…".into()).into();
        let send = |id: &'static str, label: &'static str, c: Cmd, cx: &mut Context<Self>| button(id, label, false).on_click(cx.listener(move |v, _, _, _| v.session.send(c.clone())));
        let group = |label: &'static str| div().flex().flex_none().items_center().gap_1().child(div().pr_1().text_size(px(11.)).text_color(rgb(DIM)).child(label));
        div().flex().flex_wrap().items_center().gap_x_5().gap_y_1().px_3().py_2().bg(rgb(PANEL)).border_b_1().border_color(rgb(theme::LINE))
            .child(group("").child(button("run", if s.paused { "Run" } else { "Pause" }, false).on_click(cx.listener(|v, _, _, cx| { v.toggle_run(); cx.notify() })))
                .child(send("line", "1 line", Cmd::Step(LINE), cx)).child(send("frame", "1 frame", Cmd::Step(LINE * 525), cx)))
            .child(group("Speed").children(SPEEDS.iter().map(|(l, x)| { let x = *x; button(*l, *l, self.speed == x).on_click(cx.listener(move |v, _, _, cx| { v.speed = x; v.session.send(Cmd::Speed(x)); cx.notify() })) })))
            .child(group("Scene").child(button("prev", "‹", false).on_click(cx.listener(move |v, _, _, _| { let k = (v.snap.scene + n - 1) % n; v.session.send(Cmd::Scene(k)) })))
                .child(div().w(px(136.)).text_size(px(12.)).text_center().truncate().child(name))
                .child(button("next", "›", false).on_click(cx.listener(move |v, _, _, _| { let k = (v.snap.scene + 1) % n; v.session.send(Cmd::Scene(k)) })))
                .child(button("hold", "Stay", s.hold).on_click(cx.listener(|v, _, _, _| v.session.send(Cmd::Hold(!v.snap.hold))))))
            .child(group("Wires").children(WIRE_CHOICES.iter().map(|(l, x)| { let x = *x; button(*l, *l, s.wires_cm == x).on_click(cx.listener(move |v, _, _, _| v.session.send(Cmd::Wires(x)))) })))
            .child(group("").child(send("reset", "Reset pin", Cmd::ResetPin, cx)).child(send("power", "Power cycle", Cmd::PowerCycle, cx)).child(button("serial", "USB serial", s.serial).on_click(cx.listener(|v, _, _, _| v.session.send(Cmd::Serial(!v.snap.serial))))))
    }

    fn status(&self) -> impl IntoElement {
        let s = &self.snap;
        let health = if s.fault.is_some() { state(BAD, "firmware crashed") } else if s.fs == 0 { state(FAINT, "starting") } else if s.paused { state(WARN, "paused") } else { state(GOOD, "running") };
        let speed = if s.paused || s.fs == 0 { String::new() } else { format!("{:.0}% of real time", s.speed * 100.0) };
        div().flex().flex_none().items_center().gap_4().text_size(px(12.)).child(div().text_color(rgb(DIM)).child(speed)).child(health).child(div().w(px(92.)).text_right().child(format!("{:.3} ms", s.fs as f64 / 1e12)))
    }

    fn tabs<T: Copy + PartialEq + std::fmt::Debug + 'static>(&self, now: T, all: &[(T, &'static str)], set: fn(&mut Viewer, T), cx: &mut Context<Self>) -> Div {
        div().flex().gap_1().children(all.iter().map(|(t, l)| { let t = *t; button(*l, *l, now == t).on_click(cx.listener(move |v, _, _, cx| { set(v, t); cx.notify() })) }))
    }

    fn signals_panel(&self, cx: &mut Context<Self>) -> impl IntoElement {
        let s = &self.signals;
        let act = |id: &'static str, l: &'static str, on: bool, f: fn(&mut Viewer), cx: &mut Context<Self>| button(id, l, on).on_click(cx.listener(move |v, _, _, cx| { f(v); cx.notify() }));
        let bar = div().flex().items_center().gap_1()
            .child(act("follow", "Follow", s.follow, |v| v.signals.follow = !v.signals.follow, cx))
            .child(act("in", "Zoom in", false, |v| v.signals.zoom(0.5, None, v.snap.fs), cx)).child(act("out", "Zoom out", false, |v| v.signals.zoom(2.0, None, v.snap.fs), cx))
            .child(act("pp", "‹ Packet", false, |v| { let s = v.snap.clone(); v.signals.step(&s, false) }, cx)).child(act("np", "Packet ›", false, |v| { let s = v.snap.clone(); v.signals.step(&s, true) }, cx))
            .when(self.snap.wire.is_some(), |d| d.child(act("analog", "Voltages", s.analog, |v| v.signals.analog = !v.signals.analog, cx)))
            .child(div().flex().gap_4().pl_4().child(state(BLUE, "driven by the ESP32")).child(state(ORANGE, "driven by the GPU")))
            .child(div().flex_1()).child(div().text_size(px(11.)).text_color(rgb(DIM)).child("Wheel zooms, drag moves, click sets a reference for the time difference"));
        div().flex().flex_col().size_full().gap_1().child(bar)
            .child(div().id("wave").flex_1().min_h_0().child(s.canvas(&self.snap))
                .on_scroll(cx.listener(|v, e: &ScrollEvent, _, cx| { v.signals.scroll(e, v.snap.fs); cx.notify() }))
                .on_mouse_down(MouseButton::Left, cx.listener(|v, e: &MouseDownEvent, _, _| v.signals.press(e.position, v.snap.fs)))
                .on_mouse_up(MouseButton::Left, cx.listener(|v, e: &MouseUpEvent, _, cx| { v.signals.release(e.position, v.snap.fs); cx.notify() }))
                .on_mouse_move(cx.listener(|v, e: &MouseMoveEvent, _, cx| { v.signals.moved(e.position, e.pressed_button == Some(MouseButton::Left), v.snap.fs); cx.notify() })))
    }

    fn packets_panel(&self, cx: &mut Context<Self>) -> impl IntoElement {
        let n = self.snap.transfers.len();
        let cols = |c: [String; 6], color: u32| { let [a, b, d, e, f, g] = c; row(vec![(110., a.into()), (80., b.into()), (60., d.into()), (230., e.into()), (90., f.into()), (300., g.into())], color) };
        div().flex().flex_col().size_full()
            .child(cols(["Time".into(), "Length".into(), "Bytes".into(), "Content".into(), "Checksum".into(), format!("First bytes; {} transfers so far, newest first. Click one to see it on the wires.", self.snap.transfers_seen)], DIM))
            .child(uniform_list("packets", n, cx.processor(move |v: &mut Viewer, range: std::ops::Range<usize>, _, cx| {
                let t = v.snap.transfers.clone();
                range.filter_map(|i| t.len().checked_sub(i + 1).and_then(|k| t.get(k)).map(|x| (i, x.clone()))).map(|(i, x)| {
                    let bad = x.commands.iter().any(|c| !c.crc_ok) || x.reply.as_ref().map_or(false, |r| !r.2);
                    let sum = if x.commands.is_empty() && x.reply.is_none() { "–" } else if bad { "wrong" } else { "ok" };
                    let src = if x.commands.is_empty() { &x.miso } else { &x.mosi };
                    let hex = src.iter().take(40).map(|b| format!("{:02X}", b)).collect::<Vec<_>>().join(" ");
                    let (t0, t1) = (x.t0, x.t1);
                    div().id(i).h(px(19.)).cursor_pointer().hover(|s| s.bg(rgb(RAISED)))
                        .child(cols([format!("{:.4} ms", x.t0 as f64 / 1e12), theme::time(x.t1 - x.t0), x.bytes.to_string(), describe(&x), sum.into(), hex], if bad { WARN } else { TEXT }))
                        .on_click(cx.listener(move |v, _, _, cx| { v.signals.show(t0, t1); v.set_bottom(Bottom::Signals); cx.notify() }))
                }).collect()
            })).flex_1().min_h_0())
    }

    fn log_panel(&self, cx: &mut Context<Self>) -> impl IntoElement {
        let empty = match self.bottom { Bottom::Serial => "Nothing received on the USB serial port.", Bottom::Host => "The ESP32 has not printed anything yet.", _ => "No events yet." };
        div().flex().flex_col().size_full().when(self.lines.is_empty(), |d| d.child(div().text_size(px(12.)).text_color(rgb(DIM)).child(empty)))
            .child(uniform_list("log", self.lines.len(), cx.processor(|v: &mut Viewer, range: std::ops::Range<usize>, _, _| {
                range.filter_map(|i| v.lines.get(i)).map(|(t, l)| div().flex().h(px(18.)).font_family(MONO).text_size(px(12.)).whitespace_nowrap()
                    .when_some(*t, |d, t| d.child(div().w(px(120.)).flex_none().text_color(rgb(DIM)).child(format!("{:.3} ms", t as f64 / 1e12)))).child(l.clone())).collect()
            })).track_scroll(&self.log).flex_1().min_h_0())
    }
}

impl Focusable for Viewer { fn focus_handle(&self, _: &App) -> FocusHandle { self.focus.clone() } }

impl Render for Viewer {
    fn render(&mut self, _w: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let panel = || div().bg(rgb(PANEL)).border_1().border_color(rgb(theme::LINE)).rounded_md().p_3().overflow_hidden();
        let snap = self.snap.clone();
        let side = match self.side {
            Side::Memory => self.memory_panel(cx).into_any_element(),
            Side::Cores => self.cores_panel().into_any_element(),
            Side::Blocks => self.blocks_panel().into_any_element(),
            Side::Eye => self.eye_panel(cx).into_any_element(),
        };
        let bottom = match self.bottom {
            Bottom::Signals => self.signals_panel(cx).into_any_element(),
            Bottom::Packets => self.packets_panel(cx).into_any_element(),
            Bottom::Graphs => self.perf_panel(cx).into_any_element(),
            _ => self.log_panel(cx).into_any_element(),
        };
        let v = &snap.video;
        let lock = if v.locked { state(GOOD, "picture stable") } else if snap.fs == 0 { state(FAINT, "off") } else { state(WARN, "no signal") };
        div().flex().flex_col().size_full().bg(rgb(BG)).text_color(rgb(TEXT)).font_family(".SystemUIFont").track_focus(&self.focus).on_key_down(cx.listener(Self::key))
            .child(self.toolbar(cx))
            .when_some(snap.fault.clone(), |d, f| d.child(div().px_3().py_2().bg(rgb(0x3a1717)).font_family(MONO).text_size(px(11.)).max_h(px(90.)).overflow_hidden().child(f)))
            .child(div().flex().flex_1().min_h_0().gap_2().p_2().pb_0()
                .child(panel().flex().flex_col().gap_2().flex_1().min_w_0()
                    .child(div().flex().items_center().justify_between().child(div().text_size(px(13.)).font_weight(FontWeight::SEMIBOLD).child("HDMI monitor")).child(lock))
                    .child(div().flex_1().min_h_0().child(display::screen(&snap, self.screen.clone())))
                    .child(display::facts(&snap)))
                .child(panel().flex().flex_col().gap_2().w(relative(0.5)).flex_none()
                    .child(self.tabs(self.side, &[(Side::Memory, "Memory"), (Side::Cores, "Processors"), (Side::Blocks, "DMA, PIO, HSTX"), (Side::Eye, "HDMI eye")], Self::set_side, cx))
                    .child(div().flex_1().min_h_0().child(side))))
            .child(div().p_2().flex_none().h(px(330.)).child(panel().flex().flex_col().size_full().gap_2()
                .child(div().flex().items_center().justify_between().child(self.tabs(self.bottom, &[(Bottom::Signals, "Signals"), (Bottom::Packets, "SPI packets"), (Bottom::Graphs, "Graphs"), (Bottom::Serial, "USB serial port"), (Bottom::Host, "ESP32 log"), (Bottom::Events, "Events")], Self::set_bottom, cx)).child(self.status()))
                .child(div().flex_1().min_h_0().child(bottom))))
    }
}

fn config() -> (Config, Option<String>) {
    let sim = concat!(env!("CARGO_MANIFEST_DIR"), "/..");
    let mut c = Config { elf: format!("{sim}/../.pio/build/rp2350_fast/firmware.elf"), dll: format!("{sim}/out/demo.dll"), wires_cm: None, serial: true, seed: 1, paused: false };
    let mut shots = None;
    let mut a = std::env::args().skip(1);
    while let Some(k) = a.next() {
        let mut v = || a.next().unwrap_or_else(|| { eprintln!("{k} needs a value"); std::process::exit(2) });
        match k.as_str() {
            "--elf" => c.elf = v(),
            "--dll" => c.dll = v(),
            "--wires-cm" => c.wires_cm = v().parse().ok(),
            "--seed" => c.seed = v().parse().unwrap_or(1),
            "--paused" => c.paused = true,
            "--shots" => shots = Some(v()),
            _ => { eprintln!("usage: picogpu-viewer [--elf FILE] [--dll FILE] [--wires-cm N] [--seed N] [--paused]"); std::process::exit(2) }
        }
    }
    for f in [&c.elf, &c.dll] {
        if !std::path::Path::new(f).exists() { eprintln!("{f} is missing. `python sim/view.py` builds everything and starts the viewer."); std::process::exit(1) }
    }
    (c, shots)
}

fn main() {
    let (cfg, shots) = config();
    if let Some(dir) = shots {
        #[cfg(feature = "shots")]
        shots::run(cfg, &dir);
        #[cfg(not(feature = "shots"))]
        { let _ = dir; eprintln!("--shots needs a build with --features shots"); std::process::exit(2) }
        #[cfg(feature = "shots")]
        return;
    }
    gpui_platform::application().run(move |cx: &mut App| {
        cx.on_window_closed(|cx, _| if cx.windows().is_empty() { cx.quit() }).detach();
        let options = WindowOptions {
            window_bounds: Some(WindowBounds::Windowed(Bounds::centered(None, size(px(1560.), px(980.)), cx))),
            titlebar: Some(TitlebarOptions { title: Some("PicoGPU viewer".into()), ..Default::default() }),
            ..Default::default()
        };
        cx.open_window(options, move |w, cx| cx.new(|cx| Viewer::new(cfg, w, cx))).detach_and_log_err(cx);
        cx.activate(true);
    });
}
