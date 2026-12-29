#pragma once
#include <Arduino.h>

struct AppConfig {
    String nodeName     = "INTERmesh-User";
    String wifiSsid     = "";
    String wifiPass     = "";
    String tcpHost      = "rmap.world"; // documented active RRC rooms
    uint16_t tcpPort    = 4242;
    bool localTcpServer = true;   // Also listen on :4242 for Ratspeak Core on LAN
    bool blePeerEnabled = false;  // OFF by default: BLE starved Wi-Fi of internal RAM (stage 7/8 crashes). Opt-in in Setup.
    bool audioMuted     = false;
    uint8_t brightness  = 255;    // 30..255, 100% default
    bool setupDone      = false;  // first-boot wizard completed
    bool shareCityLoc   = false;  // opt-in city-level (fuzzed) location share
    bool publicJoined   = true;   // auto-handshake #public on boot until user disconnects
    bool autoSwitchActive = true; // auto-switch #public to most active hub when quiet
    // IRC (Libera.Chat) + APRS-IS internet chat (lazy: connect on app open)
    String ircNick      = "KF0TQR";
    String ircPass      = "";        // optional SASL password (TLS only)
    String ircChannel   = "#hamradio";
    String aprsCall     = "KF0TQR";
    uint8_t aprsSsid    = 7;
    bool aprsBeacon     = false;     // position beacon OFF by default (opt-in)
};

void configLoad(AppConfig& cfg);
void configSave(const AppConfig& cfg);
