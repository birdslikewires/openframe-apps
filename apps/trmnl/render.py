#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Draws the TRMNL app's own screens when the package is built, so the program needs no fonts of its own: each screen as an 800x480 PNG, the set-up screen with a gap where the OpenFrame's MAC address goes, and the address's characters (0-9, A-F and the colon, in DejaVu Sans Mono Bold, so each takes the same width) as one strip. Where the address goes and how big its characters are go in a header for trmnl.c.
#   render.py <folder for the PNGs> <header>
import sys
from PIL import Image, ImageDraw, ImageFont

W, H, X = 800, 480, 48
DJ = "/usr/share/fonts/truetype/dejavu/"
TITLE = ImageFont.truetype(DJ + "DejaVuSans-Bold.ttf", 34)
BODY = ImageFont.truetype(DJ + "DejaVuSans.ttf", 22)
MONO = ImageFont.truetype(DJ + "DejaVuSansMono-Bold.ttf", 36)
CHARS = "0123456789ABCDEF:"
out, header = sys.argv[1], sys.argv[2]


# Lines of text, wrapped to the screen, from y down; returns where they end
def paragraph(d, y, text, font=BODY):
    line = ""
    for word in text.split():
        t = (line + " " + word).strip()
        if d.textlength(t, font=font) > W - 2 * X and line:
            d.text((X, y), line, font=font, fill="black")
            y += font.size + 10
            line = word
        else:
            line = t
    if line:
        d.text((X, y), line, font=font, fill="black")
        y += font.size + 10
    return y + 14


def screen(title, paras):
    img = Image.new("RGB", (W, H), "white")
    d = ImageDraw.Draw(img)
    d.text((X, 48), title, font=TITLE, fill="black")
    y = 118
    for p in paras:
        y = paragraph(d, y, p)
    return img, d, y


# The set-up screen, and below it, the notes it can carry (each a strip as wide as the screen)
img, d, y = screen("Set up TRMNL", ["To add this OpenFrame to your TRMNL account, add a device at trmnl.com (it needs a BYOD licence) and choose OpenPeak OpenFrame as its model. Then enter this MAC address under Developer Perks."])
mac_y = y
asc, desc = MONO.getmetrics()
cell_w, cell_h = round(MONO.getlength("0")), asc + desc
y += cell_h + 24
note_y = paragraph(d, y, "Your dashboard shows here by itself within a minute.")
img.save(f"{out}/setup.png")

for name, text in (("offline", "TRMNL couldn't be reached. Is the OpenFrame online?"),
                   ("trouble", "TRMNL couldn't set this OpenFrame up just now. It tries again every half a minute.")):
    note = Image.new("RGB", (W, H - note_y), "white")
    paragraph(ImageDraw.Draw(note), 0, text)
    note.save(f"{out}/note-{name}.png")

strip = Image.new("RGB", (cell_w * len(CHARS), cell_h), "white")
sd = ImageDraw.Draw(strip)
for i, c in enumerate(CHARS):
    sd.text((i * cell_w, 0), c, font=MONO, fill="black")
strip.save(f"{out}/mac-chars.png")

screen("TRMNL", ["This OpenFrame is known to TRMNL, but not yet added to an account. Add it at trmnl.com, and its dashboard shows here."])[0].save(f"{out}/unclaimed.png")
screen("TRMNL", ["This OpenFrame has no network card TRMNL can know it by."])[0].save(f"{out}/no-mac.png")
screen("TRMNL", ["TRMNL couldn't be reached. Is the OpenFrame online? It tries again in a moment, and your dashboard shows here as soon as it can."])[0].save(f"{out}/offline.png")

with open(header, "w") as h:
    h.write("/* Made by render.py as the package is built: where the set-up screen's parts go */\n")
    h.write(f'#define MAC_CHARS "{CHARS}"\n#define MAC_X {X}\n#define MAC_Y {mac_y}\n#define MAC_CELL_W {cell_w}\n#define MAC_CELL_H {cell_h}\n#define NOTE_Y {note_y}\n')
