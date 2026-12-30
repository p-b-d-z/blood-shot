#!/usr/bin/env python3
"""Render assets/bloodshot.svg to the hicolor icon theme and host/shot_host_icon.h.

Requires ImageMagick (`convert`) and Pillow. Run from the repository root:
    python3 tools/gen_icons.py
"""
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
SVG = ROOT / "assets/bloodshot.svg"
HICOLOR = ROOT / "assets/icons/hicolor"
SIZES = [16, 24, 32, 48, 64, 128, 256, 512]


def argb_array(side: int) -> str:
    icon = HICOLOR / f"{side}x{side}" / "apps/bloodshot.png"
    im = Image.open(icon).convert("RGBA")
    values = [f"0x{a:02x}{r:02x}{g:02x}{b:02x}u" for r, g, b, a in im.get_flattened_data()]
    rows = [", ".join(values[i : i + 12]) for i in range(0, len(values), 12)]
    body = ",\n".join("    " + row for row in rows)
    return f"static const uint32_t SHOT_ICON_{side}_ARGB[{side * side}] = {{\n{body},\n}};\n"


def main() -> None:
    import subprocess

    for size in SIZES:
        out_dir = HICOLOR / f"{size}x{size}" / "apps"
        out_dir.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            ["convert", "-background", "none", str(SVG), "-resize", f"{size}x{size}", "-depth", "8", f"PNG32:{out_dir / 'bloodshot.png'}"],
            check=True,
        )
    scalable = HICOLOR / "scalable" / "apps"
    scalable.mkdir(parents=True, exist_ok=True)
    (scalable / "bloodshot.svg").write_text(SVG.read_text())

    header = "// Generated from assets/bloodshot.svg by tools/gen_icons.py.\n#pragma once\n#include <stdint.h>\n\n"
    for side in (16, 32, 48, 64):
        header += argb_array(side) + "\n"
    (ROOT / "host/shot_host_icon.h").write_text(header)
    print("generated", len(SIZES), "PNG sizes and host/shot_host_icon.h")


if __name__ == "__main__":
    main()
