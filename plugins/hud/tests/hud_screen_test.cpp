// ctest hud_screen: screen specs (hud_screen.h) parse and render to the right slots.
#include "hud_screen.h"

#include <cstdio>
#include <string>

namespace {

int g_fail = 0;
#define CHECK(c)                                                   \
  do {                                                             \
    if (!(c)) {                                                    \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); \
      ++g_fail;                                                    \
    }                                                              \
  } while (0)

const hud::Write* Find(const std::vector<hud::Write>& w, const std::string& panel, const std::string& name) {
  const hud::Write* last = nullptr;
  for (const auto& x : w)
    if (x.panel == panel && x.name == name) last = &x;
  return last;
}
bool On(const std::vector<hud::Write>& w, const std::string& panel, const std::string& cls) {
  const hud::Write* x = Find(w, panel, cls);
  return x && !x->isText && x->on;
}
std::string Text(const std::vector<hud::Write>& w, const std::string& panel) {
  const hud::Write* x = Find(w, panel, "text");
  return x ? x->value : "<none>";
}

void TestParse() {
  const auto s = hud::ParseScreen(
      "id=pick\nwhere=mid\ncolor=live\nkind=You won the knife\ntitle=Which side do you want?\ntimer=20\n"
      "btn=CT|ct||.ct\nbtn=T|t||.t\nbw=m\nmouse=on\nteams=CT|3|5|T|9|4\nunknown=1\n");
  CHECK(s.id == "pick");
  CHECK(s.where == "mid");
  CHECK(s.buttons.size() == 2);
  CHECK(s.buttons[0].cmd == ".ct");
  CHECK(s.buttons[1].tone == "t");
  CHECK(s.mouse == hud::Mouse::On);
  CHECK(s.hasTeams && s.teamReady[0] == 3 && s.teamDots[1] == 4 && s.teamReady[1] == 4);  // clamped
  CHECK(hud::ParseScreen("").empty());
  // drawer.cd: the cooldown bar's seconds, 1-10 (anything else: none).
  CHECK(hud::ParseScreen("where=inv\ndrawer.title=x\ndrawer.cd=5\n").drawer.cd == 5);
  CHECK(hud::ParseScreen("where=inv\ndrawer.title=x\ndrawer.cd=0\n").drawer.cd == 0);
  CHECK(hud::ParseScreen("where=inv\ndrawer.title=x\ndrawer.cd=11\n").drawer.cd == 0);
  CHECK(hud::ParseScreen("where=inv\ndrawer.title=x\n").drawer.cd == 0);
  CHECK(hud::ParseScreen("where=card\r\ntitle=x\r\n").where == "card");
}

void TestRender() {
  // confirm: the two words come with the spec, in the player's language; without them the English ones.
  const auto c = hud::RenderScreen(hud::ParseScreen("confirm=A|1|B|0|BEREIT|NICHT BEREIT\n"), "ui_mid");
  CHECK(Text(c, "ui_mid_c0_state") == "BEREIT" && Text(c, "ui_mid_c1_state") == "NICHT BEREIT");
  const auto e = hud::RenderScreen(hud::ParseScreen("confirm=A|1|B|0\n"), "ui_mid");
  CHECK(Text(e, "ui_mid_c0_state") == "READY" && Text(e, "ui_mid_c1_state") == "WAITING");
  const auto s = hud::ParseScreen("title=Pick\ncolor=warn\nbtn=Unpause|warn||.up\nbtn=Wait|ghost|off|\ncols=1\nclose=Close|\n");
  const auto w = hud::RenderScreen(s, "ui_mid");
  CHECK(Text(w, "ui_mid_title") == "Pick");
  CHECK(On(w, "ui_mid", "c-warn"));
  CHECK(!On(w, "ui_mid", "c-live"));
  CHECK(On(w, "ui_mid", "has-buttons"));
  CHECK(On(w, "ui_mid", "cols-1"));
  CHECK(On(w, "ui_mid", "bw-m"));
  CHECK(On(w, "ui_mid_b0", "show"));
  CHECK(On(w, "ui_mid_b0", "t-warn"));
  CHECK(On(w, "ui_mid_b1", "off"));
  CHECK(!On(w, "ui_mid_b1", "t-ghost"));
  CHECK(!On(w, "ui_mid_b2", "show"));
  CHECK(On(w, "ui_mid", "has-close"));
  CHECK(Text(w, "ui_mid_b0_l") == "Unpause");
  CHECK(!On(w, "ui_mid", "has-kind"));
}

