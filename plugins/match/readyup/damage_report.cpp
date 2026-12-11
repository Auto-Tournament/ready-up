// End-of-round damage report (see damage_report.h).
#include <algorithm>
#include "readyup/damage_report.h"

#include "readyup/config.h"
#include "readyup/damage_ledger.h"
#include "readyup/engine.h"
#include "readyup/esports.h"
#include "readyup/host.h"
#include "readyup/hud_iface.h"
#include "readyup/hud_screens.h"
#include "readyup/logging.h"
#include "readyup/match_events.h"
#include "readyup/match_state.h"
#include "readyup/modes.h"
#include "readyup/players.h"
#include "readyup/round_economy.h"
#include "readyup/text.h"
#include "readyup/i18n_api.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace readyup {
namespace {

// Game thread only (engine events and ticks).
DamageLedger g_ledger;
bool g_enemyDamage = false;

struct Outgoing {
  int slot = -1;
  bool human = false;
  std::string name;
  std::string lang;  // the player's, when the report was built
  std::vector<std::string> lines;
  bool card = false;  // the table card on the Auto Tournament HUD instead of chat lines
  int total = 0;
  int took = 0;  // all the damage the player took this round
  int flashed = 0;     // enemies the player blinded this round (each flash on each enemy counts)
  double blind = 0;    // their blind seconds, summed
  struct Row {
    std::string name, given, taken, hp;  // given..hp in `lang` (LocalizeRows)
    int dmg = 0, took = 0, health = 0, hitsGiven = 0, hitsTaken = 0;
    bool quiet = false;  // no hits either way: listed for their health, dimmed
    bool killed = false, headshot = false;  // you got the kill: an orange edge on the row (addon 21)
  };
  std::vector<Row> rows;
};

// The round's damage as the table card (at_kit.xml #at_card, body b-dmg): one row per opponent,
// given / taken ("60 in 2") and their health left. Every opponent, also the ones with no fight
// (dimmed, `quiet`): what the last one had left is worth knowing (Sivert, 2026-12-04; from
// 2026-11-03 only the fights were listed). The look the .dev menu showed as the
// second variant (2026-10-27: the line card was "ugly").
constexpr int kCardRows = 5;
constexpr const char* kKitLayout = "panorama/layout/custom_game/at_kit.xml";
// The card stays up for the freeze time and goes when the round goes live (round_freeze_end, Sivert
// 2026-11-26: "same show time as the freeze time"); this only catches a freeze end that never comes.
constexpr double kCardSeconds = 120.0;

// The card's words in o.lang, from the numbers: again when the player's language changes.
void LocalizeRows(Outgoing& o) {
  auto inHits = [&](int dmg, int hits) {
    return hits == 0 ? std::string("0") : text::ForLang(o.lang, "dmg.in", {{"dmg", std::to_string(dmg)}, {"count", std::to_string(hits)}});
  };
  for (auto& r : o.rows) {
    r.given = inHits(r.dmg, r.hitsGiven);
    r.taken = inHits(r.took, r.hitsTaken);
    r.hp = r.health > 0 ? std::to_string(r.health) : text::ForLang(o.lang, "dmg.dead");
  }
}

void FillCard(Outgoing& o, const DamageParticipant& self, const std::vector<DamageParticipant>& players,
              const DamageLedger& ledger) {
  for (const auto& p : players) {
    // Damage on teammates counts in "Dealt X damage" too (Sivert, 2026-11-24); rows stay enemies only.
    if (p.key != self.key && p.team == self.team && (p.team == 2 || p.team == 3)) o.total += ledger.Dealt(self.key, p.key).dmg;
    if (p.key == self.key || (p.team != 2 && p.team != 3) || p.team == self.team) continue;
    const auto to = ledger.Dealt(self.key, p.key);
    const auto from = ledger.Dealt(p.key, self.key);
    o.total += to.dmg;
    Outgoing::Row r;
    r.quiet = to.hits == 0 && from.hits == 0;
    r.name = p.name;
    r.dmg = to.dmg;
    r.took = from.dmg;
    r.hitsGiven = to.hits;
    r.hitsTaken = from.hits;
    r.health = ledger.Health(p.key);
    r.killed = ledger.KilledBy(p.key) == self.key;
    r.headshot = r.killed && ledger.Headshot(p.key);
    o.rows.push_back(std::move(r));
  }
  // Who you hit most first, then who hit you most, then the rest by health left (alive first).
  std::stable_sort(o.rows.begin(), o.rows.end(), [](const Outgoing::Row& x, const Outgoing::Row& y) {
    if (x.dmg != y.dmg) return x.dmg > y.dmg;
    if (x.took != y.took) return x.took > y.took;
    return x.health > y.health;
  });
  // Your own damage to yourself (own grenades, fire, falling) as a row under your name, last
  // (Sivert, 2026-11-24); the header says what you took in all.
  o.took = ledger.Taken(self.key);
  const auto own = ledger.Self(self.key);
  const int keep = kCardRows - (own.hits > 0 ? 1 : 0);
  if (static_cast<int>(o.rows.size()) > keep) o.rows.resize(keep);
  if (own.hits > 0) {
    Outgoing::Row r;
    r.name = self.name;
    r.dmg = own.dmg;
    r.hitsGiven = own.hits;
    r.health = ledger.Health(self.key);
    o.rows.push_back(std::move(r));
  }
  LocalizeRows(o);
  o.card = true;  // a round without a fight still gets its card ("0 damage"), not chat lines
}

const ru_hud_v1* KitHud() {
  const ru_api* a = host::Api();
  if (!a) return nullptr;
  const auto* h = static_cast<const ru_hud_v1*>(a->get_interface(a->self, RU_HUD_IFACE_NAME, 1));
  if (!h || !h->available || !h->available() || !h->open || !h->set_text || !h->set_class) return nullptr;
  return h;
}

// "$1,400" with a sign: + for money in, the real minus sign (U+2212) for money out, none for 0.
std::string Dollars(int v, bool sign) {
  std::string digits = std::to_string(v < 0 ? -v : v);
  for (int i = static_cast<int>(digits.size()) - 3; i > 0; i -= 3) digits.insert(static_cast<size_t>(i), ",");
  if (!sign || v == 0) return "$" + digits;
  return (v > 0 ? "+$" : "\xE2\x88\x92$") + digits;
}

double NowSeconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::unordered_map<int, double> g_cardUntil;  // slot -> when its card goes away
struct Shown {
  Outgoing o;
  int round = 0;
};
std::unordered_map<int, Shown> g_shownCards;  // slot -> the card up now, redrawn on a .lang change

bool ShowCard(const Outgoing& o, int round, double until = 0) {
  const ru_hud_v1* h = KitHud();
  if (!h) return false;
  const int k = h->open(kKitLayout);
  if (k <= 0) return false;
  const int s = o.slot;
  auto txt = [&](const std::string& id, const std::string& v) { h->set_text(k, s, id.c_str(), "text", v.c_str()); };
  auto cls = [&](const std::string& id, const char* c, bool on) { h->set_class(k, s, id.c_str(), c, on ? 1 : 0); };
  txt("at_kind_a", text::ForLang(o.lang, "dmg.card_round", {{"round", std::to_string(round)}}));
  txt("at_text_a", text::ForLang(o.lang, "dmg.card_totals", {{"total", std::to_string(o.total)}, {"took", std::to_string(o.took)}}));
  // Column headers in the player's language (at_kit.xml from the next addon publish on; the
  // published addon has them as fixed English text and ignores these).
  txt("at_dh_name", text::ForLang(o.lang, "dmg.col_player"));  // addon version 2 on
  txt("at_dh_given", text::ForLang(o.lang, "dmg.col_given"));
  txt("at_dh_taken", text::ForLang(o.lang, "dmg.col_taken"));
  txt("at_dh_hp", text::ForLang(o.lang, "dmg.col_hp"));
  // The stat strip (addon version 8 on): DEALT / TOOK / FLASHED over the table. `dstrip` swaps it in
  // for the header's totals line; an older addon ignores it and keeps that line.
  txt("at_ds0_k", text::ForLang(o.lang, "dmg.stat_dealt"));
  txt("at_ds0_v", std::to_string(o.total));
  txt("at_ds0_s", "");
  txt("at_ds1_k", text::ForLang(o.lang, "dmg.stat_took"));
  txt("at_ds1_v", std::to_string(o.took));
  txt("at_ds1_s", "");
  txt("at_ds2_k", text::ForLang(o.lang, "dmg.stat_flashed"));
  txt("at_ds2_v", std::to_string(o.flashed));
  char secs[16];
  std::snprintf(secs, sizeof(secs), "%.1f", o.blind);
  txt("at_ds2_s", o.flashed > 0 ? "· " + text::ForLang(o.lang, "dmg.stat_seconds", {{"seconds", secs}}) : std::string());
  cls("at_ds0", "zero", o.total == 0);
  cls("at_ds1", "zero", o.took == 0);
  cls("at_ds2", "zero", o.flashed == 0);
  cls("at_card", "dstrip", true);
  for (const char* id : {"at_kind_a", "at_text_a"}) {
    cls(id, "cur", true);
    cls(id, "old", false);
  }
  for (const char* id : {"at_kind_b", "at_text_b"}) {
    cls(id, "cur", false);
    cls(id, "old", true);
  }
  for (const char* c : {"c-live", "c-warn", "c-info", "c-ban", "c-muted", "c-acc"}) cls("at_card", c, false);
  for (const char* b : {"b-rules", "b-line", "b-bar"}) cls("at_card", b, false);
  cls("at_card", "b-dmg", true);
  cls("at_card", "chat", false);
  cls("at_card", "nudge", false);
  for (int i = 0; i < kCardRows; ++i) {
    const std::string r = "at_d" + std::to_string(i);
    const bool used = i < static_cast<int>(o.rows.size());
    // Fewer than five opponents: the spare rows collapse. The published at_kit.css has no hide
    // class for rows, so they borrow the sentence part's (.at-part.hide); .at-drow.gone is the
    // proper one from the next addon publish on.
    cls(r, "gone", !used);
    cls(r, "at-part", !used);
    cls(r, "hide", !used);
    if (!used) continue;
    const auto& row = o.rows[i];
    txt(r + "_name", row.name);
    txt(r + "_given", row.given);
    txt(r + "_taken", row.taken);
    txt(r + "_hp", row.hp);
    cls(r, "hit", row.dmg > 0);
    cls(r, "big", row.dmg >= 100);
    cls(r, "took", row.took > 0);
    cls(r, "dead", row.health == 0);
    cls(r, "quiet", row.quiet);  // no fight with them: dimmed (addon 18 on)
    // You got the kill: the row gets an orange edge (addon 21 on; `hs` for a headshot, unused by
    // the CSS so far). HP still says DEAD (Sivert, 2026-12-11).
    cls(r, "kill", row.killed);
    cls(r, "hs", row.headshot);
  }
  // Last round's money under the table (addon 21, canvas option B): earned, spent, the net. Not
  // shown when unknown (joined mid-round, first round) or when nothing moved (at the money cap).
  RoundMoney m;
  const bool money = RoundEconomyLastRound(s, &m) && (m.earned > 0 || m.spent > 0);
  cls("at_dmoney", "gone", !money);
  if (money) {
    txt("at_dm_k", text::ForLang(o.lang, "dmg.last_round"));
    txt("at_dm_e", Dollars(m.earned, true));
    txt("at_dm_s", Dollars(-m.spent, true));
    txt("at_dm_n", Dollars(m.net(), true));
    cls("at_dmoney", "up", m.net() > 0);
    cls("at_dmoney", "down", m.net() < 0);
  }
  cls("at_card", "on", true);
  g_cardUntil[s] = until > 0 ? until : NowSeconds() + kCardSeconds;
  g_shownCards[s] = Shown{o, round};
  return true;
}

// A player who changed language while their card is up gets it again in the new one.
void RelocalizeCards() {
  const ru_api* a = host::Api();
  for (auto& [slot, sh] : g_shownCards) {
    const std::string lang = i18n::LanguageOf(a, slot);
    if (lang == sh.o.lang) continue;
    const auto until = g_cardUntil.find(slot);
    if (until == g_cardUntil.end()) continue;
    Outgoing o = sh.o;
    o.lang = lang;
    LocalizeRows(o);
    (void)ShowCard(o, sh.round, until->second);
  }
}

void HideCards(bool all) {
  if (g_cardUntil.empty()) return;
  const ru_hud_v1* h = KitHud();
  const int k = h ? h->open(kKitLayout) : 0;
  const double now = NowSeconds();
  for (auto it = g_cardUntil.begin(); it != g_cardUntil.end();) {
    if (all || now >= it->second) {
      if (k > 0) h->set_class(k, it->first, "at_card", "on", 0);
      g_shownCards.erase(it->first);
      it = g_cardUntil.erase(it);
    } else {
      ++it;
    }
  }
}

std::vector<Outgoing> g_out;
bool g_outReady = false;  // the next round started: send g_out
int g_outRound = 0;
// The round ended (live, reports on): build its report at the next round start, so damage after the
// round end (players still fighting, saving, a late nade) counts too (Sivert, 2026-11-25).
bool g_buildPending = false;
int g_pendingRound = 0;
// Enemies each player flashed this round (player_blind), for the card's FLASHED stat (Sivert,
// 2026-11-25: pros check it between rounds). Keyed like the ledger; reset at round_start.
struct Flashes {
  int count = 0;
  double seconds = 0;
};
std::unordered_map<int, Flashes> g_flashes;
// Who was on a team when the round started: someone who joined mid-round gets no report
// for it (it would be all zeros: a scrim player taking a bot's place saw one on joining).
std::unordered_set<int> g_roundStartSlots;
// Everyone on a team at the round start: a player who leaves mid-round still shows in the
// others' reports with the damage done to and by them (2026-10-15, a live test).
std::vector<DamageParticipant> g_roundStartPlayers;
bool g_haveRoundStart = false;

int TeamOf(int slot) {
  if (slot < 0) return 0;
  const auto t = GetCsTeamNumForSlot(slot);
  return t ? *t : 0;
}

struct Collect {
  std::vector<DamageParticipant> players;
  std::vector<bool> human;
  std::vector<uint64_t> steamid;
};

int CollectPlayer(void* user, const ru_player* p) {
  auto* c = static_cast<Collect*>(user);
  if (!p->connected) return 1;
  // Bots have no engine slot in the registry; their log `<N>` is the slot in CS2.
  const int key = p->slot >= 0 ? p->slot : p->userid;
  if (key < 0) return 1;
  int team = TeamOf(key);
  if (team != 2 && team != 3) team = p->team;
  if (team != 2 && team != 3) return 1;
  c->players.push_back(DamageParticipant{key, p->name, team});
  c->human.push_back(!p->is_bot && p->steamid64 != 0);
  c->steamid.push_back(p->is_bot ? 0 : p->steamid64);
  return 1;
}

void BuildReports() {
  const ru_api* a = host::Api();
  if (!a) return;
  Collect c;
  a->for_each_player(a->self, &CollectPlayer, &c);
  // Who left since the round started: no report for them (gone), but they are in everyone else's.
  std::unordered_set<int> here;
  for (const auto& p : c.players) here.insert(p.key);
  std::vector<DamageParticipant> all = c.players;
  for (const auto& p : g_roundStartPlayers) {
    if (!here.count(p.key)) all.push_back(p);
  }
  g_out.clear();
  for (size_t i = 0; i < c.players.size(); ++i) {
    Outgoing o;
    o.slot = c.players[i].key;
    o.human = c.human[i] && (!g_haveRoundStart || g_roundStartSlots.count(o.slot) > 0);
    o.name = c.players[i].name;
    o.lang = i18n::LanguageOf(host::Api(), o.slot);
    o.lines = FormatDamageReport(c.players[i], all, g_ledger, o.lang);
    // Not for players who turned the HUD off (`.hud`, or Chat only on the platform): hud.so draws
    // nothing for them, so they read the report in chat. Until v0.2.29 they got none at all.
    if (o.human && HudScreensOn() && !HudOffFor(c.steamid[i])) {
      FillCard(o, c.players[i], all, g_ledger);
      const auto f = g_flashes.find(o.slot);
      if (f != g_flashes.end()) {
        o.flashed = f->second.count;
        o.blind = f->second.seconds;
      }
    }
    if (!o.lines.empty()) g_out.push_back(std::move(o));
  }
}

void OnGameEvent(void*, const char* name, const ru_game_event* ev) {
  const ru_api* a = host::Api();
  if (!a || !name || !ev) return;
  if (std::strcmp(name, "round_freeze_end") == 0) {
    HideCards(true);  // the round is live: the card fades out
    return;
  }
  if (std::strcmp(name, "round_start") == 0) {
    // Last round's report is built and goes out now, in freeze time: at round end players may still
    // be running for an exit or saving (2026-10-27), and their damage until now counts. A new map
    // or a stopped match drops it.
    if (g_buildPending) {
      g_buildPending = false;
      if (GetMode() == ReadyUpMode::MatchLive) {
        BuildReports();
        g_outRound = g_pendingRound;
      }
    }
    if (!g_out.empty()) {
      if (GetMode() == ReadyUpMode::MatchLive) g_outReady = true;
      else g_out.clear();
    }
    g_ledger.Reset();
    g_flashes.clear();
    g_enemyDamage = false;
    Collect c;
    a->for_each_player(a->self, &CollectPlayer, &c);
    g_roundStartSlots.clear();
    for (const auto& p : c.players) g_roundStartSlots.insert(p.key);
    g_roundStartPlayers = c.players;
    g_haveRoundStart = true;
  } else if (std::strcmp(name, "player_hurt") == 0) {
    const int victim = a->ev_get_player_slot(a->self, ev, "userid");
    const int attacker = a->ev_get_player_slot(a->self, ev, "attacker");
    const int dmg = a->ev_get_int(a->self, ev, "dmg_health", 0);
    g_ledger.OnHurt(attacker, victim, dmg, a->ev_get_int(a->self, ev, "health", 0));
    if (attacker >= 0 && victim >= 0 && attacker != victim && dmg > 0) {
      const int ta = TeamOf(attacker), tv = TeamOf(victim);
      if ((ta == 2 || ta == 3) && (tv == 2 || tv == 3) && ta != tv) g_enemyDamage = true;
    }
  } else if (std::strcmp(name, "player_blind") == 0) {
    const int victim = a->ev_get_player_slot(a->self, ev, "userid");
    const int attacker = a->ev_get_player_slot(a->self, ev, "attacker");
    const double secs = a->ev_get_float(a->self, ev, "blind_duration", 0.0);
    if (attacker >= 0 && victim >= 0 && attacker != victim && secs > 0) {
      const int ta = TeamOf(attacker), tv = TeamOf(victim);
      if ((ta == 2 || ta == 3) && (tv == 2 || tv == 3) && ta != tv) {
        Flashes& f = g_flashes[attacker];
        ++f.count;
        f.seconds += secs;
      }
    }
  } else if (std::strcmp(name, "player_death") == 0) {
    g_ledger.OnDeath(a->ev_get_player_slot(a->self, ev, "userid"), a->ev_get_player_slot(a->self, ev, "attacker"),
                     a->ev_get_int(a->self, ev, "headshot", 0) != 0);
  } else if (std::strcmp(name, "round_end") == 0) {
    // Warmup rounds never end (mp_ignore_round_win_conditions 1): one that does means something
    // reset the warmup rules (a game mode cfg, another plugin). Said without debug=1, not every time.
    if (GetMode() == ReadyUpMode::MatchWarmup) {
      static int warmupRoundEnds = 0;
      ++warmupRoundEnds;
      if (warmupRoundEnds <= 3 || warmupRoundEnds % 50 == 0) {
        Print("warmup: a round ended during match warmup (%d so far, reason %d): the warmup rules were "
              "reset by something else (game mode cfg, another plugin)\n",
              warmupRoundEnds, a->ev_get_int(a->self, ev, "reason", -1));
      }
    }
    if (!Cfg().damage_report || GetMode() != ReadyUpMode::MatchLive) return;
    if (!PlayerExtrasAllowed(CurrentEffectiveRules())) return;  // valve ruleset: no report
    g_buildPending = true;
    g_pendingRound = MatchStateGet().round_number;
  }
}

}  // namespace

