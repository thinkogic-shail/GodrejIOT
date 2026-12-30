#include "../src/auto_rinse_policy.h"
#include "../src/lcd_policy.h"
#include <assert.h>
#include <stdio.h>

int main() {
  using AutoRinsePolicy::Action;
  for (int enabled = 0; enabled <= 1; ++enabled) {
    assert(AutoRinsePolicy::decide(true, 1, 24, true, false, false, 0, enabled) ==
        (enabled ? Action::Send : Action::Disabled));
    assert(LcdPolicy::rinse(true, enabled, false, false, 0) == bool(enabled));
    assert(AutoRinsePolicy::decide(false, 1, 24, true, false, false, 0, enabled) == Action::None);
    assert(AutoRinsePolicy::decide(true, 1, 24, false, false, false, 0, enabled) == Action::Paused);
    assert(AutoRinsePolicy::decide(true, 0, 0, true, true, true, 0, enabled) == Action::Clear);
  }
  assert(AutoRinsePolicy::decide(true, 1, 24, true, true, true, 300000, true) == Action::AlreadyAttempted);
  assert(AutoRinsePolicy::decide(true, 1, 24, true, false, true, 299999, true) == Action::Cooldown);
  assert(!LcdPolicy::rinse(true, true, true, true, 300000));
  assert(!LcdPolicy::rinse(true, true, false, true, 299999));
  puts("Shared auto-rinse switch, invalid-frame/maintenance gating, latch and cooldown tests passed");
}