void TestChips() {
  {
    // vs: two names in their side's colour, a missing side left plain.
    const auto c = hud::RenderScreen(hud::ParseScreen("title=Going live in 5s\nsecs=5s\ntick=1\n"), "ui_mid");
    CHECK(Text(c, "ui_mid_title") == "Going live in 5s" && Text(c, "ui_mid_t0") == "Going live in");
    CHECK(Text(c, "ui_mid_sec") == "5s" && Text(c, "ui_mid_secw") == "5s" && Text(c, "ui_mid_t1").empty());
    CHECK(hud::ParseScreen("title=x\ntick=1\n").tick && !hud::ParseScreen("title=x\n").tick);
    const auto v = hud::RenderScreen(hud::ParseScreen("title=Live\nvs=Simpert|ct|Bots|x\n"), "ui_mid");
    CHECK(On(v, "ui_mid", "has-vs"));
    CHECK(Text(v, "ui_mid_vsA") == "Simpert" && On(v, "ui_mid_vsA", "tc-ct") && !On(v, "ui_mid_vsA", "tc-t"));
    CHECK(Text(v, "ui_mid_vsB") == "Bots" && !On(v, "ui_mid_vsB", "tc-t") && !On(v, "ui_mid_vsB", "tc-ct"));
  }
  const auto s = hud::ParseScreen("title=Vote\nbtn=Yes|danger||.gg\nbtn=No|ghost||\nhint=Press B to click\nchips=1\n");
  const auto w = hud::RenderScreen(s, "ui_card");
  CHECK(!On(w, "ui_card", "has-buttons"));
  CHECK(On(w, "ui_card", "has-cmds"));
  CHECK(Text(w, "ui_card_k0_c") == ".gg");
  CHECK(On(w, "ui_card_k1", "gone"));  // "No" has no command
  CHECK(!On(w, "ui_card", "has-hint"));
  {
    // cmd=label|.cmd|after: "Type [.menu] in chat ..."; no after = its label gone.
    const auto m = hud::RenderScreen(hud::ParseScreen("title=Match is live\ncmd=Type|.menu|in chat\ncmd=Ready|.r\n"), "ui_mid");
    CHECK(Text(m, "ui_mid_k0_l") == "Type" && Text(m, "ui_mid_k0_c") == ".menu" && Text(m, "ui_mid_k0_a") == "in chat");
    CHECK(!On(m, "ui_mid_k0_a", "gone"));
    CHECK(Text(m, "ui_mid_k1_a").empty() && On(m, "ui_mid_k1_a", "gone"));
  }
}

void TestLinesAndMini() {
  const auto s = hud::ParseScreen("kind=Ready\ntitle=x\nline=Format|Best of 3\nline=Ready|.r\nsize=mini\n");
  const auto w = hud::RenderScreen(s, "ui_card");
  CHECK(On(w, "ui_card", "mini"));
  CHECK(On(w, "ui_card", "has-lines"));
  CHECK(Text(w, "ui_card_n0_k") == "Format");
  CHECK(!On(w, "ui_card_n0_v", "cmd"));
  CHECK(On(w, "ui_card_n1_v", "cmd"));
  CHECK(On(w, "ui_card_n2", "gone"));
}

void TestMotionClasses() {
  // A decision flips in, its waiting button pulses, and 5 s or less on the timer is urgent.
  auto w = hud::RenderScreen(hud::ParseScreen("title=Which side?\ntimer=4\nbtn=CT|ct|pulse|.ct\nbtn=T|t||.t\nmouse=on\n"), "ui_mid");
  CHECK(On(w, "ui_mid", "fx-flip"));
  CHECK(!On(w, "ui_mid", "fx-open"));
  CHECK(On(w, "ui_mid", "urgent"));
  CHECK(On(w, "ui_mid_b0", "pulse"));
  CHECK(!On(w, "ui_mid_b1", "pulse"));
  // A menu (it has a close button) and a countdown open from the centre; red is an alert.
  w = hud::RenderScreen(hud::ParseScreen("title=Help\nbtn=Ready|green||.r\nclose=Close|#close\nmouse=on\ntimer=20\n"), "ui_mid");
  CHECK(On(w, "ui_mid", "fx-open"));
  CHECK(!On(w, "ui_mid", "urgent"));
  w = hud::RenderScreen(hud::ParseScreen("title=Team B is missing\ncolor=ban\n"), "ui_mid");
  CHECK(On(w, "ui_mid", "fx-alert"));
}

