// The Auto Tournament HUD addon's version (Workshop 3827905393, repo hud/).
//
// Bump it with every addon publish. hud/tools/gen_ui.py reads it from this line and writes the
// matching rules into hud/styles/at_ui.css; the ctest `hud_addon` fails when the two disagree.
//
// How players learn their addon is old: at_ui has a notice (#ui_ver) that is visible unless its
// CSS knows the version class the server puts on it. hud.so always sets `v-<kAddonVersion>`;
// each addon hides the notice for its own version and every older one. So an addon older than
// the server keeps the notice up, in the player's language, and a newer addon stays quiet.
// Addons published before version 1 have no notice at all.
#pragma once

namespace hud {
constexpr int kAddonVersion = 43;  // 43: the help book is taller and lower and covers nothing. 42: the list has one highlight that slides, panels answer at once. 41: every panel moves in, not only out; the hold chip fades in and out where it is. 40: the scoreboard hides only what would cover it. 39: .skins and .help rise in and sink out. 38: the buy menu hides everything but the damage card and the hold chip. 37: scrollbars you can see, "HUD out of date" shows where to click on the site. 36: readable over bright ground: one lighter grey, outlines for not ready, CT and T on worn skins. 35: the pause time left large under the title. 34: pictures of the knives without a finish. 33: the help book (ui_help), the leaderboard at the top, above the chat, its facts on one row. 32: skins menu tiles in the side's colour, the menu list left of the middle message, the leaderboard solid, a place under the halftime scoreboard. 31: no hover sounds, a sound when the match goes live. 30: sounds (CS2's own), the seconds of a countdown flash, the see-through background on the skins menu too. 29: the logo's circle in the same dark as the cards. 28: one background on every card, a bit see-through. 27: no grey outline around the cards. 26: the inventory solid (it showed the game through). 25: the inventory calmer: a row per side and Equip on both, CT / T tags on the tiles, close in the corner, fades in and out. 24: tag pill text 17 px; list tags on team rows readable (.t on the chosen row). 23: only typed commands in mono on card rows. 22: label pills in bold sans 15 (mono 13 drew thin). 21: cards 1:1 with the canvas (side card left, list, chip count ui_hold_c, damage card), kill rows orange-edged; 20: hold chip `low` (Ready up sits above the logo), kill skull on the damage card; 19: the sharp look for retakes (cls=sharp), team classes on the dots (18: dimmed damage rows; 17: damage card with Tab)
}  // namespace hud
