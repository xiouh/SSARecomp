// The same chests and treasure in both games ("Both have the game", SkyLink): what one player takes is gone for the
// other as well, so the two worlds don't drift apart.
//
// Each PC runs the whole level itself, and every chest, gem and coin that is placed in a level has a name of its own in
// the level's data (rom/levels/<level>/mission.str) -- the same name on both PCs, because both read the same file. The
// game's own level scripts can find an object by that name, say whether it is still there, and take it away, so sharing
// comes down to sending a name over the link (docs/both-have-the-game.md).
//
// What is shared is gold: chests, gems, coins, nuggets, moneybags. What a player needs for themselves is not -- a key,
// a Soul Gem, a story tablet, food, a hat, a Legendary Treasure -- because taking it away here would rob them of it.
//
// Nothing of this is in the game's way: a level's names are read on a thread of its own and then kept in the user's
// folder, and the game is asked about a handful of them four times a second, at the frame's safe point.
#include "hooks/loot_hook.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/cvar.h>

#include "hooks/gather_hook.h"
#include "hooks/where_hook.h"

// stb_image's zlib decoder (vendored with the SDK), compiled here with every function static, as src/game/ui_images.cpp
// does for the game's other archives.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#endif
#include <stb_image.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

REXCVAR_DEFINE_BOOL(together_loot, true, "Extras",
                    "In SkyLink's \"Both have the game\": a chest, gem or coin one of you takes is gone in the "
                    "other's game too, so the two worlds hold the same things");

namespace ssarecomp {
namespace {

constexpr size_t kChunk = 1600;   // the game's Lua takes chunks up to 2 KB (gather_hook.cpp kMaxCode)
constexpr double kStep = 0.25;    // how often the level is asked about its loot
constexpr int kLookAt = 25;       // how many names one of those asks about

std::filesystem::path g_game_data, g_user_data;

std::mutex g_lock;
std::vector<std::string> g_names;  // what to watch in the level the worker read, under the lock
uint32_t g_names_for = 0;          // the level those names are for
std::atomic<bool> g_reading{false};

uint32_t g_level = 0;        // the level the game is in now
size_t g_given = 0;          // how many of its names the game has been told to watch
double g_next = 0;           // when to ask it again
int g_watching = 0;          // how many of them it found
std::vector<std::string> g_waiting;  // what the friend lost, still to be taken away here

double Now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string Lower(std::string_view text) {
  std::string out(text);
  for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

// Whether a name in a level's data is a piece of loot worth sharing: gold, and nothing a player needs for themselves. A
// name without a number in it is the kind itself, not one that was placed, and a name with a dot is a model's part.
bool IsLoot(std::string_view raw) {
  if (raw.size() < 4 || raw.size() >= 56) return false;
  // Letters, numbers and underscores only: the name goes into a Lua text, and a name with a dot is a model's part.
  if (!std::all_of(raw.begin(), raw.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
      })) {
    return false;
  }
  if (std::none_of(raw.begin(), raw.end(), [](char c) { return c >= '0' && c <= '9'; })) return false;
  const std::string name = Lower(raw);
  if (name.find("legendary_treasure") != std::string::npos) return false;  // one of a kind: the friend keeps theirs
  if (name.rfind("hat_box", 0) == 0) return false;                         // the same
  const bool chest = name.rfind("chest", 0) == 0 || name.find("treasurechest") != std::string::npos;
  const bool treasure = name.rfind("treasure_", 0) == 0 || name.find("_treasure_") != std::string::npos ||
                        name.rfind("placed_treasure", 0) == 0;
  const bool gold = name.rfind("gem_", 0) == 0 || name.find("coinhole") != std::string::npos ||
                    name.find("coin_stack") != std::string::npos || name.find("coins_stack") != std::string::npos ||
                    name.find("moneybag") != std::string::npos || name.find("nugget") != std::string::npos;
  return chest || treasure || gold;
}

// Whether a name is one this may put into a chunk of Lua: a level object's, and nothing else.
bool SafeName(std::string_view name) {
  return !name.empty() && name.size() < 56 && std::all_of(name.begin(), name.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
         });
}

// The level's own names, from its mission.str: "strm", its stream's size, three more words, then one zlib stream of the
// level's data, in which the names stand as NUL-ended text. Unpacked it is 60-95 MB, so this is a worker's work.
std::vector<std::string> NamesInLevel(const std::filesystem::path& archive) {
  std::vector<uint8_t> file;
  if (std::ifstream in(archive, std::ios::binary | std::ios::ate); in) {
    const std::streamoff size = in.tellg();
    file.resize(size > 0 ? size_t(size) : 0);
    in.seekg(0);
    if (!file.empty() && !in.read(reinterpret_cast<char*>(file.data()), std::streamsize(file.size()))) file.clear();
  }
  if (file.size() < 22 || std::memcmp(file.data(), "strm", 4) != 0) {
    REXLOG_WARN("Shared loot: {} is missing or not a strm archive", archive.string());
    return {};
  }
  int out_size = 0;
  char* out = stbi_zlib_decode_malloc_guesssize_headerflag(reinterpret_cast<const char*>(file.data() + 20),
                                                           int(file.size() - 20), int(file.size() * 3), &out_size, 1);
  if (!out) {
    REXLOG_WARN("Shared loot: could not unpack {}", archive.string());
    return {};
  }
  std::unordered_set<std::string> seen;
  const auto* text = reinterpret_cast<const unsigned char*>(out);
  size_t start = 0;
  for (size_t at = 0; at < size_t(out_size); ++at) {
    const unsigned char c = text[at];
    if (c >= 0x20 && c < 0x7F) continue;
    const std::string_view word(reinterpret_cast<const char*>(text + start), at - start);
    if (IsLoot(word)) seen.emplace(word);
    start = at + 1;
  }
  STBI_FREE(out);
  std::vector<std::string> names(seen.begin(), seen.end());
  std::sort(names.begin(), names.end());
  return names;
}

// The names of a level, from the list kept for it after the first time, else from the level's own data.
void ReadNames(uint32_t hash, std::string level) {
  const std::filesystem::path kept = g_user_data / "cache" / ("loot_" + level + ".txt");
  std::vector<std::string> names;
  if (std::ifstream in(kept); in) {
    for (std::string line; std::getline(in, line);) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      if (!line.empty()) names.push_back(line);
    }
  } else {
    names = NamesInLevel(g_game_data / "levels" / Lower(level) / "mission.str");
    std::error_code ignore;
    std::filesystem::create_directories(kept.parent_path(), ignore);
    if (std::ofstream out(kept); out) {
      for (const std::string& name : names) out << name << "\n";
    }
  }
  REXLOG_INFO("Shared loot: {} things to watch for in {}", names.size(), level);
  std::lock_guard<std::mutex> hold(g_lock);
  g_names = std::move(names);
  g_names_for = hash;
  g_reading = false;
}

