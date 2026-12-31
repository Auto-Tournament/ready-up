// readyup-fleet (fleet.so): the link between a Ready Up server and the Auto Tournament platform
// (docs/FLEET.md). Step 1 of the build order: enrollment, credentials, one outbound WebSocket with
// hello/welcome, seq/ack, ping, reconnect with backoff, resume from a disk spool, and the offline
// timer hook. Match control (assign/cmd/events) arrives in later steps through the
// "readyup.fleet.v1" interface (core/include/readyup/fleet_iface.h).
//
// Config: the fleet section of readyup/config.json:
//   url=https://tournament.example.com   platform base URL; unset = standalone (the plugin idles)
//   enroll_code=RUE-XXXX-XXXX-XXXX-XXXX  one-time code from the UI (Add server)
//   enroll_key=rfk_...                   fleet enrollment key (csm / containers), reusable
//   insecure=0                           1 allows plain http:// / ws:// to any host (the token travels
//                                        unencrypted; prefer https). Old name: insecure_dev
//   ca_file=                             extra CA bundle (private CA)
//   pin_sha256=                          optional SPKI pin (base64 sha256)
//   offline_pause_minutes=3              offline timer (D12); 0 disables it (the platform's
//                                        server.config offline_pause_minutes wins while it sets it)
//   spool_max_msgs=50000  spool_max_mb=64
//   demo_keep_hours=24                   streamed demos: delete the local .dem this long after the
//                                        platform confirmed the whole file; 0 = keep them
//   demo_chunk_kb=128  demo_window_kb=1024   demo chunk size (4..512) and bytes in flight
//   public_addr=                         host[:port] players connect to (hello.host.public_addr);
//                                        unset = +net_public_adr / +ip / -ip from the command line,
//                                        else the net_public_adr / ip cvars, else left out (the
//                                        platform then uses the link's peer address)
//   enabled=1
//
// Demo streaming (FLEET.md §12.2, fleet_demo.h): the match plugin hands over the GOTV demos of
// platform matches (demo_stream_begin / _end); a streamer thread tails them and sends demo.chunk
// on the client's lowest-priority lane, resuming from the platform's demo.ack.
//
// Files (csgo/readyup/plugins/fleet/): install_id, credentials.json (0600), spool/, demos.json
// (0600: the demo streams, so a reload or restart resumes them),
// server-config.json (0600: server.config offline_pause_minutes and status_http.token, the two
// fields fleet.so applies itself; the match plugin applies the rest).
//
// Commands: `ru fleet status|enroll [url] <code|key> [--insecure]|reconnect` (console / RCON; also plain
// `fleet ...`), `.fleet status|reconnect` / `.ru fleet ...` (admins, chat).
#include "readyup/fleet_iface.h"
#include "readyup/hud_iface.h"
#include "readyup/playersettings_iface.h"
#include "readyup/license_checkin.h"
#include "readyup/mapvote_iface.h"
#include "readyup/match_iface.h"
#include "readyup/plugin_api.h"
#include "readyup/plugin_needs_iface.h"
#include "readyup/essentials_iface.h"
#include "readyup/practice_iface.h"
#include "readyup/selftest_iface.h"
#include "readyup/tv_iface.h"
#include "readyup/whitelist_iface.h"

#include "fleet_client.h"
#include "fleet_cmds.h"
#include "fleet_demo.h"
#include "fleet_json.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <condition_variable>
#include <cstddef>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifndef FLEET_VERSION
#define FLEET_VERSION "0.0.0-dev"
#endif

namespace {

using fleet::LinkState;

const ru_api* g_api = nullptr;

// Guards g_client / g_startError / g_configured for the any-thread entry points (interface,
// selftest). The client itself is thread-safe.
std::mutex g_mu;
std::shared_ptr<fleet::Client> g_client;
std::string g_startError;
bool g_configured = false;
std::atomic<uint64_t> g_instanceId{0};

struct Settings {
  bool enabled = true;
  std::string url, code, key, caFile, pin, publicAddr;
  bool insecureDev = false;
  int offlinePauseMinutes = 3;
  size_t spoolMaxMsgs = 50000;
  uint64_t spoolMaxBytes = 64ull << 20;
  int demoKeepHours = 24;
  int demoChunkKb = 128;
  int demoWindowKb = 1024;
};
Settings g_set;
int g_cfgOfflinePauseMinutes = 3;  // config.json's; g_set holds the effective value
fleet::ServerConfigLocal g_serverCfg;  // game thread
std::string g_dataDir;
fleet::HelloInfo g_hello;  // game thread
int64_t g_adminsRev = -1;  // game thread: set_admins_rev
std::vector<std::string> g_caps;

struct Handler {
  uint64_t id;
  std::string type;
  ru_fleet_msg_fn fn;
  void* user;
};
std::vector<Handler> g_handlers;  // game thread
uint64_t g_nextHandler = 1;
std::atomic<bool> g_drainPosted{false};

// Tick health and the offline timer (game thread).
double g_lastTickNow = 0.0, g_lastHousekeeping = 0.0;

// `say` with center_seconds on the Auto Tournament HUD (hud.so menu overlay "say"): a side card,
// out of the way (the match plugin's hud_screens.h placement rule), closed when its time is up.
std::map<int, double> g_sayUntil;  // slot -> when its card closes (game thread)
int g_saySeq = 0;

const ru_hud_v1* SayHud() {
  const auto* h = static_cast<const ru_hud_v1*>(g_api->get_interface(g_api->self, RU_HUD_IFACE_NAME, 1));
  if (!h || h->struct_size < offsetof(ru_hud_v1, menu) + sizeof(h->menu) || !h->menu) return nullptr;
  return h;
}

std::string SaySpecText(std::string s) {
  for (char& c : s) {
    if (c == '\n' || c == '\r' || c == '|') c = ' ';
  }
  return s;
}

void SayTick(double now) {
  if (g_sayUntil.empty()) return;
  const ru_hud_v1* h = SayHud();
  for (auto it = g_sayUntil.begin(); it != g_sayUntil.end();) {
    if (now < it->second) {
      ++it;
      continue;
    }
    if (h) h->menu(it->first, "say", "", nullptr, nullptr);
    it = g_sayUntil.erase(it);
  }
}
std::vector<float> g_frameMs;
size_t g_frameIdx = 0;
int64_t g_offlineFiredFor = -1;
// Core selftest (ru_api 1.11 selftest_summary): the SelftestPayload last sent as server.selftest
// (kept in the stash across `ru plugin reload fleet`) and when it was last read (game thread).
std::string g_selftestSent;
double g_lastSelftestPoll = 0.0;
// tv.so's GOTV state (readyup.tv.v1; docs/design/tv-plugin.md): the rev last read, the tvState last
// sent as server.tv and when.
uint64_t g_tvRev = 0;
std::string g_tvSent;
double g_tvSentAt = -1e9;

void Log(int level, const char* fmt, ...) RU_PRINTF(2, 3);
void Log(int level, const char* fmt, ...) {
  if (!g_api) return;
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  g_api->log(g_api->self, level, fleet::Redact(buf).c_str());
}

std::shared_ptr<fleet::Client> Client() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_client;
}

std::string Trim(std::string s) {
  auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '"'; };
  while (!s.empty() && ws(s.back())) s.pop_back();
  size_t i = 0;
  while (i < s.size() && ws(s[i])) ++i;
  return s.substr(i);
}

std::string Cfg(std::initializer_list<const char*> keys, const std::string& def = {}) {
  char buf[1024];
  for (const char* k : keys) {
    const int n = g_api->config_get(g_api->self, k, buf, sizeof(buf));
    if (n >= 0) return Trim(buf);
  }
  return def;
}

bool CfgBool(std::initializer_list<const char*> keys, bool def) {
  const std::string v = Cfg(keys);
  if (v.empty()) return def;
  const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(v[0])));
  return c == '1' || c == 'y' || c == 't' || c == 'o';
}

long CfgInt(std::initializer_list<const char*> keys, long def) {
  const std::string v = Cfg(keys);
  if (v.empty()) return def;
  char* end = nullptr;
  const long n = std::strtol(v.c_str(), &end, 10);
  return end && end != v.c_str() ? n : def;
}

void LoadSettings() {
  Settings s;
  s.enabled = CfgBool({"enabled", "fleet_enabled"}, true);
  s.url = Cfg({"url", "fleet_url"});
  s.code = Cfg({"enroll_code", "fleet_enroll_code", "code"});
  s.key = Cfg({"enroll_key", "fleet_enroll_key", "key"});
  s.insecureDev = CfgBool({"insecure", "fleet_insecure", "insecure_dev", "fleet_insecure_dev"}, false);
  s.caFile = Cfg({"ca_file", "fleet_ca_file"});
  s.pin = Cfg({"pin_sha256", "fleet_pin_sha256"});
  s.publicAddr = Cfg({"public_addr", "fleet_public_addr"});
  s.offlinePauseMinutes = static_cast<int>(CfgInt({"offline_pause_minutes", "fleet_offline_pause_minutes"}, 3));
  g_cfgOfflinePauseMinutes = s.offlinePauseMinutes;
  s.spoolMaxMsgs = static_cast<size_t>(std::max(100L, CfgInt({"spool_max_msgs"}, 50000)));
  s.spoolMaxBytes = static_cast<uint64_t>(std::max(1L, CfgInt({"spool_max_mb"}, 64))) << 20;
  s.demoKeepHours = static_cast<int>(std::max(0L, CfgInt({"demo_keep_hours", "fleet_demo_keep_hours"}, 24)));
  s.demoChunkKb = static_cast<int>(std::max(4L, std::min(512L, CfgInt({"demo_chunk_kb"}, 128))));
  s.demoWindowKb = static_cast<int>(std::max(64L, std::min(65536L, CfgInt({"demo_window_kb"}, 1024))));
  g_set = s;
}

// ---- environment facts for hello -----------------------------------------------------------

std::string CsgoDir() {
  // data_dir = .../csgo/readyup/plugins/fleet
  std::string d = g_dataDir;
  for (int i = 0; i < 3; ++i) {
    const size_t p = d.find_last_of('/');
    if (p == std::string::npos) return {};
    d = d.substr(0, p);
  }
  return d;
}

void ReadSteamInf(int64_t* build, std::string* patch) {
  std::string text;
  if (!fleet::ReadFile(CsgoDir() + "/steam.inf", &text, 1 << 16)) return;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) nl = text.size();
    std::string line = Trim(text.substr(pos, nl - pos));
    pos = nl + 1;
    if (line.rfind("ServerVersion=", 0) == 0) *build = std::atoll(line.c_str() + 14);
    else if (line.rfind("PatchVersion=", 0) == 0) *patch = line.substr(13);
  }
}

struct LaunchArgs {
  int gamePort = 27015;
  int tvPort = 0;
  std::string ip;            // -ip / +ip
  std::string netPublicAdr;  // +net_public_adr
  bool steamToken = false;   // +sv_setsteamaccount <token>: logs in with a Valve server token (GSLT)
};

