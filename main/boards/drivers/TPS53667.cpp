#include "TPS53667.h"
#include "esp_log.h"
#include "pmbus_commands.h"
#include <math.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gm_health.h"

static const char *TAG = "TPS53667";

TPS53667::TPS53667() : TPS53647()
{
    m_i2cAddr = 0x71;
    m_hwMinVoltage = 0.25f;
    m_initVOutMin = 1.005f;
    m_initVOutMax = 1.4f;
    m_initOnOffConfig = 0b00010111;
    m_initOtWarnLimit = 95.0f;
    m_initOtFaultLimit = 125.0f;
}

void TPS53667::set_phases(int num_phases)
{
    TPS53647::set_phases(num_phases);
    // Galaxy Mind: all phases on (stock) unless a dead phase was isolated earlier
    write_byte(PMBUS_MFR_SPECIFIC_24, m_disableMask);
    ESP_LOGI(TAG, "TPS53667: PMBUS_MFR_SPECIFIC_24 = 0x%02x (%s)", m_disableMask, m_disableMask ? "phase disabled" : "all phases enabled");
}

static int mask_to_phase(uint8_t m)
{
    for (int i = 0; i < 8; i++) if (m == (1u << i)) return i;
    return -1;
}

// Degraded-mode settings, applied ONLY when a phase is disabled (never on healthy units).
// - The disabled phase's temperature sense input floats and makes the controller's internal
//   OT flag unreliable, so the controller OT limits are moved up. Real thermal protection stays
//   with the external VR sensor (fan-channel overheat limit + thermal governor) and the OT flag
//   is still honoured if the external VR sensor reads above 100 C (see NerdQaxePlus::getFaultRaw).
// - Tracking OVP margin set to the maximum (+325 mV) and VOUT_COMMAND preloaded before EN, which
//   avoids a false over-voltage trip at enable with one phase removed.
void TPS53667::applyDegradedSettings()
{
    if (m_savedMfr21 == 0xff) read_byte(PMBUS_MFR_SPECIFIC_21, &m_savedMfr21);
    write_word(PMBUS_OT_WARN_LIMIT, float_to_slinear11(145.0f));
    write_word(PMBUS_OT_FAULT_LIMIT, float_to_slinear11(150.0f));
    write_byte(PMBUS_MFR_SPECIFIC_21, 0x1F);
    write_word(PMBUS_VOUT_COMMAND, (uint16_t) volt_to_vid(1.21f));
    write_command(PMBUS_CLEAR_FAULTS);
}

void TPS53667::restoreStockSettings()
{
    write_word(PMBUS_OT_WARN_LIMIT, float_to_slinear11(m_initOtWarnLimit));
    write_word(PMBUS_OT_FAULT_LIMIT, float_to_slinear11(m_initOtFaultLimit));
    if (m_savedMfr21 != 0xff) write_byte(PMBUS_MFR_SPECIFIC_21, m_savedMfr21);
    write_command(PMBUS_CLEAR_FAULTS);
}

// enable the output with the given phase-disable mask and check for a clean start
bool TPS53667::testMask(uint8_t m, int round)
{
    uint8_t rb = 0xff;
    power_disable();
    vTaskDelay(pdMS_TO_TICKS(round == 0 ? 50 : 300 * round));
    write_command(PMBUS_CLEAR_FAULTS);
    write_byte(PMBUS_MFR_SPECIFIC_24, m);
    read_byte(PMBUS_MFR_SPECIFIC_24, &rb);
    write_word(PMBUS_VOUT_COMMAND, (uint16_t) volt_to_vid(1.21f));
    vTaskDelay(pdMS_TO_TICKS(10));
    power_enable();
    vTaskDelay(pdMS_TO_TICKS(100 + 150 * round));
    uint8_t sv = get_status_vout();
    float vo = get_vout();
    bool ok = (sv != 0xff) && !(sv & 0x80) && vo > 0.9f;
    ESP_LOGW(TAG, "GM phase test r%d mask=0x%02x rb=0x%02x vout_status=0x%02x V=%.3f -> %s", round, m, rb, sv, vo, ok ? "clean" : "fault");
    return ok;
}

