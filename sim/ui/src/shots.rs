//! Runs the viewer in a window outside the visible desktop, works through its
//! panels and saves a picture of each, to check it without disturbing anybody.

use crate::{Bottom, Side, Viewer};
use gpui::*;
use rp2350::session::{Cmd, Config};
use std::time::{Duration, Instant};

struct Script { win: WindowHandle<Viewer>, dir: String }

impl Script {
    async fn wait(&self, cx: &mut AsyncApp, what: &str, limit: u64, done: impl Fn(&Viewer) -> bool) {
        let t = Instant::now();
        loop {
            cx.background_executor().timer(Duration::from_millis(30)).await;
            if self.win.update(cx, |v, _, _| done(v)).unwrap_or(false) { return println!("{:5.1} s  {}", t.elapsed().as_secs_f64(), what) }
            if t.elapsed().as_secs() > limit { println!("FAIL: {}", what); std::process::exit(1) }
        }
    }
    fn with(&self, cx: &mut AsyncApp, f: impl FnOnce(&mut Viewer)) { let _ = self.win.update(cx, |v, _, cx| { f(v); cx.notify() }); }
    /// Send input the way the window system does.
    async fn input(&self, cx: &mut AsyncApp, events: Vec<PlatformInput>) {
        let any: AnyWindowHandle = self.win.into();
        for e in events { let _ = any.update(cx, |_, w, cx| { w.dispatch_event(e, cx); }); cx.background_executor().timer(Duration::from_millis(40)).await }
    }
    async fn click(&self, cx: &mut AsyncApp, x: f32, y: f32) {
        let position = point(px(x), px(y));
        self.input(cx, vec![
            PlatformInput::MouseMove(MouseMoveEvent { position, ..Default::default() }),
            PlatformInput::MouseDown(MouseDownEvent { button: MouseButton::Left, position, click_count: 1, ..Default::default() }),
            PlatformInput::MouseUp(MouseUpEvent { button: MouseButton::Left, position, click_count: 1, ..Default::default() }),
        ]).await
    }
    fn get<T>(&self, cx: &mut AsyncApp, f: impl FnOnce(&Viewer) -> T) -> T { self.win.update(cx, |v, _, _| f(v)).expect("window") }
    fn check(&self, what: &str, ok: bool) { println!("  {}   {}", if ok { "ok" } else { "FAIL:" }, what); if !ok { std::process::exit(1) } }

    async fn save(&self, cx: &mut AsyncApp, name: &str) {
        // two frames: the first one measures, the second one uses it
        for _ in 0..2 { let _ = self.win.update(cx, |_, _, cx| cx.notify()); cx.background_executor().timer(Duration::from_millis(60)).await }
        let any: AnyWindowHandle = self.win.into();
        let img = any.update(cx, |_, w, cx| { w.draw(cx).clear(cx); w.render_to_image() }).expect("window").expect("render");
        img.save(format!("{}/{name}.png", self.dir)).expect("save");
        println!("         {name}.png, {}x{}", img.width(), img.height());
    }
}

