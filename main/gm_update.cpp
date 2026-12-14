// Galaxy Mind firmware update channel. SPDX-License-Identifier: GPL-3.0-or-later
#include "gm_update.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

#include "ArduinoJson.h"
#include "global_state.h"
#include "guards.h"
#include "http_cors.h"
#include "http_utils.h"
#include "macros.h"
#include "psram_allocator.h"

static const char *TAG = "gm_update";
#define GM_NS "galaxymind"

#define FIRST_CHECK_DELAY_S 90
#define MIN_INTERVAL_S (12 * 3600)
#define JITTER_S (12 * 3600)
#define AUTO_INSTALL_MIN_UPTIME_S 100
#define MAX_API_BYTES (96 * 1024)
#define CHUNK 4096
#define FW_MAX_BYTES (0x3F0000)
#define FW_MIN_BYTES (512 * 1024)
#define WWW_BYTES (3 * 1024 * 1024)

// ---------------------------------------------------------------- settings (NVS, survive updates)
static uint16_t nvsGet(const char *key, uint16_t def)
{
    nvs_handle_t h;
    uint16_t v = def;
    if (nvs_open(GM_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u16(h, key, &v) != ESP_OK) v = def;
        nvs_close(h);
    }
    return v;
}
static void nvsSet(const char *key, uint16_t v)
{
    nvs_handle_t h;
    if (nvs_open(GM_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u16(h, key, v);
        nvs_commit(h);
        nvs_close(h);
    }
}
static bool optCheck() { return nvsGet("upd_en", 1) != 0; }       // periodic checks on
static bool optPre() { return nvsGet("upd_pre", 1) != 0; }        // include pre-releases (beta)
static bool optAuto() { return nvsGet("upd_auto", 0) != 0; }      // auto-install, default OFF

// ---------------------------------------------------------------- version compare
// GalaxyMind-v1.0.0-beta.3 -> [1,0,0, stage=1, 3]. Stable releases get stage 3 so they outrank betas.
static bool parseTag(const char *s, int *out, int cap, int *n)
{
    if (!s || strncmp(s, GM_UPDATE_TAG_PREFIX, strlen(GM_UPDATE_TAG_PREFIX)) != 0) return false;
    const char *p = s + strlen(GM_UPDATE_TAG_PREFIX);
    int cnt = 0;
    for (int i = 0; i < 3; i++) {
        if (!isdigit((unsigned char) *p)) return false;
        out[cnt++] = atoi(p);
        while (isdigit((unsigned char) *p)) p++;
        if (i < 2) { if (*p != '.') return false; p++; }
    }
    int stage = 3;
    if (*p == '-') {
        p++;
        if (!strncmp(p, "alpha", 5)) { stage = 0; p += 5; }
        else if (!strncmp(p, "beta", 4)) { stage = 1; p += 4; }
        else if (!strncmp(p, "rc", 2)) { stage = 2; p += 2; }
        else return false;
    } else if (*p != '\0') {
        return false;
    }
    out[cnt++] = stage;
    while (*p && cnt < cap) {
        if (*p == '.') { p++; continue; }
        if (!isdigit((unsigned char) *p)) return false;
        out[cnt++] = atoi(p);
        while (isdigit((unsigned char) *p)) p++;
    }
    *n = cnt;
    return true;
}

bool GMU::compareTags(const char *a, const char *b, int *result)
{
    int va[12] = {0}, vb[12] = {0}, na = 0, nb = 0;
    if (!parseTag(a, va, 12, &na) || !parseTag(b, vb, 12, &nb)) return false;
    for (int i = 0; i < 12; i++) {
        int x = i < na ? va[i] : 0, y = i < nb ? vb[i] : 0;
        if (x != y) { *result = x < y ? -1 : 1; return true; }
    }
    *result = 0;
    return true;
}

// ---------------------------------------------------------------- state
enum class St : uint8_t { IDLE, CHECKING, UPTODATE, AVAILABLE, ERROR };
enum class Step : uint8_t { IDLE, SUMS, FW, WWW, VERIFY, REBOOTING, ERROR };

struct Latest {
    char tag[56] = "";
    char published[24] = "";
    char url[160] = "";
    char notes[1400] = "";
    char fwUrl[260] = "";
    char wwwUrl[260] = "";
    char sumsUrl[260] = "";
    uint32_t fwSize = 0, wwwSize = 0;
    bool prerelease = false;
};

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static St s_state = St::IDLE;
static Latest s_latest;
static char s_err[96] = "";
static int64_t s_lastCheckUs = 0; // 0 = never
static int64_t s_nextCheckUs = 0;
static bool s_wantCheck = false, s_wantInstall = false, s_installRunning = false;
static Step s_step = Step::IDLE;
static int s_progress = 0;
static char s_installErr[96] = "";
static char s_autoTriedTag[56] = "";
static TaskHandle_t s_task = NULL;

#define LOCK() pthread_mutex_lock(&s_mx)
#define UNLOCK() pthread_mutex_unlock(&s_mx)

static void setErr(const char *m) { LOCK(); strlcpy(s_err, m, sizeof(s_err)); s_state = St::ERROR; UNLOCK(); }
static void setStep(Step s, int prog = -1) { LOCK(); s_step = s; if (prog >= 0) s_progress = prog; UNLOCK(); }
static void installFail(const char *m)
{
    ESP_LOGE(TAG, "install failed: %s", m);
    LOCK(); strlcpy(s_installErr, m, sizeof(s_installErr)); s_step = Step::ERROR; UNLOCK();
}

static bool wifiUp()
{
    esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!n) return false;
    esp_netif_ip_info_t ip;
    return esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr != 0;
}

