# Both have the game: can the two copies share enemies?

SkyLink's "Both have the game" has each player run their own copy of the game and sends only the
controller, the position and the figure over the link (`src/hooks/together_block.h`). Enemies, chests
and loot are each game's own, so the two worlds drift apart: one player's chest is still closed for
the other.

This is what the game itself allows, found on 2026-12-26 with the watcher in `src/hooks/scout_hook.cpp`
(off unless `--together_scout=true`; it only reads the game and writes to the log).

## What the levels hold

`rom/levels/<level>/mission.str` is `strm`, then one zlib stream from offset 20 (54-86 MB inflated).
In it is the level's string table, and every placed object in the level has its own name there:

| level | placed instances | of them enemies |
| --- | --- | --- |
| level_001 (Shattered Island) | 322 | 41, in 11 kinds (`Chompy_Barrel_1_` ... ) |
| level_014 | 200 | 30, in 9 kinds (`K_Enemy_Troll_Near_Intro_...`) |
| level_026 | 175 | 6 chompies, plus barrels, chests, gems, coins and food |
| level_027 (the Ruins) | 606 | the hub: barrels, pottery, clams, sheep |
| level_000 | 1 | and two spawners, `EnemySpawner01` and `EnemySpawner02` |

Chests, gems, coins and food are named the same way (`Chest_1_`, `gem_emerald_3_`,
`treasure_elves_coin_copper_8_`). Both players load the same level file, so a name means the same
object in both games: it is an id the two copies already agree on, with nothing to send first.

## What the game's own scripts can do with a name

Each object script in a level runs as a Lua thread of its own, and its environment holds the level's
calls. The port can reach one of those environments (`gather_hook.cpp` already does, to let the
object scripts see player 3), and from there:

- `object("Barrel_1_")` gives a handle (userdata) for that name, or nothing if there is no such object.
- The handle has `position()`, `alive()`, `delete()`, `deleteObj()`, `moveTo()`, `moveRelative()`,
  `lookat()`, `rotation()`, `scale()`, `direction()`, `setAlpha()`, `setColor()`, and the tables
  `collision` and `trigger`. The environment also has `spawn`, `spawnPlacedLoot`, `spawnThrownLoot`,
  `getNearestPlayer`, `distanceFromPlayer` and `level_end`.
- It has **no** health, damage or kill call. A Skylander's hit is not something a script can make.

In the Ruins, with the game running: `Barrel_1_` was there and `alive()` was true; `delete()` took it
away; `object("Barrel_1_")` then gave nothing while `Barrel_10_` and `Barrel_11_` were still there.
That is both halves of a shared event, in the game's own words.

## What is shared now

`src/hooks/loot_hook.cpp` shares the gold, and nothing else (`together_loot`, on by default):

- When a level starts, the level's own `mission.str` is unpacked on a thread of its own and every name in it that is a
  chest, gem, coin, nugget or moneybag is kept in `<user data>\cache\loot_<Level_001>.txt`, so it is read once ever.
- The game is then asked which of those names it really holds, and from then on about 25 of them four times a second,
  through its own `object(name)`. A name the level no longer finds is one this player has taken.
- That name goes into the shared block (`together_block.h`: each side has a ring of its last 32 events, with the level
  it belongs to), SkyLink sends it over the link as a `kLoot` message and sends it again until the friend says they have
  it, and the friend's game calls `delete()` on that name. A piece taken this way is struck off the list there, so
  nobody tells anybody about the same piece twice.

What is left alone on purpose: keys, Soul Gems, story tablets, food, hats and Legendary Treasures. Taking one of those
away would rob the friend of something they need or can only get once, so each player keeps their own.

The limits to be honest about:

- It only holds while you are both **in the same level**. What one of you takes while the other is elsewhere is not
  waiting for them when they get there.
- Only what the level itself places is shared. Gold that falls out of a barrel or a chest is made as it falls, has no
  name of its own, and is each game's own.
- Enemies are not shared. The same way would work -- a defeated enemy's name, and `delete()` on the other side -- but
  the friend would see it vanish rather than die: no death, no loot of its own, no XP there.
- Enemies that come out of a spawner (`EnemySpawner01`) have no name in the level file at all.
- `level_switch("level_001")` answers true but leaves the game on a black screen, so there is no shortcut into a level
  for testing; a test run has to play its way in.

## When the launcher and the game don't match

SkyLink makes the shared part and writes a version number into it; the game only opens it, and the two have to agree.
0.9.0 raised that number from 1 to 2 to make room for the loot, so a game and a launcher from either side of it can't
play along -- and both PCs have to be built again, the launcher with `build.bat` and the game with `just build-release`.

The game now says so, once, in the log and on the screen:

    SkyLink: both have the game is off. SkyLink shares version 1 of the shared part and this game
    wants 2, so the two can't play along. Build the launcher again (SkyLink's build.bat), and the
    friend's PC as well.

It used to say nothing at all. The version sat inside the block, and a newer SkyLink makes a *bigger* block, so asking
Windows for the whole of an older one failed on the spot and the check inside it never ran: "Both have the game" simply
did nothing, with no reason anywhere. The magic word and the version are the first two words of the block and don't
move, so they are read on their own first, before the rest of it.

## How to look again

    ssarecompiled.exe --together_scout=true --together_scout_find=Barrel_1_,Barrel_10_
    ssarecompiled.exe --together_scout=true --together_scout_find=Barrel_1_ --together_scout_delete=true
    ssarecompiled.exe --together_scout=true --together_scout_take=Chest_1_
    ssarecompiled.exe --together_scout=true --together_scout_lua=<a file of Lua>

The first asks the running level about those names and writes what it finds to the log; the second also takes the first
one away; the third puts player 1 on top of that one, again and again, to see whether taking it makes the name go away;
the last runs a file of your own in the game's Lua once a level, with `f` as the level's `object(name)`. All of them do
nothing at all unless `together_scout` is on.
