#include "hud_screen.h"

#include <algorithm>
#include <cstdlib>

namespace hud {
namespace {

std::vector<std::string> SplitBar(const std::string& s) {
  std::vector<std::string> out;
  size_t start = 0;
  for (;;) {
    const size_t bar = s.find('|', start);
    out.push_back(s.substr(start, bar == std::string::npos ? std::string::npos : bar - start));
    if (bar == std::string::npos) break;
    start = bar + 1;
  }
  return out;
}

std::string At(const std::vector<std::string>& v, size_t i) { return i < v.size() ? v[i] : std::string(); }
int IntAt(const std::vector<std::string>& v, size_t i, int def) {
  return i < v.size() && !v[i].empty() ? std::atoi(v[i].c_str()) : def;
}

const char* const kColours[] = {"c-live", "c-warn", "c-ban", "c-muted", "c-ct", "c-t"};
// How the centre panel enters (CS2 motion, at_ui.css): a decision flips in, an alert flashes,
// everything else opens from the centre. The card always slides in from the right.
const char* const kFx[] = {"fx-open", "fx-flip", "fx-alert", "fx-slide", "fx-slide-left", "fx-pop",
                           "fx-zoom", "fx-fade", "fx-rise", "fx-drop", "fx-none"};
const char* const kParts[] = {"brand", "kind", "title", "sub", "hint", "timer", "counter", "teams", "confirm", "vs",
                              "lines", "cmds", "buttons", "close", "flow", "b0", "b1", "b2", "b3", "b4", "b5", "b6", "b7"};

bool UtilityName(const std::string& c) {
  if (c.empty() || c.size() > 32) return false;
  for (char ch : c)
    if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-')) return false;
  return true;
}
const char* const kTones[] = {"t-green", "t-ct", "t-t", "t-warn", "t-danger"};
const char* const kMarks[] = {"ct", "t", "eq", "r-consumer", "r-industrial", "r-milspec", "r-restricted", "r-classified", "r-covert", "r-gold"};
bool HasMark(const std::string& marks, const std::string& m) {
  size_t a = 0;
  while (a <= marks.size()) {
    size_t b = marks.find(' ', a);
    if (b == std::string::npos) b = marks.size();
    if (marks.compare(a, b - a, m) == 0 && b - a == m.size()) return true;
    a = b + 1;
  }
  return false;
}
const char* const kWidths[] = {"bw-xs", "bw-s", "bw-m", "bw-l", "bw-xl", "bw-tile"};

}  // namespace

Screen ParseScreen(const std::string& spec) {
  Screen s;
  size_t start = 0;
  while (start < spec.size()) {
    size_t nl = spec.find('\n', start);
    if (nl == std::string::npos) nl = spec.size();
    std::string line = spec.substr(start, nl - start);
    start = nl + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
    if (k == "id") s.id = v;
    else if (k == "closerow") s.noCloseRow = v == "0";
    else if (k == "where")
      s.where = v == "card" || v == "left" || v == "chip" || v == "inv" || v == "invd" || v == "help" ? v : "mid";
    else if (k == "color") s.color = v;
    else if (k == "kind") s.kind = v;
    else if (k == "title") s.title = v;
    else if (k == "secs") s.secs = v;
    else if (k == "tick") s.tick = v == "1";
    else if (k == "sub") s.sub = v;
    else if (k == "timer") s.timer = v;
    else if (k == "counter") s.counter = v;
    else if (k == "hint") s.hint = v;
    else if (k == "hold") {
      s.hold = v == "1" || v == "low";
      s.holdLow = v == "low";
      s.noHold = v == "0";
    }
    else if (k == "teams") {
      const auto p = SplitBar(v);
      s.hasTeams = true;
      for (int t = 0; t < 2; ++t) {
        s.teamName[t] = At(p, t * 3);
        s.teamDots[t] = std::clamp(IntAt(p, t * 3 + 2, 5), 0, 5);
        s.teamReady[t] = std::clamp(IntAt(p, t * 3 + 1, 0), 0, s.teamDots[t]);
      }
    } else if (k == "confirm") {
      const auto p = SplitBar(v);
      s.hasConfirm = true;
      for (int t = 0; t < 2; ++t) {
        s.confirmName[t] = At(p, t * 2);
        s.confirmReady[t] = IntAt(p, t * 2 + 1, 0) != 0;
      }
      if (!At(p, 4).empty()) s.confirmWord[1] = At(p, 4);
      if (!At(p, 5).empty()) s.confirmWord[0] = At(p, 5);
    } else if (k == "vs") {
      const auto p = SplitBar(v);
      s.hasVs = true;
      for (int t = 0; t < 2; ++t) {
        s.vsName[t] = At(p, t * 2);
        const std::string side = At(p, t * 2 + 1);
        s.vsSide[t] = side == "ct" || side == "t" ? side : std::string();
      }
    } else if (k == "cmd") {
      const auto p = SplitBar(v);
      if (s.cmds.size() < 3) {
        s.cmds.emplace_back(At(p, 0), At(p, 1));
        s.cmdAfter.push_back(At(p, 2));  // cmd=label|.cmd|after
      }
    } else if (k == "btn") {
      const auto p = SplitBar(v);
      const std::string img = UtilityName(At(p, 5)) ? At(p, 5) : std::string();
      if (s.buttons.size() < static_cast<size_t>(kMaxTiles))
        s.buttons.push_back(Button{At(p, 0), At(p, 1), At(p, 2), At(p, 3), At(p, 4), img, At(p, 6), At(p, 7)});
    } else if (k == "tab") {
      const auto p = SplitBar(v);
      if (s.tabs.size() < static_cast<size_t>(kMaxHelp)) s.tabs.push_back(Tab{At(p, 0), At(p, 1), At(p, 2), At(p, 3) == "1"});
    } else if (k == "p") {
      if (s.paras.size() < static_cast<size_t>(kMaxHelp)) s.paras.push_back(v);
    } else if (k.rfind("drawer.", 0) == 0) {
      const std::string dk = k.substr(7);
      Drawer& d = s.drawer;
      if (dk == "img") d.img = UtilityName(v) ? v : std::string();
      else if (dk == "kind") d.kind = v;
      else if (dk == "title") d.title = v;
      else if (dk == "sub") d.sub = v;
      else if (dk == "label") d.label = v;
      else if (dk == "hint") d.hint = v;
      else if (dk == "marks") d.marks = v;
      else if (dk == "cd") {
        const int n = std::atoi(v.c_str());
        d.cd = n >= 1 && n <= 10 ? n : 0;
      }
      else if (dk == "line") {
        const auto p = SplitBar(v);
        if (d.lines.size() < 3) d.lines.emplace_back(At(p, 0), At(p, 1));
      } else if (dk == "btn") {
        const auto p = SplitBar(v);
        if (d.buttons.size() < static_cast<size_t>(kMaxDrawerButtons))
          d.buttons.push_back(Button{At(p, 0), At(p, 1), At(p, 2), At(p, 3), At(p, 4), "", "", At(p, 7)});
      } else if (dk == "close") {
        const auto p = SplitBar(v);
        d.closeLabel = At(p, 0);
        d.closeCmd = At(p, 1);
      }
    } else if (k == "img") {
      s.img = UtilityName(v) ? v : std::string();
    } else if (k == "cols") {
      s.cols = std::clamp(std::atoi(v.c_str()), 1, 6);
    } else if (k == "bw") {
      if (v == "xs" || v == "s" || v == "m" || v == "l" || v == "xl" || v == "tile") s.bw = v;
    } else if (k == "close") {
      const auto p = SplitBar(v);
      s.hasClose = !At(p, 0).empty();
      s.closeLabel = At(p, 0);
      s.closeCmd = At(p, 1);
    } else if (k == "mouse") {
      s.mouse = v == "on" ? Mouse::On : v == "b" ? Mouse::B : Mouse::Off;
    } else if (k == "line") {
      const auto p = SplitBar(v);
      if (s.lines.size() < static_cast<size_t>(kMaxHelp)) {
        s.lines.emplace_back(At(p, 0), At(p, 1));
        s.quiet.push_back(At(p, 2) == "quiet");
      }
    } else if (k == "size") {
      s.mini = v == "mini";
    } else if (k == "fx" || k == "enter") {
      s.fx = v;
    } else if (k == "exit") {
      s.exit = v;
    } else if (k == "cls" || k.rfind("cls.", 0) == 0) {
      const std::string part = k.size() > 4 ? k.substr(4) : std::string();
      size_t a = 0;
      while (a < v.size()) {
        size_t b = v.find(' ', a);
        if (b == std::string::npos) b = v.size();
        const std::string c = v.substr(a, b - a);
        if (UtilityName(c) && s.utils.size() < 48) s.utils.emplace_back(part, c);
        a = b + 1;
      }
    } else if (k == "wash") {
      s.wash = v != "0";
    } else if (k == "pixels") {
      s.pixels = v != "0";
    } else if (k == "blur") {
      s.blur = v == "1";
    } else if (k == "chips") {
      s.chips = v == "1";
    }
  }
  // Only the inventory's grid has more than kMaxButtons slots (`where` may come after the buttons).
  if (s.where != "inv" && s.buttons.size() > static_cast<size_t>(kMaxButtons)) s.buttons.resize(kMaxButtons);
  if (s.where != "help") {  // the book's slots
    if (s.tabs.size() > static_cast<size_t>(kMaxTabs)) s.tabs.resize(kMaxTabs);
    if (s.lines.size() > 5) s.lines.resize(5);
  }
  return s;
}

Screen BesideMenu(Screen s, const std::string& menu) {
  const bool question = s.where == "left" && s.noCloseRow;
  // A card with nothing to press (an admin's message) is drawn in the middle: nobody saw it while a
  // menu was open, and the help book lies over the card's place (Sivert, 2027-01-01).
  const bool middle = s.where == "mid" || (!menu.empty() && menu != "ui_card" && IsNoteCard(s));
  if (s.empty() || (!question && !middle)) return {};
  s.where = "mid";
  s.mouse = Mouse::Off;
  s.hold = s.holdLow = false;
  s.hasClose = false;
  s.chips = true;  // typed commands, never buttons: the old side pick came back beside .help (2027-01-01)
  if (question) s.kind.clear();
  for (Button& b : s.buttons) b.sub.clear();  // the list's typed command
  if (menu == "ui_help" && s.hasConfirm) s.utils.emplace_back("", "down");  // tall: clear of the book
  return s;
}

bool IsNoteCard(const Screen& s) { return !s.empty() && s.where == "card" && s.buttons.empty() && !s.mini; }

bool CountedDown(const Screen& s) {
  if (!s.tick) return false;
  const size_t at = s.secs.find_first_of("0123456789");
  return at != std::string::npos && std::atoi(s.secs.c_str() + at) <= 1;
}

// The help book: a panel of its own, so only its own parts.
std::vector<Write> RenderHelp(const Screen& s, const std::string& p) {
  std::vector<Write> w;
  auto text = [&](const std::string& panel, const std::string& v) { w.push_back(Write{panel, "text", v, true, false}); };
  auto cls = [&](const std::string& panel, const char* c, bool on) { w.push_back(Write{panel, c, "", false, on}); };
  cls(p, EnterOf(s, p).c_str(), true);
  text(p + "_kind", s.kind);
  text(p + "_title", s.title);
  for (size_t i = 0; i < static_cast<size_t>(kMaxHelp); ++i) {
    const std::string n = std::to_string(i);
    const Tab* tab = i < s.tabs.size() ? &s.tabs[i] : nullptr;
    const std::string g = p + "_g" + n;
    text(g + "_l", tab ? tab->label : std::string());
    text(g + "_c", tab ? tab->count : std::string());
    cls(g, "show", tab != nullptr);
    cls(g, "head", tab && tab->cmd.empty());
    cls(g, "now", tab && !tab->count.empty());  // a line under its name
    cls(g, "on", tab && tab->on);
    text(p + "_p" + n, i < s.paras.size() ? s.paras[i] : std::string());
    cls(p + "_p" + n, "show", i < s.paras.size());
    const std::string r = p + "_n" + n;
    const std::string v = i < s.lines.size() ? s.lines[i].second : std::string();
    text(r + "_k", i < s.lines.size() ? s.lines[i].first : std::string());
    text(r + "_v", v);
    cls(r, "show", i < s.lines.size());
    cls(r + "_v", "cmd", !v.empty() && v[0] == '.');
    cls(r + "_v", "quiet", i < s.quiet.size() && s.quiet[i]);
  }
  return w;
}

std::vector<Write> RenderScreen(const Screen& s, const std::string& p) {
  if (p == "ui_help") return RenderHelp(s, p);
  std::vector<Write> w;
  auto text = [&](const std::string& panel, const std::string& v) { w.push_back(Write{panel, "text", v, true, false}); };
  auto cls = [&](const std::string& panel, const std::string& c, bool on) { w.push_back(Write{panel, c, "", false, on}); };

  const std::string colour = s.color.empty() || s.color == "acc" ? "" : "c-" + s.color;
  for (const char* c : kColours) cls(p, c, colour == c);

  text(p + "_kind", s.kind);
  text(p + "_title", s.title);
  if (p == "ui_mid") {
    // secs=: the title in three parts, so only the seconds have a colour and flash. The whole title
    // is still written: an addon older than version 30 shows that one.
    const size_t at = s.secs.empty() ? std::string::npos : s.title.find(s.secs);
    const bool on = at != std::string::npos;
    std::string before = on ? s.title.substr(0, at) : std::string();
    std::string after = on ? s.title.substr(at + s.secs.size()) : std::string();
    const bool gapL = !before.empty() && before.back() == ' ', gapR = !after.empty() && after.front() == ' ';
    if (gapL) before.pop_back();
    if (gapR) after.erase(0, 1);
    text(p + "_t0", before);
    text(p + "_t1", after);
    text(p + "_sec", on ? s.secs : std::string());
    text(p + "_secw", on ? s.secs : std::string());
    cls(p, "has-secs", on);
    cls(p + "_secs", "gap-l", gapL);
    cls(p + "_secs", "gap-r", gapR);
  }
  text(p + "_sub", s.sub);
  text(p + "_timer", s.timer);
  text(p + "_counter", s.counter);
  text(p + "_hint", s.chips ? std::string() : s.hint);
  cls(p, "has-kind", !s.kind.empty());
  cls(p, "has-sub", !s.sub.empty());
  cls(p, "has-timer", !s.timer.empty());
  cls(p, "has-counter", !s.counter.empty());
  cls(p, "has-hint", !s.chips && !s.hint.empty());

  cls(p, "has-teams", s.hasTeams);
  for (int t = 0; t < 2; ++t) {
    const std::string side = t == 0 ? "A" : "B";
    text(p + "_t" + side, s.teamName[t]);
    for (int n = 0; n < 5; ++n) {
      const std::string d = p + "_d" + side + std::to_string(n);
      cls(d, "on", s.hasTeams && n < s.teamReady[t]);
      cls(d, "gone", n >= s.teamDots[t]);
    }
  }

  cls(p, "mini", s.mini);
  const std::string fx = EnterOf(s, p);
  for (const char* f : kFx) cls(p, f, fx == f);
  const int secs = s.timer.empty() ? -1 : std::atoi(s.timer.c_str());
  cls(p, "no-wash", !s.wash);
  cls(p, "no-px", !s.pixels);
  cls(p, "blur", s.blur);
  cls(p, "urgent", secs >= 0 && secs <= 5 && s.timer.find_first_not_of("0123456789") == std::string::npos);
  cls(p, "has-lines", !s.lines.empty());
  for (size_t i = 0; i < 5; ++i) {
    const std::string r = p + "_n" + std::to_string(i);
    const std::string v = i < s.lines.size() ? s.lines[i].second : std::string();
    text(r + "_k", i < s.lines.size() ? s.lines[i].first : std::string());
    text(r + "_v", v);
    cls(r, "gone", i >= s.lines.size());
    cls(r + "_v", "cmd", !v.empty() && v[0] == '.');
  }

  cls(p, "has-confirm", s.hasConfirm);
  for (int t = 0; t < 2; ++t) {
    const std::string c = p + "_c" + std::to_string(t);
    text(c + "_team", s.confirmName[t]);
    text(c + "_state", s.confirmWord[s.confirmReady[t] ? 1 : 0]);
    cls(c, "ready", s.confirmReady[t]);
  }

  cls(p, "has-vs", s.hasVs);
  for (int t = 0; t < 2; ++t) {
    const std::string n = p + (t == 0 ? "_vsA" : "_vsB");
    text(n, s.vsName[t]);
    cls(n, "tc-ct", s.vsSide[t] == "ct");
    cls(n, "tc-t", s.vsSide[t] == "t");
  }

  // Mid-round the cursor never comes out: the buttons that run a typed command become chips.
  std::vector<std::pair<std::string, std::string>> cmds = s.cmds;
  if (s.chips) {
    for (const Button& b : s.buttons)
      if (cmds.size() < 3 && !b.cmd.empty() && b.cmd[0] == '.' && b.state != "off") cmds.emplace_back(b.label, b.cmd);
  }
  cls(p, "has-cmds", !cmds.empty());
  for (size_t i = 0; i < 3; ++i) {
    const std::string k = p + "_k" + std::to_string(i);
    text(k + "_l", i < cmds.size() ? cmds[i].first : std::string());
    text(k + "_c", i < cmds.size() ? cmds[i].second : std::string());
    const std::string after = i < s.cmdAfter.size() ? s.cmdAfter[i] : std::string();
    text(k + "_a", after);  // addon version 7 on
    cls(k + "_l", "gone", i < cmds.size() && cmds[i].first.empty());
    cls(k + "_a", "gone", after.empty());
    cls(k, "gone", i >= cmds.size());
  }

  const size_t nb = s.chips ? 0 : s.buttons.size();
  cls(p, "has-buttons", nb > 0);
  const int cols = s.cols > 0 ? s.cols : static_cast<int>(std::clamp<size_t>(nb, 1, 4));
  for (int c = 1; c <= 6; ++c) cls(p, "cols-" + std::to_string(c), c == cols);
  for (const char* bw : kWidths) cls(p, bw, std::string("bw-") + s.bw == bw);
  for (size_t i = 0; i < static_cast<size_t>(MaxButtonsOf(p)); ++i) {
    const std::string b = p + "_b" + std::to_string(i);
    const Button* btn = i < nb ? &s.buttons[i] : nullptr;
    text(b + "_l", btn ? btn->label : std::string());
    text(b + "_s", btn ? btn->sub : std::string());
    if (p != "ui_inv") text(b + "_n", btn ? btn->note : std::string());
    cls(b, "show", btn != nullptr);
    cls(b, "has-sub", btn && !btn->sub.empty());
    const std::string tone = btn ? "t-" + btn->tone : std::string();
    for (const char* t : kTones) cls(b, t, btn && btn->state != "off" && tone == t);
    cls(b, "picked", btn && btn->state == "picked");
    cls(b, "pulse", btn && btn->state == "pulse");
    cls(b, "off", btn && btn->state == "off");
    cls(b, "has-img", btn && !btn->img.empty());
    for (const char* m : kMarks) cls(b, std::string("mk-") + m, btn && HasMark(btn->marks, m));
  }

  // Tabs left of the buttons (`tab=`), and the large picture (`img=`).
  cls(p, "has-tabs", !s.chips && !s.tabs.empty());
  for (size_t i = 0; i < static_cast<size_t>(kMaxTabs); ++i) {
    const std::string g = p + "_g" + std::to_string(i);
    const Tab* tab = i < s.tabs.size() ? &s.tabs[i] : nullptr;
    text(g + "_l", tab ? tab->label : std::string());
    text(g + "_c", tab ? tab->count : std::string());
    cls(g, "show", tab != nullptr);
    cls(g, "on", tab && tab->on);
  }
  cls(p, "has-hero", !s.img.empty());

  // The drawer over the panel's right side (drawer.*).
  const Drawer& d = s.drawer;
  cls(p, "has-drawer", d.on());
  text(p + "_dkind", d.kind);
  text(p + "_dtitle", d.title);
  text(p + "_dsub", d.sub);
  text(p + "_dlabel", d.label);
  cls(p + "_dlabel", "gone", d.label.empty());
  text(p + "_dhint", d.hint);
  for (const char* m : kMarks) cls(p + "_dbar", std::string("mk-") + m, d.on() && HasMark(d.marks, m));
  // The cooldown bar: shown and draining while drawer.cd comes; full again once it stops.
  cls(p + "_dcd", "show", d.on() && d.cd > 0);
  cls(p + "_dcdfill", "run", d.on() && d.cd > 0);
  for (int n = 1; n <= 10; ++n) cls(p + "_dcdfill", "cd-" + std::to_string(n), d.on() && d.cd == n);
  text(p + "_dclose_l", d.closeLabel);
  cls(p + "_dclose", "show", d.on() && !d.closeLabel.empty());
  for (size_t i = 0; i < 3; ++i) {
    const std::string r = p + "_dn" + std::to_string(i);
    text(r + "_k", i < d.lines.size() ? d.lines[i].first : std::string());
    text(r + "_v", i < d.lines.size() ? d.lines[i].second : std::string());
    cls(r, "gone", i >= d.lines.size());
  }
  for (size_t i = 0; i < static_cast<size_t>(kMaxDrawerButtons); ++i) {
    const std::string b = p + "_d" + std::to_string(i);
    const Button* btn = i < d.buttons.size() ? &d.buttons[i] : nullptr;
    text(b + "_l", btn ? btn->label : std::string());
    text(b + "_s", btn ? btn->sub : std::string());   // addon version 25 on
    text(b + "_n", btn ? btn->note : std::string());
    cls(b, "show", btn != nullptr);
    cls(b, "has-note", btn && !btn->note.empty());
    const std::string tone = btn ? "t-" + btn->tone : std::string();
    for (const char* t : kTones) cls(b, t, btn && btn->state != "off" && tone == t);
    cls(b, "picked", btn && btn->state == "picked");
    cls(b, "off", btn && btn->state == "off");
  }

  cls(p, "has-close", !s.chips && s.hasClose);
  text(p + "_close_l", s.closeLabel);
  return w;
}

bool ParseButtonId(const std::string& id, std::string* panel, int* index) {
  for (const char* p : {"ui_card", "ui_mid", "ui_left", "ui_invd", "ui_inv", "ui_help"}) {
    const std::string pre = std::string(p) + "_";
    if (id.compare(0, pre.size(), pre) != 0) continue;
    const std::string rest = id.substr(pre.size());
    if (rest == "close") {
      *panel = p;
      *index = -1;
      return true;
    }
    if (rest == "dclose") {
      *panel = p;
      *index = kDrawerClose;
      return true;
    }
    if (rest.size() == 2 && rest[0] == 'd' && rest[1] >= '0' && rest[1] <= '9' && rest[1] - '0' < kMaxDrawerButtons) {
      *panel = p;
      *index = kDrawerIndex + (rest[1] - '0');
      return true;
    }
    if (rest.size() >= 2 && rest.size() <= 3 && rest[0] == 'g' &&
        rest.find_first_not_of("0123456789", 1) == std::string::npos) {
      const int i = std::atoi(rest.c_str() + 1);
      if (i >= MaxTabsOf(p)) return false;
      *panel = p;
      *index = kTabIndex + i;
      return true;
    }
    if (rest.size() >= 2 && rest.size() <= 3 && rest[0] == 'b' &&
        rest.find_first_not_of("0123456789", 1) == std::string::npos) {
      const int i = std::atoi(rest.c_str() + 1);
      if (i >= MaxButtonsOf(p)) return false;
      *panel = p;
      *index = i;
      return true;
    }
  }
  return false;
}

std::string RowBarOf(const Screen& s, const std::string& row) {
  const std::string pre = "ui_left_b";
  if (row == "ui_left_close") return "c" + std::to_string(std::min<size_t>(s.buttons.size(), static_cast<size_t>(kMaxButtons)));
  return row.compare(0, pre.size(), pre) == 0 ? "r" + row.substr(pre.size()) : std::string();
}

std::string EnterOf(const Screen& s, const std::string& p) {
  const std::string want = "fx-" + s.fx;
  for (const char* f : kFx)
    if (want == f) return want;
  const bool decision = s.mouse == Mouse::On && !s.buttons.empty() && !s.hasClose;
  if (s.mini) return "fx-pop";
  if (p == "ui_left") return "fx-slide-left";  // from its own edge, as the card does from the right: 28 px up went unseen
  if (p == "ui_inv") return "fx-fade";  // the inventory: a shorter way, 1% visible first (at_ui.css)
  if (p == "ui_help") return "fx-fade";
  if (p == "ui_invd") return "fx-none";
  if (p == "ui_card") return s.color == "ban" ? "fx-alert" : "fx-slide";
  return decision ? "fx-flip" : s.color == "ban" ? "fx-alert" : "fx-open";
}

const std::vector<std::string>& ExitClasses() {
  static const std::vector<std::string> k = {"out-fade", "out-close", "out-slide", "out-slide-left", "out-shrink",
                                             "out-drop", "out-rise", "out-flip", "out-none"};
  return k;
}

std::string ExitOf(const Screen& s, const std::string& p) {
  const std::string want = "out-" + s.exit;
  for (const auto& c : ExitClasses())
    if (want == c) return want;
  const std::string in = EnterOf(s, p);
  if (in == "fx-open") return "out-close";
  if (in == "fx-slide") return "out-slide";
  if (in == "fx-slide-left") return "out-slide-left";
  if (in == "fx-pop" || in == "fx-zoom") return "out-shrink";
  if (in == "fx-none") return "out-none";
  return "out-fade";
}

std::vector<std::pair<std::string, std::string>> Utilities(const Screen& s, const std::string& p) {
  std::vector<std::pair<std::string, std::string>> out;
  // The look (v5, 2026-12-11): black, AT orange, no corners, on every card, moment and menu. An
  // addon older than 19 has no `sharp` rules and keeps the v4 look. The inventory keeps its own.
  if (p == "ui_card" || p == "ui_mid" || p == "ui_left") out.emplace_back(p, "sharp");
  for (const auto& [part, c] : s.utils) {
    if (part.empty()) {
      out.emplace_back(p, c);
      continue;
    }
    for (const char* known : kParts)
      if (part == known) out.emplace_back(p + "_" + part, c);
  }
  // Pictures: each tile's on its image panel, the large one on <panel>_hero.
  if (!s.chips) {
    for (size_t i = 0; i < s.buttons.size() && i < static_cast<size_t>(MaxButtonsOf(p)); ++i)
      if (!s.buttons[i].img.empty()) out.emplace_back(p + "_b" + std::to_string(i) + "_img", s.buttons[i].img);
  }
  if (!s.img.empty()) out.emplace_back(p + "_hero", s.img);
  if (!s.drawer.img.empty()) out.emplace_back(p + "_dimg", s.drawer.img);
  return out;
}

}  // namespace hud
