#include <Arduino.h>
#include "tdeck_pins.h"
#include "app_config.h"
#include "fs_storage.h"
#include "tdeck_hw.h"
#include "reticulum_transport.h"
#include "ui_wadastyle.h"
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <time.h>
#include <stdlib.h>
#include <nvs.h>

// BLE is OFF by default (Dec 28 stage-7 Wi-Fi crash): the BT controller
// reservation + NimBLE host starved esp_wifi_init of internal RAM and IDF
// aborted inside Wi-Fi startup. initArduino() runs nvs_flash_init() BEFORE
// btInUse(), so read the opt-in straight from NVS here: only keep BT
// controller memory if the user explicitly enabled BLE in Setup (after the
// bleOffV1 migration). Otherwise return false and Arduino releases the BT
// controller memory to the heap for Wi-Fi/TCP/protocol.
bool gIntermeshBtMemReleased = true;
// Set when the previous boot died inside NimBLE init (bleTry marker left
// set): BLE is auto-disabled for this boot so it can never bootloop.
bool gIntermeshBleCrashRecovered = false;
extern "C" bool btInUse() {
    bool keep = false;
    nvs_handle_t h;
    if (nvs_open("intermesh", NVS_READWRITE, &h) == ESP_OK) {
        uint8_t migrated = 0, ble = 0, bleTry = 0;
        uint32_t stage = 0;
        nvs_get_u8(h, "bleOffV1", &migrated);
        nvs_get_u8(h, "ble", &ble);
        nvs_get_u8(h, "bleTry", &bleTry);
        nvs_get_u32(h, "bootStage", &stage);
        // Crash evidence: bleTry marker OR last boot died at/after stage 8
        // (marker was cleared once advertising started, so a connect-time
        // crash left stage=8 with bleTry=0 and looped). Auto-disable the
        // persisted opt-in HERE, before the keep/release decision, in NVS
        // itself - config/JSON merge later cannot resurrect it.
        if (bleTry || stage == 8) {
            gIntermeshBleCrashRecovered = true;
            nvs_set_u8(h, "ble", 0);
            nvs_set_u8(h, "bleTry", 0);
            nvs_commit(h);
            ble = 0;
        }
        keep = migrated && ble;
        nvs_close(h);
    }
    gIntermeshBtMemReleased = !keep;
    return keep;
}

static AppConfig appCfg;
static GpsStatus gpsStatus;
static float     batVolts  = 4.0f;
static int       batPct    = 100;
static uint32_t  lastBatMs = 0;
static uint32_t  bootStartMs = 0;
static bool      stableMarked = false;

// Bootloop guard, persisted in NVS (RTC memory alone was wiped by power
// cuts / Launcher flashing, so safe mode never reliably triggered, and the
// old safe mode still ran Wi-Fi + protocol FFI - the crashing subsystems).
// Streak increments every boot, clears only after 15 s of stable runtime.
// At >=3, safe mode = UI ONLY: no GPS, audio, Wi-Fi, BLE, protocol, weather.
RTC_DATA_ATTR static uint32_t rtcBootStreak = 0;
RTC_DATA_ATTR static uint32_t rtcLastStage = 0;
bool gIntermeshSafeMode = false;
static uint32_t bootStreak = 0;
static uint32_t prevBootStage = 0;

static void nvsSaveBoot(uint32_t streak, uint32_t stage) {
    Preferences p;
    if (p.begin("intermesh", false)) {
        p.putUInt("bootStreak", streak);
        p.putUInt("bootStage", stage);
        p.end();
    }
}

// Record the stage BEFORE entering it, in NVS: if we crash inside it, the
// next boot knows exactly which subsystem killed us (serial + chat memo).
static void bootStage(uint32_t stage, const char* name, uint8_t pct, bool splash = true) {
    rtcLastStage = stage;
    nvsSaveBoot(bootStreak, stage);
    esp_task_wdt_reset();
    Serial.printf("[BOOT] stage %u %s heap int=%u (largest %u) psram=%u streak=%u safe=%d\n",
                  (unsigned)stage, name,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                  (unsigned)bootStreak, (int)gIntermeshSafeMode);
    Serial.flush();
    if (splash) hwShowBootSplash(name, pct);
    yield();
}