LaunchArgs ReadLaunchArgs() {
  LaunchArgs out;
  std::string cmd;
  if (!fleet::ReadFile("/proc/self/cmdline", &cmd, 1 << 16)) return out;
  std::vector<std::string> args;
  size_t s = 0;
  for (size_t i = 0; i <= cmd.size(); ++i) {
    if (i == cmd.size() || cmd[i] == '\0') {
      if (i > s) args.push_back(cmd.substr(s, i - s));
      s = i + 1;
    }
  }
  for (size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == "-port" || args[i] == "+hostport") out.gamePort = std::atoi(args[i + 1].c_str());
    if (args[i] == "+tv_port" || args[i] == "-tv_port") out.tvPort = std::atoi(args[i + 1].c_str());
    if (args[i] == "-ip" || args[i] == "+ip") out.ip = args[i + 1];
    if (args[i] == "+net_public_adr" || args[i] == "-net_public_adr") out.netPublicAdr = args[i + 1];
    if (args[i] == "+sv_setsteamaccount" && !args[i + 1].empty() && args[i + 1][0] != '+' && args[i + 1][0] != '-') {
      out.steamToken = true;
    }
  }
  return out;
}

std::string BootId() {
  char buf[64] = {0};
  const int n = g_api->stash_get(g_api->self, "boot_id", buf, sizeof(buf) - 1);
  if (n > 0 && n < static_cast<int>(sizeof(buf))) return std::string(buf, static_cast<size_t>(n));
  const std::string id = fleet::NewUlid(fleet::NowMs());
  g_api->stash_put(g_api->self, "boot_id", id.data(), static_cast<uint32_t>(id.size()));
  return id;
}

int64_t ProcessStartMs() {
  char buf[32] = {0};
  const int n = g_api->stash_get(g_api->self, "started_ms", buf, sizeof(buf) - 1);
  if (n > 0) return std::atoll(buf);
  const std::string v = std::to_string(fleet::NowMs());
  g_api->stash_put(g_api->self, "started_ms", v.data(), static_cast<uint32_t>(v.size()));
  return fleet::NowMs();
}

// Plugins the core refused to load on this CS2 build (hello.plugins_disabled). Older cores do not
// provide the interface: nothing to report.
std::vector<std::pair<std::string, std::string>> PluginsDisabled() {
  std::vector<std::pair<std::string, std::string>> out;
  const auto* ni = static_cast<const ru_plugin_needs_iface_v1*>(
      g_api->get_interface(g_api->self, RU_PLUGIN_NEEDS_IFACE_NAME, RU_PLUGIN_NEEDS_IFACE_VERSION));
  if (!ni || ni->struct_size < sizeof(ru_plugin_needs_iface_v1) || !ni->disabled_json) return out;
  std::string buf(4096, '\0');
  const uint32_t n = ni->disabled_json(buf.data(), static_cast<uint32_t>(buf.size()));
  if (n >= buf.size()) {
    buf.assign(n + 1, '\0');
    ni->disabled_json(buf.data(), static_cast<uint32_t>(buf.size()));
  }
  buf.resize(std::min<size_t>(n, buf.size() - 1));
  fleet::json::Value v;
  if (!fleet::json::Parse(buf, &v) || !v.IsArr()) return out;
  for (const auto& e : v.a) {
    const auto* name = e.Get("name");
    const auto* reason = e.Get("reason");
    if (name && reason) out.emplace_back(name->AsStr(), reason->AsStr());
  }
  return out;
}

// The core's latest selftest as hello.selftest / server.selftest payload; "" before the first run
// or on a core without selftest_summary (older than 1.11).
std::string CoreSelftest() {
  if (!RU_API_HAS(g_api, selftest_summary) || !g_api->selftest_summary) return {};
  std::string buf(4096, '\0');
  int n = g_api->selftest_summary(g_api->self, buf.data(), static_cast<uint32_t>(buf.size()));
  if (n < 0) return {};
  if (static_cast<size_t>(n) >= buf.size()) {
    buf.assign(static_cast<size_t>(n) + 1, '\0');
    n = g_api->selftest_summary(g_api->self, buf.data(), static_cast<uint32_t>(buf.size()));
    if (n < 0) return {};
  }
  buf.resize(std::min(static_cast<size_t>(n), buf.size() - 1));
  return fleet::SelftestPayload(buf);
}

void BuildHello() {
  fleet::HelloInfo h;
  h.coreVersion = g_api->core_version ? g_api->core_version : "";
  char api[16];
  std::snprintf(api, sizeof(api), "%u.%u", RU_API_VERSION_MAJOR(g_api->api_version),
                RU_API_VERSION_MINOR(g_api->api_version));
  h.pluginApi = api;
  h.plugins = {{"fleet", FLEET_VERSION}};
  ReadSteamInf(&h.cs2Build, &h.cs2Patch);
  char host[256] = {0};
  if (gethostname(host, sizeof(host) - 1) == 0) h.hostname = host;
  const LaunchArgs la = ReadLaunchArgs();
  h.gamePort = la.gamePort;
  h.tvPort = la.tvPort;
  h.steamToken = la.steamToken;
  h.publicAddr = fleet::PickPublicAddr(g_set.publicAddr, {la.netPublicAdr, la.ip}, h.gamePort);
  h.capabilities = g_caps;
  h.bootId = BootId();
  h.startedMs = ProcessStartMs();
  h.adminsRev = g_adminsRev;
  h.pluginsDisabled = PluginsDisabled();
  // data_dir = .../csgo/readyup/plugins/fleet: its parent holds the plugins and plugins.json.
  if (const size_t slash = g_dataDir.find_last_of('/'); slash != std::string::npos && slash > 0) {
    h.pluginsDir = g_dataDir.substr(0, slash);
  }
  h.selftestJson = CoreSelftest();
  h.stateJson.clear();     // keep whatever publish_state set
  h.availability.clear();
  g_hello = h;
  g_tvRev = 0;  // hello.tv: read again on the next poll
}

// ---- handlers ------------------------------------------------------------------------------

// ---- demo streaming (fleet_demo.h) ------------------------------------------------------------

std::shared_ptr<fleet::demo::Streams> g_demos;  // set while a client runs; guarded by g_mu
std::thread g_demoThread;
std::mutex g_demoMu;
std::condition_variable g_demoCv;
bool g_demoStop = false;
bool g_demoKick = false;

std::shared_ptr<fleet::demo::Streams> Demos() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_demos;
}

void KickDemos() {
  {
    std::lock_guard<std::mutex> lk(g_demoMu);
    g_demoKick = true;
  }
  g_demoCv.notify_all();
}

// The streamer thread: file I/O and sends, never on the game thread.
void DemoLoop(std::shared_ptr<fleet::demo::Streams> demos) {
  demos->Load(fleet::NowMs());
  fleet::demo::Link link;
  link.online = [] {
    auto c = Client();
    return c && c->Status().state == LinkState::Online;
  };
  link.session = [] {
    auto c = Client();
    return c ? c->Status().sessions : 0u;
  };
  link.send = [](const std::string& type, const std::string& payload, int64_t epoch) {
    auto c = Client();
    std::string err;
    return c && c->Send(type, payload, epoch, false, &err);
  };
  link.sendBulk = [](const std::string& type, const std::string& payload, int64_t epoch) {
    auto c = Client();
    std::string err;
    return c && c->SendBulk(type, payload, epoch, &err);
  };
  for (;;) {
    {
      std::unique_lock<std::mutex> lk(g_demoMu);
      g_demoCv.wait_for(lk, std::chrono::milliseconds(250), [] { return g_demoStop || g_demoKick; });
      if (g_demoStop) break;
      g_demoKick = false;
    }
    try {
      demos->Tick(link, fleet::NowMs());
    } catch (...) {
      Log(RU_LOG_ERROR, "fleet: demo streamer: unexpected error");
    }
  }
  demos->Tick(fleet::demo::Link{}, fleet::NowMs());  // applies what is queued, saves (no sends)
}

void StartDemos() {
  if (g_demoThread.joinable()) return;  // already streaming for this client
  fleet::demo::Config dc;
  dc.chunkBytes = static_cast<int64_t>(g_set.demoChunkKb) * 1024;
  dc.windowBytes = static_cast<int64_t>(g_set.demoWindowKb) * 1024;
  dc.keepAfterStoredMs = static_cast<int64_t>(g_set.demoKeepHours) * 3600 * 1000;
  const ru_api* api = g_api;
  auto demos = std::make_shared<fleet::demo::Streams>(dc, g_dataDir.empty() ? std::string() : g_dataDir + "/demos.json",
                                                      [api](int level, const std::string& msg) {
                                                        if (level == 3 && !api->debug_enabled(api->self)) return;
                                                        api->log(api->self, level == 3 ? RU_LOG_DEBUG : level, msg.c_str());
                                                      });
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_demos = demos;
  }
  {
    std::lock_guard<std::mutex> lk(g_demoMu);
    g_demoStop = false;
    g_demoKick = false;
  }
  g_demoThread = std::thread(DemoLoop, demos);
}

void StopDemos() {
  {
    std::lock_guard<std::mutex> lk(g_demoMu);
    g_demoStop = true;
  }
  g_demoCv.notify_all();
  if (g_demoThread.joinable()) g_demoThread.join();
  std::lock_guard<std::mutex> lk(g_mu);
  g_demos.reset();
}

int IfDemoStreamBegin(const char* specJson) {
  auto demos = Demos();
  auto c = Client();
  if (!demos || !c || !specJson || !c->Status().enrolled) return 0;
  fleet::json::Value v;
  if (!fleet::json::Parse(specJson, &v) || !v.IsObj()) return 0;
  fleet::demo::Spec spec;
  auto str = [&](const char* k) { return v.Get(k) ? v.Get(k)->AsStr() : std::string(); };
  auto num = [&](const char* k, int64_t d) { return v.Get(k) ? v.Get(k)->AsInt(d) : d; };
  spec.matchId = str("match_id");
  spec.epoch = num("epoch", 0);
  spec.mapNumber = static_cast<int>(num("map_number", 1));
  spec.path = str("path");
  spec.startedAtMs = num("started_at", fleet::NowMs());
  const std::string id = demos->Begin(spec, fleet::NowMs());
  if (id.empty()) return 0;
  KickDemos();
  return 1;
}

int IfDemoStreamEnd(const char* path) {
  auto demos = Demos();
  if (!demos || !path || !*path) return 0;
  demos->End(path, fleet::NowMs());
  KickDemos();
  return 1;
}

// ---- server.config: the fields fleet.so applies itself (fleet_store.h ServerConfigLocal) ----

// Game thread. The effective offline timer and the core's status token. `why` is logged.
void ApplyServerConfigLocal(const char* why) {
  g_set.offlinePauseMinutes =
      g_serverCfg.offlinePauseMinutes >= 0 ? g_serverCfg.offlinePauseMinutes : g_cfgOfflinePauseMinutes;
  const char* token = "not set";
  if (g_api && RU_API_HAS(g_api, set_core_setting) && g_api->set_core_setting) {
    if (g_api->set_core_setting(g_api->self, "status_http_token", g_serverCfg.statusToken.c_str())) {
      token = g_serverCfg.statusToken.empty() ? "config.json / generated" : "from the platform";
    } else {
      token = "refused by the core";
    }
  } else if (!g_serverCfg.statusToken.empty()) {
    token = "not applied (core too old: ru_api 1.10 needed)";
  }
  Log(RU_LOG_INFO, "fleet: server.config (%s): offline_pause_minutes=%d%s, status token %s", why,
      g_set.offlinePauseMinutes, g_serverCfg.offlinePauseMinutes >= 0 ? " (platform)" : " (config.json)", token);
}

