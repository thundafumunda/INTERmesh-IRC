#include "reticulum_transport.h"
#include <Preferences.h>
#include <esp_random.h>
#include <esp_heap_caps.h>
#include "fs_storage.h"
#include "tdeck_hw.h"
#include <WiFi.h>
#include <WebServer.h>
#include <NimBLEDevice.h>
#include <esp_mac.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <SD.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <sys/time.h>
#include <math.h>
#include <time.h>
#include <mbedtls/sha256.h>

ReticulumTransport transport;
extern bool gIntermeshBtMemReleased; // main.cpp: BT mem freed for Wi-Fi this boot
extern bool gIntermeshBleCrashRecovered;

// NimBLEDevice::init() ESP_ERROR_CHECKs controller init/enable: a heap
// failure there aborts and cannot be caught. So mark the attempt in NVS
// BEFORE init and clear it only after advertising is up. If the device
// restarts with the marker set, btInUse() next boot releases BT memory
// and BLE is auto-disabled - one crash maximum, never a boot loop.
static void bleMarkAttempt(bool attempting) {
    Preferences bp;
    if (bp.begin("intermesh", false)) {
        bp.putUChar("bleTry", attempting ? 1 : 0);
        bp.end();
    }
}
static bool bleHeapOk() {
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= 90000 &&
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= 45000;
}

// Wall-clock epoch ONLY when NTP/GPS has set a sane time; 0 = unknown.
// UI hides the timestamp for 0 instead of printing a bogus 12:0xAM from
// an unset/UTC clock (Dec 28 photos). Central TZ is set in main setup().
static void stampFill(uint8_t* b, size_t n){ esp_fill_random(b,n); }
static uint32_t validEpochSec() {
    time_t now = time(nullptr);
    return (now > 1700000000 && now < 4102444800LL) ? (uint32_t)now : 0;
}

// Public Reticulum / Ratspeak channels (TCP hubs) - tap-to-join in Setup
const PublicChannel PUBLIC_CHANNELS[] = {
    // Prioritized Dec 28, 2026 by documented RRC activity: RMAP.WORLD
    // runs a public RRC hub (anyone can join) with live rooms
    // (#general 15 online, #reticulum 9, #rmap 8, #home/#freechat 5)
    // and its backbone is the easiest path to that hub (rmap.world/services).
    {"RMAP World (active rooms)", "rmap.world", 4242},
    {"RMAP World 2",       "rmap.world", 4343},
    {"Between The Borders","reticulum.betweentheborders.com", 4242},
    {"Chicagoland (US)",   "rns.reticulum.world", 6666},
    {"CRN NodeRage (US)",  "rns.noderage.org", 4242},
    {"Chicago Nomad (US)", "rns.chicagonomad.net", 4242},
    {"MichMesh (US)",      "rns.michmesh.net", 7822},
    {"Simply Equipped",    "rns.simplyequipped.com", 4242},
    {"Beleth",             "rns.beleth.net", 4242},
    {"AceHoss (US)",       "rns.acehoss.net", 4242},
    {"FireZen (US)",       "firezen.com", 4242},
    {"WashMesh (US)",      "reticulum.washmesh.net", 7242},
    {"DFW Central (US)",   "dfw.us.g00n.cloud", 6969},
    {"Faultline (US)",     "rns.faultline.dev", 4242},
    {"US-East Transport",  "45.77.109.86", 4965},
    // Ratspeak TCP entry nodes: fine transport, but Ratspeak LLC runs
    // NO public channel hub (ratspeak.org/privacy) and its hub said
    // "no such room" for public - deprioritized as chat defaults.
    {"Ratspeak Emerald",   "2.ratspeak.org", 4242},
    {"Ratspeak Ruby",      "1.ratspeak.org", 4141},
    {"Ratspeak Diamond",   "3.ratspeak.org", 4343},
    {"Ratspeak Legacy",    "rns.ratspeak.org", 4242},
    {"RNS Moscow",         "rr.rns.moscow", 4242},
    {"WD6 Amsterdam",      "rns.wd6.net", 4242},
    {"Sweden bnZ",         "node01.rns.bnz.se", 4242},
    {"Germany rtclm",      "rtclm.de", 4242},
    {"Germany Dismail",    "rns.dismail.de", 7822},
    {"Quad4 (EU)",         "rns.quad4.io", 4242},
    {"Vienna Backbone",    "rns.radical.computer", 4242},
    {"Sydney (AU)",        "sydney.reticulum.au", 4242},
    {"SE Asia",            "rns.jaykayenn.net", 4242},
};
const size_t PUBLIC_CHANNEL_COUNT = sizeof(PUBLIC_CHANNELS) / sizeof(PUBLIC_CHANNELS[0]);

// Known hub+room presets, most-likely-active first. Sources Dec 28, 2026:
// - rmap.world/services.html (live): RMAP hub 6ffeb457..., anyone can
//   join, rooms #home #lobby #general(15) #help #reticulum(9) #lora
//   #rnode #nomadnet #dev #italia(5) #test #freechat(5) #rmap(8); /join lobby.
// - Leviculum Loquax probe 2026-11-09 (leviculum.network): 81 hubs
//   opened, WELCOME table; rooms notices named: Minuteman/Gothenburg/
//   ValleyMesh #lobby, RNS Community general, Le Salon #general/#radio,
//   villa #villa, Permanet lobby; Chatsurfer/Hispagatos HQ WELCOME yes
//   (3 / 7 hops); Ratspeak hub no/no/no at 35 hops.
// - Hardware Dec 28: Chatsurfer-RRC #public joined + received "IYKYK";
//   Ratspeak hub WELCOME ok but "no such room" public; Enclave/Sixnet
//   refused (no public info found - deprioritized in scoring).
// - IranTalk docs: hub rooms irantalk + help. Ratspeak docs: hubs are
//   discovered/saved, join public channel or by name; no official hub.
const RrcPreset RRC_PRESETS[] = {
    {"RMAP #general (15 online)", "rmap", "general", "rmap.world", 4242, 120, "most active documented"},
    {"RMAP #reticulum (9 online)", "rmap", "reticulum", "rmap.world", 4242, 110, ""},
    {"RMAP #lobby", "rmap", "lobby", "rmap.world", 4242, 105, "operator suggested"},
    {"Chatsurfer #public (proven)", "chatsurfer", "public", "", 0, 100, "joined + heard IYKYK Dec 28"},
    {"RMAP #home (5 online)", "rmap", "home", "rmap.world", 4242, 95, ""},
    {"RMAP #freechat (5 online)", "rmap", "freechat", "rmap.world", 4242, 90, ""},
    {"RNS Community #general", "rns community", "general", "", 0, 80, "WELCOME yes, room named"},
    {"Minuteman #lobby", "minuteman", "lobby", "", 0, 75, "WELCOME yes"},
    {"Le Salon #general", "le salon", "general", "", 0, 70, "WELCOME yes"},
    {"Hispagatos HQ #lobby", "hispagatos", "lobby", "", 0, 65, "WELCOME yes; room unconfirmed"},
    {"IranTalk #irantalk", "irantalk", "irantalk", "rns.irantalk.com", 4242, 60, "documented room"},
    {"Gothenburg #lobby", "gothenburg", "lobby", "", 0, 55, "WELCOME yes"},
    {"ValleyMesh #lobby", "valleymesh", "lobby", "", 0, 50, "WELCOME yes"},
    {"SoCal Public #public", "socal", "public", "", 0, 45, "WELCOME yes, 3 hops"},
    {"Chicago Offline #public", "chicago offline", "public", "", 0, 40, "WELCOME yes"},
    {"Colorado Mesh #public", "colorado mesh", "public", "", 0, 35, "WELCOME yes"},
};
const size_t RRC_PRESET_COUNT = sizeof(RRC_PRESETS) / sizeof(RRC_PRESETS[0]);
static String lowerStr(String v) { v.toLowerCase(); return v; }
static std::vector<String> roomOrderFor(const String&, const String&, const String&);
static const RrcPreset* presetForHub(const String& hubName) {
    String n = lowerStr(hubName); const RrcPreset* best = nullptr;
    for (size_t i = 0; i < RRC_PRESET_COUNT; i++)
        if (n.indexOf(RRC_PRESETS[i].hubMatch) >= 0 && (!best || RRC_PRESETS[i].score > best->score))
            best = &RRC_PRESETS[i];
    return best;
}
static int tcpFailCount = 0;

// Reticulum HDLC Framing Constants
static constexpr uint8_t HDLC_FLAG     = 0x7E;
static constexpr uint8_t HDLC_ESC      = 0x7D;
static constexpr uint8_t HDLC_ESC_MASK = 0x20;
static constexpr size_t  MAX_RNS_MTU   = 600;

static WiFiClient tcpClient;
static WiFiServer tcpServer(4242);
static WiFiClient tcpServerPeer;
static WebServer  setupWeb(80);

static NimBLEServer*         bleServer = nullptr;
static NimBLECharacteristic* bleTxChar = nullptr;

static uint8_t hdlcBufClient[MAX_RNS_MTU];
static size_t  hdlcLenClient = 0;
static bool    hdlcEscClient = false;

static uint8_t hdlcBufServer[MAX_RNS_MTU];
static size_t  hdlcLenServer = 0;
static bool    hdlcEscServer = false;

static uint32_t lastTcpReconnectMs = 0;
static volatile bool bleAnnouncePending = false;
static uint32_t lastWifiAttemptMs  = 0;

class BleServerCb : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer* srv, ble_gap_conn_desc* desc) override {
        // Keep advertising for other peers, request stable conn params for Android
        NimBLEDevice::startAdvertising();
        srv->updateConnParams(desc->conn_handle, 24, 40, 0, 400);
        bleAnnouncePending = true;
    }
    void onDisconnect(NimBLEServer* srv, ble_gap_conn_desc* desc) override {
        NimBLEDevice::startAdvertising();
    }
    uint32_t onPassKeyRequest() override { return 123456; }
    void onAuthenticationComplete(ble_gap_conn_desc* desc) override {
        NimBLEDevice::startAdvertising();
    }
};

static uint8_t bleFragBuf[1000];
static size_t bleFragLen = 0;
static uint16_t bleFragTotal = 0, bleFragNext = 0;
class BleRxCb : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* chr) override {
        std::string val = chr->getValue();
        const uint8_t* d = reinterpret_cast<const uint8_t*>(val.data());
        size_t n = val.size();
        if (n == 0 || (n == 1 && d[0] == 0x00)) return; // keepalive
        bool hdr = n >= 5 && d[0] >= 1 && d[0] <= 3;
        uint16_t seq = hdr ? (d[1] << 8 | d[2]) : 0;
        uint16_t tot = hdr ? (d[3] << 8 | d[4]) : 0;
        bool valid = hdr && tot >= 2 && tot <= 64 &&
            ((d[0]==1 && seq==0) || (d[0]==2 && tot>=3 && seq>=1 && seq<=tot-2) || (d[0]==3 && seq==tot-1));
        if (!valid) { bleFragLen=0; bleFragTotal=0;
            transport.handleIncomingRawPacket(d, n, "BLE"); return; }
        if (d[0] == 1) { bleFragLen=0; bleFragTotal=tot; bleFragNext=1;
            memcpy(bleFragBuf, d+5, n-5); bleFragLen=n-5; return; }
        if (tot != bleFragTotal || seq != bleFragNext) { bleFragLen=0; bleFragTotal=0;
            transport.handleIncomingRawPacket(d, n, "BLE"); return; }
        if (bleFragLen + n - 5 <= sizeof(bleFragBuf)) {
            memcpy(bleFragBuf+bleFragLen, d+5, n-5); bleFragLen += n-5;
        }
        bleFragNext++;
        if (d[0] == 3) { transport.handleIncomingRawPacket(bleFragBuf, bleFragLen, "BLE");
            bleFragLen=0; bleFragTotal=0; }
    }
};

static BleServerCb gBleServerCb;
static BleRxCb     gBleRxCb;

