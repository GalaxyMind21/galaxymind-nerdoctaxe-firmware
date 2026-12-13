#include <algorithm>
#include <math.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "mining.h"
#include "periodic.hpp"

#include "boards/board.h"
#include "fan_controller.h"
#include "global_state.h"
#include "influx_task.h"
#include "nvs_config.h"
#include "serial.h"
#include "gm_health.h"
#include "esp_system.h"

#define POLL_RATE 2000

static const char *TAG = "power_management";

// #define MEASURE_LOOP_TIME

PowerManagementTask::PowerManagementTask()
{
    m_mutex = xSemaphoreCreateRecursiveMutex();
}

void PowerManagementTask::taskWrapper(void *pvParameters)
{
    PowerManagementTask *powerManagementTask = (PowerManagementTask *) pvParameters;
    powerManagementTask->task();
}

void PowerManagementTask::restart()
{
    ESP_LOGW(TAG, "Shutdown requested ...");
    // stops the main task
    lock();

    ESP_LOGW(TAG, "HW lock acquired!");
    // shutdown asics and LDOs before reset
    shutdown();

    ESP_LOGW(TAG, "restart");
    esp_restart();

    // unreachable
    unlock();
}

void PowerManagementTask::shutdown()
{
    lock();
    if (m_board) {
        m_shutdown = true;
        m_board->shutdown();
    }
    unlock();
}

uint16_t PowerManagementTask::getFanRPM(int channel)
{
    return m_fanController.getRPM(channel);
}

void PowerManagementTask::checkCoreVoltageChanged()
{
    static uint16_t last_core_voltage = 0;

    uint16_t core_voltage = m_board->getAsicVoltageMillis();

    if (core_voltage != last_core_voltage) {
        ESP_LOGI(TAG, "setting new vcore voltage to %umV", core_voltage);
        m_board->setVoltage((float) core_voltage / 1000.0);
        last_core_voltage = core_voltage;
    }
}

void PowerManagementTask::checkAsicFrequencyChanged()
{
    static uint16_t last_asic_frequency = 0;

    uint16_t asic_frequency = m_board->getAsicFrequency();

    if (asic_frequency != last_asic_frequency) {
        ESP_LOGI(TAG, "setting new asic frequency to %uMHz", asic_frequency);
        if (!m_board->setAsicFrequency((float) asic_frequency)) {
            ESP_LOGE(TAG, "pll setting not found for %uMHz", asic_frequency);
        }
        last_asic_frequency = asic_frequency;
    }
}

void PowerManagementTask::checkVrFrequencyChanged()
{
    static uint32_t lastVrFrequency = 0;

    uint32_t vrFrequency = m_board->getVrFrequency();
    if (vrFrequency != lastVrFrequency) {
        m_board->setVrFrequency(vrFrequency);
        ESP_LOGI(TAG, "setting version rolling frequency to %luHz", vrFrequency);
        lastVrFrequency = vrFrequency;
    }
}


void PowerManagementTask::logChipTemps()
{
    size_t offset = 0;

    // no chip temp to report
    if (m_board->getMaxChipTemp() == 0.0f) {
        return;
    }

    // Iterate through each ASIC and append its count to the log message
    for (int i = 0; i < m_board->getAsicCount(); i++) {
        offset += snprintf(m_logBuffer + offset, sizeof(m_logBuffer) - offset, "%.2f°C / ", m_board->getChipTemp(i));
    }
    if (offset >= 2) {
        m_logBuffer[offset - 2] = 0; // remove trailing slash
    }

    ESP_LOGI(TAG, "chip temperatures: %s", m_logBuffer);
}

void PowerManagementTask::create_job_timer(TimerHandle_t xTimer)
{
    // Retrieve 'this' pointer from timer ID
    PowerManagementTask *task = (PowerManagementTask *) pvTimerGetTimerID(xTimer);
    if (!task) {
        return;
    }
    task->trigger();
}

void PowerManagementTask::trigger()
{
    pthread_mutex_lock(&m_loop_mutex);
    pthread_cond_signal(&m_loop_cond);
    pthread_mutex_unlock(&m_loop_mutex);
}

bool PowerManagementTask::startTimer()
{
    // Create the timer
    m_timer = xTimerCreate(TAG, pdMS_TO_TICKS(POLL_RATE), pdTRUE, (void *) this, create_job_timer);

    if (m_timer == NULL) {
        ESP_LOGE(TAG, "Failed to create timer");
        return false;
    }

    // Start the timer
    if (xTimerStart(m_timer, 0) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start timer");
        return false;
    }
    return true;
}

