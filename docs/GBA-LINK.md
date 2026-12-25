# GBA link: GBA Duos over Wi-Fi (up to four GBAs, or two Game Boys)

The link cable between two GBAs, with the two players on two devices on the same
network: multiplayer races and battles, trades, anything a game does over its
cable. `src/glink.c` (`glink.h`); the menu row is Controls > GBA link.

## For players

The link can be made in the game list before any game (Settings > Controls >
GBA link), and that is the steadier way: everyone links first, then starts a
game, and the cable goes in once every player's game is on (and again with the
next games, until GBA link is stepped to Off). Pausing or ending a game takes the
cable out for all; starting it again puts it back in. It works from the pause
menu too, as below.

1. Start a game in GBA Duo on both devices (the same game, or two that link
   with each other: Pokémon Red and Gold, Ruby and Sapphire), on the same Wi-Fi.
   Both GBA games, or both Game Boy / Game Boy Color ones.
2. On one device, pause, open Controls and step GBA link to the other device
   (it is found by itself: no address to type).
3. On the other device, GBA link says that one asks to link: press ‹ or › to
   accept. The device that accepts is player 1. A third and a fourth GBA ask
   player 1 the same way (Game Boy games: two players). Each new player sends
   the games over again, so link everyone before choosing the game's link mode.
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
Game Boy and Game Boy Color games use mGBA's Game Boy cable (`GBSIOLockstep`,
src/gb/sio/lockstep.c), the older kind that leaves to the frontend who sleeps and
how many cycles the second Game Boy may run: glink.c does it as mGBA's own
MultiplayerController does (`gbl_*`), per Game Boy.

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
- On the Game Boy cable, which lets the second Game Boy run on freely while no
  byte is going across, the one behind in frames runs first (the second one when
  they're level).
- **Player 2 says its mode again** (GBA) after the attach: mGBA's cable only tells the
  other GBA a mode when it changes, and both games may already be in theirs
  (then player 1 never sees player 2 ready).

The network: UDP broadcasts on 54981 (`GBA-DUO-LINK 1`, with an id, the device's
name, the game and its code, every 1.5 s, and straight to each device heard;
for 30 s after the start, and when A is pressed on GBA link with nothing found
(`glink_search`), to every address of the device's networks too, `netsweep.h`;
Android needs the multicast lock GbaDsActivity takes), the cable on TCP 54980 (messages: a type, a 4-byte length,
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
the race running on both); a small Game Boy ROM made for the test (one Game Boy
sending 10, 11, 12..., the other answering with what it got plus one): every
byte as it should be on both, the memory the same.

`mGBA` is built for release (NDEBUG): glink.c defines NDEBUG before mGBA's
headers, or the Game Boy cable's structures (debugging fields under
`#ifndef NDEBUG`) come out another size than the library's.

## Up to four

The session lives as long as GBA Duo runs (`glink_init` .. `glink_shutdown`), not a
game: each device tells player 1 when its game starts or ends (READY), and player
1's roster says whether every game is on (and all GBA games, or all Game Boy ones,
and no more than two of those). Only then do the games go over.

Player 1 has a cable to each other device and passes on what each sends (the
buttons, the games, the memory sums); the others have one, to player 1. Every
device runs every player's GBA. Each time a player joins or leaves, player 1
sends a new roster (a new epoch): every device takes its own game's state again
and every game goes over again. The GBAs attach in the players' order on every
device; players 2-4 come in with no mode and then say theirs (one event each:
mGBA's cable holds eight a player until they run). The GBA that runs next is the
last one awake (player 1 when the others sleep).

Checked (Dec 24, 2026) with `tools/linktest` (N GBAs on the cable in one process,
the way glink.c runs them; `make tools`): Sonic Advance 3's Multi-pak with three
and with four players, from the menu to a race (four: Sonic & Cream against Tails
& Amy), no cable warnings; and over the network with four instances, the buttons
played by frame (`GBADS_GBALINK_KEYS`), the roster held until all four were in
(`GBADS_GBALINK_MIN=4`): every device's memory the same as linktest's run from the
same start states and buttons at all 120 checks (`GBADS_GBALINK_DEBUG` writes
them, `start-P<n>-e<epoch>.ss` and `keys-P<n>-e<epoch>.txt`, for linktest's
`GLT_STATE<n>` / `GLT_KEYS<n>`). (An earlier "Communication error" on players 2
and 3 was the test's: player 1's instance quit first, and the games saw the cable
come out.)

A Game Boy byte already on its way out when the cable goes in is sent again
through the cable (or the game waits for it forever).

## Known limits

- A GBA game and a Game Boy game can't link with each other (neither could the
  real ones, except through a GBA in Game Boy mode with the Game Boy's cable).
- Game Boy games: two players (mGBA has no Four Player Adapter).
- A game whose second-screen profile writes into the game (the SNES layout's
  camera pan) doesn't while linked.
- Boktai's sunlight, a tilt or gyro cartridge: each device's own setting reaches
  only its own game, so the other device's copy can differ.
