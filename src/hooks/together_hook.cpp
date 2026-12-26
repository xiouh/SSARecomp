// "Both have the game" (SkyLink, by prodbyxiouh): two PCs each run their own game, and the friend plays along in both. This
// PC's player is player 1 here, the friend is player 2. SkyLink carries what the other game needs, this file reads and
// writes it (together_block.h).
//
// Out: player 1's controller as the game gets it (so any controller and the keyboard work, and the menus keep their own
// presses), their level and place, and their Skylander from the emulated portal.
// In: only the friend's place. Their controller and their Skylander come in through the ways the port already has for a
// co-op guest (skylanders-portal network_pad.cpp and network_figures.cpp).
//
// The two games don't run in step, so the friend's Skylander drifts from where the friend has it. TogetherDrift says when
// it is put right; that goes through the game's own Lua position(), as Gather does (gather_hook.cpp).

#include <cstddef>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include <rex/hook.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc/context.h>

#include "game/portal_prompt_watch.h"
#include "hooks/gather_hook.h"
#include "hooks/loot_hook.h"
#include "hooks/together_block.h"
#include "hooks/together_hook.h"
#include "hooks/where_hook.h"
#include "portal/figure_catalog.h"
#include "portal/figure_file.h"
#include "portal/network_figures.h"
#include "portal/software/software_portal.h"
#include "portal_rex/portal_menu.h"
#include "portal_rex/portal_rex.h"

#if REX_PLATFORM_WIN32
#include <windows.h>
#endif

bool InArena(uint8_t* base);          // extra_players_hook.cpp
bool SessionScreenUp(uint8_t* base);  // extra_players_hook.cpp

namespace ssarecomp {

#if REX_PLATFORM_WIN32
namespace {

// Where these are from: where_hook.cpp, gather_hook.cpp and extra_players_hook.cpp (PlayerOfUser).
constexpr uint32_t kCurrentLevel = 0x82CA3700 + 12;
constexpr uint32_t kPlayerList = 0x82AB9C94;
constexpr uint32_t kControl = 396, kControlUser = 0x1C, kPosition = 0x22C;
constexpr uint32_t kInCinematic = 0x82BB49F6;
constexpr uint32_t kPlayersHidden = 0x82C577B4 + 0x85;

rex::input::InputSystem* g_input = nullptr;
skylink::TogetherBlock* g_block = nullptr;  // kept once found: SkyLink opens the same one again
skylink::TogetherDrift g_drift;

uint32_t Load32(uint8_t* base, uint32_t address) { return rex::memory::load_and_swap<uint32_t>(base + address); }
bool HeapPointer(uint32_t v) { return v >= 0x40000000 && v < 0x80000000; }

// A user's Skylander and where it stands; false while there is none, or it isn't placed yet (0, 0, 0).
bool PlaceOf(uint8_t* base, uint32_t user, float (&at)[3]) {
  uint32_t node = Load32(base, kPlayerList + 4);
  for (int k = 0; k < 16 && node != kPlayerList && HeapPointer(node); ++k, node = Load32(base, node + 4)) {
    const uint32_t object = Load32(base, node + 8), counts = Load32(base, node + 12);
    if (!HeapPointer(object) || !HeapPointer(counts) || Load32(base, counts + 4) == 0) continue;
    const uint32_t control = Load32(base, object + kControl);
    if (!HeapPointer(control) || Load32(base, control + kControlUser) != user) continue;
    for (int i = 0; i < 3; ++i) {
      const uint32_t bits = Load32(base, object + kPosition + uint32_t(i) * 4);
      std::memcpy(&at[i], &bits, 4);
      if (!(at[i] > -1e6f && at[i] < 1e6f)) return false;  // also not a number
    }
    return at[0] != 0 || at[1] != 0 || at[2] != 0;
  }
  return false;
}

// This PC's own Skylander on the emulated portal. A guest's has no file here (network_figures.cpp), items and sidekicks
// aren't a player.
std::optional<skylanders::portal::FigureData> OwnFigure() {
  using namespace skylanders::portal;
  SoftwarePortal* portal = skylanders::GetSoftwarePortal();
  if (!portal) return std::nullopt;
  for (int slot = 0; slot < kMaxFigures; ++slot) {
    if (!portal->HasFigure(slot) || !portal->Source(slot) || portal->IsLoading(slot)) continue;
    const auto figure = portal->Figure(slot);
    if (!figure) continue;
    const SkylanderInfo* sky = FindSkylander(ReadFigureId(*figure), ReadFigureVariant(*figure));
    if (!sky || sky->category == "Items" || sky->category == "Sidekicks" || sky->category == "Minis") continue;
    return figure;
  }
  return std::nullopt;
}

// SkyLink makes the shared part and writes its version into it; the game only opens it, so the two have to agree on
// that version. Read the magic and the version on their own before the rest of it: a newer SkyLink makes a bigger
// block, so asking for the whole of an older one fails on the spot and a check inside it never runs. That is what used
// to happen -- "both have the game" quietly did nothing, with nothing in the log to say why. The two words are the
// first in the block and don't move. SkyLink 0.9.0 raised the version from 1 to 2 for the shared chests and treasure.
static_assert(offsetof(skylink::TogetherBlock, magic) == 0 &&
              offsetof(skylink::TogetherBlock, version) == sizeof(uint32_t));

bool Find() {
  static int wait = 0;
  static bool said = false;  // the same complaint once, not once a second
  if (g_block) return true;
  if (wait-- > 0) return false;
  wait = 60;
  const HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, skylink::kTogetherName);
  if (!mapping) return false;  // SkyLink isn't playing together: the ordinary case, nothing to report

