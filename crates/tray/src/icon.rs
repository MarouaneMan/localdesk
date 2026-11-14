//! The tray icon, drawn at runtime: a monitor in the state's color, with a white badge
//! holding the viewer count. ARGB32, network byte order (what StatusNotifierItem wants), 4×4
//! supersampled.

/// Sizes offered; the panel picks the closest (22–32 px on GNOME, double on HiDPI).
const SIZES: [u32; 4] = [22, 32, 44, 64];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Rgb(pub u8, pub u8, pub u8);

pub const GREY: Rgb = Rgb(0x9a, 0x99, 0x96);
pub const YELLOW: Rgb = Rgb(0xf6, 0xd3, 0x2d);
pub const GREEN: Rgb = Rgb(0x33, 0xd1, 0x7a);
pub const BLUE: Rgb = Rgb(0x62, 0xa0, 0xea);
pub const ORANGE: Rgb = Rgb(0xff, 0xa3, 0x48);
pub const RED: Rgb = Rgb(0xed, 0x33, 0x3b);
const WHITE: Rgb = Rgb(0xff, 0xff, 0xff);
const INK: Rgb = Rgb(0x24, 0x1f, 0x31);

pub struct Pixmap {
    pub width: i32,
    pub height: i32,
    pub argb: Vec<u8>,
}

pub fn render_all(color: Rgb, badge: u32) -> Vec<Pixmap> {
    SIZES.iter().map(|&s| render(s, color, badge)).collect()
}

/// A shape in unit coordinates (0..1 across the icon): is (x, y) inside?
type Shape<'a> = Box<dyn Fn(f32, f32) -> bool + 'a>;

pub fn render(size: u32, color: Rgb, badge: u32) -> Pixmap {
    let mut layers: Vec<(Rgb, Shape)> = vec![
        // Screen: rounded rectangle; stand: neck + foot.
        (color, Box::new(|x, y| rounded_rect(x, y, 0.06, 0.14, 0.94, 0.70, 0.08))),
        (color, Box::new(|x, y| (0.43..0.57).contains(&x) && (0.68..0.82).contains(&y))),
        (color, Box::new(|x, y| rounded_rect(x, y, 0.28, 0.80, 0.72, 0.88, 0.04))),
    ];
    if badge > 0 {
        let (cx, cy, r) = (0.735, 0.265, 0.225);
        // A dark ring separates the badge from the screen.
        layers.push((INK, Box::new(move |x, y| (x - cx).powi(2) + (y - cy).powi(2) <= (r + 0.035f32).powi(2))));
        layers.push((WHITE, Box::new(move |x, y| (x - cx).powi(2) + (y - cy).powi(2) <= r * r)));
        let text: Vec<u8> = if badge > 9 { vec![9, 10] } else { vec![badge as u8] };
        // Glyphs are 3×5 cells; the text block is centered in the badge.
        let cell = 0.056f32;
        let width = (text.len() as f32 * 4.0 - 1.0) * cell;
        let (x0, y0) = (cx - width / 2.0, cy - 2.5 * cell);
        layers.push((
            INK,
            Box::new(move |x, y| {
                let (gx, gy) = ((x - x0) / cell, (y - y0) / cell);
                if gx < 0.0 || gy < 0.0 || gy >= 5.0 {
                    return false;
                }
                let (i, col) = ((gx / 4.0) as usize, gx as usize % 4);
                i < text.len() && col < 3 && glyph(text[i], col, gy as usize)
            }),
        ));
    }

    const SS: u32 = 4;
    let mut argb = Vec::with_capacity((size * size * 4) as usize);
    for py in 0..size {
        for px in 0..size {
            // Accumulate premultiplied color over the subsamples, painting layers in order.
            let (mut a, mut r, mut g, mut b) = (0f32, 0f32, 0f32, 0f32);
            for sy in 0..SS {
                for sx in 0..SS {
                    let x = (px as f32 + (sx as f32 + 0.5) / SS as f32) / size as f32;
                    let y = (py as f32 + (sy as f32 + 0.5) / SS as f32) / size as f32;
                    if let Some((c, _)) = layers.iter().rev().find(|(_, shape)| shape(x, y)) {
                        a += 1.0;
                        r += c.0 as f32;
                        g += c.1 as f32;
                        b += c.2 as f32;
                    }
                }
            }
            if a == 0.0 {
                argb.extend_from_slice(&[0, 0, 0, 0]);
            } else {
                let n = (SS * SS) as f32;
                argb.extend_from_slice(&[(a / n * 255.0).round() as u8, (r / a) as u8, (g / a) as u8, (b / a) as u8]);
            }
        }
    }
    Pixmap { width: size as i32, height: size as i32, argb }
}

