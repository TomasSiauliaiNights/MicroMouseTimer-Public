#!/usr/bin/env python3
"""Turn the SoBotz logo and the gate icon into the assets the display firmware and the GUI use.

    python tools/make_logo.py [logo.pdf | logo.png] [--icon icon.png] [--width 80] [--height 40]

Writes
    tools/sobotz_logo.png, tools/gate_icon.png   copies of the sources, so later runs need no arguments
    display/src/logo.h          1-bit masks for the HUB75 panel: the logo's two colours as separate masks
                                (white / blue, no blended edge pixels, which LED panels show as odd colours)
                                and the gate icon, drawn white
    gui/sobotz_logo.png         transparent, for the GUI header
    gui/sobotz_logo_big.png     transparent, for the big-screen window

The logo's black letters are drawn white/light: the LED panel and the GUI have a dark background.
Needs Pillow, and pypdfium2 for a PDF source (pip install pillow pypdfium2).
"""
import argparse
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
LIGHT = (231, 234, 240)  # what the black parts of the logo become in the GUI


def load(src: Path) -> Image.Image:
    if src.suffix.lower() == ".pdf":
        import pypdfium2 as pdfium
        page = pdfium.PdfDocument(str(src))[0]
        return page.render(scale=3000 / page.get_size()[0]).to_pil().convert("RGB")
    im = Image.open(src)
    if im.mode in ("RGBA", "LA", "P"):
        bg = Image.new("RGBA", im.size, (255, 255, 255, 255))
        bg.alpha_composite(im.convert("RGBA"))
        im = bg
    return im.convert("RGB")


def pixels(img):
    return list(getattr(img, "get_flattened_data", img.getdata)())


def fit(w, h, max_w, max_h):
    k = min(max_w / w, max_h / h)
    return max(1, round(w * k)), max(1, round(h * k))


def class_masks(img: Image.Image):
    """Logo on white -> ink coverage of the dark (black) parts and of the coloured parts, 0..255 each."""
    dark, colour = Image.new("L", img.size), Image.new("L", img.size)
    dv, cv = [], []
    for r, g, b in pixels(img):
        a = 255 - min(r, g, b)               # ink coverage on the white page
        is_dark = max(r, g, b) < 128 + (255 - a) // 2  # dark ink stays dark at any coverage
        dv.append(a if is_dark else 0)
        cv.append(0 if is_dark else a)
    dark.putdata(dv)
    colour.putdata(cv)
    return dark, colour


def to_bits(mask_rows, w):
    """Rows of 0/1 -> Adafruit GFX drawBitmap() bytes (MSB first, each row padded to whole bytes)."""
    out = []
    for row in mask_rows:
        for x0 in range(0, w, 8):
            byte = 0
            for i in range(8):
                if x0 + i < w and row[x0 + i]:
                    byte |= 0x80 >> i
            out.append(byte)
    return out


def c_array(name, data):
    rows = [", ".join(f"0x{b:02X}" for b in data[i:i + 16]) for i in range(0, len(data), 16)]
    return f"static const uint8_t {name}[] PROGMEM = {{\n    " + ",\n    ".join(rows) + "};\n"


def led_logo(img, max_w, max_h, threshold):
    """Two 1-bit masks (dark ink -> white, colour -> blue). Each LED pixel takes the colour that covers more of it."""
    w, h = fit(img.width, img.height, max_w, max_h)
    dark, colour = class_masks(img)
    dark, colour = dark.resize((w, h), Image.BOX), colour.resize((w, h), Image.BOX)
    dp, cp = pixels(dark), pixels(colour)
    white, blue = [], []
    for y in range(h):
        wr, br = [], []
        for x in range(w):
            d, c = dp[y * w + x], cp[y * w + x]
            on = d + c >= threshold
            wr.append(1 if on and d >= c else 0)
            br.append(1 if on and c > d else 0)
        white.append(wr)
        blue.append(br)
    return w, h, white, blue


