// INTERmesh-IRC fork: Reticulum/Ratspeak/BLE removed from the build.
// This stub provides Wi-Fi (hotspot), scan, setup portal, NTP and weather
// behind the old transport API so UI/main compile unchanged in shape.
// Reticulum code remains in the repo (reticulum_transport.cpp, lib/) but
// is excluded via build_src_filter in platformio.ini.
#include "reticulum_transport.h"
#include "fs_storage.h"
#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>

ReticulumTransport transport;
const PublicChannel PUBLIC_CHANNELS[] = {};
const size_t PUBLIC_CHANNEL_COUNT = 0;
const RrcPreset RRC_PRESETS[] = {};
const size_t RRC_PRESET_COUNT = 0;

static WebServer* portal = nullptr;

void ReticulumTransport::begin(const AppConfig& cfg) { beginDeferred(cfg); stepWiFi(); }
void ReticulumTransport::beginDeferred(const AppConfig& cfg) { _cfg = cfg; _begun = true; loadWeatherCache(); }
bool ReticulumTransport::stepBLE() { return false; }
bool ReticulumTransport::manualStartBle() {
    addSystemMemo("Bluetooth/Reticulum removed in INTERmesh-IRC build. Use IRC + APRS-IS over Wi-Fi.");
    return false;
}
bool ReticulumTransport::stepProtocol() { _protocolAttempted = true; return false; }
void ReticulumTransport::setBleEnabled(bool) {}
void ReticulumTransport::addSystemMemo(const String& text) {
    ChatMessage m; m.peerHash = "system"; m.senderLabel = "INTERmesh"; m.body = text;
    _messages.push_back(m);
    while (_messages.size() > 60) _messages.erase(_messages.begin());
    _chatDirty = true; _uiDirty = true;
}
void ReticulumTransport::reconfigure(const AppConfig& cfg) {
    bool wifiChanged = cfg.wifiSsid != _cfg.wifiSsid || cfg.wifiPass != _cfg.wifiPass;
    _cfg = cfg;
    if (wifiChanged && cfg.wifiSsid.length()) connectWifi(cfg.wifiSsid, cfg.wifiPass);
    else if (!_wifiStarted && cfg.wifiSsid.length()) stepWiFi();
}
bool ReticulumTransport::stepWiFi() {
    if (_wifiStarted) return true;
    WiFi.persistent(false);
    WiFi.setSleep(false);
    if (_cfg.wifiSsid.isEmpty()) { startSetupPortal(); _wifiStarted = true; return true; }
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(_cfg.wifiSsid.c_str(), _cfg.wifiPass.c_str());
    _wifiStarted = true;
    return true;
}
void ReticulumTransport::connectWifi(const String& ssid, const String& pass) {
    _cfg.wifiSsid = ssid; _cfg.wifiPass = pass;
    stopSetupPortal();
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(ssid.c_str(), pass.c_str());
    _wifiStarted = true;
    addSystemMemo("Connecting to Wi-Fi " + ssid + "...");
}
void ReticulumTransport::startWifiScan() {
    if (_wifiScanning) return;
    _wifiScanning = true;
    WiFi.scanNetworks(true);
}
bool ReticulumTransport::wifiScanReady() { return !_wifiScanning && !_wifiNetworks.empty(); }
void ReticulumTransport::startSetupPortal() {
    if (portal) return;
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP("INTERmesh-Setup");
    portal = new WebServer(80);
    portal->on("/", [this]() {
        portal->send(200, "text/html",
            "<h1>INTERmesh Wi-Fi setup</h1><form method=POST action=/save>"
            "SSID <input name=ssid><br>Password <input name=pass type=password><br>"
            "<input type=submit value=Save></form>");
    });
    portal->on("/save", HTTP_POST, [this]() {
        _cfg.wifiSsid = portal->arg("ssid");
        _cfg.wifiPass = portal->arg("pass");
        configSave(_cfg);
        portal->send(200, "text/html", "Saved. Connecting...");
        connectWifi(_cfg.wifiSsid, _cfg.wifiPass);
    });
    portal->begin();
    _stats.setupPortalActive = true;
    _uiDirty = true;
}
void ReticulumTransport::stopSetupPortal() {
    if (portal) { portal->stop(); delete portal; portal = nullptr; }
    _stats.setupPortalActive = false;
}
void ReticulumTransport::setGpsFix(bool fix, double lat, double lon, uint32_t epochUtc) {
    _gpsFix = fix; if (fix) { _gpsLat = lat; _gpsLon = lon; }
    if (epochUtc > 1700000000 && time(nullptr) < 1700000000) {
        struct timeval tv = {(time_t)epochUtc, 0};
        settimeofday(&tv, nullptr);
    }
}
String ReticulumTransport::fuzzedCityText() const {
    return _stats.cityLabel.length() ? _stats.cityLabel : String("Norfolk area");
}
void ReticulumTransport::cacheMapTile() { _stats.mapTileStatus = "Map tile: IRC build (schematic)"; }
void ReticulumTransport::joinChannel(const String&, uint16_t) {
    addSystemMemo("Reticulum removed in this build - use IRC/APRS apps.");
}
void ReticulumTransport::joinPreset(size_t) {}
void ReticulumTransport::rrcJoinPublic() {}
void ReticulumTransport::rrcDisconnectPublic() {}
void ReticulumTransport::rrcNextHub() {}
String ReticulumTransport::rrcNick() const { return _cfg.ircNick; }
bool ReticulumTransport::sendAnnounce() { return false; }
bool ReticulumTransport::sendMessage(const String&, const String&) { return false; }
bool ReticulumTransport::sendPublicMessage(const String&, const String&) { return false; }
bool ReticulumTransport::isContact(const String&) const { return false; }
int ReticulumTransport::addContact(const String&, const String&, const String&, const String&) { return -2; }
bool ReticulumTransport::removeContact(const String&) { return false; }
void ReticulumTransport::setAutoSwitchActive(bool on) { _cfg.autoSwitchActive = on; configSave(_cfg); }
bool ReticulumTransport::consumeUiDirty() { bool d = _uiDirty; _uiDirty = false; return d; }
bool ReticulumTransport::consumeNewIncomingAlert() { bool a = _incomingAlert; _incomingAlert = false; return a; }
void ReticulumTransport::handleIncomingRawPacket(const uint8_t*, size_t, const char*) {}
void ReticulumTransport::loadContacts() {}
bool ReticulumTransport::saveContacts() { return false; }
void ReticulumTransport::seedContactKeys() {}
bool ReticulumTransport::rrcTryNextRoom(const char*) { return false; }
int ReticulumTransport::rrcHubScore(int, uint32_t) const { return 0; }
bool ReticulumTransport::rrcSwitchToHub(int, const String&, uint32_t) { return false; }
void ReticulumTransport::rrcAutoSwitchCheck(uint32_t) {}
bool ReticulumTransport::sendMessageInternal(const String&, const String&, bool) { return false; }
bool ReticulumTransport::rrcSelectNextHub() { return false; }
void ReticulumTransport::rrcStepMemo(uint8_t, const String&) {}
void ReticulumTransport::rrcAddMemo(const String& t) { addSystemMemo(t); }
void ReticulumTransport::rrcLoop() {}
void ReticulumTransport::tileStep() {}
bool ReticulumTransport::rrcSendPlain(uint8_t, const uint8_t*, size_t) { return false; }
bool ReticulumTransport::rrcSendKind(uint64_t, const char*, const uint8_t*, size_t, uint8_t) { return false; }
void ReticulumTransport::rrcHandlePlain(const uint8_t*, size_t, const uint8_t[32]) {}
void ReticulumTransport::rrcClose(const char*) {}
void ReticulumTransport::initProtocol() {}
void ReticulumTransport::protocolLoop() {}
void ReticulumTransport::drainOutbound() {}
void ReticulumTransport::syncInterfaces() {}
bool ReticulumTransport::sendRawOnIface(uint8_t, const uint8_t*, size_t) { return false; }
void ReticulumTransport::sendRawAllLive(const uint8_t*, size_t) {}
void ReticulumTransport::ingestPacket(const uint8_t*, size_t, uint8_t, const char*) {}
void ReticulumTransport::handleLocalFrame(const rs_handheld_local_frame_t&, uint8_t) {}
void ReticulumTransport::initLocalIdentity() {}
bool ReticulumTransport::initWiFi() { return stepWiFi(); }
void ReticulumTransport::initBLE() {}
void ReticulumTransport::stopBLE() {}
void ReticulumTransport::pollTcpClient() {}
void ReticulumTransport::pollTcpServer() {}
void ReticulumTransport::sendHdlcFrameOverTcp(const uint8_t*, size_t) {}
void ReticulumTransport::sendFrameOverBle(const uint8_t*, size_t) {}
void ReticulumTransport::parseReticulumPacket(const uint8_t*, size_t, const char*) {}
void ReticulumTransport::upsertPeer(const String&, const String&, uint8_t, const char*, const char*) {}

