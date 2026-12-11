#pragma once

// Round economy: each player's money when a round starts, and at the end of the freeze time what
// they bought (money left, armour, helmet, defuse kit, the weapons and grenades they carry). It
// goes into the round's player rows (match_stats.h PlayerRound), so the platform's admin match
// page can show what everyone had in a round before restoring it. Read from the entities through
// schema offsets (never hard-coded); a field the schema does not know is left unread (-1).

namespace readyup {

// Game thread: round_start (money at the start) and round_freeze_end (the buys).
void RoundEconomyOnRoundStart();
void RoundEconomyOnFreezeEnd();

// Last round's money for the damage card (Sivert, 2026-12-11, canvas option B: "LAST ROUND  +$1,400
// -$3,700  -$2,300"). Each player's money is polled from round_start until round_officially_ended:
// rises add to earned (kill rewards, the round bonus), drops to spent (buys); a rise in the freeze
// time first refunds spending (sold back). It stops before CS2 resets money for a half or an
// overtime, so those never count. Published at round_officially_ended for the round that ended.
void RoundEconomyOnRoundOver();  // round_officially_ended
void RoundEconomyTick();         // every light tick
struct RoundMoney {
  int earned = 0, spent = 0;
  int net() const { return earned - spent; }
};
// The round that ended before this freeze time, for a player slot; false when not known (joined
// mid-round, warmup, the event never came).
bool RoundEconomyLastRound(int slot, RoundMoney* out);

}  // namespace readyup
