// Galaxy Mind firmware additions. SPDX-License-Identifier: GPL-3.0-or-later
#include "gm_health.h"

#include <string.h>
#include <stdio.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

static const char *TAG = "galaxymind";
#define GM_NS "galaxymind"

namespace GM {

static uint8_t s_activeMask = 0;
static int s_numPhases = 0;
static char s_phaseStatus[64] = "unknown";
static GovState s_gov;
static uint32_t s_boot = 0;

static RTC_NOINIT_ATTR uint32_t s_rtcMagic;
static RTC_NOINIT_ATTR uint32_t s_rtcFault;
static RTC_NOINIT_ATTR uint32_t s_rtcStall;
static RTC_NOINIT_ATTR uint32_t s_rtcTotal;

static void rtcCheck()
{
    if (s_rtcMagic != 0x6A1A3721) {
        s_rtcMagic = 0x6A1A3721;
        s_rtcFault = s_rtcStall = s_rtcTotal = 0;
    }
}

static uint16_t getU16(const char *key, uint16_t def)
{
    nvs_handle_t h;
    uint16_t v = def;
    if (nvs_open(GM_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u16(h, key, &v) != ESP_OK) v = def;
        nvs_close(h);
    }
    return v;
}

static void setU16(const char *key, uint16_t v)
{
    nvs_handle_t h;
    if (nvs_open(GM_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u16(h, key, v);
        nvs_commit(h);
        nvs_close(h);
    }
}

uint8_t storedPhaseMask() { return (uint8_t) getU16("phmask", 0); }
void storePhaseMask(uint8_t mask) { setU16("phmask", mask); }
void requestPhaseRedetect() { setU16("phmask", 0); logEvent("REDETECT", 0); }

void setPhaseState(int n, uint8_t mask, const char *status)
{
    s_numPhases = n;
    s_activeMask = mask;
    strlcpy(s_phaseStatus, status ? status : "", sizeof(s_phaseStatus));
    ESP_LOGW(TAG, "VRM phases: %d, disabled mask 0x%02x, status: %s", n, mask, s_phaseStatus);
}
int numPhases() { return s_numPhases; }
uint8_t activePhaseMask() { return s_activeMask; }
const char *phaseStatus() { return s_phaseStatus; }
bool degraded() { return s_activeMask != 0; }

// ---- events ----
struct EvStore {
    uint32_t head;
    Event ev[MAX_EVENTS];
};
static EvStore s_ev;
static bool s_evLoaded = false;

static void loadEvents()
{
    if (s_evLoaded) return;
    s_evLoaded = true;
    memset(&s_ev, 0, sizeof(s_ev));
    nvs_handle_t h;
    if (nvs_open(GM_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(s_ev);
        if (nvs_get_blob(h, "events", &s_ev, &sz) != ESP_OK || sz != sizeof(s_ev)) memset(&s_ev, 0, sizeof(s_ev));
        nvs_close(h);
    }
}

void logEvent(const char *type, uint32_t code, bool persist)
{
    loadEvents();
    Event &e = s_ev.ev[s_ev.head % MAX_EVENTS];
    e.boot = s_boot;
    e.uptime = (uint32_t) (esp_timer_get_time() / 1000000LL);
    e.code = code;
    strlcpy(e.type, type, sizeof(e.type));
    s_ev.head++;
    ESP_LOGW(TAG, "event %s code=0x%08lx", type, (unsigned long) code);
    if (!persist) return;
    nvs_handle_t h;
    if (nvs_open(GM_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "events", &s_ev, sizeof(s_ev));
        nvs_commit(h);
        nvs_close(h);
    }
}

int getEvents(Event *out, int max)
{
    loadEvents();
    int n = 0;
    uint32_t total = s_ev.head < (uint32_t) MAX_EVENTS ? s_ev.head : (uint32_t) MAX_EVENTS;
    for (uint32_t i = 0; i < total && n < max; i++) {
        out[n++] = s_ev.ev[(s_ev.head - 1 - i) % MAX_EVENTS];
    }
    return n;
}

void initBoot()
{
    rtcCheck();
    s_boot = (uint32_t) getU16("boots", 0) + 1;
    setU16("boots", (uint16_t) s_boot);
}
uint32_t bootCount() { return s_boot; }

// ---- config ----
bool govEnabled() { return getU16("gov_en", 1) != 0; }
uint16_t govMargin() { return getU16("gov_margin", 5); }
uint16_t govHysteresis() { return getU16("gov_hyst", 5); }
uint16_t stallMinutes() { return getU16("stall_min", 15); }
void setGovEnabled(bool v) { setU16("gov_en", v ? 1 : 0); }
void setGovMargin(uint16_t v) { setU16("gov_margin", v < 2 ? 2 : (v > 20 ? 20 : v)); }
void setGovHysteresis(uint16_t v) { setU16("gov_hyst", v < 2 ? 2 : (v > 20 ? 20 : v)); }
void setStallMinutes(uint16_t v) { setU16("stall_min", (v != 0 && v < 5) ? 5 : (v > 240 ? 240 : v)); }

GovState &gov() { return s_gov; }

uint32_t &faultRestarts() { rtcCheck(); return s_rtcFault; }
uint32_t &stallRestarts() { rtcCheck(); return s_rtcStall; }
uint32_t totalAutoRestarts() { rtcCheck(); return s_rtcTotal; }
void countAutoRestart() { rtcCheck(); s_rtcTotal++; }

} // namespace GM