// ---- Weather (Open-Meteo, SD cache, 12h refresh) ----
void ReticulumTransport::loadWeatherCache() {
    String json;
    if (fsLoadWeatherCache(json) && json.length()) {
        // reuse fetch parser via pending cache path in loop
        _wxPendingCache = json; _wxCachePending = true;
    }
}
bool ReticulumTransport::weatherStale() const {
    if (!_stats.wxValid) return true;
    time_t now = time(nullptr);
    if (now < 1700000000) return false;
    return (uint32_t)now - _stats.wxFetchedEpoch > 12 * 3600;
}
void ReticulumTransport::fetchWeather() { _wxCheckOnConnect = true; _wxLastFetchMs = 0; }
static bool parseWx(ReticulumTransport* self, TransportStats& st, const String& json) {
    JsonDocument doc;
    if (deserializeJson(doc, json)) return false;
    JsonArray hi = doc["daily"]["temperature_2m_max"];
    JsonArray lo = doc["daily"]["temperature_2m_min"];
    JsonArray code = doc["daily"]["weather_code"];
    JsonArray sr = doc["daily"]["sunrise"];
    JsonArray ss = doc["daily"]["sunset"];
    JsonArray tm = doc["daily"]["time"];
    if (hi.size() < 7) return false;
    for (int i = 0; i < 7; i++) {
        st.wxHi[i] = (int)lround(hi[i].as<float>());
        st.wxLo[i] = (int)lround(lo[i].as<float>());
        st.wxCode[i] = code[i] | 0;
    }
    auto mins = [](const char* iso) {
        if (!iso || strlen(iso) < 16) return -1;
        return atoi(iso + 11) * 60 + atoi(iso + 14);
    };
    int a = mins(sr[0] | ""), b = mins(ss[0] | "");
    if (a >= 0) st.wxSunriseMin = a;
    if (b >= 0) st.wxSunsetMin = b;
    st.wxDate = tm[0] | "";
    st.wxValid = true;
    st.wxFetchedEpoch = (uint32_t)time(nullptr);
    st.weather = "H" + String(st.wxHi[0]) + " L" + String(st.wxLo[0]);
    (void)self;
    return true;
}