void setup() {
    Serial.begin(115200);
    // Central Time with DST rules from the first second, so GPS/NTP epoch
    // renders as local time (unset TZ printed UTC: 12:06AM at 6:07pm CST).
    setenv("TZ", "CST6CDT,M3.2.0,M11.1.0", 1);
    tzset();
    bootStartMs = millis();
    disableLoopWDT();

    // --- bootloop guard: read + increment streak in NVS first thing ---
    {
        Preferences p;
        uint32_t nvsStreak = 0;
        if (p.begin("intermesh", false)) {
            nvsStreak = p.getUInt("bootStreak", 0);
            prevBootStage = p.getUInt("bootStage", 0);
            p.end();
        }
        bootStreak = max(nvsStreak, rtcBootStreak) + 1;
        rtcBootStreak = bootStreak;
        gIntermeshSafeMode = bootStreak >= 3;
        nvsSaveBoot(bootStreak, 0);
    }
    Serial.printf("\n[BOOT] INTERmesh reset_reason=%d streak=%u prev_stage=%u safe=%d\n",
                  (int)esp_reset_reason(), (unsigned)bootStreak,
                  (unsigned)prevBootStage, (int)gIntermeshSafeMode);
    Serial.flush();

    hwInitEarlyPowerAndSPI();

    appCfg.brightness = 255;
    {
        Preferences bootPrefs;
        if (bootPrefs.begin("intermesh", true)) {
            appCfg.brightness = bootPrefs.getUChar("brt", 255);
            bootPrefs.end();
        }
        if (appCfg.brightness < 30) appCfg.brightness = 30;
    }
    hwInitDisplayAndInputs(appCfg.brightness);
    bootStage(1, "Mounting File System...", 15);

    bool sdOk = hwInitSDCard();
    fsInit(sdOk);
    configLoad(appCfg);
    {
        Preferences mig;
        if (mig.begin("intermesh", false)) {
            if (!mig.getBool("brt100", false)) {
                appCfg.brightness = 255;
                mig.putBool("brt100", true);
                mig.end();
                configSave(appCfg);
            } else mig.end();
        }
    }
    if (gIntermeshSafeMode) appCfg.brightness = 255;
    hwSetBrightness(appCfg.brightness);
    if (gIntermeshBleCrashRecovered) { // unconditional: also clears stale marker
        // Previous boot crashed/hung inside NimBLE init. Break the cycle:
        // BLE off (persisted), BT memory already released for Wi-Fi.
        appCfg.blePeerEnabled = false;
        configSave(appCfg);
        {
            Preferences bp;
            if (bp.begin("intermesh", false)) { bp.putUChar("bleTry", 0); bp.end(); }
        }
        Serial.println("[BLE] previous NimBLE init crashed - BLE auto-disabled");
    }
    fsEnsureDefaultAssets(appCfg);
    bootStage(2, "Filesystem ready", 30);

    // UI first, and setup() ENDS here. Every radio/FFI/audio subsystem is
    // deferred to the staged state machine in loop() after the UI has been
    // stable 2 s+, one subsystem per step. A crash in any one of them now
    // (a) cannot take the interface with it, (b) is named by the NVS stage
    // marker on next boot, and (c) trips safe mode after 3 tries.
    bootStage(3, "Building interface...", 45);
    uiInit(&appCfg);
    bootStage(4, gIntermeshSafeMode ? "SAFE MODE - UI only" : "Interface ready", 60);

    transport.beginDeferred(appCfg);
    if (gIntermeshBleCrashRecovered)
        transport.addSystemMemo("Bluetooth crashed during startup last boot, "
                                "so it was turned OFF to stop the boot loop. "
                                "Wi-Fi/Reticulum run normally; re-enable "
                                "Bluetooth in the app drawer to try again.");
    if (gIntermeshSafeMode) {
        transport.addSystemMemo(
            "SAFE MODE: previous boots crashed during startup (last stage " +
            String((unsigned)prevBootStage) + "). Wi-Fi/Bluetooth/Reticulum are "
            "OFF so the device stays usable. Tap 'Retry radios now' "
            "below - no reboot needed.");
    } else if (bootStreak > 1) {
        transport.addSystemMemo(
            "Recovered from a startup crash (boot streak " +
            String((unsigned)bootStreak) + ", last stage " +
            String((unsigned)prevBootStage) + "). Starting subsystems one at "
            "a time; watch the stage messages.");
    }

    uiForceRedraw();
    batVolts = hwReadBatteryVoltage();
    batPct   = hwBatteryPercent(batVolts);
    Serial.printf("[BOOT] setup done in %u ms (transport deferred) heap int=%u psram=%u\n",
                  (unsigned)(millis() - bootStartMs),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

// Staged subsystem bring-up. One step per interval, each heap-checked and
// fail-safe inside transport; a skipped step retries a few times, then is
// left off (memo shown) instead of looping the boot.
enum BootStep { BS_WAIT_UI, BS_GPS, BS_AUDIO, BS_WIFI, BS_BLE, BS_PROTOCOL,
                BS_CHIME, BS_DONE };
static BootStep bootStep = BS_WAIT_UI;
static uint32_t bootStepAtMs = 0;
static int      bootStepRetries = 0;

static void runBootStages() {
    if (gIntermeshSafeMode || bootStep == BS_DONE) return;
    uint32_t now = millis();
    if (now < bootStepAtMs) return;

    switch (bootStep) {
    case BS_WAIT_UI:
        if (now - bootStartMs < 2000) return; // UI stable 2 s first
        bootStep = BS_AUDIO; bootStepAtMs = now; bootStepRetries = 0;
        break;
    case BS_GPS:
        bootStage(5, "Starting GPS...", 70, false);
        hwInitGPS();
        transport.addSystemMemo("Stage: GPS started.");
        bootStep = BS_WIFI; bootStepAtMs = now + 400; bootStepRetries = 0; // Wi-Fi first: priority over BLE
        break;
    case BS_AUDIO:
        bootStage(6, "Startup audio...", 76, false);
        // Startup chime: once, right after UI is up (user-liked sequence).
        static bool chimePlayed = false;
        if (!chimePlayed) { chimePlayed = true;
            if (!appCfg.audioMuted) hwPlayStartupSound(appCfg.audioMuted); }
        bootStep = BS_GPS; bootStepAtMs = millis() + 400; bootStepRetries = 0;
        break;
    case BS_WIFI:
        bootStage(7, "Starting Wi-Fi...", 82, false);
        if (transport.stepWiFi()) {
            transport.addSystemMemo(appCfg.wifiSsid.isEmpty()
                ? "Stage: Wi-Fi setup portal (no saved network yet)."
                : "Stage: Wi-Fi connecting to saved network (reconnect is automatic).");
            bootStep = BS_PROTOCOL; bootStepAtMs = now + 1500; bootStepRetries = 0;
        } else if (++bootStepRetries >= 3) {
            bootStep = BS_PROTOCOL; bootStepAtMs = now + 1000; bootStepRetries = 0;
        } else bootStepAtMs = now + 3000;
        break;
    case BS_BLE: // retired: BLE is manual-start only, never in boot stages
        bootStep = BS_CHIME; bootStepAtMs = now; break;
    case BS_PROTOCOL:
        bootStage(9, "Starting Reticulum protocol...", 94, false);
        transport.stepProtocol(); // fail-safe inside; memo on failure
        if (transport.stats().protocolReady)
            transport.addSystemMemo("Stage: IRC + APRS-IS ready. Open the irc chat or aprs-is app.");
        bootStep = BS_CHIME; bootStepAtMs = now + 1000; bootStepRetries = 0; // BLE never auto-starts
        break;
    case BS_CHIME:
        bootStage(10, "Audio chime driver...", 98, false);
        hwInitAudio();
        bootStep = BS_DONE;
        uiMaybeShowWizard(); // wizard only after transport stages finish
        Serial.println("[BOOT] all stages done");
        break;
    default:
        bootStep = BS_DONE;
        break;
    }
}

// Safe-mode 'Retry radios now': leave safe mode in place and run the staged
// bring-up (Wi-Fi -> protocol -> BLE-if-opted-in) without a reboot. Streak
// is set to 2 so a crash during retry re-enters safe mode next boot.
void intermeshRetryRadios() {
    if (!gIntermeshSafeMode) return;
    gIntermeshSafeMode = false;
    bootStreak = 2;
    rtcBootStreak = 2;
    nvsSaveBoot(2, 4);
    stableMarked = false;
    bootStartMs = millis();
    bootStep = BS_WAIT_UI;
    bootStepAtMs = 0;
    bootStepRetries = 0;
    transport.addSystemMemo("Retrying radios now: Wi-Fi for IRC/APRS"
                            " (Bluetooth only if enabled in Setup).");
    Serial.println("[BOOT] safe-mode retry radios requested");
}

void loop() {
    uiTick(gpsStatus, batVolts, batPct); // input first, always
    runBootStages();
    // If the Wi-Fi stage was skipped (heap) and retries ran out, keep
    // trying every 10 s once stages are done - normal boot must end up
    // connected to the saved network, not parked at NoWiFi. Never in
    // safe mode (radios stay off there by design).
    if (!gIntermeshSafeMode && bootStep == BS_DONE && !transport.wifiStarted() &&
        !appCfg.wifiSsid.isEmpty()) {
        static uint32_t lastWifiRetryMs = 0;
        if (millis() - lastWifiRetryMs > 10000) {
            lastWifiRetryMs = millis();
            Serial.println("[BOOT] retrying Wi-Fi stage");
            transport.stepWiFi();
        }
    }
    if (!gIntermeshSafeMode && bootStep != BS_WAIT_UI && bootStep != BS_AUDIO) hwUpdateGPS(gpsStatus);
    transport.setGpsFix(gpsStatus.hasFix, gpsStatus.lat, gpsStatus.lon, gpsStatus.epochUtc);
    transport.loop(); // internally gated per started subsystem

    // Safe mode (UI only, nothing risky running) clears after 5 s stable so
    // the next boot retries radios without a long wait; normal boots need
    // 15 s with all subsystems up before the guard clears.
    if (!stableMarked && millis() - bootStartMs > (gIntermeshSafeMode ? 5000 : 15000)) {
        stableMarked = true;
        bootStreak = 0;
        rtcBootStreak = 0;
        nvsSaveBoot(0, 10); // stable runtime: clear bootloop guard (NVS + RTC)
        Serial.println("[BOOT] stable, bootloop guard cleared");
        if (gIntermeshSafeMode)
            transport.addSystemMemo("Safe mode stable. Tap 'Retry radios "
                                    "now' to start Wi-Fi/Reticulum.");
    }

    if (transport.consumeNewIncomingAlert()) {
        hwPlayMessageSound(appCfg.audioMuted); // LXMF + public room chats
    }

    if (millis() - lastBatMs > 3000) {
        lastBatMs = millis();
        batVolts  = hwReadBatteryVoltage();
        batPct    = hwBatteryPercent(batVolts);
    }

    delay(2);
}
