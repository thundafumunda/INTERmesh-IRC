#pragma once
#include <Arduino.h>
#include <vector>
#include "app_config.h"
#include "ratspeak_protocol.h"
#include <array>
#include <map>

// Official Ratspeak 1.1+ Bluetooth Peer GATT Service UUID
#define RATSPEAK_BLE_PEER_SERVICE_UUID "13370001-c7cb-4de2-98de-5d87fa06443d"
#define RATSPEAK_BLE_PEER_RX_CHAR_UUID "13370002-c7cb-4de2-98de-5d87fa06443d"
#define RATSPEAK_BLE_PEER_TX_CHAR_UUID "13370003-c7cb-4de2-98de-5d87fa06443d"

struct ReticulumPeer {
    String destHash;      // 32-char hex Reticulum destination hash
    String displayName;   // Parsed announce label or short hash
    uint8_t hops = 0;
    String via;           // "TCP", "TCP-LAN", or "BLE"
    uint32_t lastSeenMs = 0;
    String type = "unknown"; // person|hub|propagation|unknown (public announce aspect only)
};

struct PublicChannel {
    const char* name;
    const char* host;
    uint16_t port;
};
extern const PublicChannel PUBLIC_CHANNELS[];
extern const size_t PUBLIC_CHANNEL_COUNT;

// Known-good RRC hub+room presets (researched Dec 28, 2026; see
// reticulum_transport.cpp for sources). Hubs are matched by announce
// name substring (case-insensitive); tcpHost may be "" = keep node.
struct RrcPreset { const char* label; const char* hubMatch; const char* room;
                   const char* tcpHost; uint16_t tcpPort; int score; const char* note; };
extern const RrcPreset RRC_PRESETS[];
extern const size_t RRC_PRESET_COUNT;

struct WifiNetwork {
    String ssid;
    int32_t rssi = 0;
    bool secured = true;
};

struct ChatMessage {
    String peerHash;
    String senderLabel;
    String senderDestHash;     // lxmf.delivery dest (32 hex) if sender is a person, else ""
    String senderIdentityHash; // Reticulum identity hash (32 hex) if known, else ""
    String body;
    bool outgoing = false;
    bool delivered = false;
    uint32_t timestampMs = 0;
    uint32_t epochSec = 0;   // wall-clock (NTP or GPS) when known
};

struct Contact {
    String name;
    String destHash;      // lxmf.delivery destination hash, 32 hex
    String identityHash;  // 32 hex, may be ""
    String pubkeyHex;     // 128 hex (64B) when heard via announce, else ""
    String network;       // e.g. "Reticulum LXMF" / "RRC #public @ hub"
    uint32_t addedEpoch = 0;
};

struct TransportStats {
    bool wifiConnected      = false;
    String localIp          = "0.0.0.0";
    int32_t wifiRssi        = 0;
    bool tcpClientUp        = false;
    bool tcpServerListening = false;
    int  tcpServerClients   = 0;
    bool bleAdvertising     = false;
    int  bleConnectedPeers  = 0;
    bool setupPortalActive  = false;
    uint32_t rxPackets      = 0;
    uint32_t txPackets      = 0;
    String localAddressHex  = "";
    String weather = "";
    // 7-day forecast (Open-Meteo), hi/lo in F + WMO weather code per day
    bool wxValid = false;
    int16_t wxHi[7] = {0,0,0,0,0,0,0};
    int16_t wxLo[7] = {0,0,0,0,0,0,0};
    uint8_t wxCode[7] = {0,0,0,0,0,0,0};
    int16_t wxNowF = 0;      // legacy/current, not shown on the tile
    uint8_t wxNowCode = 0;
    bool wxIsDay = true;
    int16_t wxSunriseMin = 470; // local minutes, Norfolk winter default until forecast
    int16_t wxSunsetMin = 1025;
    uint32_t wxFetchedEpoch = 0; // when the 7-day forecast was fetched
    String wxDate = "";          // daily[0] date (YYYY-MM-DD) of forecast
    String cityLabel = "";        // nearest city (fuzzed coords only)
    String mapTileStatus = "Map tile: not cached";
    bool protocolReady = false;
    String protocolVersion = "";
};

