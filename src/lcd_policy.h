#pragma once
#include <stdint.h>

// Pure decisions shared by the collector and compile-time regression checks.
namespace LcdPolicy {
enum class Action { None, Start, Complete };
constexpr Action transition(bool valid, bool processing, bool pending, bool suppressed) {
  return !valid ? Action::None : pending ? (processing ? Action::None : Action::Complete)
      : processing && !suppressed ? Action::Start : Action::None;
}
constexpr uint32_t nextRetry(uint32_t current) {
  return current < 40000 ? current * 2 : 60000;
}
constexpr bool rinse(bool required, bool enabled, bool latched, bool attempted, uint32_t elapsed) {
  return required && enabled && !latched && (!attempted || elapsed >= 300000);
}
constexpr unsigned commandChecksum(const char* body, uint8_t value = 0) {
  return *body ? commandChecksum(body + 1, value ^ static_cast<uint8_t>(*body)) : value + 90;
}
static_assert(commandChecksum("*1,R,r,1,1,") == 0x71, "LCD request checksum");
static_assert(commandChecksum("*1,D,w,1,100,") == 0x5E, "Existing rinse request checksum");
static_assert(transition(true, true, false, false) == Action::Start, "First processing starts a record");
static_assert(transition(true, true, true, false) == Action::None, "Repeated processing is not consumption");
static_assert(transition(true, false, true, false) == Action::Complete, "Any valid non-processing completes");
static_assert(transition(false, false, true, false) == Action::None, "Invalid replies cannot complete");
static_assert(transition(true, false, false, false) == Action::None, "Idle does not create consumption");
static_assert(transition(true, true, false, true) == Action::None, "Recovered cycle cannot be counted twice");
static_assert(nextRetry(10000) == 20000 && nextRetry(20000) == 40000 &&
              nextRetry(40000) == 60000 && nextRetry(60000) == 60000, "Retry forever at 60-second cap");
static_assert(!rinse(true, false, false, false, 0), "Auto-rinse is opt-in");
static_assert(rinse(true, true, false, false, 0), "First eligible rinse");
static_assert(!rinse(true, true, true, true, 300000), "Repeated LCD prompts are latched");
static_assert(!rinse(true, true, false, true, 299999) && rinse(true, true, false, true, 300000),
              "Five-minute rinse cooldown");
}
