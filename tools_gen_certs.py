#!/usr/bin/env python3
from pathlib import Path

pem = Path("certs/mozilla-roots.pem").read_bytes()
lines = [
    "#ifndef FLOWDL_CERTS_PEM_H",
    "#define FLOWDL_CERTS_PEM_H",
    "#include <stddef.h>",
    "static const char FLOWDL_CERTS_PEM[] = {",
]
for i in range(0, len(pem), 16):
    lines.append("  " + ", ".join(f"0x{b:02x}" for b in pem[i:i+16]) + ",")
lines.append("  0x00")
lines.append("};")
lines.append(f"static const size_t FLOWDL_CERTS_PEM_LEN = {len(pem)};")
lines.append("#endif")
Path("src/certs_pem.h").write_text("\n".join(lines) + "\n")
print(f"Generated src/certs_pem.h ({len(pem)} bytes)")
