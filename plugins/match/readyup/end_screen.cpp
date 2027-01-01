// The end-of-map / end-of-series leaderboard on the Auto Tournament HUD (see end_screen.h).
#include "readyup/end_screen.h"

#include "readyup/host.h"
#include "readyup/i18n_api.h"
#include "readyup/hud_iface.h"
#include "readyup/hud_screens.h"
#include "readyup/logging.h"
#include "readyup/players.h"
#include "readyup/plugin_api.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <set>

namespace readyup {
namespace {

constexpr const char* kKitLayout = "panorama/layout/custom_game/at_kit.xml";
constexpr int kRoundSlots = 30;  // hud/tools/gen_kit.py END_ROUNDS
constexpr int kRows = 5;
constexpr int kAwards = 8;  // hud/tools/gen_kit.py END_AWARDS

// Engine round_end reasons (CS2 RoundEndReason): how the strip letters a round.
char HowOf(int reason) {
  switch (reason) {
    case 1: return 'B';   // target bombed
    case 7: return 'D';   // bomb defused
    case 11: return 'R';  // hostages rescued
    case 12: return 'T';  // target saved (time ran out)
    case 13: return 'T';  // hostages not rescued
    default: return 'E';  // eliminations (and anything else)
  }
}

int Pct(int part, int whole) { return whole > 0 ? (part * 100 + whole / 2) / whole : 0; }

// How long its contents have to be laid out before it comes in.
constexpr double kSettleSeconds = 0.35;

struct State {
  bool active = false;
  double until = 0;
  int lastSecs = -1;
  text::Msg nextLabel;
  std::string next;
  std::set<int> captured;  // slots holding the cursor
  std::set<int> closed;    // slots that closed it (.lb)
  std::set<int> cardLogged;  // slots whose Scoreboard button was logged
  bool preview = false;    // .enddemo, not a real end of map
  EndScreenInfo info;      // what is shown, to draw a viewer again in a new language
  int target = RU_HUD_ALL;
  double onAt = 0;         // when it comes in (kSettleSeconds), 0 = it has
  i18n::LangSeen langs;    // each viewer's language when drawn
};
State g;
std::mutex g_mu;

const ru_hud_v1* Hud() {
  const ru_api* a = host::Api();
  if (!a) return nullptr;
  const auto* h = static_cast<const ru_hud_v1*>(a->get_interface(a->self, RU_HUD_IFACE_NAME, 1));
  if (!h || !h->available || !h->available() || !h->open || !h->set_text || !h->set_class) return nullptr;
  return h;
}

bool HasCapture(const ru_hud_v1* h) {
  return h->struct_size >= offsetof(ru_hud_v1, set_capture) + sizeof(h->set_capture) && h->set_capture;
}

std::string Tr(const std::string& lang, const text::Msg& m) { return m.key.empty() ? std::string() : text::ForLang(lang, m.key, m.args); }

// "Server closes in 4s", "Next map in 45s: Mirage".
std::string Footer(const std::string& lang, const text::Msg& label, const std::string& next, int secs) {
  const text::Args a{{"label", Tr(lang, label)}, {"seconds", std::to_string(std::max(0, secs))}, {"next", next}};
  return text::ForLang(lang, next.empty() ? "end.footer" : "end.footer_next", a);
}

}  // namespace

EndScreenData BuildEndScreenData(const EndScreenInfo& info) {
  EndScreenData out;
  const auto& st = info.stats;
  for (const auto& p : st.players) {
    if (p.team != 1 && p.team != 2) continue;
    const auto& s = p.stats;
    if (s.rounds_played == 0 && s.kills == 0 && s.deaths == 0) continue;  // never played this map
    EndScreenRow r;
    r.name = p.name;
    r.id = p.id;
    r.k = s.kills;
    r.d = s.deaths;
    r.a = s.assists + s.flash_assists;
    r.adr = s.rounds_played > 0 ? (s.damage + s.rounds_played / 2) / s.rounds_played : 0;
    r.kast = Pct(s.kast_rounds, s.rounds_played);
    r.hs = Pct(s.headshot_kills, s.kills);
    r.ud = s.utility_damage;
    r.ek = s.entry_kills_t + s.entry_kills_ct;
    r.mvps = s.mvp;
    r.ef = s.enemies_flashed;
    r.gt = s.grenades_thrown;
    for (int c : s.clutches_won) r.cl += c;
    r.tf = s.friendlies_flashed;
    (p.team == 1 ? out.team1 : out.team2).push_back(std::move(r));
  }
  auto order = [](std::vector<EndScreenRow>& v) {
    std::stable_sort(v.begin(), v.end(), [](const EndScreenRow& a, const EndScreenRow& b) {
      if (a.k != b.k) return a.k > b.k;
      return a.adr > b.adr;
    });
    if (v.size() > static_cast<size_t>(kRows)) v.resize(kRows);
  };
  order(out.team1);
  order(out.team2);

  // Awards: the leader of each stat over both teams (the first one on a tie). Nobody scored: none.
  std::vector<const EndScreenRow*> all;
  for (const auto& r : out.team1) all.push_back(&r);
  for (const auto& r : out.team2) all.push_back(&r);
  auto award = [&](const char* label, int EndScreenRow::*field, const char* unit) {
    const EndScreenRow* best = nullptr;
    for (const auto* r : all) {
      if (!best || r->*field > best->*field) best = r;
    }
    if (best && best->*field > 0) out.awards.push_back({label, best->name, std::to_string(best->*field) + unit});
  };
  award("end.award_top_fragger", &EndScreenRow::k, " K");
  award("end.award_most_damage", &EndScreenRow::adr, " ADR");
  award("end.award_entry_kills", &EndScreenRow::ek, "");
  award("end.award_clutches", &EndScreenRow::cl, "");
  award("end.award_utility", &EndScreenRow::ud, "");
  award("end.award_flashes", &EndScreenRow::ef, "");
  award("end.award_grenades", &EndScreenRow::gt, "");
  award("end.award_team_flashes", &EndScreenRow::tf, "");
  // One row: a second one would reach down over the chat.
  if (out.awards.size() > 5) out.awards.resize(5);

  // Round strip, with a gap at every half: regulation, then each overtime's halves.
  const int regHalf = std::max(1, info.maxRounds / 2);
  const int otHalf = std::max(1, info.overtimeRounds / 2);
  int n = 0;
  for (const auto& rs : st.rounds) {
    if (n >= kRoundSlots) break;
    EndScreenRound r;
    r.winner = rs.winner_team;
    r.side = rs.winner_side;
    r.how = HowOf(rs.reason);
    r.halfBefore = n == regHalf || (n > info.maxRounds && (n - info.maxRounds) % otHalf == 0) || n == info.maxRounds;
    out.rounds.push_back(r);
    ++n;
  }
  const char* dot = " / ";  // one line for every viewer: no language's comma
  out.sides1 = "T " + std::to_string(st.team1.score_t) + dot + "CT " + std::to_string(st.team1.score_ct);
  out.sides2 = "T " + std::to_string(st.team2.score_t) + dot + "CT " + std::to_string(st.team2.score_ct);
  return out;
}

namespace {

// The table's columns: header, width and how a cell is coloured. The layout has
// kCols slots per table; the rest are switched off. Changing a column is a server change only.
struct Column {
  const char* head;  // the hover card: locales end.col<N>_title / _body
  const char* width;  // cw-xs cw-s cw-m cw-l cw-xl
  std::string (*value)(const EndScreenRow&);
  const char* (*tone)(const EndScreenRow&);  // a tc-* class
};
constexpr int kCols = 12;  // hud/tools/gen_kit.py END_COLS

const char* Ink(const EndScreenRow&) { return "tc-ink"; }
const char* Soft(const EndScreenRow&) { return "tc-soft"; }
const Column kColumns[] = {
    {"K", "cw-s", [](const EndScreenRow& r) { return std::to_string(r.k); }, Ink},
    {"D", "cw-s", [](const EndScreenRow& r) { return std::to_string(r.d); }, Soft},
    {"A", "cw-s",
     [](const EndScreenRow& r) { return std::to_string(r.a); }, Soft},
    {"+/\xE2\x88\x92", "cw-m",
     [](const EndScreenRow& r) {  // a real minus sign (U+2212), not a hyphen
       const int d = r.k - r.d;
       return (d > 0 ? "+" : d < 0 ? "\xE2\x88\x92" : "") + std::to_string(d < 0 ? -d : d);
     },
     [](const EndScreenRow& r) { return r.k > r.d ? "tc-pos" : r.k < r.d ? "tc-ban" : "tc-muted"; }},
    {"ADR", "cw-m",
     [](const EndScreenRow& r) { return std::to_string(r.adr); },
     [](const EndScreenRow& r) { return r.adr >= 100 ? "tc-ink" : "tc-soft"; }},
    {"KAST", "cw-l",
     [](const EndScreenRow& r) { return std::to_string(r.kast) + "%"; }, Soft},
    {"HS", "cw-m",
     [](const EndScreenRow& r) { return std::to_string(r.hs) + "%"; }, Soft},
    {"UD", "cw-m",
     [](const EndScreenRow& r) { return std::to_string(r.ud); }, Soft},
    {"EK", "cw-s", [](const EndScreenRow& r) { return std::to_string(r.ek); }, Soft},
};
constexpr int kUsedCols = static_cast<int>(sizeof(kColumns) / sizeof(kColumns[0]));

// The look, as utility classes on #at_end / #at_ecard (hud/styles/at_kit.css, end screen utilities).
// 110 %: with the game hidden the card can be bigger, its text read small at 90 % (2026-11-03).
// Only the leaderboard scales; the other HUDs keep their size.
// 95 % (2026-11-07): at 110 % the card ran off both sides of a 1920x1080 screen (at 100 % it already
// reached the edges there), so the first and last columns were cut.
constexpr const char* kScale = "scale-95";
// No background and no blur: both drew over the chat (a solid one from 2026-11-03, then a world blur),
// so chat stays readable and usable behind the card (Sivert, 2026-11-10).
constexpr const char* kBlur = "blur-0";
constexpr const char* kDim = "dim-0";
constexpr const char* kBg = "";  // none: the card's background is hardcoded in at_kit.css (bg-* had no effect)
// The cursor while it is up, for its Close button (at_e_close): closing gives it back, so players
// look around and chat again (Discord, 2026-11-10; before, no cursor at all since 2026-10-27).
constexpr bool kHoldCursor = true;

const char* const kTextTones[] = {"tc-ink", "tc-soft", "tc-muted", "tc-acc", "tc-ban", "tc-pos", "tc-live", "tc-warn", "tc-ct", "tc-t"};
const char* const kFills[] = {"fill-none", "fill-acc", "fill-muted", "fill-ban", "fill-live", "fill-ct", "fill-t"};
const char* const kTints[] = {"tint-none", "tint-acc", "tint-ink", "tint-ban", "tint-live", "tint-ct", "tint-t"};
const char* const kTags[] = {"tag-acc", "tag-muted", "tag-live", "tag-ban"};
const char* const kWidthsCw[] = {"cw-xs", "cw-s", "cw-m", "cw-l", "cw-xl", "cw-off"};
const char* const kLines[] = {"line-acc", "line-ban", "line-muted", "line-live"};
// CS2's scoreboard timeline icons (gamerules_constants dictRoundResultImage).
const char* const kIcons[] = {"ico-elim", "ico-bomb", "ico-defuse", "ico-time", "ico-hostage"};

struct Writer {
  const ru_hud_v1* h;
  int k;
  void Text(int slot, const std::string& panel, const std::string& v) const { h->set_text(k, slot, panel.c_str(), "text", v.c_str()); }
  void Class(int slot, const std::string& panel, const char* c, bool on) const { h->set_class(k, slot, panel.c_str(), c, on ? 1 : 0); }
  // One class of a family on (keep, or none when null), the others off.
  template <size_t N>
  void Only(int slot, const std::string& panel, const char* const (&family)[N], const char* keep) const {
    for (const char* c : family) Class(slot, panel, c, keep && std::string(c) == keep);
  }
};

// One player's own view: the headline and its colour, their row, their team's rounds, the cursor,
// and every word in their language. Again when that language changes (EndScreenTick). g_mu held.
void ShowViewer(const Writer& w, const ru_hud_v1* h, int k, const EndScreenInfo& info, const EndScreenData& d,
                const HumanIdentity& hu, int target, int secs) {
  const int slot = hu.slot;
  int myTeam = 0;
  for (const auto& p : info.stats.players) {
    if (p.id == hu.steamid64) myTeam = p.team;
  }
  if (target != RU_HUD_ALL && myTeam == 0) myTeam = 1;  // a preview: the viewer plays for team 1
  // The viewer's language: the headline, how, the footer, the column tips and the award labels.
  const std::string lang = i18n::LanguageOf(host::Api(), slot);
  w.Text(slot, "at_e_how", Tr(lang, info.how));
  w.Text(slot, "at_e_where", Tr(lang, info.where));
  w.Text(slot, "at_e_next", Footer(lang, info.nextLabel, info.next, secs));
  for (char side : {'a', 'b'}) {
    for (int c = 0; c < kUsedCols; ++c) {
      const std::string hc = std::string("at_e") + side + "h_c" + std::to_string(c);
      w.Text(slot, hc + "_tk", text::ForLang(lang, "end.col" + std::to_string(c) + "_title"));
      w.Text(slot, hc + "_tv", text::ForLang(lang, "end.col" + std::to_string(c) + "_body"));
    }
  }
  for (size_t i = 0; i < d.awards.size() && i < static_cast<size_t>(kAwards); ++i) {
    w.Text(slot, "at_aw" + std::to_string(i) + "_l", text::ForLang(lang, d.awards[i].label));
  }
  std::string head;
  const char* tone = "tc-muted";
  const char* line = "line-muted";
  if (info.winner.empty()) {
    head = text::ForLang(lang, "end.head_draw");
  } else if (myTeam == 1 || myTeam == 2) {
    const bool won = (myTeam == 1) == (info.winner == "team1");
    head = text::ForLang(lang, won ? "end.head_won" : "end.head_lost");
    tone = won ? "tc-acc" : "tc-ban";
    line = won ? "line-acc" : "line-ban";
  } else {
    head = text::ForLang(lang, "end.head_team_won", {{"team", info.winner == "team1" ? info.team1 : info.team2}});
    tone = "tc-acc";
    line = "line-acc";
  }
  w.Text(slot, "at_e_head", head);
  w.Only(slot, "at_e_head", kTextTones, tone);
  w.Only(slot, "at_e_how", kTextTones, tone);
  w.Only(slot, "at_e_howbox", kTints, std::string(tone) == "tc-ban" ? "tint-ban" : std::string(tone) == "tc-acc" ? "tint-acc" : "tint-none");
  w.Only(slot, "at_ecard", kLines, line);
  for (int t = 0; t < 2; ++t) {
    const auto& v = t == 0 ? d.team1 : d.team2;
    for (int i = 0; i < 6; ++i) {
      const bool me = i < static_cast<int>(v.size()) && v[static_cast<size_t>(i)].id == hu.steamid64;
      const std::string r = std::string("at_e") + (t == 0 ? 'a' : 'b') + std::to_string(i);
      w.Only(slot, r, kTints, me ? "tint-acc" : "tint-none");
      w.Class(slot, r + "_n", "bold", me);
      // The accent is the viewer's alone (von Restorff): their MVP tag in orange, others' grey.
      // On their orange row every number is ink: grey and red/green fail WCAG AA there (2.9-4.2:1).
      if (i >= static_cast<int>(v.size())) continue;
      const EndScreenRow& x = v[static_cast<size_t>(i)];
      if (x.mvps > 0) w.Only(slot, r + "_g", kTags, me ? "tag-acc" : "tag-muted");
      for (int c = 0; c < kUsedCols; ++c) {
        const std::string cell = r + "_c" + std::to_string(c);
        w.Only(slot, cell, kTextTones, me ? "tc-ink" : kColumns[c].tone(x));
      }
    }
  }
  // The strip: the winner's square in the colour of the side they played, the other one empty.
  // Per player, so a preview's own values (.enddemo) don't stay over these.
  for (int i = 0; i < kRoundSlots; ++i) {
    const bool has = i < static_cast<int>(d.rounds.size());
    const EndScreenRound x = has ? d.rounds[static_cast<size_t>(i)] : EndScreenRound{};
    const std::string r = "at_rt" + std::to_string(i);
    const char* fill = x.side == 3 ? "fill-ct" : x.side == 2 ? "fill-t" : "fill-muted";
    w.Only(slot, r + "_u", kFills, has && x.winner == 1 ? fill : "fill-none");
    w.Only(slot, r + "_d", kFills, has && x.winner == 2 ? fill : "fill-none");
  }
  // Per player too: a preview may have left its own value, and a player may have closed it (.lb).
  w.Class(slot, "at_end", "on", g.onAt <= 0 && !g.closed.count(slot));
  if (kHoldCursor && !g.closed.count(slot) && HasCapture(h) && h->set_capture(k, slot, 1)) g.captured.insert(slot);
  g.langs.Drew(slot, hu.steamid64, lang);
}

}  // namespace

bool EndScreenShow(const EndScreenInfo& info, int target) {
  const ru_hud_v1* h = Hud();
  if (!h) return false;
  const int k = h->open(kKitLayout);
  if (k <= 0) return false;
  const EndScreenData d = BuildEndScreenData(info);
  const Writer w{h, k};
  const int ALL = target;  // everyone, or one player for a preview (.enddemo)

  // Everyone's part: names, score, how, the tables, the strip's letters, the awards, the footer.
  for (const char* el : {"at_card", "at_mid"}) w.Class(ALL, el, "on", false);
  w.Text(ALL, "at_e_ta", info.team1);
  w.Text(ALL, "at_e_tb", info.team2);
  w.Text(ALL, "at_e_sa", std::to_string(info.score1));
  w.Text(ALL, "at_e_sb", std::to_string(info.score2));
  w.Text(ALL, "at_e_sidea", d.sides1);
  w.Text(ALL, "at_e_sideb", d.sides2);
  // The loser's name and score in grey, whoever is watching.
  const bool aLost = info.winner == "team2", bLost = info.winner == "team1";
  for (const char* id : {"at_e_ta", "at_e_sa"}) w.Only(ALL, id, kTextTones, aLost ? "tc-muted" : "tc-ink");
  for (const char* id : {"at_e_tb", "at_e_sb"}) w.Only(ALL, id, kTextTones, bLost ? "tc-muted" : "tc-ink");
  w.Class(ALL, "at_e_howbox", "hide", info.how.key.empty());
  for (char side : {'a', 'b'}) {
    const std::string t = std::string("at_e") + side;
    w.Text(ALL, t + "_name", side == 'a' ? info.team1 : info.team2);
    for (int c = 0; c < kCols; ++c) {
      const std::string hc = t + "h_c" + std::to_string(c);
      const bool used = c < kUsedCols;
      w.Only(ALL, hc, kWidthsCw, used ? kColumns[c].width : "cw-off");
      if (!used) continue;
      w.Text(ALL, hc + "_t", kColumns[c].head);
    }
    const auto& v = side == 'a' ? d.team1 : d.team2;
    for (int i = 0; i < 6; ++i) {  // gen_kit.py END_ROWS
      const std::string r = t + std::to_string(i);
      const bool has = i < static_cast<int>(v.size());
      w.Class(ALL, r, "empty", !has);
      if (!has) continue;
      const EndScreenRow& x = v[static_cast<size_t>(i)];
      w.Text(ALL, r + "_n", x.name);
      w.Text(ALL, r + "_g", x.mvps > 0 ? std::to_string(x.mvps) + " MVP" : std::string());
      w.Only(ALL, r + "_g", kTags, x.mvps > 0 ? "tag-acc" : nullptr);
      for (int c = 0; c < kCols; ++c) {
        const std::string cell = r + "_c" + std::to_string(c);
        const bool used = c < kUsedCols;
        w.Only(ALL, cell, kWidthsCw, used ? kColumns[c].width : "cw-off");
        if (!used) continue;
        w.Text(ALL, cell, kColumns[c].value(x));
        w.Only(ALL, cell, kTextTones, kColumns[c].tone(x));
        w.Class(ALL, cell, "bold", c == 0 || kColumns[c].tone(x) == std::string("tc-pos") || kColumns[c].tone(x) == std::string("tc-ban"));
      }
    }
  }
  w.Text(ALL, "at_e_rla", info.team1);
  w.Text(ALL, "at_e_rlb", info.team2);
  w.Class(ALL, "at_e_rla", "empty", false);
  w.Class(ALL, "at_e_rlb", "empty", false);
  const int regHalf = std::max(1, info.maxRounds / 2);
  for (int i = 0; i < kRoundSlots; ++i) {
    const std::string r = "at_rt" + std::to_string(i);
    const bool has = i < static_cast<int>(d.rounds.size());
    // Regulation rounds not played: an outline, with the side-switch line still before the second half.
    const bool todo = !has && i < info.maxRounds;
    w.Class(ALL, r, "on", has);
    w.Class(ALL, r, "todo", todo);
    if (!has) {
      w.Class(ALL, r, "half", todo && i == regHalf);
      w.Only(ALL, r + "_u", kIcons, nullptr);
      w.Only(ALL, r + "_d", kIcons, nullptr);
      continue;
    }
    const EndScreenRound& x = d.rounds[static_cast<size_t>(i)];
    // An icon for how it ended (ico-*, hud/tools/gen_icons.py), no letter.
    const char* icon = x.how == 'B'   ? "ico-bomb"
                       : x.how == 'D' ? "ico-defuse"
                       : x.how == 'T' ? "ico-time"
                       : x.how == 'R' ? "ico-hostage"
                                      : "ico-elim";
    w.Class(ALL, r, "half", x.halfBefore);
    w.Text(ALL, r + "_u", "");
    w.Text(ALL, r + "_d", "");
    w.Only(ALL, r + "_u", kIcons, x.winner == 1 ? icon : nullptr);
    w.Only(ALL, r + "_d", kIcons, x.winner == 2 ? icon : nullptr);
  }
  w.Class(ALL, "at_erounds", "hide", d.rounds.empty());
  for (int i = 0; i < kAwards; ++i) {
    const std::string a = "at_aw" + std::to_string(i);
    const bool has = i < static_cast<int>(d.awards.size());
    w.Class(ALL, a, "empty", !has);
    if (!has) continue;
    w.Text(ALL, a + "_n", d.awards[static_cast<size_t>(i)].name);
    w.Text(ALL, a + "_v", d.awards[static_cast<size_t>(i)].value);
    w.Only(ALL, a + "_v", kTextTones, "tc-acc");  // orange mono, as the canvas board
  }
  w.Class(ALL, "at_eawards", "hide", d.awards.empty());
  for (const char* c : {"scale-70", "scale-75", "scale-80", "scale-85", "scale-90", "scale-95", "scale-100", "scale-105",
                        "scale-110", "scale-115", "scale-120"}) {
    w.Class(ALL, "at_end", c, std::string(c) == kScale);
  }
  w.Class(ALL, "at_end", "can-close", kHoldCursor);  // its X (at_e_close): this server handles the click
  for (const char* c : {"blur-0", "blur-1", "blur-2", "blur-3"}) w.Class(ALL, "at_end", c, std::string(c) == kBlur);
  for (const char* c : {"dim-0", "dim-1", "dim-2", "dim-3", "dim-solid"}) w.Class(ALL, "at_end", c, std::string(c) == kDim);
  for (int p = 0; p <= 100; p += 5) {
    const std::string bg = "bg-" + std::to_string(p);
    w.Class(ALL, "at_ecard", bg.c_str(), bg == kBg);
  }

  // Each player's own view: the headline and its colour, their row, their team's rounds, the cursor.
  std::lock_guard<std::mutex> lk(g_mu);
  if (target == RU_HUD_ALL) {
    g = State{};
    g.active = true;
    g.until = host::NowSeconds() + info.seconds;
    g.lastSecs = info.seconds;
    g.nextLabel = info.nextLabel;
    g.next = info.next;
  }
  g.info = info;
  g.target = target;
  // Written first and shown a moment later: with both in one go the client has no frame to animate
  // from, and it was just there (play-test, 2027-01-01). EndScreenTick shows it.
  g.onAt = host::NowSeconds() + kSettleSeconds;
  w.Class(ALL, "at_end", "on", false);
  for (const auto& hu : ListHumans()) {
    const int slot = hu.slot;
    if (hu.steamid64 == 0 || slot < 0 || slot > 63) continue;
    if (target != RU_HUD_ALL && slot != target) continue;
    ShowViewer(w, h, k, info, d, hu, target, info.seconds);
  }
  if (target != RU_HUD_ALL) {
    g.preview = true;
    g.active = true;  // a preview closes like the real one
    g.until = host::NowSeconds() + info.seconds;
    g.lastSecs = info.seconds;
    g.nextLabel = info.nextLabel;
    g.next = info.next;
  }
  Print("end-screen: shown for %ds (%zu + %zu rows, %zu rounds)%s\n", info.seconds, d.team1.size(), d.team2.size(),
        d.rounds.size(), target == RU_HUD_ALL ? "" : " (preview)");
  return true;
}

void EndScreenHide() {
  std::set<int> captured;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    captured.swap(g.captured);
    g = State{};
  }
  const ru_hud_v1* h = Hud();
  if (!h) return;
  const int k = h->open(kKitLayout);
  if (k <= 0) return;
  h->set_class(k, RU_HUD_ALL, "at_end", "on", 0);
  // Every slot, not just who is here: a slot keeps it for whoever takes it next, so a new map
  // must never start with it on (Discord, 2026-11-09).
  for (int slot = 0; slot <= 63; ++slot) h->set_class(k, slot, "at_end", "on", 0);
  if (HasCapture(h)) {
    for (int slot : captured) h->set_capture(k, slot, 0);
  }
}

