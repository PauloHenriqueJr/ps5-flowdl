#!/usr/bin/env python3
"""Generate a clean 512x512 PNG icon for FlowDL (PS5 Media tab tile) with zero external deps."""
import struct
import zlib
from pathlib import Path

W = H = 512

def png_chunk(tag: bytes, data: bytes) -> bytes:
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

raw = bytearray()
cx, cy = W / 2, H / 2
for y in range(H):
    raw.append(0)  # filter byte None
    ty = y / (H - 1)
    for x in range(W):
        tx = x / (W - 1)
        # Deep dark navy background with subtle cyan/blue glow
        r = int(11 + 14 * (1 - tx) * ty)
        g = int(16 + 26 * ty)
        b = int(28 + 44 * (0.4 + 0.6 * tx) * (0.4 + 0.6 * ty))

        # Rounded card border
        dx = abs(x - cx)
        dy = abs(y - cy)
        in_card = (dx < 190 and dy < 190 and (max(0, dx - 140)**2 + max(0, dy - 140)**2) < 50**2)
        in_card_inner = (dx < 182 and dy < 182 and (max(0, dx - 138)**2 + max(0, dy - 138)**2) < 44**2)

        if in_card and not in_card_inner:
            r, g, b = int(59 + 30 * ty), int(130 + 60 * tx), 246
        elif in_card_inner:
            # Vibrant gradient inside card
            r = int(20 + 25 * tx)
            g = int(68 + 112 * (1 - ty) * 0.7 + 40 * tx)
            b = int(190 + 55 * (1 - ty))

            # Down arrow shaft
            shaft = (abs(x - cx) <= 22) and (155 <= y <= 285)
            # Down arrow head (triangle)
            ay = y - 265
            head = (0 <= ay <= 72) and (abs(x - cx) <= (74 - ay) * 1.15)
            # Base bar
            base = (abs(x - cx) <= 105) and (355 <= y <= 383)
            if shaft or head or base:
                r, g, b = 242, 248, 255

        raw.extend((max(0, min(255, r)), max(0, min(255, g)), max(0, min(255, b))))

ihdr = struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0)
png = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", ihdr) + png_chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + png_chunk(b"IEND", b"")

out_png = Path("web/icon0.png")
out_png.write_bytes(png)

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
print(f"Generated web/icon0.png and src/icon_png.h ({len(png)} bytes)")
