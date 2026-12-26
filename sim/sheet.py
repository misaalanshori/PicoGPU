"""Tile monitor captures into one image for quick review: sheet.py out.png in1.png ..."""
import sys, os
from PIL import Image, ImageDraw
out, files = sys.argv[1], sys.argv[2:]
W, H, C = 400, 300, 4
im = Image.new("RGB", (W * C, (H + 14) * ((len(files) + C - 1) // C)), "#444")
d = ImageDraw.Draw(im)
for i, f in enumerate(files):
    s = Image.open(f)
    t = s.resize((W, W * s.height // s.width), Image.LANCZOS)
    x, y = i % C * W, i // C * (H + 14)
    im.paste(t, (x, y + 14))
    d.text((x + 4, y + 1), f"{os.path.basename(f)} {s.width}x{s.height}", fill="white")
im.save(out)
