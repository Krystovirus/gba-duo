# GBA link: two GBA Duos over Wi-Fi

The link cable between two GBAs, with the two players on two devices on the same
network: multiplayer races and battles, trades, anything a game does over its
cable. `src/glink.c` (`glink.h`); the menu row is Controls > GBA link.

## For players

1. Start a GBA game in GBA Duo on both devices (the same game, or two that link
   with each other), on the same Wi-Fi.
2. On one device, pause, open Controls and step GBA link to the other device
   (it is found by itself: no address to type).
3. On the other device, GBA link says that one asks to link: step to it to
   accept. The device that accepts is player 1.
4. The games' copies go over (a few seconds), then both games carry on with the
   cable in. In the game, choose its link mode (Multi-pak, Link, Trade...) as
   with a real cable.

While the cable is in: no rewind, no fast forward, no loading states, no
restart, no cheats (they come back when it comes out). Pausing on one device
holds both games ("Waiting for ..." on the other). Both devices need the same
version of GBA Duo. The cable comes out when either game ends, when GBA link is
stepped to Off, or when the other device goes away.

## How it works

Each device runs both GBAs: its own game, and a copy of the other player's
(the ROM as played and a state of it, sent when the cable goes in; the copy's
battery save is never written anywhere but `<state_dir>/link/`, removed after).
mGBA's own link cable (`GBASIOLockstepCoordinator`, src/gba/sio/lockstep.c)
joins them on the game's thread, driven by `mLockstepUser` sleep / wake flags
(`hook` in glink.c, called by `emu_frame` through `Emu.frameHook`).

Only the buttons go over the network: each frame's, `DELAY` (4) frames before
the frame they're for. The cartridge clock is fixed (player 1's start time plus
each GBA's frames), so games with a clock come out the same. Both devices then
run the same two games from the same states with the same buttons, so they run
the same: every `HASH_EVERY` (120) frames each GBA's EWRAM and IWRAM are
hashed and compared with the other device's; a difference takes the cable out
("stopped matching").

Two things make mGBA's cable run the same way on both devices:

- **The order the two GBAs run in** depends only on the cable's state, never on
  which one is the device's own: player 2's GBA whenever it is awake, else
  player 1's. (Player 2 first: each of player 1's waits is answered by the event
  it waits for. With player 1 first, the acknowledgement of the mode player 1
  sends at the attach answered player 1's next wait, and from then on every
  transfer finished before player 2 had put its data in: Sonic Advance 3 sat at
  "Checking communication".)
- **Player 2 says its mode again** after the attach: mGBA's cable only tells the
  other GBA a mode when it changes, and both games may already be in theirs
  (then player 1 never sees player 2 ready).

The network: UDP broadcasts on 54981 (`GBA-DUO-LINK 1`, with an id, the device's
name, the game and its code, every 1.5 s; Android needs the multicast lock
GbaDsActivity takes), the cable on TCP 54980 (messages: a type, a 4-byte length,
the bytes: HELLO, ACCEPT, START (player 1's clock), BLOB (the ROM, the state),
INPUT, HASH, BYE). If both devices ask each other at once, the one with the
larger id accepts the other's asking.

## Testing without devices

Two instances on one machine: `GBADS_GBALINK_PORT=<port>` makes an instance
listen there, `GBADS_GBALINK=127.0.0.1:<port>` asks that one at the start, and
`GBADS_GBALINK_ACCEPT=1` accepts any asking at once. `GBADS_GBALINK_DEBUG=1`
logs each GBA's link registers every 30 frames and writes the hashed memory to
`<state_dir>/link/P<n>-<frame>.ram`; `GBADS_MGBA_SIO_LOG=1` (`=2`) lets mGBA's
cable warnings (everything it logs) through.

Checked this way (Dec 24, 2026): Metroid Fusion with different buttons on each
side (memory the same at every check), and Sonic Advance 3's Multi-pak mode
from its menu to a race (Communication successful, both players' characters,
the race running on both).

## Known limits

- GBA games only; Game Boy and Game Boy Color games have no GBA link yet.
- Two players. Four Swords and other four-player games link two of them.
- A game whose second-screen profile writes into the game (the SNES layout's
  camera pan) doesn't while linked.
- Boktai's sunlight, a tilt or gyro cartridge: each device's own setting reaches
  only its own game, so the other device's copy can differ.
