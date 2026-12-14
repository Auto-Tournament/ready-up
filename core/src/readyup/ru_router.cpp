#include "readyup/ru_router.h"

#include "readyup/admin_check.h"
#include "readyup/chat.h"
#include "readyup/client_print.h"
#include "readyup/config.h"
#include "readyup/config_command.h"
#include "readyup/features.h"
#include "readyup/license_status.h"
#include "readyup/logging.h"
#include "readyup/i18n.h"
#include "readyup/player_language.h"
#include "readyup/plugin_loader.h"
#include "readyup/ru_help_text.h"
#include "readyup/selftest.h"
#include "readyup/version.h"

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

extern const readyup::i18n::Locale kReadyUpLocales[];  // core/locales (readyup_embed_locales)
extern const size_t kReadyUpLocaleCount;

namespace {

static std::string Trim(std::string s) {
  auto is_ws = [](unsigned char c) { return std::isspace(c) != 0; };
  while (!s.empty() && is_ws(static_cast<unsigned char>(s.back()))) s.pop_back();
  size_t i = 0;
  while (i < s.size() && is_ws(static_cast<unsigned char>(s[i]))) ++i;
  if (i) s.erase(0, i);
  return s;
}

static std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

static std::vector<std::string> SplitWS(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (size_t i = 0; i < s.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (std::isspace(c) != 0) {
      if (!cur.empty()) {
        out.push_back(cur);
        cur.clear();
      }
      continue;
    }
    cur.push_back(static_cast<char>(c));
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

static bool ShouldProcess(uint64_t steamid64, const std::string& playerName, const std::string& text) {
  // Multiple interception paths can observe the same chat message (e.g. Host_Say detour
  // + in-process log listener). Keep a tiny short-lived cache to suppress duplicates.
  using Clock = std::chrono::steady_clock;
  static std::mutex mu;
  static std::deque<std::pair<Clock::time_point, std::string>> recent;

  const auto now = Clock::now();
  const auto ttl = std::chrono::milliseconds(400);

  {
    std::lock_guard<std::mutex> lock(mu);
    while (!recent.empty() && (now - recent.front().first) > ttl) recent.pop_front();
  }

  std::string key;
  key.reserve(text.size() + 48);
  if (steamid64 != 0) {
    key = std::to_string(steamid64);
  } else {
    key = playerName;
  }
  key.push_back('|');
  key += text;

  {
    std::lock_guard<std::mutex> lock(mu);
    for (const auto& it : recent) {
      if (it.second == key) return false;
    }
    recent.emplace_back(now, std::move(key));
    while (recent.size() > 32) recent.pop_front();
  }
  return true;
}

// The core's own player-facing text (core/locales).
const readyup::i18n::Catalog& CoreText() {
  static const readyup::i18n::Catalog c = [] {
    readyup::i18n::Catalog x;
    x.Load(kReadyUpLocales, kReadyUpLocaleCount);
    return x;
  }();
  return c;
}

// `.lang` (what the player gets now), `.lang <code|CS2 name>`, `.lang reset`.
void HandleLang(uint64_t steamid64, const std::vector<std::string>& parts, int slot) {
  namespace lang = readyup::lang;
  auto reply = [slot](const std::string& msg) {
    if (!readyup::SendToSlotChat(slot, msg.c_str())) readyup::SendToChat(msg.c_str());
  };
  if (steamid64 == 0) {
    readyup::PrintLine("lang: players choose their language in chat (.lang <code>); the server's: ru config set language <code>");
    return;
  }
  size_t n = 0;
  const lang::Language* all = lang::Languages(&n);
  std::string codes;
  for (size_t i = 0; i < n; ++i) codes += (i ? " " : "") + std::string(all[i].code);
  const std::string arg = parts.size() > 1 ? Lower(parts[1]) : "";
  const auto& t = CoreText();
  if (arg.empty()) {
    const char* code = lang::ForSteamId(steamid64);
    reply(t.Tr(code, "lang.current", {{"language", lang::Find(code)->native}, {"codes", codes}}));
    return;
  }
  if (arg == "reset" || arg == "auto") {
    lang::SetChosen(steamid64, nullptr);
    const char* code = lang::ForSteamId(steamid64);
    reply(t.Tr(code, "lang.reset", {{"language", lang::Find(code)->native}}));
    return;
  }
  const lang::Language* l = lang::Find(arg);
  if (!l) {
    reply(t.Tr(lang::ForSteamId(steamid64), "lang.unknown", {{"name", parts[1]}, {"codes", codes}}));
    return;
  }
  lang::SetChosen(steamid64, l);
  // On a platform server the site language comes back with the next match (SetFromPlugin).
  const char* key = lang::HasPluginLanguage(steamid64) ? "lang.set_temporary" : "lang.set";
  reply(t.Tr(l->code, key, {{"language", l->native}}));
}

}  // namespace

namespace readyup {

// Only `.ru` and `.lang` are the core's; player commands (.r, .pause, ...) belong to plugins (readyup-match).
// `.ruversion` / `.version` / `.reload_config` are the core's too: the same as `.ru version` /
// `.ru reload` (CoreChatAliasToRu, the old plugin's names).
bool IsCoreChatCommand(const std::string& firstToken) {
  return firstToken == ".ru" || firstToken == ".lang" || !CoreChatAliasToRu(firstToken).empty();
}

void RouteChatCommand(uint64_t steamid64, const std::string& playerName, const std::string& text, int slot) {
  const std::string t = Trim(text);
  Debug("ru: RouteChatCommand steamid64=%llu name=\"%s\" text=\"%s\"\n",
        static_cast<unsigned long long>(steamid64),
        playerName.c_str(),
        t.c_str());
  if (t.empty()) {
    DebugLine("ru: ignored (empty after trim)");
    return;
  }
  // Player chat needs a chat source and a way to answer; the console path always works.
  if (steamid64 != 0 && !FeatureEnabled(Feature::ChatCommands)) return;
  if (!ShouldProcess(steamid64, playerName, t)) {
    DebugLine("ru: ignored (dedupe)");
    return;
  }

  auto parts = SplitWS(t);
  if (parts.empty()) {
    DebugLine("ru: ignored (no parts)");
    return;
  }
  // `.ruversion` / `.version` = `.ru version`, `.reload_config` = `.ru reload` (arguments dropped).
  if (const std::string sub = CoreChatAliasToRu(parts[0]); !sub.empty()) parts = {".ru", sub};
  const std::string first = parts[0];
  if (Lower(first) == ".lang") {
    HandleLang(steamid64, parts, slot);
    return;
  }

  // Commands owned by a loaded plugin (never `.ru`). The plugin callback runs on the next
  // GameFrame, with the sender's slot when the ClientCommand hook saw the line.
  if (!IsCoreChatCommand(first) && plugins::TryDispatchChat(steamid64, playerName, t, slot)) {
    Debug("ru: \"%s\" queued for its plugin\n", first.c_str());
    return;
  }
  if (first != ".ru") {
    Debug("ru: ignored (not .ru or a plugin command) first=\"%s\"\n", first.c_str());
    return;
  }

  // Help, "not authorized" and "unknown command" go to the sender only when the slot is known.
  auto replyPrivate = [&](const std::string& msg) {
    if (!SendToSlotChat(slot, msg.c_str())) SendToChat(msg.c_str());
  };

  // `.ru` alone
  if (parts.size() == 1) {
    DebugLine("ru: cmd=.ru (version)");
    SendToChat((std::string("Ready Up ") + BuildVersion()).c_str());
    if (const std::string lic = license::PlayerLineIfShown(); !lic.empty()) SendToChat(lic.c_str());
    return;
  }

  const std::string cmd = Lower(parts[1]);
  Debug("ru: cmd=%s argc=%zu\n", cmd.c_str(), parts.size() > 2 ? parts.size() - 2 : 0u);

  // Default deny: a player's `.ru <sub>` is admin-only unless it is public (.ru version | help |
  // list, a few player commands of plugins; RuCommandPublic in ru_help_text.h). Checked here, before
  // the core's commands and before any plugin sees it; plugins keep their own admin checks too.
  // The server console / RCON (steamid64 0) may run everything.
  const bool senderIsAdmin = steamid64 == 0 || readyup::IsReadyUpAdmin(steamid64);
  if (!RuCommandAllowed(std::vector<std::string>(parts.begin() + 1, parts.end()), senderIsAdmin)) {
    Debug("ru: \".ru %s\" refused: not an admin (steamid64=%llu)\n", cmd.c_str(),
          static_cast<unsigned long long>(steamid64));
    replyPrivate("not authorized");
    return;
  }

  // `.ru <sub>` a plugin registered (register_ru_subcommand); runs on the next GameFrame.
  if (!plugins::IsCoreRuSubcommand(cmd) && plugins::TryDispatchRu(/*console=*/false, steamid64, playerName, t, slot)) {
    Debug("ru: \".ru %s\" queued for its plugin\n", cmd.c_str());
    return;
  }

  auto requireAdmin = [&]() -> bool {
    // Allow server console; otherwise require admin.
    if (steamid64 == 0) return true;
    if (!readyup::IsReadyUpAdmin(steamid64)) {
      replyPrivate("not authorized");
      return false;
    }
    return true;
  };

  if (cmd == "plugin" || cmd == "plugins") {
    if (!requireAdmin()) return;
    const std::vector<std::string> args(parts.begin() + 2, parts.end());
    plugins::HandlePluginCommand(args, /*replyToChat=*/steamid64 != 0, slot);
    return;
  }

  if (cmd == "version") {
    replyPrivate(std::string("Ready Up ") + BuildVersion());
    if (const std::string lic = license::PlayerLineIfShown(); !lic.empty()) replyPrivate(lic);
    return;
  }

  if (cmd == "license") {
    // The key's status (license id, warnings): admins only. Players never see "unlicensed";
    // with readyup_show_license 1 they get "Licensed to ..." from .help and .ru version.
    if (!requireAdmin()) return;
    for (const auto& l : license::StatusLines()) replyPrivate(l);
    return;
  }

  if (cmd == "help" || cmd == "list") {
    // `.ru help`: main commands. `.ru help <main>`: the core's own, or the plugin's (forwarded as
    // `.ru <main> help`, answered by the plugin).
    if (cmd == "help" && parts.size() >= 3) {
      const std::string main = Lower(parts[2]);
      const auto lines = CoreRuSubHelpLines(main);
      for (const auto& l : lines) replyPrivate(l);
      if (!lines.empty()) return;
      if (!plugins::IsCoreRuSubcommand(main) &&
          plugins::TryDispatchRu(/*console=*/false, steamid64, playerName, ".ru " + main + " help", slot)) {
        return;
      }
      replyPrivate(RuUnknownCommandReply(main));
      return;
    }
    // `.ru help` / `.ru list`: everything for admins, only what they can run for other players.
    const auto mains = plugins::PluginRuSubcommands();
    for (const auto& l : senderIsAdmin ? RuMainHelpLines(mains) : RuPublicHelpLines(mains)) replyPrivate(l);
    return;
  }

  if (cmd == "selftest") {
    if (!requireAdmin()) return;
    // Full report to the server console; the summary (+ failing items) to chat.
    const SelftestResult r = RunSelftest(/*printToConsole=*/true);
    if (steamid64 != 0) {
      constexpr size_t kMaxChatLines = 6;
      for (size_t i = 0; i < r.failures.size(); ++i) {
        if (i == kMaxChatLines) {
          SendToChat(("Ready Up selftest: ... " + std::to_string(r.failures.size() - i) + " more (see console)").c_str());
          break;
        }
        SendToChat(("Ready Up selftest FAIL: " + r.failures[i]).c_str());
      }
      SendToChat(("Ready Up " + r.summary).c_str());
    }
    return;
  }

  if (cmd == "config") {
    if (!requireAdmin()) return;
    for (const auto& l : RunConfigCommand(std::vector<std::string>(parts.begin() + 2, parts.end()))) replyPrivate(l);
    return;
  }

  if (cmd == "reload") {
    // Allow server console; otherwise require admin.
    if (steamid64 != 0 && !readyup::IsReadyUpAdmin(steamid64)) {
      SendToChat("Reload: not authorized");
      return;
    }

    std::string err;
    if (!ReloadCfg(&err)) {
      SendToChat((std::string("Reload: failed: ") + (err.empty() ? "unknown" : err)).c_str());
      return;
    }
    SendToChat("Ready Up: cfg reloaded.");
    license::LogOnReload();
    return;
  }

  // `.ru <cmd> ...` reaches a chat command a plugin owns (`.ru fleet status` -> `.fleet status`);
  // the plugin does its own admin check.
  if (steamid64 != 0 && !IsCoreChatCommand("." + cmd)) {
    std::string rest = "." + cmd;
    for (size_t i = 2; i < parts.size(); ++i) rest += " " + parts[i];
    if (plugins::TryDispatchChat(steamid64, playerName, rest, slot)) return;
  }

  Debug("ru: unknown subcommand \"%s\"\n", cmd.c_str());
  if (steamid64 != 0) replyPrivate(RuUnknownCommandReply(cmd));
}

}  // namespace readyup

