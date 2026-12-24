# GBA without a cartridge

A GBA with nothing in its slot, for a GameCube game that sends the GBA a program
of its own over the link cable: The Legend of Zelda: The Wind Waker's Tingle
Tuner, Pac-Man Vs., Final Fantasy Crystal Chronicles' maps and others. On the
real hardware no cartridge was needed: the GameCube downloads the program into
the GBA's memory, and the GBA's BIOS runs it.

## For players

1. Put your GBA BIOS in GBA Duo's data folder as `bios/gba_bios.bin` (the same
   file Settings > System > GBA BIOS uses; it needn't be switched on there).
2. In Dolphin Duo, set the GameCube port to GBA (network) and start the game.
3. In GBA Duo's game list: Settings > Controls > Dolphin link: pick the Dolphin
   Duo. Then GBA without a cartridge, just below.
4. GBA Duo starts the BIOS (the Nintendo logo, then a blank screen) and the cable
   goes in by itself. In the GameCube game, use the feature (Wind Waker: the
   Tingle Tuner from the items). The program comes over and runs.

## How it works

The game list writes a small file, `<state_dir>/link/GBA without a cartridge.gba`:
a GBA header only, title `NO CARTRIDGE`, code `GDNC`, so the rest of the app
starts it as any game. `emu_open` (emu.c) sees that header (`emu_is_nocart_file`),
loads no ROM (mGBA's `GBALoadNull`, an empty slot) and the player's BIOS from
`emu_nocart_bios`, started from the beginning (not skipped: the BIOS is what
waits for the program and runs it). No battery save. The Dolphin link is mGBA's
own GBASIODolphin cable, as for any game (docs/DOLPHIN-LINK.md).

Checked (Dec 25, 2026): without the BIOS file the row says where to put it; with
Nintendo's BIOS the empty GBA shows GAME BOY on white and waits, as the real one
does with no cartridge; the cable to a stand-in Dolphin goes in by itself. The
download itself (Wind Waker's Tingle Tuner) needs Dolphin: not tried here.
