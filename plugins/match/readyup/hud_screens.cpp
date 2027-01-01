// The clickable Panorama HUD for the match flow (hud_screens.h).
#include "readyup/hud_screens.h"
#include "readyup/text.h"
#include "readyup/i18n_api.h"

#include "readyup/hud_iface.h"
#include "readyup/plugin_api.h"

#include "readyup/admin_check.h"
#include "readyup/config.h"
#include "readyup/end_screen.h"
#include "readyup/engine.h"
#include "readyup/esports.h"
#include "readyup/half_talk.h"
#include "readyup/help_book.h"
#include "readyup/host.h"
#include "readyup/logging.h"
#include "readyup/match_features.h"
#include "readyup/match_settings.h"
#include "readyup/match_state.h"
#include "readyup/match_stats.h"
#include "readyup/match_status.h"
#include "readyup/modes.h"
#include "readyup/pause_state.h"
#include "readyup/players.h"
#include "readyup/server_settings.h"
#include "readyup/votes.h"
#include "readyup/webhook.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace readyup {
namespace {

constexpr double kMenuSeconds = 30.0;
constexpr double kBookSeconds = 600.0;  // the help book is for reading

struct Menu {
  std::string which;  // menu | admin | maps | rounds | endwho | end:<winner> | book:<topic> (help_book.h)
  uint64_t steamid64 = 0;
  double until = 0;
  std::string book;  // a book page's spec, and until when it is good (BookSpec)
  double bookUntil = 0;
};
std::map<int, Menu> g_menus;              // slot -> open menu (game thread)
std::map<int, std::string> g_menuSent;    // slot -> what hud.so has of it ("" = none)
std::map<int, std::string> g_dismissed;   // slot -> vote the player said no to ("gg:<deadline>")
std::set<int> g_shown;                    // slots that got a screen last tick
struct Notice {
  std::string spec;
  double until = 0;
  HudSpecBuild build;  // set: the spec in the viewer's language
};
std::mutex g_noticeMu;
std::map<int, Notice> g_notices;          // slot -> card shown over the base screen
Notice g_noticeAll;                       // shown to everyone (or one side) over the base screen
int g_noticeAllTeam = 0;                  // 0 everyone, else the CS side it is for

std::atomic<HalfTalk::Say> g_talk{HalfTalk::Say::Nothing};  // the halftime voice note (HalfTalkTick)
bool g_talkOpens = false;  // CS2's cvar, asked for when halftime begins (game thread)

void OnTalkCvar(void* /*user*/, const char* /*name*/, const char* value) {
  const std::string v = value ? value : "";
  g_talkOpens = v == "true" || v == "1";
}

const ru_hud_v1* Hud() {
  const ru_api* a = host::Api();
  if (!a) return nullptr;
  const auto* h = static_cast<const ru_hud_v1*>(a->get_interface(a->self, RU_HUD_IFACE_NAME, 1));
  if (!h || h->struct_size < offsetof(ru_hud_v1, screen) + sizeof(h->screen) || !h->screen) return nullptr;
  return h;
}

const char* const kMenuOwner = "match";

std::string Line(const char* k, const std::string& v) { return std::string(k) + "=" + v + "\n"; }
std::string Btn(const std::string& label, const char* tone, const char* state, const std::string& cmd) {
  return "btn=" + HudSpecText(label) + "|" + tone + "|" + state + "|" + cmd + "\n";
}

std::string TeamName(WebhookTeam t, const std::string& lang) {
  const auto ctx = WebhookGetMatchContext();
  if (ctx) {
    const std::string& n = t == WebhookTeam::Team1 ? ctx->team1_name : ctx->team2_name;
    if (!n.empty()) return n;
  }
  return text::ForLang(lang, t == WebhookTeam::Team1 ? "card.team1" : "card.team2");
}

// "de_dust2" -> "Dust2", workshop paths keep their last part.
std::string MapLabel(std::string m) {
  const size_t slash = m.find_last_of('/');
  if (slash != std::string::npos) m = m.substr(slash + 1);
  for (const char* pre : {"de_", "cs_", "ar_"}) {
    if (m.rfind(pre, 0) == 0) {
      m = m.substr(3);
      break;
    }
  }
  if (!m.empty() && m[0] >= 'a' && m[0] <= 'z') m[0] = static_cast<char>(m[0] - 'a' + 'A');
  return m;
}

bool Warmup() {
  const ReadyUpMode m = GetMode();
  return m == ReadyUpMode::ScrimWarmup || m == ReadyUpMode::MatchWarmup;
}

// The skins plugin runs here (readyup.skins.v1): the menu offers its inventory (`.skins`).
bool SkinsHere() {
  const ru_api* a = host::Api();
  return a && RU_API_HAS(a, get_interface) && a->get_interface(a->self, "readyup.skins.v1", 1) != nullptr;
}

bool IsBook(const Menu& m) { return m.which.rfind("book:", 0) == 0; }

// What the help book says about this match and server (help_book.h).
HelpFacts FactsFor(uint64_t steamid64, const std::string& lang) {
  HelpFacts f;
  const auto ctx = WebhookGetMatchContext();
  const auto ms = MatchStateGet();
  const EffectiveRuleSet set = CurrentEffectiveRules();
  const MatchRules rules = EffectiveRules();
  const ReadyUpMode mode = GetMode();
  const bool scrim = !ctx || ctx->slug == "scrim";
  const auto pause = PauseStateGet();
  const int played = ms.team1_score + ms.team2_score;
  f.match = !scrim;
  f.admin = IsReadyUpAdmin(steamid64);
  if (ctx) {
    f.numMaps = std::max(1, ctx->num_maps);
    f.maxRounds = ctx->maxRounds;
    for (size_t i = 0; i < ctx->maplist.size() && i < 5; ++i) f.maps += (i ? " \xE2\x86\x92 " : "") + MapLabel(ctx->maplist[i]);
    f.mapOf = text::ForLang(lang, "menu.map_of", {{"number", std::to_string(ms.map_number)}, {"maps", std::to_string(f.numMaps)}});
    f.autoStart = ctx->auto_start_at_ms > 0;
    f.knifePickSeconds = ctx->knifeDecisionSeconds;
    f.overtime = ctx->overtime_enabled;
    f.overtimeRounds = ctx->overtimeSegments * 2;
    f.maxOvertimes = ctx->maxOvertimes;
    f.damageTiebreak = ctx->damageTiebreakEnabled;
    f.pauseOnLeave = !scrim && !ctx->bot_fill && !ctx->simulation;
    f.rulebook = ctx->rulebook;
  }
  if (f.maps.empty() && !ms.current_map.empty()) f.maps = MapLabel(ms.current_map);
  if (!scrim) f.teams = TeamName(WebhookTeam::Team1, lang) + " vs " + TeamName(WebhookTeam::Team2, lang);
  if (mode == ReadyUpMode::MatchLive) f.score = std::to_string(ms.team1_score) + " \xE2\x80\x93 " + std::to_string(ms.team2_score);
  f.knife = scrim ? settings::Bool("knife_enabled_default") : KnifeForCurrentMap(*ctx);
  f.esports = set.ruleset == Ruleset::Valve;
  const bool extras = PlayerExtrasAllowed(set);
  f.skins = SkinsHere() && !InventoryLocked(set);
  f.damageReport = Cfg().damage_report && extras;
  f.giveUp = rules.gg_enabled > 0 && extras;
  f.replay = rules.stop_command_available > 0;
  f.forceReady = rules.allow_force_ready > 0;
  f.leavePauseSeconds = rules.disconnect_pause_max_seconds;
  f.forfeitSeconds = scrim ? 0 : rules.forfeit_after_seconds;
  f.techCommand = match_settings::PauseCommandIsTactical() ? ".tech" : ".p";
  f.techPauses = rules.tech_pauses_per_team;
  f.techPauseSeconds = rules.tech_pause_max_seconds;
  f.techBudgetSeconds = std::max(0, rules.tech_pause_budget_seconds);
  f.bothTeamsUnpause = rules.both_teams_unpause > 0;
  f.timeouts = static_cast<int>(set.Int("tac_timeouts", -1));
  f.timeoutSeconds = static_cast<int>(set.Int("tac_timeout_seconds", -1));
  f.adminCallSeconds = Cfg().admin_call_cooldown_s;
  f.giveUpBehind = rules.gg_min_score_diff;
  f.giveUpPercent = rules.gg_threshold_pct;
  f.stopSeconds = rules.stop_vote_seconds;
  f.stopNoDamage = rules.stop_command_no_damage > 0;
  using Now = HelpFacts::Now;
  if (Warmup()) f.now = Now::Warmup;
  else if (mode == ReadyUpMode::MatchKnife) f.now = Now::Knife;
  else if (pause.paused && pause.type == "auto_5v5") f.now = Now::Left;
  else if (pause.paused && pause.type == "technical") f.now = Now::TechPause;
  else if (pause.paused && pause.type == "tactical") f.now = Now::Timeout;
  else if (mode == ReadyUpMode::MatchLive && EngineHalftime()) f.now = Now::Halftime;
  else if (mode == ReadyUpMode::MatchLive && f.overtime && played >= f.maxRounds) f.now = Now::Overtime;
  return f;
}

// The open page, made again once a second: the score and "Happening right now" change while it is open.
const std::string& BookSpec(Menu& m, const std::string& lang) {
  const double now = host::NowSeconds();
  if (m.book.empty() || now >= m.bookUntil) {
    m.book = HelpBookSpec(FactsFor(m.steamid64, lang), m.which.substr(5),
                          [&lang](const char* key, const text::Args& args) { return text::ForLang(lang, key, args); });
    m.bookUntil = now + 1.0;
  }
  return m.book;
}

std::string MenuSpec(const Menu& m, int csTeam, const std::string& lang) {
  auto T = [&lang](const char* key, const text::Args& args = {}) { return text::ForLang(lang, key, args); };
  const bool admin = IsReadyUpAdmin(m.steamid64);
  const bool playing = csTeam == 2 || csTeam == 3;
  const std::string adminBack = Line("close", T("menu.back") + "|#menu admin") + Line("mouse", "on");
  std::string s;
  if (m.which == "menu") {
    // Only what works now: no pause in the knife round, no vote the match has off.
    s = Line("id", "menu") + Line("title", T("menu.menu"));
    if (Warmup()) {
      if (playing) s += IsReady(m.steamid64) ? Btn(T("menu.unready"), "ghost", "", ".ur") : Btn(T("menu.ready"), "green", "", ".r");
    } else if (playing && GetMode() == ReadyUpMode::MatchLive) {
      const auto pause = PauseStateGet();
      s += pause.paused ? Btn(T("menu.unpause"), "warn", "", ".up") : Btn(T("menu.tech_pause"), "ghost", "", ".tech");
      if (!pause.paused) s += Btn(T("menu.timeout"), "ghost", "", ".tac");
      const MatchRules rules = EffectiveRules();
      if (PlayerExtrasAllowed(CurrentEffectiveRules()) && rules.gg_enabled > 0) s += Btn(T("menu.give_up"), "ghost", "", ".gg");
      if (rules.stop_command_available > 0) s += Btn(T("menu.replay_round"), "ghost", "", ".stop");
    }
    s += Btn(T("menu.call_admin"), "ghost", "", ".admin");
    if (SkinsHere()) s += Btn(T("menu.skins"), "ghost", "", ".skins");
    s += Btn(T("menu.help"), "ghost", "", ".help");
  } else if (m.which == "admin" && admin) {
    s = Line("id", "admin") + Line("kind", T("menu.admin")) + Line("title", T("menu.match_controls"));
    const ReadyUpMode mode = GetMode();
    if (mode == ReadyUpMode::MatchWarmup) {
      // `knife`: a map that plays one for sides plays it, as when everyone is ready.
      s += Btn(T("menu.start_match"), "green", "", ".ru match start knife") + Btn(T("menu.force_ready"), "ghost", "", ".forceready");
      s += Btn(T("menu.swap_teams"), "ghost", "", ".ru match swap");
    }
    if (mode == ReadyUpMode::MatchLive) {
      s += PauseStateGet().paused ? Btn(T("menu.unpause"), "warn", "", ".fup") : Btn(T("menu.pause"), "ghost", "", ".fp");
      s += Btn(T("menu.replay_a_round"), "ghost", "", "#menu rounds") + Btn(T("menu.restart_map"), "danger", "", "#menu restart");
    }
    s += Btn(T("menu.change_map"), "ghost", "", "#menu maps");
    if (WebhookGetMatchContext()) s += Btn(T("menu.end_match"), "danger", "", "#menu endwho");
    if (SkinsHere()) s += Btn(T("menu.skins"), "ghost", "", ".skins");
    s += Btn(T("menu.help"), "ghost", "", ".help");
  } else if (m.which == "restart" && admin) {
    s = Line("id", "restart") + Line("color", "ban") + Line("kind", T("menu.match_controls")) + Line("title", T("menu.restart_map")) +
        Line("sub", T("menu.restart_sub"));
    s += Btn(T("menu.restart_map"), "danger", "", ".restart") + Btn(T("menu.cancel"), "ghost", "", "#menu admin");
    return s + Line("bw", "m") + Line("mouse", "on");
  } else if (m.which == "maps" && admin) {
    s = Line("id", "maps") + Line("kind", T("menu.change_map_lc")) + Line("title", T("menu.pick_map"));
    for (const char* map : {"mirage", "inferno", "nuke", "ancient", "anubis", "dust2", "train", "overpass"}) {
      s += Btn(MapLabel(map), "ghost", "", std::string(".map de_") + map);
    }
    s += Line("cmd", T("menu.other_map") + "|.map " + T("menu.name_or_id"));
    return s + Line("cols", "4") + Line("bw", "s") + adminBack;
  } else if (m.which == "rounds" && admin) {
    const auto ms = MatchStateGet();
    const int cur = std::max(1, ms.team1_score + ms.team2_score + 1);
    s = Line("id", "rounds") + Line("kind", T("menu.replay_lc")) + Line("title", T("menu.which_round"));
    // Each round with the score it starts at: people remember "it was 7-6", not "round 14".
    std::vector<stats::RoundSummary> played;
    {
      std::lock_guard<std::recursive_mutex> lk(stats::Mutex());
      played = stats::Current().Snapshot().rounds;
    }
    auto scoreBefore = [&](int round) {
      int t1 = 0, t2 = 0;
      for (const auto& rs : played) {
        if (rs.round_number >= round) break;
        t1 = rs.team1_score;
        t2 = rs.team2_score;
      }
      return std::to_string(t1) + "-" + std::to_string(t2);
    };
    for (int r = cur; r > 0 && r > cur - 6; --r) {
      s += "btn=" + HudSpecText(T("menu.round_n", {{"round", std::to_string(r)}})) + "|ghost||.ru match restore " + std::to_string(r) + "|" + scoreBefore(r) + "\n";
    }
    return s + Line("cols", "3") + Line("bw", "m") + adminBack;
  } else if (m.which == "endwho" && admin) {
    s = Line("id", "endwho") + Line("color", "ban") + Line("kind", T("menu.end_match_lc")) + Line("title", T("menu.who_won"));
    s += Btn(TeamName(WebhookTeam::Team1, lang), "ghost", "", "#menu end:team1") + Btn(TeamName(WebhookTeam::Team2, lang), "ghost", "", "#menu end:team2");
    s += Btn(T("menu.no_winner"), "ghost", "", "#menu end:none");
    return s + Line("cols", "3") + Line("bw", "m") + adminBack;
  } else if (m.which.rfind("end:", 0) == 0 && admin) {
    const std::string w = m.which.substr(4);
    const std::string title = w == "none" ? T("menu.end_no_winner") : T("menu.team_wins_q", {{"team", TeamName(w == "team1" ? WebhookTeam::Team1 : WebhookTeam::Team2, lang)}});
    s = Line("id", "end") + Line("color", "ban") + Line("kind", T("menu.end_match_lc")) + Line("title", HudSpecText(title)) +
        Line("sub", T("menu.ends_now"));
    s += Btn(T("menu.end_match"), "danger", "", ".endmatch " + w) + Btn(T("menu.cancel"), "ghost", "", "#menu endwho");
    return s + Line("bw", "m") + Line("mouse", "on");
  } else {
    return {};
  }
  return s + Line("close", T("menu.close") + "|#close") + Line("mouse", "on");
}

// The vote that concerns this player, if any ("" = none).
std::string VoteSpec(int slot, uint64_t steamid64, int csTeam, const std::string& lang) {
  auto T = [&lang](const char* key, const text::Args& args = {}) { return text::ForLang(lang, key, args); };
  if (GetMode() != ReadyUpMode::MatchLive || (csTeam != 2 && csTeam != 3)) return {};
  const WebhookTeam team = VotesTeamForSide(csTeam);
  if (team == WebhookTeam::Unknown) return {};
  const VotesHudInfo v = VotesHud(team, steamid64);
  const auto dis = g_dismissed.find(slot);
  if (v.gg) {
    const std::string key = "gg";
    if (dis == g_dismissed.end() || dis->second != key || v.ggVoted) {
      std::string s = Line("id", "gg") + Line("color", "ban") + Line("kind", T("vote.gg_kind")) +
                      Line("title", T("vote.gg_title")) + Line("timer", std::to_string(v.ggSecondsLeft)) +
                      Line("counter", HudSpecText(T("vote.gg_counter", {{"votes", std::to_string(v.ggCount)}, {"need", std::to_string(v.ggNeed)}}))) + Line("bw", "s");
      if (v.ggVoted) s += Btn(T("vote.yes"), "danger", "picked", "") + Btn(T("vote.no"), "ghost", "off", "");
      else s += Btn(T("vote.yes"), "danger", "", ".gg") + Btn(T("vote.no"), "ghost", "", "#dismiss gg") + Line("mouse", "on") + Line("hold", "1");
      return s;
    }
  } else if (dis != g_dismissed.end() && dis->second == "gg") {
    g_dismissed.erase(dis);
  }
  if (v.stop) {
    if (v.stopTeam == team) {
      return Line("id", "stopwait") + Line("kind", T("vote.stop_kind")) + Line("title", HudSpecText(T("vote.waiting_for", {{"team", TeamName(team == WebhookTeam::Team1 ? WebhookTeam::Team2 : WebhookTeam::Team1, lang)}}))) +
             Line("timer", std::to_string(v.stopSecondsLeft));
    }
    const auto d = g_dismissed.find(slot);
    if (d == g_dismissed.end() || d->second != "stop") {
      return Line("id", "stop") + Line("kind", T("vote.stop_kind")) +
             Line("title", HudSpecText(T("vote.wants_replay", {{"team", TeamName(v.stopTeam, lang)}}))) +
             Line("timer", std::to_string(v.stopSecondsLeft)) + Line("bw", "m") + Btn(T("vote.accept"), "green", "", ".stop") +
             Btn(T("vote.decline"), "ghost", "", "#dismiss stop") + Line("mouse", "on") + Line("hold", "1");
    }
  } else {
    const auto d = g_dismissed.find(slot);
    if (d != g_dismissed.end() && d->second == "stop") g_dismissed.erase(d);
  }
  return {};
}

// hud.so owns `.menu` and asks each plugin whose menu fits (ru_hud_v1 register_menu). Ours fits
// whenever this plugin runs the server (not practice, not an external flow); between rounds it opens
// the admin menu for admins, the player menu for everyone else. While ours is open it closes it.
const ru_hud_v1* g_menuHud = nullptr;

void OnClick(void*, int slot, const char* command);

// Our menu is a menu to hud.so, not the base screen: the match's message (countdown, side pick,
// pause) stays up beside it, with .menu and with the skins alike. Sent when it changes.
void SendMenu(const ru_hud_v1* hud, int slot, const std::string& spec) {
  auto& sent = g_menuSent[slot];
  if (sent == spec || hud->struct_size < offsetof(ru_hud_v1, menu) + sizeof(hud->menu) || !hud->menu) return;
  if (hud->menu(slot, kMenuOwner, spec.c_str(), &OnClick, nullptr) || spec.empty()) sent = spec;
}

// An answer to a typed command (match_features.cpp ReplyCard, admin_call.cpp): nothing to press.
bool IsReplyCard(const std::string& spec) {
  return spec.rfind("id=notice\nwhere=card\n", 0) == 0 && spec.find("\nbtn=") == std::string::npos;
}

// That card beside the match's own screen. False: it has to take the screen's place.
bool SendNote(const ru_hud_v1* hud, int slot, const std::string& spec) {
  if (hud->struct_size < offsetof(ru_hud_v1, note) + sizeof(hud->note) || !hud->note) return spec.empty();
  return hud->note(slot, spec.c_str()) != 0;
}

int MenuActive(void*, int) {
  const ReadyUpMode m = GetMode();
  return m != ReadyUpMode::Practice && m != ReadyUpMode::External;
}

void MenuOpen(void*, int slot, uint64_t steamid64) {
  if (g_menus.erase(slot)) return;  // `.menu` typed again closes it, whatever page it is on
  if (HudScreensOpenMenu(slot, steamid64, IsReadyUpAdmin(steamid64) ? "admin" : "menu")) return;
  if (slot >= 0) text::ChatSlot(slot, "reply.menu_between_rounds");
}

void EnsureMenuProvider(const ru_hud_v1* hud) {
  if (hud == g_menuHud) return;
  if (hud->struct_size < offsetof(ru_hud_v1, register_menu) + sizeof(hud->register_menu) || !hud->register_menu) return;
  hud->register_menu(kMenuOwner, 0, &MenuActive, &MenuOpen, nullptr);
  g_menuHud = hud;
  g_menuSent.clear();
}

void OnClick(void*, int slot, const char* command) {
  const std::string c = command ? command : "";
  if (c.rfind("#menu ", 0) == 0) {
    auto it = g_menus.find(slot);
    if (it == g_menus.end()) return;
    it->second.which = c.substr(6);
    it->second.book.clear();
    it->second.until = host::NowSeconds() + (IsBook(it->second) ? kBookSeconds : kMenuSeconds);
    return;  // drawn on the next tick
  }
  if (c == "#close") {
    g_menus.erase(slot);
    if (const ru_hud_v1* hud = Hud()) SendMenu(hud, slot, "");
    return;
  }
  if (c.rfind("#dismiss ", 0) == 0) {
    g_dismissed[slot] = c.substr(9);
    return;
  }
  g_menus.erase(slot);  // a menu closes once something is picked
  const ru_api* a = host::Api();
  if (a && RU_API_HAS(a, run_chat_command)) {
    Debug("hud: slot %d clicked \"%s\"\n", slot, c.c_str());
    a->run_chat_command(a->self, slot, c.c_str());
  }
}

}  // namespace