// As many names from `from` on as fit in `room`, joined with commas; `upto` comes back as the one after the last used.
std::string Csv(const std::vector<std::string>& names, size_t from, size_t room, size_t& upto) {
  std::string out;
  upto = from;
  for (size_t at = from; at < names.size(); ++at) {
    if (out.size() + names[at].size() + 1 > room) break;
    if (!out.empty()) out += ',';
    out += names[at];
    upto = at + 1;
  }
  return out;
}

// What is left of a chunk once `code` is in it, with room to spare for the rest of the chunk.
size_t Room(const std::string& code, size_t spare) {
  return code.size() + spare >= kChunk ? 0 : kChunk - code.size() - spare;
}

// Lua in front of every ask: the level's own object(name), kept for as long as the level lasts, and the list of what to
// watch with it. A level load makes a new Lua state, and the level's own number tells a left-over list from this one.
std::string Start(uint32_t level) {
  return fmt::format(
      "if __sky_level ~= {} then __sky_level = {} __sky_lo = nil __sky_list = {{}} __sky_idx = {{}} __sky_at = 0 end "
      "local f = __sky_lo "
      "if not f then for _, v in pairs(debug.getregistry()) do if type(v) == 'thread' then "
      "local e = debug.getfenv(v) if type(e) == 'table' and rawget(e, 'object') then f = rawget(e, 'object') break end "
      "end end if not f then return '' end __sky_lo = f end ",
      level, level);
}

