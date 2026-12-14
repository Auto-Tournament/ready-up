// readyup-midas: a fun plugin. Every weapon a Midas player picks up (buys, gets at spawn, picks
// off the floor) turns gold. It stays gold when someone else picks it up (Midas touch).
//
// Gold, two ways (`finish`):
//   - a gold paint kit (`paint_kit`, default 1025 "Gold Brick") through the skins plugin's
//     readyup.skins.v1 paint_weapon, when skins.so is loaded and active (finish=auto, default);
//   - else, and for knives / grenades / C4, the render colour: m_clrRender = `color`
//     (default 255,200,40). The server can't send clients custom textures.
//
// Who is Midas: the players in `midas_steamids`, the players an admin gave it to (`.ru midas give
// <player>`, kept in plugins/midas/given.txt), plus with best_player=1 the best player of the
// map (top ADR or kills, `best_player_stat`) from the match plugin's stats (readyup.match.v1
// map_stats), picked a few ticks after a round start (every round once
// `best_player_min_rounds` are played, or at each new half: `best_player_when`). Scrims only
// unless best_player_in_matches=1.
//
// Admins: `.ru midas` (who is Midas and why), `.ru midas give <player>` (toggles), `.ru midas take
// <player>`. Replies go to the sender only.
//
// Gold equipment: grenades a Midas player throws and the bomb they plant get the gold model of
// their item (models.txt by item definition index; no line, no change).
//
// StatTrak (`stattrak=1`, default): the Midas weapons a Midas player holds (guns and knives) show
// a StatTrak counter = the player's kills on this map (the match plugin's stats while they record,
// else Midas's own player_death count since the map started), rewritten when it changes.
//
//   the midas section of config.json, re-read every 5 s: docs/PLUGIN-SETTINGS.md.
//
// Never active under the valve ruleset (the match plugin's ruleset, else config.json's): going
// inert puts every weapon it touched back (white / handed back to skins.so), and so does
// unloading. `ru plugin reload midas` therefore restores, then the new image paints again on the
// next pickup / spawn. Engine access through ru_api only (schema offsets, entity handles,
// entity_mark_changed); paint kits only through skins.so.
#include "midas_rules.h"

#include "readyup/match_iface.h"
#include "readyup/plugin_api.h"
#include "readyup/i18n.h"
#include "readyup/i18n_api.h"
#include "readyup/selftest_iface.h"
#include "readyup/skins_iface.h"

#include <sys/stat.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <iterator>
#include <map>
#include <sstream>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#ifndef MIDAS_VERSION
#define MIDAS_VERSION "dev"
#endif

extern const readyup::i18n::Locale kReadyUpLocales[];  // locales/ (readyup_embed_locales)
extern const size_t kReadyUpLocaleCount;

