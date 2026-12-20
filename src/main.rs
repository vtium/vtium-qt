use vtium_term::{Age, Attrs, Glyph, InputStop, Key, Mods, Rgb, Terminal};

#[cxx::bridge]
mod bridge {
    struct Cell {
        fg: u32,
        bg: u32,
        text: String,
        columns: u8,
        cursor: bool,
    }

    extern "Rust" {
        type Engine;
        fn engine() -> Box<Engine>;
        fn resize(self: &mut Engine, cols: u16, rows: u16, width: u16, height: u16) -> Vec<u8>;
        fn feed(self: &mut Engine, data: &[u8]) -> Vec<u8>;
        fn key(self: &mut Engine, sym: u32, mods: u8, text: &str) -> Vec<u8>;
        type Snapshot;
        fn snapshot(self: &Engine) -> Box<Snapshot>;
        fn cells(self: &Snapshot) -> &[Cell];
    }
    // Qt creates the application on the main thread and owns the event loop.
    unsafe extern "C++" {
        include!("vtium-qt/src/window.h");
        fn run(check: bool) -> i32;
    }
}

// The snapshot owns the text while Qt paints, even if the terminal changes.
struct Snapshot(Vec<bridge::Cell>);

impl Snapshot {
    fn cells(&self) -> &[bridge::Cell] {
        &self.0
    }
}

struct Engine(Terminal);
fn engine() -> Box<Engine> {
    Box::new(Engine(Terminal::new(80, 24, 0)))
}
fn color(rgb: Rgb) -> u32 {
    u32::from_be_bytes([0, rgb.r, rgb.g, rgb.b])
}
impl Engine {
    fn resize(&mut self, cols: u16, rows: u16, width: u16, height: u16) -> Vec<u8> {
        self.0.set_cell_size(width.into(), height.into());
        self.0.resize(cols.into(), rows.into());
        self.0.take_replies()
    }

    fn feed(&mut self, mut data: &[u8]) -> Vec<u8> {
        let mut out = Vec::new();
        while !data.is_empty() {
            let step = self.0.input_step(data);
            data = &data[step.consumed..];
            // The host never enables window, display, font, or image control.
            if step.stop == InputStop::LookTrial {
                self.0.take_look_trial();
            }
            out.extend(self.0.take_replies());
        }
        out
    }

    fn key(&mut self, sym: u32, mods: u8, text: &str) -> Vec<u8> {
        let mods = Mods::from_bits(mods);
        if sym != 0 {
            self.0.key(&Key::press(sym, sym, mods, None));
        } else {
            for c in text.chars() {
                let code = c as u32;
                let symbol = if code <= 255 {
                    code
                } else {
                    code | 0x0100_0000
                };
                self.0.key(&Key::press(symbol, code, mods, Some(c)));
            }
        }
        self.0.take_replies()
    }

    fn snapshot(&self) -> Box<Snapshot> {
        let frame = self.0.screen().frame(self.0.palette(), Age::NEVER);
        let cursor = frame.cursor();
        let mut cells = Vec::with_capacity(frame.cols() * frame.rows());
        for row in 0..frame.rows() {
            for (col, cell) in frame.cells(row).enumerate() {
                let text = if cell.attrs.contains(Attrs::CONCEAL) {
                    String::new()
                } else {
                    match cell.glyph {
                        Glyph::Empty => String::new(),
                        Glyph::Char(ch) => ch.to_string(),
                        Glyph::Cluster(s) => s.to_owned(),
                    }
                };
                cells.push(bridge::Cell {
                    text,
                    fg: color(cell.fg),
                    bg: color(cell.bg),
                    columns: cell.width.columns(),
                    cursor: cursor.visible && row == cursor.row && col == cursor.col,
                });
            }
        }
        Box::new(Snapshot(cells))
    }
}
fn main() {
    let mut args = std::env::args().skip(1);
    let check = match args.next().as_deref() {
        None => false,
        Some("--self-test") if args.next().is_none() => true,
        _ => {
            eprintln!("Usage: vtium-qt [--self-test]");
            std::process::exit(2);
        }
    };
    std::process::exit(bridge::run(check));
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn split_query_and_output_share_the_cursor() {
        let mut app = engine();
        app.feed(b"ab\x1b[6");
        assert_eq!(app.feed(b"n!"), b"\x1b[1;3R");
        assert!(app.snapshot().cells()[3].cursor);
    }
    #[test]
    fn qt_sees_resolved_colors_clusters_and_concealment() {
        let mut app = engine();
        app.resize(40, 12, 9, 18);
        app.feed("\x1b[38;2;5;44;97me\u{301}界\x1b[8mX".as_bytes());
        let snap = app.snapshot();
        let cells = snap.cells();
        assert_eq!(cells.len(), 40 * 12);
        assert_eq!(cells[0].text, "e\u{301}");
        assert_eq!(cells[0].fg, 0x052c61);
        assert_eq!(cells[1].columns, 2);
        assert_eq!(cells[2].columns, 0);
        assert!(cells[3].text.is_empty());
    }
    #[test]
    fn engine_encodes_keys_in_application_mode() {
        let mut app = engine();
        assert_eq!(app.key(0xff52, 0, ""), b"\x1b[A");
        app.feed(b"\x1b[?1h");
        assert_eq!(app.key(0xff52, 0, ""), b"\x1bOA");
        assert_eq!(app.key(99, 4, "\x03"), [3]);
    }
}
