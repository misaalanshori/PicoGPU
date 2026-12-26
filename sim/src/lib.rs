//! Emulated RP2350 running the real PicoGPU firmware, with the ESP32 host, the
//! wires between them and an HDMI monitor around it. The command-line tests
//! (`main.rs`) and the desktop viewer (`ui/`) are both built on this.

pub mod cpu;
pub mod decode;
pub mod dma;
pub mod host;
pub mod hstx;
pub mod monitor;
pub mod pio;
pub mod png;
pub mod probe;
pub mod session;
pub mod si;
pub mod sim;
pub mod soc;
pub mod usb;