HudSpecBuild NoticeSpec(std::string head, std::string kindKey, std::string titleKey, std::string subKey, i18n::Args args) {
  return [=](const std::string& lang) {
    std::string s = head + "kind=" + HudSpecText(text::ForLang(lang, kindKey, args)) + "\ntitle=" +
                    HudSpecText(text::ForLang(lang, titleKey, args)) + "\n";
    if (!subKey.empty()) s += "sub=" + HudSpecText(text::ForLang(lang, subKey, args)) + "\n";
    return s;
  };
}

std::string HudSpecText(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char ch : s) {
    if (ch == '\n' || ch == '\r') out += ' ';
    else if (ch != '|') out += ch;
  }
  return out;
}

bool HudScreensOn() {
  if (!Cfg().hud_screens) return false;
  const ru_hud_v1* h = Hud();
  return h && h->available();
}

bool HudOffFor(uint64_t steamid64) {
  const ru_hud_v1* h = Hud();
  if (!h || !steamid64 || h->struct_size < offsetof(ru_hud_v1, player_off) + sizeof(h->player_off) || !h->player_off)
    return false;
  return h->player_off(steamid64) != 0;
}

void ChatHudOff(const std::string& key, const i18n::Args& args) {
  if (!HudScreensOn()) return;  // then everyone gets the chat line already
  for (const auto& p : ListHumans()) {
    const int slot = p.slot >= 0 ? p.slot : p.userid;
    if (slot >= 0 && HudOffFor(p.steamid64)) text::ChatSlot(slot, key, args);
  }
}