// ---- Beginner-Friendly Phone Setup Portal (192.168.4.1) ----
static const char SETUP_HTML[] PROGMEM = R"HTML(
<!DOCTYPE html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>INTERmesh TCP Setup</title>
<style>
body{font-family:system-ui,sans-serif;background:#1a162c;color:#eef2ff;padding:20px;max-width:420px;margin:auto}
h2{color:#4ff6fb;margin-bottom:6px}p{color:#9aa0c4;font-size:14px}
label{display:block;margin-top:12px;font-size:13px;color:#b8c2e0}
input{width:100%;padding:10px;margin-top:4px;border-radius:8px;border:1px solid #38315a;background:#241f3d;color:#fff;box-sizing:border-box}
button{width:100%;margin-top:18px;padding:12px;border:none;border-radius:8px;background:#4ff6fb;color:#1a162c;font-weight:700;font-size:15px}
</style></head><body>
<h2>INTERmesh TCP Setup</h2>
<p>Connect your T-Deck Plus to Wi-Fi and your Ratspeak / Reticulum TCP hub (No LoRa).</p>
<form method="POST" action="/save">
<label>Display Name</label><input name="name" placeholder="INTERmesh-User">
<label>Wi-Fi Network (SSID)</label><input name="ssid" required>
<label>Wi-Fi Password</label><input name="pass" type="password">
<label>Reticulum / Ratspeak TCP Host</label><input name="host" value="rns.ratspeak.org">
<label>TCP Port</label><input name="port" type="number" value="4242">
<button type="submit">Save &amp; Connect</button>
</form></body></html>
)HTML";


// ================= Ratspeak protocol core (Phase 1+2) =================
// Iface IDs: 1=TCP hub client, 2=local TCP server peer, 3=BLE Peer
static String hexOf(const uint8_t* d, size_t n) {
    String out; out.reserve(n*2);
    for (size_t i=0;i<n;i++){ char b[3]; snprintf(b,sizeof b,"%02x",d[i]); out+=b; }
    return out;
}
static bool unhex(const String& h, uint8_t* out, size_t n) {
    if (h.length() != (int)(n*2)) return false;
    for (size_t i=0;i<n;i++) out[i]=(uint8_t)strtol(h.substring(i*2,i*2+2).c_str(),nullptr,16);
    return true;
}
static void secureWipe(void* p, size_t n){ volatile uint8_t* v=(volatile uint8_t*)p; while(n--) *v++=0; }

// lxmf.delivery destination hash from an identity hash (documented in
// ratspeak_protocol.h): sha256(sha256("lxmf.delivery")[:10] || identity)[:16].
// This is how a #public room sender (RRC source = identity hash) becomes a
// directly messageable LXMF peer/contact.
static String lxmfDestFromIdentity(const uint8_t identity[16]) {
    uint8_t nameHash[32], buf[26], out[32];
    mbedtls_sha256((const uint8_t*)"lxmf.delivery", 13, nameHash, 0);
    memcpy(buf, nameHash, 10); memcpy(buf + 10, identity, 16);
    mbedtls_sha256(buf, sizeof buf, out, 0);
    return hexOf(out, 16);
}

void ReticulumTransport::initProtocol() {
    if (_protocolAttempted) return;
    _protocolAttempted = true;
    const char* v = rs_handheld_rns_version();
    _stats.protocolVersion = v ? v : "?";
    Serial.printf("[RATSPEAK] protocol lib %s\n", _stats.protocolVersion.c_str());
    if (rs_handheld_rns_init(&_ctx) != RS_HANDHELD_OK || !_ctx) {
        Serial.println("[RATSPEAK] ctx init FAILED"); return;
    }
    Preferences prefs;
    if (!prefs.begin("intermesh", false)) {
        Serial.println("[RATSPEAK] NVS open FAILED - protocol skipped"); return;
    }
    uint8_t key[64]; uint8_t idHash[16]; uint8_t pub[64];
    size_t stored = prefs.getBytesLength("identity");
    bool haveKey = false;
    if (stored == 64) {
        if (prefs.getBytes("identity", key, 64) != 64) {
            Serial.println("[RATSPEAK] identity read short - NOT auto-replacing");
            prefs.end(); secureWipe(key, sizeof key); return;
        }
        haveKey = rs_handheld_rns_validate_identity(key, idHash, pub) == RS_HANDHELD_OK;
        if (!haveKey) Serial.println("[RATSPEAK] stored identity corrupt - NOT auto-replacing");
    } else if (stored == 0) {
        uint8_t entropy[64];
        esp_fill_random(entropy, sizeof entropy); // WiFi/BLE radios already started
        if (rs_handheld_rns_create_identity(entropy, key, idHash) == RS_HANDHELD_OK) {
            prefs.putBytes("identity", key, 64);
            haveKey = true;
            Serial.println("[RATSPEAK] new identity created + persisted to NVS");
        }
        secureWipe(entropy, sizeof entropy);
    } else {
        Serial.printf("[RATSPEAK] stored identity wrong size %u - NOT auto-replacing\n", (unsigned)stored);
    }
    _announceOrder = prefs.getULong64("annOrder", 0);
    prefs.end();
    if (!haveKey) { secureWipe(key,sizeof key); return; }
    memcpy(_identityHash, idHash, 16);
    if (rs_handheld_rns_load_identity(_ctx, key) != RS_HANDHELD_OK) {
        secureWipe(key,sizeof key); Serial.println("[RATSPEAK] load_identity FAILED"); return;
    }
    secureWipe(key, sizeof key);
    if (rs_handheld_rns_destination_hash(_ctx, _destHash) != RS_HANDHELD_OK) {
        Serial.println("[RATSPEAK] destination_hash FAILED"); return;
    }
    _stats.localAddressHex = hexOf(_destHash, 16);

    size_t nodeSize = rs_handheld_rns_transport_size(RS_HANDHELD_PROFILE_SMALL);
    size_t nodeAlign = rs_handheld_rns_transport_align(RS_HANDHELD_PROFILE_SMALL);
    Serial.printf("[RATSPEAK] node size=%u align=%u psram_free=%u\n", (unsigned)nodeSize,
                  (unsigned)nodeAlign, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (!nodeSize || !nodeAlign || (nodeAlign & (nodeAlign - 1)) || nodeAlign > 4096) {
        Serial.println("[RATSPEAK] wrong-profile .a / bad align"); return;
    }
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < nodeSize + 65536) {
        Serial.println("[RATSPEAK] PSRAM too low for node - protocol skipped"); return;
    }
    _nodeBuf = (uint8_t*)heap_caps_aligned_alloc(nodeAlign, nodeSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!_nodeBuf) { Serial.println("[RATSPEAK] PSRAM node alloc FAILED"); return; }
    if (((uintptr_t)_nodeBuf % nodeAlign) != 0) {
        Serial.println("[RATSPEAK] node buffer misaligned - protocol skipped");
        heap_caps_free(_nodeBuf); _nodeBuf = nullptr; return;
    }
    if (rs_handheld_rns_open_transport(_ctx, RS_HANDHELD_PROFILE_SMALL, _identityHash, 0,
                                       _nodeBuf, nodeSize) != RS_HANDHELD_OK) {
        Serial.println("[RATSPEAK] open_transport FAILED");
        heap_caps_free(_nodeBuf); _nodeBuf = nullptr; return;
    }
    // NOTE: enable_stamps deliberately NOT called yet - with stamps on, announce
    // returns PENDING until a destination stamp is searched/installed (Phase 3).
    _protocolReady = true;
    _stats.protocolReady = true;
    seedContactKeys(); // contacts messageable immediately, no re-announce wait
    Serial.printf("[RATSPEAK] ready dest=%s node=%uB PSRAM\n",
                  _stats.localAddressHex.c_str(), (unsigned)nodeSize);
    _uiDirty = true;
}

void ReticulumTransport::syncInterfaces() {
    if (!_protocolReady) return;
    bool live[7] = {};
    live[1] = _stats.tcpClientUp;
    live[2] = _stats.tcpServerClients > 0;
    live[3] = _stats.bleConnectedPeers > 0;
    for (int id = 1; id <= 3; id++) {
        if (live[id] != _ifaceLive[id]) {
            _ifaceLive[id] = live[id];
            if (live[id]) _ifaceGen[id] = _ifaceGen[id] + 1;
            if (!live[id]) rs_handheld_rns_outbound_retire_interface(_ctx, id);
            Serial.printf("[RATSPEAK] iface %d %s gen=%lu\n", id, live[id]?"up":"down",
                          (unsigned long)_ifaceGen[id]);
            if (live[id]) _lastAnnounceMs = 0; // announce on new link
            rs_handheld_rns_update_interface(_ctx, id, live[id] ? _ifaceGen[id] : 0,
                                             RS_HANDHELD_IFACE_MODE_FULL, 250000, live[id] ? 1 : 0);
            if (live[id])
                rs_handheld_rns_update_interface_capacity(_ctx, id, _ifaceGen[id], 500);
        }
    }
}

bool ReticulumTransport::sendRawOnIface(uint8_t iface, const uint8_t* data, size_t len) {
    if (iface == 3) {
        if (_stats.bleConnectedPeers == 0) return false;
        sendFrameOverBle(data, len); return true;
    }
    WiFiClient* c = (iface == 1) ? &tcpClient : (iface == 2) ? &tcpServerPeer : nullptr;
    if (!c || !c->connected()) return false;
    uint8_t out[MAX_RNS_MTU * 2 + 2]; size_t pos = 0;
    out[pos++] = HDLC_FLAG;
    for (size_t i = 0; i < len && pos < sizeof(out) - 3; i++) {
        if (data[i] == HDLC_FLAG || data[i] == HDLC_ESC) { out[pos++] = HDLC_ESC; out[pos++] = data[i] ^ HDLC_ESC_MASK; }
        else out[pos++] = data[i];
    }
    out[pos++] = HDLC_FLAG;
    c->write(out, pos);
    _stats.txPackets++;
    return true;
}

void ReticulumTransport::sendRawAllLive(const uint8_t* data, size_t len) {
    for (uint8_t id = 1; id <= 3; id++) if (_ifaceLive[id]) sendRawOnIface(id, data, len);
}

void ReticulumTransport::drainOutbound() {
    if (!_protocolReady) return;
    for (int i = 0; i < 6; i++) {
        uint32_t gens[7] = {};
        for (int id = 1; id <= 3; id++) gens[id] = _ifaceLive[id] ? _ifaceGen[id] : 0;
        uint8_t frame[600]; size_t len = 0; uint64_t ident = 0; uint8_t targets = 0;
        uint32_t outGens[7]; uint8_t lifetime[RS_HANDHELD_TX_LIFETIME_BYTES];
        if (rs_handheld_rns_outbound_select(_ctx, 0, 0, gens, 1, frame, sizeof frame,
                                            &len, &ident, &targets, outGens, lifetime) != RS_HANDHELD_OK || !len)
            return;
        for (uint8_t id = 1; id <= 3; id++)
            if (targets & (1u << id)) sendRawOnIface(id, frame, len);
    }
}

void ReticulumTransport::handleLocalFrame(const rs_handheld_local_frame_t& f, uint8_t iface) {
    // RRC Link session frames (addressed to our link id)
    if (_rrcState >= 1 && !memcmp(f.destination_hash, _linkId, 16)) {
        if (f.packet_type == 3 && f.context == 0xFF && _rrcState == 1) { // LRPROOF
            uint8_t respPub[32]; int32_t valid = 0;
            if (rs_handheld_rns_link_proof_validate(_rrcHubPub, _linkId, f.payload, f.payload_len, respPub, &valid) == RS_HANDHELD_OK && valid &&
                rs_handheld_rns_link_derive(_linkEph, respPub, _linkId, _linkKey) == RS_HANDHELD_OK) {
                secureWipe(_linkEph, 32);
                double rtt = (millis() - _linkReqMs) / 1000.0; if (rtt < 0.001) rtt = 0.001;
                uint8_t mp[9]; mp[0] = 0xCB; uint64_t bits; memcpy(&bits, &rtt, 8);
                for (int i = 0; i < 8; i++) mp[1+i] = (bits >> (56 - 8*i)) & 0xFF;
                rrcSendPlain(0xFE, mp, 9); // LRRTT activation
                _rrcState = 2; _rrcStatus = "Handshaking with " + _rrcHubName + "... (3/5 identifying)";
                uint8_t ident[128];
                if (rs_handheld_rns_link_identify(_ctx, _linkId, ident) == RS_HANDHELD_OK)
                    rrcSendPlain(0xFB, ident, 128); // LINKIDENTIFY
                _rrcState = 3; _rrcStatus = "Handshaking with " + _rrcHubName + "... (4/5 HELLO sent)";
                const char* ver = "INTERmesh 1.0"; // HELLO body {0:name(lib),1:ver,2:caps} spec 0.1.3
                rrcStepMemo(3, "Handshaking with " + _rrcHubName + "... hub replied, HELLO sent, waiting for WELCOME...");
                rrcSendKind(1, nullptr, (const uint8_t*)ver, strlen(ver), 3); // HELLO
                Serial.println("[RRC] link ACTIVE + identify + HELLO sent");
            } else {
                Serial.println("[RRC] LRPROOF invalid");
                if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size())
                    _rrcHubs[_rrcHubIdx].failedUntilMs = millis() + 60000;
                rrcClose("Hub reply invalid");
                if (rrcSelectNextHub())
                    rrcAddMemo("Hub reply invalid - handshaking with next hub: " + _rrcHubName + "...");
                _rrcRetryMs = millis(); return;
            }
            _uiDirty = true; return;
        }
        if (f.context == 0xFD && _rrcState >= 2) { // link packet proof from hub
            _rrcKeepMs = millis();
            if (_rrcPendingConfirmMs) {
                _rrcPendingConfirmMs = 0;
                rrcAddMemo("Hub confirmed receipt of your message in #" + _rrcRoom +
                           " (sent as " + rrcNick() + ").");
                Serial.println("[RRC] hub proof received - MSG delivered");
                _uiDirty = true;
            }
            return;
        }
        if (f.packet_type == 0 && _rrcState >= 2) {
            static uint8_t plain[600]; size_t plen = 0;
            if (rs_handheld_rns_link_decrypt(_linkKey, f.payload, f.payload_len, plain, sizeof plain, &plen) == RS_HANDHELD_OK) {
                _rrcKeepMs = millis();
                if (f.context == 0xFA) { uint8_t ka = 0xFF; rrcSendPlain(0xFA, &ka, 1); return; }
                if (f.context == 0xFC) { rrcClose("Hub closed link"); return; }
                if (f.context == 0x00) rrcHandlePlain(plain, plen, f.packet_hash);
            }
            return;
        }
        return;
    }
    if (f.packet_type != 0 || f.context != 0) return;
    // static: message struct is ~700B, keep off stack
    static rs_handheld_lxmf_message_t msg;
    uint8_t srcPub[64];
    auto st = rs_handheld_rns_lxmf_parse_auto(_ctx, f.payload, f.payload_len, &msg, srcPub);
    if (st == RS_HANDHELD_ERR_SOURCE_UNKNOWN) {
        uint8_t src[16]; uint8_t hint;
        if (rs_handheld_rns_lxmf_peek_source_hint(_ctx, f.payload, f.payload_len, src, &hint) == RS_HANDHELD_OK) {
            uint8_t tag[16]; esp_fill_random(tag, sizeof tag);
            rs_handheld_rns_request_path(_ctx, src, tag, iface, millis());
            Serial.println("[RATSPEAK] LXMF from unknown source, path requested");
        }
        return;
    }
    if (st != RS_HANDHELD_OK) { Serial.printf("[RATSPEAK] lxmf_parse_auto failed %d\n", (int)st); return; }
    String srcHex = hexOf(msg.source_hash, 16);
    { std::array<uint8_t,64> pk; memcpy(pk.data(), srcPub, 64); _peerKeys[srcHex] = pk; }
    String label = srcHex.substring(0, 8) + "...";
    for (auto& p : _peers) if (p.destHash == srcHex) label = p.displayName;
    for (auto& c : _contacts) if (c.destHash == srcHex && c.name.length()) label = c.name;
    upsertPeer(srcHex, label, 0, iface == 3 ? "BLE" : "TCP", "person");
    ChatMessage m;
    m.peerHash = srcHex; m.senderLabel = label;
    m.senderDestHash = srcHex;
    m.body = String((const char*)msg.content, msg.content_len);
    if (msg.title_len) m.body = String((const char*)msg.title, msg.title_len) + "\n" + m.body;
    m.outgoing = false; m.delivered = true; m.timestampMs = millis();
    m.epochSec = validEpochSec();
    _messages.push_back(m);
    if (_messages.size() > 60) _messages.erase(_messages.begin());
    fsAppendChatLog(m.senderLabel, m.peerHash, m.body, false);
    _incomingAlert = true; _uiDirty = true; _chatDirty = true;
    if (_unreadChat < 99) _unreadChat++;
    // Delivery proof back to sender
    uint8_t proof[RS_HANDHELD_PROOF_MAX]; size_t proofLen = 0;
    if (rs_handheld_rns_proof_build(_ctx, f.packet_hash, 1, proof, sizeof proof, &proofLen) == RS_HANDHELD_OK) {
        uint8_t raw[160]; size_t rawLen = 0;
        if (rs_handheld_rns_packet_build(0, 3, 0, 0, nullptr, f.packet_hash, proof, proofLen,
                                         raw, sizeof raw, &rawLen) == RS_HANDHELD_OK && rawLen)
            sendRawOnIface(iface, raw, rawLen);
    }
}

void ReticulumTransport::ingestPacket(const uint8_t* data, size_t len, uint8_t iface, const char* via) {
    if (!_protocolReady) { parseReticulumPacket(data, len, via); return; }
    static rs_handheld_announce_event_t ev;
    static rs_handheld_local_frame_t local;
    int32_t action = -1;
    auto st = rs_handheld_rns_packet_ingest_with_mode(_ctx, data, len, iface,
                RS_HANDHELD_IFACE_MODE_FULL, millis(), &action, &ev, &local);
    if (st != RS_HANDHELD_OK) return;
    if (action == RS_HANDHELD_INGEST_LEARNED_ANNOUNCE || action == RS_HANDHELD_INGEST_SCHEDULED_ANNOUNCE) {
        String destHex = hexOf(ev.destination_hash, 16);
        std::array<uint8_t,64> pk; memcpy(pk.data(), ev.public_key, 64);
        _peerKeys[destHex] = pk;
        int32_t changed = 0;
        rs_handheld_rns_known_dest_learn(_ctx, ev.destination_hash, ev.public_key, millis(), &changed);
        // app_data: msgpack [bin(name), nil, []] per handheld encodeAnnounceName
        String name = destHex.substring(0, 8) + "...";
        if (ev.app_data_len >= 3 && ev.app_data[0] == 0x93 && ev.app_data[1] == 0xC4) {
            uint8_t nl = ev.app_data[2];
            if (3 + nl <= ev.app_data_len && nl > 0)
                name = String((const char*)ev.app_data + 3, nl);
        }
        uint8_t hops = (len > 1) ? data[1] : 0;
        upsertPeer(destHex, name, hops, via, "person"); // lxmf.delivery announce
        // Contact key/name refresh + flush messages queued waiting for a key
        for (auto& c : _contacts) {
            if (c.destHash != destHex) continue;
            String pubHex = hexOf(ev.public_key, 64);
            bool changed = (c.pubkeyHex != pubHex);
            if (changed) c.pubkeyHex = pubHex;
            if (c.identityHash.isEmpty()) { c.identityHash = hexOf(ev.identity_hash, 16); changed = true; }
            if (changed) saveContacts();
        }
        for (size_t i = 0; i < _pendingPeerMsgs.size();) {
            if (_pendingPeerMsgs[i].destHash == destHex) {
                String txt = _pendingPeerMsgs[i].text;
                _pendingPeerMsgs.erase(_pendingPeerMsgs.begin() + i);
                bool ok = sendMessageInternal(destHex, txt, false);
                for (int j = (int)_messages.size() - 1; j >= 0; j--)
                    if (_messages[j].outgoing && _messages[j].peerHash == destHex &&
                        _messages[j].body == txt) { _messages[j].delivered = ok; break; }
                _chatDirty = true;
                rrcAddMemo(String("Queued message to ") + name + (ok ? " sent." : " could not be sent."));
            } else i++;
        }
        Serial.printf("[RATSPEAK] announce %s (%s) via %s hops=%u\n", name.c_str(), destHex.c_str(), via, hops);
    } else if (action == RS_HANDHELD_INGEST_ANNOUNCE_RRC) {
        rs_handheld_rrc_span_t nm;
        String hubName = (rs_handheld_rrc_announce_name(ev.app_data, ev.app_data_len, &nm) == RS_HANDHELD_OK && nm.length)
            ? String((const char*)ev.app_data + nm.offset, nm.length)
            : hexOf(ev.destination_hash, 16).substring(0, 12);
        int found = -1;
        for (int i = 0; i < (int)_rrcHubs.size(); i++)
            if (!memcmp(_rrcHubs[i].dest, ev.destination_hash, 16)) { found = i; break; }
        if (found < 0 && _rrcHubs.size() < 12) {
            RrcHub h; memcpy(h.dest, ev.destination_hash, 16); memcpy(h.pub, ev.public_key, 64);
            h.name = hubName; h.iface = iface; h.failedUntilMs = 0;
            _rrcHubs.push_back(h); found = _rrcHubs.size() - 1;
        } else if (found >= 0) {
            memcpy(_rrcHubs[found].pub, ev.public_key, 64);
            _rrcHubs[found].name = hubName; _rrcHubs[found].iface = iface;
        }
        if (found >= 0) {
            _rrcHubs[found].lastAnnounceMs = millis();
            _rrcHubs[found].announceCount++;
        }
        Serial.printf("[RRC] hub discovered %s (%u known)\n", hubName.c_str(), (unsigned)_rrcHubs.size());
        upsertPeer(hexOf(ev.destination_hash, 16), hubName, (len > 1) ? data[1] : 0, via, "hub"); // rrc.hub
        if (_rrcState == 0 && !_rrcHubKnown) rrcSelectNextHub();
        _uiDirty = true;
    } else if (action == RS_HANDHELD_INGEST_ANNOUNCE_PROPAGATION) {
        // lxmf.propagation node: public announce only, not a contact
        upsertPeer(hexOf(ev.destination_hash, 16), "propagation node",
                   (len > 1) ? data[1] : 0, via, "propagation");
    } else if (action == RS_HANDHELD_INGEST_LOCAL_FRAME) {
        handleLocalFrame(local, iface);
    } else if (action == RS_HANDHELD_INGEST_PATH_REQUEST_SELF) {
        uint8_t tag[16]; size_t tagLen = 0;
        rs_handheld_rns_take_own_path_request_tag(_ctx, tag, &tagLen);
        if (millis() - _lastAnnounceMs > 10000) _lastAnnounceMs = 0;
    }
    drainOutbound();
}

void ReticulumTransport::protocolLoop() {
    if (!_protocolReady) return;
    // Drain RX queue (BLE callback enqueues; TCP enqueues too)
    int budget = 12;
    uint32_t ingestStart = millis();
    while (_rxTail != _rxHead && budget-- > 0 && millis() - ingestStart < 6) {
        RxItem& it = _rxQueue[_rxTail];
        ingestPacket(it.data, it.len, it.iface, it.iface == 3 ? "BLE" : (it.iface == 2 ? "TCP-LAN" : "TCP"));
        _rxTail = (_rxTail + 1) % RX_QUEUE;
    }
    syncInterfaces();
    if (bleAnnouncePending) { bleAnnouncePending = false; _lastAnnounceMs = 0; }
    uint32_t now = millis();
    if (now - _lastTickMs > 1000) {
        _lastTickMs = now;
        rs_handheld_rns_tick(_ctx, now);
        drainOutbound();
    }
    rrcLoop();
    bool anyLive = _ifaceLive[1] || _ifaceLive[2] || _ifaceLive[3];
    if (anyLive && (_lastAnnounceMs == 0 || now - _lastAnnounceMs > 10UL*60UL*1000UL))
        sendAnnounce();
}

void ReticulumTransport::initLocalIdentity() {
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char hex[33];
    snprintf(hex, sizeof(hex),
             "%02x%02x%02x%02x%02x%02x696e7465726d%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
             mac[5] ^ 0xA5, mac[4] ^ 0x5A, mac[3] ^ 0x3C, mac[2] ^ 0xC3);
    _stats.localAddressHex = String(hex);
}

// 802.11 limits: SSID 1..32 bytes; WPA passphrase 8..63 chars (or 64 hex PSK);
// empty password = open network. Anything else saved by wizard/portal/JSON
// must never reach WiFi.begin() - reject with a memo instead.
static bool wifiCredsValid(const String& ssid, const String& pass, String& why) {
    if (ssid.isEmpty()) { why = "no SSID saved"; return false; }
    if (ssid.length() > 32) { why = "SSID longer than 32 bytes"; return false; }
    if (!pass.isEmpty() && (pass.length() < 8 || pass.length() > 64)) {
        why = "password must be 8-63 characters"; return false;
    }
    return true;
}
static String safeHostname(const String& name) {
    String h;
    for (size_t i = 0; i < name.length() && h.length() < 32; i++) {
        char c = name[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-') h += c;
        else if (c == ' ' || c == '_') h += '-';
    }
    while (h.startsWith("-")) h.remove(0, 1);
    while (h.endsWith("-")) h.remove(h.length() - 1);
    return h.isEmpty() ? String("INTERmesh") : h;
}
static bool wifiHeapOk() {
    // esp_wifi_init/start allocate wifi task + RX/TX buffers from internal
    // RAM and IDF aborts on alloc failure (stage-7 crash) - Arduino's
    // WiFi.mode() returning false never gets a chance. Demand real headroom
    // (free AND largest block) before touching the radio at all.
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= 70000 &&
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= 32000;
}

static void heapLog(const char* tag) {
    Serial.printf("[STAGE] %s heap int=%u (largest %u) psram=%u\n", tag,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    Serial.flush();
}

void ReticulumTransport::addSystemMemo(const String& text) {
    // Dedupe: identical memo as the last message within 5 s is a double
    // fire (double tap / toast+memo paths), not new information.
    if (!_messages.empty() && _messages.back().body == text &&
        millis() - _messages.back().timestampMs < 5000) return;
    ChatMessage m; m.peerHash = "system"; m.senderLabel = "INTERmesh";
    m.body = text; m.outgoing = false; m.delivered = true; m.timestampMs = millis();
    m.epochSec = validEpochSec();
    _messages.push_back(m);
    if (_messages.size() > 60) _messages.erase(_messages.begin());
    _chatDirty = true; _uiDirty = true;
}

void ReticulumTransport::beginDeferred(const AppConfig& cfg) {
    _cfg = cfg;
    _begun = true;
    _rrcWanted = cfg.publicJoined; // auto-handshake when WiFi+TCP up
    heapLog("beginDeferred (config only, no radios yet)");
    loadWeatherCache(); // offline forecast from SD before any radio starts
    loadContacts();     // SD /INTERmesh/contacts.json (LittleFS fallback)
    initLocalIdentity();
    addSystemMemo("INTERmesh starting up in stages (GPS, Wi-Fi, Bluetooth, "
                  "Reticulum) so no single subsystem can bootloop the device.");
}

// Each step: heap-checked, logged, fail-safe. Returning false = skipped for
// low heap; caller may retry later. A skipped subsystem never aborts boot.
bool ReticulumTransport::stepWiFi() {
    if (_wifiStarted) return true;
    heapLog("stepWiFi before");
    if (!wifiHeapOk()) {
        Serial.println("[STAGE] WiFi SKIPPED (low/fragmented internal heap)");
        addSystemMemo("Wi-Fi waiting for memory (Bluetooth is off by "
                      "default to free RAM). Retrying automatically.");
        return false;
    }
    if (!_cfg.wifiSsid.isEmpty()) {
        String why;
        if (!wifiCredsValid(_cfg.wifiSsid, _cfg.wifiPass, why)) {
            Serial.printf("[WIFI] saved credentials invalid: %s\n", why.c_str());
            addSystemMemo("Saved Wi-Fi credentials invalid (" + why +
                          "). Fix them in Setup > Scan; not connecting.");
            _wifiStarted = true; // do not spin: user action needed
            return true;
        }
    }
    if (!initWiFi()) {     // checked esp_wifi init via Arduino returns
        addSystemMemo("Wi-Fi radio failed to start - will retry. "
                      "UI/Reticulum still run.");
        return false;
    }
    heapLog("stepWiFi after");
    if (_cfg.wifiSsid.isEmpty())
        addSystemMemo("No saved Wi-Fi network. Join 'INTERmesh-Setup' from "
                      "your phone (192.168.4.1) or use Setup > Scan.");
    else
        Serial.printf("[WIFI] connecting to saved SSID '%s'\n", _cfg.wifiSsid.c_str());
    return _wifiStarted;
}

bool ReticulumTransport::manualStartBle() {
    if (_bleStarted) return true;
    if (!_cfg.blePeerEnabled) { addSystemMemo("Bluetooth is OFF. Tap the bluetooth tile to enable it."); return false; }
    if (gIntermeshBtMemReleased || _bleStoppedThisBoot) {
        addSystemMemo("Bluetooth enabled - reboot, wait for Wi-Fi/Reticulum, then tap the bluetooth tile again to start it.");
        return false;
    }
    uint32_t now = millis();
    if (!_stats.wifiConnected || !_protocolReady || !_radiosStableSinceMs ||
        now - _radiosStableSinceMs < 30000) {
        addSystemMemo("Bluetooth start waits until Wi-Fi + Reticulum are stable for 30 seconds. Try again shortly.");
        return false;
    }
    heapLog("manualStartBle before");
    if (!bleHeapOk()) {
        addSystemMemo("Bluetooth peer skipped: low memory. Wi-Fi + Reticulum still run.");
        return false;
    }
    initBLE();
    heapLog("manualStartBle after");
    if (_stats.bleAdvertising) addSystemMemo("Bluetooth peer advertising (manual start).");
    return _bleStarted;
}
bool ReticulumTransport::stepBLE() { return manualStartBle(); } // legacy alias, boot no longer calls it

bool ReticulumTransport::stepProtocol() {
    if (_protocolAttempted) return _protocolReady;
    heapLog("stepProtocol before");
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < 300000 ||
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 25000) {
        Serial.println("[STAGE] protocol SKIPPED (low heap)");
        addSystemMemo("Reticulum protocol skipped: low memory.");
        _protocolAttempted = true; // do not spin retrying every loop
        return false;
    }
    initProtocol();
    heapLog("stepProtocol after");
    if (!_protocolReady)
        addSystemMemo("Reticulum protocol failed to start - see serial [RATSPEAK] log. "
                      "UI/Wi-Fi/Bluetooth still work.");
    return _protocolReady;
}

void ReticulumTransport::begin(const AppConfig& cfg) {
    beginDeferred(cfg);
    stepWiFi(); stepProtocol(); // BLE manual only
}

void ReticulumTransport::reconfigure(const AppConfig& cfg) {
    bool wifiChanged = (cfg.wifiSsid != _cfg.wifiSsid || cfg.wifiPass != _cfg.wifiPass);
    bool hostChanged = (cfg.tcpHost != _cfg.tcpHost || cfg.tcpPort != _cfg.tcpPort);
    bool bleChanged  = (cfg.blePeerEnabled != _cfg.blePeerEnabled);
    _cfg = cfg;
    if (hostChanged) { if (tcpClient.connected()) tcpClient.stop(); _stats.tcpClientUp = false; }
    // Start Wi-Fi if credentials changed OR the boot stage never got it
    // running (skipped for heap / wizard saved after stages). Channel or
    // host edits alone still must not drop a live hotspot connection.
    // Goes through stepWiFi() so heap + credential gates always apply.
    if (wifiChanged) _wifiStarted = false;
    if (wifiChanged || (!_wifiStarted && !_cfg.wifiSsid.isEmpty())) stepWiFi();
    if (bleChanged) setBleEnabled(_cfg.blePeerEnabled);
    _uiDirty = true;
}

void ReticulumTransport::joinChannel(const String& host, uint16_t port) {
    // Joining a public channel = new TCP hub + fresh RRC handshake.
    // WiFi (especially a phone hotspot) is deliberately left alone.
    _cfg.tcpHost = host; _cfg.tcpPort = port; _cfg.publicJoined = true; _rrcWanted = true; _rrcMemoMask = 0;
    configSave(_cfg);
    if (tcpClient.connected()) tcpClient.stop();
    _stats.tcpClientUp = false;
    tcpFailCount = 0; lastTcpReconnectMs = 0;
    if (_rrcState >= 1) rrcClose("Switching channel");
    _rrcHubKnown = false; _rrcMemoShown = false; _rrcPathTries = 0; _rrcHubIdx = -1;
    for (auto& h : _rrcHubs) h.failedUntilMs = 0;
    _rrcStatus = "Channel selected - handshake will send automatically";
    rrcStepMemo(0, "Channel selected. Sending handshake automatically when Wi-Fi/TCP is up...");
    _uiDirty = true;
}

bool ReticulumTransport::initWiFi() {
    if (_cfg.wifiSsid.isEmpty()) {
        startSetupPortal();
        _wifiStarted = _stats.setupPortalActive;
        return _wifiStarted;
    }
    String why;
    if (!wifiCredsValid(_cfg.wifiSsid, _cfg.wifiPass, why)) {
        Serial.printf("[WIFI] refusing invalid credentials: %s\n", why.c_str());
        return false;
    }
    if (!wifiHeapOk() && WiFi.getMode() == WIFI_MODE_NULL) {
        Serial.println("[WIFI] init refused: low internal heap (would abort in esp_wifi_init)");
        return false;
    }
    stopSetupPortal();
    if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == _cfg.wifiSsid) {
        _stats.wifiConnected = true; // already on this network: do not bounce it
        _wifiStarted = true;
        return true;
    }
    WiFi.persistent(false);
    WiFi.setAutoReconnect(true);
    // Checked: esp_wifi_init/start errors surface as mode()==false here.
    // Never assume success - a failed init must skip, not bootloop.
    if (!WiFi.mode(WIFI_STA)) {
        Serial.println("[WIFI] WiFi.mode(STA) FAILED (esp_wifi_init/start error)");
        heapLog("wifi mode failed");
        return false;
    }
    // Modem sleep + low TX power made phone hotspots drop us after room join
    // (burst traffic, then silence -> hotspot deauths a sleeping client).
    WiFi.setSleep(false);
    WiFi.setTxPower(WIFI_POWER_19_5dBm);
    WiFi.setHostname(safeHostname(_cfg.nodeName).c_str());
    wl_status_t st = _cfg.wifiPass.isEmpty()
        ? WiFi.begin(_cfg.wifiSsid.c_str())
        : WiFi.begin(_cfg.wifiSsid.c_str(), _cfg.wifiPass.c_str());
    Serial.printf("[WIFI] begin ssid_len=%u pass_len=%u status=%d\n",
                  (unsigned)_cfg.wifiSsid.length(),
                  (unsigned)_cfg.wifiPass.length(), (int)st);
    lastWifiAttemptMs = millis();
    _stats.tcpServerListening = false;
    _wifiStarted = true;
    heapLog("initWiFi after");
    return true;
}

void ReticulumTransport::connectWifi(const String& ssid, const String& pass) {
    _cfg.wifiSsid = ssid;
    _cfg.wifiPass = pass;
    configSave(_cfg);
    _wifiStarted = false;
    stepWiFi(); // heap + credential gates; memo on refusal
    _uiDirty = true;
}

void ReticulumTransport::startWifiScan() {
    if (_wifiScanning) return;
    if (!wifiHeapOk() && WiFi.getMode() == WIFI_MODE_NULL) {
        addSystemMemo("Wi-Fi scan waiting for memory - try again shortly.");
        return;
    }
    stopSetupPortal();
    WiFi.persistent(false);
    WiFi.setAutoReconnect(true);
    if (!WiFi.mode(WIFI_STA)) {
        addSystemMemo("Wi-Fi radio failed to start for scan - will retry.");
        return;
    }
    _wifiStarted = true;
    WiFi.setSleep(false);
    _wifiNetworks.clear();
    _wifiScanning = true;
    WiFi.scanNetworks(true, false);
    _uiDirty = true;
}

bool ReticulumTransport::wifiScanReady() {
    if (!_wifiScanning) return false;
    int n = WiFi.scanComplete();
    if (n == WIFI_SCAN_RUNNING) return false;
    _wifiScanning = false;
    _wifiNetworks.clear();
    if (n > 0) {
        for (int i = 0; i < n && (int)_wifiNetworks.size() < 20; i++) {
            String ssid = WiFi.SSID(i);
            if (ssid.isEmpty()) continue;
            bool dup = false;
            for (auto& w : _wifiNetworks) if (w.ssid == ssid) { dup = true; if (WiFi.RSSI(i) > w.rssi) w.rssi = WiFi.RSSI(i); break; }
            if (!dup) { WifiNetwork w; w.ssid = ssid; w.rssi = WiFi.RSSI(i); w.secured = WiFi.encryptionType(i) != WIFI_AUTH_OPEN; _wifiNetworks.push_back(w); }
        }
        // strongest first (simple bubble sort, max 20)
        for (size_t i = 0; i < _wifiNetworks.size(); i++)
            for (size_t j = i + 1; j < _wifiNetworks.size(); j++)
                if (_wifiNetworks[j].rssi > _wifiNetworks[i].rssi) std::swap(_wifiNetworks[i], _wifiNetworks[j]);
    }
    WiFi.scanDelete();
    _wifiDirty = true; _uiDirty = true;
    return true;
}

void ReticulumTransport::startSetupPortal() {
    if (_stats.setupPortalActive) return;
    if (!wifiHeapOk() && WiFi.getMode() == WIFI_MODE_NULL) {
        Serial.println("[WIFI] portal refused: low internal heap");
        return;
    }
    if (!WiFi.mode(WIFI_AP) || !WiFi.softAP("INTERmesh-Setup")) {
        Serial.println("[WIFI] setup portal AP start FAILED");
        _stats.setupPortalActive = false;
        return;
    }
    _stats.setupPortalActive = true;
    _stats.localIp = WiFi.softAPIP().toString();

    setupWeb.on("/", HTTP_GET, []() {
        setupWeb.send(200, "text/html", SETUP_HTML);
    });
    setupWeb.on("/save", HTTP_POST, [this]() {
        if (setupWeb.hasArg("name") && setupWeb.arg("name").length() > 0)
            _cfg.nodeName = setupWeb.arg("name");
        if (setupWeb.hasArg("ssid")) _cfg.wifiSsid = setupWeb.arg("ssid");
        if (setupWeb.hasArg("pass")) _cfg.wifiPass = setupWeb.arg("pass");
        if (setupWeb.hasArg("host") && setupWeb.arg("host").length() > 0)
            _cfg.tcpHost = setupWeb.arg("host");
        if (setupWeb.hasArg("port")) _cfg.tcpPort = (uint16_t)setupWeb.arg("port").toInt();
        configSave(_cfg);
        setupWeb.send(200, "text/html",
                      "<h3>Saved!</h3><p>INTERmesh is connecting to your Wi-Fi &amp; TCP server now.</p>");
        delay(400);
        reconfigure(_cfg);
    });
    setupWeb.begin();
    _uiDirty = true;
}

void ReticulumTransport::stopSetupPortal() {
    if (_stats.setupPortalActive) {
        setupWeb.stop();
        WiFi.softAPdisconnect(true);
        _stats.setupPortalActive = false;
    }
}

void ReticulumTransport::initBLE() {
    if (_stats.bleAdvertising) { _bleStarted = true; return; }
    if (gIntermeshBtMemReleased || _bleStoppedThisBoot) {
        Serial.println("[BLE] init refused: BT memory freed this boot");
        return;
    }
    if (!bleHeapOk()) {
        Serial.println("[BLE] init refused: low internal heap");
        addSystemMemo("Bluetooth peer skipped: low memory. Wi-Fi still runs.");
        return;
    }
    bleMarkAttempt(true); // cleared below once advertising; crash = auto-off next boot
    Serial.println("[BLE] NimBLE init..."); Serial.flush();
    NimBLEDevice::init(_cfg.nodeName.c_str());
    Serial.printf("[BLE] NimBLE init done heap int=%u\n",
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL)); Serial.flush();
    NimBLEDevice::setMTU(247); // slim: 517 cost ACL/msys buffers; frag cap is 182
    NimBLEDevice::setPower(ESP_PWR_LVL_P3);
    // Ratspeak Bluetooth Peer spec: NO BLE pairing/bonding (Reticulum encrypts).
    NimBLEDevice::setSecurityAuth(false, false, false);

    bleServer = NimBLEDevice::createServer();
    if (!bleServer) { Serial.println("[BLE] createServer FAILED - BLE skipped"); bleMarkAttempt(false); return; }
    bleServer->setCallbacks(&gBleServerCb);

    NimBLEService* svc = bleServer->createService(RATSPEAK_BLE_PEER_SERVICE_UUID);
    if (!svc) { Serial.println("[BLE] createService FAILED - BLE skipped"); bleMarkAttempt(false); return; }
    NimBLECharacteristic* rxChr = svc->createCharacteristic(
        RATSPEAK_BLE_PEER_RX_CHAR_UUID,
        NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
    if (!rxChr) { Serial.println("[BLE] RX char FAILED - BLE skipped"); bleMarkAttempt(false); return; }
    rxChr->setCallbacks(&gBleRxCb);

    bleTxChar = svc->createCharacteristic(
        RATSPEAK_BLE_PEER_TX_CHAR_UUID,
        NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::READ);
    if (!bleTxChar) { Serial.println("[BLE] TX char FAILED - BLE skipped"); bleMarkAttempt(false); return; }

    svc->start();

    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    if (!adv) { Serial.println("[BLE] getAdvertising FAILED - BLE skipped"); bleMarkAttempt(false); return; }
    // Spec: advertise service UUID only, no device name
    adv->addServiceUUID(RATSPEAK_BLE_PEER_SERVICE_UUID);
    adv->setScanResponse(true);
    adv->setMinPreferred(0x06);
    adv->setMaxPreferred(0x12);
    if (!adv->start()) {
        Serial.println("[BLE] advertising start FAILED - BLE skipped");
        bleMarkAttempt(false);
        return;
    }

    bleMarkAttempt(false); // init survived: clear crash marker
    _stats.bleAdvertising = true;
    _bleStarted = true;
    _uiDirty = true;
    Serial.println("[BLE] advertising Ratspeak Peer service");
}

void ReticulumTransport::stopBLE() {
    if (!_stats.bleAdvertising) return;
    _bleStoppedThisBoot = true; // deinit frees BT mem; re-enable needs reboot
    NimBLEDevice::deinit(true);
    bleServer = nullptr;
    bleTxChar = nullptr;
    _stats.bleAdvertising = false;
    _bleStarted = false;
    _stats.bleConnectedPeers = 0;
    _uiDirty = true;
}

void ReticulumTransport::setBleEnabled(bool enabled) {
    _cfg.blePeerEnabled = enabled;
    if (!enabled) { stopBLE(); return; }
    // Enabling NEVER inits NimBLE in-place (that was the toggle bootloop).
    // Opt-in is persisted by caller; start is a separate manual tile tap
    // after reboot (if BT mem was freed) + 30 s stable Wi-Fi/protocol.
    if (gIntermeshBtMemReleased || _bleStoppedThisBoot)
        addSystemMemo("Bluetooth enabled - reboot, wait for Wi-Fi/Reticulum, then tap the bluetooth tile again to start it.");
    else
        addSystemMemo("Bluetooth enabled - tap the bluetooth tile again to start it once Wi-Fi/Reticulum are stable.");
}

void ReticulumTransport::sendHdlcFrameOverTcp(const uint8_t* payload, size_t len) {
    uint8_t out[MAX_RNS_MTU * 2 + 2];
    size_t pos = 0;
    out[pos++] = HDLC_FLAG;
    for (size_t i = 0; i < len && pos < sizeof(out) - 3; i++) {
        uint8_t b = payload[i];
        if (b == HDLC_FLAG || b == HDLC_ESC) {
            out[pos++] = HDLC_ESC;
            out[pos++] = b ^ HDLC_ESC_MASK;
        } else {
            out[pos++] = b;
        }
    }
    out[pos++] = HDLC_FLAG;

    if (tcpClient.connected()) {
        tcpClient.write(out, pos);
        _stats.txPackets++;
    }
    if (tcpServerPeer && tcpServerPeer.connected()) {
        tcpServerPeer.write(out, pos);
        _stats.txPackets++;
    }
}

void ReticulumTransport::sendFrameOverBle(const uint8_t* payload, size_t len) {
    if (!_stats.bleAdvertising || !bleTxChar || !bleServer) return;
    if (bleServer->getConnectedCount() == 0) return;
    const size_t cap = 182;
    if (len <= cap && len > 0 && (payload[0] < 1 || payload[0] > 3)) {
        bleTxChar->setValue(payload, len); bleTxChar->notify(); _stats.txPackets++; return;
    }
    size_t piece = cap - 5;
    uint16_t total = (uint16_t)((len + piece - 1) / piece);
    if (total < 2) total = 2;
    size_t off = 0;
    for (uint16_t i = 0; i < total; i++) {
        uint8_t frame[182];
        frame[0] = (i == 0) ? 1 : (i == total - 1 ? 3 : 2);
        frame[1] = i >> 8; frame[2] = i & 0xFF;
        frame[3] = total >> 8; frame[4] = total & 0xFF;
        size_t n = 0;
        if (off < len) { n = len - off > piece ? piece : len - off; memcpy(frame+5, payload+off, n); off += n; }
        bleTxChar->setValue(frame, 5 + n); bleTxChar->notify(); delay(8);
    }
    _stats.txPackets++;
}

void ReticulumTransport::pollTcpClient() {
    if (!_stats.wifiConnected || _cfg.tcpHost.isEmpty()) return;

    if (!tcpClient.connected()) {
        _stats.tcpClientUp = false;
        if (millis() - lastTcpReconnectMs > 5000) {
            lastTcpReconnectMs = millis();
            if (tcpClient.connect(_cfg.tcpHost.c_str(), _cfg.tcpPort, 2500)) {
                tcpClient.setNoDelay(true);
                int fd = tcpClient.fd();
                if (fd >= 0) { int on = 1, idle = 20, intvl = 10, cnt = 3;
                    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
                    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
                    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
                    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt)); }
                _stats.tcpClientUp = true;
                tcpFailCount = 0;
                _uiDirty = true;
            } else if (++tcpFailCount >= 3) {
                // Channel unreachable: roll to next public channel automatically
                tcpFailCount = 0;
                for (size_t i = 0; i < PUBLIC_CHANNEL_COUNT; i++) {
                    if (_cfg.tcpHost == PUBLIC_CHANNELS[i].host) {
                        size_t n = (i + 1) % PUBLIC_CHANNEL_COUNT;
                        _cfg.tcpHost = PUBLIC_CHANNELS[n].host;
                        _cfg.tcpPort = PUBLIC_CHANNELS[n].port;
                        configSave(_cfg);
                        _uiDirty = true;
                        break;
                    }
                }
            }
        }
        return;
    }

    _stats.tcpClientUp = true;
    int byteBudget = 4096; // never let a hub burst starve input/UI
    while (tcpClient.available() && byteBudget-- > 0) {
        uint8_t b = (uint8_t)tcpClient.read();
        if (b == HDLC_FLAG) {
            if (hdlcLenClient > 2) {
                handleIncomingRawPacket(hdlcBufClient, hdlcLenClient, "TCP");
            }
            hdlcLenClient = 0;
            hdlcEscClient = false;
        } else if (b == HDLC_ESC) {
            hdlcEscClient = true;
        } else {
            if (hdlcEscClient) {
                b ^= HDLC_ESC_MASK;
                hdlcEscClient = false;
            }
            if (hdlcLenClient < MAX_RNS_MTU) {
                hdlcBufClient[hdlcLenClient++] = b;
            }
        }
    }
}

void ReticulumTransport::pollTcpServer() {
    if (!_stats.tcpServerListening || !_stats.wifiConnected) return;

    if (tcpServer.hasClient()) {
        if (tcpServerPeer && tcpServerPeer.connected()) tcpServerPeer.stop();
        tcpServerPeer = tcpServer.available();
        tcpServerPeer.setNoDelay(true);
        _uiDirty = true;
    }

    _stats.tcpServerClients = (tcpServerPeer && tcpServerPeer.connected()) ? 1 : 0;
    int srvBudget = 2048;
    while (tcpServerPeer && tcpServerPeer.connected() && tcpServerPeer.available() && srvBudget-- > 0) {
        uint8_t b = (uint8_t)tcpServerPeer.read();
        if (b == HDLC_FLAG) {
            if (hdlcLenServer > 2) {
                handleIncomingRawPacket(hdlcBufServer, hdlcLenServer, "TCP-LAN");
            }
            hdlcLenServer = 0;
            hdlcEscServer = false;
        } else if (b == HDLC_ESC) {
            hdlcEscServer = true;
        } else {
            if (hdlcEscServer) {
                b ^= HDLC_ESC_MASK;
                hdlcEscServer = false;
            }
            if (hdlcLenServer < MAX_RNS_MTU) {
                hdlcBufServer[hdlcLenServer++] = b;
            }
        }
    }
}

void ReticulumTransport::handleIncomingRawPacket(const uint8_t* data, size_t len, const char* via) {
    _stats.rxPackets++;
    if (len > 500) len = 500;
    int next = (_rxHead + 1) % RX_QUEUE;
    if (next == _rxTail) return; // queue full, drop
    RxItem& it = _rxQueue[_rxHead];
    memcpy(it.data, data, len); it.len = len;
    it.iface = (strcmp(via,"BLE")==0) ? 3 : (strcmp(via,"TCP-LAN")==0) ? 2 : 1;
    _rxHead = next;
}

void ReticulumTransport::parseReticulumPacket(const uint8_t* pkt, size_t len, const char* via) {
    if (len < 19) return;
    uint8_t flags      = pkt[0];
    uint8_t headerType = (flags >> 6) & 0x01;
    uint8_t packetType = flags & 0x03;
    uint8_t hops       = pkt[1];
    size_t  hashOffset = (headerType == 0) ? 2 : 18;
    if (len < hashOffset + 16) return;

    char hex[33];
    for (int i = 0; i < 16; i++) {
        snprintf(hex + i * 2, 3, "%02x", pkt[hashOffset + i]);
    }
    String destHex(hex);

    if (packetType == 0x01) { // ANNOUNCE
        String label = destHex.substring(0, 8) + "...";
        upsertPeer(destHex, label, hops, via);
    }
}

void ReticulumTransport::upsertPeer(const String& hashHex, const String& name, uint8_t hops, const char* via, const char* type) {
    for (auto& p : _peers) {
        if (p.destHash == hashHex) {
            bool changed = (p.displayName != name && name.indexOf("...") < 0);
            p.hops = hops; p.via = via; p.lastSeenMs = millis();
            if (p.type != type && String(type) != "unknown") { p.type = type; _peersDirty = true; }
            if (changed) { p.displayName = name; _peersDirty = true; _uiDirty = true; }
            return; // repeat announces must not trigger UI rebuilds
        }
    }
    if (_peers.size() >= 32) _peers.erase(_peers.begin());
    ReticulumPeer p;
    p.destHash    = hashHex;
    p.displayName = name;
    p.hops        = hops;
    p.via         = via;
    p.lastSeenMs  = millis();
    p.type        = type;
    _peers.push_back(p);
    _peersDirty = true; _uiDirty = true;
}

bool ReticulumTransport::sendAnnounce() {
    if (!_protocolReady) return false;
    // app_data = msgpack [bin(name), nil, []] (handheld encodeAnnounceName)
    String name = _cfg.nodeName.substring(0, 31);
    uint8_t appData[40]; size_t ai = 0;
    appData[ai++] = 0x93; appData[ai++] = 0xC4; appData[ai++] = (uint8_t)name.length();
    memcpy(appData+ai, name.c_str(), name.length()); ai += name.length();
    appData[ai++] = 0xC0; appData[ai++] = 0x90;
    uint8_t seed[5]; esp_fill_random(seed, sizeof seed);
    _announceOrder++;
    Preferences prefs; prefs.begin("intermesh", false);
    prefs.putULong64("annOrder", _announceOrder); prefs.end();
    static uint8_t annData[600]; size_t annLen = 0; uint8_t annDest[16];
    auto st = rs_handheld_rns_announce(_ctx, seed, _announceOrder, nullptr,
                                       appData, ai, annData, sizeof annData, &annLen, annDest);
    if (st != RS_HANDHELD_OK) { Serial.printf("[RATSPEAK] announce build failed %d\n", (int)st); return false; }
    uint8_t raw[500]; size_t rawLen = 0;
    st = rs_handheld_rns_packet_build_flagged(0, 1, 0, 0, 0, nullptr, annDest,
                                              annData, annLen, raw, sizeof raw, &rawLen);
    if (st != RS_HANDHELD_OK || !rawLen) return false;
    sendRawAllLive(raw, rawLen);
    _lastAnnounceMs = millis();
    Serial.printf("[RATSPEAK] signed announce TX %u bytes\n", (unsigned)rawLen);
    _uiDirty = true;
    return true;
}

bool ReticulumTransport::sendMessage(const String& peerHash, const String& text) {
    return sendMessageInternal(peerHash, text, true);
}
bool ReticulumTransport::sendMessageInternal(const String& peerHash, const String& text, bool addBubble) {
    if (text.isEmpty()) return false;
    ChatMessage m;
    m.peerHash = peerHash; m.senderLabel = _cfg.nodeName; m.body = text;
    m.outgoing = true; m.delivered = false; m.timestampMs = millis();
    m.epochSec = validEpochSec();

    uint8_t dest[16];
    if (_protocolReady && unhex(peerHash, dest, 16)) {
        uint8_t pub[64]; bool havePub = false;
        auto it = _peerKeys.find(peerHash);
        if (it != _peerKeys.end()) { memcpy(pub, it->second.data(), 64); havePub = true; }
        if (!havePub) {
            int32_t found = 0;
            if (rs_handheld_rns_known_dest_recall(_ctx, dest, pub, &found) == RS_HANDHELD_OK && found) havePub = true;
        }
        rs_handheld_route_t route = {};
        rs_handheld_rns_route(_ctx, dest, millis(), &route);
        if (!havePub) {
            int32_t hp=0, hn=0; uint8_t hops=0, next[16];
            if (rs_handheld_rns_path_info(_ctx, dest, millis(), &hp, &hops, next, &hn, pub) == RS_HANDHELD_OK && hp)
                havePub = true;
        }
        if (!havePub) {
            uint8_t tag[16]; esp_fill_random(tag, sizeof tag);
            rs_handheld_rns_request_path(_ctx, dest, tag, 1, millis());
            drainOutbound();
            Serial.println("[RATSPEAK] no key for peer, path requested");
            // Queue: sent automatically when their announce/key arrives.
            if (addBubble && _pendingPeerMsgs.size() < 5) {
                _pendingPeerMsgs.push_back({peerHash, text});
                rrcAddMemo("No key for that peer yet - path requested. "
                           "Message queued, sends automatically when they announce.");
            }
        } else {
            uint8_t eph[32], iv[16];
            esp_fill_random(eph, sizeof eph); esp_fill_random(iv, sizeof iv);
            static uint8_t cipher[600]; size_t cipherLen = 0;
            uint8_t outDest[16], msgId[32];
            double ts = (double)time(nullptr);
            if (ts < 1700000000) ts = millis() / 1000.0;
            auto st = rs_handheld_rns_lxmf_build(_ctx, pub, ts, (uint64_t)time(nullptr), millis(),
                        nullptr, 0, (const uint8_t*)text.c_str(), text.length(),
                        eph, iv, cipher, sizeof cipher, &cipherLen, outDest, msgId);
            secureWipe(eph, sizeof eph); secureWipe(iv, sizeof iv);
            if (st == RS_HANDHELD_OK) {
                uint8_t raw[640]; size_t rawLen = 0;
                if (rs_handheld_rns_packet_build(route.header_type, 0, 0, 0,
                        route.header_type == 1 ? route.next_hop : nullptr,
                        dest, cipher, cipherLen, raw, sizeof raw, &rawLen) == RS_HANDHELD_OK && rawLen) {
                    if (route.kind == RS_HANDHELD_ROUTE_DIRECT) m.delivered = sendRawOnIface(route.interface_id, raw, rawLen);
                    else { sendRawAllLive(raw, rawLen); m.delivered = _ifaceLive[1] || _ifaceLive[2] || _ifaceLive[3]; }
                    Serial.printf("[RATSPEAK] LXMF opportunistic TX %u bytes delivered=%d\n", (unsigned)rawLen, m.delivered);
                }
            } else {
                Serial.printf("[RATSPEAK] lxmf_build failed %d (too long for single frame?)\n", (int)st);
            }
        }
    }
    if (addBubble) {
        _messages.push_back(m);
        if (_messages.size() > 60) _messages.erase(_messages.begin());
        fsAppendChatLog(m.senderLabel, m.peerHash, m.body, true);
    }
    _uiDirty = true; _chatDirty = true;
    return m.delivered;
}

bool ReticulumTransport::sendPublicMessage(const String& room, const String& text) {
    ChatMessage m; m.peerHash = "public"; m.senderLabel = _cfg.nodeName;
    m.body = text; m.outgoing = true; m.timestampMs = millis();
    if (_rrcState != 5 && room.length()) _rrcRoom = room; // keep joined room (may be lobby/general)
    if (!_rrcWanted) rrcJoinPublic(); else _rrcWanted = true;
    bool ok = false;
    _rrcLastOutgoingMs = millis();
    if (_rrcState == 5) { ok = rrcSendKind(20, _rrcRoom.c_str(), (const uint8_t*)text.c_str(), text.length(), 1);
        if (ok) { _rrcPendingConfirmMs = millis(); _rrcConfirmWarned = false; } }
    else {
        // Handshake-first: NO room traffic before JOIN succeeds. Queue (max 5).
        if (_rrcQueue.size() < 5) { _rrcQueue.push_back(text); ok = true; }
        Serial.printf("[RRC] message queued until JOIN (state=%u queue=%u)\n", _rrcState, (unsigned)_rrcQueue.size());
    }
    m.delivered = ok;
    m.epochSec = validEpochSec();
    _messages.push_back(m); if (_messages.size() > 60) _messages.erase(_messages.begin());
    _chatDirty = true; _uiDirty = true;
    return ok;
}

void ReticulumTransport::rrcAddMemo(const String& text) {
    if (!_messages.empty() && _messages.back().body == text &&
        millis() - _messages.back().timestampMs < 5000) return; // dedupe
    // Coalesce handshake narration: step memos replace the previous
    // step memo instead of stacking and burying real room messages
    // (Dec 28: IYKYK scrolled away under memos). Real messages and
    // final success/failure memos are never replaced.
    auto isStep = [](const String& b) {
        return b.startsWith("Handshaking") || b.startsWith("Sending handshake") ||
               b.startsWith("Channel selected") || b.startsWith("Preset:");
    };
    if (isStep(text) && !_messages.empty() &&
        _messages.back().senderLabel == "INTERmesh" && isStep(_messages.back().body)) {
        _messages.back().body = text;
        _messages.back().timestampMs = millis();
        _messages.back().epochSec = validEpochSec();
        _chatDirty = true; _uiDirty = true; return;
    }
    ChatMessage m; m.peerHash = "public"; m.senderLabel = "INTERmesh";
    m.body = text; m.outgoing = false; m.delivered = true; m.timestampMs = millis();
    m.epochSec = validEpochSec(); // 0 until NTP/GPS: UI hides timestamp
    _messages.push_back(m); if (_messages.size() > 60) _messages.erase(_messages.begin());
    _chatDirty = true; _uiDirty = true;
}

void ReticulumTransport::rrcStepMemo(uint8_t bit, const String& text) {
    if (_rrcMemoMask & (1u << bit)) return;
    _rrcMemoMask |= (1u << bit);
    rrcAddMemo(text);
}

void ReticulumTransport::joinPreset(size_t idx) {
    if (idx >= RRC_PRESET_COUNT) return;
    const RrcPreset& p = RRC_PRESETS[idx];
    _rrcPreferMatch = p.hubMatch; _rrcPreferRoom = p.room;
    rrcAddMemo(String("Preset: ") + p.label + " - looking for that hub, room #" + p.room + " first.");
    if (p.tcpHost[0]) joinChannel(p.tcpHost, p.tcpPort); // best path to hub
    else {
        // Keep current TCP node; if a matching hub is already heard, go now.
        _rrcWanted = true; _cfg.publicJoined = true; configSave(_cfg);
        int best = -1;
        for (int i = 0; i < (int)_rrcHubs.size(); i++)
            if (lowerStr(_rrcHubs[i].name).indexOf(lowerStr(_rrcPreferMatch)) >= 0) { best = i; break; }
        if (best >= 0 && best != _rrcHubIdx) rrcSwitchToHub(best, "", 0);
        else if (_rrcState == 0) { rrcSelectNextHub(); _rrcRetryMs = millis(); }
        else if (_rrcState == 5) rrcNextHub();
    }
    _uiDirty = true;
}
void ReticulumTransport::rrcJoinPublic() {
    if (!_rrcWanted) _rrcMemoMask = 0;
    _rrcWanted = true; _rrcRetryMs = 0; _rrcPathTries = 0;
    if (!_cfg.publicJoined) { _cfg.publicJoined = true; configSave(_cfg); }
    if (_rrcState == 0) _rrcStatus = _rrcHubKnown
        ? "Handshaking with " + _rrcHubName + "... (1/5 finding path)"
        : "Handshaking... listening for a hub (1/5)";
    _uiDirty = true;
}

void ReticulumTransport::rrcDisconnectPublic() {
    if (!_rrcWanted && _rrcState == 0) return; // already disconnected
    _rrcWanted = false; _cfg.publicJoined = false; configSave(_cfg); _rrcMemoMask = 0;
    _rrcQueue.clear();
    if (_rrcState >= 2 && (_ifaceLive[1] || _ifaceLive[3])) rrcSendPlain(0xFC, _linkId, 16);
    if (_rrcState >= 1 && _ctx) rs_handheld_rns_link_unregister(_ctx, _linkId);
    secureWipe(_linkKey, 64); secureWipe(_linkEph, 32); secureWipe(_linkSeed, 32);
    _rrcState = 0; _rrcRoster = 0; _rrcHeardSenders.clear(); _rrcMemoShown = false; _rrcPathTries = 0;
    _rrcJoinedAtMs = 0; _rrcLastIncomingMs = 0; _rrcNoActivityMemoShown = false;
    _rrcStatus = "Disconnected from #public";
    rrcAddMemo("Disconnected from #public.");
    Serial.println("[RRC] disconnected by user");
    _uiDirty = true;
}


bool ReticulumTransport::rrcSwitchToHub(int idx, const String& memo, uint32_t parkCurrentMs) {
    if (idx < 0 || idx >= (int)_rrcHubs.size() || idx == _rrcHubIdx) return false;
    int prevIdx = _rrcHubIdx;
    if (_rrcState >= 2 && (_ifaceLive[1] || _ifaceLive[3])) rrcSendPlain(0xFC, _linkId, 16);
    if (_rrcState >= 1 && _ctx) rs_handheld_rns_link_unregister(_ctx, _linkId);
    secureWipe(_linkKey, 64); secureWipe(_linkEph, 32); secureWipe(_linkSeed, 32);
    _rrcState = 0; _rrcRoster = 0; _rrcHeardSenders.clear(); _rrcMemoShown = false; _rrcPathTries = 0;
    _rrcMemoMask = 0; _rrcJoinedAtMs = 0; _rrcLastIncomingMs = 0;
    _rrcNoActivityMemoShown = false;
    if (prevIdx >= 0 && prevIdx < (int)_rrcHubs.size() && parkCurrentMs)
        _rrcHubs[prevIdx].failedUntilMs = millis() + parkCurrentMs;
    _rrcWanted = true;
    _rrcHubIdx = idx; // exact target; score selection must not override it
    memcpy(_rrcHubDest, _rrcHubs[idx].dest, 16);
    memcpy(_rrcHubPub, _rrcHubs[idx].pub, 64);
    rs_handheld_rrc_hub_identity(_rrcHubDest, _rrcHubPub, _rrcHubIdentity);
    _rrcHubName = _rrcHubs[idx].name; _rrcHubIface = _rrcHubs[idx].iface;
    _rrcHubKnown = true; _rrcPathTries = 0; _rrcRoomTry = 0; _rrcRoom = roomOrderFor(_rrcHubName, _rrcPreferMatch, _rrcPreferRoom)[0];
    _rrcRetryMs = millis(); // handshake starts on the next loop pass
    _rrcStatus = "Handshaking with " + _rrcHubName + "...";
    if (memo.length()) rrcAddMemo(memo);
    Serial.printf("[RRC] switch hub -> %s\n", _rrcHubName.c_str());
    _uiDirty = true;
    return true;
}

void ReticulumTransport::rrcNextHub() {
    // User tapped Next: leave this hub and handshake the best other
    // discovered hub immediately, instead of waiting for a timeout cycle.
    if (_rrcHubs.size() < 2) {
        rrcAddMemo("No other hub heard yet - staying on " +
                   (_rrcHubName.length() ? _rrcHubName : String("this hub")) +
                   ".");
        return;
    }
    String prev = _rrcHubName.length() ? _rrcHubName : String("current hub");
    int prevIdx = _rrcHubIdx;
    uint32_t now = millis();
    int best = -1, bestScore = -1001;
    for (int i = 0; i < (int)_rrcHubs.size(); i++) {
        if (i == prevIdx) continue;
        if ((int32_t)(now - _rrcHubs[i].failedUntilMs) < 0) continue;
        int s = rrcHubScore(i, now);
        if (s > bestScore) { bestScore = s; best = i; }
    }
    if (best < 0) { // all others cooling down: clear and take any other
        for (int i = 0; i < (int)_rrcHubs.size(); i++)
            if (i != prevIdx) _rrcHubs[i].failedUntilMs = 0;
        best = (prevIdx + 1) % (int)_rrcHubs.size();
    }
    rrcSwitchToHub(best,
        "Switching from " + prev + " to next hub: " + _rrcHubs[best].name +
        ". Handshaking with " + _rrcHubs[best].name + "...", 60000);
}

void ReticulumTransport::setAutoSwitchActive(bool on) {
    _cfg.autoSwitchActive = on;
    configSave(_cfg);
    rrcAddMemo(on ? "Auto-switch to most active hub: ON. If #public is quiet "
                    "for 60s, INTERmesh will try a more active hub."
                  : "Auto-switch to most active hub: OFF. Staying on this hub.");
    _uiDirty = true;
}

void ReticulumTransport::rrcAutoSwitchCheck(uint32_t now) {
    // Most-active auto-switch. Honest limit: activity on hubs we are NOT
    // joined to cannot be heard directly - candidates are scored from
    // remembered roster/messages from earlier visits, announce recency,
    // and exploration of never-visited hubs. Anti-thrash: 75s minimum
    // stay, 60s of room quiet, no switch right after the user sent a
    // message, at most one auto-switch per 3 minutes, quiet hubs are
    // parked for 10 minutes.
    if (!_cfg.autoSwitchActive || _rrcState != 5 || _rrcHubs.size() < 2) return;
    if (!_rrcJoinedAtMs || now - _rrcJoinedAtMs < 75000) return; // min stay
    uint32_t quietSince = _rrcLastIncomingMs ? _rrcLastIncomingMs : _rrcJoinedAtMs;
    if (now - quietSince < 60000) return;                        // room quiet 60s
    if (_rrcLastOutgoingMs && now - _rrcLastOutgoingMs < 300000) return;
    if (_rrcLastAutoSwitchMs && now - _rrcLastAutoSwitchMs < 180000) return;
    if (!_rrcQueue.empty()) return;
    int curScore = rrcHubScore(_rrcHubIdx, now);
    int best = -1, bestScore = -1001;
    for (int i = 0; i < (int)_rrcHubs.size(); i++) {
        if (i == _rrcHubIdx) continue;
        if ((int32_t)(now - _rrcHubs[i].failedUntilMs) < 0) continue;
        if ((int32_t)(now - _rrcHubs[i].quietUntilMs) < 0) continue;
        int s = rrcHubScore(i, now);
        if (s > bestScore) { bestScore = s; best = i; }
    }
    if (best < 0) return;
    bool explore = !_rrcHubs[best].visited;
    if (!explore && bestScore <= curScore + 10) return; // need a clear winner
    // Park current hub as quiet so we don't bounce straight back.
    if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size())
        _rrcHubs[_rrcHubIdx].quietUntilMs = now + 600000;
    _rrcLastAutoSwitchMs = now;
    String why = explore ? " (not visited yet - checking its activity)"
        : (_rrcHubs[best].roster > 0
            ? " (" + String(_rrcHubs[best].roster) + " in room last visit)"
            : " (more recent activity)");
    rrcSwitchToHub(best,
        "Room quiet here - auto-switching to more active hub: " +
        _rrcHubs[best].name + why + ". Handshaking with " +
        _rrcHubs[best].name + "...", 0);
}

