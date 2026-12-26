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

## What that means for sharing

Sharing the enemies themselves is out: the game runs on real time (`wait = wait + dt` in its own
scripts) at whatever frame rate each PC manages, so two copies of the same fight drift apart in
seconds, and there is no way to hand one game's enemy positions to the other without running the
whole fight twice.

Sharing the *events* fits what the game gives:

- Each game watches the named objects it cares about (`alive()`, or whether `object(name)` still
  finds them) and sends "this one is gone" over the link.
- The other game calls `delete()` on that name, so the chest, the gem or the enemy goes away there too.
- Loot the friend picked up can be taken away the same way, and `spawnPlacedLoot` can put something
  back.

The limits to be honest about:

- An enemy would **vanish** on the friend's screen, not die: no death animation, no loot of its own,
  no XP there. Whether that is better than the drift is a judgement call, and it should be a setting.
- Enemies that come out of a spawner (`EnemySpawner01`) have no name in the level file, so they can
  only be left out.
- `level_switch("level_001")` answers true but leaves the game on a black screen, so there is no
  shortcut into a level for testing; a test run has to play its way in.

## How to look again

    ssarecompiled.exe --together_scout=true --together_scout_find=Barrel_1_,Barrel_10_
    ssarecompiled.exe --together_scout=true --together_scout_find=Barrel_1_ --together_scout_delete=true

The first asks the running level about those names and writes what it finds to the log; the second
also takes the first one away. Both do nothing at all unless `together_scout` is on.