  uint32_t head[2] = {};
  if (void* peek = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(head))) {
    std::memcpy(head, peek, sizeof(head));
    UnmapViewOfFile(peek);
  }
  if (head[0] != skylink::kTogetherMagic) {  // SkyLink hasn't filled it in yet: look again in a second
    CloseHandle(mapping);
    return false;
  }
  if (head[1] != skylink::kTogetherVersion) {
    if (!said) {
      said = true;
      const bool launcher_behind = head[1] < skylink::kTogetherVersion;
      REXLOG_ERROR(
          "SkyLink: both have the game is off. SkyLink shares version {} of the shared part and this game wants {}, so "
          "the two can't play along. Build the {} again ({}), and the friend's PC as well.",
          head[1], skylink::kTogetherVersion, launcher_behind ? "launcher" : "game",
          launcher_behind ? "SkyLink's build.bat" : "just build-release");
      skylanders::PostPortalToast("SkyLink and the game are different versions. Please build both again.",
                                  "SkyLink und das Spiel haben verschiedene Versionen. Bitte beide neu bauen.", 8.0f);
    }
    CloseHandle(mapping);
    return false;
  }

  auto* view = static_cast<skylink::TogetherBlock*>(
      MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(skylink::TogetherBlock)));
  if (view) {
    g_block = view;  // the mapping stays open for as long as the game runs
    REXLOG_INFO("SkyLink: both have the game, the shared part is there");
    return true;
  }
  if (!said) {
    said = true;
    REXLOG_ERROR(
        "SkyLink: both have the game is off. The shared part says version {}, which is the one this game wants, but "
        "its {} bytes couldn't be read (Windows error {}).",
        head[1], sizeof(skylink::TogetherBlock), GetLastError());
  }
  CloseHandle(mapping);
  return false;
}

}  // namespace

void InstallTogether(rex::system::IInputSystem* input_system) {
  g_input = dynamic_cast<rex::input::InputSystem*>(input_system);
}