namespace midas {
namespace {

const ru_api* g_api = nullptr;

struct Offsets {
  bool resolved = false;
  int ctrl_playerPawn = -1;      // CCSPlayerController::m_hPlayerPawn (CHandle)
  int ctrl_steamId = -1;         // CBasePlayerController::m_steamID
  int pawn_weaponServices = -1;  // CBasePlayerPawn::m_pWeaponServices (ptr)
  int ws_myWeapons = -1;         // CPlayer_WeaponServices::m_hMyWeapons (CNetworkUtlVectorBase<CHandle>)
  int clrRender = -1;            // CBaseModelEntity::m_clrRender (Color: r, g, b, a bytes)
  int teamNum = -1;              // CBaseEntity::m_iTeamNum (optional: team kills don't count for StatTrak)
  bool Ok() const {
    return ctrl_playerPawn >= 0 && ctrl_steamId >= 0 && pawn_weaponServices >= 0 && ws_myWeapons >= 0 && clrRender >= 0;
  }
} g_off;

// Config (refreshed every 5 s) and state.
bool g_enabled = false;
std::set<uint64_t> g_midas;         // midas_steamids
std::set<uint64_t> g_given;         // given by an admin (.ru midas give), plugins/midas/given.txt
std::string g_givenPath;
Rgba g_color = kGold;
Finish g_finish = Finish::kAuto;
int g_paintKit = kGoldPaintKit;
float g_paintWear = 0.0f;
int g_paintSeed = 0;
bool g_bestOn = false;              // best_player
bool g_bestInMatches = false;       // best_player_in_matches
BestStat g_bestStat = BestStat::kAdr;
BestWhen g_bestWhen = BestWhen::kRound;
int g_bestMinRounds = 3;
std::string g_ruleset = "default";
bool g_active = false;
double g_lastConfig = -1e9;
int g_pending[65] = {};             // ticks left to (re)check a slot's weapons after an event
std::set<uint32_t> g_tinted;        // weapon handles this image tinted (restored when inert / unloading)
std::set<uint32_t> g_painted;       // weapon handles painted through skins.so (handed back likewise)
uint64_t g_best = 0;                // the best player's SteamID64 while they are Midas, else 0
std::string g_bestLine;             // why (selftest)
int g_lastPickHalf = 0;             // best_player_when=half: the half the last pick was for
int g_pickIn = 0;                   // ticks until the pick after a round start (0 = none pending)
// StatTrak (`stattrak`, default 1): Midas weapons count the Midas player's kills on this map.
bool g_stattrakOn = true;
bool g_debugBots = false;           // debug_midas_bots=1 with debug on (dev): bots are Midas too
std::map<uint64_t, int> g_ownKills; // player_death kills since the map started (KillKey)
std::map<uint32_t, int> g_stattrak; // weapon handle -> the count written on it
int g_stattrakDue[65] = {};         // ticks until a slot's counter is refreshed after a kill

std::string ConfigValue(const char* key) {
  char buf[512] = {};
  return g_api->config_get(g_api->self, key, buf, sizeof(buf)) > 0 ? std::string(buf) : std::string();
}

void ResolveOffsets() {
  if (g_off.resolved) return;
  if (g_api->entity_system_status(g_api->self) != RU_ENTSYS_OK) return;
  auto F = [](const char* c, const char* f) { return g_api->schema_offset(g_api->self, c, f); };
  g_off.ctrl_playerPawn = F("CCSPlayerController", "m_hPlayerPawn");
  g_off.ctrl_steamId = F("CBasePlayerController", "m_steamID");
  g_off.pawn_weaponServices = F("CBasePlayerPawn", "m_pWeaponServices");
  g_off.ws_myWeapons = F("CPlayer_WeaponServices", "m_hMyWeapons");
  g_off.clrRender = F("CBaseModelEntity", "m_clrRender");
  g_off.teamNum = F("CBaseEntity", "m_iTeamNum");
  g_off.resolved = true;
  if (!g_off.Ok()) {
    ru_logf(g_api, RU_LOG_WARN, "schema fields missing (m_clrRender=%d, weapons=%d/%d); no tint", g_off.clrRender,
            g_off.pawn_weaponServices, g_off.ws_myWeapons);
  }
}

template <typename T>
T Rd(const void* base, int off) {
  T v{};
  std::memcpy(&v, static_cast<const unsigned char*>(base) + off, sizeof(T));
  return v;
}

// Writes the colour when it differs. True if written.
bool SetColor(void* ent, const Rgba& c) {
  unsigned char* p = static_cast<unsigned char*>(ent) + g_off.clrRender;
  const unsigned char want[4] = {c.r, c.g, c.b, c.a};
  if (std::memcmp(p, want, 4) == 0) return false;
  std::memcpy(p, want, 4);
  g_api->entity_mark_changed(g_api->self, ent);
  return true;
}

// skins.so's readyup.skins.v1 with paint_weapon, or NULL (not loaded / reloading). Look it up in
// every callback: the pointer is only valid until skins.so can unload.
const ru_skins_v1* Skins() {
  const auto* s = static_cast<const ru_skins_v1*>(g_api->get_interface(g_api->self, RU_SKINS_IFACE_NAME, 1));
  return s && RU_API_HAS(s, paint_weapon) && s->active && s->paint_weapon ? s : nullptr;
}

unsigned MidasWhy(uint64_t sid) { return MidasReasons(g_active, g_midas, g_given, g_best, sid); }
bool IsMidas(uint64_t sid) { return MidasWhy(sid) != 0; }
// A player slot is Midas: its SteamID64, or (debug_midas_bots, dev) any bot (SteamID64 0).
bool IsMidasSlot(uint64_t sid) { return IsMidas(sid) || (g_active && g_debugBots && sid == 0); }

void SwapOutStatTrak(const std::set<uint32_t>& handles, const char* why);

// Puts one weapon back: white, and handed back to skins.so if it painted it. True if it was ours.
// Its StatTrak counter can't be taken off (the core has no attribute remove): callers swap the
// weapons that had one for new ones (SwapOutStatTrak).
bool RestoreWeapon(uint32_t h, const ru_skins_v1* skins) {
  bool ours = false;
  if (g_stattrak.erase(h)) ours = true;
  void* w = g_api->entity_from_handle(g_api->self, h);
  if (g_tinted.erase(h)) {
    ours = true;
    if (w) SetColor(w, kWhite);
  }
  if (g_painted.erase(h)) {
    ours = true;
    if (w && skins) skins->paint_weapon(h, 0, 0, 0.0f, 0);
  }
  return ours;
}

// swapStatTrak: weapons that carry a Midas StatTrak counter are swapped for new ones (skins.so
// refresh_weapons); not when the caller swaps Midas players' weapons itself (finish changed).
void RestoreAll(const char* why, bool swapStatTrak = true) {
  if (g_tinted.empty() && g_painted.empty() && g_stattrak.empty()) return;
  int n = 0;
  std::set<uint32_t> counted;
  for (const auto& kv : g_stattrak) counted.insert(kv.first);
  if (g_off.Ok() && g_api->entity_system_status(g_api->self) == RU_ENTSYS_OK) {
    const ru_skins_v1* skins = Skins();
    std::set<uint32_t> all = g_tinted;
    all.insert(g_painted.begin(), g_painted.end());
    all.insert(counted.begin(), counted.end());
    for (uint32_t h : all) n += RestoreWeapon(h, skins) ? 1 : 0;
    if (swapStatTrak) SwapOutStatTrak(counted, why);
  }
  ru_logf(g_api, RU_LOG_INFO, "restored %d weapon(s) to their normal look (%s)", n, why);
  g_tinted.clear();
  g_painted.clear();
  g_stattrak.clear();
}

// skins.so's set_player_paint: Midas players' new weapons get the gold paint kit when they are
// created, before they are networked, instead of their loadout skin (a weapon painted after
// that keeps its old wear on clients, and bought weapons were not gold at all). Sent again on
// every config read (5 s) so a reloaded skins.so gets it back; `clear`: take it all back.
std::set<uint64_t> g_overrideSent;
std::set<uint32_t> g_modelFailed, g_noModel;  // logged once per weapon handle
std::set<uint32_t> g_modelled;  // weapon handles given a Midas model (model_<classname>)

// plugins/midas/models.txt (the readyup_midas addon's midas_models.txt): "<defindex> <classname> <model>"
// per line. Items sharing a classname (M4A4 / M4A1-S, USP-S / P2000, knives, ...) are told apart by
// the item definition index. Re-read with the config.
std::map<int, std::string> g_modelByDef;
std::string g_modelsPath;
void LoadModelList() {
  // Read again only when the file changed (mtime, size): this runs every 5 s on the game thread
  // (RefreshConfig), and reading it each time showed up in midas' slow frames (Vikunja #486).
  static int64_t s_mtimeNs = -1, s_size = -2;
  struct stat st {};
  const bool exists = ::stat(g_modelsPath.c_str(), &st) == 0;
  const int64_t mtime = exists ? static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec : 0;
  const int64_t size = exists ? static_cast<int64_t>(st.st_size) : -1;
  if (mtime == s_mtimeNs && size == s_size) return;
  s_mtimeNs = mtime;
  s_size = size;
  std::map<int, std::string> m;
  std::ifstream f(g_modelsPath);
  std::string line;
  while (std::getline(f, line)) {
    std::istringstream ss(line);
    int def = 0;
    std::string cls, model;
    if (line.empty() || line[0] == '#' || !(ss >> def >> cls >> model) || def <= 0) continue;
    m[def] = model;
  }
  if (m != g_modelByDef) {
    g_modelByDef = std::move(m);
    ru_logf(g_api, RU_LOG_INFO, "models.txt: %zu weapon model(s)", g_modelByDef.size());
  }
}

int ItemDefIndex(void* w) {
  const int mgr = g_api->schema_offset(g_api->self, "CEconEntity", "m_AttributeManager");
  const int item = g_api->schema_offset(g_api->self, "CAttributeContainer", "m_Item");
  const int def = g_api->schema_offset(g_api->self, "CEconItemView", "m_iItemDefinitionIndex");
  if (mgr < 0 || item < 0 || def < 0) return 0;
  uint16_t v = 0;
  std::memcpy(&v, static_cast<unsigned char*>(w) + mgr + item + def, sizeof(v));
  return v;
}

// model_def_<n> ([midas]) > models.txt > model_<classname> ([midas]).
std::string ModelForDef(int def, const char* classname) {
  if (def > 0) {
    const std::string byCfg = ConfigValue(("model_def_" + std::to_string(def)).c_str());
    if (!byCfg.empty()) return byCfg;
    const auto it = g_modelByDef.find(def);
    if (it != g_modelByDef.end()) return it->second;
  }
  return classname && *classname ? ConfigValue((std::string("model_") + classname).c_str()) : std::string();
}
std::string ModelFor(void* w, const char* classname) { return ModelForDef(ItemDefIndex(w), classname); }

// A Midas model is drawn with its normal (hd) mesh. The gold paint kit through skins.so may be a
// legacy one, which switches the weapon to the legacy mesh (m_MeshGroupMask 2, body 1): on the Midas
// model that put the charm on the wrong attachment. Mesh group mask: m_CBodyComponent ->
// CBodyComponentSkeletonInstance::m_skeletonInstance -> m_modelState.m_MeshGroupMask.
// CUtlStringToken of a name: MurmurHash2 of the lower-cased bytes, seed 0x31415926 (Source 2).
uint32_t StringToken(const std::string& name) {
  const uint32_t m = 0x5bd1e995;
  const int r = 24;
  uint32_t h = 0x31415926u ^ static_cast<uint32_t>(name.size());
  std::string low = name;
  for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const unsigned char* d = reinterpret_cast<const unsigned char*>(low.data());
  size_t len = low.size();
  while (len >= 4) {
    uint32_t k = static_cast<uint32_t>(d[0]) | static_cast<uint32_t>(d[1]) << 8 | static_cast<uint32_t>(d[2]) << 16 |
                 static_cast<uint32_t>(d[3]) << 24;
    k *= m;
    k ^= k >> r;
    k *= m;
    h *= m;
    h ^= k;
    d += 4;
    len -= 4;
  }
  switch (len) {
    case 3: h ^= static_cast<uint32_t>(d[2]) << 16; [[fallthrough]];
    case 2: h ^= static_cast<uint32_t>(d[1]) << 8; [[fallthrough]];
    case 1: h ^= d[0]; h *= m;
  }
  h ^= h >> 13;
  h *= m;
  h ^= h >> 15;
  return h;
}

// model_group=<name>: one of the Midas model's material groups (the readyup_midas addon: brushed,
// matte, painted, silver; empty = its default, polished gold). CSkeletonInstance::m_materialGroup
// (on 1.41.8.5) holds the group name's string token.
void UseMaterialGroup(void* w, const std::string& group) {
  const int body = g_api->schema_offset(g_api->self, "CBaseEntity", "m_CBodyComponent");
  const int skel = g_api->schema_offset(g_api->self, "CBodyComponentSkeletonInstance", "m_skeletonInstance");
  const int state = g_api->schema_offset(g_api->self, "CSkeletonInstance", "m_modelState");
  if (body < 0 || skel < 0 || state < 0) return;
  void* bc = Rd<void*>(w, body);
  if (!bc) return;
  if (group.empty()) return;  // the model's default group; a wrong token would drop every remap
  const uint32_t token = StringToken(group);
  // Where m_materialGroup lives differs between builds: look it up once and log where it was found.
  static int where = -2, off = -1;
  static const char* const kClasses[] = {"CSkeletonInstance", "CModelState", "CBodyComponentSkeletonInstance",
                                         "CBaseModelEntity", "CGameSceneNode", "CBodyComponent"};
  if (where == -2) {
    where = -1;
    for (int i = 0; i < 6 && where < 0; ++i) {
      off = g_api->schema_offset(g_api->self, kClasses[i], "m_materialGroup");
      if (off >= 0) where = i;
    }
    ru_logf(g_api, RU_LOG_INFO, "m_materialGroup: %s", where >= 0 ? kClasses[where] : "not found");
  }
  unsigned char* base = nullptr;
  switch (where) {
    case 0: base = static_cast<unsigned char*>(bc) + skel; break;
    case 1: base = static_cast<unsigned char*>(bc) + skel + state; break;
    case 2: case 5: base = static_cast<unsigned char*>(bc); break;
    case 3: base = static_cast<unsigned char*>(w); break;
    default: return;  // CGameSceneNode / not found: not handled
  }
  std::memcpy(base + off, &token, sizeof(token));
}

// A charm can't be placed on a Midas model: CS2 positions charms from the model's compiled
// KeychainMarkup, which the public Workshop Tools can't build, so it floated with the viewmodel.
// keep_charm=0 (default) clears the player's charm on Midas-model weapons: "keychain slot 0 id" = 0
// in both attribute lists of the weapon's CEconItemView.
void RemoveCharm(void* w) {
  if (!RU_API_HAS(g_api, econ_attr_set_by_name)) return;
  const int mgr = g_api->schema_offset(g_api->self, "CEconEntity", "m_AttributeManager");
  const int item = g_api->schema_offset(g_api->self, "CAttributeContainer", "m_Item");
  const int dyn = g_api->schema_offset(g_api->self, "CEconItemView", "m_NetworkedDynamicAttributes");
  const int lst = g_api->schema_offset(g_api->self, "CEconItemView", "m_AttributeList");
  if (mgr < 0 || item < 0) return;
  unsigned char* view = static_cast<unsigned char*>(w) + mgr + item;
  for (int off : {dyn, lst}) {
    if (off >= 0) g_api->econ_attr_set_by_name(g_api->self, view + off, "keychain slot 0 id", 0.0);
  }
}

void UseNormalMesh(void* w) {
  const int body = g_api->schema_offset(g_api->self, "CBaseEntity", "m_CBodyComponent");
  const int skel = g_api->schema_offset(g_api->self, "CBodyComponentSkeletonInstance", "m_skeletonInstance");
  const int state = g_api->schema_offset(g_api->self, "CSkeletonInstance", "m_modelState");
  const int mask = g_api->schema_offset(g_api->self, "CModelState", "m_MeshGroupMask");
  if (body >= 0 && skel >= 0 && state >= 0 && mask >= 0) {
    void* bc = Rd<void*>(w, body);
    if (bc) {
      const uint64_t one = 1;
      std::memcpy(static_cast<unsigned char*>(bc) + skel + state + mask, &one, sizeof(one));
    }
  }
  if (RU_API_HAS(g_api, entity_set_bodygroup_by_name)) g_api->entity_set_bodygroup_by_name(g_api->self, w, "body", 0);
  g_api->entity_mark_changed(g_api->self, w);
}
bool g_configRead = false;   // [midas] read once since load
bool g_refreshHeld = false;  // the finish changed: refresh held weapons after the next sync

// Swaps every Midas player's held weapons for new ones (skins.so refresh_weapons), so a new finish
// shows at once: the weapons are painted when they are created.
void RefreshMidasWeapons() {
  const ru_skins_v1* s = Skins();
  if (!s || !RU_API_HAS(s, refresh_weapons) || !s->refresh_weapons) return;
  for (uint64_t sid : g_overrideSent) {
    const int slot = g_api->slot_for_steamid(g_api->self, sid);
    if (slot < 0 || slot >= 64) continue;
    s->refresh_weapons(slot);
    g_api->chat_to_slot(g_api->self, slot, ("Midas: settings applied: finish " + std::to_string(g_paintKit) + ", wear " +
                                            std::to_string(g_paintWear).substr(0, 4) + ", seed " + std::to_string(g_paintSeed)).c_str());
  }
}
void SyncPaintOverrides(bool clear) {
  const auto* s = static_cast<const ru_skins_v1*>(g_api->get_interface(g_api->self, RU_SKINS_IFACE_NAME, 1));
  if (!s || !RU_API_HAS(s, set_player_paint) || !s->set_player_paint) {
    g_overrideSent.clear();
    return;
  }
  const std::set<uint64_t> want = clear ? std::set<uint64_t>{} : PaintOverrideSet(g_active, g_finish, EffectiveMidas(true, g_midas, g_given, 0), g_best);
  const bool tags = RU_API_HAS(s, set_player_name_tag) && s->set_player_name_tag;
  // name_tag (default none): a name Midas weapons show instead of the skin's own name.
  const std::string tag = ConfigValue("name_tag");
  for (uint64_t sid : g_overrideSent) {
    if (want.count(sid)) continue;
    s->set_player_paint(sid, 0, 0.0f, 0);
    if (tags) s->set_player_name_tag(sid, "");
  }
  for (uint64_t sid : want) {
    s->set_player_paint(sid, g_paintKit, g_paintWear, g_paintSeed);
    if (tags) s->set_player_name_tag(sid, tag == "off" ? "" : tag.c_str());  // "" = no name tag
  }
  g_overrideSent = want;
}

// Calls fn(handle, weapon) for each weapon the player in `slot` holds; returns their SteamID64
// (0: no controller / pawn).
template <typename Fn>
uint64_t ForHeldWeapons(int slot, Fn&& fn) {
  void* ctrl = g_api->entity_by_index(g_api->self, slot + 1);
  if (!ctrl) return 0;
  const uint64_t sid = Rd<uint64_t>(ctrl, g_off.ctrl_steamId);
  void* pawn = g_api->entity_from_handle(g_api->self, Rd<uint32_t>(ctrl, g_off.ctrl_playerPawn));
  if (!pawn) return sid;
  void* ws = Rd<void*>(pawn, g_off.pawn_weaponServices);
  if (!ws) return sid;
  // CNetworkUtlVectorBase<CHandle<CBasePlayerWeapon>>: { int m_Size; <pad>; CHandle* m_pElements; }
  const int count = Rd<int32_t>(ws, g_off.ws_myWeapons);
  const uint32_t* handles = Rd<const uint32_t*>(ws, g_off.ws_myWeapons + 8);
  if (!handles || count <= 0 || count > 64) return sid;
  for (int i = 0; i < count; ++i) {
    if (void* w = g_api->entity_from_handle(g_api->self, handles[i])) fn(handles[i], w);
  }
  return sid;
}

// Weapons that lost their Midas StatTrak counter: the "kill eater" attribute can't be removed
// through ru_api, so every player holding one gets their weapons swapped for new ones (skins.so
// refresh_weapons: removed now, given back two ticks later with their ammo). Without skins.so the
// counter stays (frozen) until the weapon is replaced; logged.
void SwapOutStatTrak(const std::set<uint32_t>& handles, const char* why) {
  if (handles.empty() || !g_off.Ok() || g_api->entity_system_status(g_api->self) != RU_ENTSYS_OK) return;
  const ru_skins_v1* s = Skins();
  const bool canSwap = s && RU_API_HAS(s, refresh_weapons) && s->refresh_weapons;
  int swapped = 0, stuck = 0, held = 0;
  for (int slot = 0; slot < 64; ++slot) {
    int n = 0;
    ForHeldWeapons(slot, [&](uint32_t h, void*) { n += handles.count(h) ? 1 : 0; });
    if (n == 0) continue;
    held += n;
    if (canSwap && s->refresh_weapons(slot) == 1) ++swapped;
    else ++stuck;
  }
  if (swapped || stuck) {
    ru_logf(g_api, stuck ? RU_LOG_WARN : RU_LOG_INFO, "stattrak off %d held weapon(s) (%s): %d player(s) get new weapons%s",
            held, why, swapped, stuck ? ", the counter stays on the others' (no skins.so refresh_weapons)" : "");
  }
}

void SetBest(uint64_t sid, const std::string& why);
void CheckBestAllowed();
void ReadCardConfig();
void UpdateCards();

void RefreshConfig(double now) {
  if (now - g_lastConfig < 5.0) return;
  g_lastConfig = now;
  g_enabled = ParseBool(ConfigValue("enabled"), false);
  LoadModelList();
  int bad = 0;
  const std::string ids = ConfigValue("midas_steamids");
  auto list = ParseSteamIds(ids, &bad);
  if (list != g_midas) {
    ru_logf(g_api, RU_LOG_INFO, "midas_steamids: %zu player(s)%s", list.size(), bad ? " (some entries are not SteamID64s)" : "");
    g_midas = std::move(list);
    for (int& p : g_pending) p = 16;  // check everyone's weapons again
  }
  Rgba c = kGold;
  const std::string cs = ConfigValue("color");
  if (!cs.empty() && !ParseColor(cs, &c)) ru_logf(g_api, RU_LOG_WARN, "color \"%s\" is not r,g,b[,a]; using gold", cs.c_str());
  if (c != g_color) {
    g_color = c;
    for (int& p : g_pending) p = 16;
  }
  // finish / paint kit: a change puts everything back, then paints again.
  Finish finish = Finish::kAuto;
  const std::string fs = ConfigValue("finish");
  if (!fs.empty() && !ParseFinish(fs, &finish)) ru_logf(g_api, RU_LOG_WARN, "finish \"%s\" is not auto|tint; using auto", fs.c_str());
  // paint_kit=skin: the player's own skin stays under a Midas model (its mesh, legacy or new, follows).
  const std::string pk = ConfigValue("paint_kit");
  const int kit = pk == "skin" ? -1 : ParseInt(pk, kGoldPaintKit, 1, 100000);
  const float wear = ParseFloat(ConfigValue("paint_wear"), 0.0f, 0.0f, 1.0f);
  const int seed = ParseInt(ConfigValue("paint_seed"), 0, 0, 1000);
  if (finish != g_finish || kit != g_paintKit || wear != g_paintWear || seed != g_paintSeed) {
    g_finish = finish;
    g_paintKit = kit;
    g_paintWear = wear;
    g_paintSeed = seed;
    RestoreAll("finish changed", false);  // no-op on the first read; Midas weapons are swapped below
    g_refreshHeld = g_configRead;   // [midas] saved: swap Midas players' held weapons for new ones
    ru_logf(g_api, RU_LOG_INFO, "finish %s, paint kit %d (wear %.2f, seed %d)", finish == Finish::kTint ? "tint" : "auto",
            kit, static_cast<double>(wear), seed);
    for (int& p : g_pending) p = 16;
  }
  // StatTrak counter on Midas weapons (default on). Switched off: the weapons that have one are swapped.
  const bool stattrak = ParseBool(ConfigValue("stattrak"), true);
  if (stattrak != g_stattrakOn) {
    g_stattrakOn = stattrak;
    ru_logf(g_api, RU_LOG_INFO, "stattrak %s", stattrak ? "on" : "off");
    if (!stattrak) {
      std::set<uint32_t> counted;
      for (const auto& kv : g_stattrak) counted.insert(kv.first);
      g_stattrak.clear();
      SwapOutStatTrak(counted, "stattrak=0");
    } else {
      for (int& p : g_pending) p = 16;
    }
  }
  const bool debugBots = ParseBool(ConfigValue("debug_midas_bots"), false) && g_api->debug_enabled(g_api->self);
  if (debugBots != g_debugBots) {
    g_debugBots = debugBots;
    ru_logf(g_api, RU_LOG_INFO, "debug_midas_bots: bots are %sMidas", debugBots ? "" : "no longer ");
    for (int& p : g_pending) p = 16;
  }
  // Best player.
  g_bestOn = ParseBool(ConfigValue("best_player"), false);
  g_bestInMatches = ParseBool(ConfigValue("best_player_in_matches"), false);
  BestStat stat = BestStat::kAdr;
  const std::string ss = ConfigValue("best_player_stat");
  if (!ss.empty() && !ParseBestStat(ss, &stat)) ru_logf(g_api, RU_LOG_WARN, "best_player_stat \"%s\" is not adr|kills; using adr", ss.c_str());
  BestWhen when = BestWhen::kRound;
  const std::string ws = ConfigValue("best_player_when");
  if (!ws.empty() && !ParseBestWhen(ws, &when)) ru_logf(g_api, RU_LOG_WARN, "best_player_when \"%s\" is not round|half; using round", ws.c_str());
  g_bestStat = stat;
  g_bestWhen = when;
  g_bestMinRounds = ParseInt(ConfigValue("best_player_min_rounds"), 3, 0, 30);
  std::string ruleset = "default";
  const auto* m = static_cast<const ru_match_v1*>(g_api->get_interface(g_api->self, RU_MATCH_IFACE_NAME, 1));
  if (m && RU_API_HAS(m, ruleset) && m->ruleset && m->ruleset()) ruleset = m->ruleset();
  else if (!ConfigValue("ruleset").empty()) ruleset = ConfigValue("ruleset");
  g_ruleset = ruleset;
  const bool active = Active(g_enabled, g_ruleset);
  if (active != g_active) {
    g_active = active;
    if (active) {
      ru_logf(g_api, RU_LOG_INFO, "active: %zu Midas player(s) + %zu given, colour %d,%d,%d,%d", g_midas.size(),
              g_given.size(), g_color.r,
              g_color.g, g_color.b, g_color.a);
      for (int& p : g_pending) p = 16;
    } else {
      g_best = 0;
      g_bestLine.clear();
      RestoreAll(g_enabled ? "valve ruleset" : "disabled");
      ru_logf(g_api, RU_LOG_INFO, "inert (%s)", g_enabled ? "valve ruleset" : "enabled=0");
    }
  }
  CheckBestAllowed();
  SyncPaintOverrides(false);
  ReadCardConfig();
  UpdateCards();
  g_configRead = true;
  if (g_refreshHeld) {
    g_refreshHeld = false;
    RefreshMidasWeapons();
  }
}

// ---- best player ------------------------------------------------------------------------------

const ru_match_v1* Match() {
  const auto* m = static_cast<const ru_match_v1*>(g_api->get_interface(g_api->self, RU_MATCH_IFACE_NAME, 1));
  return m && RU_API_HAS(m, map_stats) && m->map_stats ? m : nullptr;
}

bool MapInfo(const ru_match_v1* m, ru_match_map_info* info, std::vector<PlayerTotals>* players) {
  *info = ru_match_map_info{};
  info->struct_size = sizeof(*info);
  auto collect = [](void* user, const ru_match_player_stats* p) {
    if (!p || p->struct_size < sizeof(ru_match_player_stats)) return;
    PlayerTotals t;
    t.steamid64 = p->steamid64;
    t.kills = p->kills;
    t.deaths = p->deaths;
    t.damage = p->damage;
    t.rounds = p->rounds_played;
    static_cast<std::vector<PlayerTotals>*>(user)->push_back(t);
  };
  return m->map_stats(info, players ? +collect : nullptr, players) == 1;
}

bool AllowedNow(const ru_match_map_info& info) {
  return g_active && BestPlayerAllowed(g_bestOn, g_bestInMatches, info.live != 0, info.scrim != 0, g_ruleset);
}

// Every 5 s: the rule switched off, the map stopped recording (postgame, idle) or a real match
// without best_player_in_matches -> no best-player Midas.
void CheckBestAllowed() {
  if (g_best == 0) return;
  const ru_match_v1* m = Match();
  ru_match_map_info info{};
  if (!m || !MapInfo(m, &info, nullptr) || !AllowedNow(info)) SetBest(0, "");
}

std::string PlayerName(uint64_t sid) {
  ru_player p{};
  p.struct_size = sizeof(p);
  if (g_api->get_player_by_steamid(g_api->self, sid, &p) == 1 && p.name[0]) return p.name;
  return std::to_string(sid);
}

// ---- cards: center HTML to a player who gains / loses Midas ------------------------------------
// Shown at the player's next spawn or round start (right away when Midas changes within the first
// seconds of a round, i.e. in freeze time) for kCardShow seconds. CS2 keeps a center panel steady
// only when it is re-sent every frame with the same HTML, so the card is sent every tick. It asks
// just below RU_HTML_PRIO_NOTICE: another plugin's notice (welcome, go-live, votes) or alert keeps
// it waiting, the ready / status HUD does not. Not on screen within kCardWindow of its start: tried
// again at the next spawn / round start. Everyone else keeps the chat line.
constexpr double kCardShow = 5.0;
constexpr double kCardWindow = 20.0;
constexpr double kFreezeGuess = 12.0;  // seconds after round_start that count as freeze time
constexpr int kCardPriority = RU_HTML_PRIO_NOTICE - 1;
bool g_cardsOn = true;
CardTexts g_cardTexts;
bool g_cardsPrimed = false;       // the first UpdateCards only remembers who is Midas (no card at load)
std::set<uint64_t> g_prevMidas;   // who was Midas at the last UpdateCards
uint64_t g_prevBest = 0;
std::string g_bestStatKey, g_bestValue;  // the last pick: stat.adr / stat.kills and the number
std::string g_bestWhyKey;                // why.adr / why.kills (the chat line)

// Player-facing text (plugins/midas/locales) in each player's language.
readyup::i18n::Catalog g_text;
std::string LangOf(uint64_t sid) { return readyup::i18n::LanguageOf(g_api, g_api->slot_for_steamid(g_api->self, sid)); }
// The card texts in `lang`: [midas]'s card_* when set (the server's own words), else locales/.
CardTexts TextsFor(const std::string& lang) {
  CardTexts t;
  auto pick = [&](const std::string& cfg, const char* key) { return cfg.empty() ? g_text.Tr(lang, key) : cfg; };
  t.title = pick(g_cardTexts.title, "card.title");
  t.best = pick(g_cardTexts.best, "card.best");
  t.given = pick(g_cardTexts.given, "card.given");
  t.config = pick(g_cardTexts.config, "card.config");
  t.lost = pick(g_cardTexts.lost, "card.lost");
  t.passed = pick(g_cardTexts.passed, "card.passed");
  return t;
}
double g_now = 0, g_prevNow = 0, g_lastRoundStart = -1e9;
struct PendingCard {
  std::string html;
  std::string what;  // for the log
  bool started = false;
  double startedAt = 0;
  double shown = 0;   // seconds on screen so far
  bool waitLogged = false;
};
std::map<uint64_t, PendingCard> g_cards;

void StartCard(uint64_t sid, PendingCard& c) {
  if (c.started) return;
  c.started = true;
  c.startedAt = g_now;
  c.shown = 0;
  c.waitLogged = false;
  (void)sid;
}

void QueueCard(uint64_t sid, const std::string& html, const std::string& what) {
  if (sid == 0 || g_api->slot_for_steamid(g_api->self, sid) < 0) return;  // not connected: no card
  PendingCard c;
  c.html = html;
  c.what = what;
  g_cards[sid] = c;
  const bool now = g_now - g_lastRoundStart < kFreezeGuess;
  if (now) StartCard(sid, g_cards[sid]);
  if (g_api->debug_enabled(g_api->self)) {
    ru_logf(g_api, RU_LOG_DEBUG, "card for %s (%s): %s", PlayerName(sid).c_str(), what.c_str(),
            now ? "now (freeze time)" : "at their next spawn / round start");
  }
}

// Who gained / lost Midas since the last call: their card. Called after anything that changes it.
void UpdateCards() {
  const std::set<uint64_t> now = EffectiveMidas(g_active, g_midas, g_given, g_best);
  if (!g_cardsPrimed) {
    g_cardsPrimed = true;
  } else if (g_cardsOn) {
    for (uint64_t sid : now) {
      if (g_prevMidas.count(sid)) continue;
      const unsigned why = MidasWhy(sid);
      const std::string lang = LangOf(sid);
      QueueCard(sid, GainCardHtml(TextsFor(lang), why, g_bestStatKey.empty() ? "" : g_text.Tr(lang, g_bestStatKey), g_bestValue),
                (why & kWhyBest) ? "gained: best player" : (why & kWhyGiven) ? "gained: given" : "gained: midas_steamids");
    }
    for (uint64_t sid : g_prevMidas) {
      if (now.count(sid)) continue;
      const bool passed = sid == g_prevBest && g_best != 0 && g_best != sid;
      QueueCard(sid, LostCardHtml(TextsFor(LangOf(sid)), passed ? PlayerName(g_best) : std::string()),
                passed ? "lost: passed on" : "lost");
    }
  }
  g_prevMidas = now;
  g_prevBest = g_best;
}

int SendCard(int slot, const std::string& html) {
  if (RU_API_HAS(g_api, center_html_to_slot_prio) && g_api->center_html_to_slot_prio) {
    return g_api->center_html_to_slot_prio(g_api->self, slot, html.c_str(), 1, kCardPriority);
  }
  return RU_API_HAS(g_api, center_html_to_slot) && g_api->center_html_to_slot &&
                 g_api->center_html_to_slot(g_api->self, slot, html.c_str(), 1) == 1 ? 1 : 0;
}

void ProcessCards() {
  const double dt = std::min(0.1, std::max(0.0, g_now - g_prevNow));
  const bool debug = g_api->debug_enabled(g_api->self) != 0;
  for (auto it = g_cards.begin(); it != g_cards.end();) {
    PendingCard& c = it->second;
    const int slot = g_api->slot_for_steamid(g_api->self, it->first);
    if (slot < 0 || slot >= 64) {  // left
      it = g_cards.erase(it);
      continue;
    }
    if (!c.started) {
      ++it;
      continue;
    }
    if (g_now - c.startedAt > kCardWindow) {
      c.started = false;
      if (debug) ru_logf(g_api, RU_LOG_DEBUG, "card for slot %d (%s) delayed to the next spawn / round start", slot, c.what.c_str());
      ++it;
      continue;
    }
    const int rc = SendCard(slot, c.html);
    if (rc == 0) {
      if (debug) ru_logf(g_api, RU_LOG_DEBUG, "card for slot %d (%s) dropped: no center HTML", slot, c.what.c_str());
      it = g_cards.erase(it);
      continue;
    }
    if (rc < 0) {
      if (debug && !c.waitLogged) ru_logf(g_api, RU_LOG_DEBUG, "card for slot %d (%s) waits: another panel is up", slot, c.what.c_str());
      c.waitLogged = true;
      ++it;
      continue;
    }
    c.shown += dt;
    if (c.shown < kCardShow) {
      ++it;
      continue;
    }
    if (RU_API_HAS(g_api, center_html_release) && g_api->center_html_release) g_api->center_html_release(g_api->self, slot);
    if (debug) ru_logf(g_api, RU_LOG_DEBUG, "card for slot %d (%s) shown", slot, c.what.c_str());
    it = g_cards.erase(it);
  }
}

void ReadCardConfig() {
  g_cardsOn = ParseBool(ConfigValue("cards"), true);
  // Only what [midas] sets; the rest comes from locales/ in each player's language (TextsFor).
  g_cardTexts.title = ConfigValue("card_title");
  g_cardTexts.best = ConfigValue("card_best");
  g_cardTexts.given = ConfigValue("card_given");
  g_cardTexts.config = ConfigValue("card_config");
  g_cardTexts.lost = ConfigValue("card_lost");
  g_cardTexts.passed = ConfigValue("card_passed");
  if (!g_cardsOn) g_cards.clear();
}

// `sid` stopped being Midas (call after the sets changed and SyncPaintOverrides): the weapons they
// hold go back to normal (a StatTrak counter is swapped off); weapons they dropped stay gold.
// Nothing if they are still Midas for another reason.
void StopMidas(uint64_t sid) {
  if (sid == 0 || IsMidas(sid) || !g_off.Ok() || g_api->entity_system_status(g_api->self) != RU_ENTSYS_OK) return;
  const int slot = g_api->slot_for_steamid(g_api->self, sid);
  if (slot < 0 || slot >= 64) return;
  const ru_skins_v1* skins = Skins();
  std::set<uint32_t> counted;
  ForHeldWeapons(slot, [&](uint32_t h, void*) {
    if (g_stattrak.count(h)) counted.insert(h);
    RestoreWeapon(h, skins);
  });
  SwapOutStatTrak(counted, "no longer Midas");
}

// A new best-player Midas (0 = none). The previous one's held weapons go back to normal (unless
// they are Midas for another reason: midas_steamids, given); weapons they dropped stay gold.
void SetBest(uint64_t sid, const std::string& why) {
  if (sid == g_best) return;
  const uint64_t old = g_best;
  g_best = sid;
  g_bestLine = sid ? PlayerName(sid) + " (" + why + ")" : std::string();
  SyncPaintOverrides(false);
  StopMidas(old);
  UpdateCards();
  if (sid == 0) {
    if (old != 0) ru_logf(g_api, RU_LOG_INFO, "best player: no Midas now");
    return;
  }
  const int slot = g_api->slot_for_steamid(g_api->self, sid);
  if (slot >= 0 && slot < 64) g_pending[slot] = 16;
  const std::string name = PlayerName(sid);
  ru_logf(g_api, RU_LOG_INFO, "best player: %s (%llu) is Midas: %s", name.c_str(), static_cast<unsigned long long>(sid),
          why.c_str());
  readyup::i18n::ChatAll(g_api, 0, [&](const std::string& lang) {
    return g_text.Tr(lang, "chat.golden", {{"name", name}, {"why", g_text.Tr(lang, g_bestWhyKey.c_str(), {{"value", g_bestValue}})}});
  });
}

// A few ticks after a round start (the match plugin handles round_start on its tick first).
void PickBestPlayer() {
  const ru_match_v1* m = Match();
  std::vector<PlayerTotals> all;
  ru_match_map_info info{};
  if (!m || !MapInfo(m, &info, &all) || !AllowedNow(info)) {
    SetBest(0, "");
    return;
  }
  if (!PickNow(g_bestWhen, info.rounds, g_bestMinRounds, info.half, g_lastPickHalf)) return;
  if (g_bestWhen == BestWhen::kHalf) g_lastPickHalf = info.half;
  std::vector<PlayerTotals> connected;
  for (const auto& p : all) {
    if (g_api->slot_for_steamid(g_api->self, p.steamid64) >= 0) connected.push_back(p);
  }
  const uint64_t best = midas::PickBest(connected, g_bestStat, g_best);
  std::string why;
  for (const auto& p : connected) {
    if (p.steamid64 != best) continue;
    char buf[96];
    if (g_bestStat == BestStat::kAdr) std::snprintf(buf, sizeof(buf), "best ADR: %.0f", Adr(p));
    else std::snprintf(buf, sizeof(buf), "most kills: %d", p.kills);
    why = buf;
    g_bestStatKey = g_bestStat == BestStat::kAdr ? "stat.adr" : "stat.kills";
    g_bestWhyKey = g_bestStat == BestStat::kAdr ? "why.adr" : "why.kills";
    std::snprintf(buf, sizeof(buf), "%.0f", g_bestStat == BestStat::kAdr ? Adr(p) : static_cast<double>(p.kills));
    g_bestValue = buf;
  }
  SetBest(best, why);
}

// ---- StatTrak ---------------------------------------------------------------------------------

// g_ownKills key: the SteamID64; bots (0) by slot.
uint64_t KillKey(int slot, uint64_t sid) { return sid ? sid : (1ull << 63) | static_cast<uint64_t>(slot); }

// The player's kills on this map: the match plugin's stats while they record and list the player,
// else the player_death count since the map started.
int KillsOf(int slot, uint64_t sid) {
  const auto own = g_ownKills.find(KillKey(slot, sid));
  bool live = false, listed = false;
  int statsKills = 0;
  if (sid != 0) {
    if (const ru_match_v1* m = Match()) {
      ru_match_map_info info{};
      std::vector<PlayerTotals> all;
      if (MapInfo(m, &info, &all) && info.live) {
        live = true;
        for (const auto& p : all) {
          if (p.steamid64 != sid) continue;
          listed = true;
          statsKills = p.kills;
        }
      }
    }
  }
  return StatTrakKills(live, listed, statsKills, own == g_ownKills.end() ? 0 : own->second);
}

uint64_t g_nextItemId = 0x4D1DA5000000ull;  // made-up item IDs for weapons that have none

// Writes the counter on one weapon: "kill eater" (the count in the float's bits) and "kill eater
// score type" 0 (kills) in both attribute lists of its CEconItemView, as skins.so writes a
// loadout's StatTrak, plus CEconEntity::m_nFallbackStatTrak. An item without an ID (a stock weapon
// skins.so never painted) gets a made-up one, as skins.so gives every weapon it paints: clients
// read an item's networked attributes only when it has one. Then marks the entity changed so a
// weapon clients already have is sent again with the new count.
bool WriteStatTrak(void* w, uint64_t owner, int kills) {
  if (!RU_API_HAS(g_api, econ_attr_set_by_name)) return false;
  auto F = [](const char* c, const char* f) { return g_api->schema_offset(g_api->self, c, f); };
  const int mgr = F("CEconEntity", "m_AttributeManager");
  const int item = F("CAttributeContainer", "m_Item");
  const int dyn = F("CEconItemView", "m_NetworkedDynamicAttributes");
  const int lst = F("CEconItemView", "m_AttributeList");
  if (mgr < 0 || item < 0 || (dyn < 0 && lst < 0)) return false;
  unsigned char* view = static_cast<unsigned char*>(w) + mgr + item;
  const int idOff = F("CEconItemView", "m_iItemID");
  const int idLow = F("CEconItemView", "m_iItemIDLow");
  const int idHigh = F("CEconItemView", "m_iItemIDHigh");
  const int account = F("CEconItemView", "m_iAccountID");
  if (idOff >= 0 && idLow >= 0 && idHigh >= 0 && Rd<uint64_t>(view, idOff) == 0) {
    const uint64_t id = ++g_nextItemId;
    const uint32_t lo = static_cast<uint32_t>(id & 0xFFFFFFFFu), hi = static_cast<uint32_t>(id >> 32);
    std::memcpy(view + idOff, &id, sizeof(id));
    std::memcpy(view + idLow, &lo, sizeof(lo));
    std::memcpy(view + idHigh, &hi, sizeof(hi));
    if (account >= 0 && owner != 0) {
      const uint32_t acc = static_cast<uint32_t>(owner & 0xFFFFFFFFu);
      std::memcpy(view + account, &acc, sizeof(acc));
    }
  }
  bool ok = false;
  for (int off : {dyn, lst}) {
    if (off < 0) continue;
    ok = g_api->econ_attr_set_by_name(g_api->self, view + off, "kill eater", KillEaterBits(kills)) == 1 || ok;
    g_api->econ_attr_set_by_name(g_api->self, view + off, "kill eater score type", 0.0);
  }
  const int fb = F("CEconEntity", "m_nFallbackStatTrak");
  if (fb >= 0) {
    const int32_t v = kills < 0 ? 0 : kills;
    std::memcpy(static_cast<unsigned char*>(w) + fb, &v, sizeof(v));
  }
  g_api->entity_mark_changed(g_api->self, w);
  return ok;
}

// Puts the Midas player's map kills on the Midas weapons they hold (the ones Midas gilded; guns and
// knives). Only writes when the count changed.
void ApplyStatTrak(int slot) {
  if (!g_stattrakOn || !g_active || !g_off.Ok()) return;
  void* ctrl = g_api->entity_by_index(g_api->self, slot + 1);
  if (!ctrl) return;
  const uint64_t sid = Rd<uint64_t>(ctrl, g_off.ctrl_steamId);
  if (!IsMidasSlot(sid)) return;
  if (g_stattrak.size() > 256) {  // weapons removed since (dead players' drops, round ends)
    for (auto it = g_stattrak.begin(); it != g_stattrak.end();) {
      it = g_api->entity_from_handle(g_api->self, it->first) ? std::next(it) : g_stattrak.erase(it);
    }
  }
  int kills = -1;  // looked up once, when a weapon needs it
  ForHeldWeapons(slot, [&](uint32_t h, void* w) {
    if (!g_tinted.count(h) && !g_painted.count(h) && !g_modelled.count(h)) return;  // not gilded (yet)
    const char* cn = g_api->entity_classname(g_api->self, w);
    if (!cn || !StatTrakable(cn)) return;
    if (kills < 0) kills = KillsOf(slot, sid);
    const auto it = g_stattrak.find(h);
    if (it != g_stattrak.end() && it->second == kills) return;
    if (WriteStatTrak(w, sid, kills)) {
      g_stattrak[h] = kills;
      if (g_api->debug_enabled(g_api->self)) ru_logf(g_api, RU_LOG_DEBUG, "stattrak %d on %s of slot %d", kills, cn, slot);
    }
  });
}

// player_death: the attacker's own count; their counter is refreshed two ticks later (after the
// match plugin has counted the kill too).
void OnPlayerDeath(void*, const char*, const ru_game_event* ev) {
  if (!g_off.Ok()) return;
  const int attacker = g_api->ev_get_player_slot(g_api->self, ev, "attacker");
  const int victim = g_api->ev_get_player_slot(g_api->self, ev, "userid");
  if (attacker < 0 || attacker >= 64) return;
  void* actrl = g_api->entity_by_index(g_api->self, attacker + 1);
  void* vctrl = victim >= 0 && victim < 64 ? g_api->entity_by_index(g_api->self, victim + 1) : nullptr;
  if (!actrl) return;
  const int at = g_off.teamNum >= 0 ? Rd<uint8_t>(actrl, g_off.teamNum) : 0;
  const int vt = g_off.teamNum >= 0 && vctrl ? Rd<uint8_t>(vctrl, g_off.teamNum) : 0;
  if (!CountsAsKill(attacker, victim, at, vt)) return;
  ++g_ownKills[KillKey(attacker, Rd<uint64_t>(actrl, g_off.ctrl_steamId))];
  if (g_stattrakOn) g_stattrakDue[attacker] = 2;
}

// Gilds the weapons a Midas player holds now: the paint kit through skins.so where it can,
// else the tint.
void TintSlot(int slot) {
  void* ctrl = g_api->entity_by_index(g_api->self, slot + 1);
  if (!ctrl || !IsMidasSlot(Rd<uint64_t>(ctrl, g_off.ctrl_steamId))) return;
  const ru_skins_v1* skins = g_finish == Finish::kAuto ? Skins() : nullptr;
  // debug_midas_bots: bots (no SteamID64, no loadout) only get the tint / model.
  const bool paint = skins && skins->active() == 1 && Rd<uint64_t>(ctrl, g_off.ctrl_steamId) != 0;
  // Painted weapons show the paint kit, no tint on top.
  auto paintTint = [&](uint32_t h, void* w) {
    if (g_tinted.erase(h)) SetColor(w, kWhite);
  };
  ForHeldWeapons(slot, [&](uint32_t h, void* w) {
    // model_<classname>=<vmdl>: a Midas model (readyup_midas addon: white metal, tinted by `color`).
    if (const char* mcn = g_api->entity_classname(g_api->self, w)) {
      const std::string model = ModelFor(w, mcn);
      if (model.empty() && !g_modelByDef.empty() && g_noModel.insert(h).second && g_api->debug_enabled(g_api->self)) {
        ru_logf(g_api, RU_LOG_DEBUG, "no model for %s (item %d) of slot %d", mcn, ItemDefIndex(w), slot);
      }
      if (!model.empty() && RU_API_HAS(g_api, entity_set_model)) {
        if (!g_modelled.count(h) && g_api->entity_set_model(g_api->self, w, model.c_str()) == 1) {
          g_modelled.insert(h);
          UseMaterialGroup(w, ConfigValue("model_group"));
          if (!ParseBool(ConfigValue("keep_charm"), false)) RemoveCharm(w);
          // The readyup_midas models ship only the new (hd) mesh: always show it, also under a legacy skin
          // (paint_kit=skin), which would otherwise pick the legacy mesh the model doesn't have.
          UseNormalMesh(w);  // also marks the entity changed
          ru_logf(g_api, RU_LOG_INFO, "model %s on %s of slot %d", model.c_str(), mcn, slot);
        } else if (!g_modelled.count(h) && g_modelFailed.insert(h).second) {
          ru_logf(g_api, RU_LOG_WARN, "model %s on %s (item %d) of slot %d: SetModel refused", model.c_str(), mcn,
                  ItemDefIndex(w), slot);
        }
        if (g_modelled.count(h)) {
          if (SetColor(w, g_color)) g_tinted.insert(h);
          return;
        }
      }
    }
    if (g_painted.count(h)) {
      paintTint(h, w);
      return;
    }
    const char* cn = g_api->entity_classname(g_api->self, w);
    const uint64_t sid = Rd<uint64_t>(ctrl, g_off.ctrl_steamId);
    if (paint && cn && Paintable(cn) && g_overrideSent.count(sid)) {
      // skins.so already painted it gold when it was created (set_player_paint). Painting it again
      // here would claim it before skins.so sees it (no knife model, no gold on clients); only
      // remember it so it is handed back if this player stops being Midas.
      g_painted.insert(h);
      paintTint(h, w);
      return;
    }
    if (paint && cn && Paintable(cn) && skins->paint_weapon(h, sid, g_paintKit, g_paintWear, g_paintSeed) == 1) {
      g_painted.insert(h);
      paintTint(h, w);
      if (g_api->debug_enabled(g_api->self)) ru_logf(g_api, RU_LOG_DEBUG, "painted %s of slot %d", cn, slot);
      return;
    }
    if (SetColor(w, g_color)) {
      g_tinted.insert(h);
      if (g_api->debug_enabled(g_api->self)) ru_logf(g_api, RU_LOG_DEBUG, "tinted %s of slot %d", cn ? cn : "?", slot);
    }
  });
  ApplyStatTrak(slot);
}

// ---- gold equipment in flight / planted --------------------------------------------------------
// A grenade a Midas player throws (hegrenade_projectile, ...) and the bomb they plant (planted_c4)
// get the gold model of their item: models.txt / model_def_<n> / model_<classname> by the item the
// entity stands for (EquipmentItemFor). No model for it: nothing changes. Only looked for over a few
// ticks after a Midas player's grenade_thrown / bomb_planted, not every entity every tick.
int g_scanIn = 0;                  // ticks left in the scan window (0 = none)
int g_bombSlot = -1;               // a Midas player planted in this window: their slot
int g_scanHigh = 0;                // highest entity index seen by a scan (0 = scan them all)
std::set<uint32_t> g_equipSeen;    // projectile / planted_c4 handles already handled
bool g_lastThrowInc[64] = {};      // the slot's last grenade_thrown was an incendiary

void GildEquipment(void* e, const char* cn, const EquipmentItem& item, int slot) {
  const bool debug = g_api->debug_enabled(g_api->self) != 0;
  const std::string model = ModelForDef(item.defindex, item.classname);
  if (model.empty() || !RU_API_HAS(g_api, entity_set_model)) {
    if (debug) ru_logf(g_api, RU_LOG_DEBUG, "no model for %s (item %d) of slot %d", cn, item.defindex, slot);
    return;
  }
  if (g_api->entity_set_model(g_api->self, e, model.c_str()) != 1) {
    ru_logf(g_api, RU_LOG_WARN, "model %s on %s (item %d) of slot %d: SetModel refused", model.c_str(), cn,
            item.defindex, slot);
    return;
  }
  UseMaterialGroup(e, ConfigValue("model_group"));
  if (g_off.clrRender >= 0) SetColor(e, g_color);
  g_api->entity_mark_changed(g_api->self, e);
  if (debug) ru_logf(g_api, RU_LOG_DEBUG, "model %s on %s of slot %d", model.c_str(), cn, slot);
}

bool EndsWith(const char* s, const char* suffix) {
  const size_t n = std::strlen(s), m = std::strlen(suffix);
  return n >= m && std::strcmp(s + n - m, suffix) == 0;
}

void ScanEquipment() {
  // Midas players' pawns (CHandle -> slot): m_hThrower of their projectiles.
  std::map<uint32_t, int> pawns;
  for (int slot = 0; slot < 64; ++slot) {
    void* ctrl = g_api->entity_by_index(g_api->self, slot + 1);
    if (ctrl && IsMidasSlot(Rd<uint64_t>(ctrl, g_off.ctrl_steamId))) pawns[Rd<uint32_t>(ctrl, g_off.ctrl_playerPawn)] = slot;
  }
  if (pawns.empty() && g_bombSlot < 0) return;
  const int thrower = g_api->schema_offset(g_api->self, "CBaseGrenade", "m_hThrower");
  const int inc = g_api->schema_offset(g_api->self, "CMolotovProjectile", "m_bIsIncGrenade");
  if (g_equipSeen.size() > 256) {
    for (auto it = g_equipSeen.begin(); it != g_equipSeen.end();) {
      it = g_api->entity_from_handle(g_api->self, *it) ? std::next(it) : g_equipSeen.erase(it);
    }
  }
  // The first scan of a map looks at every index; later ones up to the highest seen + 2048.
  const int last = g_scanHigh > 0 ? std::min(0x7FFE, g_scanHigh + 2048) : 0x7FFE;
  for (int i = 65; i <= last; ++i) {
    void* e = g_api->entity_by_index(g_api->self, i);
    if (!e) continue;
    if (i > g_scanHigh) g_scanHigh = i;
    const char* cn = g_api->entity_classname(g_api->self, e);
    if (!cn) continue;
    const bool bomb = std::strcmp(cn, "planted_c4") == 0;
    if (!bomb && !EndsWith(cn, "_projectile")) continue;
    int slot = -1;
    if (bomb) {
      slot = g_bombSlot;
    } else if (thrower >= 0) {
      const auto it = pawns.find(Rd<uint32_t>(e, thrower));
      if (it != pawns.end()) slot = it->second;
    }
    if (slot < 0) continue;  // not a Midas player's (m_hThrower may be set a tick late: looked at again)
    const uint32_t h = g_api->entity_handle_of(g_api->self, e);
    if (h == 0xFFFFFFFFu || !g_equipSeen.insert(h).second) continue;
    const bool incendiary = inc >= 0 ? Rd<uint8_t>(e, inc) != 0 : g_lastThrowInc[slot];
    const EquipmentItem item = EquipmentItemFor(cn, incendiary);
    if (item.defindex > 0) GildEquipment(e, cn, item, slot);
    else if (g_api->debug_enabled(g_api->self)) ru_logf(g_api, RU_LOG_DEBUG, "%s of slot %d: no item for it", cn, slot);
  }
}

// grenade_thrown / bomb_planted: a Midas player's grenade / bomb shows up over the next ticks.
void OnEquipmentEvent(void*, const char* name, const ru_game_event* ev) {
  if (!g_active || !g_off.Ok()) return;
  const int slot = g_api->ev_get_player_slot(g_api->self, ev, "userid");
  if (slot < 0 || slot >= 64) return;
  void* ctrl = g_api->entity_by_index(g_api->self, slot + 1);
  if (!ctrl || !IsMidasSlot(Rd<uint64_t>(ctrl, g_off.ctrl_steamId))) return;
  if (std::strcmp(name, "bomb_planted") == 0) {
    g_bombSlot = slot;
  } else {
    const char* w = g_api->ev_get_string(g_api->self, ev, "weapon", "");
    g_lastThrowInc[slot] = w && std::strstr(w, "incgrenade") != nullptr;
  }
  g_scanIn = 8;
}

// ---- .ru midas (admins) ---------------------------------------------------------------------------

void Reply(const ru_command_ctx* ctx, const std::string& msg) {
  if (ctx->is_console || ctx->slot < 0) ru_logf(g_api, RU_LOG_INFO, "%s", msg.c_str());
  else g_api->chat_to_slot(g_api->self, ctx->slot, ("Midas: " + msg).c_str());
}

bool SaveGiven() {
  if (g_givenPath.empty()) return false;
  const std::string tmp = g_givenPath + ".tmp";
  {
    std::ofstream f(tmp, std::ios::trunc);
    if (!f) return false;
    f << FormatGivenFile(g_given);
    if (!f) return false;
  }
  return std::rename(tmp.c_str(), g_givenPath.c_str()) == 0;
}

void LoadGiven() {
  g_given.clear();
  if (g_givenPath.empty()) return;
  std::ifstream f(g_givenPath);
  if (!f) return;
  std::stringstream ss;
  ss << f.rdbuf();
  g_given = ParseGivenFile(ss.str());
  if (!g_given.empty()) ru_logf(g_api, RU_LOG_INFO, "given.txt: Midas given to %zu player(s)", g_given.size());
}

// Why `sid` is (or would be, while Midas is off) Midas.
unsigned WhyAnyway(uint64_t sid) { return MidasReasons(true, g_midas, g_given, g_best, sid); }

std::string DescribeWho(uint64_t sid) {
  std::string why = DescribeReasons(WhyAnyway(sid));
  if ((WhyAnyway(sid) & kWhyBest) && !g_bestLine.empty()) {
    const size_t open = g_bestLine.rfind(" (");
    if (open != std::string::npos) why += ": " + g_bestLine.substr(open + 2, g_bestLine.size() - open - 3);
  }
  return PlayerName(sid) + " (" + why + ")";
}

std::string StateLine() {
  if (!g_enabled) return "Midas is off (enabled=0 in [midas])";
  if (!g_active) return "Midas is inert (valve ruleset)";
  return "Midas is on";
}

struct Online {
  std::string name;
  uint64_t sid;
};

int CollectOnline(void* user, const ru_player* p) {
  if (p->connected && !p->is_bot && p->steamid64 != 0) static_cast<std::vector<Online>*>(user)->push_back({p->name, p->steamid64});
  return 1;
}

// <player>: a SteamID64, or a connected player's name (ResolvePlayerName). 0 = none (replied).
uint64_t ResolveTarget(const ru_command_ctx* ctx, const std::string& query) {
  int bad = 0;
  const auto ids = ParseSteamIds(query, &bad);
  if (ids.size() == 1 && bad == 0) return *ids.begin();
  std::vector<Online> online;
  if (RU_API_HAS(g_api, for_each_player)) g_api->for_each_player(g_api->self, &CollectOnline, &online);
  std::vector<std::string> names;
  for (const auto& o : online) names.push_back(o.name);
  const PlayerMatch m = ResolvePlayerName(query, names);
  if (m.index >= 0) return online[static_cast<size_t>(m.index)].sid;
  if (m.ambiguous.empty()) {
    Reply(ctx, "no connected player matches \"" + query + "\"");
    return 0;
  }
  std::string list;
  for (int i : m.ambiguous) list += (list.empty() ? "" : ", ") + online[static_cast<size_t>(i)].name;
  Reply(ctx, "\"" + query + "\" matches several players: " + list + ". Nothing changed; type more of the name.");
  return 0;
}

// A given / taken Midas: skins.so paints (or stops painting) their new weapons, the held ones follow.
void AfterGivenChanged(uint64_t sid, bool added) {
  SyncPaintOverrides(false);
  UpdateCards();
  if (!added) {
    StopMidas(sid);
    return;
  }
  const int slot = g_api->slot_for_steamid(g_api->self, sid);
  if (slot < 0 || slot >= 64 || !g_active) return;
  g_pending[slot] = 16;
  // Held weapons get the paint kit only when they are created: swap them for new ones.
  const ru_skins_v1* s = g_finish == Finish::kAuto ? Skins() : nullptr;
  if (s && RU_API_HAS(s, refresh_weapons) && s->refresh_weapons) s->refresh_weapons(slot);
}

void OnRuMidas(void*, const ru_command_ctx* ctx) {
  if (!ctx->is_console && !(RU_API_HAS(g_api, is_admin) && g_api->is_admin(g_api->self, ctx->steamid64) == 1)) {
    Reply(ctx, "not authorized");
    return;
  }
  std::string sub = ctx->argc >= 3 && ctx->argv[2] ? ctx->argv[2] : "";
  for (char& c : sub) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  std::string target;
  for (int i = 3; i < ctx->argc; ++i) {
    if (!ctx->argv[i]) continue;
    if (!target.empty()) target += ' ';
    target += ctx->argv[i];
  }
  if (sub == "help") {
    for (const char* l : {".ru midas: who is Midas and why", ".ru midas give <player>: give Midas (again: takes it back)",
                          ".ru midas take <player>: take a given Midas back",
                          "<player>: part of a connected player's name, or a SteamID64"}) {
      Reply(ctx, l);
    }
    return;
  }
  if (sub.empty() || sub == "status" || sub == "list") {
    const std::set<uint64_t> who = EffectiveMidas(true, g_midas, g_given, g_best);
    Reply(ctx, StateLine() + ". Best player rule: " + (g_bestOn ? "on" : "off") + ". Midas players: " +
                   (who.empty() ? "nobody" : std::to_string(who.size())));
    int shown = 0;
    for (uint64_t sid : who) {
      if (g_api->slot_for_steamid(g_api->self, sid) < 0) continue;  // online first
      Reply(ctx, "  " + DescribeWho(sid));
      ++shown;
    }
    const int offline = static_cast<int>(who.size()) - shown;
    if (offline > 0) Reply(ctx, "  + " + std::to_string(offline) + " not connected");
    if (g_debugBots) Reply(ctx, "  + every bot (debug_midas_bots)");
    return;
  }
  if (sub != "give" && sub != "take") {
    Reply(ctx, "unknown command. .ru midas | .ru midas give <player> | .ru midas take <player>");
    return;
  }
  if (target.empty()) {
    Reply(ctx, "usage: .ru midas " + sub + " <player>");
    return;
  }
  const uint64_t sid = ResolveTarget(ctx, target);
  if (sid == 0) return;
  const std::string name = PlayerName(sid);
  const std::string off = g_active ? "" : " (" + StateLine() + ")";
  bool added = false;
  if (sub == "give") {
    added = ToggleGiven(&g_given, sid);
  } else if (g_given.erase(sid) == 0) {
    const unsigned why = WhyAnyway(sid);
    if (why) {
      Reply(ctx, name + " is Midas through " + DescribeReasons(why) + ", not given by an admin: take can't remove that" +
                     ((why & kWhyConfig) ? " (edit midas_steamids in [midas])" : "") +
                     ((why & kWhyBest) ? " (best player: best_player=0, or someone plays better)" : ""));
    } else {
      Reply(ctx, name + " is not Midas");
    }
    return;
  }
  const bool saved = SaveGiven();
  AfterGivenChanged(sid, added);
  ru_logf(g_api, RU_LOG_INFO, ".ru midas %s: %s (%llu) %s by %s", sub.c_str(), name.c_str(),
          static_cast<unsigned long long>(sid), added ? "given Midas" : "no longer given Midas", ctx->name ? ctx->name : "?");
  if (added) {
    Reply(ctx, name + " is Midas now (given)" + off);
  } else {
    const unsigned still = WhyAnyway(sid);
    Reply(ctx, (sub == "give" ? name + " already had Midas (given): took it back" : "took Midas from " + name) +
                   (still ? "; still Midas through " + DescribeReasons(still) : "") + off);
  }
  if (!saved) Reply(ctx, "could not save " + g_givenPath + " (the change lasts until the plugin reloads)");
}

void OnTick(void*, const ru_tick_info* t) {
  g_prevNow = g_now;
  g_now = t->now;
  RefreshConfig(t->now);
  ResolveOffsets();
  if (!g_cards.empty()) ProcessCards();
  if (g_pickIn > 0 && --g_pickIn == 0 && g_active && g_bestOn) PickBestPlayer();
  if (g_scanIn > 0) {
    // The projectile / planted_c4 may show up a tick after the event, m_hThrower a tick after that.
    if (g_active && g_off.Ok() && (g_scanIn == 8 || g_scanIn == 7 || g_scanIn == 5 || g_scanIn == 1)) ScanEquipment();
    if (--g_scanIn == 0) g_bombSlot = -1;
  }
  if (!g_active || !g_off.Ok() || (g_midas.empty() && g_given.empty() && g_best == 0 && !g_debugBots)) return;
  for (int s = 0; s < 64; ++s) {
    if (g_stattrakDue[s] > 0 && --g_stattrakDue[s] == 0) ApplyStatTrak(s);
    if (g_pending[s] <= 0) continue;
    // Right after the event and a few ticks later (the weapon entity can show up a tick late).
    if (g_pending[s] == 16 || g_pending[s] == 12 || g_pending[s] == 4 || g_pending[s] == 1) TintSlot(s);
    --g_pending[s];
  }
}

// item_pickup / item_equip / player_spawn: check that player's weapons over the next ticks.
void OnItemEvent(void*, const char* name, const ru_game_event* ev) {
  const int slot = g_api->ev_get_player_slot(g_api->self, ev, "userid");
  if (slot < 0 || slot >= 64) return;
  g_pending[slot] = 16;
  if (!g_cards.empty() && std::strcmp(name, "player_spawn") == 0) {
    // A card waiting for this player's spawn.
    if (void* ctrl = g_off.Ok() ? g_api->entity_by_index(g_api->self, slot + 1) : nullptr) {
      const auto it = g_cards.find(Rd<uint64_t>(ctrl, g_off.ctrl_steamId));
      if (it != g_cards.end()) StartCard(it->first, it->second);
    }
  }
}

// round_start: pick the best player a few ticks from now.
void OnRoundStart(void*, const char*, const ru_game_event*) {
  g_pickIn = 8;
  g_lastRoundStart = g_now;
  for (auto& kv : g_cards) StartCard(kv.first, kv.second);  // freeze time: waiting cards show now
}

void OnMap(void*, const ru_event*) {
  // New map: new entities; old handles mean nothing. New stats: no best player yet.
  g_tinted.clear();
  g_painted.clear();
  g_stattrak.clear();
  g_ownKills.clear();  // StatTrak counts this map's kills
  for (int& d : g_stattrakDue) d = 0;
  g_best = 0;
  g_bestLine.clear();
  g_lastPickHalf = 0;
  g_pickIn = 0;
  g_scanIn = 0;
  g_bombSlot = -1;
  g_scanHigh = 0;
  g_equipSeen.clear();
  g_off.resolved = false;
}

void RunSelftest(ru_selftest_add_fn add, void* ctx) {
  char line[160];
  if (!g_enabled) {
    add(ctx, "INFO", "midas", "off (enabled=0)");
  } else if (!g_active) {
    add(ctx, "INFO", "midas", "inert (valve ruleset)");
  } else {
    std::snprintf(line, sizeof(line), "active: %zu player(s) + %zu given, %zu weapon(s) tinted, %zu painted (%s)",
                  g_midas.size(), g_given.size(), g_tinted.size(), g_painted.size(),
                  g_finish == Finish::kTint ? "finish tint" : Skins() ? "paint kit via skins.so" : "no skins.so: tint");
    add(ctx, "INFO", "midas", line);
    if (g_bestOn) {
      std::snprintf(line, sizeof(line), "best player (%s, per %s): %s", g_bestStat == BestStat::kAdr ? "ADR" : "kills",
                    g_bestWhen == BestWhen::kHalf ? "half" : "round", g_best ? g_bestLine.c_str() : "nobody yet");
      add(ctx, "INFO", "midas best", line);
    }
    std::snprintf(line, sizeof(line), "stattrak %s: %zu weapon(s) counting%s", g_stattrakOn ? "on" : "off",
                  g_stattrak.size(), g_debugBots ? " (debug_midas_bots)" : "");
    add(ctx, "INFO", "midas stattrak", line);
  }
  if (g_off.resolved) {
    std::snprintf(line, sizeof(line), "CBaseModelEntity::m_clrRender offset %d", g_off.clrRender);
    add(ctx, g_off.clrRender >= 0 ? "OK" : "WARN", "midas schema", line);
  }
}
const ru_selftest_iface_v1 g_selftestIface = {sizeof(ru_selftest_iface_v1), &RunSelftest};

}  // namespace
}  // namespace midas

