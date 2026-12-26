// The same chests and treasure in both games ("Both have the game", SkyLink): loot_hook.cpp.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include <rex/ppc/context.h>

namespace ssarecomp {

// Once at startup, with the folder the game's own data is in and the one the user's saves are in.
void InstallLoot(const std::filesystem::path& game_data_root, const std::filesystem::path& user_data_root);

// From together_hook.cpp's place in the frame, on the game thread, while the two games share a session. `level` is the
// game's hash of the level's name, or 0 outside a level; `take` is what the friend's game lost there, to be taken away
// here too; `lost` is filled with what this game lost since the last call, for the friend. Does nothing at all unless
// together_loot is on.
void LootFrame(PPCContext& ctx, uint8_t* base, uint32_t level, const std::vector<std::string>& take,
               std::vector<std::string>& lost);

}  // namespace ssarecomp
