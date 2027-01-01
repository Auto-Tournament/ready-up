// The help book (help_book.h).
#include "readyup/help_book.h"

namespace readyup {
namespace {

using Args = std::vector<std::pair<std::string, std::string>>;

// The words of the CS words page: book.w_<name> is the word, book.wm_<name> what it means.
const char* const kWords[] = {"eco",    "force", "full_buy", "drop",   "default", "execute", "split",  "fake",
                              "rotate", "lurk",  "entry",    "trade",  "peek",    "flank",   "retake", "clutch",
                              "ace",    "save",  "stack",    "oneway", "mr12",    "nt",      "glhf"};

std::string Clean(const std::string& s) {
  std::string out;
  for (char c : s) {
    if (c == '\n' || c == '\r') out += ' ';
    else if (c != '|') out += c;
  }
  return out;
}

// One open book: what Topic() adds to the left and, for the open one, Page() to the right.
class Book {
 public:
  Book(const HelpFacts& f, std::string open, const HelpText& tr) : f_(f), open_(std::move(open)), tr_(tr) {}

  std::string T(const char* key, const Args& args = {}) const { return Clean(tr_(key, args)); }
  std::string Time(int seconds) const {
    return seconds >= 120 && seconds % 60 == 0 ? T("book.minutes", {{"count", std::to_string(seconds / 60)}})
                                               : T("book.seconds", {{"count", std::to_string(seconds)}});
  }

  void Heading(const char* key) { tabs_ += "tab=" + T(key) + "|||\n"; }
  // A topic; true when it is the open page, whose title is set.
  bool Topic(const char* id, const std::string& label, bool now = false) {
    const bool on = open_ == id;
    tabs_ += "tab=" + label + "|" + (now ? T("book.now") : "") + "|#menu book:" + id + "|" + (on ? "1" : "") + "\n";
    if (on) page_ = "title=" + label + "\n";
    return on;
  }
  void Title(const char* key) { page_ = "title=" + T(key) + "\n"; }
  void P(const std::string& s) { page_ += "p=" + Clean(s) + "\n"; }
  void P(const char* key, const Args& args = {}) { P(T(key, args)); }
  void Row(const char* key, const std::string& value) { page_ += "line=" + T(key) + "|" + Clean(value) + "\n"; }
  void OnOff(const char* key, bool on) {
    page_ += "line=" + T(key) + "|" + (on ? T("book.on") : T("book.off") + "|quiet") + "\n";
  }
  void Word(const std::string& name) {
    page_ += "line=" + T(("book.w_" + name).c_str()) + "|" + T(("book.wm_" + name).c_str()) + "\n";
  }
  void Words() { page_ += "cls=words\n"; }
  bool Found() const { return !page_.empty(); }
  std::string Spec() const {
    return "id=book\nwhere=help\nkind=" + T("menu.help") + "\n" + tabs_ + page_ + "close=" + T("menu.close") + "|#close\nmouse=on\n";
  }