void TestUtilities() {
  const auto s = hud::ParseScreen("title=x\nenter=drop\nexit=rise\ncls=edge glass-3 Bad! at-top\ncls.title=text-2xl tc-live\ncls.nope=bold\n");
  CHECK(hud::EnterOf(s, "ui_mid") == "fx-drop");
  CHECK(hud::ExitOf(s, "ui_mid") == "out-rise");
  const auto u = hud::Utilities(s, "ui_mid");
  auto has = [&](const char* el, const char* c) {
    for (const auto& kv : u)
      if (kv.first == el && kv.second == c) return true;
    return false;
  };
  CHECK(has("ui_mid", "edge"));
  CHECK(has("ui_mid", "at-top"));
  CHECK(!has("ui_mid", "Bad!"));
  CHECK(has("ui_mid_title", "text-2xl"));
  CHECK(has("ui_mid_title", "tc-live"));
  CHECK(has("ui_mid", "sharp"));  // the v5 look, on every card, moment and menu
  CHECK(u.size() == 6);  // the unknown part is dropped
  CHECK(!has("ui_inv", "sharp"));
  // No world blur unless asked: CS2 drew it top left, the panel's size (2026-12-11).
  CHECK(!hud::ParseScreen("title=x\n").blur);
  CHECK(hud::ParseScreen("title=x\nblur=1\n").blur);
  bool invSharp = false;
  for (const auto& kv : hud::Utilities(hud::ParseScreen("title=x\n"), "ui_inv")) invSharp = invSharp || kv.second == "sharp";
  CHECK(!invSharp);  // the inventory keeps its own look
  // Exits follow the entrance by default.
  CHECK(hud::ExitOf(hud::ParseScreen("title=x\n"), "ui_mid") == "out-close");
  CHECK(hud::ExitOf(hud::ParseScreen("title=x\n"), "ui_card") == "out-slide");
}

// What stays on screen beside an open menu.
void TestBesideMenu() {
  const auto count = hud::ParseScreen("id=countdown\nkind=Warmup\ntitle=Knife round in 3s\nsecs=3s\ntick=1\n");
  CHECK(hud::BesideMenu(count).title == "Knife round in 3s" && hud::BesideMenu(count).tick);
  CHECK(!hud::CountedDown(count));
  CHECK(hud::CountedDown(hud::ParseScreen("id=countdown\ntitle=Knife round in 1s\nsecs=1s\ntick=1\n")));
  CHECK(!hud::CountedDown(hud::ParseScreen("id=x\ntitle=Auto 1s\nsecs=1s\n")));
  // The side pick: a list while it is alone, a message with its typed commands beside any menu.
  const auto pick = hud::ParseScreen(
      "id=pick\nwhere=left\nkind=You won\ntitle=Which side?\ntimer=39\nbtn=CT|ct||.ct|.ct\nbtn=T|t||.t|.t\nmouse=on\ncloserow=0\n");
  const auto typed = hud::BesideMenu(pick);
  CHECK(typed.where == "mid" && typed.mouse == hud::Mouse::Off && typed.timer == "39");
  const auto tw = hud::RenderScreen(typed, "ui_mid");
  CHECK(Text(tw, "ui_mid_k0_l") == "CT" && Text(tw, "ui_mid_k0_c") == ".ct" && Text(tw, "ui_mid_k1_c") == ".t");
  CHECK(!On(tw, "ui_mid", "has-buttons"));
  CHECK(typed.kind.empty() && hud::BesideMenu(count).kind == "Warmup");
  // A pause gives up its hold chip (E is the menu's); any other list, a card or a chip waits.
  CHECK(!hud::BesideMenu(hud::ParseScreen("id=pause\ntitle=Paused\nbtn=Unpause|warn||.up\nhold=1\n")).hold);
  CHECK(hud::BesideMenu(hud::ParseScreen("id=m\ntitle=Menu\nwhere=left\n")).empty());
  CHECK(hud::BesideMenu(hud::ParseScreen("id=c\ntitle=Card\nwhere=card\n")).empty());
  CHECK(hud::BesideMenu(hud::ParseScreen("id=r\ntitle=Ready\nwhere=chip\n")).empty());
  CHECK(hud::BesideMenu(hud::ParseScreen("")).empty());
  // An admin's message shows in the middle beside any menu; a card to press waits.
  const auto say = hud::BesideMenu(hud::ParseScreen("id=asay\nwhere=card\nkind=Admin\ntitle=Hi\n"), "ui_help");
  CHECK(say.where == "mid" && say.title == "Hi" && say.kind == "Admin");
  CHECK(hud::BesideMenu(hud::ParseScreen("id=asay\nwhere=card\ntitle=Hi\n"), "ui_card").empty());
  CHECK(hud::BesideMenu(hud::ParseScreen("id=c\ntitle=Card\nwhere=card\nbtn=Go|||#go\n"), "ui_help").empty());
  // The help book reaches further down: a pause (who is ready) makes room for it, a countdown need not.
  const auto wait = hud::ParseScreen("id=pause\ntitle=Paused\nconfirm=A|1|B|0|READY|NOT READY\n");
  const auto down = [](const hud::Screen& x) {
    for (const auto& u : hud::Utilities(x, "ui_mid"))
      if (u.second == "down") return true;
    return false;
  };
  CHECK(down(hud::BesideMenu(wait, "ui_help")) && !down(hud::BesideMenu(wait, "ui_left")) && !down(hud::BesideMenu(count, "ui_help")));
  // An answer to a typed command, beside Ready up: a card with nothing to press.
  CHECK(hud::IsNoteCard(hud::ParseScreen("id=notice\nwhere=card\nkind=Pause\ntitle=Works once the match is live\n")));
  CHECK(!hud::IsNoteCard(hud::ParseScreen("id=notice\nwhere=card\ntitle=Admin called\nbtn=Go|green||.x\n")));
  CHECK(!hud::IsNoteCard(hud::ParseScreen("id=pause\ntitle=Paused\n")));
  CHECK(!hud::IsNoteCard(hud::ParseScreen("")));
}