bool HudMidRound() {
  // Not while the end-of-map scoreboard is up: the map is over, and its buttons need the cursor.
  return GetMode() == ReadyUpMode::MatchLive && !MatchFeaturesInFreeze() && !PauseStateGet().paused && !EndScreenActive();
}

void HalfTalkTick() {
  static HalfTalk talk;
  static bool was = false;
  const bool live = GetMode() == ReadyUpMode::MatchLive;
  const bool halftime = live && EngineHalftime();
  if (halftime && !was) {
    g_talkOpens = false;  // until CS2 answers, a moment later
    const ru_api* a = host::Api();
    if (a && RU_API_HAS(a, cvar_query) && a->cvar_query)
      a->cvar_query(a->self, "sv_auto_full_alltalk_during_warmup_half_end", &OnTalkCvar, nullptr);
  }
  was = halftime;
  const HalfTalk::Say say = talk.Tick(live, halftime, g_talkOpens, host::NowSeconds());
  if (g_talk.exchange(say) == say || say == HalfTalk::Say::Nothing) return;
  Debug("hud: halftime voice note: %s\n", say == HalfTalk::Say::Open ? "on" : "off");
  ChatUnlessHud(HudScreensOn(), say == HalfTalk::Say::Open ? "notice.talk_on_who" : "notice.talk_off_who", {});
}