void OnServerConfig(const std::string& payload) {
  fleet::ServerConfigLocal c;
  std::string ignored;
  if (!fleet::ParseServerConfigLocal(payload, &c, &ignored)) return;  // the match plugin logs it
  if (!ignored.empty()) Log(RU_LOG_WARN, "fleet: server.config: ignored %s (out of range or wrong type)", ignored.c_str());
  g_serverCfg = c;
  std::string err;
  if (!g_dataDir.empty() && !fleet::SaveServerConfigLocal(g_dataDir + "/server-config.json", c, &err)) {
    Log(RU_LOG_WARN, "fleet: could not save server-config.json: %s", err.c_str());
  }
  ApplyServerConfigLocal("platform");
}

// The players' site language for Ready Up's text (match.defs.json $defs/language): on each
// player of match.assign's team1/team2 and on match.update's add_player and set_language ops. A player's own
// `.lang` still wins; no field leaves them on the server's language. Needs core API 1.19.
void SetLanguage(const fleet::json::Value& player) {
  const fleet::json::Value* sid = player.Get("steamid64");
  const fleet::json::Value* lang = player.Get("language");
  if (!sid || !lang || !lang->IsStr()) return;
  const uint64_t id = std::strtoull(sid->AsStr().c_str(), nullptr, 10);
  if (id && !g_api->set_player_language(g_api->self, id, lang->s.c_str()))
    Log(RU_LOG_INFO, "fleet: no table for language \"%s\"; English for that player", lang->s.c_str());
}

void OnPlayerLanguages(const std::string& type, const std::string& payload) {
  if (!RU_API_HAS(g_api, set_player_language) || !g_api->set_player_language) return;
  fleet::json::Value v;
  if (!fleet::json::Parse(payload, &v) || !v.IsObj()) return;
  if (type == "match.assign") {
    const fleet::json::Value* cfg = v.Get("config");
    for (const char* team : {"team1", "team2"}) {
      const fleet::json::Value* t = cfg ? cfg->Get(team) : nullptr;
      const fleet::json::Value* players = t ? t->Get("players") : nullptr;
      if (players && players->IsArr()) {
        for (const auto& p : players->a) SetLanguage(p);
      }
    }
    return;
  }
  const fleet::json::Value* ops = v.Get("ops");
  if (!ops || !ops->IsArr()) return;
  for (const auto& op : ops->a) {
    const fleet::json::Value* kind = op.IsObj() ? op.Get("op") : nullptr;
    if (kind && (kind->AsStr() == "add_player" || kind->AsStr() == "set_language")) SetLanguage(op);
  }
}

// ---- platform rating on the Tab scoreboard ----------------------------------------------------
// The platform's `rating` on each player of match.assign (and a joining player's add_player,
// match.defs.json $defs/rating) is shown as the CS Rating (Premier style) next to their name in
// Tab: CCSPlayerController m_iCompetitiveRankType 11, m_iCompetitiveRanking, and m_iCompetitiveWins from
// `rating_wins` (0 without one: CS2 shows the number at any wins, tested 2026-11-20).
// Written every tick: CS2 writes its own values back in between (a once-a-second write flickered,
// 2026-11-20); the controller is only marked changed when a value differs. A new match.assign
// replaces the list; match.unassign clears it (the values go back to CS2's own at the next write).
struct Rating {
  int32_t value = 0, wins = 0;
};
std::map<uint64_t, Rating> g_ratings;  // steamid64 -> rating; game thread only
constexpr int8_t kRatingRankType = 11;   // Premier: the number in its tier colour

void SetRating(const fleet::json::Value& player) {
  const fleet::json::Value* sid = player.Get("steamid64");
  const fleet::json::Value* rating = player.Get("rating");
  if (!sid || !rating || !rating->IsNum()) return;
  const uint64_t id = std::strtoull(sid->AsStr().c_str(), nullptr, 10);
  const int64_t r = rating->AsInt(-1);
  if (!id || r < 0 || r > 99999) return;
  const fleet::json::Value* wins = player.Get("rating_wins");
  const int64_t w = wins && wins->IsNum() ? wins->AsInt(0) : 0;
  g_ratings[id] = Rating{static_cast<int32_t>(r), static_cast<int32_t>(w < 0 ? 0 : w > 999999 ? 999999 : w)};
}

// ---- the platform's HUD choice per player --------------------------------------------------------
// `hud: false` on a player of match.assign (or an add_player op) turns the custom HUD off for them
// on hud.so (ru_hud_v1 1.4 set_player_off), as `.hud off` would; `hud: true` turns it back on. No
// field: the player's own choice stays.
void SetHudChoice(const fleet::json::Value& player) {
  const fleet::json::Value* sid = player.Get("steamid64");
  const fleet::json::Value* hud = player.Get("hud");
  if (!sid || !hud || hud->t != fleet::json::Value::T::Bool) return;
  const uint64_t id = std::strtoull(sid->AsStr().c_str(), nullptr, 10);
  if (!id) return;
  const auto* h = static_cast<const ru_hud_v1*>(g_api->get_interface(g_api->self, RU_HUD_IFACE_NAME, 1));
  if (!h || h->struct_size < offsetof(ru_hud_v1, set_player_off) + sizeof(h->set_player_off) || !h->set_player_off) return;
  h->set_player_off(id, hud->b ? 0 : 1);
}

// `read_config: false` on a player of match.assign (or add_player): they turned their CS2 config off on
// the platform, so playersettings does not read it (readyup.playersettings.v1); true reads it again.
void SetConfigChoice(const fleet::json::Value& player) {
  const fleet::json::Value* sid = player.Get("steamid64");
  const fleet::json::Value* read = player.Get("read_config");
  if (!sid || !read || read->t != fleet::json::Value::T::Bool) return;
  const uint64_t id = std::strtoull(sid->AsStr().c_str(), nullptr, 10);
  if (!id) return;
  const auto* ps =
      static_cast<const ru_playersettings_v1*>(g_api->get_interface(g_api->self, RU_PLAYERSETTINGS_IFACE_NAME, 1));
  if (!ps || ps->struct_size < offsetof(ru_playersettings_v1, set_player_off) + sizeof(ps->set_player_off) ||
      !ps->set_player_off)
    return;
  ps->set_player_off(id, read->b ? 0 : 1);
}

void OnPlayerHud(const std::string& type, const std::string& payload) {
  fleet::json::Value v;
  if (!fleet::json::Parse(payload, &v) || !v.IsObj()) return;
  if (type == "match.assign") {
    const fleet::json::Value* cfg = v.Get("config");
    for (const char* team : {"team1", "team2"}) {
      const fleet::json::Value* t = cfg ? cfg->Get(team) : nullptr;
      const fleet::json::Value* players = t ? t->Get("players") : nullptr;
      if (players && players->IsArr()) {
        for (const auto& p : players->a) {
          SetHudChoice(p);
          SetConfigChoice(p);
        }
      }
    }
    return;
  }
  const fleet::json::Value* ops = v.Get("ops");
  if (!ops || !ops->IsArr()) return;
  for (const auto& op : ops->a) {
    const fleet::json::Value* kind = op.IsObj() ? op.Get("op") : nullptr;
    if (kind && kind->AsStr() == "add_player") {
      SetHudChoice(op);
      SetConfigChoice(op);
    }
  }
}

// ---- the player's teammate colour --------------------------------------------------------------
// `color` on a player of match.assign (and add_player): the colour they picked on the platform (or
// their captain set), match.defs.json $defs/color. Written over CS2's own pick to
// CCSPlayerController::m_iCompTeammateColor (0 blue, 1 green, 2 yellow, 3 orange, 4 purple: checked in
// game on 2026-11-26; not CS:GO's cl_color order) every tick, like the rating: CS2 assigns colours on team joins and rounds. No
// field: CS2 picks. If CS2 renames the field, colours are off and nothing else is.
std::map<uint64_t, int32_t> g_colors;  // steamid64 -> colour index; game thread only

int32_t ColorIndex(const std::string& name) {
  static const char* names[] = {"blue", "green", "yellow", "orange", "purple"};  // m_iCompTeammateColor order
  for (int32_t i = 0; i < 5; ++i)
    if (name == names[i]) return i;
  return -1;
}

void SetColor(const fleet::json::Value& player) {
  const fleet::json::Value* sid = player.Get("steamid64");
  const fleet::json::Value* color = player.Get("color");
  if (!sid || !color) return;
  const uint64_t id = std::strtoull(sid->AsStr().c_str(), nullptr, 10);
  const int32_t index = ColorIndex(color->AsStr());
  if (id && index >= 0) g_colors[id] = index;
}

void OnPlayerColors(const std::string& type, const std::string& payload) {
  if (type == "match.unassign") {
    g_colors.clear();
    return;
  }
  fleet::json::Value v;
  if (!fleet::json::Parse(payload, &v) || !v.IsObj()) return;
  if (type == "match.assign") {
    g_colors.clear();
    const fleet::json::Value* cfg = v.Get("config");
    for (const char* team : {"team1", "team2"}) {
      const fleet::json::Value* tm = cfg ? cfg->Get(team) : nullptr;
      const fleet::json::Value* players = tm ? tm->Get("players") : nullptr;
      if (players && players->IsArr()) {
        for (const auto& pl : players->a) SetColor(pl);
      }
    }
    return;
  }
  const fleet::json::Value* ops = v.Get("ops");
  if (!ops || !ops->IsArr()) return;
  for (const auto& op : ops->a) {
    const fleet::json::Value* kind = op.IsObj() ? op.Get("op") : nullptr;
    if (kind && kind->AsStr() == "add_player") SetColor(op);
  }
}

void ColorTick() {
  if (g_colors.empty()) return;
  static int off = -2;
  if (off == -2) {
    off = g_api->schema_offset(g_api->self, "CCSPlayerController", "m_iCompTeammateColor");
    if (off < 0) Log(RU_LOG_WARN, "fleet: no CCSPlayerController::m_iCompTeammateColor; player colours off");
  }
  if (off < 0) return;
  for (int slot = 0; slot <= 63; ++slot) {
    ru_player p{};
    p.struct_size = sizeof(p);
    if (!g_api->get_player(g_api->self, slot, &p) || !p.connected || p.is_bot || !p.steamid64) continue;
    const auto it = g_colors.find(p.steamid64);
    if (it == g_colors.end()) continue;
    void* ctrl = g_api->entity_by_index(g_api->self, slot + 1);
    if (!ctrl) continue;
    auto* b = static_cast<uint8_t*>(ctrl);
    if (*reinterpret_cast<int32_t*>(b + off) == it->second) continue;
    std::memcpy(b + off, &it->second, sizeof(it->second));
    g_api->entity_mark_changed(g_api->self, ctrl);
  }
}

void OnPlayerRatings(const std::string& type, const std::string& payload) {
  if (type == "match.unassign") {
    g_ratings.clear();
    return;
  }
  fleet::json::Value v;
  if (!fleet::json::Parse(payload, &v) || !v.IsObj()) return;
  if (type == "match.assign") {
    g_ratings.clear();
    const fleet::json::Value* cfg = v.Get("config");
    for (const char* team : {"team1", "team2"}) {
      const fleet::json::Value* t = cfg ? cfg->Get(team) : nullptr;
      const fleet::json::Value* players = t ? t->Get("players") : nullptr;
      if (players && players->IsArr()) {
        for (const auto& p : players->a) SetRating(p);
      }
    }
    return;
  }
  const fleet::json::Value* ops = v.Get("ops");
  if (!ops || !ops->IsArr()) return;
  for (const auto& op : ops->a) {
    const fleet::json::Value* kind = op.IsObj() ? op.Get("op") : nullptr;
    if (kind && kind->AsStr() == "add_player") SetRating(op);
  }
}

