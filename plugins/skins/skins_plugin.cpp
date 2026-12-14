// readyup-skins: weapon paints, knives, gloves and agent models. Standalone they come from
// loadouts.json in the plugin data dir (docs/json-contract.md), in fleet mode from the platform
// (skins.loadout, docs/FLEET.md D6). No database (D13).
//
// Ships separately from the core (csgo/readyup/plugins/skins.so plus the gamedata fragment
// engine-surface.skins.json next to the core) because servers running skin changers risk GSLT
// bans. Everything engine-facing goes through ru_api; the plugin has no signatures, offsets or
// hooks of its own.
//
//   skins_status               (console)  loadout source / cache / apply counters
//   skins_refresh [steamid64]  (console)  refetch one player's (or everyone's) loadout
//   skins_debug_as <slot> <steamid64>  (console, debug=1 only) decorate a bot with a player's
//                              loadout, to test the apply path without a human client
#include "skins.h"
#include "skins_reload.h"

#include "apply_internal.h"

#include "readyup/match_iface.h"
#include "readyup/precache_iface.h"
#include "readyup/selftest_iface.h"
#include "readyup/skins_iface.h"
#include "readyup/i18n.h"
#include "readyup/i18n_api.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#ifndef SKINS_VERSION
#define SKINS_VERSION "0.0.0-dev"
#endif

extern const readyup::i18n::Locale kReadyUpLocales[];  // locales/ (readyup_embed_locales)
extern const size_t kReadyUpLocaleCount;

namespace skins {

const ru_api* g_api = nullptr;

void Log(int level, const char* fmt, ...) {
  if (!g_api) return;
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  g_api->log(g_api->self, level, buf);
}

bool DebugOn() { return g_api && g_api->debug_enabled(g_api->self) != 0; }

int SchemaOffset(const char* cls, const char* field) { return g_api->schema_offset(g_api->self, cls, field); }

namespace {
std::atomic<bool> g_inert{false};
std::mutex g_inertMu;
std::string g_inertReason;
double g_lastInertCheck = -1e9;

// +sv_setsteamaccount <token> on the command line: the server logs in with a Valve game server
// token (GSLT). Valve bans the token, and the account behind it, of a server that lets players use
// items they do not own, so the plugin stays inert on such a server. Read once (the command line
// does not change).
bool LaunchedWithSteamToken() {
  FILE* f = std::fopen("/proc/self/cmdline", "rb");
  if (!f) return false;
  std::string cmd;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0 && cmd.size() < (1u << 16)) cmd.append(buf, n);
  std::fclose(f);
  std::vector<std::string> args;
  size_t s = 0;
  for (size_t i = 0; i <= cmd.size(); ++i) {
    if (i == cmd.size() || cmd[i] == '\0') {
      if (i > s) args.push_back(cmd.substr(s, i - s));
      s = i + 1;
    }
  }
  for (size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == "+sv_setsteamaccount" && !args[i + 1].empty() && args[i + 1][0] != '+' && args[i + 1][0] != '-') {
      return true;
    }
  }
  return false;
}
const bool g_steamToken = LaunchedWithSteamToken();

// Game thread, once a second: the match plugin knows the loaded match's ruleset (and overrides);
// without it, config.json `ruleset=` (config_get falls back to the core key).
void RefreshInert(double now) {
  if (now - g_lastInertCheck < 1.0) return;
  g_lastInertCheck = now;
  bool locked = false;
  std::string ruleset = "default";
  const auto* m = static_cast<const ru_match_v1*>(g_api->get_interface(g_api->self, RU_MATCH_IFACE_NAME, 1));
  if (m && RU_API_HAS(m, inventory_locked) && m->inventory_locked) {
    locked = m->inventory_locked() != 0;
    if (RU_API_HAS(m, ruleset) && m->ruleset && m->ruleset()) ruleset = m->ruleset();
  } else {
    char buf[32] = {};
    if (g_api->config_get(g_api->self, "ruleset", buf, sizeof(buf)) > 0) {
      ruleset = buf;
      for (auto& c : ruleset) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      locked = ruleset == "valve";
    }
  }
  std::string reason =
      !locked ? std::string() : ruleset == "valve" ? "inert (valve ruleset)" : "inert (cosmetics: inventory)";
  if (g_steamToken) {
    locked = true;
    reason = "inert (Steam server token: remove +sv_setsteamaccount to use skins)";
  }
  std::string prev;
  {
    std::lock_guard<std::mutex> lk(g_inertMu);
    prev = g_inertReason;
    g_inertReason = reason;
  }
  g_inert.store(locked);
  if (reason != prev) {
    if (locked && g_steamToken) {
      Log(RU_LOG_WARN, "%s: Valve bans the token of a server that hands out items; nothing is applied",
          reason.c_str());
    } else if (locked) {
      Log(RU_LOG_WARN, "%s: players' inventories are not modified (Valve rulebook); nothing is applied or restored",
          reason.c_str());
    } else {
      Log(RU_LOG_INFO, "active again (ruleset %s)", ruleset.c_str());
    }
  }
}