// ---------------------------------------------------------------- HTTPS helper (manual redirect following, GitHub CDN)
struct Loc { char v[1500]; bool cap; };
static esp_err_t evt(esp_http_client_event_t *e)
{
    Loc *l = (Loc *) e->user_data;
    if (l && l->cap && e->event_id == HTTP_EVENT_ON_HEADER && e->header_key && strcasecmp(e->header_key, "Location") == 0)
        strlcpy(l->v, e->header_value ? e->header_value : "", sizeof(l->v));
    return ESP_OK;
}

static bool urlAllowed(const char *u)
{
    static const char API_PFX[] = "https://api.github.com/repos/GalaxyMind21/";
    return u && (strncasecmp(u, API_PFX, sizeof(API_PFX) - 1) == 0 ||
                 strncasecmp(u, GM_UPDATE_DL_PREFIX, strlen(GM_UPDATE_DL_PREFIX)) == 0);
}

// open url (following redirects to GitHub's CDN). On success the body is ready to read. Caller must cleanup.
static esp_http_client_handle_t openUrl(const char *startUrl, Loc *loc, char *urlBuf, size_t urlCap, int64_t *clen, bool api)
{
    if (!urlAllowed(startUrl)) { ESP_LOGE(TAG, "refusing url outside Galaxy Mind releases"); return NULL; }
    strlcpy(urlBuf, startUrl, urlCap);
    esp_http_client_config_t cfg = {};
    cfg.url = urlBuf;
    cfg.timeout_ms = 30000;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 2048;
    cfg.keep_alive_enable = false;
    cfg.disable_auto_redirect = true;
    cfg.user_agent = "GalaxyMind-NerdOctaxe-Updater/1.0";
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = evt;
    cfg.user_data = loc;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return NULL;
    esp_http_client_set_method(c, HTTP_METHOD_GET);
    esp_http_client_set_header(c, "Accept-Encoding", "identity");
    esp_http_client_set_header(c, "Connection", "close");
    if (api) esp_http_client_set_header(c, "Accept", "application/vnd.github+json");
    for (int hop = 0; hop < 6; hop++) {
        esp_http_client_set_url(c, urlBuf);
        loc->v[0] = 0; loc->cap = true;
        if (esp_http_client_open(c, 0) != ESP_OK) { loc->cap = false; break; }
        esp_http_client_fetch_headers(c);
        loc->cap = false;
        int st = esp_http_client_get_status_code(c);
        if (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) {
            if (!loc->v[0]) break;
            // redirects may only go to https
            if (strncasecmp(loc->v, "https://", 8) != 0) break;
            strlcpy(urlBuf, loc->v, urlCap);
            esp_http_client_close(c);
            continue;
        }
        if (st != 200) { ESP_LOGE(TAG, "http status %d", st); break; }
        *clen = esp_http_client_get_content_length(c);
        return c;
    }
    esp_http_client_cleanup(c);
    return NULL;
}