double HalfTalkSeconds() { return g_talk.load() == HalfTalk::Say::Nothing ? 0.0 : kTalkClosedSeconds; }

void HudScreensRun(const std::function<std::string(const HumanIdentity&)>& baseFor) {
  const ru_hud_v1* hud = Hud();
  if (!hud) return;
  EnsureMenuProvider(hud);
  const double now = host::NowSeconds();
  const bool mid = HudMidRound();
  // The knife round or the first round starts: an open help book closes, as the inventory does.
  static ReadyUpMode lastMode = ReadyUpMode::Idle;
  const ReadyUpMode mode = GetMode();
  if (mode != lastMode && (mode == ReadyUpMode::MatchKnife || mode == ReadyUpMode::MatchLive))
    for (auto it = g_menus.begin(); it != g_menus.end();) it = IsBook(it->second) ? g_menus.erase(it) : std::next(it);
  lastMode = mode;
  std::set<int> present;
  for (const auto& h : ListHumans()) {
    // The log `<N>` is the slot in CS2: a player who just joined is drawn at once, not after the
    // first event that names their slot (the warmup card came seconds late, 2026-10-27).
    const int slot = h.slot >= 0 ? h.slot : h.userid;
    if (h.steamid64 == 0 || slot < 0 || slot > 63) continue;
    present.insert(slot);
    std::string spec, note;
    bool talkNote = false;
    auto m = g_menus.find(slot);
    // A menu stays open through a round start (Sivert, 2026-11-24: a pause or an admin is needed
    // mid-round too); W S and hold E need no cursor.
    if (m != g_menus.end() && (now > m->second.until || m->second.steamid64 != h.steamid64)) {
      g_menus.erase(m);
      m = g_menus.end();
    }
    const std::string lang = i18n::LanguageOf(host::Api(), slot);
    std::string menu;
    if (m != g_menus.end() && IsBook(m->second)) {
      menu = BookSpec(m->second, lang);
    } else if (m != g_menus.end()) {
      menu = MenuSpec(m->second, h.team, lang);
      // Menus are the list on the left (hud.so ui_left, v4 Hold E): W S choose, holding E picks.
      if (!menu.empty()) menu += Line("where", "left");
    }
    SendMenu(hud, slot, menu);
    spec = VoteSpec(slot, h.steamid64, h.team, lang);
    if (spec.empty()) {
      std::lock_guard<std::mutex> lk(g_noticeMu);
      auto n = g_notices.find(slot);
      if (n != g_notices.end() && now > n->second.until) {
        g_notices.erase(n);
      } else if (n != g_notices.end()) {
        spec = n->second.build ? n->second.build(lang) : n->second.spec;
        // An answer to what they typed is a card on the right: what the match shows stays (Ready up
        // went away for "Works once the match is live", 2027-01-01).
        if (IsReplyCard(spec)) note.swap(spec);
      }
      if (const auto say = g_talk.load(); spec.empty() && say != HalfTalk::Say::Nothing && !EndScreenActive()) {
        // `low`: under CS2's halftime scoreboard (at_ui.css .ui-mid.low).
        const bool open = say == HalfTalk::Say::Open;
        spec = NoticeSpec(open ? "id=talk-on\ncolor=live\ncls=low\n" : "id=talk-off\ncolor=muted\ncls=low\n",
                          open ? "notice.talk_on" : "notice.talk_off",
                          open ? "notice.talk_on_who" : "notice.talk_off_who")(lang);
        talkNote = true;
      }
      if (spec.empty() && now <= g_noticeAll.until && (g_noticeAllTeam == 0 || g_noticeAllTeam == h.team)) {
        spec = g_noticeAll.build ? g_noticeAll.build(lang) : g_noticeAll.spec;
      }
    }
    if (!SendNote(hud, slot, note) && spec.empty()) spec = note;
    if (spec.empty()) spec = baseFor(h);
    if (!spec.empty() && mid && !talkNote) spec += "chips=1\n";
    hud->screen(slot, spec.c_str(), &OnClick, nullptr);
  }
  for (int slot : g_shown) {
    if (!present.count(slot)) {
      hud->screen(slot, "", nullptr, nullptr);
      SendMenu(hud, slot, "");
      SendNote(hud, slot, "");
      g_menuSent.erase(slot);
      g_menus.erase(slot);
      g_dismissed.erase(slot);
    }
  }
  g_shown.swap(present);
}

