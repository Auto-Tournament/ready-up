#include "readyup/damage_ledger.h"

#include "readyup/text.h"

#include <algorithm>

namespace readyup {

void DamageLedger::Reset() {
  health_.clear();
  dealt_.clear();
  self_.clear();
  taken_.clear();
  killer_.clear();
}

int DamageLedger::Health(int key) const {
  auto it = health_.find(key);
  return it == health_.end() ? 100 : it->second;
}

void DamageLedger::OnHurt(int attacker, int victim, int dmgHealth, int healthAfter) {
  if (victim < 0 || dmgHealth <= 0) return;
  const int before = std::max(0, Health(victim));
  const int after = std::clamp(healthAfter, 0, before);
  // The health the hit took, not dmg_health: summed over hits, dmg_health came to 98 for a
  // four-hit kill of a 100 hp bot (cs, 2026-11-06), and it is the full damage on an overkill.
  const int actual = before - after;
  health_[victim] = after;
  if (actual > 0) taken_[victim] += actual;
  if ((attacker < 0 || attacker == victim) && actual > 0) {
    Pair& s = self_[victim];
    s.dmg += actual;
    s.hits += 1;
  }
  if (attacker < 0 || attacker == victim || actual <= 0) return;
  Pair& p = dealt_[{attacker, victim}];
  p.dmg += actual;
  p.hits += 1;
}

void DamageLedger::OnDeath(int victim, int attacker, bool headshot) {
  if (victim < 0) return;
  health_[victim] = 0;
  if (attacker >= 0 && attacker != victim) killer_[victim] = {attacker, headshot};
}

int DamageLedger::KilledBy(int victim) const {
  auto it = killer_.find(victim);
  return it == killer_.end() ? -1 : it->second.first;
}

bool DamageLedger::Headshot(int victim) const {
  auto it = killer_.find(victim);
  return it != killer_.end() && it->second.second;
}

DamageLedger::Pair DamageLedger::Self(int key) const {
  auto it = self_.find(key);
  return it == self_.end() ? Pair{} : it->second;
}

int DamageLedger::Taken(int key) const {
  auto it = taken_.find(key);
  return it == taken_.end() ? 0 : it->second;
}

DamageLedger::Pair DamageLedger::Dealt(int attacker, int victim) const {
  auto it = dealt_.find({attacker, victim});
  return it == dealt_.end() ? Pair{} : it->second;
}

std::vector<std::string> FormatDamageReport(const DamageParticipant& self, const std::vector<DamageParticipant>& players,
                                            const DamageLedger& ledger, const std::string& lang) {
  std::vector<std::string> out;
  if (self.team != 2 && self.team != 3) return out;
  for (const auto& o : players) {
    if (o.key == self.key || (o.team != 2 && o.team != 3) || o.team == self.team) continue;
    const auto to = ledger.Dealt(self.key, o.key);
    const auto from = ledger.Dealt(o.key, self.key);
    out.push_back(text::ForLang(lang, "dmg.line",
                                {{"given", std::to_string(to.dmg)}, {"given_hits", std::to_string(to.hits)},
                                 {"taken", std::to_string(from.dmg)}, {"taken_hits", std::to_string(from.hits)},
                                 {"name", o.name}, {"hp", std::to_string(ledger.Health(o.key))}}));
  }
  return out;
}

}  // namespace readyup