// Takes away what the friend lost, as far as it fits in one chunk; what is left waits for the next ask.
std::string TakeAway(std::vector<std::string>& waiting, size_t room) {
  if (waiting.empty()) return {};
  size_t upto = 0;
  const std::string names = Csv(waiting, 0, room, upto);
  if (names.empty()) return {};
  for (size_t at = 0; at < upto; ++at) {
    REXLOG_INFO("Shared loot: the friend took {}, so it goes here too", waiting[at]);
  }
  waiting.erase(waiting.begin(), waiting.begin() + ptrdiff_t(upto));
  // Also struck off the list here, so that this game doesn't tell the friend about what the friend just took.
  return fmt::format("for n in string.gmatch('{}', '[^,]+') do local ok, o = pcall(f, n) "
                     "if ok and o then pcall(function() o.delete() end) end "
                     "local j = __sky_idx[n] if j then __sky_list[j] = false end end ",
                     names);
}

}  // namespace

void InstallLoot(const std::filesystem::path& game_data_root, const std::filesystem::path& user_data_root) {
  g_game_data = game_data_root;
  g_user_data = user_data_root;
}

void LootFrame(PPCContext& ctx, uint8_t* base, uint32_t level, const std::vector<std::string>& take,
               std::vector<std::string>& lost) {
  lost.clear();
  if (!REXCVAR_GET(together_loot)) return;
  if (level != g_level) {
    g_level = level;
    g_given = 0;
    g_watching = 0;
    g_waiting.clear();
    std::lock_guard<std::mutex> hold(g_lock);
    g_names.clear();
    g_names_for = 0;
  }
  if (level == 0) return;
  // The friend's names come over the network and go into a chunk of Lua: nothing but a level object's name may pass.
  for (const std::string& name : take) {
    if (SafeName(name)) g_waiting.push_back(name);
  }
  if (g_waiting.size() > 256) g_waiting.erase(g_waiting.begin(), g_waiting.end() - 256);

  const double now = Now();
  if (now < g_next) return;
  g_next = now + kStep;

  std::vector<std::string> names;
  {
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_names_for != level) {
      if (!g_reading.exchange(true)) {
        const std::string name = LevelNameOf(level);
        if (name.empty() || name == "FrontEnd") {
          g_reading = false;
          return;
        }
        std::thread(ReadNames, level, name).detach();
      }
      return;
    }
    names = g_names;
  }

  std::string code = Start(level);
  code += TakeAway(g_waiting, Room(code, 200));
  if (g_given < names.size()) {
    // Which of them this level really holds: only those are worth asking about again and again.
    size_t upto = g_given;
    const std::string more = Csv(names, g_given, Room(code, 160), upto);
    if (more.empty()) return;  // no room left this time: the rest at the next ask
    g_given = upto;
    code += fmt::format("for n in string.gmatch('{}', '[^,]+') do local ok, o = pcall(f, n) "
                        "if ok and o then __sky_list[#__sky_list + 1] = n __sky_idx[n] = #__sky_list end end "
                        "return 'here ' .. #__sky_list ",
                        more);
    const std::string answer = RunLua(ctx, base, code);
    if (answer.rfind("here ", 0) == 0) g_watching = std::atoi(answer.c_str() + 5);
    if (g_given >= names.size()) {
      REXLOG_INFO("Shared loot: {} of {} are in this level ({})", g_watching, names.size(), LevelNameOf(level));
    }
    return;
  }
  if (g_watching == 0) return;
  // A few at a time, round and round: a name the level no longer finds is one this game's player has taken.
  code += fmt::format("local l, i, g, n = __sky_list, __sky_at, '', {} if n > #l then n = #l end "
                      "for _ = 1, n do i = i + 1 if i > #l then i = 1 end local m = l[i] "
                      "if m then local ok, o = pcall(f, m) "
                      "if not (ok and o) and #g < 380 then g = g .. m .. ',' l[i] = false end end end "
                      "__sky_at = i return g ",
                      kLookAt);
  const std::string answer = RunLua(ctx, base, code);
  if (answer.empty() || answer.find("error") == 0) return;
  for (size_t at = 0; at < answer.size();) {
    const size_t comma = answer.find(',', at);
    const std::string one = answer.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
    if (!one.empty()) {
      lost.push_back(one);
      REXLOG_INFO("Shared loot: {} was taken here", one);
    }
    if (comma == std::string::npos) break;
    at = comma + 1;
  }
}

}  // namespace ssarecomp