void ReticulumTransport::rrcClose(const char* why) {
    if (_rrcState >= 2) { rrcSendPlain(0xFC, _linkId, 16); }
    if (_rrcState >= 1) rs_handheld_rns_link_unregister(_ctx, _linkId);
    secureWipe(_linkKey, 64); secureWipe(_linkEph, 32); secureWipe(_linkSeed, 32);
    _rrcState = 0; _rrcRoster = 0; _rrcHeardSenders.clear(); _rrcMemoShown = false; _rrcJoinedAtMs = 0;
    _rrcLastIncomingMs = 0; _rrcNoActivityMemoShown = false; _rrcStatus = why; _rrcRetryMs = millis() + 6000;
    if (_rrcWanted) rrcAddMemo(String("Handshake failed: ") + why + ". Retrying in 6s...");
    _rrcMemoMask = 0; // next attempt narrates its steps again
    Serial.printf("[RRC] closed: %s\n", why); _uiDirty = true;
}

bool ReticulumTransport::rrcSendPlain(uint8_t context, const uint8_t* pt, size_t len) {
    uint8_t iv[16]; esp_fill_random(iv, 16);
    static uint8_t enc[700]; size_t encLen = 0;
    if (rs_handheld_rns_link_encrypt(_linkKey, pt, len, iv, enc, sizeof enc, &encLen) != RS_HANDHELD_OK) return false;
    uint8_t raw[760]; size_t rawLen = 0;
    if (rs_handheld_rns_packet_build(0, 0, 3, context, nullptr, _linkId, enc, encLen, raw, sizeof raw, &rawLen) != RS_HANDHELD_OK) return false;
    return sendRawOnIface(_linkIface, raw, rawLen);
}

