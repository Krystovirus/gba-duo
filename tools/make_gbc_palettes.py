#!/usr/bin/env python3
"""Makes src/gbc_palettes.c from SameBoy's Game Boy Color boot ROM source
(third_party/sameboy-boot/cgb_boot.asm, Expat licence): the palettes a Game Boy
Color gives a game made for the plain Game Boy (picked by its title, as the boot
ROM does), and the twelve a player picks with the D-pad and A / B at start-up.

  python3 tools/make_gbc_palettes.py
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASM = os.path.join(ROOT, "third_party", "sameboy-boot", "cgb_boot.asm")
OUT = os.path.join(ROOT, "src", "gbc_palettes.c")


def section(lines, start, stop):
    i = next(n for n, l in enumerate(lines) if l.startswith(start))
    out = []
    for l in lines[i + 1:]:
        if stop(l):
            break
        out.append(l)
    return out


def main():
    lines = open(ASM, encoding="utf-8").read().split("\n")
    # title checksums, and where the ones that also need the 4th letter begin
    sums, firstDup = [], None
    i = next(n for n, l in enumerate(lines) if l.startswith("TitleChecksums:"))
    for l in lines[i + 1:]:
        if l.startswith("FirstChecksumWithDuplicate:"):
            firstDup = len(sums)
            continue
        if l.startswith("ChecksumsEnd:"):
            break
        m = re.match(r"\s*db \$([0-9A-Fa-f]{2})", l)
        if m:
            sums.append(int(m.group(1), 16))
    idx = []
    for l in section(lines, "PalettePerChecksum:", lambda l: l.startswith("Dups4thLetterArray:")):
        m = re.match(r"\s*palette_index\s+(\d+)", l)
        if m:
            idx.append(int(m.group(1)))
    letters = None
    for l in section(lines, "Dups4thLetterArray:", lambda l: l.startswith(";")):
        m = re.match(r'\s*db "(.*)"', l)
        if m:
            letters = m.group(1)
    combos = []  # (obj0, obj1, bg) as colour indexes into the palette list
    for l in section(lines, "PaletteCombinations:", lambda l: l.startswith("Palettes:")):
        m = re.match(r"\s*(raw_)?palette_comb\s+([^;]+?)\s*;", l)
        if not m:
            continue
        vals = [eval(v, {}) for v in m.group(2).split(",")]
        combos.append(tuple(v if m.group(1) else v * 4 for v in vals))
    colours = []
    for l in section(lines, "Palettes:", lambda l: l.startswith("KeyCombinationPalettes:")):
        m = re.match(r"\s*dw (.*?)\s*;", l)
        if m:
            colours += [int(v.strip().lstrip("$"), 16) for v in m.group(1).split(",")]
    keys = []
    for l in section(lines, "KeyCombinationPalettes:", lambda l: not l.strip() or l.startswith("SECTION")):
        m = re.match(r"\s*palette_comb_id\s+(\d+)\s*;\s*\d+,\s*(.*)", l)
        if m:
            keys.append((int(m.group(1)), m.group(2).strip()))
    assert len(sums) == len(idx), (len(sums), len(idx))
    assert firstDup is not None and letters and len(letters) == len(sums) - firstDup, (firstDup, len(letters or ""), len(sums))
    keys = keys[:12]  # (the rest are SameBoy's own, not the Game Boy Color's)

    def rgb(c):
        r, g, b = c & 31, (c >> 5) & 31, (c >> 10) & 31
        return ((r << 3 | r >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (b << 3 | b >> 2)

    o = []
    o.append("/* Made by tools/make_gbc_palettes.py from SameBoy's Game Boy Color boot ROM source\n"
             " * (third_party/sameboy-boot/cgb_boot.asm, Copyright (c) 2015-2026 Lior Halphon, Expat\n"
             " * licence: third_party/sameboy-boot/LICENSE). Don't edit: run the tool again. */\n")
    o.append('#include "gbc_palettes.h"\n#include <string.h>\n')
    o.append("static const uint8_t sums[%d] = { %s };" % (len(sums), ", ".join("0x%02X" % s for s in sums)))
    o.append("static const uint8_t pick[%d] = { %s };" % (len(idx), ", ".join(str(v) for v in idx)))
    o.append("#define FIRST_DUP %d" % firstDup)
    o.append('static const char dup4th[] = "%s";' % letters)
    o.append("static const uint8_t combos[%d][3] = { %s };" % (len(combos), ", ".join("{ %d, %d, %d }" % c for c in combos)))
    o.append("static const uint32_t colours[%d] = {\n\t%s\n};" % (len(colours), ", ".join("0x%06X" % rgb(c) for c in colours)))
    o.append("static const uint8_t keyCombos[12] = { %s };" % ", ".join(str(k) for k, _ in keys))
    o.append("""
static void fill(int combo, uint32_t out[12]) {
	const uint8_t* c = combos[combo];
	for (int i = 0; i < 4; ++i) {
		out[i] = colours[c[2] + i];     /* background */
		out[4 + i] = colours[c[0] + i]; /* sprites, palette 0 */
		out[8 + i] = colours[c[1] + i]; /* sprites, palette 1 */
	}
}

bool gbc_palette_for(const uint8_t* h, uint32_t out[12]) {
	/* h: the cartridge header from 0x100. Only Nintendo's games are looked up, as the boot ROM does */
	bool nintendo = h[0x4B] == 0x33 ? (h[0x44] == '0' && h[0x45] == '1') : h[0x4B] == 0x01;
	int combo = pick[0];
	bool found = false;
	if (nintendo) {
		uint8_t sum = 0;
		for (int i = 0; i < 16; ++i) sum += h[0x34 + i];
		for (int i = 0; i < (int) sizeof(sums); ++i) {
			if (sums[i] != sum) continue;
			if (i >= FIRST_DUP && (uint8_t) dup4th[i - FIRST_DUP] != h[0x37]) continue;
			combo = pick[i] & 0x7F, found = true;
			break;
		}
	}
	fill(combo, out);
	return found;
}

void gbc_palette_keys(int n, uint32_t out[12]) {
	if (n < 0 || n >= 12) n = 0;
	fill(keyCombos[n], out);
}
""")
    open(OUT, "w").write("\n".join(o))
    print("wrote", OUT, len(sums), "titles,", len(combos), "combinations;", ", ".join(k for _, k in keys))


if __name__ == "__main__":
    sys.exit(main())