void RatingTick() {
  if (g_ratings.empty()) return;
  static int offType = -2, offRank = -2, offWins = -2;
  if (offType == -2) {
    offType = g_api->schema_offset(g_api->self, "CCSPlayerController", "m_iCompetitiveRankType");
    offRank = g_api->schema_offset(g_api->self, "CCSPlayerController", "m_iCompetitiveRanking");
    offWins = g_api->schema_offset(g_api->self, "CCSPlayerController", "m_iCompetitiveWins");
    if (offType < 0 || offRank < 0) Log(RU_LOG_WARN, "fleet: no competitive rank fields; ratings not shown in Tab");
  }
  if (offType < 0 || offRank < 0) return;
  for (int slot = 0; slot <= 63; ++slot) {
    ru_player p{};
    p.struct_size = sizeof(p);
    if (!g_api->get_player(g_api->self, slot, &p) || !p.connected || p.is_bot || !p.steamid64) continue;
    const auto it = g_ratings.find(p.steamid64);
    if (it == g_ratings.end()) continue;
    void* ctrl = g_api->entity_by_index(g_api->self, slot + 1);
    if (!ctrl) continue;
    auto* b = static_cast<uint8_t*>(ctrl);
    const int32_t value = it->second.value, wins = it->second.wins;
    if (*reinterpret_cast<int8_t*>(b + offType) == kRatingRankType && *reinterpret_cast<int32_t*>(b + offRank) == value &&
        (offWins < 0 || *reinterpret_cast<int32_t*>(b + offWins) == wins))
      continue;
    std::memcpy(b + offType, &kRatingRankType, sizeof(kRatingRankType));
    std::memcpy(b + offRank, &value, sizeof(value));
    if (offWins >= 0) std::memcpy(b + offWins, &wins, sizeof(wins));
    g_api->entity_mark_changed(g_api->self, ctrl);
  }
}

void UpdateHandledTypes() {
  std::set<std::string> types;
  types.insert("server.config");  // fleet.so applies part of it itself (OnServerConfig)
  types.insert("demo.ack");       // demo streaming (fleet_demo.h)
  types.insert("cmd");            // fleet.so's own commands, or "unsupported" without a handler (HandleCmd)
  types.insert("server.drain");   // availability without the match plugin (HandleDrain)
  types.insert("server.undrain");
  bool all = false;
  for (const auto& h : g_handlers) {
    if (h.type == "*") all = true;
    else types.insert(h.type);
  }
  if (auto c = Client()) c->SetHandledTypes(std::move(types), all);
}

void Dispatch(const std::string& type, const ru_fleet_msg& msg) {
  std::vector<uint64_t> ids;
  for (const auto& h : g_handlers) {
    if (h.type == "*" || h.type == type) ids.push_back(h.id);
  }
  for (uint64_t id : ids) {
    auto it = std::find_if(g_handlers.begin(), g_handlers.end(), [id](const Handler& h) { return h.id == id; });
    if (it == g_handlers.end()) continue;  // unregistered by an earlier handler
    const Handler h = *it;
    try {
      h.fn(h.user, &msg);
    } catch (...) {
      Log(RU_LOG_ERROR, "fleet: a handler for %s threw", type.c_str());
    }
  }
}

bool HasHandler(const std::string& type) {
  return std::any_of(g_handlers.begin(), g_handlers.end(),
                     [&](const Handler& h) { return h.type == "*" || h.type == type; });
}

const fleet::json::Value* Member(const fleet::json::Value& v, const char* key) {
  const fleet::json::Value* m = v.Get(key);
  return m && !m->IsNull() ? m : nullptr;
}
std::string MemberStr(const fleet::json::Value& v, const char* key, const std::string& def = {}) {
  const fleet::json::Value* m = Member(v, key);
  return m && m->IsStr() ? m->s : def;
}

// ---- tv.so (readyup.tv.v1) --------------------------------------------------------------------

const ru_tv_v1* TvIface() {
  const auto* tv = static_cast<const ru_tv_v1*>(g_api->get_interface(g_api->self, RU_TV_IFACE_NAME, RU_TV_IFACE_VERSION));
  if (!tv || tv->struct_size < offsetof(ru_tv_v1, tv_set) + sizeof(tv->tv_set) || !tv->state_rev || !tv->state_json) return nullptr;
  return tv;
}

std::string TvStateJson(const ru_tv_v1* tv) {
  std::string buf(2048, '\0');
  int n = tv->state_json(buf.data(), static_cast<uint32_t>(buf.size()));
  if (n < 0) return {};
  if (static_cast<size_t>(n) >= buf.size()) {
    if (n > 65536) return {};
    buf.assign(static_cast<size_t>(n) + 1, '\0');
    n = tv->state_json(buf.data(), static_cast<uint32_t>(buf.size()));
    if (n < 0) return {};
  }
  buf.resize(std::min(static_cast<size_t>(n), buf.size() - 1));
  fleet::json::Value v;
  return fleet::json::Parse(buf, &v) && v.IsObj() ? buf : std::string();
}

// hello.tv / state.snapshot.tv carry the latest tvState; server.tv (reliable) goes out when it
// changed, at most every 5 s and only while online (a reconnect's hello carries the latest).
void PollTv(fleet::Client& c, double now) {
  const ru_tv_v1* tv = TvIface();
  if (!tv) {
    g_tvRev = 0;
    if (!g_hello.tvJson.empty()) {
      g_hello.tvJson.clear();
      c.SetHelloInfo(g_hello);
    }
    return;
  }
  const uint64_t rev = tv->state_rev();
  if (rev != g_tvRev) {
    g_tvRev = rev;
    const std::string j = TvStateJson(tv);
    if (j != g_hello.tvJson) {
      g_hello.tvJson = j;
      c.SetHelloInfo(g_hello);
    }
  }
  if (g_hello.tvJson.empty() || g_hello.tvJson == g_tvSent || now - g_tvSentAt < 5.0) return;
  if (c.Status().state != LinkState::Online) return;
  std::string err;
  if (!c.Send("server.tv", g_hello.tvJson, 0, true, &err)) {
    Log(RU_LOG_WARN, "fleet: server.tv not queued: %s", err.c_str());
    return;
  }
  g_tvSent = g_hello.tvJson;
  g_tvSentAt = now;
}

// ---- cmd: the commands fleet.so runs itself (fleet_cmds.h) --------------------------------------

