#include "readyup/config.h"

#include "readyup/chat_colors.h"
#include "readyup/logging.h"
#include "readyup/path.h"
#include "readyup/server_config.h"

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

namespace readyup {
namespace {

struct CfgState {
  std::mutex mu;
  ReadyUpCfg cfg;
  bool loaded = false;
  // Runtime chat prefix (SetChatPrefixOverride; expanded); survives ReloadCfg.
  std::string chatPrefixOverride;
};

CfgState& State() {
  static CfgState st;
  return st;
}

static std::string CfgPath() { return server_config::PathFor(GetCsgoDirFromModuleDir()); }

bool ParseBool(const std::string& v, bool defaultValue) {
  if (v.empty()) return defaultValue;
  const char c = v[0];
  if (c == '0' || c == 'n' || c == 'N' || c == 'f' || c == 'F') return false;
  if (c == '1' || c == 'y' || c == 'Y' || c == 't' || c == 'T') return true;
  return defaultValue;
}

int ParseInt(const std::string& v, int defaultValue) {
  if (v.empty()) return defaultValue;
  const long long x = std::strtoll(v.c_str(), nullptr, 10);
  if (x <= 0 || x > 65535) return defaultValue;
  return static_cast<int>(x);
}

std::string ExpandChatColorTokens(std::string s) {
  struct Tok {
    const char* token;
    char value;
  };
  static constexpr Tok kToks[] = {
      {"<Default>", ChatColors::Default},
      {"<White>", ChatColors::White},
      {"<DarkRed>", ChatColors::DarkRed},
      {"<Green>", ChatColors::Green},
      {"<LightYellow>", ChatColors::LightYellow},
      {"<LightBlue>", ChatColors::LightBlue},
      {"<Olive>", ChatColors::Olive},
      {"<Lime>", ChatColors::Lime},
      {"<Red>", ChatColors::Red},
      {"<LightPurple>", ChatColors::LightPurple},
      {"<Purple>", ChatColors::Purple},
      {"<Grey>", ChatColors::Grey},
      {"<Yellow>", ChatColors::Yellow},
      {"<Gold>", ChatColors::Gold},
      {"<Silver>", ChatColors::Silver},
      {"<Blue>", ChatColors::Blue},
      {"<DarkBlue>", ChatColors::DarkBlue},
      {"<BlueGrey>", ChatColors::BlueGrey},
      {"<Magenta>", ChatColors::Magenta},
      {"<LightRed>", ChatColors::LightRed},
      {"<Orange>", ChatColors::Orange},
  };

  for (const auto& t : kToks) {
    const std::string needle = t.token;
    size_t pos = 0;
    while ((pos = s.find(needle, pos)) != std::string::npos) {
      s.replace(pos, needle.size(), std::string(1, t.value));
      pos += 1;
    }
  }
  return s;
}

ReadyUpCfg DefaultCfg() {
  ReadyUpCfg c;
  // "[Ready Up]" in light red, the chat colour closest to the Auto Tournament orange, like the
  // important lines' star (Sivert, 2026-11-24; was rainbow letters).
  c.chat_prefix = std::string(1, ChatColors::LightRed) + "[Ready Up]" + std::string(1, ChatColors::Default);
  return c;
}

bool LoadCfgFromDisk(ReadyUpCfg* out, std::string* err, bool allowMissing) {
  if (!out) return false;
  *out = DefaultCfg();

  const std::string path = CfgPath();
  if (path.empty()) {
    if (err) *err = "csgo dir not resolved (cannot locate readyup/config.json)";
    return false;
  }
  (void)allowMissing;  // a missing config.json is an empty one: every default is built in

  // (Match keys in the same section are read by plugins/match.)
  for (const auto& [key, val] : server_config::Load(path).settings) {
    if (key == "debug") out->debug = ParseBool(val, out->debug);
    else if (key == "dev") out->dev = ParseBool(val, out->dev);
    else if (key == "banner") out->banner = ParseBool(val, out->banner);
    else if (key == "chat_debug") out->chat_debug = ParseBool(val, out->chat_debug);
    else if (key == "chat_prefix") out->chat_prefix = ExpandChatColorTokens(val);
    else if (key == "consume_ru_chat") out->consume_ru_chat = ParseBool(val, out->consume_ru_chat);
    else if (key == "status_http_enabled") out->status_http_enabled = ParseBool(val, out->status_http_enabled);
    else if (key == "status_http_bind") out->status_http_bind = val;
    else if (key == "status_http_port") out->status_http_port = ParseInt(val, out->status_http_port);
    else if (key == "perf_warn_ms") out->perf_warn_ms = ParseInt(val, out->perf_warn_ms);
    else if (key == "perf_gap_warn_ms") out->perf_gap_warn_ms = ParseInt(val, out->perf_gap_warn_ms);
    else if (key == "status_http_token") out->status_http_token = val;
    else if (key == "status_http_metrics") out->status_http_metrics = ParseBool(val, out->status_http_metrics);
    else if (key == "language") out->language = val;
  }
  return true;
}

void EnsureLoadedLocked(CfgState& st) {
  if (st.loaded) return;
  std::string ignored;
  ReadyUpCfg tmp;
  (void)LoadCfgFromDisk(&tmp, &ignored, /*allowMissing=*/true);
  st.cfg = std::move(tmp);
  st.loaded = true;
}

}  // namespace

ReadyUpCfg Cfg() {
  auto& st = State();
  std::lock_guard<std::mutex> lock(st.mu);
  EnsureLoadedLocked(st);
  return st.cfg;
}

bool ReloadCfg(std::string* err) {
  ReadyUpCfg tmp;
  std::string localErr;
  const bool ok = LoadCfgFromDisk(&tmp, &localErr, /*allowMissing=*/false);
  if (!ok) {
    if (err) *err = localErr;
    return false;
  }

  auto& st = State();
  std::lock_guard<std::mutex> lock(st.mu);
  st.cfg = std::move(tmp);
  st.loaded = true;
  if (err) err->clear();
  return true;
}

bool DebugEnabled() {
  const char* v = std::getenv("READYUP_DEBUG");
  if (!v || !*v) return Cfg().debug;
  return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
}

bool DevEnabled() {
  const char* v = std::getenv("READYUP_DEV");
  if (!v || !*v) return Cfg().dev;
  return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
}

bool BannerEnabled() {
  const char* v = std::getenv("READYUP_BANNER");
  if (!v || !*v) return Cfg().banner;
  return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
}

bool ChatDebugEnabled() {
  // Only mirror logs to chat when debug is enabled (guard against accidental spam).
  if (!DebugEnabled()) return false;

  const char* v = std::getenv("READYUP_CHAT_DEBUG");
  if (!v || !*v) return Cfg().chat_debug;
  return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
}

bool SetChatPrefixOverride(const std::string& tokenText) {
  if (tokenText.size() > 64) return false;
  for (unsigned char ch : tokenText) {
    if (ch < 0x20 || ch == 0x7f) return false;
  }
  auto& st = State();
  std::lock_guard<std::mutex> lock(st.mu);
  st.chatPrefixOverride = tokenText.empty() ? std::string() : ExpandChatColorTokens(tokenText);
  return true;
}

std::string ChatPrefix() {
  {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mu);
    if (!st.chatPrefixOverride.empty()) return st.chatPrefixOverride;
  }
  auto c = Cfg();
  if (c.chat_prefix.empty()) c.chat_prefix = DefaultCfg().chat_prefix;
  return c.chat_prefix;
}

bool ConsumeRuChat() {
  return Cfg().consume_ru_chat;
}

}  // namespace readyup
