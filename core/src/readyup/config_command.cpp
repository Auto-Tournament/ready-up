#include "readyup/config_command.h"

#include "readyup/config.h"
#include "readyup/path.h"
#include "readyup/server_config.h"

#include <cctype>

namespace readyup {
namespace {

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

const std::string& Path() {
  static const std::string p = server_config::PathFor(GetCsgoDirFromModuleDir());
  return p;
}

// Keys whose values are never printed.
bool Secret(const std::string& key) {
  return key.find("token") != std::string::npos || key.find("secret") != std::string::npos ||
         key.find("password") != std::string::npos || key == "key" ||
         (key.size() > 4 && key.compare(key.size() - 4, 4, "_key") == 0);
}

std::string Shown(const std::string& key, const std::string& value) {
  return Secret(key) ? std::string("(set, hidden)") : "\"" + value + "\"";
}

// "tv.casters" -> {"tv", "casters"}; "welcome" -> {"", "welcome"}.
bool SplitName(const std::string& name, std::string* plugin, std::string* key) {
  const auto dot = name.find('.');
  *plugin = dot == std::string::npos ? std::string() : name.substr(0, dot);
  *key = dot == std::string::npos ? name : name.substr(dot + 1);
  return server_config::ValidKey(*key) && (plugin->empty() || server_config::ValidPlugin(*plugin));
}

std::string FullName(const std::string& plugin, const std::string& key) {
  return plugin.empty() ? key : plugin + "." + key;
}

}  // namespace

std::vector<std::string> RunConfigCommand(const std::vector<std::string>& args) {
  const auto doc = server_config::Load(Path());
  if (args.empty()) {
    std::vector<std::string> out;
    for (const auto& [k, v] : doc.settings) out.push_back("config: " + k + " = " + Shown(k, v));
    for (const auto& [p, vals] : doc.plugins) {
      for (const auto& [k, v] : vals) out.push_back("config: " + FullName(p, k) + " = " + Shown(k, v));
    }
    if (out.empty()) out.push_back("config: nothing changed, every setting is at its built-in default");
    out.push_back("config: ru config set <name> <value> | ru config unset <name> (name: key or <plugin>.<key>)");
    return out;
  }

  const std::string verb = Lower(args[0]);
  if (verb == "set" || verb == "unset") {
    std::string plugin, key;
    if (args.size() < 2 || !SplitName(Lower(args[1]), &plugin, &key)) {
      return {"config: usage: ru config set <name> <value> | ru config unset <name> (name: key or <plugin>.<key>)"};
    }
    std::optional<std::string> value;
    if (verb == "set") {
      if (args.size() < 3) return {"config: usage: ru config set <name> <value>"};
      std::string v;
      for (size_t i = 2; i < args.size(); ++i) v += (i > 2 ? " " : "") + args[i];
      if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) v = v.substr(1, v.size() - 2);
      value = v;
    }
    std::string err;
    if (!server_config::Set(Path(), plugin, key, value, &err)) return {"config: not saved: " + err};
    if (plugin.empty()) (void)ReloadCfg(nullptr);  // the core's keys; match re-reads by itself
    const std::string name = FullName(plugin, key);
    std::vector<std::string> out = {value ? "config: " + name + " = " + Shown(key, *value)
                                          : "config: " + name + " is back to its built-in default"};
    if (!plugin.empty()) out.push_back("config: `ru plugin reload " + plugin + "` if the plugin reads it only when it loads");
    return out;
  }

  std::string plugin, key;
  if (!SplitName(Lower(args[0]), &plugin, &key)) return {"config: unknown command; ru config set|unset <name> ..."};
  std::string v;
  if (!server_config::Get(Path(), plugin, key, &v)) return {"config: " + FullName(plugin, key) + " is not set (built-in default)"};
  return {"config: " + FullName(plugin, key) + " = " + Shown(key, v)};
}

}  // namespace readyup
