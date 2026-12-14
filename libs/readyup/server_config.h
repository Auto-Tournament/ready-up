#pragma once
// The settings an admin or the platform changed: csgo/readyup/config.json. Every default is built
// into the code; this file holds only the changes, so there are no cfg files to edit or ship.
//
//   {"version": 1,
//    "settings": {"dev_bots_ready": "1", "language": "de"},   core + match keys
//    "plugins":  {"tv": {"casters": "7656..."}}}              each plugin's own keys
//
// Set with `ru config set [<plugin>.]<key> <value>` (core), read by the core, the match plugin
// and every plugin's config_get. Values are strings. Engine-free: plugins compile this file.
#include <map>
#include <optional>
#include <string>

namespace readyup::server_config {

using Values = std::map<std::string, std::string>;

struct Doc {
  Values settings;                        // core + match keys
  std::map<std::string, Values> plugins;  // plugin name -> its keys
};

// <csgo>/readyup/config.json; "" when csgo is "".
std::string PathFor(const std::string& csgoDir);

// The file as it is on disk now (re-read only when its mtime changed). Missing = empty.
Doc Load(const std::string& path);
// One value without copying the file: plugin "" = the top-level settings. False = not set.
bool Get(const std::string& path, const std::string& plugin, const std::string& key, std::string* out);
// Nanosecond mtime of the file (0 = missing): "reload when it changed".
long long Stamp(const std::string& path);

// plugin "" = the top-level settings. nullopt removes the key (and an empty plugin section).
// Read-modify-write under the file's lock.
bool Set(const std::string& path, const std::string& plugin, const std::string& key,
         const std::optional<std::string>& value, std::string* err);

// [a-z0-9_], 1..64 bytes.
bool ValidKey(const std::string& key);
// [a-z0-9_-], 1..64 bytes (plugin names).
bool ValidPlugin(const std::string& plugin);
// No control bytes, at most 8192 bytes.
bool ValidValue(const std::string& value);

}  // namespace readyup::server_config
