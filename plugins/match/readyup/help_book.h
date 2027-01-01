// The help book (`.help`): its topics and pages as a HUD spec (hud_screen.h where=help), from plain
// facts about the match and the server. Engine-free; ctest `match_help_book`. hud_screens.cpp fills
// the facts and sends the spec; the texts are the `book.*` and `menu.*` keys.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace readyup {

struct HelpFacts {
  // What is going on, for the "Happening right now" mark and the page the book opens on.
  enum class Now { Nothing, Warmup, Knife, Halftime, Overtime, TechPause, Timeout, Left };
  Now now = Now::Nothing;
  bool match = false;  // a loaded match (not a scrim)
  std::string teams, maps, mapOf, score;  // "" = no row
  int numMaps = 1;
  int maxRounds = 24;
  bool autoStart = false;
  // This server.
  bool esports = false, skins = false, knife = true, damageReport = true, giveUp = false, replay = false;
  // Rules.
  bool forceReady = true;
  int knifePickSeconds = 60;
  bool overtime = true;
  int overtimeRounds = 6;  // both halves
  int maxOvertimes = -1;   // -1: until someone wins
  bool damageTiebreak = false;
  bool pauseOnLeave = false;
  int leavePauseSeconds = 0;    // 0: no limit
  int forfeitSeconds = 0;       // 0: never
  std::string techCommand = ".p";
  int techPauses = 0;           // 0: no limit
  int techPauseSeconds = 300;   // 0: no limit
  int techBudgetSeconds = 0;    // all of a team's pauses on a map together; 0: no such limit
  bool bothTeamsUnpause = true;
  int timeouts = -1, timeoutSeconds = -1;  // -1: not known here, no row
  int adminCallSeconds = 60;
  int giveUpBehind = 8, giveUpPercent = 80;
  int stopSeconds = 30;
  bool stopNoDamage = false;
  std::vector<std::string> rulebook;  // the organizer's rules; empty: no page
  bool admin = false;                 // the reader
};

using HelpText = std::function<std::string(const char* key, const std::vector<std::pair<std::string, std::string>>& args)>;

// The page the book opens on: what is going on, else the front page.
std::string HelpTopicFor(const HelpFacts& f);
// The book open on `topic` (an unknown or hidden one: the front page). Clicks: "#menu book:<topic>".
std::string HelpBookSpec(const HelpFacts& f, const std::string& topic, const HelpText& tr);

}  // namespace readyup