static void closeClient(esp_http_client_handle_t c) { if (c) { esp_http_client_close(c); esp_http_client_cleanup(c); } }

// read all (bounded) into buf; returns length or -1
static int readAll(esp_http_client_handle_t c, char *buf, int cap)
{
    int total = 0;
    while (total < cap - 1) {
        int n = esp_http_client_read(c, buf + total, cap - 1 - total);
        if (n < 0) return -1;
        if (n == 0) break;
        total += n;
    }
    buf[total] = 0;
    return total;
}

// ---------------------------------------------------------------- check
static void doCheck()
{
    LOCK(); s_state = St::CHECKING; s_err[0] = 0; UNLOCK();
    if (!wifiUp()) { setErr("no network"); return; }

    char *url = (char *) MALLOC(2048);
    Loc *loc = (Loc *) CALLOC(1, sizeof(Loc));
    char *body = (char *) MALLOC(MAX_API_BYTES);
    if (!url || !loc || !body) { free(url); free(loc); free(body); setErr("out of memory"); return; }

    int64_t clen = 0;
    esp_http_client_handle_t c = openUrl(GM_UPDATE_REPO_API, loc, url, 2048, &clen, true);
    if (!c) { free(url); free(loc); free(body); setErr("could not reach GitHub"); return; }
    int len = readAll(c, body, MAX_API_BYTES);
    closeClient(c);
    if (len <= 0) { free(url); free(loc); free(body); setErr("empty response from GitHub"); return; }

    PSRAMAllocator alloc;
    JsonDocument filter;
    filter[0]["tag_name"] = true;
    filter[0]["prerelease"] = true;
    filter[0]["draft"] = true;
    filter[0]["body"] = true;
    filter[0]["html_url"] = true;
    filter[0]["published_at"] = true;
    filter[0]["assets"][0]["name"] = true;
    filter[0]["assets"][0]["browser_download_url"] = true;
    filter[0]["assets"][0]["size"] = true;
    JsonDocument doc(&alloc);
    DeserializationError de = deserializeJson(doc, body, len, DeserializationOption::Filter(filter));
    free(url); free(loc); free(body);
    if (de || !doc.is<JsonArray>()) { setErr("could not read GitHub response"); return; }

    const char *cur = esp_app_get_description()->version;
    bool pre = optPre();
    static Latest best, l; // only the update task touches these (keeps the task stack small)
    bool have = false;
    for (JsonObject r : doc.as<JsonArray>()) {
        if (r["draft"] | false) continue;
        bool isPre = r["prerelease"] | false;
        if (isPre && !pre) continue;
        const char *tag = r["tag_name"] | "";
        int cmpCur = 0;
        if (!GMU::compareTags(tag, cur, &cmpCur) || cmpCur <= 0) continue; // only Galaxy Mind tags, only newer
        l = Latest();
        strlcpy(l.tag, tag, sizeof(l.tag));
        strlcpy(l.published, r["published_at"] | "", sizeof(l.published));
        strlcpy(l.url, r["html_url"] | "", sizeof(l.url));
        strlcpy(l.notes, r["body"] | "", sizeof(l.notes));
        l.prerelease = isPre;
        for (JsonObject a : r["assets"].as<JsonArray>()) {
            const char *n = a["name"] | "";
            const char *u = a["browser_download_url"] | "";
            if (!urlAllowed(u)) continue;
            if (!strcmp(n, "esp-miner.bin")) { strlcpy(l.fwUrl, u, sizeof(l.fwUrl)); l.fwSize = a["size"] | 0; }
            else if (!strcmp(n, "www.bin")) { strlcpy(l.wwwUrl, u, sizeof(l.wwwUrl)); l.wwwSize = a["size"] | 0; }
            else if (!strcmp(n, "SHA256SUMS")) strlcpy(l.sumsUrl, u, sizeof(l.sumsUrl));
        }
        // must be installable: both binaries and the checksum asset published
        if (!l.fwUrl[0] || !l.wwwUrl[0] || !l.sumsUrl[0]) continue;
        int cmpBest = 0;
        if (!have || (GMU::compareTags(l.tag, best.tag, &cmpBest) && cmpBest > 0)) { best = l; have = true; }
    }
    LOCK();
    s_lastCheckUs = esp_timer_get_time();
    if (have) { s_latest = best; s_state = St::AVAILABLE; }
    else { s_latest.tag[0] = 0; s_state = St::UPTODATE; }
    UNLOCK();
    ESP_LOGI(TAG, "check done: %s", have ? best.tag : "up to date");
}

