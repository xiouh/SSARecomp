// What the game's objects are, for SkyLink's "Both have the game" (by prodbyxiouh). Watch only: it reads the game's
// memory and writes what it finds to the log. Nothing is written to the game, so it cannot change how it plays.
//
// Why. To share an enemy's death between two PCs, both games have to agree which enemy is which. The port doesn't know
// yet what an enemy looks like in memory, whether an object carries a name (the level scripts ask for objects by name,
// object("ThatCube")), or whether a death can be seen from outside. This answers that from a real run.
//
// With --together_scout=true, while a level plays:
//  - it walks the game's object list (the sentinel at 0x82B5FAAC, each node's next at +4, as object_list_guard_hook.cpp
//    found it) and counts the nodes by their class;
//  - it reads a class's name from its RTTI: the word before the vtable is the complete object locator, +12 its type
//    descriptor, whose name begins at +8 (".?AVSpyroEnemy@lux@@" -> lux::SpyroEnemy);
//  - every five seconds it logs the classes it saw, the most of each first;
//  - it watches the run's count of defeated enemies (0x82C7CC30 + 76, level_star_hook.cpp) and each time that rises
//    logs the objects nearest player 1 and the ones that left the list since the frame before: between them they say
//    what an enemy's class is and whether a death shows;
//  - once per class it looks for a name on the object: a pointer in its first 512 bytes to a short printable text.
//
// Every address is checked before it is read, and a walk is capped, so a wrong guess costs a skipped line and no more.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>

#include <windows.h>

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>

#include "hooks/gather_hook.h"
#include "hooks/scout_hook.h"

REXCVAR_DEFINE_STRING(together_scout_find, "", "Extras",
                      "A level object's name for together_scout to ask the game's own scripts about, e.g. "
                      "Civilian_Balloon_1_ in the hub; empty for none");
REXCVAR_DEFINE_STRING(together_scout_take, "", "Extras",
                      "A piece of loot's name for together_scout to put player 1 on top of, again and again, to see "
                      "whether taking it makes the name go away: that is how one game would notice");
REXCVAR_DEFINE_STRING(together_scout_lua, "", "Extras",
                      "A file with Lua for together_scout to run once in each level, after the level's own scripts are "
                      "going. It runs in the game's state with `f` as the level's object(name) and `env` as an object "
                      "script's world; what it returns is written to the log");
REXCVAR_DEFINE_BOOL(together_scout_delete, false, "Extras",
                    "Once a level, together_scout takes the first object of together_scout_find away with the game's "
                    "own delete(), to see whether one game can be told what the other did to it");
REXCVAR_DEFINE_STRING(together_scout_go, "", "Extras",
                      "A level for together_scout to ask the game to go to once, e.g. level_001, for a look at a "
                      "level with enemies in it; empty to stay where the game is");
REXCVAR_DEFINE_BOOL(together_scout, false, "Extras",
                    "Writes what the game's objects are to the log, while developing SkyLink's \"both have the "
                    "game\"; off for playing");

