#!/usr/bin/env python3
"""Generate a crisp, anti-aliased 256x256 FlowDL logo PNG and Payload Manager icons manifest."""
import base64
import hashlib
import json
import struct
import zlib
from pathlib import Path

W = H = 256
SS = 2  # 2x supersampling for silky anti-aliased edges

def png_chunk(tag: bytes, data: bytes) -> bytes:
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

def dist_round_rect(px, py, cx, cy, hw, hh, r):
    dx = max(abs(px - cx) - (hw - r), 0.0)
    dy = max(abs(py - cy) - (hh - r), 0.0)
    return (dx * dx + dy * dy) ** 0.5 - r

def dist_segment(px, py, ax, ay, bx, by):
    vx, vy = bx - ax, by - ay
    wx, wy = px - ax, py - ay
    c1 = vx * wx + vy * wy
    if c1 <= 0:
        return ((px - ax)**2 + (py - ay)**2) ** 0.5
    c2 = vx * vx + vy * vy
    if c2 <= c1:
        return ((px - bx)**2 + (py - by)**2) ** 0.5
    t = c1 / c2
    projx, projy = ax + t * vx, ay + t * vy
    return ((px - projx)**2 + (py - projy)**2) ** 0.5

def sample(x, y):
    # Normalized 0..1
    u = x / W
    v = y / H
    # Deep dark teal/navy base matching SaveHarbor vibe
    r = 12.0 + 6.0 * (1.0 - v)
    g = 24.0 + 18.0 * (1.0 - u) * 0.6 + 10.0 * v
    b = 36.0 + 28.0 * (1.0 - v) + 12.0 * u

    # Outer glowing rounded frame
    d_outer = dist_round_rect(x, y, 128, 128, 108, 108, 34)
    if -4.0 <= d_outer <= 3.0:
        alpha = max(0.0, min(1.0, 1.0 - abs(d_outer + 0.5) / 3.5))
        # Electric cyan -> blue border
        br = 34.0 + 25.0 * u
        bg = 211.0 - 75.0 * v
        bb = 238.0 + 10.0 * u
        r = r * (1 - alpha) + br * alpha
        g = g * (1 - alpha) + bg * alpha
        b = b * (1 - alpha) + bb * alpha

    # Inner dark panel glow
    d_inner = dist_round_rect(x, y, 128, 128, 102, 102, 30)
    if d_inner < 0:
        glow = max(0.0, 1.0 - (((x - 128)**2 + (y - 104)**2) ** 0.5) / 135.0)
        r += 10.0 * glow
        g += 38.0 * glow
        b += 68.0 * glow

    # White/cyan crisp download symbol
    # Shaft
    d_shaft = dist_segment(x, y, 128, 62, 128, 142) - 11.0
    # Arrow wings
    d_l = dist_segment(x, y, 86, 110, 128, 152) - 10.5
    d_r = dist_segment(x, y, 170, 110, 128, 152) - 10.5
    # Speed chevron above (subtle)
    d_cl = dist_segment(x, y, 102, 76, 128, 100) - 6.0
    d_cr = dist_segment(x, y, 154, 76, 128, 100) - 6.0
    # Base dock bar
    d_tray = dist_round_rect(x, y, 128, 186, 60, 15, 7)

    # Secondary accent chevron
    d_chev = min(d_cl, d_cr)
    if d_chev < 1.0:
        a = max(0.0, min(1.0, 0.55 * (1.0 - max(0.0, d_chev))))
        r = r * (1 - a) + 34 * a
        g = g * (1 - a) + 211 * a
        b = b * (1 - a) + 238 * a

    # Main bright symbol (shaft + wings + tray)
    d_sym = min(d_shaft, d_l, d_r, d_tray)
    if d_sym < 1.0:
        a = max(0.0, min(1.0, 1.0 - max(0.0, d_sym)))
        sr = 232.0 + 18.0 * (1 - v)
        sg = 248.0
        sb = 255.0
        r = r * (1 - a) + sr * a
        g = g * (1 - a) + sg * a
        b = b * (1 - a) + sb * a

    # Status LED dot on tray
    d_dot = ((x - 166)**2 + (y - 186)**2) ** 0.5 - 5.2
    if d_dot < 1.0:
        a = max(0.0, min(1.0, 1.0 - max(0.0, d_dot)))
        r = r * (1 - a) + 34 * a
        g = g * (1 - a) + 211 * a
        b = b * (1 - a) + 238 * a

    return (int(max(0, min(255, r))), int(max(0, min(255, g))), int(max(0, min(255, b))))

raw = bytearray()
for y in range(H):
    raw.append(0)
    for x in range(W):
        tr = tg = tb = 0
        for sy in range(SS):
            for sx in range(SS):
                cr, cg, cb = sample(x + (sx + 0.5) / SS, y + (sy + 0.5) / SS)
                tr += cr; tg += cg; tb += cb
        n = SS * SS
        raw.extend((tr // n, tg // n, tb // n))

ihdr = struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0)
png = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", ihdr) + png_chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + png_chunk(b"IEND", b"")

Path("web/icon0.png").write_bytes(png)

lines = [
    "#ifndef FLOWDL_ICON_PNG_H",
    "#define FLOWDL_ICON_PNG_H",
    "#include <stddef.h>",
    "static const unsigned char FLOWDL_ICON_PNG[] = {",
]
for i in range(0, len(png), 16):
    lines.append("  " + ", ".join(f"0x{byte:02x}" for byte in png[i:i+16]) + ",")
lines.append("};")
lines.append(f"static const size_t FLOWDL_ICON_PNG_LEN = {len(png)};")
lines.append("#endif")
Path("src/icon_png.h").write_text("\n".join(lines) + "\n")

icon_key = hashlib.sha256(png).hexdigest()
icon_b64 = base64.b64encode(png).decode("ascii")
icons_json = {"icons": {icon_key: f"data:image/png;base64,{icon_b64}"}}
Path("payload_icons.json").write_text(json.dumps(icons_json, indent=2) + "\n")

pfile = Path("payloads.json")
if pfile.exists():
    pdata = json.loads(pfile.read_text())
    if pdata.get("payloads"):
        pdata["payloads"][0]["icon_key"] = icon_key
    pfile.write_text(json.dumps(pdata, indent=2, ensure_ascii=False) + "\n")

print(f"Generated FlowDL icon ({len(png)} bytes), icon_key={icon_key}")
