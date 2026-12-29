#pragma once
#include <Arduino.h>
#include <vector>
#include "app_config.h"

// IRC (Libera.Chat) + APRS-IS internet chat. Both are LAZY: nothing
// connects at boot; a client starts only when its Metro app is opened
// (memory-safe staged start, same rule as BLE manual start).

struct InetMsg {
    String convo;    // channel / DM nick / APRS group or callsign
    String sender;
    String body;
    bool outgoing = false;
    bool mention = false;
    bool memo = false;
};

class IrcClient {
public:
    void begin(AppConfig* cfg);          // store cfg, no network yet
    void open();                         // user opened IRC app: connect if needed
    void close();
    void poll();                         // nonblocking-ish, call from uiTick
    bool sendText(const String& text);   // PRIVMSG to current channel (or /join, /msg)
    void joinChannel(const String& chan);
    bool consumeDirty();
    bool consumeAlert();                 // mention arrived
    const std::vector<InetMsg>& messages() const { return _msgs; }
    String status() const;
    String channel() const { return _channel; }
    int userCount() const { return _users; }
    bool connected() const { return _registered; }
    int unread() const;
    void markViewed();
    String activeConvo() const { return _activeConvo; }
    void setActiveConvo(const String& c);
    // conversation names + per-convo unread (switchable sub-chats/DMs)
    std::vector<std::pair<String,int>> conversations() const;
private:
    AppConfig* _cfg = nullptr;
    String _activeConvo = "#hamradio";
    void* _sock = nullptr;               // WiFiClientSecure* or WiFiClient*
    bool _tls = false;
    bool _wantOpen = false;
    bool _registered = false;
    bool _joined = false;
    bool _saslPending = false;
    String _channel = "#hamradio";
    String _nick = "KF0TQR";
    String _rxBuf;
    int _users = 0;
    int _unread = 0;
    bool _dirty = false;
    bool _alert = false;
    uint32_t _nextRetryMs = 0;
    uint32_t _lastRxMs = 0;
    std::vector<InetMsg> _msgs;
    void addMsg(const String& sender, const String& body, bool out=false, bool mention=false, bool memo=false, const String& convo="");
    void raw(const String& line);
    bool tryConnect();
    void handleLine(String line);
    void dropSocket(const char* why);
};

class AprsClient {
public:
    void begin(AppConfig* cfg);
    void open();
    void close();
    void poll();
    // dest: "ANSRVR" for group (body gets "CQ <group> " prefix) or a callsign DM
    bool sendText(const String& dest, const String& group, const String& text);
    void setGps(bool fix, double lat, double lon) { _gpsFix=fix; _lat=lat; _lon=lon; }
    bool consumeDirty();
    bool consumeAlert();
    const std::vector<InetMsg>& messages() const { return _msgs; }
    String status() const;
    String myCall() const;
    bool connected() const { return _loggedIn; }
    int unread() const;
    void markViewed();
    String activeConvo() const { return _activeConvo; }
    void setActiveConvo(const String& c);
    std::vector<std::pair<String,int>> conversations() const;
    static int passcodeFor(const String& call);
private:
    AppConfig* _cfg = nullptr;
    String _activeConvo = "HOTG";
    void* _sock = nullptr;               // WiFiClient*
    bool _wantOpen = false;
    bool _loggedIn = false;
    String _rxBuf;
    int _unread = 0;
    bool _dirty = false;
    bool _alert = false;
    uint32_t _nextRetryMs = 0;
    uint32_t _lastBeaconMs = 0;
    bool _gpsFix = false; double _lat = 0, _lon = 0;
    uint8_t _msgSeq = 1;
    struct Pending { String packet; String id; uint32_t lastMs; int tries; String label; };
    std::vector<Pending> _pending;
    std::vector<InetMsg> _msgs;
    void addMsg(const String& sender, const String& body, bool out=false, bool memo=false, const String& convo="");
    void raw(const String& line);
    bool tryConnect();
    void handleLine(String line);
    void dropSocket(const char* why);
    void maybeBeacon();
};

extern IrcClient ircClient;
extern AprsClient aprsClient;