// ---------------------------------------------------------------- install
static bool parseSum(const char *sums, const char *file, char out[65])
{
    const char *p = sums;
    size_t fl = strlen(file);
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t ll = eol ? (size_t) (eol - p) : strlen(p);
        if (ll > 66) {
            const char *name = p + 64;
            while (name < p + ll && (*name == ' ' || *name == '*')) name++;
            size_t nl = (p + ll) - name;
            while (nl && (name[nl - 1] == '\r' || name[nl - 1] == ' ')) nl--;
            if (nl == fl && !strncmp(name, file, fl)) {
                for (int i = 0; i < 64; i++) out[i] = tolower((unsigned char) p[i]);
                out[64] = 0;
                return true;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    return false;
}

static void hex(const unsigned char *h, char out[65])
{
    for (int i = 0; i < 32; i++) sprintf(out + i * 2, "%02x", h[i]);
    out[64] = 0;
}

static void doInstall()
{
    static Latest L;
    LOCK(); L = s_latest; bool avail = (s_state == St::AVAILABLE); s_installErr[0] = 0; s_progress = 0; UNLOCK();
    if (!avail || !L.tag[0]) { installFail("no update available"); return; }
    if (!wifiUp()) { installFail("no network"); return; }
    LOCK(); s_installRunning = true; UNLOCK();

    char *url = (char *) MALLOC(2048);
    Loc *loc = (Loc *) CALLOC(1, sizeof(Loc));
    char *sums = (char *) MALLOC(4096);
    uint8_t *buf = (uint8_t *) malloc(CHUNK); // internal RAM, flash writes must not read PSRAM
    uint8_t *www = NULL;
    esp_http_client_handle_t c = NULL;
    esp_ota_handle_t oh = 0;
    bool otaOpen = false;
    const esp_partition_t *next = NULL;
    char want[65], got[65];
    int64_t clen = 0;

    do {
        if (!url || !loc || !sums || !buf) { installFail("out of memory"); break; }
        // ---- checksums
        setStep(Step::SUMS, 1);
        c = openUrl(L.sumsUrl, loc, url, 2048, &clen, false);
        if (!c) { installFail("could not download SHA256SUMS"); break; }
        int sl = readAll(c, sums, 4096);
        closeClient(c); c = NULL;
        char fwSum[65], wwwSum[65];
        if (sl <= 0 || !parseSum(sums, "esp-miner.bin", fwSum) || !parseSum(sums, "www.bin", wwwSum)) { installFail("SHA256SUMS incomplete"); break; }

        // ---- firmware -> inactive OTA slot (running slot untouched = rollback)
        setStep(Step::FW, 3);
        c = openUrl(L.fwUrl, loc, url, 2048, &clen, false);
        if (!c) { installFail("could not download esp-miner.bin"); break; }
        if (clen < FW_MIN_BYTES || clen > FW_MAX_BYTES || (L.fwSize && (uint32_t) clen != L.fwSize)) { installFail("esp-miner.bin size check failed"); break; }
        next = esp_ota_get_next_update_partition(NULL);
        if (!next || esp_ota_begin(next, OTA_SIZE_UNKNOWN, &oh) != ESP_OK) { installFail("cannot open update slot"); break; }
        otaOpen = true;
        mbedtls_sha256_context sc;
        mbedtls_sha256_init(&sc);
        mbedtls_sha256_starts(&sc, 0);
        int64_t done = 0;
        bool bad = false;
        while (done < clen) {
            int n = esp_http_client_read(c, (char *) buf, CHUNK);
            if (n < 0) { bad = true; break; }
            if (n == 0) break;
            mbedtls_sha256_update(&sc, buf, n);
            if (esp_ota_write(oh, buf, n) != ESP_OK) { bad = true; break; }
            done += n;
            setStep(Step::FW, 3 + (int) (done * 55 / clen));
            vTaskDelay(1);
        }
        unsigned char dig[32];
        mbedtls_sha256_finish(&sc, dig);
        mbedtls_sha256_free(&sc);
        closeClient(c); c = NULL;
        if (bad || done != clen) { installFail("esp-miner.bin download incomplete"); break; }
        hex(dig, got);
        if (strcmp(got, fwSum) != 0) { installFail("esp-miner.bin checksum mismatch"); break; }
        setStep(Step::VERIFY, 60);
        esp_err_t ee = esp_ota_end(oh);
        otaOpen = false;
        if (ee != ESP_OK) { installFail("firmware image invalid"); break; }
        esp_app_desc_t desc;
        const esp_app_desc_t *run = esp_app_get_description();
        if (esp_ota_get_partition_description(next, &desc) != ESP_OK ||
            strncmp(desc.version, L.tag, sizeof(desc.version)) != 0 ||
            strncmp(desc.project_name, run->project_name, sizeof(desc.project_name)) != 0) {
            installFail("firmware version/project mismatch");
            break;
        }

        // ---- www.bin -> PSRAM, verify, then write
        setStep(Step::WWW, 62);
        const esp_partition_t *wp = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "www");
        www = (uint8_t *) MALLOC(WWW_BYTES);
        if (!wp || !www) { installFail("cannot prepare web UI slot"); break; }
        c = openUrl(L.wwwUrl, loc, url, 2048, &clen, false);
        if (!c) { installFail("could not download www.bin"); break; }
        if (clen != WWW_BYTES || clen > (int64_t) wp->size || (L.wwwSize && (uint32_t) clen != L.wwwSize)) { installFail("www.bin size check failed"); break; }
        mbedtls_sha256_init(&sc);
        mbedtls_sha256_starts(&sc, 0);
        done = 0; bad = false;
        while (done < clen) {
            int n = esp_http_client_read(c, (char *) www + done, (int) ((clen - done) > CHUNK ? CHUNK : (clen - done)));
            if (n < 0) { bad = true; break; }
            if (n == 0) break;
            mbedtls_sha256_update(&sc, www + done, n);
            done += n;
            setStep(Step::WWW, 62 + (int) (done * 25 / clen));
            vTaskDelay(1);
        }
        mbedtls_sha256_finish(&sc, dig);
        mbedtls_sha256_free(&sc);
        closeClient(c); c = NULL;
        if (bad || done != clen) { installFail("www.bin download incomplete"); break; }
        hex(dig, got);
        if (strcmp(got, wwwSum) != 0) { installFail("www.bin checksum mismatch"); break; }

        setStep(Step::VERIFY, 88);
        bool wrote = false;
        for (int attempt = 0; attempt < 3 && !wrote; attempt++) {
            if (esp_partition_erase_range(wp, 0, wp->size) != ESP_OK) continue;
            wrote = true;
            for (uint32_t off = 0; off < WWW_BYTES; off += CHUNK) {
                memcpy(buf, www + off, CHUNK);
                if (esp_partition_write(wp, off, buf, CHUNK) != ESP_OK) { wrote = false; break; }
                if (!(off & 0xFFFF)) vTaskDelay(1);
            }
        }
        if (!wrote) { installFail("web UI write failed"); break; }

        // ---- activate (settings in NVS are untouched; previous slot stays as rollback)
        if (esp_ota_set_boot_partition(next) != ESP_OK) { installFail("could not activate new firmware"); break; }
        setStep(Step::REBOOTING, 100);
        ESP_LOGI(TAG, "update to %s installed, rebooting", L.tag);
        vTaskDelay(pdMS_TO_TICKS(4000)); // let the web UI see "rebooting"
        POWER_MANAGEMENT_MODULE.restart();
    } while (0);

    if (otaOpen) esp_ota_abort(oh);
    if (c) closeClient(c);
    free(url); free(loc); free(sums); free(buf); free(www);
    LOCK(); s_installRunning = false; UNLOCK();
}

// ---------------------------------------------------------------- task
static void updTask(void *)
{
    int64_t now = esp_timer_get_time();
    LOCK(); s_nextCheckUs = now + (int64_t) FIRST_CHECK_DELAY_S * 1000000; UNLOCK();
    for (;;) {
        LOCK(); int64_t next = s_nextCheckUs; UNLOCK();
        int64_t wait = next - esp_timer_get_time();
        if (wait > 0) {
            uint32_t ms = (uint32_t) (wait / 1000 > 60000 ? 60000 : wait / 1000); // wake at least once a minute
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ms));
        }
        bool doChk = false, doInst = false;
        LOCK();
        if (s_wantCheck) { doChk = true; s_wantCheck = false; }
        if (s_wantInstall) { doInst = true; s_wantInstall = false; }
        UNLOCK();
        if (!doChk && !doInst && esp_timer_get_time() >= next && optCheck()) doChk = true;
        if (!doChk && !doInst && esp_timer_get_time() >= next) { // disabled: just push the timer
            LOCK(); s_nextCheckUs = esp_timer_get_time() + (int64_t) MIN_INTERVAL_S * 1000000; UNLOCK();
        }
        if (doChk) {
            doCheck();
            uint32_t jitter = esp_random() % JITTER_S;
            LOCK();
            // retry sooner (30 min) when the network was not ready
            s_nextCheckUs = esp_timer_get_time() + (int64_t) (s_state == St::ERROR ? 1800 : (MIN_INTERVAL_S + jitter)) * 1000000;
            UNLOCK();
            // auto-install (opt-in), at most one attempt per release per boot, never right after boot
            LOCK(); bool avail = s_state == St::AVAILABLE; char tag[56]; strlcpy(tag, s_latest.tag, sizeof(tag)); UNLOCK();
            if (avail && optAuto() && strcmp(tag, s_autoTriedTag) != 0 && esp_timer_get_time() > (int64_t) AUTO_INSTALL_MIN_UPTIME_S * 1000000) {
                strlcpy(s_autoTriedTag, tag, sizeof(s_autoTriedTag));
                ESP_LOGW(TAG, "auto-install enabled: installing %s", tag);
                doInst = true;
            }
        }
        if (doInst) doInstall();
    }
}

