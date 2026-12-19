#!/usr/bin/env python3
from pathlib import Path

html = Path("web/index.html").read_bytes()
lines = [
    "#ifndef FLOWDL_WEB_UI_H",
    "#define FLOWDL_WEB_UI_H",
    "static const char WEB_UI_HTML[] = {",
]
for i in range(0, len(html), 16):
    chunk = ", ".join(f"0x{b:02x}" for b in html[i:i+16])
    lines.append(f"  {chunk},")
lines.append("  0x00")
lines.append("};")
lines.append("#endif")
Path("src/web_ui.h").write_text("\n".join(lines) + "\n")
print(f"Generated src/web_ui.h ({len(html)} bytes)")