void PowerManagementTask::readAndPublishPowerTelemetry()
{
    if (!m_board->isBuckInitialized()) {
        return;
    }

    static Periodic every_15s(sec_to_us(15), /*start_immediately=*/true);

    // request buck telemetry
    if (every_15s.due()) {
        m_board->requestBuckTelemtry();
    }

    float vin = m_board->getVin();
    float iin = m_board->getIin();
    float pin = m_board->getPin();
    float pout = m_board->getPout();
    float vout = m_board->getVout();
    float iout = m_board->getIout();

    m_vrTemp = m_board->getVRTemp();
    m_vrTempInt = m_board->getVRTempInt();

    ESP_LOGI(TAG, "vin: %.2f, iin: %.2f, pin: %.2f, vout: %.2f, iout: %.2f, pout: %.2f, vr-temp: %.2f, vr-temp-int: %.2f", vin, iin,
             pin, vout, iout, pout, m_vrTemp, m_vrTempInt);

    influx_task_set_pwr(vin, iin, pin, vout, iout, pout);

    // currently only implemented for boards with TPS536x7
    uint32_t status = 0;
    Board::Error error = m_board->getFault(&status);
    if (error != Board::Error::NONE) {
        SYSTEM_MODULE.setBoardError(error, status);
        m_board->setVoltage(0.0);
    }

    m_voltage = vin * 1000.0;
    m_current = iin * 1000.0;
    m_power = pin;
}

void PowerManagementTask::applyAsicSettings()
{
    // not available when asics are shutdown
    if (m_shutdown) {
        return;
    }

    // don't change frequency or voltage if
    // asics haven't been initialized
    if (!m_board->isInitialized()) {
        return;
    }

    // Galaxy Mind: never re-energize the ASICs after a latched board error (overheat, VR fault)
    if (SYSTEM_MODULE.getBoardError() != Board::Error::NONE) {
        return;
    }

    // Galaxy Mind thermal governor: effective = user target minus governor steps
    // (25 MHz and 10 mV per step; at most -150 MHz / -60 mV)
    GM::GovState &g = GM::gov();
    int tF = m_board->getAsicFrequency();
    int tV = m_board->getAsicVoltageMillis();
    int steps = std::max(0, std::min(g.steps, g.maxSteps));
    int effF = tF;
    int effV = tV;
    if (steps > 0) {
        effF = ((tF - steps * 25) / 25) * 25;
        effF = std::max(effF, std::min(tF, 300));
        int vFloor = std::min(tV, std::max(tV - 60, 1000));
        effV = std::max(tV - steps * 10, vFloor);
    }
    g.effFreq = effF;
    g.effVolt = effV;

    bool goingDown = m_lastAppliedFreq && effF < m_lastAppliedFreq;
    auto applyFreq = [&]() {
        if (effF != m_lastAppliedFreq) {
            ESP_LOGI(TAG, "setting new asic frequency to %dMHz (target %dMHz)", effF, tF);
            if (!m_board->setAsicFrequency((float) effF)) {
                ESP_LOGE(TAG, "pll setting not found for %dMHz", effF);
            }
            m_lastAppliedFreq = effF;
        }
    };
    auto applyVolt = [&]() {
        if (effV != m_lastAppliedVolt) {
            ESP_LOGI(TAG, "setting new vcore voltage to %dmV (target %dmV)", effV, tV);
            m_board->setVoltage((float) effV / 1000.0);
            m_lastAppliedVolt = effV;
        }
    };
    // lower frequency before voltage when stepping down, raise voltage first when stepping up
    if (goingDown) {
        applyFreq();
        applyVolt();
    } else {
        applyVolt();
        applyFreq();
    }

    // check if version rolling frequency changed
    checkVrFrequencyChanged();
}