void EndScreenTick() {
  const ru_hud_v1* h = Hud();
  const int k = h ? h->open(kKitLayout) : 0;
  int secs = -1;
  text::Msg label;
  std::string next;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g.active) return;
    const double left = g.until - host::NowSeconds();
    if (left <= 0) {
      secs = -2;
    } else {
      const int s = static_cast<int>(left + 0.99);
      if (k > 0 && g.onAt > 0 && host::NowSeconds() >= g.onAt) {
        g.onAt = 0;
        h->set_class(k, g.target, "at_end", "on", 1);
        for (const auto& hu : ListHumans()) {
          if (hu.slot < 0 || hu.slot > 63 || (g.target != RU_HUD_ALL && hu.slot != g.target)) continue;
          h->set_class(k, hu.slot, "at_end", "on", g.closed.count(hu.slot) ? 0 : 1);
        }
      }
      // A viewer who changed language: their whole view again, in the new one.
      if (k > 0) {
        std::unique_ptr<EndScreenData> d;
        for (const auto& hu : ListHumans()) {
          if (!g.langs.Changed(host::Api(), hu.slot, hu.steamid64)) continue;
          if (!d) d = std::make_unique<EndScreenData>(BuildEndScreenData(g.info));
          ShowViewer(Writer{h, k}, h, k, g.info, *d, hu, g.target, s);
        }
      }
      if (s == g.lastSecs) return;
      g.lastSecs = s;
      secs = s;
      label = g.nextLabel;
      next = g.next;
    }
  }
  if (secs == -2) return EndScreenHide();
  if (k <= 0) return;
  for (const auto& hu : ListHumans()) {
    if (hu.slot < 0 || hu.slot > 63) continue;
    const std::string f = Footer(i18n::LanguageOf(host::Api(), hu.slot), label, next, secs);
    h->set_text(k, hu.slot, "at_e_next", "text", f.c_str());
  }
}