void ReticulumTransport::loop() {
    if (portal) portal->handleClient();
    bool up = WiFi.status() == WL_CONNECTED;
    if (up != _stats.wifiConnected) {
        _stats.wifiConnected = up;
        _stats.localIp = up ? WiFi.localIP().toString() : "0.0.0.0";
        _uiDirty = true;
        if (up) {
            configTime(0, 0, "pool.ntp.org", "time.nist.gov");
            setenv("TZ", "CST6CDT,M3.2.0,M11.1.0", 1); tzset();
            addSystemMemo("Wi-Fi connected (" + _stats.localIp + "). Open IRC or APRS-IS app to chat.");
            _wxCheckOnConnect = true;
        }
    }
    if (up) _stats.wifiRssi = WiFi.RSSI();
    if (_wifiScanning) {
        int n = WiFi.scanComplete();
        if (n >= 0) {
            _wifiNetworks.clear();
            for (int i = 0; i < n && i < 20; i++) {
                WifiNetwork w; w.ssid = WiFi.SSID(i); w.rssi = WiFi.RSSI(i);
                w.secured = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
                if (w.ssid.length()) _wifiNetworks.push_back(w);
            }
            WiFi.scanDelete();
            _wifiScanning = false; _wifiDirty = true; _uiDirty = true;
        }
    }
    if (_wxCachePending) {
        _wxCachePending = false;
        if (parseWx(this, _stats, _wxPendingCache)) _uiDirty = true;
        _wxPendingCache = "";
    }
    // Weather fetch: on connect if stale, then at most every 12h.
    if (up && _wxCheckOnConnect && weatherStale() &&
        millis() - _wxLastFetchMs > 20000) {
        _wxLastFetchMs = millis();
        _wxCheckOnConnect = false;
        double la = _gpsFix ? floor(_gpsLat * 10) / 10.0 : 42.0;
        double lo = _gpsFix ? floor(_gpsLon * 10) / 10.0 : -97.4;
        char url[320];
        snprintf(url, sizeof(url),
            "https://api.open-meteo.com/v1/forecast?latitude=%.2f&longitude=%.2f"
            "&daily=temperature_2m_max,temperature_2m_min,weather_code,sunrise,sunset"
            "&temperature_unit=fahrenheit&timezone=America%%2FChicago&forecast_days=7", la, lo);
        HTTPClient http;
        http.setTimeout(6000);
        if (http.begin(url) && http.GET() == 200) {
            String body = http.getString();
            if (parseWx(this, _stats, body)) {
                fsSaveWeatherCache(body);
                _uiDirty = true;
            }
        }
        http.end();
    }
}