 private:
  const HelpFacts& f_;
  std::string open_;
  const HelpText& tr_;
  std::string tabs_, page_;
};

std::string N(int n) { return std::to_string(n); }

void Write(Book& b, const HelpFacts& f) {
  using Now = HelpFacts::Now;
  if (b.Topic("home", b.T("book.home"))) {
    b.Title("book.home_title");
    b.P("book.home_1");
    b.P("book.home_2");
    b.P("book.home_3");
    b.Row("book.do_something", ".menu");
    b.Row("menu.call_admin", ".admin");
    b.Row("book.close_book", ".help");
  }
  if (b.Topic("match", b.T("book.match"))) {
    if (!f.teams.empty()) b.Row("book.teams", f.teams);
    b.Row("menu.format", b.T("menu.format_value", {{"maps", N(f.numMaps)}, {"rounds", N(f.maxRounds)}}));
    if (!f.maps.empty()) b.Row(f.numMaps > 1 ? "menu.maps" : "menu.map", f.maps);
    if (f.numMaps > 1 && !f.mapOf.empty()) b.Row("menu.map", f.mapOf);
    if (!f.score.empty()) b.Row("menu.score", f.score);
    b.OnOff("book.overtime", f.overtime);
  }
  if (b.Topic("server", b.T("book.server"))) {
    b.P("book.server_1");
    b.OnOff("book.esports", f.esports);
    b.OnOff("menu.skins", f.skins);
    b.OnOff("book.knife", f.knife);
    b.OnOff("book.damage", f.damageReport);
    b.OnOff("menu.give_up", f.giveUp);
    b.OnOff("menu.replay_round", f.replay);
    if (f.esports) b.P("book.esports_1");
  }
  if (!f.rulebook.empty() && b.Topic("rules", b.T("book.rules"))) {
    int n = 0;
    for (const auto& r : f.rulebook) b.P(N(++n) + ". " + r);
  }

  b.Heading("book.h_match");
  if (b.Topic("ready", b.T("menu.ready"), f.now == Now::Warmup)) {
    b.P("book.ready_1");
    if (f.autoStart) b.P("book.ready_2");
    b.Row("menu.ready", ".r");
    b.Row("menu.unready", ".ur");
    if (f.forceReady) b.Row("book.force_ready", ".forceready");
  }
  if (b.Topic("knife", b.T("book.knife"), f.now == Now::Knife)) {
    if (!f.knife) b.P("book.knife_none");
    b.P("book.knife_1");
    b.P("book.knife_2");
    b.Row("book.keep_side", ".stay");
    b.Row("book.change_side", ".switch");
    b.Row("book.time_to_choose", b.Time(f.knifePickSeconds));
    b.P("book.knife_3");
  }
  if (b.Topic("half", b.T("notice.halftime"), f.now == Now::Halftime)) {
    b.P("book.half_1", {{"rounds", N(f.maxRounds / 2)}});
    b.P("book.half_2");
  }
  if (b.Topic("overtime", b.T("book.overtime"), f.now == Now::Overtime)) {
    if (f.overtime) {
      b.P("book.ot_1", {{"score", N(f.maxRounds / 2)}});
      b.P("book.ot_2", {{"rounds", N(f.overtimeRounds)}, {"win", N(f.overtimeRounds / 2 + 1)}});
      b.Row("book.ot_max", f.maxOvertimes > 0 ? N(f.maxOvertimes) : b.T("book.no_limit"));
    } else {
      b.P("book.ot_none");
    }
    if (f.damageTiebreak) b.P("book.ot_damage");
  }
  if (b.Topic("left", b.T("book.left"), f.now == Now::Left)) {
    b.P(f.pauseOnLeave ? "book.left_pause" : "book.left_no_pause");
    if (!f.pauseOnLeave) b.Row("menu.tech_pause", f.techCommand);
    if (f.pauseOnLeave) b.Row("book.longest_pause", f.leavePauseSeconds > 0 ? b.Time(f.leavePauseSeconds) : b.T("book.no_limit"));
    if (f.forfeitSeconds > 0) b.P("book.left_forfeit", {{"time", b.Time(f.forfeitSeconds)}});
  }

  b.Heading("book.h_stop");
  if (b.Topic("tech", b.T("menu.tech_pause"), f.now == Now::TechPause)) {
    b.P("book.tech_1");
    b.P("book.tech_2");
    if (f.techBudgetSeconds > 0) b.P("book.tech_3");
    b.Row("menu.pause", f.techCommand);
    b.Row("menu.unpause", ".up");
    b.Row("book.who_unpauses", b.T(f.bothTeamsUnpause ? "book.both_teams" : "book.pausing_team"));
    b.Row("book.pauses_per_team", f.techPauses > 0 ? N(f.techPauses) : b.T("book.no_limit"));
    if (f.techBudgetSeconds > 0) b.Row("book.pause_time_per_team", b.Time(f.techBudgetSeconds));
    b.Row("book.longest_pause", f.techPauseSeconds > 0 ? b.Time(f.techPauseSeconds) : b.T("book.no_limit"));
  }
  if (b.Topic("timeout", b.T("menu.timeout"), f.now == Now::Timeout)) {
    b.P("book.timeout_1");
    b.P("book.tech_2");
    b.Row("menu.timeout", ".tac");
    if (f.timeouts >= 0) b.Row("book.timeouts_per_team", N(f.timeouts));
    if (f.timeoutSeconds > 0) b.Row("book.length", b.Time(f.timeoutSeconds));
  }
  if (f.giveUp && b.Topic("giveup", b.T("menu.give_up"))) {
    b.P("book.gg_1");
    b.P("book.gg_2", {{"rounds", N(f.giveUpBehind)}, {"percent", N(f.giveUpPercent)}});
    b.Row("menu.give_up", ".gg");
  }
  if (f.replay && b.Topic("replay", b.T("menu.replay_round"))) {
    b.P("book.stop_1", {{"time", b.Time(f.stopSeconds)}});
    if (f.stopNoDamage) b.P("book.stop_2");
    b.Row("menu.replay_round", ".stop");
  }
  if (b.Topic("admin", b.T("menu.call_admin"))) {
    b.P("book.admin_1");
    b.P("book.admin_2");
    b.Row("menu.call_admin", ".admin");
    b.Row("book.admin_message", b.T("book.admin_example"));
    if (f.adminCallSeconds > 0) b.Row("book.between_calls", b.Time(f.adminCallSeconds));
  }

  b.Heading("book.h_more");
  if (f.skins && b.Topic("skins", b.T("menu.skins"))) {
    b.P("book.skins_1");
    b.P("book.skins_2");
    b.Row("menu.skins", ".skins");
  }
  if (b.Topic("words", b.T("book.words"))) {
    b.Words();
    b.P("book.words_1");
    for (const char* w : kWords) b.Word(w);
  }
  if (b.Topic("commands", b.T("menu.commands"))) {
    b.P("book.commands_1");
    b.Row("menu.ready", ".r");
    b.Row("menu.unready", ".ur");
    b.Row("menu.tech_pause", f.techCommand);
    b.Row("menu.unpause", ".up");
    b.Row("menu.timeout", ".tac");
    b.Row("menu.call_admin", ".admin");
    if (f.giveUp) b.Row("menu.give_up", ".gg");
    if (f.replay) b.Row("menu.replay_round", ".stop");
    b.Row("book.keep_side", ".stay");
    b.Row("book.change_side", ".switch");
    if (f.skins) b.Row("menu.skins", ".skins");
    b.Row("book.do_something", ".menu");
    b.Row("book.hud", ".hud");
    b.Row("book.language", ".lang");
    if (f.admin) b.Row("book.admin_commands", ".ru help");
  }
}

}  // namespace

std::string HelpTopicFor(const HelpFacts& f) {
  switch (f.now) {
    case HelpFacts::Now::Knife: return "knife";
    case HelpFacts::Now::Halftime: return "half";
    case HelpFacts::Now::Overtime: return "overtime";
    case HelpFacts::Now::TechPause: return "tech";
    case HelpFacts::Now::Timeout: return "timeout";
    case HelpFacts::Now::Left: return "left";
    // In warmup too: that is when people look for what this is.
    case HelpFacts::Now::Warmup:
    case HelpFacts::Now::Nothing: break;
  }
  return "home";
}

std::string HelpBookSpec(const HelpFacts& f, const std::string& topic, const HelpText& tr) {
  Book b(f, topic, tr);
  Write(b, f);
  if (b.Found()) return b.Spec();
  Book home(f, "home", tr);
  Write(home, f);
  return home.Spec();
}

}  // namespace readyup
