#pragma once
// `ru config`: the settings an admin changed (csgo/readyup/config.json, server_config.h).
//   ru config                          every changed setting
//   ru config <name>                   one setting
//   ru config set <name> <value...>    change it (saved; the built-in default stays in the code)
//   ru config unset <name>             back to the built-in default
// <name> is a core / match key (dev_bots_ready) or <plugin>.<key> (tv.casters).
#include <string>
#include <vector>

namespace readyup {

// `args` = the words after `config`. Returns the reply lines.
std::vector<std::string> RunConfigCommand(const std::vector<std::string>& args);

}  // namespace readyup
