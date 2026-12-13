# Galaxy Mind firmware for NerdOCTAXE-γ (beta)

**Open-source, Galaxy Mind–branded firmware for NerdOCTAXE-γ Bitcoin miners — for healthy units *and* units with a dead VRM phase.**

> ⚠️ **BETA. Use at your own risk.** This firmware has been validated on one NerdOCTAXE-γ that has a failed voltage-regulator phase. **It has not been tested on a healthy unit.** The healthy-unit path is designed to behave like stock (see below), but nobody has run it on one yet. Flashing custom firmware may void your warranty.

Version: `GalaxyMind-v1.0.0-beta.2` · based on [ESP-Miner NerdQAxe+](https://github.com/shufps/ESP-Miner-NerdQAxePlus) **v1.0.37.3-LTS** · board build `NERDOCTAXEGAMMA` · ESP32-S3 · GPL-3.0

Made by [Galaxy Mind](https://galaxymind.space) · X [@GalaxyMind](https://x.com/GalaxyMind)

---

## What it adds

### 1. Automatic dead-phase detection and isolation (TPS53667, 6-phase boards)
* **Healthy units:** the regulator is configured exactly like stock (all 6 phases, stock OT limits 95/125 °C, stock OVP offsets). After the normal power-up the firmware only *reads* the regulator status.
* If the regulator fails to start (VOUT over-voltage fault or no output) it retries twice. If the fault persists it runs a **per-phase isolation sweep**: it starts the regulator with each single phase disabled in turn. A single dead phase shows up as exactly one mask that starts cleanly; that mask is confirmed twice more, **saved to NVS**, and the miner restarts in degraded mode. Anything inconclusive (no clean mask, or several) is **not** stored and the normal stock fault handling takes over.
* In degraded mode the known-bad phase is **never re-enabled**. Each boot verifies the stored mask (4 retries with longer settle); if it no longer starts cleanly it re-runs the sweep.
* Manual override over the API: `{"gmPhaseDisable": 5}` disables phase 5 (1–6) on next restart; `{"gmPhaseDisable": 0}` or `{"gmPhaseRedetect": true}` re-enables all phases (use after a hardware repair).
* Phase status is shown in the UI health panel and in `/api/system/info → galaxymind.phases`.

**Degraded-mode limits (only when a phase is disabled):** with a phase off, its temperature-sense input floats and the controller's internal over-temperature flag becomes unreliable. In degraded mode only:
* controller OT warn/fault limits are raised to 145/150 °C,
* the controller OT flag is honoured only if the **external** VR sensor also reads above 100 °C,
* the tracking over-voltage offset is set to its maximum (+325 mV) and VOUT is preloaded before enable (prevents a false OV trip at enable with five phases).

Real thermal protection still comes from the external VR temperature sensor: the per-channel overheat limit (hard shutdown, unchanged from stock) plus the thermal governor below. Five phases deliver less current headroom, so the governor is your friend here.

Boards with the older 4-phase **TPS53647** regulator are detected at runtime (VR-detect pin) and run 100% stock regulator code — phase isolation is not available there.

### 2. Thermal governor
* Watches VR and ASIC temperature against their overheat limits (the fan-channel "overheat temp" settings, stored in NVS).
* At *limit − margin* (default 5 °C) it steps **down 25 MHz and 10 mV** every 30 s (max 6 steps = −150 MHz / −60 mV). Within 2 °C of the limit it steps down 2 at a time every 4 s.
* Once both temps are below *limit − margin − hysteresis* (default 5 °C) for 2 minutes it steps back up one step at a time toward your target.
* Frequency is lowered before voltage when going down, voltage raised before frequency when going up.
* It never writes your settings — your target frequency/voltage stay as you set them.
* Configure: `{"gmGovEnabled": false|true, "gmGovMargin": 2..20, "gmGovHysteresis": 2..20}` via `PATCH /api/system`, or turn it on/off in the health panel.
* The hard overheat shutdown is unchanged and still latches until restart.

### 3. Self-recovery
* **Regulator faults** (VOUT / over-current / PSU) are debounced (re-read after 200 ms). A real fault cuts the core voltage and auto-restarts with back-off, **max 5 consecutive** restarts (counter resets after 10 min healthy), then latches like stock.
* **Stall watchdog:** no hashrate or no accepted shares for N minutes (default 15, `{"gmStallMinutes": 0}` disables, 5–240) → clean restart, max 3 in a row (resets after 30 min of accepted shares). Not active in the first 10 minutes after boot or after an overheat/fault shutdown.
* Overheat shutdowns are **never** auto-recovered.
* A persisted event log (last 12: phase changes, faults, stalls, overheat) is shown in the UI.

### 4. UI
* Galaxy Mind orange-and-black theme (default dark theme), slowly rotating Galaxy Mind logo (honours `prefers-reduced-motion`).
* **Health panel** on the dashboard: VRM phase map, VR/ASIC temps vs. their limits, governor state and actions, fan tach per channel ("no tach" when a fan/tach isn't present), restart and fault history.
* In-app "update from GitHub" points to this repository's releases.

---

## Supported hardware and variants considered

| Variant | Handling |
|---|---|
| NerdOCTAXE-γ rev 3.0+ with **TPS53667** (6 phases) | Full feature set incl. phase isolation |
| NerdOCTAXE-γ older revs with **TPS53647** (4 phases) | Detected at runtime; stock regulator code, governor + recovery still work |
| One or two fan channels, fans with or without tach | Fan count comes from the board; RPM 0 is shown as "no tach" and is never treated as a fault by the new code. VR limit falls back to the stored setting if a second fan channel isn't present |
| Units with/without TMP451 ASIC temperature muxes | Detected at runtime by upstream code; governor ignores sensors that read 0 |
| All display variants/themes the upstream NERDOCTAXEGAMMA build supports | Display code untouched |

Nothing in this firmware is tied to a specific unit: the disabled phase, limits and governor settings all come from runtime detection or NVS.

Only the `NERDOCTAXEGAMMA` build is published. Other Nerd*Axe boards are in the source tree but untested with these changes.

---

## Default pool

A freshly flashed or erased miner (or one whose settings were wiped) starts with this **factory default pool**:

| Setting | Default |
|---|---|
| Stratum URL | `stratum+tcp://hydrapool.operationbitcoin.io:3333` (host `hydrapool.operationbitcoin.io`, port `3333`) |
| Stratum user | `galaxymind.nerdoctaxe` (format `username.workername`) |
| Stratum password | `x` |
| Fallback pool | blank |

* **Who runs it:** [Operation Bitcoin](https://operationbitcoin.io), a veterans bitcoin education nonprofit. Their pool page states: "ALL MINING REWARDS WILL GO TO OPERATION BITCOIN". So while a miner uses this default, it is **donating its rewards to Operation Bitcoin**.
* **Watch it live:** [hydrapool.operationbitcoin.io](https://hydrapool.operationbitcoin.io).
* **Where the default is set in the source:** `main/Kconfig.projbuild` — `STRATUM_URL` default (line 63), `STRATUM_USER` default (line 76), `STRATUM_PW` default `"x"` (line 82), `STRATUM_FALLBACK_URL`/`STRATUM_FALLBACK_USER` blank (lines 110/123). The example NVS config `config.cvs.example` matches. The upstream defaults (the upstream project's `bc1q…nerdqaxe` payout address and `public-pool.io`) were removed in beta.2.
* **UI notice:** while the pool URL is still `hydrapool.operationbitcoin.io` and the user is still `galaxymind.nerdoctaxe`, the health panel shows: *"Hashing for veterans: this miner is donating to Operation Bitcoin's veterans pool (stratum+tcp://hydrapool.operationbitcoin.io:3333) until you set your own pool and payout address."*
* **How to change it in the UI:** open **Settings → Stratum Settings → Primary**, set **Stratum URL**, **Stratum Port**, **Username** (your payout address or pool account, usually `address.workername`) and **Password**, then **Save**. The notice disappears once the pool or user differs from the default. Restart if the pool does not reconnect by itself.
* If the pool user is empty, the miner stays out of mining mode (setup access point stays available) and the health panel asks you to set your pool and payout address.
* Updating over the air keeps your saved pool settings; the default only applies when no pool is saved.

## Flashing

### Release assets
| File | What | Flash offset |
|---|---|---|
| `galaxymind-nerdoctaxe-gamma-v1.0.0-beta.2-factory.bin` | Full image (bootloader + partition table + app + web UI + otadata) | `0x0` |
| `esp-miner.bin` | Firmware app only (OTA) | `0x10000` (factory slot) / via OTA |
| `www.bin` | Web UI (SPIFFS) | `0x410000` |
| `manifest.json` | ESP Web Tools manifest (ESP32-S3, factory image at 0x0) | — |
| `SHA256SUMS` | Checksums | — |

Partition layout (16 MB): nvs 0x9000 · factory 0x10000 (4 MB) · www 0x410000 (3 MB) · ota_0 0x710000 · ota_1 0xb10000 · otadata 0xf10000.

### A. OTA from AxeOS (keeps your settings)
1. *System → Update*: upload **`www.bin`** as the web-UI update first.
2. Upload **`esp-miner.bin`** as the firmware update. The miner reboots.

### B. Browser flasher (ESP Web Tools, USB)
Host `manifest.json` and the factory image together (same folder — the manifest uses a relative path) and use an `<esp-web-install-button manifest="manifest.json">`. Choose **erase** for a clean install. A full erase wipes WiFi/pool settings **and** the stored phase mask; a degraded unit re-detects its dead phase at the next power-up, and the pool goes back to the default (see [Default pool](#default-pool)), so set your own pool afterwards to keep the rewards yourself.

### C. esptool
```
esptool.py --chip esp32s3 -b 460800 write_flash 0x0 galaxymind-nerdoctaxe-gamma-v1.0.0-beta.2-factory.bin
```

### Rollback to official firmware
Flash the official NerdOCTAXE-γ release from [shufps/ESP-Miner-NerdQAxePlus](https://github.com/shufps/ESP-Miner-NerdQAxePlus/releases) via OTA (esp-miner + www) or the official web flasher. **Warning:** official firmware re-enables all phases; a unit with a dead phase will fault again.

## ⚠️ Disclaimer — not responsible for damage
This firmware is provided **"AS IS", without warranty of any kind**, as stated in sections 15–16 of the GPL-3.0 license. **Use it at your own risk.** Galaxy Mind and the contributors are **not responsible for any damage** to your miner, power supply, property or anything else, or for lost mining income. Installing custom firmware **may void your manufacturer's warranty**, and flashing any firmware **can brick a device** if it is interrupted or the wrong image is used. Running hardware with a failed regulator phase is inherently riskier than running a healthy unit. If you are not comfortable with that, use the official firmware.

---

## Building
```
# ESP-IDF v5.x environment
export BOARD=NERDOCTAXEGAMMA
cd main/http_server/axe-os && npm ci && npm run build && cd -
idf.py -DBUILD_WEB=OFF build      # produces build/esp-miner.bin and build/www.bin
```

## API additions
`GET /api/system/info` → `galaxymind` object (phases, governor, limits, fans, stall watchdog, autoRestarts, bootCount, events).
`PATCH /api/system` → `gmGovEnabled`, `gmGovMargin`, `gmGovHysteresis`, `gmStallMinutes`, `gmPhaseDisable`, `gmPhaseRedetect`.

## Safety
* Running a VRM with a failed phase puts more current through the remaining five. Keep the unit well ventilated, keep fans at high speed, and do not raise frequency/voltage beyond what it runs cool at.
* The raised controller OT limits apply only in degraded mode; the external VR sensor and hard overheat shutdown remain active.
* No warranty. GPL-3.0 "AS IS".

## Credits and license
GPL-3.0 — see [LICENSE](LICENSE). Based on the work of the ESP-Miner / Bitaxe (OSMU: @skot, @ben, @jhonny), NerdAxe (@BitMaker) and NerdQAxe+/NerdOCTAXE (@shufps and contributors) projects. The original upstream readme is kept as [README.upstream.md](README.upstream.md). Galaxy Mind changes are in `main/gm_health.*`, `main/boards/drivers/TPS53667.*`, `main/boards/nerdqaxeplus.*`, `main/tasks/power_management_task.*`, `main/http_server/handler_system.cpp` and the `gm-health` UI component.