String ReticulumTransport::rrcNick() const {
    String nick = _cfg.nodeName;
    nick.trim();
    // Hub nick limits: <=32 bytes, no control chars. Spaces are legal
    // per RRC normalize, but collapse runs so display matches wire.
    String out;
    for (size_t i = 0; i < nick.length() && out.length() < 32; i++) {
        char c = nick[i];
        if ((uint8_t)c < 0x20 || c == 0x7F) continue;
        if (c == ' ' && (out.length() == 0 || out.endsWith(" "))) continue;
        out += c;
    }
    out.trim();
    if (!out.length()) out = "INTERmesh-User";
    return out.substring(0, 32);
}

bool ReticulumTransport::rrcSendKind(uint64_t kind, const char* room, const uint8_t* body, size_t len, uint8_t bodyKind) {
    rs_handheld_rrc_meta_t meta = {};
    meta.kind = kind;
    uint64_t ts = (uint64_t)time(nullptr) * 1000ULL;
    if (ts <= 1700000000000ULL && _rrcHubEpochMs > 1700000000000ULL)
        ts = _rrcHubEpochMs + (millis() - _rrcHubEpochAtMs); // hub clock fallback
    // Never send a 1970-era timestamp: some hubs drop stale-dated MSG.
    meta.timestamp_ms = ts > 1700000000000ULL ? ts : 1700000000000ULL + millis();
    memcpy(meta.source, _identityHash, 16);
    esp_fill_random(meta.id, 8);
    static uint8_t buf[500]; size_t outLen = 0;
    String nick = rrcNick();
    if (rs_handheld_rrc_encode(&meta, (const uint8_t*)(room ? room : ""), room ? strlen(room) : 0,
            (const uint8_t*)nick.c_str(), nick.length(), body, len, bodyKind,
            buf, sizeof buf, &outLen) != RS_HANDHELD_OK) return false;
    if (kind == 20) Serial.printf("[RRC] MSG tx room=%s nick=%s len=%u ts=%llu\n",
        room ? room : "", nick.c_str(), (unsigned)len,
        (unsigned long long)meta.timestamp_ms);
    return rrcSendPlain(0x00, buf, outLen);
}