fleet::cmds::Result RunOwnedCmd(const std::string& name, const fleet::json::Value& args) {
  using namespace fleet::cmds;
  std::string err;
  if (name == "plugins.set") {
    // The core's `ru plugin enable|disable <name>` (remembered in plugins.json); they run on the
    // next frames, after this reply. Disabling match leaves a server for practice / deathmatch.
    std::vector<std::string> on, off;
    if (!ParsePluginsSet(args, &on, &off, &err)) return Rejected("bad_args", err);
    for (const auto& n : off) {
      if (!g_api->server_command(g_api->self, ("ru plugin disable " + n).c_str())) return Failed("engine", "the command could not be queued");
    }
    for (const auto& n : on) {
      if (!g_api->server_command(g_api->self, ("ru plugin enable " + n).c_str())) return Failed("engine", "the command could not be queued");
    }
    Log(RU_LOG_INFO, "fleet: plugins.set: enable [%zu] disable [%zu]", on.size(), off.size());
    return Ok();
  }
  if (name == "whitelist.set") {
    bool enabled = false;
    std::vector<uint64_t> ids;
    if (!ParseWhitelistSet(args, &enabled, &ids, &err)) return Rejected("bad_args", err);
    const auto* w = static_cast<const ru_whitelist_v1*>(g_api->get_interface(g_api->self, RU_WHITELIST_IFACE_NAME, 1));
    if (!w || !w->set) return Rejected("unsupported", "the whitelist plugin (whitelist.so) is not loaded");
    if (w->set(enabled ? 1 : 0, ids.data(), static_cast<uint32_t>(ids.size())) != 1) return Failed("io", "whitelist.json could not be saved");
    return Ok();
  }
  if (name == "practice.set") {
    // {on?, always?}: always first, so {on: true, always: true} makes a dedicated practice server.
    int on = -1, always = -1;
    bool hasHome = false, hasCvars = false;
    std::string home;
    std::vector<std::string> cvars;
    if (!ParsePracticeSet(args, &on, &always, &err, &hasHome, &home, &hasCvars, &cvars)) return Rejected("bad_args", err);
    // home_map: essentials.so's default map for "practice"; an empty always=1 server goes there.
    if (hasHome) {
      const auto* e = static_cast<const ru_essentials_v1*>(
          g_api->get_interface(g_api->self, RU_ESSENTIALS_IFACE_NAME, RU_ESSENTIALS_IFACE_VERSION));
      if (!e || e->struct_size < offsetof(ru_essentials_v1, set_default_map) + sizeof(e->set_default_map) ||
          !e->set_default_map) {
        return Rejected("unsupported", "home_map needs essentials.so (update Ready Up)");
      }
      if (e->set_default_map("practice", home.c_str()) != 1) return Rejected("bad_args", "home_map: not a map name, workshop id or link");
      if (on < 0 && always < 0 && !hasCvars) return Ok();
    }
    const auto* p = static_cast<const ru_practice_v1*>(g_api->get_interface(g_api->self, RU_PRACTICE_IFACE_NAME, 1));
    if (!p || !p->set_active) return Rejected("unsupported", "the practice plugin (practice.so) is not loaded");
    // home_cvars: the home map's settings (a surf map's air acceleration ...), practice.so applies them.
    if (hasCvars) {
      if (p->struct_size < offsetof(ru_practice_v1, set_home_cvars) + sizeof(p->set_home_cvars) || !p->set_home_cvars) {
        return Rejected("unsupported", "home_cvars needs a newer practice.so (update Ready Up)");
      }
      std::vector<const char*> ptrs;
      for (const auto& c : cvars) ptrs.push_back(c.c_str());
      if (p->set_home_cvars(ptrs.data(), static_cast<uint32_t>(ptrs.size())) != 1) {
        return Rejected("bad_args", "home_cvars: each a \"sv_/mp_<name> <number>\" line");
      }
      if (on < 0 && always < 0) return Ok();
    }
    if (always >= 0) {
      if (p->struct_size < offsetof(ru_practice_v1, set_always) + sizeof(p->set_always) || !p->set_always) {
        return Rejected("unsupported", "this practice.so cannot store always (update Ready Up)");
      }
      if (p->set_always(always) != 1) return Failed("io", "always.txt could not be saved");
    }
    if (on >= 0) {
      const char* why = "";
      if (p->set_active(on, &why) != 1) return Rejected("bad_phase", why && *why ? why : "refused");
    }
    return Ok();
  }
  if (name == "mapvote.set") {
    // {maps: [entry], load?}: a saved setup's map pool; [] gives the server [mapvote]'s again.
    // load: the first map now, through essentials (its change card and Workshop download).
    std::vector<std::string> maps;
    bool load = false;
    if (!ParseMapvoteSet(args, &maps, &err, &load)) return Rejected("bad_args", err);
    const auto* e = load ? static_cast<const ru_essentials_v1*>(g_api->get_interface(
                               g_api->self, RU_ESSENTIALS_IFACE_NAME, RU_ESSENTIALS_IFACE_VERSION))
                         : nullptr;
    if (load && (!e || !e->load_map)) return Rejected("unsupported", "load needs essentials.so");
    const auto* m = static_cast<const ru_mapvote_v1*>(
        g_api->get_interface(g_api->self, RU_MAPVOTE_IFACE_NAME, RU_MAPVOTE_IFACE_VERSION));
    if (!m || !m->set_pool) return Rejected("unsupported", "the map vote plugin (mapvote.so) is not loaded");
    std::vector<const char*> ptrs;
    for (const auto& e : maps) ptrs.push_back(e.c_str());
    if (m->set_pool(ptrs.data(), static_cast<uint32_t>(ptrs.size())) != 1) return Failed("io", "pool.txt could not be saved");
    if (load && e->load_map(maps[0].c_str()) != 1) return Rejected("bad_args", "the first map could not be loaded");
    return Ok();
  }
  if (name == "say") {
    // {text, as_admin?, from?, to?, team?, center_seconds?, important?}. Longer text: up to 3 lines.
    const std::vector<std::string> lines = fleet::cmds::SplitSay(MemberStr(args, "text"));
    if (lines.empty()) return Rejected("bad_args", "empty text");
    const std::string text = SanitizeSay(MemberStr(args, "text"), fleet::cmds::kSayLineBytes * fleet::cmds::kSayMaxLines);
    // {as_admin}: an admin's line stands out, a red [ADMIN] (with {from}, the admin's name), no
    // Ready Up prefix. Without as_admin it is the platform's own notice: plain, `from` unused.
    const fleet::json::Value* asAdminArg = Member(args, "as_admin");
    const bool admin = asAdminArg && asAdminArg->AsBool();
    std::string from = admin ? SanitizeSay(MemberStr(args, "from"), 32) : std::string();
    while (!from.empty() && from.back() == ' ') from.pop_back();
    std::vector<std::string> out;
    for (const auto& l : lines) out.push_back(admin ? fleet::cmds::AdminSayLine(from, l) : l);
    const fleet::json::Value* centerArg = Member(args, "center_seconds");
    const int center = fleet::cmds::SayCenterSeconds(centerArg ? centerArg->AsInt(0) : 0);
    const std::string centerHtml = center ? fleet::cmds::SayCenterHtml(from.empty() ? text : from + ": " + text) : std::string();
    // On the Auto Tournament HUD every platform message is also a side card (6 s, or center_seconds),
    // an admin's in red like their [ADMIN] chat line (blue read as the CT side, 2026-11-03):
    // the auto-start countdown ("starts in 10 seconds, ready or not") was only a chat line (2026-10-27).
    const ru_hud_v1* hud = SayHud();
    const int cardSeconds = center > 0 ? center : 6;
    const std::string card = hud ? "id=say-" + std::to_string(++g_saySeq) + "\nwhere=card\n" +
                                       (admin ? "color=ban\nkind=" + (from.empty() ? std::string("Admin") : SaySpecText(from))
                                              : std::string("kind=Tournament news")) +
                                       "\ntitle=" + SaySpecText(text) + "\n"
                                 : std::string();
    auto toSlot = [&](int slot) {
      bool sent = false;
      for (const auto& l : out) sent = g_api->chat_to_slot(g_api->self, slot, l.c_str()) == 1 || sent;
      if (sent && hud) {
        hud->menu(slot, "say", card.c_str(), nullptr, nullptr);
        g_sayUntil[slot] = g_lastTickNow + cardSeconds;
      } else if (sent && center) {
        g_api->center_html_to_slot(g_api->self, slot, centerHtml.c_str(), center);
      }
      return sent;
    };
    // {to}: one player (a SteamID64 string), e.g. "your loadout is updated"; not on the server: nothing to do.
    const std::string to = MemberStr(args, "to");
    if (!to.empty()) {
      const uint64_t steamid = std::strtoull(to.c_str(), nullptr, 10);
      const int slot = steamid ? g_api->slot_for_steamid(g_api->self, steamid) : -1;
      if (slot < 0) return Ok();
      if (!toSlot(slot)) return Failed("engine", "chat is unavailable");
      return Ok();
    }
    // {team}: only that team's roster players (the match plugin knows the roster).
    const int team = fleet::cmds::SayTeam(MemberStr(args, "team"));
    if (team < 0) return Rejected("bad_args", "team must be team1 or team2");
    if (team > 0) {
      const auto* m = static_cast<const ru_match_v1*>(g_api->get_interface(g_api->self, RU_MATCH_IFACE_NAME, 1));
      if (!m || m->struct_size < offsetof(ru_match_v1, roster_team) + sizeof(m->roster_team) || !m->roster_team) {
        return Rejected("unsupported", "say to a team needs the match plugin (update Ready Up)");
      }
      struct Ctx {
        const ru_match_v1* m;
        int team;
        std::vector<int> slots;
      } ctx{m, team, {}};
      g_api->for_each_player(
          g_api->self,
          [](void* user, const ru_player* p) -> int {
            auto* c = static_cast<Ctx*>(user);
            if (!p->is_bot && p->steamid64 && p->slot >= 0 && c->m->roster_team(p->steamid64) == c->team) c->slots.push_back(p->slot);
            return 1;
          },
          &ctx);
      for (int slot : ctx.slots) (void)toSlot(slot);
      return Ok();
    }
    const fleet::json::Value* importantArg = Member(args, "important");
    const uint32_t chatFlags = (importantArg && importantArg->AsBool() ? RU_CHAT_IMPORTANT : 0) | (admin ? RU_CHAT_RAW : 0);
    for (const auto& l : out) {
      if (!g_api->chat_all(g_api->self, l.c_str(), chatFlags)) return Failed("engine", "chat is unavailable");
    }
    if (center) g_api->center_html_all(g_api->self, centerHtml.c_str(), center);
    return Ok();
  }
  if (name == "tv.set") {
    // {scope: server|match, settings?, casters?}: tv.so validates and applies it (all or nothing).
    const ru_tv_v1* tv = TvIface();
    if (!tv || !tv->tv_set) return Rejected("unsupported", "the tv plugin (tv.so) is not loaded");
    char code[32] = {0};
    char msg[512] = {0};
    if (tv->tv_set(fleet::json::Dump(args).c_str(), code, sizeof(code), msg, sizeof(msg)) == 1) {
      if (auto c = Client()) PollTv(*c, g_lastTickNow);  // hello / snapshot carry it at once
      return Ok();
    }
    const std::string c = code;
    if (c == "io") return Failed("io", msg);
    return Rejected(c == "bad_phase" ? "bad_phase" : "bad_args", msg);
  }
  return Rejected("unknown_command", "unknown cmd \"" + name + "\"");
}

// FLEET.md §7.4. True = answered here (exactly one cmd.result); false = the plugins registered
// for "cmd" (the match plugin) take it.
bool HandleCmd(const fleet::Inbound& in) {
  fleet::json::Value p;
  if (!fleet::json::Parse(in.payloadJson, &p) || !p.IsObj()) return false;
  const std::string name = MemberStr(p, "name");
  const bool owned = fleet::cmds::OwnedByFleet(name);
  if (!owned && HasHandler("cmd")) return false;
  const std::string auditId = MemberStr(p, "audit_id");
  int64_t epoch = in.env.epoch;
  if (epoch <= 0) {
    const fleet::json::Value* e = Member(p, "epoch");
    epoch = e ? e->AsInt(0) : 0;
  }
  const fleet::json::Value* issued = Member(p, "issued_by");
  const fleet::json::Value* exp = Member(p, "expires_at");
  fleet::cmds::Result r;
  if (exp && exp->AsInt(0) > 0 && fleet::NowMs() > exp->AsInt(0)) {
    r.status = "expired";
  } else if (!owned) {
    r = fleet::cmds::Rejected("unsupported", "the match plugin (match.so) is not loaded on this server");
  } else {
    Log(RU_LOG_INFO, "fleet: cmd %s by %s (platform:%s)%s%s", name.c_str(),
        issued ? MemberStr(*issued, "name", "?").c_str() : "?",
        issued ? MemberStr(*issued, "user_id", "?").c_str() : "?", auditId.empty() ? "" : " audit ", auditId.c_str());
    const fleet::json::Value* args = Member(p, "args");
    r = RunOwnedCmd(name, args && args->IsObj() ? *args : fleet::json::Value::Object());
  }
  if (auto c = Client()) {
    std::string err;
    if (!c->Send("cmd.result", fleet::cmds::ResultPayload(r, auditId), epoch > 0 ? epoch : 0, true, &err, in.env.id)) {
      Log(RU_LOG_WARN, "fleet: cmd.result for %s refused: %s", name.c_str(), err.c_str());
    }
  }
  return true;
}

// server.drain / server.undrain without the match plugin: fleet.so sets the availability itself
// (with it, the match plugin owns availability and handles them). True = handled here.
bool HandleDrain(const fleet::Inbound& in) {
  if (HasHandler(in.env.type)) return false;
  const bool drain = in.env.type == "server.drain";
  const std::string avail = drain ? "draining" : "available";
  if (auto c = Client()) {
    c->SetState("null", avail);
    std::string err;
    (void)c->Send("server.availability", "{\"availability\":\"" + avail + "\",\"reason\":\"" +
                                             (drain ? "drain" : "idle") + "\"}", 0, true, &err);
  }
  Log(RU_LOG_INFO, "fleet: %s (no match plugin)", in.env.type.c_str());
  return true;
}

void DispatchLocal(const std::string& type, const std::string& payload) {
  ru_fleet_msg m{};
  m.struct_size = sizeof(m);
  m.type = type.c_str();
  m.id = "";
  m.ts = fleet::NowMs();
  m.ref = "";
  m.payload_json = payload.c_str();
  Dispatch(type, m);
}

void DrainTask(void*) {
  g_drainPosted = false;
  auto c = Client();
  if (!c) return;
  for (auto& in : c->TakeInbound()) {
    ru_fleet_msg m{};
    m.struct_size = sizeof(m);
    m.type = in.env.type.c_str();
    m.id = in.env.id.c_str();
    m.seq = in.env.seq;
    m.epoch = in.env.epoch;
    m.ts = in.env.ts;
    m.ref = in.env.ref.c_str();
    m.payload_json = in.payloadJson.c_str();
    if (in.env.type == "server.config") OnServerConfig(in.payloadJson);
    if (in.env.type == "match.assign" || in.env.type == "match.update") OnPlayerLanguages(in.env.type, in.payloadJson);
    if (in.env.type == "match.assign" || in.env.type == "match.update") OnPlayerHud(in.env.type, in.payloadJson);
    if (in.env.type == "match.assign" || in.env.type == "match.update" || in.env.type == "match.unassign")
      OnPlayerRatings(in.env.type, in.payloadJson);
    if (in.env.type == "match.assign" || in.env.type == "match.update" || in.env.type == "match.unassign")
      OnPlayerColors(in.env.type, in.payloadJson);
    if (in.env.type == "demo.ack") {
      if (auto d = Demos()) {
        d->OnAck(in.payloadJson);
        KickDemos();
      }
    }
    bool done = false;
    if (in.env.type == "cmd") done = HandleCmd(in);
    else if (in.env.type == "server.drain" || in.env.type == "server.undrain") done = HandleDrain(in);
    if (!done) Dispatch(in.env.type, m);
    if (in.reliable) c->MarkProcessed(in.env.seq);
  }
}

