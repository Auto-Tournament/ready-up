#include "skins.h"

#include "apply_internal.h"
#include "knife_swap.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

// Spawn cosmetics: agent model + gloves. Called from GameFrameTick (game thread) on the frame a
// pawn becomes alive, and once more on the next frame.

namespace skins {
namespace {

std::unordered_set<uint64_t> g_warned;
// The gloves we last put on each player's pawn (knife_swap.h PaintStamp): the same gloves on the
// same item are not written again, so the client rebuilds the glove model once per spawn, not on
// every cosmetics pass.
std::unordered_map<uint64_t, PaintStamp> g_gloveStamps;
// The gloves we put on each player this life (defindex + skin). A round reset hands every living
// pawn CS2's own gloves again and we put ours back in the same tick, so the client never sees the
// change. Gloves taken off mid-life were left to that reset: the client saw ours swapped for the
// stock ones in the reset snapshot and crashed (CopyExistingEntity: missing client entity 189,
// 2026-12-03, CT gloves unequipped mid-round). So gloves taken off stay on until the player dies.
struct WornGloves {
  int def = 0;
  WeaponSkinEntry skin;
};
std::unordered_map<uint64_t, WornGloves> g_wornGloves;
// The player's own gloves (their Steam inventory item), as CS2 put them on the pawn before we wrote
// ours: what taking ours off gives back (Sivert, 2026-12-03: stock hands, "not even my owned
// gloves"). The client draws an inventory item from its id and account; only those fields are kept.
struct OwnGloves {
  uint16_t def = 0;
  uint64_t id = 0;
  uint32_t account = 0;
  // Their attribute counts before our paint went on (-1 = unknown): taking ours off trims back to
  // these, or the client drew their gloves with our paint kit, black (2026-12-03).
  int netAttrs = -1;
  int attrs = -1;
};
std::unordered_map<uint64_t, OwnGloves> g_ownGloves;

void WarnOnce(uint64_t steamid64, const char* what) {
  if (!DebugOn() || steamid64 == 0) return;
  if (!g_warned.insert(steamid64 ^ std::hash<std::string>{}(what)).second) return;
  Log(RU_LOG_DEBUG, "%llu: %s", static_cast<unsigned long long>(steamid64), what);
}

struct PawnOffsets {
  bool resolved = false;
  int econGloves = -1;         // CCSPlayerPawn::m_EconGloves (CEconItemView, embedded)
  int econGlovesChanged = -1;  // CCSPlayerPawn::m_nEconGlovesChanged (uint8)
};

PawnOffsets& POff() {
  static PawnOffsets o;
  if (!o.resolved) {
    o.resolved = true;
    o.econGloves = SchemaOffset("CCSPlayerPawn", "m_EconGloves");
    o.econGlovesChanged = SchemaOffset("CCSPlayerPawn", "m_nEconGlovesChanged");
  }
  return o;
}

// A loadout holds either a full model path ("agents/models/ctm_fbi/ctm_fbi_variantb.vmdl") or the short
// WeaponPaints-style form ("ctm_fbi/ctm_fbi_variantb"). CS2 1.41 ships agent models under
// agents/models/ (the old characters/models/ entries are small stubs).
std::string NormalizeAgentModel(const std::string& raw) {
  if (raw.empty()) return raw;
  std::string m = raw;
  if (m.find('/') == std::string::npos) return {};  // not a path
  if (m.rfind("agents/", 0) != 0 && m.rfind("characters/", 0) != 0) m = "agents/models/" + m;
  if (m.size() < 5 || m.compare(m.size() - 5, 5, ".vmdl") != 0) m += ".vmdl";
  return m;
}

// The pawn's model path (CModelState::m_ModelName, a CUtlSymbolLarge: a char pointer), "" unknown.
std::string PawnModelName(void* pawn) {
  static int body = -2, skel = -1, state = -1, name = -1;
  if (body == -2) {
    body = SchemaOffset("CBaseEntity", "m_CBodyComponent");
    skel = SchemaOffset("CBodyComponentSkeletonInstance", "m_skeletonInstance");
    state = SchemaOffset("CSkeletonInstance", "m_modelState");
    name = SchemaOffset("CModelState", "m_ModelName");
  }
  if (!pawn || body < 0 || skel < 0 || state < 0 || name < 0) return {};
  void* bc = nullptr;
  std::memcpy(&bc, static_cast<unsigned char*>(pawn) + body, sizeof(bc));
  if (!bc) return {};
  const char* s = nullptr;
  std::memcpy(&s, static_cast<unsigned char*>(bc) + skel + state + name, sizeof(s));
  if (!s) return {};
  std::string out;
  for (size_t i = 0; i < 260 && s[i]; ++i) {
    if (s[i] < 0x20 || s[i] > 0x7e) return {};  // not a path
    out.push_back(s[i]);
  }
  return out;
}

// The built-in hands under a glove skin. CS2's agent models have no "default_gloves" any more: the
// bodygroup "first_or_third_person" switches them (0 thirdperson_default, 1
// thirdperson_hide_default_gloves, 2 firstperson_default, 3 firstperson_hide_default_gloves). The
// game sets 1 when it equips an inventory glove; without it the econ glove never shows (#395; the
// WeaponPaints fix, their issue #551). As they do: 0 when the gloves go on, 1 a moment later, so
// the change is sent.
constexpr const char* kHandsGroup = "first_or_third_person";
constexpr auto kHandsHideAfter = std::chrono::milliseconds(180);
std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> g_handsResetAt;

int HideDefaultGloves(void* pawn, uint64_t steamid64, bool gloveJustWritten) {
  const auto now = std::chrono::steady_clock::now();
  int bg;
  if (gloveJustWritten) {
    bg = SetBodygroupByName(pawn, kHandsGroup, 0);
    if (bg == RU_BODYGROUP_OK) g_handsResetAt[steamid64] = now;
  } else {
    const auto it = g_handsResetAt.find(steamid64);
    if (it != g_handsResetAt.end() && now - it->second < kHandsHideAfter) return RU_BODYGROUP_OK;  // a later pass
    bg = SetBodygroupByName(pawn, kHandsGroup, 1);
  }
  if (bg == RU_BODYGROUP_NO_GROUP) {
    const std::string cur = PawnModelName(pawn);
    WarnOnce(steamid64, ("no first_or_third_person bodygroup on " + (cur.empty() ? std::string("an unknown model") : cur)).c_str());
  }
  return bg;
}

// The WeaponPaints way to make the client rebuild the hands: set another model and the pawn's own
// one again, in the same frame. Without it a player with no gloves of their own in CS2 kept the
// stock gloves over the glove skin (#395); with gloves of their own the client rebuilt them anyway.
void BounceModel(void* pawn, uint64_t steamid64) {
  const std::string cur = PawnModelName(pawn);
  if (cur.empty() || cur.find("tm_jumpsuit") != std::string::npos) return;
  if (SetModel(pawn, "characters/models/tm_jumpsuit/tm_jumpsuit_varianta.vmdl") && SetModel(pawn, cur.c_str()))
    WarnOnce(steamid64, ("model bounced for the gloves: " + cur).c_str());
}

}  // namespace

bool ApplySpawnCosmetics(void* pawn, uint64_t steamid64, int team, bool late) {
  if (!pawn || steamid64 == 0 || (team != 2 && team != 3)) return true;
  if (!IsLoaded(steamid64)) return false;
  bool changed = false;

  // 1) Agent model (only when the player picked one; otherwise leave the game's choice alone).
  if (const auto agents = FindAgents(steamid64)) {
    const std::string model = NormalizeAgentModel(team == 3 ? agents->agent_ct : agents->agent_t);
    if (!model.empty()) {
      if (SetModel(pawn, model.c_str())) changed = true;
      else WarnOnce(steamid64, "SetModel unavailable; agent not applied");
    }
  }

  // 2) Gloves: fill the pawn's glove econ item, then hide the model's default gloves. Gloves taken
  // off this life stay on (g_wornGloves): they come off with a new life.
  std::optional<int> gloveDef = FindGloveDefindex(steamid64, team);
  std::optional<WeaponSkinEntry> keptSkin;
  if (!gloveDef) {
    if (const auto w = g_wornGloves.find(steamid64); w != g_wornGloves.end()) {
      gloveDef = w->second.def;
      keptSkin = w->second.skin;
    }
  }
  if (gloveDef) {
    auto& po = POff();
    if (po.econGloves < 0 || !detail::EconOffsetsReady()) {
      WarnOnce(steamid64, "glove schema fields missing; gloves not applied");
    } else {
      void* item = static_cast<unsigned char*>(pawn) + po.econGloves;
      WeaponSkinEntry skin;
      if (keptSkin) skin = *keptSkin;
      else if (const auto s = FindWeaponSkin(steamid64, team, *gloveDef)) skin = *s;
      if (skin.paint_id > 0) g_wornGloves[steamid64] = WornGloves{*gloveDef, skin};
      if (skin.paint_id <= 0) {
        WarnOnce(steamid64, "glove row has no paint in readyup_weapon_skins; gloves need a paint kit");
      } else if (StampMatches(g_gloveStamps[steamid64], detail::ItemIdOf(item), *gloveDef, skin.paint_id, skin.seed,
                              skin.wear)) {
        // Already on: only the default-gloves bodygroup (the model may have loaded since).
        (void)HideDefaultGloves(pawn, steamid64, false);
      } else {
        // What CS2 put on (the player's own gloves, or none), unless it is ours from an earlier write.
        {
          const uint64_t curId = detail::ItemIdOf(item);
          const auto st = g_gloveStamps.find(steamid64);
          if (st == g_gloveStamps.end() || st->second.itemId != curId) {
            bool init = false;
            if (detail::ItemInitializedOffset() >= 0)
              std::memcpy(&init, static_cast<unsigned char*>(item) + detail::ItemInitializedOffset(), sizeof(init));
            uint16_t curDef = 0;
            std::memcpy(&curDef, static_cast<unsigned char*>(item) + detail::ItemDefIndexOffset(), sizeof(curDef));
            uint32_t acct = 0;
            if (detail::ItemAccountIdOffset() >= 0)
              std::memcpy(&acct, static_cast<unsigned char*>(item) + detail::ItemAccountIdOffset(), sizeof(acct));
            if (init && curId != 0 && curDef != 0)
              g_ownGloves[steamid64] = OwnGloves{curDef, curId, acct, detail::AttributeCount(item, true),
                                                 detail::AttributeCount(item, false)};
            else g_ownGloves.erase(steamid64);
          }
        }
        BounceModel(pawn, steamid64);
        const uint16_t def = static_cast<uint16_t>(*gloveDef);
        std::memcpy(static_cast<unsigned char*>(item) + detail::ItemDefIndexOffset(), &def, sizeof(def));
        const uint64_t id = detail::WritePaint(nullptr, item, steamid64, skin);
        // No owner account on gloves: inventory gloves carry the owner's account id, so with one the
        // client looks the item up in the player's own inventory and, for a player with no gloves of
        // their own, draws none (#395). WeaponPaints never sets it on gloves either.
        if (detail::ItemAccountIdOffset() >= 0) {
          const uint32_t none = 0;
          std::memcpy(static_cast<unsigned char*>(item) + detail::ItemAccountIdOffset(), &none, sizeof(none));
        }
        g_gloveStamps[steamid64] = PaintStamp{id, *gloveDef, skin.paint_id, skin.seed, skin.wear};
        if (detail::ItemInitializedOffset() >= 0) {
          const bool init = true;
          std::memcpy(static_cast<unsigned char*>(item) + detail::ItemInitializedOffset(), &init, sizeof(init));
        }
        if (po.econGlovesChanged >= 0) {
          // Networked counter; bumping it tells clients to rebuild the glove model.
          auto* counter = static_cast<unsigned char*>(pawn) + po.econGlovesChanged;
          *counter = static_cast<unsigned char>(*counter + 1);
        }
        // Hides the agent model's built-in gloves. Retried on every cosmetics pass: on the spawn
        // frame the (new) agent model is often not loaded yet (GetModel == null).
        const auto bg = HideDefaultGloves(pawn, steamid64, true);
        if (bg == RU_BODYGROUP_OK) {
          WarnOnce(steamid64, "first_or_third_person 0 set (1 follows)");
        } else {
          const std::string why = std::string("SetBodygroup(first_or_third_person) not applied yet: ") +
                                  BodygroupResultName(bg);
          WarnOnce(steamid64, why.c_str());
        }
        changed = true;
      }
    }
  }

  // Pawns persist across rounds, so their glove/model fields were networked long ago. Force a
  // full re-send (cheap: once per spawn, only for players with cosmetics).
  if (changed) {
    if (!MarkEntityFullyChanged(pawn)) WarnOnce(steamid64, "NetworkStateChanged unavailable");
  }
  (void)late;
  return true;
}

void ForgetWornGloves(uint64_t steamid64) {
  if (!g_wornGloves.empty()) g_wornGloves.erase(steamid64);
  if (!g_ownGloves.empty()) g_ownGloves.erase(steamid64);
}

void ForgetAllWornGloves() {
  g_wornGloves.clear();
  g_ownGloves.clear();
}

bool TakeOffWornGloves(void* pawn, uint64_t steamid64, int team) {
  if (!pawn || g_wornGloves.empty()) return false;
  const auto w = g_wornGloves.find(steamid64);
  if (w == g_wornGloves.end() || !IsLoaded(steamid64) || FindGloveDefindex(steamid64, team)) return false;
  auto& po = POff();
  g_wornGloves.erase(w);
  g_gloveStamps.erase(steamid64);
  if (po.econGloves < 0 || !detail::EconOffsetsReady()) return false;
  void* item = static_cast<unsigned char*>(pawn) + po.econGloves;
  const auto own = g_ownGloves.find(steamid64);
  const bool hasOwn = own != g_ownGloves.end();
  // The player's own gloves back (their inventory item: the client draws it from id + account), or
  // CS2's stock hands: no glove item, the model's built-in gloves shown again.
  const uint16_t def = hasOwn ? own->second.def : 0;
  std::memcpy(static_cast<unsigned char*>(item) + detail::ItemDefIndexOffset(), &def, sizeof(def));
  detail::SetItemId(item, hasOwn ? own->second.id : 0);
  if (detail::ItemAccountIdOffset() >= 0) {
    const uint32_t acct = hasOwn ? own->second.account : 0;
    std::memcpy(static_cast<unsigned char*>(item) + detail::ItemAccountIdOffset(), &acct, sizeof(acct));
  }
  // Our paint off the item (texture prefab / seed / wear, added after theirs): their own gloves draw
  // from their inventory by id, ours would paint them with a kit made for another glove.
  bool trimmed = false;
  if (hasOwn) {
    trimmed = detail::TrimAttributes(item, true, std::max(0, own->second.netAttrs)) &&
              detail::TrimAttributes(item, false, std::max(0, own->second.attrs));
  }
  if (detail::ItemInitializedOffset() >= 0) {
    const bool init = hasOwn;
    std::memcpy(static_cast<unsigned char*>(item) + detail::ItemInitializedOffset(), &init, sizeof(init));
  }
  if (po.econGlovesChanged >= 0) {
    auto* counter = static_cast<unsigned char*>(pawn) + po.econGlovesChanged;
    *counter = static_cast<unsigned char>(*counter + 1);
  }
  // Own gloves hide the built-in ones (as CS2 does for an inventory glove); stock hands show them.
  if (!hasOwn) (void)SetBodygroupByName(pawn, kHandsGroup, 0);
  g_handsResetAt.erase(steamid64);
  (void)MarkEntityFullyChanged(pawn);
  if (DebugOn())
    Log(RU_LOG_DEBUG, "gloves taken off for %llu: %s", static_cast<unsigned long long>(steamid64),
        hasOwn ? (trimmed ? "own gloves back" : "own gloves back (paint not trimmed)") : "stock hands");
  return true;
}

}  // namespace skins
