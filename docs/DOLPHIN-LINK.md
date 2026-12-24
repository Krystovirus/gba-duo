# The link to Dolphin over the network (GBA Duo)

A GBA in GBA Duo can be plugged into a GameCube in Dolphin running on another
device on the same network, as if a GBA link cable joined them: Metroid Prime
and Metroid Fusion's unlocks, Zelda: Four Swords Adventures, Wind Waker's Tingle
Tuner, Pokémon Colosseum / XD and Box, Final Fantasy Crystal Chronicles, Sonic
Adventure's Chao and the rest.

## Picked in the game list

Settings > Controls > Dolphin link in the game list picks a Dolphin Duo before
any game: the cable then goes in by itself when a GBA game (or GBA without a
cartridge, docs/NO-CARTRIDGE.md) starts, and again with every game after, until
the row is stepped to Off. If Dolphin isn't ready yet (no port set, the GameCube
game not started), GBA Duo tries again every 3 seconds while the game runs.
The search runs from GBA Duo's start (`dlink_init`) to its end (`dlink_shutdown`).

## For players

1. In Dolphin Duo (or any Dolphin) set a GameCube port to **GBA (network)**
   ("GBA (TCP)" in desktop Dolphin) and start the GameCube game.
2. In GBA Duo start the GBA game, open the pause menu, page **Controls**, and
   step the first row, **Dolphin link**, from Off to the Dolphin it found.
   Both devices must be on the same Wi-Fi (or one on the other's hotspot).
3. To unplug: step the row back to Off, or close either game.

While linked, rewind is off (the GameCube can't go back with the GBA).

## How it works

- The cable: Dolphin's GBA (TCP) device listens on TCP 54970 (data) and 49420
  (clock), on every network address. mGBA's `GBASIODolphin` driver is the GBA's
  end: the clock socket carries the GameCube's time slices (the GBA runs in step
  with them), the data socket the JOY Bus commands and the GBA's answers.
  `src/dlink.c` opens both sockets on its own thread (3 s at most each) and plugs
  the driver into the game's core between frames (`dlink_service`, also while the
  menu is open), keeping the driver the game had before (the Game Boy Player's)
  to put back when it's unplugged. A socket the other end closed unplugs it.
- Finding Dolphin: every 1.5 s GBA Duo broadcasts `GBA-DUO-QUERY 1\n` to UDP
  54971 (255.255.255.255 and each network's own broadcast address). Dolphin Duo
  answers to the sender, and also broadcasts now and then to UDP 54972, with

      DOLPHIN-DUO-GBA 1
      name=<the device's name>
      ports=<the GameCube ports set to GBA (network), e.g. 1,2>
      free=<how many of them have no GBA yet>

  A Dolphin not heard from for 6 s leaves the list. On Android GBA Duo holds a
  Wi-Fi multicast lock while it runs (many phones drop broadcasts without one).
- Tests: `GBADS_DOLPHIN=<address>` links at once at the start. A stand-in Dolphin
  (answers queries, takes both connections, sends a clock slice and JOY_RESET and
  reads the GBA's `00 04 xx`) found the GBA Duo on the network and was answered,
  and its closing the link unplugged it (Dec 24, 2026).
