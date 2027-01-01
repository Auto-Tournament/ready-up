// Engine-free screen specs for the clickable HUD (at_ui.xml; hud_plugin.cpp; ctest `hud_screen`).
//
// Callers describe a whole screen as `key=value` lines (readyup.hud.v1 `screen`, hud_iface.h):
//
//   id=pick                      the screen's identity: a new id plays the leave / enter animation,
//                                the same id updates in place (countdowns, ready dots)
//   where=mid                    card (right, above the weapons) | mid (centre of the lower half) |
//                                left (menus: a list, rows chosen with W S, held with E; a close row) |
//                                chip (no card: the hold chip above the AT logo says the first
//                                button and the counter, holding E presses it; color=live: green)
//   color=live                   acc (default) | live | warn | ban | muted | ct | t
//   kind=You won the knife       small coloured label above the title
//   title=Which side do you want?
//   secs=5s                      centre only: this part of the title in the screen's colour (a countdown)
//   tick=1                       secs flashes white and ticks (a sound) each time it changes
//   sub=Match starts (5)         grey line under the title
//   timer=20                     top right
//   counter=1 / 3 used           bottom right
//   hint=Press B to click        small grey line at the bottom
//   teams=CT|3|5|T|2|5           two teams: name | ready | dots (0-5)
//   confirm=Team A|1|Team B|0|READY|NOT READY   two chips: name | 1 or 0, then what those two say
//   vs=Team A|ct|Team B|t        two team names around "vs", each in its side's colour (ct | t | none)
//   cmd=Timeout|.tac             a typed command chip, up to 3
//   line=Format|Best of 3        an info row, up to 5: label | value (a value starting with . is boxed)
//   size=mini                    card only: a one-line pill (kind, team dots, the first button)
//   enter=flip (or fx=)          how it enters: open (unfold + flash) | flip (decisions) | alert (red
//                                flash) | slide | slide-left | pop (overshoot) | zoom | fade | rise |
//                                drop | none.
//                                Default: card slide, mini pop, centre: a decision flips, red alerts,
//                                the rest opens. Any fx works on either panel.
//   exit=close                   how it leaves: fade | close | slide | slide-left | shrink | drop |
//                                rise | flip | none. Default follows the entrance (open closes,
//                                slide slides back, pop shrinks, the rest fade).
//   wash=0 pixels=0 blur=1       turn off the colour wash, the breathing pixels; blur=1 blurs the
//                                game behind (off by default: CS2 drew it top left, the panel's
//                                size, and it blacked out the sky, 2026-12-11)
//   cls=edge glass-3 at-top      utilities on the panel (hud/styles/at_ui.css, "Tailwind for CS2")
//   cls.title=text-2xl tc-live   utilities on one part: brand kind title sub hint timer counter
//                                teams confirm lines cmds buttons close flow b0..b7
//   btn=CT|ct||.ct               a button, up to 24 (kMaxButtons; 120 in where=inv): label | tone | state | command [| sub
//                                [| img [| marks]]]
//                                tone: green ct t warn danger ghost; state: picked | off | pulse | (none)
//                                (pulse: the one button waiting for this player breathes)
//                                img: a picture class (at_skins.css `sk-…`): the button becomes a tile,
//                                the picture on top, label and sub under it
//                                marks: space-separated: ct t (side chips), r-consumer r-industrial
//                                r-milspec r-restricted r-classified r-covert r-gold (a rarity line)
//                                note (8th): a tile's third line (the wear), beside its chips
//   where=inv / where=invd       the inventory's own panels (at_ui ui_inv: tabs, a grid of tiles,
//                                a footer; ui_invd: the item beside the dimmed grid). Same keys.
//   where=help                   the help book (at_ui ui_help): topics left (tab=, up to 24; without a
//                                command it is a heading), a page right (title, p=, line= up to 24,
//                                cls=words: the value is a sentence,
//                                line=k|v|quiet: a grey value). The cursor is out, both sides scroll.
//   p=Everyone gets a knife.     a paragraph on the page, up to 24 (where=help only)
//   tab=Rifles|8|.skins tab rifles|1  a tab left of the buttons, up to 10: label | count | command | 1 = on
//   img=sk-1a2b3c4d              a large picture above the kind (a picture class, as btn img)
//   drawer.title=AWP | Asiimov   a drawer over the panel's right side (ui_inv): the panel stays, dimmed,
//                                behind it. drawer.img= drawer.kind= drawer.sub= drawer.label= drawer.hint=
//                                drawer.line=k|v (up to 3), drawer.btn= (up to 6, as btn), drawer.close=label|cmd,
//                                (a button with a note is a row: label, sub, and the note at its right end)
//                                drawer.marks=r-covert: the rarity beside the kind (as btn marks)
//                                drawer.cd=5: a bar under the buttons, drained over 5 s on the client
//                                (1-10; send it on every redraw of the cooldown, leave it out after).
//                                Clicks: <panel>_d0.. -> index kDrawerIndex + n, <panel>_dclose -> kDrawerClose
//   cols=2                       buttons per row (default: the number of buttons, at most 4)
//   bw=m                         button width: s m l xl (default m); tile: rows of picture tiles
//   close=Close|                 a close / back button: label | command (empty = just hide)
//   mouse=on                     off (default) | b (cursor while the buy menu is open) | on
//   chips=1                      mid-round: buttons are drawn as typed commands, never a cursor
//
// Unknown keys are ignored, so callers can add keys before the plugin knows them.
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace hud {

// Button slots per panel in at_ui.xml (hud/tools/gen_ui.py).
constexpr int kMaxButtons = 24;
// The inventory's grid (where=inv) scrolls: up to this many tiles (ui_inv_b0..b119).
constexpr int kMaxTiles = 120;
// The button slots panel `p` has.
inline int MaxButtonsOf(const std::string& p) { return p == "ui_inv" ? kMaxTiles : kMaxButtons; }
// Tabs per panel (`tab=`), ids <panel>_g0..g9; clicks come back as index kTabIndex + n.
constexpr int kMaxTabs = 10;
constexpr int kTabIndex = 100;
// The help book (where=help): topics, paragraphs and rows.
constexpr int kMaxHelp = 24;
inline int MaxTabsOf(const std::string& p) { return p == "ui_help" ? kMaxHelp : kMaxTabs; }
// The drawer (drawer.*): its buttons <panel>_d0..d5 click as kDrawerIndex + n, its close as kDrawerClose.
constexpr int kMaxDrawerButtons = 6;
constexpr int kDrawerIndex = 200;
constexpr int kDrawerClose = 199;


enum class Mouse { Off, B, On };

struct Button {
  std::string label, tone, state, cmd, sub, img, marks, note;
};
struct Drawer {
  std::string img, kind, title, sub, label, hint, closeLabel, closeCmd, marks;
  int cd = 0;  // drawer.cd: a cooldown bar draining over this many seconds (0 = none)
  std::vector<std::pair<std::string, std::string>> lines;
  std::vector<Button> buttons;
  bool on() const { return !title.empty(); }
};
struct Tab {
  std::string label, count, cmd;
  bool on = false;
};

struct Screen {
  std::string id, where = "mid", color, kind, title, sub, timer, counter, hint;
  std::string secs;   // `secs=`: the part of the title that counts down
  bool tick = false;  // `tick=1`
  bool hasTeams = false;
  std::string teamName[2];
  int teamReady[2] = {0, 0}, teamDots[2] = {5, 5};
  bool hasConfirm = false;
  std::string confirmName[2];
  std::string confirmWord[2] = {"WAITING", "READY"};  // not yet, done
  bool hasVs = false;
  std::string vsName[2], vsSide[2];  // vsSide: "ct", "t" or empty
  bool confirmReady[2] = {false, false};
  std::vector<std::pair<std::string, std::string>> cmds;  // label, command
  std::vector<std::string> cmdAfter;  // text after cmds[i]'s box ("Type [.menu] to pause ...")
  std::vector<std::pair<std::string, std::string>> lines;  // label, value
  bool mini = false;
  std::string fx;    // enter; empty: picked from the screen (RenderScreen)
  std::string exit;  // empty: follows the entrance (ExitOf)
  std::vector<std::pair<std::string, std::string>> utils;  // (part, "" = the panel; utility class)
  bool wash = true, pixels = true, blur = false;
  std::vector<Button> buttons;
  std::vector<Tab> tabs;
  std::vector<std::string> paras;  // `p=`
  std::vector<bool> quiet;         // per line: a grey value (where=help)
  std::string img;  // `img=`: the large picture's class
  Drawer drawer;    // `drawer.*`
  int cols = 0;
  std::string bw = "m";
  bool hasClose = false;
  std::string closeLabel, closeCmd;
  Mouse mouse = Mouse::Off;
  bool chips = false;
  bool hold = false;  // `hold=1`: holding Use presses the first button (hud.so HoldAction)
  bool noHold = false;  // `hold=0`: no hold chip at all, not even Close (retakes' banners and pill)
  bool holdLow = false;  // `hold=low`: as hold=1, with the chip down above the AT logo (Ready up, 2026-12-11)
  bool noCloseRow = false;  // `closerow=0`: a where=left list without its close row (a choice that must be made)

  bool empty() const { return title.empty() && kind.empty(); }
};

Screen ParseScreen(const std::string& spec);

// What stays of the match's screen `s` while a menu is open beside it: a message in the middle
// (countdown, pause, vote), and a question that must be answered (the knife side pick, closerow=0),
// which moves there. Empty: nothing stays. Its buttons are typed commands: E belongs to the list.
Screen BesideMenu(Screen s, const std::string& menu = {});  // menu: the panel it is beside
// A card on the right with nothing to press: it can sit beside another screen (hud_iface.h `note`).
bool IsNoteCard(const Screen& s);

// `s` was a countdown in its last second: what comes after it starts now (a start that was called
// off leaves with more on the clock).
bool CountedDown(const Screen& s);

// One write onto the layout: a dialog variable "text" (isText) or a class on a panel.
struct Write {
  std::string panel, name, value;
  bool isText = false;
  bool on = false;
};

// Every text and class of panel `p` ("ui_card" or "ui_mid") for screen `s`, except "on". Writes
// the full set each time (unused slots off), so a caller that dedupes only sends what changed.
std::vector<Write> RenderScreen(const Screen& s, const std::string& p);

// The panel a button id belongs to and the button's index: "ui_mid_b3" -> ("ui_mid", 3); the close
// button -> index -1; a tab "ui_mid_g2" -> kTabIndex + 2. False when the id is not one of ours.
bool ParseButtonId(const std::string& id, std::string* panel, int* index);

// The spec's utilities as (element id, class) for panel `p`: cls= on the panel, cls.<part>= on
// that part. Names are [a-z0-9-] only; unknown parts are dropped.
std::vector<std::pair<std::string, std::string>> Utilities(const Screen& s, const std::string& p);

// The enter class RenderScreen picks ("fx-open" ...) and the exit class to leave with ("out-close" ...).
std::string EnterOf(const Screen& s, const std::string& p);
// The class that puts the list's highlight (ui_left_bar) on `row` (ui_left_b<n> or ui_left_close); "" = no row.
std::string RowBarOf(const Screen& s, const std::string& row);
std::string ExitOf(const Screen& s, const std::string& p);

// Every exit class, to clear them when the next screen comes in.
const std::vector<std::string>& ExitClasses();

}  // namespace hud
