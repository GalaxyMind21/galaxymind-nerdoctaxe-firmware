#pragma once
// Galaxy Mind firmware additions: VRM phase health, thermal governor state,
// auto-recovery counters and a small persisted event history.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>
#include <stddef.h>

#define GM_FW_BRAND "Galaxy Mind"
#define GM_FW_BASE "ESP-Miner NerdQAxe+ v1.0.37.3-LTS"

namespace GM {

// ---- VRM phase health ----
// Disabled-phase mask persisted in NVS (bit n = phase n disabled). 0 = all phases on.
uint8_t storedPhaseMask();
void storePhaseMask(uint8_t mask);
// runtime state (set by the regulator driver)
void setPhaseState(int numPhases, uint8_t activeMask, const char *status);
int numPhases();
uint8_t activePhaseMask();
const char *phaseStatus();
bool degraded(); // true when a phase is disabled -> degraded-mode limits apply

// ---- events (persisted ring buffer) ----
struct Event {
    uint32_t boot;   // boot number
    uint32_t uptime; // seconds since boot
    uint32_t code;   // status / detail code
    char type[12];   // e.g. "FAULT", "STALL", "PHASE", "THROTTLE"
};
static const int MAX_EVENTS = 12;
void logEvent(const char *type, uint32_t code, bool persist = true);
int getEvents(Event *out, int max); // newest first
uint32_t bootCount();
void initBoot();

// ---- config (NVS) ----
bool govEnabled();
uint16_t govMargin();     // start throttling this many degC below the hard limit
uint16_t govHysteresis(); // release only once this many degC below the throttle point
uint16_t stallMinutes();  // 0 = stall watchdog off
void setGovEnabled(bool v);
void setGovMargin(uint16_t v);
void setGovHysteresis(uint16_t v);
void setStallMinutes(uint16_t v);
void requestPhaseRedetect();

// ---- governor runtime ----
struct GovState {
    int steps = 0;
    int maxSteps = 6;
    int effFreq = 0;
    int effVolt = 0;
    uint32_t throttles = 0;
    uint32_t releases = 0;
    char last[64] = "idle";
};
GovState &gov();

// ---- auto-recovery counters (survive soft resets, RTC memory) ----
uint32_t &faultRestarts(); // consecutive regulator-fault restarts
uint32_t &stallRestarts(); // consecutive stall restarts
uint32_t totalAutoRestarts();
void countAutoRestart();

} // namespace GM
