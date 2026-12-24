#!/usr/bin/env python3
"""Generate Marionette's own logo files (the Godot logo may not be used as a
fork's logo). Run from the repository root:  python3 misc/marionette/make_branding.py
Needs: fontTools, rsvg-convert, ImageMagick (convert)."""
import os, subprocess
from fontTools.ttLib import TTFont
from fontTools.pens.svgPathPen import SVGPathPen
from fontTools.pens.transformPen import TransformPen

ROOT = os.getcwd()
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
ACCENT = "#ef7d3c"   # warm orange
WOOD = "#f3d9b1"
INK = "#2b2f3a"


def mark(x, y, s, bg=True):
    """The mark: a puppet control bar with three strings holding a node."""
    def p(v):  # scale from a 100x100 design grid
        return v * s / 100.0
    out = []
    if bg:
        out.append(f'<rect x="{x}" y="{y}" width="{p(100)}" height="{p(100)}" rx="{p(22)}" fill="{INK}"/>')
    def X(v): return x + p(v)
    def Y(v): return y + p(v)
    # strings
    for sx, ex, ey in [(24, 34, 60), (50, 50, 48), (76, 66, 60)]:
        out.append(f'<line x1="{X(sx)}" y1="{Y(22)}" x2="{X(ex)}" y2="{Y(ey)}" stroke="{WOOD}" stroke-width="{p(2.6)}" stroke-linecap="round"/>')
    # control bar (a cross)
    out.append(f'<rect x="{X(16)}" y="{Y(17)}" width="{p(68)}" height="{p(10)}" rx="{p(5)}" fill="{WOOD}"/>')
    out.append(f'<rect x="{X(45)}" y="{Y(8)}" width="{p(10)}" height="{p(24)}" rx="{p(5)}" fill="{WOOD}"/>')
    # the puppet: head and body, made of scene-tree nodes
    out.append(f'<circle cx="{X(50)}" cy="{Y(54)}" r="{p(9)}" fill="{ACCENT}"/>')
    out.append(f'<path d="M{X(34)} {Y(60)} L{X(66)} {Y(60)} L{X(60)} {Y(84)} L{X(40)} {Y(84)} Z" fill="{ACCENT}" stroke="{ACCENT}" stroke-width="{p(4)}" stroke-linejoin="round"/>')
    out.append(f'<circle cx="{X(46.5)}" cy="{Y(53)}" r="{p(1.8)}" fill="{INK}"/>')
    out.append(f'<circle cx="{X(53.5)}" cy="{Y(53)}" r="{p(1.8)}" fill="{INK}"/>')
    return "\n".join(out)


def text_path(text, x, baseline, size, fill):
    font = TTFont(FONT)
    gs = font.getGlyphSet()
    cmap = font.getBestCmap()
    upm = font["head"].unitsPerEm
    k = size / upm
    paths, cx = [], 0.0
    hmtx = font["hmtx"]
    for ch in text:
        g = cmap[ord(ch)]
        pen = SVGPathPen(gs)
        tp = TransformPen(pen, (k, 0, 0, -k, x + cx, baseline))
        gs[g].draw(tp)
        paths.append(pen.getCommands())
        cx += hmtx[g][0] * k
    return f'<path fill="{fill}" d="{" ".join(paths)}"/>', cx


def svg(w, h, body):
    return f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}">\n{body}\n</svg>\n'


def write(path, data):
    path = os.path.join(ROOT, path)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(data)


def run(*a):
    subprocess.run(a, check=True)


# icon (square, with background)
icon = svg(100, 100, mark(0, 0, 100))
write("misc/marionette/icon.svg", icon)

# editor Logo (about dialog, credits): mark + name + "a Godot Engine fork"
t1, w1 = text_path("Marionette", 74, 38, 26, "#ffffff")
t2, w2 = text_path("AI-agent fork of Godot Engine", 75, 56, 10.5, "#c8ccd4")
write("editor/icons/Logo.svg", svg(int(74 + max(w1, w2) + 4), 69, mark(2, 2, 65) + "\n" + t1 + "\n" + t2))

# project manager title bar: mark + name, 24 px high
t3, w3 = text_path("Marionette", 27, 18, 15, "#e0e0e0")
write("editor/icons/TitleBarLogo.svg", svg(int(27 + w3 + 2), 24, mark(0, 0, 24) + "\n" + t3))

# app icon, Windows icons
tmp = "/tmp/marionette_brand"
os.makedirs(tmp, exist_ok=True)
run("rsvg-convert", "-w", "128", "-h", "128", os.path.join(ROOT, "misc/marionette/icon.svg"), "-o", os.path.join(ROOT, "main/app_icon.png"))
sizes = [16, 24, 32, 48, 64, 128, 256]
pngs = []
for s in sizes:
    p = f"{tmp}/i{s}.png"
    run("rsvg-convert", "-w", str(s), "-h", str(s), os.path.join(ROOT, "misc/marionette/icon.svg"), "-o", p)
    pngs.append(p)
run("convert", *pngs, os.path.join(ROOT, "platform/windows/godot.ico"))
run("convert", *pngs, os.path.join(ROOT, "platform/windows/godot_console.ico"))

# boot splash 800x600: mark + name on the editor's dark background
t4, w4 = text_path("Marionette", 0, 0, 56, "#ffffff")
t5, w5 = text_path("AI-agent fork of Godot Engine", 0, 0, 20, "#9aa0ab")
splash = svg(800, 600,
             f'<rect width="800" height="600" fill="#232731"/>\n' + mark(320, 150, 160, bg=False) +
             f'\n<g transform="translate({400 - w4 / 2},395)">{t4}</g>\n<g transform="translate({400 - w5 / 2},432)">{t5}</g>')
write("misc/marionette/splash.svg", splash)
run("rsvg-convert", "-w", "800", "-h", "600", os.path.join(ROOT, "misc/marionette/splash.svg"), "-o", os.path.join(ROOT, "main/splash.png"))
print("branding written")
