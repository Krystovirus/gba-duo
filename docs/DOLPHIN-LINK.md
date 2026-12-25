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
- Finding Dolphin: every 1.5 s GBA Duo sends `GBA-DUO-QUERY 1\nname=<device>\n` to UDP
  54971: by broadcast (255.255.255.255 and each network's own broadcast address)
  and straight to each Dolphin found and the one picked. For 30 s after the app
  starts, and for 30 s each time A is pressed on Dolphin link with nothing found
  (`dlink_search`), it also goes to every address of the device's networks
  (`netsweep.h`: the whole network up to a /22, else the /24 round the device;
  48 a step, a round every 2 s), for routers, guest networks and phones that
  drop broadcasts. Dolphin Duo (`GbaNetDiscovery.kt`, while the app is open,
  not only in a game) answers to the sender, and also sends every 2 s to UDP
  54972, by broadcast and to each GBA Duo heard; its port page's Find GBA Duo
  sends it to every address of its networks for 30 s. The beacon:

      DOLPHIN-DUO-GBA 1
      name=<the device's name>
      ports=<the GameCube ports set to GBA (network), e.g. 1,2>
      free=<how many of them have no GBA yet> (desktop Linux only)

  A Dolphin not heard from for 6 s leaves the list. On Android GBA Duo holds a
  Wi-Fi multicast lock while it runs (many phones drop broadcasts without one).
- Tests: `GBADS_DOLPHIN=<address>` links at once at the start. A stand-in Dolphin
  (answers queries, takes both connections, sends a clock slice and JOY_RESET and
  reads the GBA's `00 04 xx`) found the GBA Duo on the network and was answered,
  and its closing the link unplugged it (Dec 24, 2026).


## GBA inside Dolphin

Over the GBA (TCP) cable each of the GameCube's commands waits for this device's answer across
the network: on Wi-Fi loading a program (Wind Waker's Tingle Tuner) takes minutes and games run
frame by frame, and any pause here (a screenshot, the menu) breaks the cable. So the better way:
in Dolphin Duo set the GameCube port to **GBA (Integrated)**: its GBA runs in Dolphin, beside the
GameCube, as on a PC, and this device only shows that GBA's picture and sends its buttons
(Settings > Controls > **GBA inside Dolphin**, after picking the Dolphin in Dolphin link; no
BIOS needed here, Dolphin's own is used). `src/dremote.c`: the game list starts the
no-cartridge file with `emu_nocart_nobios`, its core never runs (`emu.frameHook`); a thread
connects to the beacon's `screen=` port (Dolphin Duo's GbaRemoteServer, TCP 54973):

- here -> Dolphin: `GBA-DUO-SCREEN 1` / `name=` / `port=0` / an empty line, then `K` + u16 GBA
  keys when they change and every 100 ms;
- Dolphin -> here: `H` + the port held (or `N`: none free), then `F` + u16 width + u16 height +
  u32 size + zlib of width x height BGR555 pixels, when the picture changes and once a second.

- Dolphin -> here: `A` + u32 sample rate + u16 frames + s16 stereo samples: the GBA's sound
  (Dolphin's mixer leaves it out while this device holds the GBA); it goes into this core's
  audio buffer at the next frame, resampled to its rate.

Keys go out the moment they change (the game's thread wakes the link's through a pipe), and
the newest picture is shown at the next frame. The beacon's `eports=` lists the ports set to
GBA (Integrated). Tests: `GBADS_DOLREMOTE=1 GBADS_DOLPHIN=<address>` starts the
no-cartridge file given as GBA inside Dolphin.
