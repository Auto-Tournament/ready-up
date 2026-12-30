// A mode's cvars go back to the server's own values (libs/readyup/mode_cvars.h). ctest `mode_cvars`.
#include "readyup/mode_cvars.h"

#include <cstddef>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using readyup::ModeCvars;

static int g_failures = 0;

#define CHECK(cond)                                                                 \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

// A fake engine: commands and cvar reads run in the order they were queued, as in CS2's buffer.
struct Queued {
  std::string text;
  ru_cvar_fn fn = nullptr;  // set: a read of `text`
  void* user = nullptr;
};
static std::vector<Queued> g_queue;
static std::map<std::string, std::string> g_cvars;
static int g_reads = 0;
static bool g_haveBuffer = true;

static int FakeCommand(ru_plugin*, const char* cmd) {
  if (!g_haveBuffer) return 0;
  Queued q;
  q.text = cmd;
  g_queue.push_back(q);
  return 1;
}
static int FakeQuery(ru_plugin*, const char* name, ru_cvar_fn fn, void* user) {
  if (!g_haveBuffer) return 0;
  Queued q;
  q.text = name;
  q.fn = fn;
  q.user = user;
  g_queue.push_back(q);
  ++g_reads;
  return 1;
}

static ru_api FakeApi() {
  ru_api a{};
  a.struct_size = sizeof(a);
  a.server_command = &FakeCommand;
  a.cvar_query = &FakeQuery;
  return a;
}

static void RunEngine() {
  std::vector<Queued> queue;
  queue.swap(g_queue);
  for (const auto& q : queue) {
    if (q.fn) {
      const auto it = g_cvars.find(q.text);
      q.fn(q.user, q.text.c_str(), it == g_cvars.end() ? nullptr : it->second.c_str());
      continue;
    }
    const size_t sp = q.text.find(' ');
    if (sp == std::string::npos) continue;
    std::string v = q.text.substr(sp + 1);
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    g_cvars[q.text.substr(0, sp)] = v;
  }
}

int main() {
  const ru_api api = FakeApi();
  const std::map<std::string, std::string> server = {
      {"sv_airaccelerate", "12"}, {"sv_enablebunnyhopping", "false"}, {"mp_t_default_primary", ""}};
  const std::vector<std::string> surf = {"sv_airaccelerate 150", "sv_enablebunnyhopping 1",
                                         "mp_t_default_primary weapon_ak47", "mp_warmup_end"};

  // Read before the change, put back after it: numbers, bools as CS2 prints them, empty strings.
  g_cvars = server;
  ModeCvars mode;
  CHECK(!mode.Changed());
  for (const auto& l : surf) mode.Set(&api, l);
  RunEngine();
  CHECK(mode.Changed() && g_reads == 3);  // mp_warmup_end is no cvar
  CHECK(g_cvars["sv_airaccelerate"] == "150" && g_cvars["sv_enablebunnyhopping"] == "1");
  // The next map sets them again: the first values stay the server's.
  for (const auto& l : surf) mode.Set(&api, l);
  RunEngine();
  CHECK(g_reads == 3);
  mode.Restore(&api);
  RunEngine();
  CHECK(g_cvars == server && !mode.Changed());
  mode.Restore(&api);  // the unload after the mode ended: nothing more to do
  CHECK(g_queue.empty());

  // A plugin reload in one frame: the old image restores, the new one reads the server's values.
  {
    ModeCvars before, after;
    for (const auto& l : surf) before.Set(&api, l);
    RunEngine();
    before.Restore(&api);
    for (const auto& l : surf) after.Set(&api, l);
    RunEngine();
    CHECK(g_cvars["sv_airaccelerate"] == "150");
    after.Restore(&api);
    RunEngine();
    CHECK(g_cvars == server);
  }

  // Restored before the answer came: the default, or left alone without one. The late answer is
  // not taken for a new value.
  mode.Set(&api, "sv_airaccelerate 150");
  mode.Set(&api, "sv_enablebunnyhopping 1");
  mode.Restore(&api, {"sv_airaccelerate 12", "sv_accelerate 5.5"});
  RunEngine();
  CHECK(g_cvars["sv_airaccelerate"] == "12" && g_cvars["sv_enablebunnyhopping"] == "1");
  CHECK(g_cvars.count("sv_accelerate") == 0 && !mode.Changed());

  // No command buffer yet: nothing was changed, and the next Set reads the value.
  g_cvars = server;
  g_haveBuffer = false;
  mode.Set(&api, "sv_airaccelerate 150");
  CHECK(!mode.Changed());
  g_haveBuffer = true;
  mode.Set(&api, "sv_airaccelerate 150");
  RunEngine();
  mode.Restore(&api);
  RunEngine();
  CHECK(g_cvars["sv_airaccelerate"] == "12");

  // A core without cvar_query (before 1.11): the defaults.
  ru_api old = api;
  old.struct_size = static_cast<uint32_t>(offsetof(ru_api, cvar_query));
  mode.Set(&old, "sv_airaccelerate 150");
  mode.Restore(&old, {"sv_airaccelerate 12"});
  RunEngine();
  CHECK(g_cvars["sv_airaccelerate"] == "12");

  if (g_failures) std::fprintf(stderr, "%d failure(s)\n", g_failures);
  else std::printf("mode_cvars: ok\n");
  return g_failures ? 1 : 0;
}