void TestButtonIds() {
  std::string p;
  int i = 0;
  CHECK(hud::ParseButtonId("ui_mid_b3", &p, &i) && p == "ui_mid" && i == 3);
  CHECK(hud::ParseButtonId("ui_card_close", &p, &i) && p == "ui_card" && i == -1);
  CHECK(hud::ParseButtonId("ui_mid_b23", &p, &i) && i == 23);
  // The menu list (where=left): its rows and its close row.
  CHECK(hud::ParseButtonId("ui_left_b4", &p, &i) && p == "ui_left" && i == 4);
  CHECK(hud::ParseButtonId("ui_left_close", &p, &i) && p == "ui_left" && i == -1);
  CHECK(hud::ParseScreen(std::string("id=pick") + char(10) + "closerow=0" + char(10)).noCloseRow);
  CHECK(hud::ParseScreen("id=m\ntitle=Menu\nwhere=left\n").where == "left");
  // hold=1 hands the first button to the chip; hold=0 asks for no chip at all.
  CHECK(hud::ParseScreen("id=h\nhold=1\n").hold && !hud::ParseScreen("id=h\nhold=1\n").noHold);
  // hold=low: a chip like hold=1, down above the AT logo (Ready up).
  CHECK(hud::ParseScreen("id=h\nhold=low\n").hold && hud::ParseScreen("id=h\nhold=low\n").holdLow);
  CHECK(!hud::ParseScreen("id=h\nhold=1\n").holdLow);
  CHECK(hud::ParseScreen("id=h\nhold=0\n").noHold && !hud::ParseScreen("id=h\nhold=0\n").hold);
  CHECK(!hud::ParseScreen("id=h\n").noHold);
  CHECK(hud::EnterOf(hud::ParseScreen("id=m\ntitle=Menu\nwhere=left\n"), "ui_left") == "fx-slide-left");
  // The list's highlight: on row n, or on the close row under all of them.
  const auto list = hud::ParseScreen("id=m\nwhere=left\nbtn=A|||#a\nbtn=B||off|\nbtn=C|||#c\nclose=Close\n");
  CHECK(hud::RowBarOf(list, "ui_left_b0") == "r0" && hud::RowBarOf(list, "ui_left_b2") == "r2");
  CHECK(hud::RowBarOf(list, "ui_left_close") == "c3" && hud::RowBarOf(list, "").empty());
  // The inventory fades in and out.
  const auto inv = hud::ParseScreen(
      "where=inv\nkind=x\ndrawer.title=AWP\ndrawer.marks=r-covert\ndrawer.btn=CT|ct|picked|#a|Equipped|||Take off\n"
      "drawer.btn=Both|||#b\n");
  CHECK(hud::EnterOf(inv, "ui_inv") == "fx-fade" && hud::ExitOf(inv, "ui_inv") == "out-fade");
  // A drawer button with a note is a row: label, sub, note.
  const auto dw = hud::RenderScreen(inv, "ui_inv");
  CHECK(Text(dw, "ui_inv_d0_l") == "CT" && Text(dw, "ui_inv_d0_s") == "Equipped" && Text(dw, "ui_inv_d0_n") == "Take off");
  CHECK(On(dw, "ui_inv_d0", "has-note") && On(dw, "ui_inv_d0", "picked") && On(dw, "ui_inv_d0", "t-ct"));
  CHECK(On(dw, "ui_inv_d1", "show") && !On(dw, "ui_inv_d1", "has-note"));
  CHECK(On(dw, "ui_inv_dbar", "mk-r-covert") && On(dw, "ui_inv_dlabel", "gone"));
  CHECK(!hud::ParseButtonId("ui_mid_b24", &p, &i));
  CHECK(!hud::ParseButtonId("ui_mid_b", &p, &i));
  CHECK(!hud::ParseButtonId("at_btn_ct", &p, &i));
}