EndScreenInfo EndScreenDemoInfo(uint64_t viewer, const std::string& viewerName, bool lost) {
  EndScreenInfo info;
  info.team1 = "Team A";
  info.team2 = "Team B";
  info.score1 = lost ? 9 : 13;
  info.score2 = lost ? 13 : 9;
  info.winner = lost ? "team2" : "team1";
  info.where = {"end.where_map", {{"n", "2"}, {"of", "3"}, {"map", "INFERNO"}}};
  info.nextLabel = {"end.next_map", {}};
  info.next = "Mirage";
  info.seconds = 45;
  // K D A ADR KAST HS UD EK MVPs per player; the viewer is team 1's second row.
  const int a[5][9] = {{27, 14, 6, 112, 82, 54, 186, 6, 5}, {21, 15, 4, 91, 77, 41, 244, 3, 3}, {18, 16, 9, 84, 73, 38, 412, 2, 2},
                       {15, 17, 5, 71, 68, 47, 98, 4, 2}, {11, 18, 7, 58, 64, 29, 305, 1, 1}};
  const int b[5][9] = {{22, 18, 3, 96, 68, 45, 132, 5, 4}, {19, 19, 5, 83, 64, 52, 276, 3, 2}, {16, 19, 6, 74, 59, 36, 188, 2, 2},
                       {13, 20, 4, 66, 55, 31, 94, 1, 1}, {10, 21, 6, 52, 50, 28, 351, 0, 0}};
  const int rounds = 22;
  auto add = [&](int team, int i, const int* x) {
    stats::PlayerLine p;
    p.team = team;
    p.id = team == 1 && i == 1 ? viewer : 76561190000000000ull + static_cast<uint64_t>(team * 10 + i);
    p.name = team == 1 && i == 1 ? viewerName : "player " + std::to_string((team - 1) * 5 + i + 1);
    auto& s = p.stats;
    s.kills = x[0];
    s.deaths = x[1];
    s.assists = x[2];
    s.rounds_played = rounds;
    s.damage = x[3] * rounds;
    s.kast_rounds = (x[4] * rounds + 50) / 100;
    s.headshot_kills = (x[5] * x[0] + 50) / 100;
    s.utility_damage = x[6];
    s.entry_kills_t = x[7];
    s.mvp = x[8];
    s.enemies_flashed = x[6] / 20;
    s.grenades_thrown = x[6] / 12 + 9;
    s.clutches_won[0] = x[8] / 2;
    s.friendlies_flashed = (i + team) % 3;
    info.stats.players.push_back(p);
  };
  for (int i = 0; i < 5; ++i) add(1, i, a[i]);
  for (int i = 0; i < 5; ++i) add(2, i, b[i]);
  // 13 - 9 for whoever won: the winner, then how (E elimination, B bomb, D defuse, T time).
  const char* strip = "aEbEaEaBaEbBaEaDbEaEaTbEbEaEbBbEaEbBaDbEaEaE";
  for (int i = 0; i < rounds; ++i) {
    stats::RoundSummary r;
    const bool a1 = (strip[i * 2] == 'a') != lost;
    r.winner_team = a1 ? 1 : 2;
    r.winner_side = (a1 == (i < 12)) ? 2 : 3;  // team 1 starts T, swaps at 12
    const char how = strip[i * 2 + 1];
    r.reason = how == 'B' ? 1 : how == 'D' ? 7 : how == 'T' ? 12 : 8;
    info.stats.rounds.push_back(r);
  }
  info.stats.team1.score_t = lost ? 5 : 8;
  info.stats.team1.score_ct = lost ? 4 : 5;
  info.stats.team2.score_t = lost ? 8 : 5;
  info.stats.team2.score_ct = lost ? 5 : 4;
  return info;
}