using namespace midas;

extern "C" {

READYUP_PLUGIN_EXPORT const ru_plugin_info* readyup_plugin_info(void) {
  static const ru_plugin_info info = {
      sizeof(ru_plugin_info),
      (1u << 16) | 2u,  // needs API 1.2 (register_ru_subcommand; entities, schema, raw events, config)
      "midas",
      MIDAS_VERSION,
      "Ready Up",
      "fun: Midas players' weapons turn gold (midas_steamids, or the best player); off by default",
  };
  return &info;
}

READYUP_PLUGIN_EXPORT int readyup_plugin_load(const ru_api* api, uint32_t core_api_version) {
  if (RU_API_VERSION_MAJOR(core_api_version) != 1 || !RU_API_HAS(api, get_interface)) return 1;
  g_api = api;
  g_text = {};
  if (const std::string err = g_text.Load(kReadyUpLocales, kReadyUpLocaleCount); !err.empty())
    ru_logf(api, RU_LOG_WARN, "locales: %s", err.c_str());
  g_off = Offsets{};
  g_enabled = g_active = false;
  g_midas.clear();
  g_tinted.clear();
  g_painted.clear();
  g_overrideSent.clear();
  g_stattrakOn = true;
  g_debugBots = false;
  g_stattrak.clear();
  g_ownKills.clear();
  for (int& d : g_stattrakDue) d = 0;
  g_modelByDef.clear();
  g_modelsPath = api->data_dir(api->self) ? std::string(api->data_dir(api->self)) + "/models.txt" : std::string();
  g_modelled.clear();
  g_configRead = g_refreshHeld = false;
  g_color = kGold;
  g_finish = Finish::kAuto;
  g_paintKit = kGoldPaintKit;
  g_paintWear = 0.0f;
  g_paintSeed = 0;
  g_bestOn = false;
  g_best = 0;
  g_bestLine.clear();
  g_lastPickHalf = 0;
  g_pickIn = 0;
  g_lastConfig = -1e9;
  for (int& p : g_pending) p = 0;
  g_scanIn = 0;
  g_bombSlot = -1;
  g_scanHigh = 0;
  g_equipSeen.clear();
  g_cardsOn = true;
  g_cardTexts = CardTexts{};
  g_cardsPrimed = false;
  g_prevMidas.clear();
  g_prevBest = 0;
  g_bestStatKey.clear();
  g_bestWhyKey.clear();
  g_bestValue.clear();
  g_now = g_prevNow = 0;
  g_lastRoundStart = -1e9;
  g_cards.clear();
  api->on_tick(api->self, OnTick, nullptr);
  api->subscribe(api->self, RU_EVENT_MAP_START, OnMap, nullptr);
  for (const char* e : {"item_pickup", "item_equip", "player_spawn"}) {
    if (!api->subscribe_game_event(api->self, e, OnItemEvent, nullptr)) ru_logf(api, RU_LOG_WARN, "could not subscribe to %s", e);
  }
  if (!api->subscribe_game_event(api->self, "player_death", OnPlayerDeath, nullptr)) {
    ru_logf(api, RU_LOG_WARN, "could not subscribe to player_death (StatTrak counts only the match plugin's stats)");
  }
  for (const char* e : {"grenade_thrown", "bomb_planted"}) {
    if (!api->subscribe_game_event(api->self, e, OnEquipmentEvent, nullptr)) {
      ru_logf(api, RU_LOG_WARN, "could not subscribe to %s (no gold grenades / bomb)", e);
    }
  }
  g_givenPath = api->data_dir(api->self) ? std::string(api->data_dir(api->self)) + "/given.txt" : std::string();
  LoadGiven();
  if (!RU_API_HAS(api, register_ru_subcommand) || !api->register_ru_subcommand(api->self, "midas", &OnRuMidas, nullptr)) {
    ru_logf(api, RU_LOG_WARN, "could not register `ru midas` (no admin commands)");
  }
  if (!api->subscribe_game_event(api->self, "round_start", OnRoundStart, nullptr)) {
    ru_logf(api, RU_LOG_WARN, "could not subscribe to round_start (no best player)");
  }
  if (RU_API_HAS(api, provide_interface)) {
    api->provide_interface(api->self, RU_SELFTEST_IFACE_PREFIX "midas", RU_SELFTEST_IFACE_VERSION,
                           const_cast<ru_selftest_iface_v1*>(&g_selftestIface));
  }
  ru_logf(api, RU_LOG_INFO, "loaded " MIDAS_VERSION " (enable with ru config set midas.enabled 1 and midas.midas_steamids)");
  return 0;
}

READYUP_PLUGIN_EXPORT void readyup_plugin_unload(void) {
  if (!g_cards.empty() && RU_API_HAS(g_api, center_html_release) && g_api->center_html_release) {
    g_api->center_html_release(g_api->self, -1);
  }
  // Hot reload / unload: weapons go back to their normal colour; the next image tints again.
  SyncPaintOverrides(true);
  RestoreAll("unload");
  ru_logf(g_api, RU_LOG_INFO, "unloaded");
  g_api = nullptr;
}

}  // extern "C"