// Galaxy Mind thermal governor. Steps frequency/voltage down before the hard overheat trip and
// back up toward the user target once temperatures have been comfortably low for a while.
void PowerManagementTask::runGovernor()
{
    GM::GovState &g = GM::gov();
    int64_t now = esp_timer_get_time() / 1000000LL;

    if (!GM::govEnabled()) {
        if (g.steps) {
            g.steps = 0;
            strlcpy(g.last, "disabled - back to target", sizeof(g.last));
        }
        return;
    }
    if (m_shutdown || !m_board->isInitialized() || SYSTEM_MODULE.getBoardError() != Board::Error::NONE) {
        return;
    }

    float asic = m_chipTempMax;
    float vr = m_vrTemp;
    int margin = GM::govMargin();
    int hyst = GM::govHysteresis();
    // limits come from the fan-channel overheat settings (NVS); boards with a single fan channel
    // still get VR protection from the stored ch1 limit
    int asicLim = m_fanController.getOverheatTemp(0);
    int vrLim = m_fanController.getOverheatTemp(1);
    if (!asicLim) asicLim = Config::getFanOverheatTemp(0);
    if (!vrLim) vrLim = Config::getFanOverheatTemp(1);
    // ignore sensors that are absent or not reporting (0 / NaN)
    if (!(asic > 1.0f)) asic = 0.0f;
    if (!(vr > 1.0f)) vr = 0.0f;

    bool critical = (vrLim && vr >= vrLim - 2) || (asicLim && asic >= asicLim - 2);
    bool hot = (vrLim && vr >= vrLim - margin) || (asicLim && asic >= asicLim - margin);
    bool cool = (!vrLim || vr <= vrLim - margin - hyst) && (!asicLim || asic <= asicLim - margin - hyst);

    if (critical && g.steps < g.maxSteps && now - m_govLastChange >= 4) {
        g.steps = std::min(g.maxSteps, g.steps + 2);
        g.throttles++;
        m_govLastChange = now;
        snprintf(g.last, sizeof(g.last), "critical: -%d steps (VR %.0f/%d, ASIC %.0f/%d)", g.steps, vr, vrLim, asic, asicLim);
        GM::logEvent("THROTTLE", (uint32_t) g.steps, false);
    } else if (hot && g.steps < g.maxSteps && now - m_govLastChange >= 30) {
        g.steps++;
        g.throttles++;
        m_govLastChange = now;
        snprintf(g.last, sizeof(g.last), "hot: -%d steps (VR %.0f/%d, ASIC %.0f/%d)", g.steps, vr, vrLim, asic, asicLim);
        GM::logEvent("THROTTLE", (uint32_t) g.steps, false);
    }

    if (cool) {
        if (!m_govCoolSince) m_govCoolSince = now;
        if (g.steps > 0 && now - m_govCoolSince >= 120 && now - m_govLastChange >= 120) {
            g.steps--;
            g.releases++;
            m_govLastChange = now;
            m_govCoolSince = now;
            snprintf(g.last, sizeof(g.last), "cooled: -%d steps (VR %.0f, ASIC %.0f)", g.steps, vr, asic);
            GM::logEvent("RELEASE", (uint32_t) g.steps, false);
        }
    } else {
        m_govCoolSince = 0;
    }
    if (g.steps != 0) {
        ESP_LOGW(TAG, "GM governor: %d step(s) active, %s", g.steps, g.last);
    }
}

// Galaxy Mind stall watchdog: restart if no hashrate or no accepted shares for N minutes.
void PowerManagementTask::runStallWatchdog()
{
    static int64_t lastHash = 0, lastShare = 0;
    static uint64_t lastShares = 0;
    int64_t now = esp_timer_get_time() / 1000000LL;
    if (!lastHash) { lastHash = lastShare = now; }

    uint16_t stallMin = GM::stallMinutes();
    if (!stallMin || !STRATUM_MANAGER || m_shutdown || !m_board->isInitialized() ||
        SYSTEM_MODULE.getBoardError() != Board::Error::NONE) {
        lastHash = lastShare = now;
        return;
    }

    uint64_t shares = STRATUM_MANAGER->getSharesAccepted();
    if (shares != lastShares) {
        lastShares = shares;
        lastShare = now;
        if (now > 1800) GM::stallRestarts() = 0; // healthy for 30 min -> reset cap
    }
    if (SYSTEM_MODULE.getCurrentHashrate() > 0.1f) {
        lastHash = now;
    }
    if (now < 600) return; // grace period after boot

    int64_t limit = (int64_t) stallMin * 60;
    bool noHash = now - lastHash > limit;
    bool noShares = now - lastShare > limit;
    if ((noHash || noShares) && GM::stallRestarts() < 3) {
        GM::stallRestarts()++;
        GM::countAutoRestart();
        GM::logEvent("STALL", noHash ? 1 : 2);
        ESP_LOGE(TAG, "GM: stall detected (%s for %d min) - restart %lu/3", noHash ? "no hashrate" : "no accepted shares", stallMin,
                 (unsigned long) GM::stallRestarts());
        restart();
    }
}