void DamageReportInstall(const ru_api* api) {
  for (const char* e : {"round_start", "round_freeze_end", "round_end", "player_hurt", "player_death", "player_blind"}) {
    if (!api->subscribe_game_event(api->self, e, &OnGameEvent, nullptr)) {
      Print("damage-report: could not subscribe to %s\n", e);
    }
  }
}

void DamageReportTick() {
  HideCards(false);
  RelocalizeCards();
  if (g_out.empty() || !g_outReady) return;  // built at round end, sent at the next round start
  g_outReady = false;
  int humans = 0, lines = 0;
  for (const auto& o : g_out) {
    lines += static_cast<int>(o.lines.size());
    if (o.human) {
      ++humans;
      if (!(o.card && ShowCard(o, g_outRound))) {  // the card instead of chat lines, through freeze time
        (void)SendToSlotChat(o.slot, text::ForLang(o.lang, "dmg.header").c_str());
        for (const auto& l : o.lines) (void)ClientPrintChat(o.slot, (" " + l).c_str());
      }
    }
    for (const auto& l : o.lines) Debug("damage-report: %s: %s\n", o.name.c_str(), l.c_str());
  }
  Print("damage-report: round %d: %zu players, %d lines, sent to %d humans\n", g_outRound, g_out.size(), lines, humans);
  g_out.clear();
}

bool DamageReportEnemyDamageThisRound() { return g_enemyDamage; }

}  // namespace readyup