void GMU::start()
{
    if (s_task) return;
    xTaskCreate(updTask, "gm_update", 12288, NULL, 1, &s_task);
}
bool GMU::requestCheck()
{
    LOCK(); bool busy = s_installRunning || s_state == St::CHECKING; if (!busy) s_wantCheck = true; UNLOCK();
    if (!busy && s_task) xTaskNotifyGive(s_task);
    return !busy;
}
bool GMU::requestInstall()
{
    LOCK(); bool ok = !s_installRunning && s_state == St::AVAILABLE; if (ok) s_wantInstall = true; UNLOCK();
    if (ok && s_task) xTaskNotifyGive(s_task);
    return ok;
}

// ---------------------------------------------------------------- HTTP handlers
static const char *stateStr(St s)
{
    switch (s) { case St::CHECKING: return "checking"; case St::UPTODATE: return "up-to-date"; case St::AVAILABLE: return "available"; case St::ERROR: return "error"; default: return "idle"; }
}
static const char *stepStr(Step s)
{
    switch (s) { case Step::SUMS: return "verifying"; case Step::FW: return "downloading_firmware"; case Step::WWW: return "downloading_webui"; case Step::VERIFY: return "verifying"; case Step::REBOOTING: return "rebooting"; case Step::ERROR: return "error"; default: return "idle"; }
}