// Room try-order for a hub: user preset / known preset room first,
// then documented active rooms, then generic variants.
static std::vector<String> roomOrderFor(const String& hubName, const String& preferMatch, const String& preferRoom) {
    std::vector<String> out;
    auto add = [&](const String& r) { if (r.length()) { for (auto& x : out) if (x == r) return; out.push_back(r); } };
    String n = lowerStr(hubName);
    if (preferRoom.length() && (!preferMatch.length() || n.indexOf(lowerStr(preferMatch)) >= 0)) add(preferRoom);
    if (const RrcPreset* p = presetForHub(hubName)) add(p->room);
    // RMAP documented rooms by live count, then common active names.
    for (const char* r : {"general","lobby","public","reticulum","home","freechat","main","chat","help","radio","test","announcements"}) add(r);
    return out;
}
bool ReticulumTransport::rrcTryNextRoom(const char* why) {
    auto variants = roomOrderFor(_rrcHubName, _rrcPreferMatch, _rrcPreferRoom);
    if (_rrcRoomTry + 1 >= (uint8_t)variants.size()) return false;
    String prev = _rrcRoom;
    _rrcRoom = variants[++_rrcRoomTry];
    _rrcJoinMs = millis();
    _rrcStatus = "Handshaking with " + _rrcHubName + "... (5/5 JOIN #" + _rrcRoom + ")";
    rrcAddMemo(String(why) + " for #" + prev + " on " + _rrcHubName +
               " - trying room #" + _rrcRoom + " on the same link...");
    rrcSendKind(10, _rrcRoom.c_str(), nullptr, 0, 0); // JOIN variant
    Serial.printf("[RRC] JOIN variant #%s (%s)\n", _rrcRoom.c_str(), why);
    return true;
}