// ---- the readyup.fleet.v1 interface --------------------------------------------------------

uint32_t ToLinkState(LinkState s) {
  switch (s) {
    case LinkState::Standalone: return RU_FLEET_LINK_STANDALONE;
    case LinkState::Unenrolled: return RU_FLEET_LINK_UNENROLLED;
    case LinkState::Enrolling: return RU_FLEET_LINK_ENROLLING;
    case LinkState::Connecting: return RU_FLEET_LINK_CONNECTING;
    case LinkState::Online: return RU_FLEET_LINK_ONLINE;
    case LinkState::Offline: return RU_FLEET_LINK_OFFLINE;
    case LinkState::Rejected: return RU_FLEET_LINK_REJECTED;
  }
  return RU_FLEET_LINK_STANDALONE;
}

// The coarse state the core's /status reports (offline / online / enrolling / rejected).
uint32_t ToCoarseState(LinkState s) {
  switch (s) {
    case LinkState::Online: return RU_FLEET_STATE_ONLINE;
    case LinkState::Unenrolled:
    case LinkState::Enrolling: return RU_FLEET_STATE_ENROLLING;
    case LinkState::Rejected: return RU_FLEET_STATE_REJECTED;
    default: return RU_FLEET_STATE_OFFLINE;
  }
}

int64_t AutoPauseInMs(const fleet::ClientStatus& st) {
  if (g_set.offlinePauseMinutes <= 0 || !st.enrolled || st.state == LinkState::Online || st.offlineSinceMs <= 0) {
    return -1;
  }
  const int64_t left = static_cast<int64_t>(g_set.offlinePauseMinutes) * 60000 - (fleet::NowMs() - st.offlineSinceMs);
  return std::max<int64_t>(0, left);
}

uint64_t IfInstanceId() { return g_instanceId.load(); }

int IfConnectionState() {
  auto c = Client();
  return static_cast<int>(c ? ToLinkState(c->Status().state) : static_cast<uint32_t>(RU_FLEET_LINK_STANDALONE));
}

void CopyStr(char* dst, size_t cap, const std::string& s) {
  std::snprintf(dst, cap, "%s", s.c_str());
}

// Any thread. 0 while standalone, so the core's /status says mode "standalone".
int IfGetStatus(ru_fleet_status* out) {
  if (!out || out->struct_size < offsetof(ru_fleet_status, state) + sizeof(out->state)) return 0;
  auto c = Client();
  if (!c) return 0;
  const fleet::ClientStatus st = c->Status();
  ru_fleet_status full{};
  full.state = ToCoarseState(st.state);
  full.since_ms = static_cast<uint64_t>(st.sinceMs);
  full.reconnects = st.connectAttempts > 0 ? st.connectAttempts - 1 : 0;
  full.spool_msgs = st.spoolMsgs;
  const int64_t ap = AutoPauseInMs(st);
  full.auto_pause_in_s = ap < 0 ? -1 : static_cast<int32_t>((ap + 999) / 1000);
  // A streamed demo the platform has not confirmed yet (the local file is still the only copy).
  auto demos = Demos();
  full.update_blocked = demos && demos->Unfinished() > 0 ? 1 : 0;
  CopyStr(full.server_id, sizeof(full.server_id), st.serverId);
  full.link_state = ToLinkState(st.state);
  full.sessions = st.sessions;
  full.offline_ms = st.state == LinkState::Online || st.offlineSinceMs <= 0 ? 0 : fleet::NowMs() - st.offlineSinceMs;
  full.tx_seq = st.txSeq;
  full.acked_seq = st.ackedSeq;
  full.rx_seq = st.rxSeq;
  full.spool_bytes = st.spoolBytes;
  CopyStr(full.session_id, sizeof(full.session_id), st.sessionId);
  CopyStr(full.last_error, sizeof(full.last_error), st.lastError);
  // Fill only what the caller's (possibly older, smaller) struct has room for.
  const uint32_t callerSize = out->struct_size;
  const size_t n = std::min<size_t>(callerSize, sizeof(full));
  std::memcpy(reinterpret_cast<char*>(out) + sizeof(uint32_t), reinterpret_cast<const char*>(&full) + sizeof(uint32_t),
              n - sizeof(uint32_t));
  out->struct_size = callerSize;
  return 1;
}

int IfSendEvent(const char* type, const char* payload, int64_t epoch, uint32_t flags) {
  auto c = Client();
  if (!c || !type) return 0;
  std::string err;
  if (!c->Send(type, payload ? payload : "{}", epoch, (flags & RU_FLEET_RELIABLE) != 0, &err)) {
    Log(RU_LOG_WARN, "fleet: send_event(%s) refused: %s", type, err.c_str());
    return 0;
  }
  return 1;
}

uint64_t IfRegisterHandler(const char* type, ru_fleet_msg_fn fn, void* user) {
  if (!type || !fn) return 0;
  const std::string t = type;
  if (t != "*" && !fleet::IsValidType(t)) return 0;
  const uint64_t id = g_nextHandler++;
  g_handlers.push_back(Handler{id, t, fn, user});
  UpdateHandledTypes();
  return id;
}

int IfUnregisterHandler(uint64_t id) {
  const auto it = std::find_if(g_handlers.begin(), g_handlers.end(), [id](const Handler& h) { return h.id == id; });
  if (it == g_handlers.end()) return 0;
  g_handlers.erase(it);
  UpdateHandledTypes();
  return 1;
}

int IfPublishState(const char* stateJson, const char* availability) {
  std::string state = stateJson && *stateJson ? stateJson : "null";
  fleet::json::Value v;
  if (!fleet::json::Parse(state, &v) || !(v.IsNull() || v.IsObj())) return 0;
  std::string avail = availability ? availability : "";
  if (!avail.empty() && avail != "available" && avail != "busy" && avail != "draining" && avail != "error") return 0;
  if (auto c = Client()) c->SetState(state, avail);
  return 1;
}

int IfSendReply(const char* type, const char* payload, int64_t epoch, uint32_t flags, const char* ref) {
  auto c = Client();
  if (!c || !type) return 0;
  std::string err;
  if (!c->Send(type, payload ? payload : "{}", epoch, (flags & RU_FLEET_RELIABLE) != 0, &err, ref ? ref : "")) {
    Log(RU_LOG_WARN, "fleet: send_reply(%s) refused: %s", type, err.c_str());
    return 0;
  }
  return 1;
}

int IfSendSnapshot(const char* reason, const char* extra) {
  auto c = Client();
  if (!c) return 0;
  const std::string r = reason && *reason ? reason : "request";
  if (r != "hello" && r != "request" && r != "reset" && r != "periodic" && r != "assign" && r != "restored") return 0;
  return c->SendSnapshot(r, extra ? extra : "") ? 1 : 0;
}

int IfAddCapability(const char* cap) {
  if (!cap || !*cap || std::strlen(cap) > 64) return 0;
  if (std::find(g_caps.begin(), g_caps.end(), cap) == g_caps.end()) g_caps.push_back(cap);
  g_hello.capabilities = g_caps;
  if (auto c = Client()) c->SetHelloInfo(g_hello);
  return 1;
}

int IfSetAdminsRev(int64_t rev) {
  if (rev < -1) return 0;
  g_adminsRev = rev;
  g_hello.adminsRev = rev;
  if (auto c = Client()) c->SetHelloInfo(g_hello);
  return 1;
}

const ru_fleet_v1 g_iface = {
    sizeof(ru_fleet_v1), &IfGetStatus,       &IfInstanceId,        &IfConnectionState, &IfSendEvent,
    &IfRegisterHandler,  &IfUnregisterHandler, &IfPublishState,    &IfAddCapability,  &IfSendReply,
    &IfSendSnapshot,     &IfSetAdminsRev,       &IfDemoStreamBegin, &IfDemoStreamEnd,
};

// ---- selftest (any thread; see selftest_iface.h) -------------------------------------------

std::string Ago(int64_t sinceMs) {
  if (sinceMs <= 0) return "?";
  const int64_t s = (fleet::NowMs() - sinceMs) / 1000;
  char buf[32];
  if (s < 120) std::snprintf(buf, sizeof(buf), "%lld s", static_cast<long long>(s));
  else if (s < 7200) std::snprintf(buf, sizeof(buf), "%lld min", static_cast<long long>(s / 60));
  else std::snprintf(buf, sizeof(buf), "%lld h", static_cast<long long>(s / 3600));
  return buf;
}

void SelftestRun(ru_selftest_add_fn add, void* ctx) {
  std::shared_ptr<fleet::Client> c;
  std::string startError;
  bool configured;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    c = g_client;
    startError = g_startError;
    configured = g_configured;
  }
  if (!startError.empty()) {
    add(ctx, "FAIL", "link", ("cannot start: " + startError).c_str());
    return;
  }
  if (!c) {
    add(ctx, "INFO", "link",
        configured ? "disabled (enabled=0)" : "standalone: no fleet url, nothing to connect to");
    return;
  }
  const fleet::ClientStatus st = c->Status();
  const std::string err = st.lastError.empty() ? "" : " (last error: " + st.lastError + ")";
  if (st.enrolled) {
    add(ctx, "OK", "enrolled", ("server " + st.serverId + " at " + st.url + ", install_id " + st.installId).c_str());
  } else if (st.state == LinkState::Rejected) {
    add(ctx, "FAIL", "enrolled", ("enrollment refused" + err).c_str());
  } else {
    add(ctx, "PEND", "enrolled",
        (std::string(fleet::LinkStateName(st.state)) + ": no credentials yet; `ru fleet enroll <code>`" + err).c_str());
  }
  if (st.enrolled) {
    if (st.state == LinkState::Online) {
      add(ctx, "OK", "connected",
          ("online " + Ago(st.sinceMs) + ", session " + st.sessionId + ", rtt " +
           (st.rttMs >= 0 ? std::to_string(st.rttMs) + " ms" : std::string("?")))
              .c_str());
    } else if (st.state == LinkState::Rejected) {
      add(ctx, "FAIL", "connected", ("credentials rejected; re-enroll" + err).c_str());
    } else {
      add(ctx, "PEND", "connected",
          (std::string(fleet::LinkStateName(st.state)) + " for " + Ago(st.offlineSinceMs) + err).c_str());
    }
  }
  char spool[160];
  std::snprintf(spool, sizeof(spool), "%u unacked (%llu bytes), tx seq %lld, acked %lld, rx seq %lld%s", st.spoolMsgs,
                static_cast<unsigned long long>(st.spoolBytes), static_cast<long long>(st.txSeq),
                static_cast<long long>(st.ackedSeq), static_cast<long long>(st.rxSeq),
                st.spoolDropped ? " (messages were dropped: spool full)" : "");
  add(ctx, st.spoolDropped ? "WARN" : "INFO", "spool", spool);
}

const ru_selftest_iface_v1 g_selftest = {sizeof(ru_selftest_iface_v1), &SelftestRun};

// ---- starting the client -------------------------------------------------------------------

