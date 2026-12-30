// Joining during match warmup: who still needs a round restart (readyup/warmup_spawn.h), and the
// phases' mp_join_grace_time (readyup/phase_cvars.h). ctest `match_warmup_spawn`.
#include "readyup/phase_cvars.h"
#include "readyup/warmup_spawn.h"

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>

using namespace readyup;
using Player = WarmupSpawns::Player;

static int g_failures = 0;

#define CHECK(cond)                                                                 \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

static std::map<uint64_t, Player> g_players;

static bool Tick(WarmupSpawns& w, double now) {
  bool any = false;
  for (const auto& kv : g_players) any = any || kv.second == Player::Alive;
  return w.RestartDue(now, any, [](uint64_t id) {
    const auto it = g_players.find(id);
    return it == g_players.end() ? Player::Gone : it->second;
  });
}

// The value the phase leaves mp_join_grace_time at ("" = it does not set it).
static std::string GraceOf(const phase_cvars::Phase& p) {
  const std::string name = "mp_join_grace_time ";
  std::string out;
  for (size_t i = 0; i < p.count; ++i) {
    const std::string line = p.lines[i];
    if (line.compare(0, name.size(), name) == 0) out = line.substr(name.size());
  }
  return out;
}

int main() {
  constexpr uint64_t kA = 1, kB = 2, kC = 3;

  {  // The grace time spawned the joiner: nobody is restarted.
    WarmupSpawns w;
    g_players = {{kA, Player::Alive}, {kB, Player::Waiting}};
    w.Joined(kB, 100);
    CHECK(!Tick(w, 100.1));
    g_players[kB] = Player::Alive;
    CHECK(!Tick(w, 100.5) && !w.Empty());  // may be the state from before the team change
    CHECK(!Tick(w, 101.1) && w.Empty());
    g_players[kB] = Player::Waiting;  // a death later on is the respawn's business
    CHECK(!Tick(w, 110));
  }
  {  // Still not alive after a few seconds: one restart.
    WarmupSpawns w;
    g_players = {{kA, Player::Alive}, {kB, Player::Waiting}};
    w.Joined(kB, 100);
    CHECK(!Tick(w, 103.9));
    CHECK(Tick(w, 104.0) && w.Empty());
    CHECK(!Tick(w, 104.1) && !Tick(w, 120));
  }
  {  // Nobody is alive: sooner.
    WarmupSpawns w;
    g_players = {{kA, Player::Waiting}};
    w.Joined(kA, 100);
    CHECK(!Tick(w, 101.4));
    CHECK(Tick(w, 101.5));
  }
  {  // The team lock moves a joiner who was alive: the clock starts again, the old state is not used.
    WarmupSpawns w;
    g_players = {{kA, Player::Alive}, {kB, Player::Alive}};
    w.Joined(kB, 100);
    w.Joined(kB, 100.9);
    CHECK(!Tick(w, 101.2) && !w.Empty());
    g_players[kB] = Player::Waiting;
    CHECK(!Tick(w, 104.5));
    CHECK(Tick(w, 104.9));
  }
  {  // Several joins share a restart, and the next one keeps its distance.
    WarmupSpawns w;
    g_players = {{kA, Player::Waiting}, {kB, Player::Waiting}};
    w.Joined(kA, 100);
    w.Joined(kB, 101);
    CHECK(Tick(w, 101.5) && w.Empty());
    g_players[kC] = Player::Waiting;
    w.Joined(kC, 102);
    CHECK(!Tick(w, 104) && !w.Empty());  // due, but too soon after the last one: not dropped
    CHECK(Tick(w, 105.5));
  }
  {  // Left, or went to the spectators; the warmup ended.
    WarmupSpawns w;
    g_players = {{kA, Player::Alive}};
    w.Joined(kB, 100);
    CHECK(!Tick(w, 110) && w.Empty());
    w.Joined(kA, 120);
    w.Clear();
    CHECK(w.Empty() && !Tick(w, 130));
  }

  // The grace time is the warmup's alone: every other phase turns it off again.
  CHECK(GraceOf(phase_cvars::kWarmupPhase) == "28800");
  for (const phase_cvars::Phase* p :
       {&phase_cvars::kIdlePhase, &phase_cvars::kKnifePhase, &phase_cvars::kPracPhase, &phase_cvars::kLivePhase,
        &phase_cvars::kLiveWingmanPhase, &phase_cvars::kEsportsLivePhase}) {
    if (GraceOf(*p) != "0") std::fprintf(stderr, "%s: mp_join_grace_time is not 0\n", p->name);
    CHECK(GraceOf(*p) == "0");
  }

  if (g_failures) std::fprintf(stderr, "%d failure(s)\n", g_failures);
  else std::printf("warmup_spawn: ok\n");
  return g_failures ? 1 : 0;
}
