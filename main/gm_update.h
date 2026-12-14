#pragma once
// Galaxy Mind firmware update channel. SPDX-License-Identifier: GPL-3.0-or-later
//
// Checks ONLY the Galaxy Mind GitHub releases for this firmware, never any upstream
// or stock firmware source. Installs www.bin + esp-miner.bin from a release after
// verifying size, SHA-256 (SHA256SUMS release asset) and the embedded version string.
#include "esp_http_server.h"

#define GM_UPDATE_REPO_API "https://api.github.com/repos/GalaxyMind21/galaxymind-nerdoctaxe-firmware/releases?per_page=8"
#define GM_UPDATE_DL_PREFIX "https://github.com/GalaxyMind21/galaxymind-nerdoctaxe-firmware/releases/download/"
#define GM_UPDATE_TAG_PREFIX "GalaxyMind-v"

namespace GMU {
void start(); // create the update task (call once after boot)
bool requestCheck();
bool requestInstall();
// compare two GalaxyMind-vX.Y.Z[-beta.N[.M]] tags: <0, 0, >0. Returns false if either is not a Galaxy Mind tag.
bool compareTags(const char *a, const char *b, int *result);
} // namespace GMU

esp_err_t GET_gm_update(httpd_req_t *req);
esp_err_t POST_gm_update_check(httpd_req_t *req);
esp_err_t POST_gm_update_install(httpd_req_t *req);
esp_err_t PATCH_gm_update(httpd_req_t *req);