esp_err_t GET_gm_update(httpd_req_t *req)
{
    ConGuard g(http_server, req);
    if (is_network_allowed(req) != ESP_OK) return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    PSRAMAllocator alloc;
    JsonDocument doc(&alloc);
    LOCK();
    doc["enabled"] = optCheck();
    doc["includePrereleases"] = optPre();
    doc["autoInstall"] = optAuto();
    doc["current"] = esp_app_get_description()->version;
    doc["state"] = stateStr(s_state);
    doc["error"] = s_err;
    int64_t now = esp_timer_get_time();
    doc["lastCheckAgoSec"] = s_lastCheckUs ? (int) ((now - s_lastCheckUs) / 1000000) : -1;
    doc["nextCheckInSec"] = s_nextCheckUs > now ? (int) ((s_nextCheckUs - now) / 1000000) : 0;
    doc["repo"] = "GalaxyMind21/galaxymind-nerdoctaxe-firmware";
    if (s_state == St::AVAILABLE) {
        JsonObject l = doc["latest"].to<JsonObject>();
        l["tag"] = s_latest.tag;
        l["prerelease"] = s_latest.prerelease;
        l["published"] = s_latest.published;
        l["url"] = s_latest.url;
        l["notes"] = s_latest.notes;
        l["fwSize"] = s_latest.fwSize;
        l["wwwSize"] = s_latest.wwwSize;
    }
    JsonObject in = doc["install"].to<JsonObject>();
    in["running"] = s_installRunning;
    in["pending"] = s_wantInstall;
    in["step"] = stepStr(s_step);
    in["progress"] = s_progress;
    in["error"] = s_installErr;
    UNLOCK();
    size_t cap = measureJson(doc) + 1;
    char *out = (char *) MALLOC(cap);
    if (!out) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    size_t n = serializeJson(doc, out, cap);
    httpd_resp_set_type(req, "application/json");
    esp_err_t r = httpd_resp_send(req, out, n);
    free(out);
    return r;
}

