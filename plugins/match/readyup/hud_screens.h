#pragma once

// The clickable Panorama HUD (hud.so, readyup.hud.v1 `screen`; the Auto Tournament HUD addon's
// at_ui.xml) for the match flow. Design: canvas "Auto Tournament HUD kit", page Buttons (v2).
//
// ReadyHudTick (ready_hud.cpp) builds each player's base screen (warmup card, knife side pick,
// pauses) as a spec and hands them all to HudScreensRun once a tick. On top of the base screen
// come, in this order:
//   - a menu the player opened with .menu: the admin menu for admins (pause, replay a round,
//     change map, end match with a confirm), help for everyone else. 30 s, or until a click.
//     (.help belongs to essentials when it is loaded, so there it stays the chat list.)
//   - a vote that concerns the player: their team's surrender vote (.gg), the other team's
//     round replay request (.stop).
// Each button stands for a chat command and runs as if the player typed it (ru_api
// run_chat_command), so the buttons and the typed commands never drift apart. Mid-round no screen
// takes the cursor: hud.so draws the buttons as typed commands (spec chips=1).

#include "readyup/i18n.h"

#include <cstdint>
#include <functional>
#include <string>

namespace readyup {

struct HumanIdentity;

// True when the clickable HUD draws the match screens: config.json hud_screens (default on), and
// hud.so is loaded with `screen` and can draw on this CS2 build. Off: the center-HTML panels.
bool HudScreensOn();
// The player turned the custom HUD off (.hud off, or the platform's player setting; hud.so keeps
// it, ru_hud_v1 1.4 player_off). They get the centre panel and the chat lines instead.
bool HudOffFor(uint64_t steamid64);
// What the HUD says, in chat for the players who turned it off (when the HUD is on for the rest).
void ChatHudOff(const std::string& key, const i18n::Args& args = {});
// A chat line for everyone when the HUD doesn't show it (hudShows false), else only for the players
// who turned the HUD off (.hud off): chat is their whole ready-up UI.
void ChatUnlessHud(bool hudShows, const std::string& key, const i18n::Args& args = {});

// A live round is running (not freeze time, not paused): nothing may take the cursor.
bool HudMidRound();

// hud.so's "HUD out of date" pill (plugins/hud/hud_addon.h) only in warmup, idle and practice: from
// the knife round to the next map's warmup (and in modes another plugin runs) it sets class `hold`
// on #ui_ver, and hud.so leaves the pill off. Once a tick, game thread.
void HudOutdatedHoldTick();
// Warmup: every 60 s a chat tip that .menu has pause, admin and forfeit (tip.menu).
void WarmupMenuTipTick();

// Halftime: "All chat on" under the scoreboard while CS2 lets both teams hear each other, "All chat
// off" for a few seconds once the next half begins (half_talk.h). Players without the HUD get a chat
// line. Once a tick, game thread, before HudScreensRun.
void HalfTalkTick();
// The note is up, or about to say "off": another notice at the half start waits that long.
double HalfTalkSeconds();

// One tick: shows every connected human their screen (menu, vote, else baseFor(h); "" = none)
// and hides it for players who left. Game thread.
void HudScreensRun(const std::function<std::string(const HumanIdentity&)>& baseFor);

// `.menu` (and `.help` when essentials does not own it): opens "help" or "admin" (admins only)
// for this player. False when it can't be shown (HUD off, mid-round, practice or another
// plugin's mode): answer in chat instead.
// Shows `spec` to `slot` instead of the base screen for `seconds` (menus and votes stay on top).
// A card re-sent every frame keeps it up. Thread-safe.
// The builder form makes the spec in the viewer's language, each tick: it follows a .lang change.
using HudSpecBuild = std::function<std::string(const std::string& lang)>;
void HudScreensNotice(int slot, const std::string& spec, double seconds);
void HudScreensNotice(int slot, HudSpecBuild build, double seconds);
// The same for everyone (csTeam 0), or one CS side (2 T, 3 CT). A player's own notice wins.
// Thread-safe.
void HudScreensNoticeAll(const std::string& spec, double seconds, int csTeam = 0);
void HudScreensNoticeAll(HudSpecBuild build, double seconds, int csTeam = 0);

// Placement rule (Sivert, 2026-10-27): what must not block the view (personal, small, may come
// mid-round: damage, a pending pause, "no timeouts left", admin replies and messages) goes on the
// side card (where=card), with the warmup ready card; the big moments, which come while the game
// is stopped anyway (halftime, overtime, round restored, sides chosen, unpausing, match end), go
// in the centre.

// Stop answering hud.so's `.menu` (plugin unload). Game thread.
void HudScreensUninstall();

bool HudScreensOpenMenu(int slot, uint64_t steamid64, const std::string& which);

// A spec value: no line breaks, no '|' (it separates button fields).
std::string HudSpecText(const std::string& s);
// A notice card: `head` ("id=...\n"), then kind and title (and sub) from locales/, per language.
HudSpecBuild NoticeSpec(std::string head, std::string kindKey, std::string titleKey, std::string subKey = {},
                        i18n::Args args = {});

}  // namespace readyup