void RunSelftest(ru_selftest_add_fn add, void* ctx) {
  std::lock_guard<std::mutex> lk(g_inertMu);
  add(ctx, "INFO", "skins", g_inertReason.empty() ? "active (ruleset default)" : g_inertReason.c_str());
}
const ru_selftest_iface_v1 g_selftestIface = {sizeof(ru_selftest_iface_v1), &RunSelftest};

// readyup.skins.v1 (the midas plugin paints its gold weapons through this).
int SkinsActiveIface() {
  try {
    return ExternalPaintReady() ? 1 : 0;
  } catch (...) {
    return 0;
  }
}
int PaintWeaponIface(uint32_t handle, uint64_t steamid64, int32_t paintKit, float wear, int32_t seed) {
  try {
    return PaintWeaponExternal(handle, steamid64, paintKit, wear, seed) ? 1 : 0;
  } catch (...) {
    return 0;
  }
}
int SetPlayerPaintIface(uint64_t steamid64, int32_t paintKit, float wear, int32_t seed) {
  try {
    return SetPlayerPaintExternal(steamid64, paintKit, wear, seed) ? 1 : 0;
  } catch (...) {
    return 0;
  }
}
int RefreshWeaponsIface(int slot) {
  try {
    return RefreshWeaponsExternal(slot) ? 1 : 0;
  } catch (...) {
    return 0;
  }
}
int SetPlayerNameTagIface(uint64_t steamid64, const char* nameTag) {
  try {
    return SetPlayerNameTagExternal(steamid64, nameTag) ? 1 : 0;
  } catch (...) {
    return 0;
  }
}
const ru_skins_v1 g_skinsIface = {sizeof(ru_skins_v1), &SkinsActiveIface, &PaintWeaponIface, &SetPlayerPaintIface,
                                  &RefreshWeaponsIface, &SetPlayerNameTagIface};
}  // namespace

bool Inert() { return g_inert.load(); }
std::string InertReason() {
  std::lock_guard<std::mutex> lk(g_inertMu);
  return g_inertReason;
}

