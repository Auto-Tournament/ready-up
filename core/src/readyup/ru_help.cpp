#include "readyup/ru_help.h"

#include "readyup/logging.h"
#include "readyup/plugin_loader.h"
#include "readyup/version.h"

namespace readyup {

void PrintRuHelp() {
  static constexpr const char* kBanner = R"(
 ______     ______     ______     _____     __  __        __  __     ______  
╱╲  == ╲   ╱╲  ___╲   ╱╲  __ ╲   ╱╲  __─.  ╱╲ ╲_╲ ╲      ╱╲ ╲╱╲ ╲   ╱╲  == ╲ 
╲ ╲  __<   ╲ ╲  __╲   ╲ ╲  __ ╲  ╲ ╲ ╲╱╲ ╲ ╲ ╲____ ╲     ╲ ╲ ╲_╲ ╲  ╲ ╲  _─╱ 
 ╲ ╲_╲ ╲_╲  ╲ ╲_____╲  ╲ ╲_╲ ╲_╲  ╲ ╲____─  ╲╱╲_____╲     ╲ ╲_____╲  ╲ ╲_╲   
  ╲╱_╱ ╱_╱   ╲╱_____╱   ╲╱_╱╲╱_╱   ╲╱____╱   ╲╱_____╱      ╲╱_____╱   ╲╱_╱   
)";

  // PrintRaw formats into a 2048-byte buffer; keep each call well below that.
  PrintRaw("%s\n", kBanner);
  PrintRaw(
      "\n"
      "[ReadyUp] build: %s\n"
      "Author: Sivert Gullberg Hansen\n"
      "Repo:   github.com/Auto-Tournament/ready-up\n"
      "\n"
      "Core console / RCON commands:\n"
      "  - ru / ru help / ru list  (prints this help)\n"
      "  - ru help <command>       (the subcommands of a main command, e.g. ru help match)\n"
      "  - ru version\n"
      "  - ru config               (settings changed from their defaults; ru config set|unset <name> ...)\n"
      "  - ru reload               (re-read the settings, readyup/config.json)\n"
      "  - ru selftest             (engine surface, hooks, schema, events, plugins, features; PASS/FAIL)\n"
      "  - ru status_http          (local status endpoint address + counters)\n"
      "  - ru plugin list\n"
      "  - ru plugin load|unload|reload <name>   (csgo/readyup/plugins/<name>.so; until a restart)\n"
      "  - ru plugin enable|disable <name>       (load / unload and remember it: readyup/plugins/plugins.json)\n"
      "\n"
      "Chat: every .ru command is admin-only, except .ru, .ru version, .ru help, .ru list\n"
      "(and .ru dm top|status|hud); other players get \"not authorized\". Console / RCON: all.\n"
      "\n"
      "The match flow (ready-up, scrims, knife, pauses, practice, `ru match load`, webhooks, demos)\n"
      "is the match plugin (plugins/match, match.so); its main commands are listed below when it is\n"
      "loaded (`ru help <command>` for their subcommands).\n",
      BuildVersion());
  const auto subs = plugins::PluginRuSubcommands();
  if (!subs.empty()) {
    PrintRaw("\nPlugin main commands (ru <command> <sub> / .ru <command> <sub>):\n");
    for (const auto& s : subs) PrintRaw("  - ru %s\n", s.c_str());
  }
  const auto cmds = plugins::PluginCommandSummary();
  if (!cmds.empty()) {
    PrintRaw("\nPlugin chat / console commands:\n");
    for (const auto& c : cmds) PrintRaw("  - %s\n", c.c_str());
  }
}

}  // namespace readyup