fn rounded_rect(x: f32, y: f32, x0: f32, y0: f32, x1: f32, y1: f32, r: f32) -> bool {
    if x < x0 || x > x1 || y < y0 || y > y1 {
        return false;
    }
    // max/min, not clamp: rounding can put x0 + r a hair above x1 - r for a tight shape.
    let cx = x.max(x0 + r).min(x1 - r);
    let cy = y.max(y0 + r).min(y1 - r);
    (x - cx).powi(2) + (y - cy).powi(2) <= r * r
}

/// 3×5 bitmap digits 0–9 and "+" (10); each row is 3 bits, left = 0b100.
fn glyph(c: u8, col: usize, row: usize) -> bool {
    const FONT: [[u8; 5]; 11] = [
        [0b111, 0b101, 0b101, 0b101, 0b111],
        [0b010, 0b110, 0b010, 0b010, 0b111],
        [0b111, 0b001, 0b111, 0b100, 0b111],
        [0b111, 0b001, 0b111, 0b001, 0b111],
        [0b101, 0b101, 0b111, 0b001, 0b001],
        [0b111, 0b100, 0b111, 0b001, 0b111],
        [0b111, 0b100, 0b111, 0b101, 0b111],
        [0b111, 0b001, 0b010, 0b010, 0b010],
        [0b111, 0b101, 0b111, 0b101, 0b111],
        [0b111, 0b101, 0b111, 0b001, 0b111],
        [0b000, 0b010, 0b111, 0b010, 0b000],
    ];
    FONT[c as usize][row] & (0b100 >> col) != 0
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pixel(p: &Pixmap, x: i32, y: i32) -> [u8; 4] {
        let i = ((y * p.width + x) * 4) as usize;
        p.argb[i..i + 4].try_into().unwrap()
    }

    #[test]
    fn colors_and_badge() {
        let p = render(32, GREEN, 0);
        assert_eq!(p.argb.len(), 32 * 32 * 4);
        assert_eq!(pixel(&p, 0, 0)[0], 0, "corner transparent");
        assert_eq!(pixel(&p, 8, 12), [255, GREEN.0, GREEN.1, GREEN.2], "screen in the state color");
        let b = render(64, BLUE, 3);
        // The badge center area is white or ink, never the state color.
        let c = pixel(&b, (0.735 * 64.0) as i32, (0.265 * 64.0) as i32 - 7);
        assert!(c == [255, 0xff, 0xff, 0xff] || c == [255, INK.0, INK.1, INK.2], "{c:?}");
        assert_eq!(render_all(RED, 12).len(), SIZES.len());
    }

    /// Writes the icons as PPM files to look at: `cargo test -p tray dump -- --ignored`.
    #[test]
    #[ignore]
    fn dump() {
        let dir = std::env::temp_dir().join("localdesk-icons");
        std::fs::create_dir_all(&dir).unwrap();
        for (name, color, badge) in [("stopped", GREY, 0), ("starting", YELLOW, 0), ("idle", GREEN, 0), ("phone", BLUE, 1), ("tv", ORANGE, 2), ("many", BLUE, 12), ("failed", RED, 0)] {
            let p = render(64, color, badge);
            // Over a dark panel color, like GNOME's top bar.
            let mut ppm = b"P6 64 64 255\n".to_vec();
            for px in p.argb.chunks(4) {
                let a = px[0] as f32 / 255.0;
                for c in &px[1..] {
                    ppm.push((*c as f32 * a + 0x1d as f32 * (1.0 - a)) as u8);
                }
            }
            std::fs::write(dir.join(format!("{name}.ppm")), ppm).unwrap();
        }
        println!("{}", dir.display());
    }
}