// Per-phase isolation sweep. A single dead phase shows up as: every mask that leaves the dead
// phase enabled faults, and exactly one single-phase mask starts clean. Anything else (no clean
// mask, or several) is inconclusive and nothing is stored.
uint8_t TPS53667::detectBadPhase()
{
    if (m_numPhasesCfg != 6) return 0;
    ESP_LOGW(TAG, "GM: running VRM phase isolation sweep");
    applyDegradedSettings();
    uint8_t found = 0;
    for (int round = 0; round < 2 && !found; round++) {
        uint8_t clean = 0;
        int n = 0;
        for (int i = 0; i < 6; i++) {
            uint8_t m = (uint8_t) (1u << i);
            if (testMask(m, round)) { clean |= m; n++; }
        }
        if (n == 1) {
            if (testMask(clean, 1) && testMask(clean, 2)) found = clean;
        } else if (n > 1) {
            ESP_LOGE(TAG, "GM: sweep inconclusive (clean masks 0x%02x) - not a single dead phase", clean);
            break;
        }
    }
    if (found) {
        m_disableMask = found;
        ESP_LOGW(TAG, "GM: dead phase isolated: phase %d (mask 0x%02x)", mask_to_phase(found) + 1, found);
        return found;
    }
    // inconclusive: back to stock config with all phases, the normal fault path takes over
    power_disable();
    m_disableMask = 0;
    write_byte(PMBUS_MFR_SPECIFIC_24, 0x00);
    restoreStockSettings();
    return 0;
}