void ReticulumTransport::rrcHandlePlain(const uint8_t* data, size_t len, const uint8_t packetHash[32]) {
    rs_handheld_rrc_view_t v;
    if (rs_handheld_rrc_decode(data, len, &v) != RS_HANDHELD_OK) return;
    bool hub = !memcmp(v.meta.source, _rrcHubIdentity, 16);
    // delivery proof back to hub (link packet proof)
    uint8_t proof[RS_HANDHELD_PROOF_MAX]; size_t proofLen = 0;
    if (rs_handheld_rns_link_packet_proof(_linkSeed, packetHash, proof, sizeof proof, &proofLen) == RS_HANDHELD_OK) {
        uint8_t raw[220]; size_t rawLen = 0;
        if (rs_handheld_rns_packet_build(0, 3, 3, 0xFD, nullptr, _linkId, proof, proofLen, raw, sizeof raw, &rawLen) == RS_HANDHELD_OK)
            sendRawOnIface(_linkIface, raw, rawLen);
    }
    if (v.meta.kind == 2 && hub) { // WELCOME
        if (v.meta.timestamp_ms > 1700000000000ULL) {
            _rrcHubEpochMs = v.meta.timestamp_ms; _rrcHubEpochAtMs = millis();
        }
        rs_handheld_rrc_welcome_t wel;
        if (rs_handheld_rrc_welcome(data, len, &wel) == RS_HANDHELD_OK) {
            // WELCOME carries hub name/version/caps/limits only - no room list
            // in RRC v1, so room discovery is JOIN-variant probing below.
            Serial.printf("[RRC] WELCOME hub=%.*s ver=%.*s caps=%u limits nick=%u room=%u body=%u rooms=%u rate=%u\n",
                (int)wel.name.length, data + wel.name.offset,
                (int)wel.version.length, data + wel.version.offset,
                wel.capabilities, wel.limits[0], wel.limits[1], wel.limits[2], wel.limits[3], wel.limits[4]);
            if (wel.limits_present && wel.limits[2] >= 32)
                _rrcBodyLimit = wel.limits[2] > 400 ? 400 : (int)wel.limits[2];
        }
        _rrcState = 4; _rrcJoinMs = millis(); _rrcStatus = "Handshaking with " + _rrcHubName + "... (5/5 JOIN #" + _rrcRoom + ")";
        rrcStepMemo(4, "Handshaking with " + _rrcHubName + "... WELCOME ok, sending JOIN for #" + _rrcRoom + "...");
        rrcSendKind(10, _rrcRoom.c_str(), nullptr, 0, 0); // JOIN
        Serial.println("[RRC] WELCOME, JOIN sent");
    } else if (v.meta.kind == 30 && hub) { // PING -> PONG
        rrcSendKind(31, nullptr, data + v.body.offset, v.body.length, v.body.length ? 2 : 0);
    } else if (v.meta.kind == 11 || v.meta.kind == 13) { // JOINED/PARTED roster
        size_t count = 0;
        if (rs_handheld_rrc_member(data, len, 0, nullptr, &count) == RS_HANDHELD_OK) {
            _rrcRoster = (int)count;
            if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size())
                _rrcHubs[_rrcHubIdx].roster = (int)count;
        }
        if (v.meta.kind == 11) {
            bool wasJoined = (_rrcState == 5);
            _rrcState = 5;
            _rrcStatus = "Joined #" + _rrcRoom + " @ " + _rrcHubName + " - messaging enabled";
            if (!wasJoined) {
                _rrcJoinedAtMs = millis(); _rrcLastIncomingMs = 0;
                _rrcNoActivityMemoShown = false;
                if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size())
                    _rrcHubs[_rrcHubIdx].visited = true;
            }
            if (!wasJoined && !_rrcMemoShown) {
                _rrcMemoShown = true;
                rrcAddMemo("Handshake successful - connected to #" + _rrcRoom +
                           " @ " + _rrcHubName +
                           (" (" + String(rrcRoster()) + " in room)") +
                           ". No activity yet - messages will appear here.");
            }
            for (auto& q : _rrcQueue) if (rrcSendKind(20, _rrcRoom.c_str(), (const uint8_t*)q.c_str(), q.length(), 1)) { _rrcPendingConfirmMs = millis(); _rrcConfirmWarned = false; }
            _rrcQueue.clear();
        }
        Serial.printf("[RRC] roster kind=%llu count=%u\n", (unsigned long long)v.meta.kind, (unsigned)count);
    } else if ((v.meta.kind == 20 || v.meta.kind == 22 || v.meta.kind == 21) && v.text.length) {
        _rrcLastMsgMs = millis();
        if (!memcmp(v.meta.source, _identityHash, 16)) {
            // Own echo back from hub = proof it broadcast our MSG to room.
            if (_rrcPendingConfirmMs) {
                _rrcPendingConfirmMs = 0;
                rrcAddMemo("Hub echoed your message - it was broadcast to #" + _rrcRoom +
                           " as " + rrcNick() + ". Replies will appear here.");
                Serial.println("[RRC] own echo received - broadcast confirmed");
            }
            _uiDirty = true; return;
        }
        _rrcLastIncomingMs = millis(); _rrcNoActivityMemoShown = false;
        { String sid = hexOf(v.meta.source, 16); bool seen=false;
          for (auto& x : _rrcHeardSenders) if (x == sid) seen = true;
          if (!seen && _rrcHeardSenders.size() < 64) _rrcHeardSenders.push_back(sid); }
        if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size()) {
            _rrcHubs[_rrcHubIdx].msgCount++;
            _rrcHubs[_rrcHubIdx].lastActivityMs = millis();
        }
        ChatMessage m; m.peerHash = "public";
        // RRC source is the sender identity hash: derive their LXMF dest
        // so tap-to-contact / direct peer messaging works from the room.
        m.senderIdentityHash = hexOf(v.meta.source, 16);
        m.senderDestHash = lxmfDestFromIdentity(v.meta.source);
        m.senderLabel = v.nickname.length ? String((const char*)data + v.nickname.offset, v.nickname.length) : String("Public");
        m.body = String((const char*)data + v.text.offset, v.text.length);
        m.outgoing = false; m.delivered = true; m.timestampMs = millis();
        m.epochSec = validEpochSec();
        _messages.push_back(m); if (_messages.size() > 60) _messages.erase(_messages.begin());
        fsAppendChatLog(m.senderLabel, m.peerHash, m.body, false);
        _incomingAlert = true; _chatDirty = true;
        if (_unreadChat < 99) _unreadChat++;
        if (_unreadPublic < 99) _unreadPublic++;
    } else if (v.meta.kind == 40 && v.text.length) {
        String notice = String((const char*)data + v.text.offset, v.text.length);
        String low = notice; low.toLowerCase();
        if (_rrcState == 4 && (low.indexOf("no such room") >= 0 || low.indexOf("unknown room") >= 0 ||
                               low.indexOf("room does not exist") >= 0 || low.indexOf("not registered") >= 0)) {
            // Registry hubs (rrcd allow_unregistered_rooms=off, Ratspeak
            // channel hubs): rooms must pre-exist; "public" may not. Probe
            // common room names on the SAME link - no re-handshake needed.
            if (rrcTryNextRoom("no such room")) { _uiDirty = true; return; }
            String failed = _rrcHubName;
            if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size())
                _rrcHubs[_rrcHubIdx].failedUntilMs = millis() + 300000;
            rrcClose("No joinable room");
            bool haveNext = rrcSelectNextHub();
            rrcAddMemo(failed + " has no public/lobby/general room we can join - " +
                       (haveNext ? "handshaking with next hub: " + _rrcHubName + "..."
                                 : "waiting for another hub announce..."));
            _rrcRetryMs = millis(); _uiDirty = true; return;
        }
        if (_rrcState == 4 && hub) {
            // Other JOIN refusal (invite-only, join key, moderated, banned):
            // retrying same room won't help - park hub, move on with reason.
            String failed = _rrcHubName;
            if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size())
                _rrcHubs[_rrcHubIdx].failedUntilMs = millis() + 300000;
            rrcClose("JOIN refused");
            bool haveNext = rrcSelectNextHub();
            rrcAddMemo(failed + " refused JOIN: " + notice + " - " +
                       (haveNext ? "handshaking with next hub: " + _rrcHubName + "..."
                                 : "waiting for another hub announce..."));
            _rrcRetryMs = millis(); _uiDirty = true; return;
        }
        // Raw hub room-info ("room public: unregistered; mode=(none);
        // topic=(none)") means nothing to the user: say it plainly instead.
        if (notice.startsWith("room ") &&
            (notice.indexOf("unregistered") >= 0 || notice.indexOf("mode=") >= 0 ||
             notice.indexOf("topic=") >= 0)) {
            bool noTopic = notice.indexOf("topic=(none)") >= 0;
            notice = "You are in #" + _rrcRoom + " on " + _rrcHubName + "." +
                     (noTopic ? " This room has no topic set." : "");
            rrcAddMemo(notice); // deduped; no sound / red dot
            _uiDirty = true;
            return;
        }
        ChatMessage m; m.peerHash = "public"; m.senderLabel = _rrcHubName;
        m.body = notice;
        m.outgoing = false; m.delivered = true; m.timestampMs = millis();
        m.epochSec = validEpochSec();
        _messages.push_back(m); if (_messages.size() > 60) _messages.erase(_messages.begin());
        _chatDirty = true; // hub notice: visible, but no sound / red dot
    }
    _uiDirty = true;
}

int ReticulumTransport::rrcHubScore(int idx, uint32_t now) const {
    if (idx < 0 || idx >= (int)_rrcHubs.size()) return -1000;
    const RrcHub& h = _rrcHubs[idx];
    int score = 0;
    if (h.roster > 0) score += h.roster * 2 > 40 ? 40 : h.roster * 2;
    if (h.lastActivityMs) {
        uint32_t ageMin = (now - h.lastActivityMs) / 60000;
        if (ageMin < 6) score += 30 - (int)ageMin * 5; // talked recently
    }
    score += h.msgCount > 20 ? 20 : (int)h.msgCount;
    if (h.lastAnnounceMs && now - h.lastAnnounceMs < 120000) score += 5;
    score += h.announceCount > 5 ? 5 : (int)h.announceCount;
    if (!h.visited) score += 15; // exploration: unknown hub may be the active one
    // Known-good presets first (Dec 28 research); refused/unknown last.
    if (const RrcPreset* p = presetForHub(h.name)) score += p->score;
    String hn = lowerStr(h.name);
    if (_rrcPreferMatch.length() && hn.indexOf(lowerStr(_rrcPreferMatch)) >= 0) score += 300;
    if (hn.indexOf("enclave") >= 0 || hn.indexOf("sixnet") >= 0 || hn.indexOf("6net") >= 0) score -= 80; // refused Dec 28, no public info
    if (hn == "ratspeak hub" || hn.indexOf("ratspeak hub") >= 0) score -= 60; // no such room / probe no-answer
    if ((int32_t)(now - h.quietUntilMs) < 0) score -= 100; // known quiet
    return score;
}