void HudScreensNotice(int slot, const std::string& spec, double seconds) {
  if (slot < 0 || slot > 63 || spec.empty()) return;
  std::lock_guard<std::mutex> lk(g_noticeMu);
  g_notices[slot] = Notice{spec, host::NowSeconds() + seconds, {}};
}

void HudScreensNotice(int slot, HudSpecBuild build, double seconds) {
  if (slot < 0 || slot > 63 || !build) return;
  std::lock_guard<std::mutex> lk(g_noticeMu);
  g_notices[slot] = Notice{{}, host::NowSeconds() + seconds, std::move(build)};
}

void HudScreensNoticeAll(const std::string& spec, double seconds, int csTeam) {
  if (spec.empty()) return;
  std::lock_guard<std::mutex> lk(g_noticeMu);
  g_noticeAll = Notice{spec, host::NowSeconds() + seconds, {}};
  g_noticeAllTeam = csTeam;
}

void HudScreensNoticeAll(HudSpecBuild build, double seconds, int csTeam) {
  if (!build) return;
  std::lock_guard<std::mutex> lk(g_noticeMu);
  g_noticeAll = Notice{{}, host::NowSeconds() + seconds, std::move(build)};
  g_noticeAllTeam = csTeam;
}

void HudScreensUninstall() {
  if (const ru_hud_v1* hud = Hud(); hud && hud == g_menuHud) hud->register_menu(kMenuOwner, 0, nullptr, nullptr, nullptr);
  g_menuHud = nullptr;
  g_menuSent.clear();
}