// The help book: many topics and rows, paragraphs, headings that are no choice.
void TestHelp() {
  std::string spec = "id=book\nwhere=help\nkind=Help\ntitle=Knife round\ncls=words\np=One\np=Two\nclose=Close|#close\n";
  for (int i = 0; i < 20; ++i) {
    const std::string n = std::to_string(i);
    spec += i == 4 ? "tab=The match|||\n" : "tab=T" + n + "|" + (i == 6 ? "Now" : "") + "|#t" + n + "|" + (i == 6 ? "1" : "") + "\n";
    spec += "line=K" + n + "|" + (i == 0 ? ".stay" : i == 1 ? "Off|quiet" : "V" + n) + "\n";
  }
  const auto s = hud::ParseScreen(spec);
  CHECK(s.where == "help" && s.tabs.size() == 20 && s.lines.size() == 20 && s.paras.size() == 2);
  CHECK(hud::EnterOf(s, "ui_help") == "fx-fade" && hud::ExitOf(s, "ui_help") == "out-fade");
  const auto w = hud::RenderScreen(s, "ui_help");
  CHECK(Text(w, "ui_help_title") == "Knife round" && Text(w, "ui_help_p1") == "Two" && On(w, "ui_help_p1", "show"));
  CHECK(!On(w, "ui_help_p2", "show"));
  CHECK(On(w, "ui_help_g4", "head") && !On(w, "ui_help_g6", "head") && On(w, "ui_help_g6", "on"));
  CHECK(On(w, "ui_help_g6", "now") && !On(w, "ui_help_g5", "now"));
  CHECK(Text(w, "ui_help_g6_c") == "Now" && On(w, "ui_help_g19", "show") && !On(w, "ui_help_g20", "show"));
  CHECK(On(w, "ui_help_n0_v", "cmd") && !On(w, "ui_help_n1_v", "cmd"));
  CHECK(Text(w, "ui_help_n1_v") == "Off" && On(w, "ui_help_n1_v", "quiet") && !On(w, "ui_help_n2_v", "quiet"));
  std::string p;
  int i = 0;
  CHECK(hud::ParseButtonId("ui_help_g17", &p, &i) && p == "ui_help" && i == hud::kTabIndex + 17);
  CHECK(hud::ParseButtonId("ui_help_close", &p, &i) && i == -1);
  CHECK(!hud::ParseButtonId("ui_help_g24", &p, &i) && !hud::ParseButtonId("ui_inv_g10", &p, &i));
  // Every other panel keeps its own slots.
  CHECK(hud::ParseScreen("where=inv\n" + spec.substr(spec.find("kind="))).tabs.size() == 10);
  CHECK(hud::ParseScreen("where=mid\n" + spec.substr(spec.find("kind="))).lines.size() == 5);
}

}  // namespace

int main() {
  TestHelp();
  TestParse();
  TestRender();
  TestChips();
  TestLinesAndMini();
  TestMotionClasses();
  TestUtilities();
  TestBesideMenu();
  TestButtonIds();
  if (g_fail) std::fprintf(stderr, "hud_screen: %d failure(s)\n", g_fail);
  else std::printf("hud_screen: ok\n");
  return g_fail ? 1 : 0;
}
