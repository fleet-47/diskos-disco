#!/usr/bin/env python3
"""The Reader's faces: Montserrat Medium, the TTF LVGL's built-in Montserrat fonts are made from (lvgl v9.2.2
scripts/built_in_font/Montserrat-Medium.ttf, SHA-256 421f26b23e2be6b98373d32acd3cb2897b154d4bf0a77d26534ce476e4cbed53, SIL OFL 1.1:
licenses/OFL-1.1-Montserrat.txt). The Latin range of Disco's Montserrat 14/16/20 (0x20-0x24F) plus the typographic punctuation
the user-text chains take from Inter, without LVGL's symbol glyphs; 14 to 28 px, 4 bpp, converted with lv_font_conv 1.5.3
with the options of LVGL's scripts/built_in_font/built_in_font_gen.py.

Usage: python3 ui/tools/gen_reader_fonts.py --font /path/Montserrat-Medium.ttf --converter /path/lv_font_conv/lv_font_conv.js"""
from pathlib import Path
import argparse, subprocess
root = Path(__file__).resolve().parents[1]
RANGE = '0x20-0x24F,0x2013,0x2014,0x2018,0x2019,0x201C,0x201D,0x2022,0x2026,0x2212'
p = argparse.ArgumentParser(); p.add_argument('--font', required=True); p.add_argument('--converter', required=True); a = p.parse_args()
font = Path(a.font).resolve()
for size in (14, 16, 18, 20, 22, 24, 26, 28):
    name = f'font_reader_{size}'; out = root / (name + '.c')
    subprocess.run(['node', a.converter, '--no-compress', '--no-prefilter', '--bpp', '4', '--size', str(size), '--font', str(font),
                    '-r', RANGE, '--format', 'lvgl', '--force-fast-kern-format', '--lv-font-name', name, '-o', str(out)], check=True)
    out.write_text(out.read_text().replace(str(font), font.name).replace(str(out), out.name).rstrip() + '\n')
