// "Both have the game" (SkyLink, by prodbyxiouh): this PC's player 1 for the friend's game, and the friend as player 2 in
// this one (together_hook.cpp).

#pragma once

#include <cstdint>

#include <rex/ppc/context.h>

namespace rex::system {
class IInputSystem;
}

namespace ssarecomp {

// Before the game runs: where player 1's controller is read.
void InstallTogether(rex::system::IInputSystem* input_system);

// From where_hook.cpp's hook at the start of the game's per-frame update, on the game thread. Without SkyLink's shared
// memory it looks for it about once a second and does nothing else.
void TogetherFrame(PPCContext& ctx, uint8_t* base);

}  // namespace ssarecomp
