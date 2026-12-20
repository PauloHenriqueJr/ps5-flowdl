#!/usr/bin/env python3
"""Generate a crisp, ultra-compact (<4 KB) 256x256 RGBA FlowDL logo PNG and Payload Manager icons manifest."""
import base64
import hashlib
import json
import struct
import zlib
from pathlib import Path

W = H = 256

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
    return ((px - (ax + t * vx))**2 + (py - (ay + t * vy))**2) ** 0.5

def blend(dst, src, a):
    if a <= 0.0: return dst
    if a >= 1.0: return src
    return (
        int(dst[0] * (1 - a) + src[0] * a),
        int(dst[1] * (1 - a) + src[1] * a),
        int(dst[2] * (1 - a) + src[2] * a),
        255,
    )

# Solid flat vector colors for maximum PNG compression (< 4 KB!) matching SaveHarbor style
BG     = (12, 22, 36, 255)
PANEL  = (18, 38, 62, 255)
BORDER = (34, 185, 235, 255)
CHEV   = (34, 211, 238, 255)
WHITE  = (236, 248, 255, 255)

raw = bytearray()
for y in range(H):
    raw.append(0)
    for x in range(W):
        px, py = x + 0.5, y + 0.5
        col = BG

        d_outer = dist_round_rect(px, py, 128, 128, 106, 106, 32)
        if d_outer < 0.5:
            col = PANEL
        if -4.5 <= d_outer <= 1.5:
            col = blend(col, BORDER, max(0.0, min(1.0, 1.0 - max(0.0, abs(d_outer + 1.5) - 2.0))))

        # Subtle secondary speed chevron above
        d_cl = dist_segment(px, py, 100, 74, 128, 100) - 6.0
        d_cr = dist_segment(px, py, 156, 74, 128, 100) - 6.0
        d_chev = min(d_cl, d_cr)
        if d_chev < 1.0:
            col = blend(col, CHEV, 0.72 * max(0.0, min(1.0, 1.0 - max(0.0, d_chev))))

        # Main crisp download arrow + SSD dock bar
        d_shaft = dist_segment(px, py, 128, 62, 128, 144) - 11.0
        d_l     = dist_segment(px, py, 86, 110, 128, 152) - 10.5
        d_r     = dist_segment(px, py, 170, 110, 128, 152) - 10.5
        d_tray  = dist_round_rect(px, py, 128, 186, 62, 15, 7)
        d_sym   = min(d_shaft, d_l, d_r, d_tray)
        if d_sym < 1.0:
            col = blend(col, WHITE, max(0.0, min(1.0, 1.0 - max(0.0, d_sym))))

        # Cyan LED dot on SSD bar
        d_dot = ((px - 166)**2 + (py - 186)**2) ** 0.5 - 5.2
        if d_dot < 1.0:
            col = blend(col, CHEV, max(0.0, min(1.0, 1.0 - max(0.0, d_dot))))

        raw.extend(col)

ihdr = struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0)  # 8-bit RGBA (color_type=6)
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

print(f"Generated ultra-compact RGBA FlowDL icon ({len(png)} bytes), icon_key={icon_key}")