esp_err_t POST_gm_update_check(httpd_req_t *req)
{
    ConGuard g(http_server, req);
    if (is_network_allowed(req) != ESP_OK) return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    bool ok = GMU::requestCheck();
    httpd_resp_set_type(req, "application/json");
    if (!ok) httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, ok ? "{\"status\":\"checking\"}" : "{\"status\":\"busy\"}");
}

esp_err_t POST_gm_update_install(httpd_req_t *req)
{
    ConGuard g(http_server, req);
    if (is_network_allowed(req) != ESP_OK) return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    if (validateOTP(req) != ESP_OK) return ESP_FAIL;
    bool ok = GMU::requestInstall();
    httpd_resp_set_type(req, "application/json");
    if (!ok) httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, ok ? "{\"status\":\"started\"}" : "{\"status\":\"nothing to install or busy\"}");
}

esp_err_t PATCH_gm_update(httpd_req_t *req)
{
    ConGuard g(http_server, req);
    if (is_network_allowed(req) != ESP_OK) return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    if (validateOTP(req) != ESP_OK) return ESP_FAIL;
    if (req->content_len <= 0 || req->content_len > 512) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
    char buf[513];
    int off = 0;
    while (off < req->content_len) {
        int n = httpd_req_recv(req, buf + off, req->content_len - off);
        if (n <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed");
        off += n;
    }
    buf[off] = 0;
    JsonDocument doc;
    if (deserializeJson(doc, buf)) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    if (doc["enabled"].is<bool>()) nvsSet("upd_en", doc["enabled"].as<bool>() ? 1 : 0);
    if (doc["includePrereleases"].is<bool>()) nvsSet("upd_pre", doc["includePrereleases"].as<bool>() ? 1 : 0);
    if (doc["autoInstall"].is<bool>()) nvsSet("upd_auto", doc["autoInstall"].as<bool>() ? 1 : 0);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
}