bool HudScreensOpenMenu(int slot, uint64_t steamid64, const std::string& which) {
  if (slot < 0 || slot > 63 || !HudScreensOn()) return false;  // mid-round too
  const ReadyUpMode mode = GetMode();
  if (mode == ReadyUpMode::Practice || mode == ReadyUpMode::External) return false;
  if (which == "admin" && !IsReadyUpAdmin(steamid64)) return false;
  const double now = host::NowSeconds();
  if (which == "help") {
    const auto open = g_menus.find(slot);
    if (open != g_menus.end() && IsBook(open->second)) {  // `.help` typed again closes it
      g_menus.erase(open);
      return true;
    }
    const std::string lang = i18n::LanguageOf(host::Api(), slot);
    g_menus[slot] = Menu{"book:" + HelpTopicFor(FactsFor(steamid64, lang)), steamid64, now + kBookSeconds, {}, 0};
  } else {
    g_menus[slot] = Menu{which, steamid64, now + kMenuSeconds, {}, 0};
  }
  g_menuSent[slot] = "again";  // asked for: on top, also of a menu from another plugin
  return true;
}

void ChatUnlessHud(bool hudShows, const std::string& key, const i18n::Args& args) {
  if (hudShows) ChatHudOff(key, args);
  else text::ChatAll(key, args);
}

