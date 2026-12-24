/* Made by tools/make_gbc_palettes.py from SameBoy's Game Boy Color boot ROM source
 * (third_party/sameboy-boot/cgb_boot.asm, Copyright (c) 2015-2026 Lior Halphon, Expat
 * licence: third_party/sameboy-boot/LICENSE). Don't edit: run the tool again. */

#include "gbc_palettes.h"
#include <string.h>

static const uint8_t sums[94] = { 0x00, 0x88, 0x16, 0x36, 0xD1, 0xDB, 0xF2, 0x3C, 0x8C, 0x92, 0x3D, 0x5C, 0x58, 0xC9, 0x3E, 0x70, 0x1D, 0x59, 0x69, 0x19, 0x35, 0xA8, 0x14, 0xAA, 0x75, 0x95, 0x99, 0x34, 0x6F, 0x15, 0xFF, 0x97, 0x4B, 0x90, 0x17, 0x10, 0x39, 0xF7, 0xF6, 0xA2, 0x49, 0x4E, 0x43, 0x68, 0xE0, 0x8B, 0xF0, 0xCE, 0x0C, 0x29, 0xE8, 0xB7, 0x86, 0x9A, 0x52, 0x01, 0x9D, 0x71, 0x9C, 0xBD, 0x5D, 0x6D, 0x67, 0x3F, 0x6B, 0xB3, 0x46, 0x28, 0xA5, 0xC6, 0xD3, 0x27, 0x61, 0x18, 0x66, 0x6A, 0xBF, 0x0D, 0xF4, 0xB3, 0x46, 0x28, 0xA5, 0xC6, 0xD3, 0x27, 0x61, 0x18, 0x66, 0x6A, 0xBF, 0x0D, 0xF4, 0xB3 };
static const uint8_t pick[94] = { 0, 4, 5, 35, 34, 3, 31, 15, 10, 5, 19, 36, 7, 37, 30, 44, 21, 32, 31, 20, 5, 33, 13, 14, 5, 29, 5, 18, 9, 3, 2, 26, 25, 25, 41, 42, 26, 45, 42, 45, 36, 38, 26, 42, 30, 41, 34, 34, 5, 42, 6, 5, 33, 25, 42, 42, 40, 2, 16, 25, 42, 42, 5, 0, 39, 36, 22, 25, 6, 32, 12, 36, 11, 39, 18, 39, 24, 31, 50, 17, 46, 6, 27, 0, 47, 41, 41, 0, 0, 19, 34, 23, 18, 29 };
#define FIRST_DUP 65
static const char dup4th[] = "BEFAARBEKEK R-URAR INAILICE R";
static const uint8_t combos[55][3] = { { 16, 16, 116 }, { 72, 72, 72 }, { 80, 80, 80 }, { 96, 96, 96 }, { 36, 36, 36 }, { 0, 0, 0 }, { 108, 108, 108 }, { 20, 20, 20 }, { 48, 48, 48 }, { 104, 104, 104 }, { 64, 32, 32 }, { 16, 112, 112 }, { 16, 8, 8 }, { 12, 16, 16 }, { 16, 116, 116 }, { 112, 16, 112 }, { 8, 68, 8 }, { 64, 64, 32 }, { 16, 16, 28 }, { 16, 16, 72 }, { 16, 16, 80 }, { 76, 76, 36 }, { 15, 15, 44 }, { 68, 68, 8 }, { 16, 16, 8 }, { 16, 16, 12 }, { 112, 112, 0 }, { 12, 12, 0 }, { 0, 0, 4 }, { 72, 88, 72 }, { 80, 88, 80 }, { 96, 88, 96 }, { 64, 88, 32 }, { 68, 16, 52 }, { 111, 0, 56 }, { 111, 16, 60 }, { 76, 91, 36 }, { 64, 112, 40 }, { 16, 92, 112 }, { 68, 88, 8 }, { 16, 0, 8 }, { 16, 112, 12 }, { 112, 12, 0 }, { 12, 112, 16 }, { 84, 112, 16 }, { 12, 112, 0 }, { 100, 12, 112 }, { 0, 112, 32 }, { 16, 12, 112 }, { 112, 12, 24 }, { 16, 112, 116 }, { 120, 120, 120 }, { 124, 124, 124 }, { 112, 16, 4 }, { 0, 0, 8 } };
static const uint32_t colours[128] = {
	0xFFFFFF, 0xFFAD63, 0x843100, 0x000000, 0xFFE7C6, 0xCE9C84, 0x846B29, 0x5A3108, 0xFFFFFF, 0x8C8CDE, 0x52528C, 0x000000, 0xFFFFFF, 0x7BFF31, 0x008400, 0x000000, 0xFFFFFF, 0xFF8484, 0x943939, 0x000000, 0xFFFFFF, 0xA5A5A5, 0x525252, 0x000000, 0xFFFFFF, 0xFFFF00, 0x7B4A00, 0x000000, 0xFFFFFF, 0x7BFF00, 0xB57300, 0x000000, 0xFFFFFF, 0xADAD84, 0x42737B, 0x000000, 0xA59CFF, 0xFFFF00, 0x006300, 0x000000, 0xFFFFCE, 0x63EFEF, 0x9C8431, 0x5A5A5A, 0xB5B5FF, 0xFFFF94, 0xAD5A42, 0x000000, 0xFFFFA5, 0xFF9494, 0x9494FF, 0x000000, 0xFFFF9C, 0x94B5FF, 0x639473, 0x003939, 0x6BFF00, 0xFFFFFF, 0xFF524A, 0x000000, 0x52DE00, 0xFF8400, 0xFFFF00, 0xFFFFFF, 0xFFFFFF, 0xFF7300, 0x944200, 0x000000, 0xFFC642, 0xFFD600, 0x943900, 0x4A0000, 0xFFFFFF, 0x52FF00, 0xFF4200, 0x000000, 0xFF6352, 0xD60000, 0x630000, 0x000000, 0xFFFFFF, 0xFF9C00, 0xFF0000, 0x000000, 0xFFFFFF, 0x00FF00, 0x318400, 0x004A00, 0xFFFFFF, 0x5ABDFF, 0xFF0000, 0x0000FF, 0xFFFFFF, 0xFFFF7B, 0x0084FF, 0xFF0000, 0xFFFFFF, 0xFFFF00, 0xFF0000, 0x000000, 0xFFFF00, 0xFF0000, 0x630000, 0x000000, 0xFFFFFF, 0xFFCE00, 0x9C6300, 0x000000, 0x000000, 0x008484, 0xFFDE00, 0xFFFFFF, 0xFFFFFF, 0x63A5FF, 0x0000FF, 0x000000, 0xFFFFFF, 0x7BFF31, 0x0063C6, 0x000000, 0xFFFFFF, 0x52FFFF, 0xFF52FF, 0x000000, 0xC6DE8C, 0x84A563, 0x396339, 0x081810
};
static const uint8_t keyCombos[12] = { 1, 48, 5, 8, 0, 40, 43, 3, 6, 7, 28, 49 };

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