bool StartClient(const std::string& url) {
  fleet::ClientConfig cfg;
  cfg.url = url;
  cfg.enrollCode = g_set.code;
  cfg.enrollKey = g_set.key;
  cfg.insecureDev = g_set.insecureDev;
  cfg.caFile = g_set.caFile;
  cfg.pinSha256 = g_set.pin;
  cfg.dataDir = g_dataDir;
  cfg.spool.maxMsgs = g_set.spoolMaxMsgs;
  cfg.spool.maxBytes = g_set.spoolMaxBytes;
  cfg.userAgent = std::string("ReadyUp-fleet/") + FLEET_VERSION;
  const ru_api* api = g_api;
  cfg.log = [api](int level, const std::string& msg) {
    if (level == 3 && !api->debug_enabled(api->self)) return;  // debug_enabled is any-thread
    api->log(api->self, level == 3 ? RU_LOG_DEBUG : level, msg.c_str());
  };
  auto c = std::make_shared<fleet::Client>(cfg);
  c->SetHelloInfo(g_hello);
  c->SetWake([api] {
    if (!g_drainPosted.exchange(true)) api->post_to_game_thread(api->self, &DrainTask, nullptr);
  });
  std::string err;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_client = c;
    g_configured = true;
    g_startError.clear();
  }
  UpdateHandledTypes();
  if (!c->Start(&err)) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_client.reset();
    g_startError = err;
    Log(RU_LOG_ERROR, "fleet: cannot start: %s", err.c_str());
    return false;
  }
  StartDemos();
  return true;
}

// ---- commands ------------------------------------------------------------------------------

void PrintStatus(void (*out)(void*, const std::string&), void* user, bool brief) {
  auto c = Client();
  std::string startError;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    startError = g_startError;
  }
  if (!c) {
    if (!startError.empty()) out(user, "fleet: cannot start: " + startError);
    else if (!g_set.enabled) out(user, "fleet: disabled (fleet.enabled 0 in config.json)");
    else out(user, "fleet: standalone (no fleet url). Enroll with: ru fleet enroll <url> <code|key>");
    return;
  }
  const fleet::ClientStatus st = c->Status();
  char buf[512];
  std::snprintf(buf, sizeof(buf), "fleet: %s for %s; platform %s; server %s; install_id %s",
                fleet::LinkStateName(st.state), Ago(st.sinceMs).c_str(), st.url.empty() ? "(none)" : st.url.c_str(),
                st.serverId.empty() ? "(not enrolled)" : st.serverId.c_str(), st.installId.c_str());
  out(user, buf);
  if (!st.lastError.empty()) out(user, "fleet: last error: " + st.lastError);
  if (brief) return;
  std::snprintf(buf, sizeof(buf),
                "fleet: session %s (resume %s), heartbeat %lld ms, rtt %s, sessions %u (%u reconnects), frames "
                "in/out %llu/%llu",
                st.sessionId.empty() ? "-" : st.sessionId.c_str(), st.resume.empty() ? "-" : st.resume.c_str(),
                static_cast<long long>(st.heartbeatMs),
                st.rttMs >= 0 ? (std::to_string(st.rttMs) + " ms").c_str() : "?", st.sessions,
                st.sessions > 0 ? st.sessions - 1 : 0, static_cast<unsigned long long>(st.framesIn),
                static_cast<unsigned long long>(st.framesOut));
  out(user, buf);
  std::snprintf(buf, sizeof(buf), "fleet: stream %s, tx seq %lld (acked %lld), rx seq %lld, spool %u msgs / %llu bytes%s",
                st.streamId.c_str(), static_cast<long long>(st.txSeq), static_cast<long long>(st.ackedSeq),
                static_cast<long long>(st.rxSeq), st.spoolMsgs, static_cast<unsigned long long>(st.spoolBytes),
                st.spoolDropped ? (", " + std::to_string(st.spoolDropped) + " dropped").c_str() : "");
  out(user, buf);
  out(user, "fleet: public_addr " +
                (g_hello.publicAddr.empty() ? std::string("(not sent: the platform uses the link's peer address)")
                                            : g_hello.publicAddr));
  if (st.state != LinkState::Online && st.nextAttemptMs > 0) {
    const int64_t in = std::max<int64_t>(0, st.nextAttemptMs - fleet::NowMs());
    std::snprintf(buf, sizeof(buf), "fleet: next attempt in %lld.%lld s (`ru fleet reconnect` to go now)",
                  static_cast<long long>(in / 1000), static_cast<long long>((in % 1000) / 100));
    out(user, buf);
  }
  const int64_t ap = AutoPauseInMs(st);
  if (g_set.offlinePauseMinutes <= 0) {
    out(user, "fleet: offline timer off (offline_pause_minutes=0)");
  } else if (ap >= 0) {
    std::snprintf(buf, sizeof(buf), "fleet: offline timer: fires in %lld s (offline_pause_minutes=%d)",
                  static_cast<long long>(ap / 1000), g_set.offlinePauseMinutes);
    out(user, buf);
  }
  std::string handlers;
  for (const auto& h : g_handlers) handlers += (handlers.empty() ? "" : ", ") + h.type;
  out(user, "fleet: handlers: " + (handlers.empty() ? std::string("(none)") : handlers) +
                "; capabilities: " + std::to_string(g_caps.size()));
  if (auto demos = Demos()) {
    const auto lines = demos->StatusLines();
    if (lines.empty()) out(user, "fleet: demo streams: none");
    for (const auto& l : lines) out(user, l);
  }
}

void ConsoleOut(void*, const std::string& line) { g_api->log(g_api->self, RU_LOG_INFO, line.c_str()); }

void ChatOut(void* user, const std::string& line) {
  const int slot = *static_cast<int*>(user);
  if (slot < 0 || !g_api->chat_to_slot(g_api->self, slot, line.c_str())) g_api->chat_all(g_api->self, line.c_str(), 0);
}

void Enroll(const std::vector<std::string>& rawArgs) {
  // fleet enroll [url] <code|key> [--insecure]
  std::vector<std::string> args;
  bool insecure = false;
  for (const auto& a : rawArgs) {
    if (a == "--insecure") insecure = true;
    else args.push_back(a);
  }
  std::string url, secret;
  if (args.size() == 1) {
    secret = args[0];
  } else if (args.size() == 2) {
    url = args[0];
    secret = args[1];
  } else {
    Log(RU_LOG_INFO, "usage: ru fleet enroll [url] <code|key> [--insecure]");
    return;
  }
  if (url.empty()) {
    auto c = Client();
    url = c ? c->Status().url : g_set.url;
  }
  if (url.empty()) {
    Log(RU_LOG_WARN, "fleet: no platform url: ru fleet enroll <url> <code>, or ru config set fleet.url <url>");
    return;
  }
  if (const std::string why = fleet::CheckUrlAllowed(url, g_set.insecureDev || insecure); !why.empty()) {
    Log(RU_LOG_WARN, "fleet: %s", why.c_str());
    return;
  }
  if (insecure && url.rfind("http://", 0) == 0) {
    Log(RU_LOG_WARN, "fleet: --insecure: the token travels unencrypted to %s; prefer https://", url.c_str());
  }
  auto c = Client();
  if (!c) {
    if (!StartClient(url)) return;
    c = Client();
  }
  Log(RU_LOG_INFO, "fleet: enrolling at %s ...", url.c_str());
  c->RequestEnroll(url, secret, insecure);
}

void OnConsole(void*, const ru_command_ctx* ctx) {
  try {
    std::vector<std::string> args;
    for (int i = 1; i < ctx->argc; ++i) args.emplace_back(ctx->argv[i]);
    const std::string sub = args.empty() ? "status" : args[0];
    if (sub == "status") {
      PrintStatus(&ConsoleOut, nullptr, false);
    } else if (sub == "enroll") {
      Enroll(std::vector<std::string>(args.begin() + 1, args.end()));
    } else if (sub == "reconnect") {
      if (auto c = Client()) {
        c->RequestReconnect();
        Log(RU_LOG_INFO, "fleet: reconnecting");
      } else {
        Log(RU_LOG_INFO, "fleet: standalone, nothing to reconnect");
      }
    } else if (sub == "color" && args.size() == 3) {
      // A test without the platform: the colour the platform would send for this player.
      int slot = -1;
      const std::string& who = args[1];
      if (!who.empty() && who.find_first_not_of("0123456789") == std::string::npos) slot = std::atoi(who.c_str());
      ru_player p{};
      p.struct_size = sizeof(p);
      for (int s = 0; slot < 0 && s <= 63; ++s) {
        if (g_api->get_player(g_api->self, s, &p) && p.connected && !p.is_bot && std::strstr(p.name, who.c_str())) slot = s;
      }
      p = ru_player{};
      p.struct_size = sizeof(p);
      if (slot < 0 || !g_api->get_player(g_api->self, slot, &p) || !p.steamid64) {
        Log(RU_LOG_INFO, "fleet: no player %s", who.c_str());
      } else if (args[2] == "off") {
        g_colors.erase(p.steamid64);
        Log(RU_LOG_INFO, "fleet: colour of %s back to CS2's pick (from the next team join or round)", p.name);
      } else if (ColorIndex(args[2]) < 0) {
        Log(RU_LOG_INFO, "fleet: colours: yellow purple green blue orange off");
      } else {
        g_colors[p.steamid64] = ColorIndex(args[2]);
        Log(RU_LOG_INFO, "fleet: %s is %s (index %d)", p.name, args[2].c_str(), ColorIndex(args[2]));
      }
    } else {
      Log(RU_LOG_INFO, "usage: ru fleet status | enroll [url] <code|key> [--insecure] | reconnect | color <slot|name> <colour|off>");
    }
  } catch (const std::exception& e) {
    Log(RU_LOG_ERROR, "fleet: command failed: %s", e.what());
  }
}

void OnChat(void*, const ru_command_ctx* ctx) {
  try {
    int slot = ctx->slot;
    if (!g_api->is_admin(g_api->self, ctx->steamid64)) {
      ChatOut(&slot, "Ready Up: not authorized");
      return;
    }
    const std::string sub = ctx->argc > 1 ? ctx->argv[1] : "status";
    if (sub == "status") {
      PrintStatus(&ChatOut, &slot, true);
    } else if (sub == "reconnect") {
      if (auto c = Client()) c->RequestReconnect();
      ChatOut(&slot, "fleet: reconnecting");
    } else if (sub == "enroll") {
      ChatOut(&slot, "fleet: enroll from the server console (ru fleet enroll <code>), not from chat");
    } else {
      ChatOut(&slot, "fleet: .fleet status | reconnect");
    }
  } catch (...) {
  }
}

// ---- tick: health + offline timer ----------------------------------------------------------

int CountPlayers() {
  int n = 0;
  g_api->for_each_player(
      g_api->self,
      [](void* u, const ru_player* p) {
        if (p->connected && !p->is_bot) ++*static_cast<int*>(u);
        return 1;
      },
      &n);
  return n;
}

// The connected humans' Steam ids, for ping.health.steamids.
std::vector<uint64_t> ConnectedSteamIds() {
  std::vector<uint64_t> ids;
  g_api->for_each_player(
      g_api->self,
      [](void* u, const ru_player* p) {
        if (p->connected && !p->is_bot && p->steamid64) static_cast<std::vector<uint64_t>*>(u)->push_back(p->steamid64);
        return 1;
      },
      &ids);
  return ids;
}