void PowerManagementTask::requestChipTemps()
{
    // temperature measurements don't work before ASICs
    // are initialized
    if (!m_board->isInitialized()) {
        return;
    }

    m_board->requestChipTemps();
}

void PowerManagementTask::task()
{
    m_board = SYSTEM_MODULE.getBoard();

    // use manual invert polarity setting
    bool invert = m_board->isInvertFanPolarityEnabled();

    m_board->setFanPolarity(invert);

    m_fanController.init(m_board, POLL_RATE);

    vTaskDelay(pdMS_TO_TICKS(1000));
    startTimer();

    uint64_t last_time = esp_timer_get_time();
    while (1) {
        pthread_mutex_lock(&m_loop_mutex);
        pthread_cond_wait(&m_loop_cond, &m_loop_mutex); // Wait for the timer
        pthread_mutex_unlock(&m_loop_mutex);

        uint64_t start = esp_timer_get_time();
        lock();

        applyAsicSettings();

        // request chip temps
        requestChipTemps();

        logChipTemps();

        readAndPublishPowerTelemetry();

        // collect temperatures
        // get the max of all asic measuring temp sensors
        float tmp1075Max = 0.0f;
        for (int i = 0; i < m_board->getNumTempSensors(); i++) {
            float tmp = m_board->getTemperature(i);
            if (tmp) {
                ESP_LOGI(TAG, "Temperature %d: %.2f C", i, tmp);
            }
            tmp1075Max = std::max(tmp1075Max, tmp);
        }

        // get max temp of all chips
        // returns 0 if not available on the hardware
        float intChipTempMax = m_board->getMaxChipTemp();

#ifdef NERDQAXEPLUS
        // NQ+ needs special care - the reading of chip internal temp sensors is way
        // too slow for the PID, so we need to stay compatible.
        // we use the max temp of board temp sensors and ASICs
        // note: m_chipTempMax is not mutexed, single assignment required
        m_chipTempMax = std::max(tmp1075Max, intChipTempMax);
#else
        // on other devices that have the TMUX like the QX we only use
        // the chip temps for the PID
        // note: m_chipTempMax is not mutexed, single assignment required
        m_chipTempMax = intChipTempMax ? intChipTempMax : tmp1075Max;
#endif

        influx_task_set_temperature(m_chipTempMax, m_vrTemp);

        // Run fan controller (reads RPM, drives fans, updates overheat flags)
        m_fanController.update(m_chipTempMax, m_vrTemp);

        // Galaxy Mind: thermal governor + stall watchdog
        {
            int before = GM::gov().steps;
            runGovernor();
            if (GM::gov().steps != before) {
                applyAsicSettings();
            }
            runStallWatchdog();
        }

        // Shutdown if any fan channel reports overheat
        if (m_fanController.isOverheated(0) || m_fanController.isOverheated(1)) {
            uint32_t status = ((uint32_t) m_chipTempMax << 24) | ((uint32_t) m_fanController.getOverheatTemp(0) << 16) |
                              ((uint32_t) m_vrTemp << 8) | ((uint32_t) m_fanController.getOverheatTemp(1));

            // over temperature — ASIC takes priority over VReg-only
            Board::Error overheatErr = Board::Error::VREG_TEMP_FAULT;
            if (m_fanController.isOverheated(0)) overheatErr = Board::Error::TEMP_FAULT;
            SYSTEM_MODULE.setBoardError(overheatErr, status);
            if (!m_overheatLogged) {
                m_overheatLogged = true;
                GM::logEvent("OVERHEAT", status);
            }

            // disables the buck
            m_board->setVoltage(0.0);
            ESP_LOGE(TAG, "System overheated (chip=%.1f°C/thresh=%d°C vr=%.2f°C/thresh=%d°C) - Shutting down asic voltage",
                     m_chipTempMax, m_fanController.getOverheatTemp(0), m_vrTemp, m_fanController.getOverheatTemp(1));
        }
        influx_set_fan(m_fanController.getSpeedPerc(0), (float) m_fanController.getRPM(0), m_fanController.getSpeedPerc(1),
                       (float) m_fanController.getRPM(1));
        unlock();
#ifdef MEASURE_LOOP_TIME
        // checks if loop takes too much time
        uint64_t end = esp_timer_get_time();
        uint64_t duration = (end - start) / 1000llu;
        uint64_t interval = (start - last_time) / 1000llu;
        if (duration > POLL_RATE) {
            ESP_LOGE(TAG, "loop taking more then %dms (%llums, interval: %llu)", POLL_RATE, duration, interval);
        }
        last_time = start;
#endif
    }
}
