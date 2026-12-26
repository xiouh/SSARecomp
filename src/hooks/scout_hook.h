// What the game's objects are, for SkyLink's "Both have the game" (by prodbyxiouh): a watch-only pass over the game's
// object list, off unless --together_scout=true (scout_hook.cpp). Nothing is written to the game.

#pragma once

#include <cstdint>

#include <rex/ppc/context.h>

namespace ssarecomp {

// From where_hook.cpp's hook at the start of the game's per-frame update, on the game thread. Does nothing at all
// unless together_scout is on.
void ScoutFrame(PPCContext& ctx, uint8_t* base);

// From object_list_guard_hook.cpp's hook at the start of the walk the game makes each frame (sub_822895E0), with that
// list's head in r3. It is the renderer's node list, not the level's objects (docs/both-have-the-game.md), and it is made
// and walked inside one frame, so this is the only place it can be seen at all. At most twice a
// second, and only with together_scout on.
void ScoutObjectList(uint8_t* base, uint32_t head);

}  // namespace ssarecomp