// A new core selftest outcome (pass/fail, counts or the failing checks changed): hello carries it
// from now on, and the platform gets `server.selftest` (reliable) right away. A re-run with the
// same outcome sends nothing.
void PollSelftest(fleet::Client& c) {
  const std::string now = CoreSelftest();
  if (now.empty()) return;
  if (now != g_hello.selftestJson) {
    g_hello.selftestJson = now;
    c.SetHelloInfo(g_hello);
  }
  if (now == g_selftestSent) return;
  std::string err;
  if (!c.Send("server.selftest", now, 0, true, &err)) {
    Log(RU_LOG_WARN, "fleet: server.selftest not queued: %s", err.c_str());
    return;
  }
  g_selftestSent = now;
  g_api->stash_put(g_api->self, "selftest_sent", now.data(), static_cast<uint32_t>(now.size()));
  Log(RU_LOG_DEBUG, "fleet: server.selftest %s", now.c_str());
}

// hello.host.public_addr from the net_public_adr / ip cvars, for a server that sets them in a cfg
// rather than on the command line (ru_api 1.11 cvar_query). Asked once, ~10 s after the link
// starts; an address learned after hello went out reconnects once so the platform stores it.
enum class AddrQuery { Idle, Waiting, Pending, Done };
AddrQuery g_addrQuery = AddrQuery::Idle;
double g_addrQueryAt = 0.0;

void OnAddrCvar(void* user, const char* name, const char* value) {
  try {
    const bool last = user != nullptr;  // user = "ip was the last one asked"
    const std::string addr = value ? fleet::PickPublicAddr({}, {value}, g_hello.gamePort) : std::string();
    if (addr.empty()) {
      if (!last && RU_API_HAS(g_api, cvar_query) && g_api->cvar_query &&
          g_api->cvar_query(g_api->self, "ip", &OnAddrCvar, reinterpret_cast<void*>(1)) == 1) {
        return;
      }
      g_addrQuery = AddrQuery::Done;
      return;
    }
    g_addrQuery = AddrQuery::Done;
    if (addr == g_hello.publicAddr) return;
    g_hello.publicAddr = addr;
    Log(RU_LOG_INFO, "fleet: public_addr %s (from the %s cvar)", addr.c_str(), name ? name : "?");
    if (auto c = Client()) {
      c->SetHelloInfo(g_hello);
      if (c->Status().state == LinkState::Online) c->RequestReconnect();  // hello carries it
    }
  } catch (...) {
  }
}

void MaybeQueryAddr(double now) {
  if (g_addrQuery == AddrQuery::Done || g_addrQuery == AddrQuery::Pending) return;
  if (!g_set.publicAddr.empty() || !g_hello.publicAddr.empty() || !RU_API_HAS(g_api, cvar_query) ||
      !g_api->cvar_query) {
    g_addrQuery = AddrQuery::Done;
    return;
  }
  if (g_addrQuery == AddrQuery::Idle) {
    g_addrQuery = AddrQuery::Waiting;
    g_addrQueryAt = now + 10.0;
    return;
  }
  if (now < g_addrQueryAt) return;
  if (g_api->cvar_query(g_api->self, "net_public_adr", &OnAddrCvar, nullptr) == 1) {
    g_addrQuery = AddrQuery::Pending;
  } else {
    g_addrQueryAt = now + 10.0;  // no command buffer yet: try again
  }
}

// Every frame, simulating or not: the fleet link's game thread watchdog (ClientConfig::stallMs).
void OnFrame(void*, const ru_tick_info*) {
  try {
    if (auto c = Client()) c->NoteGameFrame();
  } catch (...) {
  }
}

void OnTick(void*, const ru_tick_info* t) {
  try {
    if (g_lastTickNow > 0.0) {
      const double ms = (t->now - g_lastTickNow) * 1000.0;
      if (g_frameMs.size() < 512) g_frameMs.push_back(static_cast<float>(ms));
      else g_frameMs[g_frameIdx++ % 512] = static_cast<float>(ms);
    }
    g_lastTickNow = t->now;
    SayTick(t->now);
    RatingTick();
    ColorTick();
    if (t->now - g_lastHousekeeping < 1.0) return;
    g_lastHousekeeping = t->now;
    auto c = Client();
    if (!c) return;
    double p99 = 0.0;
    if (!g_frameMs.empty()) {
      std::vector<float> v = g_frameMs;
      const size_t k = std::min(v.size() - 1, (v.size() * 99) / 100);
      std::nth_element(v.begin(), v.begin() + static_cast<long>(k), v.end());
      p99 = v[k];
    }
    c->UpdateHealth(CountPlayers(), p99, ConnectedSteamIds());
    MaybeQueryAddr(t->now);
    // The link can be online before the other plugins' first tick: say hello again once they are in
    // (no new capability for a second). Skins never reached such a server (2026-12-31).
    static size_t s_capsSeen = 0;
    if (g_caps.size() == s_capsSeen && c->HelloOutdated()) {
      Log(RU_LOG_INFO, "fleet: plugins registered after the link was up; connecting again to tell the platform");
      c->RequestReconnect();
    }
    s_capsSeen = g_caps.size();
    if (t->now - g_lastSelftestPoll >= 5.0) {
      g_lastSelftestPoll = t->now;
      PollSelftest(*c);
    }
    PollTv(*c, t->now);

    // Offline timer (D12). The auto-pause itself lands with the match plugin; this fires the
    // hook once per offline period.
    const fleet::ClientStatus st = c->Status();
    const int64_t left = AutoPauseInMs(st);
    if (left == 0 && g_offlineFiredFor != st.offlineSinceMs) {
      g_offlineFiredFor = st.offlineSinceMs;
      const int64_t offS = (fleet::NowMs() - st.offlineSinceMs) / 1000;
      Log(RU_LOG_WARN, "fleet: offline for %lld s (offline_pause_minutes=%d): offline timer fired (%zu handler(s) of "
                       "local.offline_timeout notified; match.so auto-pauses a live assigned match)",
          static_cast<long long>(offS), g_set.offlinePauseMinutes,
          static_cast<size_t>(std::count_if(g_handlers.begin(), g_handlers.end(), [](const Handler& h) {
            return h.type == "local.offline_timeout" || h.type == "*";
          })));
      char payload[96];
      std::snprintf(payload, sizeof(payload), "{\"offline_s\":%lld,\"threshold_s\":%d}", static_cast<long long>(offS),
                    g_set.offlinePauseMinutes * 60);
      DispatchLocal("local.offline_timeout", payload);
    }
  } catch (...) {
  }
}

const ru_plugin_info kInfo = {sizeof(ru_plugin_info), READYUP_PLUGIN_API_VERSION, "fleet", FLEET_VERSION,
                              "Ready Up", "Auto Tournament fleet link (enrollment, WebSocket, spool)"};

}  // namespace

extern "C" {

READYUP_PLUGIN_EXPORT const ru_plugin_info* readyup_plugin_info(void) { return &kInfo; }

READYUP_PLUGIN_EXPORT int readyup_plugin_load(const ru_api* api, uint32_t core_api_version) {
  (void)core_api_version;
  try {
    g_api = api;
    uint64_t iid = 0;
    fleet::RandomBytes(&iid, sizeof(iid));
    g_instanceId = iid ? iid : 1;
    g_handlers.clear();
    g_caps.clear();
    g_frameMs.clear();
    g_lastTickNow = g_lastHousekeeping = g_lastSelftestPoll = 0.0;
    g_tvRev = 0;
    g_tvSent.clear();
    g_tvSentAt = -1e9;
    g_offlineFiredFor = -1;
    g_addrQuery = AddrQuery::Idle;
    g_selftestSent.clear();
    {
      // What the previous image already told the platform (`ru plugin reload fleet`).
      std::string sent(4096, '\0');
      const int n = api->stash_get(api->self, "selftest_sent", sent.data(), static_cast<uint32_t>(sent.size()));
      if (n > 0 && static_cast<size_t>(n) < sent.size()) g_selftestSent.assign(sent.data(), static_cast<size_t>(n));
    }
    g_dataDir = api->data_dir(api->self) ? api->data_dir(api->self) : "";
    while (g_dataDir.size() > 1 && g_dataDir.back() == '/') g_dataDir.pop_back();
    LoadSettings();
    g_caps.push_back("demo.stream.v1");  // FLEET.md §12.2 (fleet_demo.h)
    g_caps.push_back("fleet.cmds.v1");   // fleet.so runs plugins.set / practice.set {always} / ...; match is optional (fleet_cmds.h)
    g_serverCfg = fleet::ServerConfigLocal{};
    if (!g_dataDir.empty() && fleet::LoadServerConfigLocal(g_dataDir + "/server-config.json", &g_serverCfg)) {
      ApplyServerConfigLocal("saved");
    }
    BuildHello();
    // Servers without the match plugin (practice, fun) check in from here (license_checkin.h).
    readyup::license_checkin::Start(api, g_dataDir, FLEET_VERSION, &fleet::PostJson);

    api->register_console_command(api->self, "fleet", &OnConsole, nullptr);
    api->register_chat_command(api->self, ".fleet", &OnChat, nullptr);
    api->on_tick(api->self, &OnTick, nullptr);
    api->on_frame(api->self, &OnFrame, nullptr);
    api->provide_interface(api->self, RU_FLEET_IFACE_NAME, RU_FLEET_IFACE_VERSION,
                           const_cast<ru_fleet_v1*>(&g_iface));
    api->provide_interface(api->self, RU_SELFTEST_IFACE_PREFIX "fleet", RU_SELFTEST_IFACE_VERSION,
                           const_cast<ru_selftest_iface_v1*>(&g_selftest));

    const bool haveCreds = fleet::FileExists(g_dataDir + "/credentials.json");
    if (!g_set.enabled) {
      std::lock_guard<std::mutex> lk(g_mu);
      g_configured = true;
      Log(RU_LOG_INFO, "fleet " FLEET_VERSION ": disabled (enabled=0)");
    } else if (g_set.url.empty() && !haveCreds) {
      Log(RU_LOG_INFO, "fleet " FLEET_VERSION ": standalone (no fleet url); idle");
    } else {
      Log(RU_LOG_INFO, "fleet " FLEET_VERSION ": platform %s, %s", g_set.url.empty() ? "(from credentials.json)" : g_set.url.c_str(),
          haveCreds ? "enrolled" : (!g_set.key.empty() ? "enrolling with the fleet key"
                                                       : !g_set.code.empty() ? "enrolling with the one-time code"
                                                                             : "not enrolled (ru fleet enroll <code>)"));
      StartClient(g_set.url);  // failure is logged and shown by status/selftest; the plugin stays loaded
      // An empty server hibernates and runs no game frames, and the platform's
      // commands (assign a match, load its config) are applied on the game
      // thread: a hibernating server would only take its match once a player
      // joined. A server the platform runs stays awake.
      if (!api->server_command(api->self, "sv_hibernate_when_empty 0")) {
        Log(RU_LOG_WARN, "fleet: could not queue sv_hibernate_when_empty 0; set it in server.cfg");
      }
    }
    return 0;
  } catch (const std::exception& e) {
    if (api) api->log(api->self, RU_LOG_ERROR, (std::string("fleet: load failed: ") + e.what()).c_str());
    return 1;
  } catch (...) {
    return 1;
  }
}

READYUP_PLUGIN_EXPORT void readyup_plugin_unload(void) {
  try {
    std::shared_ptr<fleet::Client> c;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      c.swap(g_client);
      g_configured = false;
      g_startError.clear();
    }
    readyup::license_checkin::Stop();
    StopDemos();       // joins the streamer (it saves the streams)
    if (c) c->Stop();  // joins the network thread (closes the socket with 1000)
    c.reset();
    g_handlers.clear();
    g_caps.clear();
  } catch (...) {
  }
  g_api = nullptr;
}

}  // extern "C"