bool ReticulumTransport::rrcSelectNextHub() {
    if (_rrcHubs.empty()) { _rrcHubKnown = false; return false; }
    uint32_t now = millis();
    int best = -1, bestScore = -1001;
    for (int n = 0; n < (int)_rrcHubs.size(); n++) {
        int i = (_rrcHubIdx + 1 + n) % (int)_rrcHubs.size(); // rotation breaks ties
        if ((int32_t)(now - _rrcHubs[i].failedUntilMs) < 0) continue; // cooldown
        int s = rrcHubScore(i, now);
        if (s > bestScore) { bestScore = s; best = i; }
    }
    if (best < 0) { _rrcHubKnown = false; return false; } // all in cooldown
    _rrcHubIdx = best;
    memcpy(_rrcHubDest, _rrcHubs[best].dest, 16);
    memcpy(_rrcHubPub, _rrcHubs[best].pub, 64);
    rs_handheld_rrc_hub_identity(_rrcHubDest, _rrcHubPub, _rrcHubIdentity);
    _rrcHubName = _rrcHubs[best].name; _rrcHubIface = _rrcHubs[best].iface;
    _rrcHubKnown = true; _rrcPathTries = 0; _rrcRoomTry = 0; _rrcRoom = roomOrderFor(_rrcHubName, _rrcPreferMatch, _rrcPreferRoom)[0];
    return true;
}

void ReticulumTransport::rrcLoop() {
    if (!_protocolReady || !_rrcWanted) return;
    uint32_t now = millis();
    if (_rrcState == 1 && now - _linkReqMs > 20000) { // ~6s/hop establishment, multi-hop hubs
        String failed = _rrcHubName;
        if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size())
            _rrcHubs[_rrcHubIdx].failedUntilMs = now + 60000;
        rrcClose("Link timed out");
        bool haveNext = rrcSelectNextHub();
        rrcAddMemo("Link timed out (" + failed + ") - " +
                   (haveNext ? "handshaking with next hub: " + _rrcHubName + "..."
                             : "waiting for another hub announce..."));
        _rrcRetryMs = now; // immediate next attempt, no 6s stall
        return;
    }
    if (_rrcState == 1 && now - _linkReqMs > 5000 && _rrcStatus.indexOf("waiting") < 0) {
        _rrcStatus = "Handshaking with " + _rrcHubName + "... (2/5 waiting for reply)"; _uiDirty = true;
    }
    if (_rrcState >= 3 && now - _rrcKeepMs > 180000 && _rrcKeepMs) { rrcClose("Hub quiet, reconnecting"); return; }
    if (_rrcState == 4 && now - _rrcJoinMs > 12000) {
        if (!rrcTryNextRoom("JOIN timed out")) {
            String failed = _rrcHubName;
            if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size())
                _rrcHubs[_rrcHubIdx].failedUntilMs = now + 300000;
            rrcClose("JOIN timed out");
            bool haveNext = rrcSelectNextHub();
            rrcAddMemo("JOIN timed out on " + failed + " for every room name - " +
                       (haveNext ? "handshaking with next hub: " + _rrcHubName + "..."
                                 : "waiting for another hub announce..."));
            _rrcRetryMs = now;
        }
        _uiDirty = true;
    }
    if (_rrcState == 3 && now - _linkReqMs > 15000) {
        if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size())
            _rrcHubs[_rrcHubIdx].failedUntilMs = now + 60000;
        rrcClose("No WELCOME");
        bool haveNext = rrcSelectNextHub();
        rrcAddMemo(haveNext ? "No WELCOME - handshaking with next hub: " + _rrcHubName + "..."
                            : "No WELCOME - waiting for another hub...");
        _rrcRetryMs = now; return;
    }
    if (_rrcState == 5 && !_rrcLastIncomingMs && !_rrcNoActivityMemoShown &&
        _rrcJoinedAtMs && now - _rrcJoinedAtMs > 45000) {
        _rrcNoActivityMemoShown = true;
        rrcAddMemo("No activity yet in #" + _rrcRoom + " @ " + _rrcHubName +
                   (_cfg.autoSwitchActive
                       ? " - auto-switch will try a more active hub shortly."
                       : " - this room may be quiet. Tap Next to try another hub."));
    }
    if (_rrcState == 5 && _rrcPendingConfirmMs && !_rrcConfirmWarned &&
        now - _rrcPendingConfirmMs > 15000) {
        _rrcConfirmWarned = true; _rrcPendingConfirmMs = 0;
        rrcAddMemo("No echo/proof from " + _rrcHubName + " for your last message - "
                   "it may not have broadcast. It was sent as " + rrcNick() +
                   " to #" + _rrcRoom + ". Tap Next to try another hub, or send again.");
        Serial.println("[RRC] WARN no echo/proof 15s after MSG");
    }
    rrcAutoSwitchCheck(now);
    if (_rrcState != 0 || now < _rrcRetryMs) return;
    if (!_ifaceLive[1] && !_ifaceLive[3]) {
        // WiFi/TCP down (e.g. hotspot drop): handshake resumes automatically
        // as soon as the link returns - no user action needed.
        if (_rrcStatus.indexOf("Waiting") < 0) { _rrcStatus = "Waiting for Wi-Fi/TCP - handshake will resume"; _uiDirty = true; }
        rrcStepMemo(0, "Sending handshake... waiting for Wi-Fi/TCP first.");
        return;
    }
    if (!_rrcHubKnown) {
        if (_rrcStatus.indexOf("listening") < 0) { _rrcStatus = "Handshaking... listening for a hub (1/5)"; _uiDirty = true; }
        rrcStepMemo(1, "Handshaking... listening for a hub announce.");
        return;
    }
    rs_handheld_route_t route = {};
    rs_handheld_rns_route(_ctx, _rrcHubDest, now, &route);
    if (route.kind != RS_HANDHELD_ROUTE_DIRECT || !_ifaceLive[route.interface_id]) {
        if (_rrcPathTries < 2) {
            // Parallelize: request paths to ALL discovered hubs at once
            // (safe: independent path requests), then link to selected.
            for (auto& h : _rrcHubs) {
                uint8_t tag[16]; esp_fill_random(tag, 16);
                rs_handheld_rns_request_path(_ctx, h.dest, tag, 0, now);
            }
            if (_rrcHubs.empty()) {
                uint8_t tag[16]; esp_fill_random(tag, 16);
                rs_handheld_rns_request_path(_ctx, _rrcHubDest, tag, 0, now);
            }
            drainOutbound();
            _rrcPathTries++;
            _rrcStatus = "Handshaking with " + _rrcHubName + "... (1/5 path request)";
            rrcStepMemo(1, "Handshaking with " + _rrcHubName + "... requesting path.");
            _rrcRetryMs = now + 3000;
            _uiDirty = true;
            return;
        }
        // Path never resolves (common when the hub is our TCP endpoint):
        // the hub announce arrived on _rrcHubIface, so send LINKREQUEST
        // straight back over that interface instead of stalling at 1/5.
        route.header_type = 0; route.interface_id = _ifaceLive[_rrcHubIface] ? _rrcHubIface : 1;
        Serial.println("[RRC] path unresolved, direct LINKREQUEST via announce iface");
    }
    int32_t hp = 0, hn = 0; uint8_t hops = 0, next[16], pub[64];
    if (rs_handheld_rns_path_info(_ctx, _rrcHubDest, now, &hp, &hops, next, &hn, pub) == RS_HANDHELD_OK && hp)
        memcpy(_rrcHubPub, pub, 64);
    // RNS 1.6.2 stamp enforcement: link-request ephemeral key must meet
    // destination's announced link cost (default 12.5) or hub silently drops.
    uint16_t linkCost = 0;
    rs_handheld_rns_link_cost(_ctx, _rrcHubDest, now, &linkCost);
    if (!_linkStampJob && linkCost) {
        esp_fill_random(_linkSeed, 32);
        uint8_t material[90] = {0}; memcpy(material, _rrcHubDest, 16);
        rs_handheld_network_stamp_t* job = nullptr;
        if (rs_handheld_network_stamp_create(1, material, linkCost, _linkSeed, nullptr, &job) == RS_HANDHELD_OK) {
            _linkStampJob = job; _linkStampStartMs = now; memcpy(_linkStampDest, _rrcHubDest, 16);
            _rrcStatus = "Handshaking with " + _rrcHubName + "... (2/5 link stamp)"; _uiDirty = true;
            rrcStepMemo(2, "Handshaking with " + _rrcHubName + "... preparing link stamp (hub requires proof-of-work).");
        }
    }
    if (_linkStampJob) {
        if (memcmp(_linkStampDest, _rrcHubDest, 16)) { rs_handheld_network_stamp_destroy((rs_handheld_network_stamp_t*)_linkStampJob); _linkStampJob=nullptr; _rrcRetryMs=now; return; }
        rs_handheld_stamp_progress_t prog = {};
        rs_handheld_status_t st = RS_HANDHELD_OK;
        uint32_t stampT0 = millis();
        do { st = rs_handheld_network_stamp_step((rs_handheld_network_stamp_t*)_linkStampJob, 512, stampFill, &prog); }
        while (st == RS_HANDHELD_OK && prog.state < 2 && millis() - stampT0 < 8); // ~8ms slices, UI live
        if (st == RS_HANDHELD_OK && prog.state == 2) {
            memcpy(_linkEph, prog.stamp, 32);
            rs_handheld_network_stamp_destroy((rs_handheld_network_stamp_t*)_linkStampJob); _linkStampJob = nullptr;
            Serial.printf("[RRC] link stamp ready attempts=%llu\n", (unsigned long long)prog.attempts);
        } else if (st != RS_HANDHELD_OK || prog.state >= 3 || now - _linkStampStartMs > 60000) {
            rs_handheld_network_stamp_destroy((rs_handheld_network_stamp_t*)_linkStampJob); _linkStampJob = nullptr;
            rrcAddMemo("Link stamp search failed for " + _rrcHubName + " - trying next hub.");
            if (_rrcHubIdx >= 0 && _rrcHubIdx < (int)_rrcHubs.size()) _rrcHubs[_rrcHubIdx].failedUntilMs = now + 60000;
            rrcSelectNextHub(); _rrcRetryMs = now; return;
        } else { _rrcRetryMs = now + 5; return; } // keep searching, UI stays live
    } else if (!linkCost) { esp_fill_random(_linkEph, 32); esp_fill_random(_linkSeed, 32); }
    uint8_t req[RS_HANDHELD_LINK_REQUEST_LEN]; size_t reqLen = 0;
    if (rs_handheld_rns_link_request_build(_linkEph, _linkSeed, 1, 500, req, sizeof req, &reqLen) != RS_HANDHELD_OK) return;
    if (rs_handheld_rns_link_id(_rrcHubDest, req, reqLen, _linkId) != RS_HANDHELD_OK) return;
    rs_handheld_rns_link_register(_ctx, _linkId);
    _linkIface = route.interface_id;
    uint8_t raw[200]; size_t rawLen = 0;
    if (rs_handheld_rns_packet_build(route.header_type, 2, 0, 0,
            route.header_type == 1 ? route.next_hop : nullptr,
            _rrcHubDest, req, reqLen, raw, sizeof raw, &rawLen) == RS_HANDHELD_OK &&
        sendRawOnIface(_linkIface, raw, rawLen)) {
        _rrcState = 1; _linkReqMs = now; _rrcKeepMs = now;
        _rrcStatus = "Handshaking with " + _rrcHubName + "... (2/5 link sent)";
        rrcStepMemo(2, "Handshaking with " + _rrcHubName + "... link request sent, waiting for reply.");
        Serial.println("[RRC] LINKREQUEST sent to hub");
    } else { rs_handheld_rns_link_unregister(_ctx, _linkId); _rrcRetryMs = now + 8000; }
    _uiDirty = true;
}


// ================= Contacts (SD /INTERmesh/contacts.json) =================
void ReticulumTransport::loadContacts() {
    if (_contactsLoaded) return;
    _contactsLoaded = true;
    String json;
    if (!fsLoadContactsJson(json)) return;
    JsonDocument doc;
    if (deserializeJson(doc, json)) return;
    for (JsonObject c : doc["contacts"].as<JsonArray>()) {
        if (_contacts.size() >= 64) break;
        Contact ct;
        ct.name = c["name"] | "";
        ct.destHash = c["dest"] | "";
        ct.identityHash = c["identity"] | "";
        ct.pubkeyHex = c["pubkey"] | "";
        ct.network = c["network"] | "Reticulum LXMF";
        ct.addedEpoch = c["added"] | 0;
        if (ct.destHash.length() == 32) _contacts.push_back(ct);
    }
    Serial.printf("[CONTACTS] loaded %u\n", (unsigned)_contacts.size());
}

bool ReticulumTransport::saveContacts() {
    JsonDocument doc;
    JsonArray arr = doc["contacts"].to<JsonArray>();
    for (auto& c : _contacts) {
        JsonObject o = arr.add<JsonObject>();
        o["name"] = c.name; o["dest"] = c.destHash;
        o["identity"] = c.identityHash; o["pubkey"] = c.pubkeyHex;
        o["network"] = c.network; o["added"] = c.addedEpoch;
    }
    String json; serializeJsonPretty(doc, json);
    return fsSaveContactsJson(json); // SD first, LittleFS fallback
}

void ReticulumTransport::seedContactKeys() {
    for (auto& c : _contacts) {
        uint8_t dest[16], pub[64];
        if (c.pubkeyHex.length() != 128) continue;
        if (!unhex(c.destHash, dest, 16) || !unhex(c.pubkeyHex, pub, 64)) continue;
        std::array<uint8_t,64> pk; memcpy(pk.data(), pub, 64);
        _peerKeys[c.destHash] = pk;
        if (_protocolReady && _ctx) {
            int32_t changed = 0;
            rs_handheld_rns_known_dest_learn(_ctx, dest, pub, millis(), &changed);
        }
    }
}

bool ReticulumTransport::isContact(const String& destHash) const {
    for (auto& c : _contacts) if (c.destHash == destHash) return true;
    return false;
}

int ReticulumTransport::addContact(const String& name, const String& destHash,
                                   const String& identityHash, const String& network) {
    if (destHash.length() != 32) return -2;
    loadContacts();
    String pubHex;
    auto it = _peerKeys.find(destHash);
    if (it != _peerKeys.end()) pubHex = hexOf(it->second.data(), 64);
    for (auto& c : _contacts) {
        if (c.destHash == destHash) { // update, never duplicate
            if (name.length()) c.name = name;
            if (identityHash.length()) c.identityHash = identityHash;
            if (pubHex.length()) c.pubkeyHex = pubHex;
            if (network.length()) c.network = network;
            saveContacts(); seedContactKeys(); _uiDirty = true;
            return -1;
        }
    }
    if (_contacts.size() >= 64) return 0;
    Contact c;
    c.name = name.length() ? name : destHash.substring(0, 12);
    c.destHash = destHash; c.identityHash = identityHash;
    c.pubkeyHex = pubHex;
    c.network = network.length() ? network : "Reticulum LXMF";
    c.addedEpoch = validEpochSec();
    _contacts.push_back(c);
    bool saved = saveContacts();
    seedContactKeys();
    // No key yet: request their path so the announce (with pubkey) arrives
    // and future messages route automatically.
    if (pubHex.isEmpty() && _protocolReady && _ctx) {
        uint8_t dest[16];
        if (unhex(destHash, dest, 16)) {
            uint8_t tag[16]; esp_fill_random(tag, sizeof tag);
            rs_handheld_rns_request_path(_ctx, dest, tag, 0, millis());
            drainOutbound();
        }
    }
    _uiDirty = true;
    return saved ? 1 : 0;
}

bool ReticulumTransport::removeContact(const String& destHash) {
    for (size_t i = 0; i < _contacts.size(); i++)
        if (_contacts[i].destHash == destHash) {
            _contacts.erase(_contacts.begin() + i);
            saveContacts(); _uiDirty = true;
            return true;
        }
    return false;
}