class ReticulumTransport {
public:
    void begin(const AppConfig& cfg);          // legacy: all stages at once
    // Staged boot: beginDeferred() only stores config; each step*() inits ONE
    // subsystem, heap-checked and fail-safe (skip, never abort the boot).
    void beginDeferred(const AppConfig& cfg);
    bool stepWiFi();      // false = skipped (low heap), retryable later
    bool stepBLE(); // manual-start only (tile), gated; never called at boot
    bool manualStartBle();
    bool stepProtocol();
    bool wifiStarted() const { return _wifiStarted; }
    bool bleStarted() const { return _bleStarted; }
    bool protocolAttempted() const { return _protocolAttempted; }
    void addSystemMemo(const String& text);
    void reconfigure(const AppConfig& cfg);
    void loop();

    void setBleEnabled(bool enabled);
    void startWifiScan();
    bool wifiScanReady();
    const std::vector<WifiNetwork>& wifiNetworks() const { return _wifiNetworks; }
    bool wifiScanning() const { return _wifiScanning; }
    void fetchWeather();          // async (own task; never blocks UI loop)
    void connectWifi(const String& ssid, const String& pass);
    void joinChannel(const String& host, uint16_t port); // TCP+RRC only, WiFi untouched
    void setGpsFix(bool fix, double lat, double lon, uint32_t epochUtc);
    String fuzzedCityText() const;  // city-level location string, never precise
    void cacheMapTile();            // download OSM tile for fuzzed area to SD
    void startSetupPortal();
    void stopSetupPortal();

    bool sendAnnounce();
    bool sendMessage(const String& peerHash, const String& text);
    bool sendPublicMessage(const String& room, const String& text);
    String rrcHubName() const { return _rrcHubName; }
    String rrcStatus() const { return _rrcStatus; }
    bool rrcOnline() const { return _rrcState == 5; }
    bool rrcJoined() const { return _rrcState == 5; }
    int rrcHandshakeStep() const { return _rrcState; } // 0 path 1 link 2 identify 3 hello 4 join 5 joined
    String rrcHandshakeText() const {
        switch (_rrcState) {
            case 0: return "Handshake 1/5: finding hub path";
            case 1: return "Handshake 2/5: Link establishment";
            case 2: return "Handshake 3/5: identifying";
            case 3: return "Handshake 4/5: HELLO, awaiting WELCOME";
            case 4: return "Handshake 5/5: JOIN sent, awaiting roster";
            default: return "Joined - messaging enabled";
        }
    }
    // JOINED roster can be optional/best-effort (rrcd) and listed only
    // self (1) while others were talking (Dec 28 IYKYK). Display at
    // least self + distinct senders heard this session.
    int rrcRoster() const { int heard = 1 + (int)_rrcHeardSenders.size();
        return _rrcRoster > heard ? _rrcRoster : heard; }
    void joinPreset(size_t idx); // known hub+room preset from Channels
    void rrcJoinPublic();
    void rrcDisconnectPublic();   // full teardown + queue clear + memo
    void rrcNextHub();            // leave current hub, handshake next discovered hub now
    String rrcRoom() const { return _rrcRoom; }
    String rrcNick() const; // sanitized nick actually sent on the wire
    int rrcHubCount() const { return (int)_rrcHubs.size(); }
    uint32_t rrcJoinedAtMs() const { return _rrcJoinedAtMs; }
    uint32_t rrcLastIncomingMs() const { return _rrcLastIncomingMs; }
    bool rrcWanted() const { return _rrcWanted; }
    const char* rrcStateText() const {
        if (_rrcState == 5) return "CONNECTED";
        if (_rrcWanted) return "HANDSHAKING";
        return "IDLE";
    }
    int rrcBodyLimit() const { return _rrcBodyLimit; } // from hub WELCOME limits
    uint32_t rrcLastMsgMs() const { return _rrcLastMsgMs; }

    // Contacts (SD /INTERmesh/contacts.json, LittleFS fallback)
    const std::vector<Contact>& contacts() const { return _contacts; }
    bool isContact(const String& destHash) const;
    // Returns: 1 saved to SD/LittleFS, 0 kept in RAM only (no storage),
    // -1 already a contact (updated), -2 invalid dest hash.
    int addContact(const String& name, const String& destHash,
                   const String& identityHash, const String& network);
    bool removeContact(const String& destHash);
    void setAutoSwitchActive(bool on);
    bool autoSwitchActive() const { return _cfg.autoSwitchActive; }

