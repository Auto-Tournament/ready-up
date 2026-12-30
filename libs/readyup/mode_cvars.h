// The cvars a plugin's mode changes (movement, retakes, practice's home map), put back to what the
// server had when the mode ends or the plugin unloads (ctest `mode_cvars`).
//
// The first Set of a cvar reads its value with ru_api cvar_query (1.11), queued right before the
// new value, so the answer is the one from before the mode. Later Sets (every map start, every
// round) keep that first value. Nothing is kept across an unload: Restore runs in it, and a reloaded
// plugin reads the server's own values again. A restarted server never had the mode's values.
//
// Game thread only. The object must live as long as the plugin (a static): answers come later.
#pragma once

#include "readyup/plugin_api.h"

#include <cstddef>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace readyup {

class ModeCvars {
 public:
  // Sends "<cvar> <value>". A command without a value ("mp_warmup_end") is only sent.
  void Set(const ru_api* api, const std::string& line) {
    const size_t sp = line.find(' ');
    const std::string name = line.substr(0, sp);
    const bool first = sp != std::string::npos && originals_.emplace(name, std::nullopt).second;
    if (first && RU_API_HAS(api, cvar_query) && api->cvar_query) {
      (void)api->cvar_query(api->self, name.c_str(), &OnValue, this);
    }
    // Not sent (no command buffer yet): nothing changed, so the next Set reads it again.
    if (api->server_command(api->self, line.c_str()) != 1 && first) originals_.erase(name);
  }

  // Every changed cvar goes back. One whose value was never read gets its line in `defaults`
  // ("<cvar> <value>"), or stays when there is none.
  void Restore(const ru_api* api, const std::vector<std::string>& defaults = {}) {
    for (const auto& kv : originals_) {
      std::string line;
      if (kv.second) {
        line = kv.first + " \"" + *kv.second + "\"";
      } else {
        for (const auto& d : defaults) {
          if (d.compare(0, kv.first.size() + 1, kv.first + " ") == 0) line = d;
        }
      }
      if (!line.empty()) (void)api->server_command(api->self, line.c_str());
    }
    originals_.clear();
  }

  // Something is changed and not restored yet.
  bool Changed() const { return !originals_.empty(); }

 private:
  static void OnValue(void* user, const char* name, const char* value) {
    if (!name || !value || std::strchr(value, '"')) return;  // unknown cvar, or not quotable
    auto& originals = static_cast<ModeCvars*>(user)->originals_;
    const auto it = originals.find(name);
    if (it != originals.end() && !it->second) it->second = value;
  }

  std::map<std::string, std::optional<std::string>> originals_;  // cvar -> its value, once read
};

}  // namespace readyup