void EndScreenHidePreview() {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g.active || !g.preview) return;
  }
  EndScreenHide();
}

bool EndScreenActive() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g.active;
}

bool EndScreenToggle(int slot) {
  const ru_hud_v1* h = Hud();
  const int k = h ? h->open(kKitLayout) : 0;
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g.active || k <= 0 || slot < 0 || slot > 63 || (g.target != RU_HUD_ALL && slot != g.target)) return false;
  const bool show = g.closed.erase(slot) > 0;
  if (!show) g.closed.insert(slot);
  Print("end-screen: slot %d %s\n", slot, show ? "shows it again" : "closed it");
  h->set_class(k, slot, "at_end", "on", show ? 1 : 0);
  if (kHoldCursor && HasCapture(h) && h->set_capture(k, slot, show ? 1 : 0)) {
    if (show) g.captured.insert(slot);
    else g.captured.erase(slot);
  }
  return true;
}

std::string EndScreenHudSpec(int slot, const std::string& lang) {
  bool closed = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g.active || (g.target != RU_HUD_ALL && slot != g.target)) return {};
    closed = g.closed.count(slot) > 0;
    if (closed && g.cardLogged.insert(slot).second) Print("end-screen: slot %d gets the Scoreboard button\n", slot);
  }
  // Up, it covers this whole HUD, so its own Close button (at_kit) does that part. Closed: B brings
  // the cursor back for a button that shows it again.
  if (!closed) return {};
  return "id=end-lb-off\nwhere=card\ncolor=muted\nbtn=" + HudSpecText(text::ForLang(lang, "end.scoreboard", {})) +
         "|green||.lb\nhint=" + HudSpecText(text::ForLang(lang, "spec.press_b", {})) + "\nmouse=b\nhold=1\n";
}

}  // namespace readyup