    const TransportStats& stats() const { return _stats; }
    const std::vector<ReticulumPeer>& peers() const { return _peers; }
    const std::vector<ChatMessage>& messages() const { return _messages; }

    bool consumeUiDirty();
    // Granular dirty flags so the UI never rebuilds every list on every announce
    bool consumeChatDirty()  { bool d=_chatDirty;  _chatDirty=false;  return d; }
    bool consumePeersDirty() { bool d=_peersDirty; _peersDirty=false; return d; }
    bool consumeWifiDirty()  { bool d=_wifiDirty;  _wifiDirty=false;  return d; }
    bool consumeNewIncomingAlert();
    // Unread badges: chat = LXMF + public room (both land in Chats);
    // public = room only (Channels page / # nav dot). System memos and hub
    // notices never count. Viewing Chats clears both (Channels page dot
    // persists until messages are viewed, so it can prompt opening Chats).
    int unreadChatCount() const { return _unreadChat; }
    int unreadPublicCount() const { return _unreadPublic; }
    void markChatsViewed() { _unreadChat = 0; _unreadPublic = 0; }

    void handleIncomingRawPacket(const uint8_t* data, size_t len, const char* via);

private:
    AppConfig _cfg;
    TransportStats _stats;
    std::vector<ReticulumPeer> _peers;
    std::vector<Contact> _contacts;
    bool _contactsLoaded = false;
    void loadContacts();
    bool saveContacts();
    void seedContactKeys(); // peerKeys + known-dest table from contacts
    std::vector<ChatMessage> _messages;
    bool _begun = false;
    bool _wifiStarted = false, _bleStarted = false, _protocolAttempted = false;
    bool _uiDirty = true;
    bool _chatDirty = true, _peersDirty = true, _wifiDirty = true;
    bool _incomingAlert = false;
    int _unreadChat = 0;
    int _unreadPublic = 0;
    double _gpsLat = 42.03, _gpsLon = -97.42; bool _gpsFix = false;
    uint32_t _wxLastFetchMs = 0;   // last fetch ATTEMPT (millis)
    bool _wxCheckOnConnect = true; // evaluate cache freshness on Wi-Fi up
    String _wxPendingCache;        // fetched JSON awaiting SD write (main task)
    volatile bool _wxCachePending = false;
    bool _bleStoppedThisBoot = false;
    uint32_t _radiosStableSinceMs = 0; // WiFi+protocol both up since // deinit frees BT mem: re-enable needs reboot
    void loadWeatherCache();
    bool weatherStale() const;
    std::vector<WifiNetwork> _wifiNetworks;
    bool _wifiScanning = false;

