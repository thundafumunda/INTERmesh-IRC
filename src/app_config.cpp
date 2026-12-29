#include "app_config.h"
#include "fs_storage.h"
#include <Preferences.h>

static Preferences prefs;

void configLoad(AppConfig& cfg) {
    // 1. Load baseline from NVS (always works even without SD/LittleFS)
    prefs.begin("intermesh", true);
    cfg.nodeName       = prefs.getString("name", cfg.nodeName);
    cfg.wifiSsid       = prefs.getString("ssid", cfg.wifiSsid);
    cfg.wifiPass       = prefs.getString("pass", cfg.wifiPass);
    cfg.tcpHost        = prefs.getString("host", cfg.tcpHost);
    cfg.tcpPort        = prefs.getUShort("port", cfg.tcpPort);
    cfg.localTcpServer = prefs.getBool("srv", cfg.localTcpServer);
    cfg.blePeerEnabled = prefs.getBool("ble", cfg.blePeerEnabled);
    cfg.audioMuted     = prefs.getBool("mute", cfg.audioMuted);
    cfg.brightness     = prefs.getUChar("brt", cfg.brightness);
    cfg.setupDone      = prefs.getBool("setup", cfg.setupDone);
    cfg.shareCityLoc   = prefs.getBool("shareloc", cfg.shareCityLoc);
    cfg.publicJoined   = prefs.getBool("pubjoin", cfg.publicJoined);
    cfg.autoSwitchActive = prefs.getBool("autosw", cfg.autoSwitchActive);
    cfg.ircNick = prefs.getString("ircnick", cfg.ircNick);
    cfg.ircPass = prefs.getString("ircpass", cfg.ircPass);
    cfg.ircChannel = prefs.getString("ircchan", cfg.ircChannel);
    cfg.aprsCall = prefs.getString("aprscall", cfg.aprsCall);
    cfg.aprsSsid = prefs.getUChar("aprsssid", cfg.aprsSsid);
    cfg.aprsBeacon = prefs.getBool("aprsbcn", cfg.aprsBeacon);
    prefs.end();

    // 2. If /INTERmesh/config.json exists on SD or LittleFS (e.g. edited via
    //    bmorcelli/Launcher WUI), let the filesystem config take priority!
    fsLoadConfigJson(cfg);

    // 3. One-time migration (Dec 28 stage-7 Wi-Fi crash): BLE defaulted ON
    //    and its controller/host RAM starved esp_wifi_init into aborting.
    //    Force BLE OFF once, whatever old NVS/JSON said; after that the
    //    Setup toggle is the user's explicit opt-in and sticks.
    prefs.begin("intermesh", false);
    if (!prefs.getBool("bleOffV1", false)) {
        cfg.blePeerEnabled = false;
        prefs.putBool("bleOffV1", true);
        prefs.putBool("ble", false);
        prefs.end();
        fsSaveConfigJson(cfg); // rewrite JSON so it cannot re-enable BLE
    } else prefs.end();
    // One-time migration Dec 28: Ratspeak entry node has no public
    // room hub ("no such room"); RMAP backbone + hub has live rooms.
    prefs.begin("intermesh", false);
    if (!prefs.getBool("rmapDefV1", false)) {
        if (cfg.tcpHost.indexOf("ratspeak.org") >= 0) { cfg.tcpHost = "rmap.world"; cfg.tcpPort = 4242; }
        prefs.putBool("rmapDefV1", true);
        prefs.putString("host", cfg.tcpHost); prefs.putUShort("port", cfg.tcpPort);
        prefs.end(); fsSaveConfigJson(cfg);
    } else prefs.end();
}

void configSave(const AppConfig& cfg) {
    prefs.begin("intermesh", false);
    prefs.putString("name", cfg.nodeName);
    prefs.putString("ssid", cfg.wifiSsid);
    prefs.putString("pass", cfg.wifiPass);
    prefs.putString("host", cfg.tcpHost);
    prefs.putUShort("port", cfg.tcpPort);
    prefs.putBool("srv", cfg.localTcpServer);
    prefs.putBool("ble", cfg.blePeerEnabled);
    prefs.putBool("mute", cfg.audioMuted);
    prefs.putUChar("brt", cfg.brightness);
    prefs.putBool("setup", cfg.setupDone);
    prefs.putBool("shareloc", cfg.shareCityLoc);
    prefs.putBool("pubjoin", cfg.publicJoined);
    prefs.putBool("autosw", cfg.autoSwitchActive);
    prefs.putString("ircnick", cfg.ircNick);
    prefs.putString("ircpass", cfg.ircPass);
    prefs.putString("ircchan", cfg.ircChannel);
    prefs.putString("aprscall", cfg.aprsCall);
    prefs.putUChar("aprsssid", cfg.aprsSsid);
    prefs.putBool("aprsbcn", cfg.aprsBeacon);
    prefs.end();

    // Mirror to SD / LittleFS config.json so it is visible in Launcher WUI
    fsSaveConfigJson(cfg);
}