// What the warmup chat teaches, one message at a time, in this order.
const char* const kTips[] = {"tip.ready_hold", "tip.help",    "tip.menu",    "tip.skins", "tip.pause",
                             "tip.admin",      "tip.timeout", "tip.hud_off", "tip.lang"};
constexpr int kTipCount = static_cast<int>(sizeof(kTips) / sizeof(kTips[0]));

void WarmupMenuTipTick() {
  static double next = 0;
  static int step = 0;
  const double now = host::NowSeconds();
  if (!Warmup()) {
    next = now + 20;  // the first tip 20 s into the next warmup
    step = 0;
    return;
  }
  if (now < next) return;
  const int i = step++;
  next = now + (step < kTipCount ? 30 : 90);  // once through at a pace to read them, then now and then
  // Star lines (chat only), per player. Without the HUD (`.hud off`, the platform's chat-only setting,
  // or no hud.so) there is no E to hold, menu or book: those players get the commands themselves.
  const bool hud = HudScreensOn();
  const bool match = GetMode() == ReadyUpMode::MatchWarmup;
  host::RunOnGameThread([hud, match, i] {
    const ru_api* a = host::Api();
    if (!a) return;
    const std::string tip = kTips[i % kTipCount];
    if (tip == "tip.skins" && (!SkinsHere() || InventoryLocked(CurrentEffectiveRules()))) return;
    for (const auto& p : ListHumans()) {
      const int slot = p.slot >= 0 ? p.slot : p.userid;
      if (slot < 0) continue;
      std::string line;
      if (!hud || HudOffFor(p.steamid64)) {
        if (i % 4 == 0) line = text::For(slot, "tip.commands");
      } else if (tip != "tip.ready_hold" || (match && !IsReady(p.steamid64))) {
        line = text::For(slot, tip, {{"command", match_settings::PauseCommandIsTactical() ? ".tech" : ".p"}});
      }
      if (!line.empty()) a->chat_to_slot_ex(a->self, slot, line.c_str(), RU_CHAT_IMPORTANT);
    }
  });
}