def led_icon(img, max_w, max_h, threshold):
    w, h = fit(img.width, img.height, max_w, max_h)
    ink = Image.new("L", img.size)
    ink.putdata([255 - min(p) for p in pixels(img)])
    ink = ink.resize((w, h), Image.BOX)
    ip = pixels(ink)
    return w, h, [[1 if ip[y * w + x] >= threshold else 0 for x in range(w)] for y in range(h)]


def preview(path, w, h, layers):
    """Enlarged picture of what the panel will show (for checking by eye)."""
    im = Image.new("RGB", (w, h))
    for rows, col in layers:
        for y, row in enumerate(rows):
            for x, v in enumerate(row):
                if v:
                    im.putpixel((x, y), col)
    im.resize((w * 8, h * 8), Image.NEAREST).save(path)


def transparent_png(img, width, path):
    h = round(width * img.height / img.width)
    s = img.resize((width, h), Image.LANCZOS)
    out = []
    for r, g, b in pixels(s):
        a = 255 - min(r, g, b)
        if a < 8:
            out.append((0, 0, 0, 0))
            continue
        col = tuple(min(255, max(0, round((c - (255 - a)) * 255 / a))) for c in (r, g, b))
        out.append((*(LIGHT if max(col) < 90 else col), a))
    o = Image.new("RGBA", s.size)
    o.putdata(out)
    o.save(path)
    print(f"{path.relative_to(ROOT)}  {o.size[0]}x{o.size[1]}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src", nargs="?", default=str(ROOT / "tools" / "sobotz_logo.png"))
    ap.add_argument("--icon", default=str(ROOT / "tools" / "gate_icon.png"))
    ap.add_argument("--width", type=int, default=128, help="panel width in pixels")
    ap.add_argument("--height", type=int, default=64, help="panel height in pixels")
    ap.add_argument("--preview", help="folder for enlarged previews of the LED images")
    args = ap.parse_args()

    logo = load(Path(args.src))
    keep = ROOT / "tools" / "sobotz_logo.png"
    if Path(args.src).resolve() != keep.resolve():
        logo.resize((1500, round(1500 * logo.height / logo.width)), Image.LANCZOS).save(keep)
        print(f"{keep.relative_to(ROOT)}  source copy")
    icon = load(Path(args.icon))

    # Logo: as wide as the panel. A low threshold keeps the thin strokes (reads a little bolder).
    lw, lh, white, blue = led_logo(logo, args.width, args.height, threshold=90)
    # Icon: the whole panel height.
    iw, ih, ibits = led_icon(icon, args.width, args.height, threshold=130)

    hdr = ROOT / "display" / "src" / "logo.h"
    hdr.write_text(
        "#pragma once\n#include <Arduino.h>\n\n"
        "// Generated by tools/make_logo.py, do not edit. 1-bit masks for Adafruit GFX drawBitmap().\n"
        "// SoBotz logo: LOGO_WHITE = the black letters (SO), LOGO_BLUE = the coloured letters (BOTZ).\n"
        f"static const int LOGO_W = {lw}, LOGO_H = {lh};\n"
        + c_array("LOGO_WHITE", to_bits(white, lw)) + c_array("LOGO_BLUE", to_bits(blue, lw)) +
        "// Gate icon (mouse running through a timing gate), drawn white.\n"
        f"static const int ICON_W = {iw}, ICON_H = {ih};\n" + c_array("ICON", to_bits(ibits, iw)))
    print(f"{hdr.relative_to(ROOT)}  logo {lw}x{lh}, icon {iw}x{ih}")

    if args.preview:
        p = Path(args.preview)
        preview(p / "led_logo.png", lw, lh, [(white, (255, 255, 255)), (blue, (0, 190, 180))])
        preview(p / "led_icon.png", iw, ih, [(ibits, (255, 255, 255))])

    transparent_png(logo, 180, ROOT / "gui" / "sobotz_logo.png")
    transparent_png(logo, 520, ROOT / "gui" / "sobotz_logo_big.png")


if __name__ == "__main__":
    main()