namespace {

bool g_haveStore = false;

// The knife and glove models the menu offers (and the glove bounce's model) (bots get the same knives), handed to the addons
// plugin's precache list so every map load brings them: a model a client first sees mid-round (a
// knife swap, a spectated bot's knife) is loaded right then, a stall that can outlast CS2's snapshot
// history and end in the full update that crashes clients (2026-12-03, "CopyExistingEntity"). Paths
// from items_game.txt model_player (CS2 build 10955). Paints cannot be precached: clients build them.
constexpr const char* kPrecacheModels[] = {
    "weapons/models/knife/knife_bayonet/weapon_knife_bayonet.vmdl",
    "weapons/models/knife/knife_css/weapon_knife_css.vmdl",
    "weapons/models/knife/knife_flip/weapon_knife_flip.vmdl",
    "weapons/models/knife/knife_gut/weapon_knife_gut.vmdl",
    "weapons/models/knife/knife_karambit/weapon_knife_karambit.vmdl",
    "weapons/models/knife/knife_m9/weapon_knife_m9.vmdl",
    "weapons/models/knife/knife_tactical/weapon_knife_tactical.vmdl",
    "weapons/models/knife/knife_falchion/weapon_knife_falchion.vmdl",
    "weapons/models/knife/knife_bowie/weapon_knife_bowie.vmdl",
    "weapons/models/knife/knife_butterfly/weapon_knife_butterfly.vmdl",
    "weapons/models/knife/knife_push/weapon_knife_push.vmdl",
    "weapons/models/knife/knife_cord/weapon_knife_cord.vmdl",
    "weapons/models/knife/knife_canis/weapon_knife_canis.vmdl",
    "weapons/models/knife/knife_ursus/weapon_knife_ursus.vmdl",
    "weapons/models/knife/knife_navaja/weapon_knife_navaja.vmdl",
    "weapons/models/knife/knife_outdoor/weapon_knife_outdoor.vmdl",
    "weapons/models/knife/knife_stiletto/weapon_knife_stiletto.vmdl",
    "weapons/models/knife/knife_talon/weapon_knife_talon.vmdl",
    "weapons/models/knife/knife_skeleton/weapon_knife_skeleton.vmdl",
    "weapons/models/knife/knife_kukri/weapon_knife_kukri.vmdl",
    "agents/models/shared/arms/glove_brokenfang/glove_brokenfang.vmdl",
    "agents/models/shared/arms/glove_bloodhound/glove_bloodhound.vmdl",
    "agents/models/shared/arms/glove_sporty/glove_sporty.vmdl",
    "agents/models/shared/arms/glove_slick/glove_slick.vmdl",
    "agents/models/shared/arms/glove_handwrap/glove_handwrap.vmdl",
    "agents/models/shared/arms/glove_motorcycle/glove_motorcycle.vmdl",
    "agents/models/shared/arms/glove_specialist/glove_specialist.vmdl",
    "agents/models/shared/arms/glove_hydra/glove_hydra.vmdl",
    // The model BounceModel (cosmetics.cpp) sets for one frame to make clients rebuild the gloves:
    // not in every map's manifest ("requested but is not in the system" at each freeze time on
    // de_dust2, 2026-12-03), so clients loaded it mid-game.
    "characters/models/tm_jumpsuit/tm_jumpsuit_varianta.vmdl",
};
bool g_precacheSent = false;
double g_precacheNextTry = 0;

void PrecacheTick(double now) {
  if (g_precacheSent || now < g_precacheNextTry || Inert() || !RU_API_HAS(g_api, get_interface)) return;
  g_precacheNextTry = now + 1.0;  // the addons plugin may load after this one, or not at all
  const auto* p = static_cast<const ru_precache_v1*>(g_api->get_interface(g_api->self, RU_PRECACHE_IFACE_NAME, 1));
  if (!p || p->struct_size < sizeof(ru_precache_v1)) return;
  size_t n = 0;
  for (const char* m : kPrecacheModels) n += p->add(m) == 1;
  g_precacheSent = true;
  Log(RU_LOG_INFO, "precache: %zu knife / glove model(s) go with every map load (addons plugin)", n);
}

void OnTick(void*, const ru_tick_info* t) {
  try {
    RefreshInert(t->now);
    PrecacheTick(t->now);
    FleetTick(t->now);
    InventoryTick(t->now);
    GameFrameTick();
  } catch (const std::exception& e) {
    Log(RU_LOG_ERROR, "tick threw: %s", e.what());
  }
}

uint64_t SteamOfEventPlayer(const ru_game_event* ev, const char* key) {
  const int slot = g_api->ev_get_player_slot(g_api->self, ev, key);
  if (slot < 0) return 0;
  ru_player p{};
  p.struct_size = sizeof(p);
  return g_api->get_player(g_api->self, slot, &p) == 1 ? p.steamid64 : 0;
}

// Spawn / pickup / equip: prefetch the loadout so it is cached by the time GameFrameTick sees the
// new pawn or weapon (item_equip's "item" is a classname string, not an entity).
void OnPrefetchEvent(void*, const char*, const ru_game_event* ev) {
  if (Inert()) return;
  if (const uint64_t sid = SteamOfEventPlayer(ev, "userid")) MaybeRefreshAsync(sid);
}

void OnSpawnEvent(void* user, const char* name, const ru_game_event* ev) {
  OnPrefetchEvent(user, name, ev);
  if (Inert()) return;
  RequestSpawnCosmetics(g_api->ev_get_player_slot(g_api->self, ev, "userid"));
}

std::map<uint64_t, double> g_lastReload;  // steamid64 -> when `.skins reload` last ran

// The match plugin's ru_mode ("" without it).
std::string RuMode() {
  const auto* m = static_cast<const ru_match_v1*>(g_api->get_interface(g_api->self, RU_MATCH_IFACE_NAME, 1));
  if (!m || !m->get_status) return {};
  ru_match_status st{};
  st.struct_size = sizeof(st);
  if (m->get_status(&st) != 1 || !st.ru_mode) return "unknown";  // can't tell: treat as live
  return st.ru_mode;
}

// `.skins reload` (also `.ru skins reload`): re-read the caller's loadout and re-apply it.
readyup::i18n::Catalog g_text;  // player-facing text (plugins/skins/locales)

void OnSkinsChat(void*, const ru_command_ctx* ctx) {
  auto reply = [&](const char* key) {
    if (ctx->slot >= 0) {
      g_api->chat_to_slot(g_api->self, ctx->slot, g_text.Tr(readyup::i18n::LanguageOf(g_api, ctx->slot), key).c_str());
    }
  };
  const std::string sub = ctx->argc >= 2 && ctx->argv[1] ? ctx->argv[1] : "";
  if (sub.empty()) {
    // `.skins`: the inventory on screen (inventory.cpp).
    if (Inert()) {
      reply("reload.off");
      return;
    }
    OpenInventory(ctx->slot, ctx->steamid64);
    return;
  }
  if (sub != "reload") {
    reply("reload.usage");
    return;
  }
  if (ctx->steamid64 == 0 || ctx->slot < 0) return;
  if (Inert()) {
    reply("reload.off");
    return;
  }
  const std::string mode = RuMode();
  if (!SkinsReloadAllowed(mode)) {
    reply("reload.live");
    Log(RU_LOG_INFO, "skins reload by %llu refused (mode %s)", static_cast<unsigned long long>(ctx->steamid64),
        mode.c_str());
    return;
  }
  const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  const auto it = g_lastReload.find(ctx->steamid64);
  if (!SkinsReloadCooldownOk(now, it == g_lastReload.end() ? -1 : it->second)) {
    reply("reload.cooldown");
    return;
  }
  g_lastReload[ctx->steamid64] = now;
  Invalidate(ctx->steamid64);
  MaybeRefreshAsync(ctx->steamid64);
  RequestReapply(ctx->slot);
  Log(RU_LOG_INFO, "skins reload by %llu (slot %d, mode %s)", static_cast<unsigned long long>(ctx->steamid64),
      ctx->slot, mode.empty() ? "no match plugin" : mode.c_str());
  reply("reload.done");
}

// A round restart (mp_restartgame, a match going live, a new round): re-gives wait a moment.
void OnRoundChangeEvent(void*, const char*, const ru_game_event*) { NoteRoundChange(); }

void OnDeathEvent(void*, const char*, const ru_game_event* ev) {
  if (Inert()) return;  // no StatTrak counting either
  try {
    OnPlayerDeath(ev);
  } catch (...) {
  }
}

void OnStatus(void*, const ru_command_ctx*) {
  Log(RU_LOG_INFO, "status: version " SKINS_VERSION "; %sloadouts: %s; apply: %s; entity system: %s",
      Inert() ? ("skins " + InertReason() + "; ").c_str() : "", LoadoutStatus().c_str(),
      ApplyStatus().c_str(),
      g_api->entity_system_status(g_api->self) == RU_ENTSYS_OK       ? "ok"
      : g_api->entity_system_status(g_api->self) == RU_ENTSYS_FAILED ? "FAILED"
                                                                      : "pending (no map yet)");
}

void OnRefresh(void*, const ru_command_ctx* ctx) {
  if (ctx->argc >= 2) {
    const uint64_t sid = std::strtoull(ctx->argv[1], nullptr, 10);
    Invalidate(sid);
    MaybeRefreshAsync(sid);
    Log(RU_LOG_INFO, "refreshing loadout for %llu", static_cast<unsigned long long>(sid));
    return;
  }
  int n = 0;
  g_api->for_each_player(
      g_api->self,
      [](void* user, const ru_player* p) {
        if (p->steamid64 != 0) {
          Invalidate(p->steamid64);
          MaybeRefreshAsync(p->steamid64);
          ++*static_cast<int*>(user);
        }
        return 1;
      },
      &n);
  Log(RU_LOG_INFO, "refreshing loadouts for %d connected player(s)", n);
}

void OnDebugAs(void*, const ru_command_ctx* ctx) {
  if (!DebugOn()) {
    Log(RU_LOG_WARN, "skins_debug_as needs ru config set debug 1");
    return;
  }
  if (ctx->argc < 3) {
    Log(RU_LOG_INFO, "usage: skins_debug_as <bot slot> <steamid64|0>");
    return;
  }
  const int slot = std::atoi(ctx->argv[1]);
  const uint64_t sid = std::strtoull(ctx->argv[2], nullptr, 10);
  if (!SetDebugAs(slot, sid)) {
    Log(RU_LOG_WARN, "bad slot %d", slot);
    return;
  }
  if (sid) MaybeRefreshAsync(sid);
  Log(RU_LOG_INFO, "debug: slot %d uses the loadout of %llu (bots only; takes effect on respawn / new weapons)",
      slot, static_cast<unsigned long long>(sid));
}

}  // namespace