void HudOutdatedHoldTick() {
  const ReadyUpMode mode = GetMode();
  const bool hold = mode == ReadyUpMode::MatchKnife || mode == ReadyUpMode::MatchLive ||
                    mode == ReadyUpMode::Postgame || mode == ReadyUpMode::External;
  // The command row above the radar (#ui_mhint): `match` while a pause can be called (knife, live)
  // shows .pause instead of .skins (Sivert, 2026-12-03). Without it (warmup, practice, other modes) .skins.
  const bool match = mode == ReadyUpMode::MatchKnife || mode == ReadyUpMode::MatchLive;
  static int s_sent = -1;       // what hud.so has: -1 nothing yet
  static int s_sentMatch = -1;
  // `over`: CS2's end of match fills the top bar and the bottom with player cards. The command row
  // goes, and the watermark moves to one line under the cards (at_ui.css, 2027-01-01).
  const int over = EngineMatchOver() ? 1 : 0;
  static int s_sentOver = -1;
  if (s_sent == (hold ? 1 : 0) && s_sentMatch == (match ? 1 : 0) && s_sentOver == over) return;
  const ru_api* a = host::Api();
  const auto* h = a ? static_cast<const ru_hud_v1*>(a->get_interface(a->self, RU_HUD_IFACE_NAME, 1)) : nullptr;
  if (!h || !h->open || !h->set_class) return;
  const int k = h->open("panorama/layout/custom_game/at_ui.xml");
  if (k <= 0) return;
  if (s_sent != (hold ? 1 : 0) && h->set_class(k, RU_HUD_ALL, "ui_ver", "hold", hold ? 1 : 0)) s_sent = hold ? 1 : 0;
  if (s_sentMatch != (match ? 1 : 0) && h->set_class(k, RU_HUD_ALL, "ui_mhint", "match", match ? 1 : 0))
    s_sentMatch = match ? 1 : 0;
  if (s_sentOver != over) {
    bool sent = true;
    for (const char* id : {"ui_mhint", "ui_wm", "ui_badge"}) sent = h->set_class(k, RU_HUD_ALL, id, "over", over) && sent;
    if (sent) s_sentOver = over;
  }
}

}  // namespace readyup