// Set up the TPS53667 regulator and turn it on
bool TPS53667::init(int num_phases, int imax, float ifault)
{
    ESP_LOGI(TAG, "Initializing TPS53667 regulator");

    // Establish communication with regulator
    uint16_t device_code = 0;
    read_word(PMBUS_MFR_SPECIFIC_44, &device_code);

    if (device_code != 0x01F8) {
        ESP_LOGE(TAG, "TPS53667 not found. Device code: 0x%04X", device_code);
        return false;
    }

    ESP_LOGI(TAG, "Found TPS53667 controller");

    // clear flags
    write_command(PMBUS_CLEAR_FAULTS);

    // restore all from nvm
    write_command(PMBUS_RESTORE_DEFAULT_ALL);

    // set ON_OFF config, make sure the buck is switched off
    write_byte(PMBUS_ON_OFF_CONFIG, m_initOnOffConfig);

    // Switch frequency, 500kHz
    write_byte(PMBUS_MFR_SPECIFIC_12, 0x20);

    // set maximum current
    write_byte(PMBUS_MFR_SPECIFIC_10, (uint8_t) imax);

    // operation mode VR12 Mode - Phase shedding configuration
#ifdef NERDOCTAXEGAMMA
    // NERDOCTAXEGAMMA: Disable phase shedding to force all 6 phases active at all times
    // Phase shedding disabled to ensure consistent power delivery across all phases
    write_byte(PMBUS_MFR_SPECIFIC_13, 0x89); // DISABLE dynamic phase shedding
    ESP_LOGI(TAG, "Phase shedding DISABLED (0x89) - forcing all 6 phases ON (NerdOctaxeGamma)");
#else
    // Other boards (NerdEKO, etc.): Enable dynamic phase shedding for efficiency
    write_byte(PMBUS_MFR_SPECIFIC_13, 0x99); // ENABLE dynamic phase shedding
    ESP_LOGI(TAG, "Phase shedding ENABLED (0x99) - dynamic phase control");
#endif

    m_numPhasesCfg = num_phases;
    m_disableMask = 0;
    if (num_phases == 6) {
        uint8_t stored = GM::storedPhaseMask() & 0x3F;
        if (stored && mask_to_phase(stored) >= 0) m_disableMask = stored; // exactly one phase
    }

    set_phases(num_phases);

    write_word(PMBUS_VOUT_MAX, (uint16_t) volt_to_vid(m_initVOutMax)); // to do better ! 1.4V
    // write_byte(PMBUS_MFR_SPECIFIC_00, 0x06);                     // Per-Phase Overcurrent Limit 42A threshold
    write_byte(PMBUS_MFR_SPECIFIC_00, 0x07); // Per-Phase Overcurrent Limit 45A threshold
    // write_byte(PMBUS_MFR_SPECIFIC_16, 0x02);                     // threshold for the VIN Undervoltage UVLO 8.1V threshold
    write_byte(PMBUS_MFR_SPECIFIC_16, 0x01); // threshold for the VIN Undervoltage UVLO 6V threshold
    write_word(PMBUS_MFR_SPECIFIC_19, 0x0003);

    // temperature
    write_word(PMBUS_OT_WARN_LIMIT, float_to_slinear11(m_initOtWarnLimit));
    write_word(PMBUS_OT_FAULT_LIMIT, float_to_slinear11(m_initOtFaultLimit));

    // Iout current
    // set warn and fault to the same value
    write_word(PMBUS_IOUT_OC_WARN_LIMIT, float_to_slinear11(ifault));
    write_word(PMBUS_IOUT_OC_FAULT_LIMIT, float_to_slinear11(ifault));

    // Iin current
    write_word(PMBUS_IIN_OC_WARN_LIMIT, float_to_slinear11(25.0));  // about 300W input power
    write_word(PMBUS_IIN_OC_FAULT_LIMIT, float_to_slinear11(28.0)); // about 336W input power

    m_initialized = true;

    if (m_disableMask) {
        // degraded unit: never re-enable the known-bad phase; verify the stored mask starts clean
        applyDegradedSettings();
        bool clean = false;
        for (int round = 0; round < 4 && !clean; round++) clean = testMask(m_disableMask, round);
        char st[64];
        if (clean) {
            snprintf(st, sizeof(st), "degraded: phase %d disabled", mask_to_phase(m_disableMask) + 1);
        } else {
            uint8_t old = m_disableMask;
            uint8_t m = detectBadPhase();
            if (m) {
                GM::storePhaseMask(m);
                GM::logEvent("PHASE", m);
                applyDegradedSettings();
                testMask(m, 1);
                snprintf(st, sizeof(st), "degraded: phase %d disabled (re-detected)", mask_to_phase(m) + 1);
            } else {
                // keep the known-bad phase off; runtime fault handling decides what happens next
                m_disableMask = old;
                applyDegradedSettings();
                power_disable();
                write_byte(PMBUS_MFR_SPECIFIC_24, old);
                snprintf(st, sizeof(st), "degraded: phase %d disabled, start not clean", mask_to_phase(old) + 1);
            }
        }
        GM::setPhaseState(num_phases, m_disableMask, st);
    } else {
        GM::setPhaseState(num_phases, 0, num_phases == 6 ? "all phases on (checking)" : "phase isolation n/a");
    }

    show_voltage_settings();

    return true;
}

void TPS53667::status()
{
    uint8_t status_byte = 0xff;
    uint16_t status_word = 0xffff;
    uint8_t status_vout = 0xff;
    uint8_t status_iout = 0xff;
    uint8_t status_input = 0xff;
    uint8_t status_mfr_specific = 0xff;
    uint8_t status_phase = 0xff;

    read_byte(PMBUS_STATUS_BYTE, &status_byte);
    read_word(PMBUS_STATUS_WORD, &status_word);
    read_byte(PMBUS_STATUS_VOUT, &status_vout);
    read_byte(PMBUS_STATUS_IOUT, &status_iout);
    read_byte(PMBUS_STATUS_INPUT, &status_input);
    read_byte(PMBUS_STATUS_MFR_SPECIFIC, &status_mfr_specific);
    read_byte(PMBUS_MFR_SPECIFIC_24, &status_phase);

    // suppress weird coms error
    status_byte &= ~0x02;
    status_word &= ~0x0002;

    bool isError = (status_byte || status_word || status_vout || status_iout || status_input || status_mfr_specific || status_phase);

    ESP_LOGIE(!isError, TAG,
              "TPS536X7_status  bytes: %02x, word: %04x, vout: %02x, iout: %02x, input: %02x, mfr_spec: %02x phase: %02x",
              status_byte, status_word, status_vout, status_iout, status_input, status_mfr_specific, status_phase);
}