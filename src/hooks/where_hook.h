// Where the player is, for problem reports: the level and player 1's position (where_hook.cpp).

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

#include <rex/ppc/context.h>

namespace ssarecomp {

// Reads the level table (gamedata.lxb in the game's data folder), so the log names the level; and
// watches the slot saves under `user_data_root` for Soul Gems (Core of Light #71).
void InstallWhere(const std::filesystem::path& game_data_root, const std::filesystem::path& user_data_root);

// True while a level or the hub plays: the game state is 2 and the level isn't the front end (the
// title and the menus before it count as the level "FrontEnd").
bool InLevel(uint8_t* base);

// The level's own name for the hash the game keeps ("Level_001", "FrontEnd"), or empty when it is not one the game data
// names. The names are read once, in InstallWhere.
std::string LevelNameOf(uint32_t hash);

}  // namespace ssarecomp

#if defined(SKYLANDERS_DEVKIT)
// The developer kit's per-frame work (a private test build only), from where_hook.cpp's hook.
void DevKitFrame(PPCContext& ctx, uint8_t* base);
#endif