bool WarmupLike() { return SkinsReloadAllowed(RuMode()); }

std::string SkinsText(const std::string& lang, const std::string& key,
                      const std::vector<std::pair<std::string, std::string>>& args) {
  return g_text.Tr(lang, key, args);
}

}  // namespace skins

using namespace skins;

extern "C" {

READYUP_PLUGIN_EXPORT const ru_plugin_info* readyup_plugin_info(void) {
  static const ru_plugin_info info = {
      sizeof(ru_plugin_info),
      (1u << 16) | 1u,  // needs API 1.1 (entities, schema, raw events, config_dir)
      "skins",
      SKINS_VERSION,
      "Ready Up",
      "weapon paints, knives, gloves and agents (loadouts.json or the platform)",
  };
  return &info;
}

READYUP_PLUGIN_EXPORT int readyup_plugin_load(const ru_api* api, uint32_t core_api_version) {
  if (RU_API_VERSION_MAJOR(core_api_version) != 1 || !RU_API_HAS(api, stash_get)) return 1;
  try {
    g_api = api;
    g_text = {};
    if (const std::string err = g_text.Load(kReadyUpLocales, kReadyUpLocaleCount); !err.empty())
      Log(RU_LOG_WARN, "locales: %s", err.c_str());
    detail::ResetOffsets();
    g_haveStore = LoadoutStart();
    if (!g_haveStore) Log(RU_LOG_WARN, "loadouts unavailable (%s); skins stay idle", LoadoutStatus().c_str());
    g_precacheSent = false;
    g_precacheNextTry = 0;
    api->on_tick(api->self, OnTick, nullptr);
    api->subscribe_game_event(api->self, "player_spawn", OnSpawnEvent, nullptr);
    api->subscribe_game_event(api->self, "item_equip", OnPrefetchEvent, nullptr);
    api->subscribe_game_event(api->self, "item_pickup", OnPrefetchEvent, nullptr);
    api->subscribe_game_event(api->self, "player_death", OnDeathEvent, nullptr);
    api->subscribe_game_event(api->self, "round_prestart", OnRoundChangeEvent, nullptr);
    api->subscribe_game_event(api->self, "round_start", OnRoundChangeEvent, nullptr);
    // A player taking a team, or one leaving (a bot kicked to make room), deletes and recreates
    // entities too: a re-give in that tick crashed server-2 when a player joined CT
    // (WriteEnterPVS: GetEntServerClass failed for ent 300, 2026-11-24, twice). Same quiet window.
    api->subscribe_game_event(api->self, "player_team", OnRoundChangeEvent, nullptr);
    api->subscribe_game_event(api->self, "player_disconnect", OnRoundChangeEvent, nullptr);
    api->register_console_command(api->self, "skins_status", OnStatus, nullptr);
    api->register_console_command(api->self, "skins_refresh", OnRefresh, nullptr);
    api->register_chat_command(api->self, ".skins", OnSkinsChat, nullptr);
    // The same menu under the names players know from other servers (Sivert, 2026-12-03).
    api->register_chat_command(api->self, ".skin", OnSkinsChat, nullptr);
    api->register_chat_command(api->self, ".ws", OnSkinsChat, nullptr);
    // A bot dressed in a player's loadout, for testing: only on a dev server (dev=1).
    if (RU_API_HAS(api, dev_mode) && api->dev_mode && api->dev_mode(api->self))
      api->register_console_command(api->self, "skins_debug_as", OnDebugAs, nullptr);
    if (RU_API_HAS(api, provide_interface)) {
      api->provide_interface(api->self, RU_SELFTEST_IFACE_PREFIX "skins", RU_SELFTEST_IFACE_VERSION,
                             const_cast<ru_selftest_iface_v1*>(&g_selftestIface));
      api->provide_interface(api->self, RU_SKINS_IFACE_NAME, RU_SKINS_IFACE_VERSION, const_cast<ru_skins_v1*>(&g_skinsIface));
    }
    g_lastInertCheck = -1e9;
    Log(RU_LOG_INFO, "loaded " SKINS_VERSION " (%s)", LoadoutStatus().c_str());
    return 0;
  } catch (const std::exception& e) {
    Log(RU_LOG_ERROR, "load failed: %s", e.what());
    LoadoutStop();
    return 2;
  }
}

READYUP_PLUGIN_EXPORT void readyup_plugin_unload(void) {
  // Join the loadout worker before the image is unmapped. Paints already applied stay on live
  // entities (ordinary entity state; they reset on respawn / map change).
  try {
    InventoryForgetAll();
    LoadoutStop();
  } catch (...) {
  }
  Log(RU_LOG_INFO, "unloaded");
  g_api = nullptr;
}

}  // extern "C"