    // Ratspeak protocol core (Phase 1+2)
    rs_handheld_rns_t* _ctx = nullptr;
    uint8_t* _nodeBuf = nullptr;
    uint8_t _identityHash[16] = {};
    uint8_t _destHash[16] = {};
    bool _protocolReady = false;
    uint64_t _announceOrder = 0;
    uint32_t _lastAnnounceMs = 0;
    uint32_t _lastTickMs = 0;
    uint32_t _ifaceGen[7] = {};
    bool _ifaceLive[7] = {};
    std::map<String, std::array<uint8_t,64>> _peerKeys;
    uint8_t _rrcHubDest[16] = {0};
    bool _rrcHubKnown = false;
    String _rrcHubName = "";
    uint8_t _rrcHubPub[64] = {0};
    uint8_t _rrcHubIdentity[16] = {0};
    // RRC Link session: 0 idle 1 link-req 2 active/identify 3 greeting 4 online
    uint8_t _rrcState = 0;
    String _rrcStatus = "No hub heard yet";
    String _rrcRoom = "public";
    uint8_t _rrcRoomTry = 0; // index into room-name variants for this hub
    bool rrcTryNextRoom(const char* why); // JOIN next variant on same link, false=exhausted
    std::vector<String> _rrcQueue;
    uint32_t _rrcJoinMs = 0;
    int _rrcRoster = 0;
    std::vector<String> _rrcHeardSenders; // distinct room sender identities
    String _rrcPreferMatch = ""; String _rrcPreferRoom = "";
    uint8_t _linkId[16] = {0};
    uint8_t _linkEph[32] = {0};
    void* _linkStampJob = nullptr; uint32_t _linkStampStartMs = 0; uint8_t _linkStampDest[16] = {0};
    uint8_t _linkSeed[32] = {0};
    uint8_t _linkKey[64] = {0};
    uint8_t _linkIface = 1;
    uint32_t _linkReqMs = 0, _rrcRetryMs = 0, _rrcKeepMs = 0;
    bool _rrcWanted = false;      // join only when user asks (Send Handshake / Join)
    int _rrcBodyLimit = 350;
    uint32_t _rrcLastMsgMs = 0;
    uint32_t _rrcJoinedAtMs = 0;      // when current room JOIN completed
    uint32_t _rrcLastIncomingMs = 0;  // last room message from someone else
    bool _rrcNoActivityMemoShown = false;
    uint32_t _rrcPendingConfirmMs = 0; // last MSG awaiting hub echo/proof
    bool _rrcConfirmWarned = false;
    uint64_t _rrcHubEpochMs = 0; uint32_t _rrcHubEpochAtMs = 0; // WELCOME ts fallback
    uint8_t _rrcHubIface = 1;
    struct RrcHub { uint8_t dest[16]; uint8_t pub[64]; String name; uint8_t iface; uint32_t failedUntilMs;
        // Activity memory for auto-switch-to-most-active (per boot):
        int roster = -1;            // last known room roster, -1 = never joined
        uint32_t msgCount = 0;      // room msgs heard while joined here
        uint32_t lastActivityMs = 0;
        uint32_t lastAnnounceMs = 0;
        uint32_t announceCount = 0;
        uint32_t quietUntilMs = 0;  // auto-switch won't revisit a quiet hub until then
        bool visited = false;
    };
    uint32_t _rrcLastOutgoingMs = 0;
    uint32_t _rrcLastAutoSwitchMs = 0;
    int rrcHubScore(int idx, uint32_t now) const;
    bool rrcSwitchToHub(int idx, const String& memo, uint32_t parkCurrentMs);
    void rrcAutoSwitchCheck(uint32_t now);
    struct PendingPeerMsg { String destHash; String text; };
    std::vector<PendingPeerMsg> _pendingPeerMsgs; // sent when peer key arrives
    bool sendMessageInternal(const String& peerHash, const String& text, bool addBubble);
    std::vector<RrcHub> _rrcHubs;
    int _rrcHubIdx = -1;
    bool rrcSelectNextHub(); // cycle to next discovered hub not in cooldown
    int _rrcPathTries = 0;
    bool _rrcMemoShown = false;
    uint8_t _rrcMemoMask = 0; // per-attempt step memos shown (bit per step)
    void rrcStepMemo(uint8_t bit, const String& text);
    void rrcAddMemo(const String& text);
    void rrcLoop();
    void tileStep();
    bool rrcSendPlain(uint8_t context, const uint8_t* pt, size_t len);
    bool rrcSendKind(uint64_t kind, const char* room, const uint8_t* body, size_t len, uint8_t bodyKind);
    void rrcHandlePlain(const uint8_t* data, size_t len, const uint8_t packetHash[32]);
    void rrcClose(const char* why);
    struct RxItem { uint8_t data[500]; uint16_t len; uint8_t iface; };
    static constexpr int RX_QUEUE = 64;
    RxItem _rxQueue[RX_QUEUE];
    volatile int _rxHead = 0, _rxTail = 0;
    void initProtocol();
    void protocolLoop();
    void drainOutbound();
    void syncInterfaces();
    bool sendRawOnIface(uint8_t iface, const uint8_t* data, size_t len);
    void sendRawAllLive(const uint8_t* data, size_t len);
    void ingestPacket(const uint8_t* data, size_t len, uint8_t iface, const char* via);
    void handleLocalFrame(const rs_handheld_local_frame_t& f, uint8_t iface);
    void initLocalIdentity();
    bool initWiFi(); // false = init refused/failed, retryable, never abort
    void initBLE();
    void stopBLE();
    void pollTcpClient();
    void pollTcpServer();
    void sendHdlcFrameOverTcp(const uint8_t* payload, size_t len);
    void sendFrameOverBle(const uint8_t* payload, size_t len);
    void parseReticulumPacket(const uint8_t* pkt, size_t len, const char* via);
    void upsertPeer(const String& hashHex, const String& name, uint8_t hops, const char* via, const char* type = "unknown");
};

extern ReticulumTransport transport;
