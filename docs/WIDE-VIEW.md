# Wide view (GBA Duo)

Display > Wide view draws the game 16:9: a Game Boy game from its tile map, a GBA
game as a widescreen patch would (two more renderers looking a margin to each side).

## Rules

- **WV-1** Auto (the default): on only in the games on the list in `src/game.c`
  (`wideList`, marked good), whose margins were seen to come out as the game's own
  picture; off in every other game.
- **WV-2** 16:9: on in every game, but off in the games on the list marked as leaving
  leftovers at the edges (pieces of tiles, copies of the playfield, letters), unless the
  game has 16:9 as its own setting (This game in the menu).
- **WV-3** Off: off in every game.

## The list

From one run of every game in the owner's library (122 games, Dec 24, 2026): each run
headless for a minute, START and A pressed now and then, three pictures looked at. 37
games good, 24 with leftovers, 61 whose margins are black or a plain fill (left off by
Auto: nothing to gain). A game is found by its code, or by its ROM's CRC32 where it has
none (homebrew). Many runs saw only menus or intros: a game can be moved on the list
once it has been played further.