pub fn run(cfg: Config, dir: &str) {
    std::fs::create_dir_all(dir).expect("create the output folder");
    let dir = dir.to_string();
    gpui_platform::application().run(move |cx: &mut App| {
        let options = WindowOptions {
            window_bounds: Some(WindowBounds::Windowed(Bounds { origin: point(px(-12000.), px(-12000.)), size: size(px(1560.), px(980.)) })),
            focus: false, show: true, ..Default::default()
        };
        let open = cx.open_window(options, move |w, cx| cx.new(|cx| Viewer::new(cfg, w, cx)));
        cx.spawn(async move |cx| {
            let s = Script { win: open.await.expect("open the window"), dir };
            let fs = |ms: u64| ms * 1_000_000_000_000;
            s.wait(cx, "running", 20, |v| v.snap.fs > fs(50)).await;
            s.save(cx, "00-boot").await;
            s.wait(cx, "picture", 60, |v| v.snap.video.locked && v.snap.image.is_some()).await;
            s.with(cx, |v| { v.session.send(Cmd::Scene(4)); v.session.send(Cmd::Hold(true)) });
            s.wait(cx, "scene 4", 60, |v| v.snap.host_log.iter().any(|l| l.1.contains("Entering scene 4"))).await;
            let now = s.win.update(cx, |v, _, _| v.snap.fs).unwrap();
            s.wait(cx, "half a second of it", 60, |v| v.snap.fs > now + fs(500)).await;
            s.save(cx, "01-running").await;
            s.with(cx, |v| { v.set_side(Side::Cores); v.set_bottom(Bottom::Packets) });
            s.save(cx, "02-cores-packets").await;
            s.with(cx, |v| { v.set_side(Side::Blocks); v.set_bottom(Bottom::Graphs) });
            s.save(cx, "03-blocks-graphs").await;
            s.with(cx, |v| { v.set_side(Side::Eye); v.eye_wait = true; v.session.send(Cmd::Eye); v.set_bottom(Bottom::Host) });
            s.wait(cx, "eye diagram", 60, |v| v.eye.is_some()).await;
            s.save(cx, "04-eye-log").await;
            s.with(cx, |v| { v.session.send(Cmd::Wires(Some(20.0))); v.set_side(Side::Memory); v.memory.activity = true; v.set_bottom(Bottom::Signals) });
            s.wait(cx, "restart with 20 cm wires", 90, |v| v.snap.wire.is_some() && v.snap.video.locked && v.snap.transfers.len() > 100).await;
            s.with(cx, |v| v.session.send(Cmd::Pause));
            s.wait(cx, "pause", 20, |v| v.snap.paused).await;
            s.with(cx, |v| { let x = v.snap.transfers.last().unwrap().clone(); v.signals.show(x.t0, x.t1.min(x.t0 + 12_000_000_000)) });
            s.save(cx, "05-packet").await;
            s.with(cx, |v| { let x = v.snap.transfers.last().unwrap().clone(); v.signals.show(x.t1 - 900_000_000, x.t1 - 100_000_000) });
            s.save(cx, "06-voltages").await;
            s.with(cx, |v| { v.set_bottom(Bottom::Events); v.memory.activity = false; v.set_side(Side::Memory); v.memory.jump(0x2000_4000, 0x2000) });
            s.save(cx, "07-events-hex").await;
            // the controls, with real input events
            s.click(cx, 40.0, 21.0).await;
            s.wait(cx, "click on Run", 10, |v| !v.snap.paused).await;
            s.input(cx, vec![PlatformInput::KeyDown(KeyDownEvent { keystroke: Keystroke::parse("space").unwrap(), is_held: false, prefer_character_input: false })]).await;
            s.wait(cx, "space bar pauses", 10, |v| v.snap.paused).await;
            let t = s.get(cx, |v| v.snap.fs);
            s.click(cx, 92.0, 21.0).await;
            s.wait(cx, "click on 1 line", 10, |v| v.snap.paused && v.snap.fs == t + crate::LINE).await;
            s.click(cx, 882.0, 75.0).await;
            s.check("click on Processors", s.get(cx, |v| v.side == Side::Cores));
            s.click(cx, 810.0, 75.0).await;
            s.click(cx, 1000.0, 250.0).await;
            let sel = s.get(cx, |v| v.memory.selected);
            s.check(&format!("click on the memory map selects {:x?}", sel), sel.map_or(false, |x| x.0 >> 28 == 2 && x.1 == 16));
            s.with(cx, |v| v.set_bottom(Bottom::Signals));
            s.save(cx, "08-map-pointer").await;
            let old = s.get(cx, |v| v.signals.scale);
            let position = point(px(800.), px(900.));
            s.input(cx, vec![PlatformInput::MouseMove(MouseMoveEvent { position, ..Default::default() }), PlatformInput::Scroll(ScrollEvent { position, delta: ScrollDelta::Lines(point(0., -3.)), ..Default::default() })]).await;
            s.check("mouse wheel zooms the signals out", s.get(cx, |v| v.signals.scale) > old * 1.5);
            s.save(cx, "09-zoomed").await;
            println!("PASS");
            std::process::exit(0);
        }).detach();
    });
}