void TogetherFrame(PPCContext& ctx, uint8_t* base) {
  if (!Find()) return;
  const uint64_t now = GetTickCount64();
  skylink::TogetherSide mine;
  std::memcpy(&mine, &g_block->mine, sizeof(mine));  // only this thread writes it

  float me[3] = {}, friend_here[3] = {};
  const bool in_level = InLevel(base);
  const bool placed = in_level && PlaceOf(base, 0, me), other = in_level && PlaceOf(base, 1, friend_here);
  mine.flags = skylink::kTogetherGame;
  if (in_level) mine.flags |= skylink::kTogetherLevel;
  if (in_level && base[kInCinematic] != 0) mine.flags |= skylink::kTogetherScene;
  if (in_level && (InArena(base) || AnyPlayerHeld() || base[kPlayersHidden] != 0 || PortalPromptActive() || SessionScreenUp(base)))
    mine.flags |= skylink::kTogetherHeld;
  if (placed) mine.flags |= skylink::kTogetherPlaced;
  if (other) mine.flags |= skylink::kTogetherOther;
  mine.level = in_level ? Load32(base, kCurrentLevel) : 0;
  mine.x = me[0], mine.y = me[1], mine.z = me[2];
  rex::input::X_INPUT_STATE pad = {};
  if (!g_input || g_input->GetState(0, &pad) != 0) pad = {};
  mine.buttons = pad.gamepad.buttons;
  mine.left_trigger = pad.gamepad.left_trigger;
  mine.right_trigger = pad.gamepad.right_trigger;
  mine.lx = pad.gamepad.thumb_lx, mine.ly = pad.gamepad.thumb_ly;
  mine.rx = pad.gamepad.thumb_rx, mine.ry = pad.gamepad.thumb_ry;
  static int figure_wait = 0;
  if (figure_wait-- <= 0) {
    figure_wait = 30;
    const auto figure = OwnFigure();
    skylanders::portal::FigureData last;
    static_assert(sizeof(last) == skylink::kTogetherFigure);
    std::memcpy(last.data(), mine.figure, sizeof(last));
    // Another toy only: its gold and level change all the time, and each new one is put on the friend's portal afresh.
    if (figure && (mine.figure_count == 0 || !skylanders::portal::SameFigure(*figure, last))) {
      std::memcpy(mine.figure, figure->data(), sizeof(mine.figure));
      ++mine.figure_count;
    }
  }
  mine.heartbeat_ms = now;

  // The friend, as SkyLink wrote them last. Taken in the middle of a write: the next frame.
  skylink::TogetherSide theirs;
  bool theirs_read = false;
  {
    auto* their_sequence = reinterpret_cast<volatile LONG*>(&g_block->theirs.sequence);
    const LONG before = *their_sequence;
    MemoryBarrier();
    std::memcpy(&theirs, &g_block->theirs, sizeof(theirs));
    MemoryBarrier();
    theirs_read = !(before & 1) && before == *their_sequence;
  }

  // The chests and treasure both worlds hold (loot_hook.cpp): what the friend took is taken here too, and what this
  // game's player takes goes out as an event of this side's for SkyLink to carry over.
  static uint32_t seen_events = 0;
  std::vector<std::string> take, lost;
  if (theirs_read && mine.level != 0) {
    for (uint32_t n = skylink::TogetherEventFrom(theirs, seen_events); n != theirs.event_count; ++n) {
      const skylink::TogetherEvent& event = skylink::TogetherEventAt(theirs, n);
      if (event.level != mine.level) continue;
      take.emplace_back(event.name, strnlen(event.name, skylink::kTogetherEventName));
    }
    seen_events = theirs.event_count;
  }
  LootFrame(ctx, base, in_level ? mine.level : 0, take, lost);
  for (const std::string& name : lost) skylink::TogetherEventPut(mine, mine.level, name.c_str());

  auto* sequence = reinterpret_cast<volatile LONG*>(&g_block->mine.sequence);
  const LONG writing = LONG((uint32_t(*sequence) + 1) | 1);
  InterlockedExchange(sequence, writing);
  mine.sequence = uint32_t(writing);
  std::memcpy(&g_block->mine, &mine, sizeof(mine));
  InterlockedExchange(sequence, LONG(uint32_t(writing) + 1));

  if (!theirs_read) return;
  constexpr uint32_t kNoMoves = skylink::kTogetherScene | skylink::kTogetherHeld;
  if (!skylink::TogetherFresh(theirs, now) || !skylink::TogetherSame(mine, theirs) || !placed || !other ||
      !(theirs.flags & skylink::kTogetherPlaced) || ((mine.flags | theirs.flags) & kNoMoves)) {
    g_drift.Reset();
    g_block->apart = -1;
    return;
  }
  const float there[3] = {theirs.x, theirs.y, theirs.z};
  for (const float v : there) {
    if (!(v > -1e6f && v < 1e6f)) return;  // it came over the network
  }
  const bool move = g_drift.Move(now, there, friend_here, me);
  g_block->apart = g_drift.apart;
  if (!move) return;
  // A little up, so that they drop onto the ground.
  const std::string answer = PutPlayerAt(ctx, base, 1, there[0], there[1], there[2] + 0.3f);
  REXLOG_INFO("SkyLink: the friend's Skylander was {:.1f} off, put right: {}", g_drift.apart, answer);
  if (answer == "done") g_block->moves = g_block->moves + 1;
}
#else
void InstallTogether(rex::system::IInputSystem*) {}
void TogetherFrame(PPCContext&, uint8_t*) {}
#endif

}  // namespace ssarecomp