void ReticulumTransport::loop() {
    if (!_begun) return;
    if (_stats.wifiConnected && _protocolReady) {
        if (!_radiosStableSinceMs) _radiosStableSinceMs = millis();
    } else _radiosStableSinceMs = 0;
    if (_wifiStarted) wifiScanReady();
    if (!_wifiStarted) {
        // Wi-Fi stage not reached yet: do not touch the radio at all.
    } else if (_wifiScanning) {
        // let the scan finish without reconnect attempts fighting it
    } else if (_stats.setupPortalActive) {
        setupWeb.handleClient();
    } else {
        bool up = (WiFi.status() == WL_CONNECTED);
        if (up != _stats.wifiConnected) {
            _stats.wifiConnected = up;
            if (up) {
                WiFi.setSleep(false); WiFi.setTxPower(WIFI_POWER_19_5dBm);
                configTzTime("CST6CDT,M3.2.0,M11.1.0", "pool.ntp.org", "time.nist.gov");
                setenv("TZ", "CST6CDT,M3.2.0,M11.1.0", 1); tzset();
                _wxCheckOnConnect = true; // fetch only if cache is stale
                lastTcpReconnectMs = 0;
                Serial.println("[WIFI] connected, TCP+RRC will resume");
            } else {
                if (tcpClient.connected()) tcpClient.stop();
                _stats.tcpClientUp = false;
                if (_rrcState >= 1) rrcClose("Wi-Fi dropped - will re-handshake");
                Serial.println("[WIFI] dropped, reconnecting");
            }
            _stats.localIp = up ? WiFi.localIP().toString() : "0.0.0.0";
            _uiDirty = true;
        }
        // Weather: check on Wi-Fi connect, then at most every 12 h.
        // A fresh SD cache (<12 h, dated today) is NOT refetched.
        if (up && millis() > 20000) {
            bool due12h = _wxLastFetchMs != 0 &&
                          millis() - _wxLastFetchMs > 12UL*60UL*60UL*1000UL;
            if ((_wxCheckOnConnect || due12h) && weatherStale()) {
                _wxCheckOnConnect = false;
                _wxLastFetchMs = millis();
                fetchWeather();
            } else if (_wxCheckOnConnect) {
                _wxCheckOnConnect = false;
                Serial.println("[WX] cache fresh, no fetch on connect");
            }
            // NTP retry until the clock is sane (tile date/time correctness)
            static uint32_t lastNtpMs = 0;
            if (time(nullptr) < 1700000000 && millis() - lastNtpMs > 60000) {
                lastNtpMs = millis();
                configTzTime("CST6CDT,M3.2.0,M11.1.0", "pool.ntp.org", "time.nist.gov");
                setenv("TZ", "CST6CDT,M3.2.0,M11.1.0", 1); tzset();
            }
        }
        // SD write on the main task (SD shares SPI with the display);
        // the weather task only hands over the JSON string.
        if (_wxCachePending) {
            _wxCachePending = false;
            if (fsSaveWeatherCache(_wxPendingCache))
                Serial.println("[WX] forecast cached to SD /INTERmesh/weather.json");
            _wxPendingCache = "";
        }
        if (up) {
            _stats.wifiRssi = WiFi.RSSI();
            if (_cfg.localTcpServer && !_stats.tcpServerListening) {
                tcpServer.begin(_cfg.tcpPort);
                tcpServer.setNoDelay(true);
                _stats.tcpServerListening = true;
            }
            pollTcpClient();
            pollTcpServer();
        } else if (!_cfg.wifiSsid.isEmpty() && millis() - lastWifiAttemptMs > 6000) {
            lastWifiAttemptMs = millis(); // 6s retry (was 30s: felt dead on hotspot)
            String why;
            if (!wifiCredsValid(_cfg.wifiSsid, _cfg.wifiPass, why)) {
                // invalid saved creds: never hammer WiFi.begin with them
            } else if (WiFi.getMode() == WIFI_MODE_NULL && !wifiHeapOk()) {
                Serial.println("[WIFI] reconnect deferred: low internal heap");
            } else if (WiFi.mode(WIFI_STA)) {
                WiFi.setSleep(false);
                WiFi.setTxPower(WIFI_POWER_19_5dBm); WiFi.setAutoReconnect(true);
                if (_cfg.wifiPass.isEmpty()) WiFi.begin(_cfg.wifiSsid.c_str());
                else WiFi.begin(_cfg.wifiSsid.c_str(), _cfg.wifiPass.c_str());
            } else {
                Serial.println("[WIFI] reconnect mode(STA) FAILED - backing off");
                lastWifiAttemptMs = millis() + 24000; // 30s total backoff
            }
        }
    }

    tileStep();
    protocolLoop();
    if (bleServer) {
        int c = (int)bleServer->getConnectedCount();
        if (c != _stats.bleConnectedPeers) {
            _stats.bleConnectedPeers = c;
            _uiDirty = true;
        }
    }

}


// ---- GPS / city / weather / map tile -------------------------------------
void ReticulumTransport::setGpsFix(bool fix, double lat, double lon, uint32_t epochUtc) {
    if (fix) { _gpsFix = true; _gpsLat = lat; _gpsLon = lon; }
    // GPS time stamps the clock when NTP has not (yet) - e.g. no WiFi.
    if (epochUtc > 1700000000 && time(nullptr) < 1700000000) {
        struct timeval tv; tv.tv_sec = epochUtc; tv.tv_usec = 0;
        settimeofday(&tv, nullptr);
        Serial.println("[GPS] system clock set from GPS");
    }
}

String ReticulumTransport::fuzzedCityText() const {
    // City-level only: coordinates rounded to a ~11km grid, never precise.
    double flat = round(_gpsLat * 10.0) / 10.0;
    double flon = round(_gpsLon * 10.0) / 10.0;
    if (_stats.cityLabel.length())
        return "near " + _stats.cityLabel + " (city-level)";
    char buf[64];
    snprintf(buf, sizeof(buf), "near %.1f, %.1f area (city-level)", flat, flon);
    return String(buf);
}

static volatile bool wxTaskRunning = false;

// Apply a cached forecast JSON (compact form written by fetchWeather).
// Returns true if a usable 7-day forecast was loaded.
static bool applyWeatherCacheJson(ReticulumTransport* self, const String& json,
                                  TransportStats& st) {
    JsonDocument doc;
    if (deserializeJson(doc, json)) return false;
    JsonArray hi = doc["hi"], lo = doc["lo"], code = doc["code"];
    if (hi.size() < 7 || lo.size() < 7 || code.size() < 7) return false;
    for (int i = 0; i < 7; i++) {
        st.wxHi[i] = hi[i].as<int16_t>();
        st.wxLo[i] = lo[i].as<int16_t>();
        st.wxCode[i] = code[i].as<uint8_t>();
    }
    st.wxFetchedEpoch = doc["fetched"].as<uint32_t>();
    if (doc["sr"].as<int>() > 0) st.wxSunriseMin = doc["sr"].as<int16_t>();
    if (doc["ss"].as<int>() > 0) st.wxSunsetMin = doc["ss"].as<int16_t>();
    st.wxDate = doc["date"].as<String>();
    if (doc["city"].as<String>().length()) st.cityLabel = doc["city"].as<String>();
    st.wxValid = true;
    char wb[48];
    snprintf(wb, sizeof(wb), "Today H%d L%d", st.wxHi[0], st.wxLo[0]);
    st.weather = wb;
    (void)self;
    return true;
}

void ReticulumTransport::loadWeatherCache() {
    String json;
    if (fsLoadWeatherCache(json) && applyWeatherCacheJson(this, json, _stats)) {
        Serial.printf("[WX] loaded cached forecast date=%s fetched=%u\n",
                      _stats.wxDate.c_str(), (unsigned)_stats.wxFetchedEpoch);
        _uiDirty = true;
    } else {
        Serial.println("[WX] no cached forecast on SD");
    }
}

bool ReticulumTransport::weatherStale() const {
    if (!_stats.wxValid) return true;
    time_t now = time(nullptr);
    if (now < 1700000000) {
        // Clock unknown: trust a dated cache until NTP/GPS lands; only
        // fetch if we have never fetched (fetched epoch missing).
        return _stats.wxFetchedEpoch == 0;
    }
    if (_stats.wxFetchedEpoch == 0) return true;
    if ((uint32_t)now - _stats.wxFetchedEpoch > 12UL*60UL*60UL) return true;
    // Forecast must start today (local), else hi/lo shown would be wrong day
    struct tm lt; localtime_r(&now, &lt);
    char today[16];
    strftime(today, sizeof(today), "%Y-%m-%d", &lt);
    return _stats.wxDate != today;
}

void ReticulumTransport::fetchWeather() {
    if (wxTaskRunning || WiFi.status() != WL_CONNECTED) return;
    wxTaskRunning = true;
    // Own task: HTTP must never block the input/UI loop. Daily hi/lo only:
    // the tile shows TODAY's high/low, not a current-conditions reading.
    BaseType_t wxOk = xTaskCreatePinnedToCore([](void* arg) {
        ReticulumTransport* self = (ReticulumTransport*)arg;
        double flat = round(self->_gpsLat * 10.0) / 10.0;  // fuzzed before use
        double flon = round(self->_gpsLon * 10.0) / 10.0;
        char url[320];
        snprintf(url, sizeof(url),
            "http://api.open-meteo.com/v1/forecast?latitude=%.2f&longitude=%.2f"
            "&daily=weather_code,temperature_2m_max,temperature_2m_min,sunrise,sunset"
            "&temperature_unit=fahrenheit&timezone=America%%2FChicago&forecast_days=7",
            flat, flon);
        HTTPClient http; http.setTimeout(6000);
        bool ok = false;
        if (http.begin(url) && http.GET() == 200) {
            JsonDocument doc;
            if (!deserializeJson(doc, http.getString())) {
                JsonObject day = doc["daily"];
                if (day["time"].size() >= 7) {
                    for (int i = 0; i < 7; i++) {
                        self->_stats.wxHi[i] = (int16_t)lround(day["temperature_2m_max"][i].as<double>());
                        self->_stats.wxLo[i] = (int16_t)lround(day["temperature_2m_min"][i].as<double>());
                        self->_stats.wxCode[i] = day["weather_code"][i].as<uint8_t>();
                    }
                    self->_stats.wxDate = day["time"][0].as<String>();
                    auto parseMin = [](const String& iso) -> int16_t {
                        int t = iso.indexOf('T'); if (t < 0 || (int)iso.length() < t + 6) return 0;
                        return (int16_t)(iso.substring(t+1,t+3).toInt()*60 + iso.substring(t+4,t+6).toInt());
                    };
                    int16_t sr = parseMin(day["sunrise"][0].as<String>());
                    int16_t ss = parseMin(day["sunset"][0].as<String>());
                    if (sr > 0) self->_stats.wxSunriseMin = sr;
                    if (ss > 0) self->_stats.wxSunsetMin = ss;
                    self->_stats.wxFetchedEpoch = validEpochSec();
                    self->_stats.wxValid = true;
                    char wb[48];
                    snprintf(wb, sizeof(wb), "Today H%d L%d",
                             self->_stats.wxHi[0], self->_stats.wxLo[0]);
                    self->_stats.weather = wb;
                    self->_uiDirty = true;
                    ok = true;
                    Serial.println("[WX] 7-day forecast updated");
                }
            }
        }
        http.end();
        if (ok && self->_stats.cityLabel.isEmpty()) {
            // Nearest-city name from fuzzed coords only, once (TLS is heavy).
            char curl[220];
            snprintf(curl, sizeof(curl),
                "https://api.bigdatacloud.net/data/reverse-geocode-client?latitude=%.1f&longitude=%.1f&localityLanguage=en",
                flat, flon);
            HTTPClient ch; ch.setTimeout(6000);
            if (ch.begin(curl) && ch.GET() == 200) {
                JsonDocument doc;
                if (!deserializeJson(doc, ch.getString())) {
                    String city = doc["city"].as<String>();
                    String st = doc["principalSubdivision"].as<String>();
                    if (city.length())
                        self->_stats.cityLabel = st.length() ? city + ", " + st : city;
                }
            }
            ch.end();
        }
        if (ok) {
            // Compact cache for SD; main loop performs the actual write.
            JsonDocument cache;
            cache["fetched"] = self->_stats.wxFetchedEpoch;
            cache["date"] = self->_stats.wxDate;
            cache["city"] = self->_stats.cityLabel;
            cache["sr"] = self->_stats.wxSunriseMin;
            cache["ss"] = self->_stats.wxSunsetMin;
            JsonArray hi = cache["hi"].to<JsonArray>();
            JsonArray lo = cache["lo"].to<JsonArray>();
            JsonArray code = cache["code"].to<JsonArray>();
            for (int i = 0; i < 7; i++) {
                hi.add(self->_stats.wxHi[i]);
                lo.add(self->_stats.wxLo[i]);
                code.add(self->_stats.wxCode[i]);
            }
            self->_wxPendingCache = "";
            serializeJson(cache, self->_wxPendingCache);
            self->_wxCachePending = true;
        }
        wxTaskRunning = false;
        vTaskDelete(nullptr);
    }, "wx", 20480, this, 1, nullptr, 0);
    if (wxOk != pdPASS) { wxTaskRunning = false; Serial.println("[WX] task create FAILED"); }
}

// Map tile: OSM z12 tile for the fuzzed city area, cached on SD for offline
// retrieval. Chunked state machine stepped from loop() - SD shares the SPI
// bus with the display, so this must stay on the main task.
static HTTPClient* tileHttp = nullptr;
static File tileFile;
static bool tileActive = false;
static int tileExpected = -1; static size_t tileWritten = 0;
void ReticulumTransport::cacheMapTile() {
    if (tileActive) return;
    double flat = round(_gpsLat * 10.0) / 10.0;
    double flon = round(_gpsLon * 10.0) / 10.0;
    const int z = 12; double n = pow(2.0, z);
    int x = (int)((flon + 180.0) / 360.0 * n);
    double latRad = flat * M_PI / 180.0;
    int y = (int)((1.0 - log(tan(latRad) + 1.0 / cos(latRad)) / M_PI) / 2.0 * n);
    char path[64];
    snprintf(path, sizeof(path), "/INTERmesh/maps/%d_%d_%d.png", z, x, y);
    if (!hwIsSdMounted()) { _stats.mapTileStatus = "Map tile: no SD card"; _uiDirty = true; return; }
    if (SD.exists(path)) {
        _stats.mapTileStatus = String("Map tile cached on SD: ") + path;
        _uiDirty = true; return;
    }
    if (WiFi.status() != WL_CONNECTED) {
        _stats.mapTileStatus = "Map tile: offline, none cached for this city";
        _uiDirty = true; return;
    }
    SD.mkdir("/INTERmesh/maps");
    tileFile = SD.open(path, FILE_WRITE);
    if (!tileFile) { _stats.mapTileStatus = "Map tile: SD write failed"; _uiDirty = true; return; }
    char url[96];
    snprintf(url, sizeof(url), "https://tile.openstreetmap.org/%d/%d/%d.png", z, x, y);
    tileHttp = new HTTPClient();
    tileHttp->setTimeout(6000);
    tileHttp->setUserAgent("INTERmesh/1.0 (T-Deck Plus)");
    if (!tileHttp->begin(url) || tileHttp->GET() != 200) {
        tileFile.close(); SD.remove(path);
        tileHttp->end(); delete tileHttp; tileHttp = nullptr;
        _stats.mapTileStatus = "Map tile: download failed";
        _uiDirty = true; return;
    }
    tileActive = true; tileExpected = tileHttp->getSize(); tileWritten = 0;
    _stats.mapTileStatus = "Map tile: downloading to SD...";
    _uiDirty = true;
}
void ReticulumTransport::tileStep() {
    if (!tileActive || !tileHttp) return;
    WiFiClient* s = tileHttp->getStreamPtr();
    uint8_t buf[1024];
    int avail = s ? s->available() : 0;
    if (avail > 0) {
        int rd = s->read(buf, avail > 1024 ? 1024 : avail);
        if (rd > 0) { tileFile.write(buf, rd); tileWritten += rd; }
    }
    if ((tileExpected > 0 && tileWritten >= (size_t)tileExpected) ||
        (avail == 0 && !tileHttp->connected())) {
        size_t sz = tileFile.size();
        tileFile.close(); tileHttp->end(); delete tileHttp; tileHttp = nullptr;
        tileActive = false;
        _stats.mapTileStatus = "Map tile cached on SD (" + String((unsigned)sz) + " B)"; _uiDirty = true;
        Serial.printf("[MAP] tile cached %u bytes\n", (unsigned)sz);
    }
}

bool ReticulumTransport::consumeUiDirty() {
    bool d = _uiDirty;
    _uiDirty = false;
    return d;
}

bool ReticulumTransport::consumeNewIncomingAlert() {
    bool a = _incomingAlert;
    _incomingAlert = false;
    return a;
}
