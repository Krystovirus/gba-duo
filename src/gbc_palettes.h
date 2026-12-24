/* The Game Boy Color's palettes for games made for the plain Game Boy (src/gbc_palettes.c,
 * made by tools/make_gbc_palettes.py from SameBoy's boot ROM source). Colours are 0xRRGGBB, in
 * mGBA's gb.pal order: the background's four, then sprite palette 0's, then sprite palette 1's. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* the palette the Game Boy Color picks for a game by its title (h: the header from 0x100);
 * false when it isn't in the boot ROM's list (out is then its default palette) */
bool gbc_palette_for(const uint8_t* h, uint32_t out[12]);
/* the palettes picked by holding a direction (and A or B) as the Game Boy Color starts:
 * 0 Right, 1 Left, 2 Up, 3 Down, 4 Right + A, 5 Left + A, 6 Up + A, 7 Down + A,
 * 8 Right + B, 9 Left + B, 10 Up + B, 11 Down + B */
void gbc_palette_keys(int n, uint32_t out[12]);