namespace ssarecomp {

namespace {

// Where these are from: object_list_guard_hook.cpp (the object list), level_star_hook.cpp (the run's block),
// where_hook.cpp (the level, the game's state, the player list and an object's position).
constexpr uint32_t kObjectList = 0x82B5FAAC;
constexpr uint32_t kNext = 4;
constexpr uint32_t kRunBlock = 0x82C7CC30;
constexpr uint32_t kDefeated = 76;
constexpr uint32_t kCurrentLevel = 0x82CA3700 + 12;
constexpr uint32_t kGameState = 0x82AA602C;
constexpr uint32_t kPlayerList = 0x82AB9C94;
constexpr uint32_t kPosition = 0x22C;

constexpr uint32_t kImageStart = 0x82000000, kImageEnd = 0x83000000;
constexpr uint32_t kHeapStart = 0x40000000, kHeapEnd = 0x80000000;

constexpr int kMaxNodes = 8192;       // the walk stops there even if the list never closes
constexpr int kNameScanBytes = 512;   // how far into an object a name is looked for
constexpr int kClassesLogged = 14;    // how many classes a summary names
constexpr int kNearLogged = 6;        // objects nearest the player at a defeat
constexpr int kGoneLogged = 6;        // objects that left the list at a defeat
constexpr double kEverySeconds = 5.0;

bool InImage(uint32_t a) { return a >= kImageStart && a < kImageEnd; }
bool InHeap(uint32_t a) { return a >= kHeapStart && a < kHeapEnd; }
// Whether that much guest memory is really there. The heap range is reserved whole but only partly in use, and a read
// of the rest ends the game (a scout run on 2026-12-26 read guest 497439EA from a field that only looked like a
// pointer). The last region is kept, so a run of reads inside one region costs nothing.
bool Mapped(uint8_t* base, uint32_t address, uint32_t bytes) {
  static thread_local uintptr_t low = 0, high = 0;
  const uintptr_t p = reinterpret_cast<uintptr_t>(base) + address;
  if (p >= low && p + bytes <= high) return true;
  MEMORY_BASIC_INFORMATION region{};
  if (!VirtualQuery(reinterpret_cast<LPCVOID>(p), &region, sizeof(region))) return false;
  const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                         PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
  if (region.State != MEM_COMMIT || !(region.Protect & readable) || (region.Protect & PAGE_GUARD)) return false;
  low = reinterpret_cast<uintptr_t>(region.BaseAddress);
  high = low + region.RegionSize;
  return p >= low && p + bytes <= high;
}

bool Ok(uint8_t* base, uint32_t a, uint32_t bytes = 8) {
  return (InImage(a) || InHeap(a)) && Mapped(base, a, bytes);
}

uint32_t Load32(uint8_t* base, uint32_t address) { return rex::memory::load_and_swap<uint32_t>(base + address); }

float LoadFloat(uint8_t* base, uint32_t address) {
  const uint32_t bits = Load32(base, address);
  float f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

bool Sane(float v) { return std::isfinite(v) && std::fabs(v) < 1.0e6f; }

// A printable text at a guest address, or empty. Letters, digits, spaces and the few marks the game's own names use.
std::string TextAt(uint8_t* base, uint32_t address, int most) {
  if (!Ok(base, address) || !Ok(base, address + static_cast<uint32_t>(most))) return {};
  std::string out;
  for (int i = 0; i < most; ++i) {
    const char c = static_cast<char>(base[address + i]);
    if (c == 0) break;
    const bool fine = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                      c == ' ' || c == '.' || c == '-' || c == ':' || c == '@' || c == '?' || c == '$';
    if (!fine) return {};
    out.push_back(c);
  }
  return out;
}

// ".?AVSpyroEnemy@lux@@" -> "lux::SpyroEnemy"; anything else comes back as it is.
std::string Readable(const std::string& raw) {
  if (raw.size() < 5 || raw[0] != '.' || raw[1] != '?' || raw[2] != 'A' || (raw[3] != 'V' && raw[3] != 'U')) return raw;
  std::vector<std::string> parts;
  std::string part;
  for (size_t i = 4; i < raw.size(); ++i) {
    if (raw[i] == '@') {
      if (!part.empty()) parts.push_back(part);
      part.clear();
    } else {
      part.push_back(raw[i]);
    }
  }
  if (!part.empty()) parts.push_back(part);
  if (parts.empty()) return raw;
  std::string out;
  for (size_t i = parts.size(); i-- > 0;) {
    if (!out.empty()) out += "::";
    out += parts[i];
  }
  return out;
}

std::unordered_map<uint32_t, std::string> g_class;  // vtable -> class name, worked out once

const std::string& ClassOf(uint8_t* base, uint32_t vtable) {
  const auto found = g_class.find(vtable);
  if (found != g_class.end()) return found->second;
  std::string name;
  if (InImage(vtable) && InImage(vtable - 4)) {
    const uint32_t locator = Load32(base, vtable - 4);
    if (InImage(locator) && InImage(locator + 16)) {
      const uint32_t type = Load32(base, locator + 12);
      if (InImage(type) && InImage(type + 8 + 128)) name = Readable(TextAt(base, type + 8, 128));
    }
  }
  if (name.empty()) name = fmt::format("vtable {:08X}", vtable);
  return g_class.emplace(vtable, std::move(name)).first->second;
}

struct Object {
  uint32_t vtable = 0;
  float x = 0, y = 0, z = 0;
  bool placed = false;
};

std::unordered_map<uint32_t, Object> g_now, g_before, g_collect;
std::mutex g_lock;       // the game walks its list on its own thread
double g_next_walk = 0;  // the list is sampled, not followed on every call
std::unordered_set<uint32_t> g_named;  // classes already looked at for a name
uint32_t g_defeated = 0, g_level = 0;
std::vector<std::string> g_probes;  // what to ask the game's Lua, one a frame
bool g_went = false;
double g_take_at = 0;   // the next try at standing on the loot
int g_takes = 0;        // how many tries so far    // the one level change has been asked for
double g_probe_at = 0;              // not before the level has settled
double g_next_summary = 0;
bool g_said_hello = false;

// Player 1's object, or 0: where_hook.cpp's PlayerOne, kept here so this file stands on its own.
uint32_t PlayerOne(uint8_t* base) {
  const uint32_t node = Load32(base, kPlayerList + 4);
  if (node == kPlayerList || !InHeap(node)) return 0;
  const uint32_t object = Load32(base, node + 8), counts = Load32(base, node + 12);
  if (!InHeap(object) || !InHeap(counts) || Load32(base, counts + 4) == 0) return 0;
  return object;
}

double Now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The chain from one node on, into out: each node's next is at +4, as the game's own walk reads it.
void WalkFrom(uint8_t* base, uint32_t node, std::unordered_map<uint32_t, Object>& out) {
  for (int i = 0; i < kMaxNodes && node != kObjectList && node != 0; ++i) {
    if (!InHeap(node) || !Ok(base, node, 4) || !Ok(base, node + kPosition, 12)) break;
    Object o;
    o.vtable = Load32(base, node);
    o.x = LoadFloat(base, node + kPosition);
    o.y = LoadFloat(base, node + kPosition + 4);
    o.z = LoadFloat(base, node + kPosition + 8);
    o.placed = Sane(o.x) && Sane(o.y) && Sane(o.z) && (o.x != 0 || o.y != 0 || o.z != 0);
    out.emplace(node, o);
    node = Load32(base, node + kNext);
  }
}

// Once per class: a pointer inside the object to a short text, which is how the level scripts' object("name") would
// find it. Logged for the first object of each class only, at most three texts each.
void LookForName(uint8_t* base, uint32_t object, const std::string& name) {
  int said = 0;
  for (int offset = 0; offset + 4 <= kNameScanBytes && said < 3; offset += 4) {
    const uint32_t at = object + static_cast<uint32_t>(offset);
    if (!Ok(base, at)) break;
    const uint32_t pointer = Load32(base, at);
    if (!Ok(base, pointer)) continue;
    const std::string text = TextAt(base, pointer, 32);
    if (text.size() < 3) continue;
    REXLOG_INFO("Scout: {} has a text at +{} : \"{}\"", name, offset, text);
    ++said;
  }
  if (said == 0) REXLOG_INFO("Scout: {} has no text in its first {} bytes", name, kNameScanBytes);
}

void Summary(uint8_t* base) {
  std::unordered_map<uint32_t, int> counts;
  for (const auto& [address, object] : g_now) ++counts[object.vtable];
  std::vector<std::pair<uint32_t, int>> sorted(counts.begin(), counts.end());
  std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
  REXLOG_INFO("Scout: {} nodes in the list the game walks each frame ({} classes)", g_now.size(), sorted.size());
  for (int i = 0; i < static_cast<int>(sorted.size()) && i < kClassesLogged; ++i) {
    REXLOG_INFO("Scout:   {} x {}", sorted[i].second, ClassOf(base, sorted[i].first));
  }
  // The first object of a class we haven't looked at yet: does it carry a name?
  for (const auto& [address, object] : g_now) {
    if (g_named.size() >= 40) break;
    if (!g_named.insert(object.vtable).second) continue;
    LookForName(base, address, ClassOf(base, object.vtable));
  }
}

void Defeat(uint8_t* base, uint32_t now) {
  REXLOG_INFO("Scout: an enemy was defeated ({} this run)", now);
  const uint32_t player = PlayerOne(base);
  if (player && Ok(base, player + kPosition + 8)) {
    const float px = LoadFloat(base, player + kPosition), py = LoadFloat(base, player + kPosition + 4),
                pz = LoadFloat(base, player + kPosition + 8);
    std::vector<std::pair<float, uint32_t>> close_by;
    close_by.reserve(g_now.size());
    for (const auto& [address, object] : g_now) {
      if (address == player || !object.placed) continue;
      const float dx = object.x - px, dy = object.y - py, dz = object.z - pz;
      close_by.emplace_back(dx * dx + dy * dy + dz * dz, address);
    }
    std::sort(close_by.begin(), close_by.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (int i = 0; i < static_cast<int>(close_by.size()) && i < kNearLogged; ++i) {
      const Object& o = g_now[close_by[i].second];
      REXLOG_INFO("Scout:   {:.1f} away: {} at {:.0f} {:.0f} {:.0f}", std::sqrt(close_by[i].first),
                  ClassOf(base, o.vtable), o.x, o.y, o.z);
    }
  }
  int gone = 0;
  for (const auto& [address, object] : g_before) {
    if (g_now.count(address) || gone >= kGoneLogged) continue;
    REXLOG_INFO("Scout:   left the list: {} last at {:.0f} {:.0f} {:.0f}", ClassOf(base, object.vtable), object.x,
                object.y, object.z);
    ++gone;
  }
  if (gone == 0) REXLOG_INFO("Scout:   nothing left the list on this frame");
}

}  // namespace

// What the game's own scripts can do, asked once a level. The answers come back as text, at most 512 characters each.
void MakeProbes() {
  g_probes.clear();
  // Every object script runs as a Lua thread of its own, and its environment is where the level's own calls live:
  // object(), the entity.lua helpers. That is how gather_hook.cpp reaches them too. This finds one such environment.
  const std::string script =
      "local f, env for _, v in pairs(debug.getregistry()) do if type(v) == 'thread' then "
      "local e = debug.getfenv(v) if type(e) == 'table' and rawget(e, 'object') then "
      "f, env = rawget(e, 'object'), e break end end end "
      "if not env then return 'no object script running' end ";
  // The game's own level change, from the main environment where level_switch lives. Once, when it is asked for.
  const std::string go = REXCVAR_GET(together_scout_go);
  if (!go.empty() && !g_went) {
    g_probes.push_back("local ok, e = pcall(level_switch, '" + go + "') "
                       "return 'level_switch(" + go + "): ' .. tostring(ok) .. ' ' .. tostring(e)");
  }
  // Anything to ask this time, without a new build.
  const std::string own = REXCVAR_GET(together_scout_lua);
  if (!own.empty()) {
    std::ifstream file(own, std::ios::binary);
    if (file) {
      std::ostringstream text;
      text << file.rdbuf();
      g_probes.push_back(script + text.str());
    } else {
      REXLOG_WARN("Scout: can't read {}", own);
    }
  }
  for (int page = 0; page < 4; ++page) {
    g_probes.push_back(script +
                       "local t = {} for k in pairs(env) do if type(k) == 'string' then t[#t + 1] = k end end "
                       "table.sort(t) local a = " + std::to_string(page * 25 + 1) +
                       " if a > #t then return '(" + std::to_string(page) + ") no more' end "
                       "local b = math.min(#t, a + 24) "
                       "return 'calls " + std::to_string(page) + ": ' .. table.concat(t, ' ', a, b)");
  }
  // getTable and get_object may be a way to the level's own objects, by name or all at once.
  g_probes.push_back(script +
                     "local out = '' for _, k in ipairs({'object', 'get_object', 'getTable', 'delete', 'deleteObj', "
                     "'alive', 'collision', 'moveTo', 'lookat'}) do out = out .. k .. '=' .. type(rawget(env, k)) .. ' ' "
                     "end return out");
  g_probes.push_back(script +
                     "local ok, t = pcall(rawget(env, 'getTable')) if not ok then return 'getTable(): ' .. tostring(t) end "
                     "if type(t) ~= 'table' then return 'getTable() gives a ' .. type(t) end "
                     "local n = 0 local s = '' for k in pairs(t) do n = n + 1 if n < 12 then s = s .. tostring(k) .. ' ' end end "
                     "return 'getTable(): ' .. n .. ' keys: ' .. s");
  // The names, as the level's own data has them. Each name is tried as it is and without the last underscore.
  const std::string names = REXCVAR_GET(together_scout_find);
  if (names.empty()) return;
  std::string list;
  for (size_t at = 0; at < names.size();) {
    const size_t comma = names.find(',', at);
    const std::string one = names.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
    if (!one.empty()) list += (list.empty() ? "'" : ", '") + one + "'";
    if (comma == std::string::npos) break;
    at = comma + 1;
  }
  g_probes.push_back(script + "local out = '' for _, n in ipairs({" + list + "}) do "
                              "for _, k in ipairs({n, n:gsub('_$', ''), n:lower(), n:upper()}) do "
                              "local ok, o = pcall(f, k) if ok and o then out = out .. k .. '=' .. type(o) .. ' ' end end end "
                              "return 'found: ' .. (out == '' and 'none of them' or out)");
  // An object the game found, and what can be done with it: the handle is userdata, so its calls are asked for one by
  // one. These are the names the level scripts' own environment has.
  const std::string one = script + "local o for _, n in ipairs({" + list + "}) do "
                                   "for _, k in ipairs({n, n:gsub('_$', '')}) do local ok, got = pcall(f, k) "
                                   "if ok and got then o = got break end end if o then break end end "
                                   "if not o then return 'none of those names is an object' end ";
  g_probes.push_back(one +
                     "local m = getmetatable(o) if type(m) ~= 'table' then return 'its metatable is a ' .. type(m) end "
                     "local t = {} for k in pairs(m) do t[#t + 1] = tostring(k) end table.sort(t) "
                     "return 'its metatable has: ' .. table.concat(t, ' ')");
  const char* const calls[] = {
      "position alive delete deleteObj moveTo moveRelative lookat rotation scale direction",
      "setAlpha setAlphaSmooth setColor collision trigger spawn spawnPlacedLoot spawnThrownLoot tick getTable",
      "health getHealth setHealth damage hurt kill die hit defeat destroy",
      "name getName getType getClass isAlive isDead hide show enable disable visible"};
  for (const char* set : calls) {
    g_probes.push_back(one + "local out = '' for k in string.gmatch('" + std::string(set) +
                       "', '%S+') do local ok, v = pcall(function() return o[k] end) "
                       "if ok and v ~= nil then out = out .. k .. '(' .. type(v) .. ') ' end end "
                       "return 'it has: ' .. (out == '' and 'none of those' or out)");
  }
  // Whether one game can be told what the other did to a named object: is it there, take it away, is it gone.
  if (REXCVAR_GET(together_scout_delete)) {
    g_probes.push_back(one + "local ok, a = pcall(function() return o.alive() end) "
                             "return 'before: alive ' .. tostring(ok) .. ' ' .. tostring(a)");
    g_probes.push_back(one + "local ok, e = pcall(function() return o.delete() end) "
                             "return 'delete(): ' .. tostring(ok) .. ' ' .. tostring(e)");
    g_probes.push_back(script + "local out = '' for _, n in ipairs({" + list + "}) do "
                                "local ok, got = pcall(f, n) "
                                "local alive = 'gone' if ok and got then local ok2, a = pcall(function() return got.alive() end) "
                                "alive = 'there, alive=' .. tostring(ok2) .. '/' .. tostring(a) end "
                                "out = out .. n .. ': ' .. alive .. ' ' end return 'after: ' .. out");
  }
  g_probes.push_back(one +
                     "local ok, x, y, z = pcall(function() return o.position() end) "
                     "local ok2, a = pcall(function() return o.alive() end) "
                     "return 'where: ' .. tostring(ok) .. ' ' .. tostring(x) .. ' ' .. tostring(y) .. ' ' .. tostring(z) "
                     ".. ' | alive: ' .. tostring(ok2) .. ' ' .. tostring(a)");

}

void ScoutFrame(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(together_scout)) return;
  if (!g_said_hello) {
    g_said_hello = true;
    REXLOG_INFO("Scout: on. It only reads the game and writes here (SkyLink, \"both have the game\")");
  }
  if (Load32(base, kGameState) != 2) return;

  const uint32_t level = Load32(base, kCurrentLevel);
  if (level != g_level) {
    g_level = level;
    g_defeated = 0;
    g_named.clear();
    g_before.clear();
    g_next_summary = 0;
    MakeProbes();
    g_take_at = Now() + 20.0;
    g_takes = 0;
    g_probe_at = Now() + 12.0;  // after the level has settled, and the scripts are running
    REXLOG_INFO("Scout: level {:08X}", level);
  }

  {
    std::lock_guard<std::mutex> hold(g_lock);
    if (!g_collect.empty()) {
      g_now.swap(g_collect);
      g_collect.clear();
    }
  }
  // And the sentinel's own chain, for the frames where the list still hangs off it.
  WalkFrom(base, Load32(base, kObjectList + kNext), g_now);

  const uint32_t defeated = Ok(base, kRunBlock + kDefeated) ? Load32(base, kRunBlock + kDefeated) : 0;
  if (defeated > g_defeated && defeated - g_defeated < 100) Defeat(base, defeated);
  g_defeated = defeated;

  const double now = Now();
  if (!g_probes.empty() && now >= g_probe_at) {
    const std::string answer = RunLua(ctx, base, g_probes.front());
    g_probe_at = now + 0.5;
    if (answer.rfind("no Lua state", 0) == 0) {
      static double said = 0;  // the level's scripts come with the level: wait for them
      if (now >= said) {
        said = now + 10.0;
        REXLOG_INFO("Scout: waiting for the level's scripts");
      }
    } else {
      g_probes.erase(g_probes.begin());
      if (answer.rfind("level_switch", 0) == 0) g_went = true;
      REXLOG_INFO("Scout: the game's scripts say: {}", answer);
    }
  }
  const std::string take = REXCVAR_GET(together_scout_take);
  if (!take.empty() && g_probes.empty() && now >= g_take_at && g_takes < 40 && g_level != 0) {
    g_take_at = now + 2.5;
    ++g_takes;
    const std::string where =
        "local f for _, v in pairs(debug.getregistry()) do if type(v) == 'thread' then "
        "local e = debug.getfenv(v) if type(e) == 'table' and rawget(e, 'object') then f = rawget(e, 'object') break end "
        "end end if not f then return 'no object script running' end "
        "local ok, o = pcall(f, '" + take + "') if not ok or not o then return 'gone' end "
        "local ok2, x, y, z = pcall(function() return o.position() end) "
        "if not ok2 or type(x) ~= 'number' then return 'no place' end "
        "return x .. ' ' .. y .. ' ' .. z";
    const std::string answer = RunLua(ctx, base, where);
    float x = 0, y = 0, z = 0;
    if (std::sscanf(answer.c_str(), "%f %f %f", &x, &y, &z) == 3) {
      // Right on top of it, so a step or a swing reaches it.
      const std::string moved = PutPlayerAt(ctx, base, 0, x, y, z + 0.5f);
      if (moved != "done") {
        --g_takes;  // nobody to move yet: the level is still coming up
        g_take_at = now + 1.0;
        static double said = 0;
        if (now >= said) {
          said = now + 15.0;
          REXLOG_INFO("Scout: waiting for player 1 before standing on {} ({})", take, moved);
        }
        return;
      }
      REXLOG_INFO("Scout: {} is still there at {:.2f} {:.2f} {:.2f}; player 1 put on it", take, x, y, z);
    } else {
      REXLOG_INFO("Scout: {} after {} tries: {}", take, g_takes, answer);
      if (answer == "gone") g_takes = 99;  // that is the answer: taking it took the name away
    }
  }
  if (now >= g_next_summary) {
    g_next_summary = now + kEverySeconds;
    Summary(base);
  }

  g_before.swap(g_now);
}

void ScoutObjectList(uint8_t* base, uint32_t head) {
  if (!REXCVAR_GET(together_scout) || !InHeap(head)) return;
  const double now = Now();
  std::lock_guard<std::mutex> hold(g_lock);
  if (now < g_next_walk) return;
  g_next_walk = now + 0.5;
  WalkFrom(base, head, g_collect);
}

}  // namespace ssarecomp
