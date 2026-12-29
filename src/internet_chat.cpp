#include "internet_chat.h"
#include "fs_storage.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include "mbedtls/base64.h"

IrcClient ircClient;
AprsClient aprsClient;

static bool wifiUp() { return WiFi.status() == WL_CONNECTED; }
static bool heapOkForTls() {
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) > 90000 &&
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) > 45000;
}
static String lowerStr(String s) { s.toLowerCase(); return s; }
// Per-conversation unread: count incoming non-memo msgs in convo beyond
// the viewed watermark (message index). Small vectors, no std::map churn.
struct ConvoSeen { String convo; size_t seenUpTo; };
static int convoUnread(const std::vector<InetMsg>& msgs,
                       const std::vector<ConvoSeen>& seen, const String& convo) {
    size_t from = 0;
    for (auto& c : seen) if (c.convo == convo) from = c.seenUpTo;
    int n = 0;
    for (size_t i = from; i < msgs.size(); i++)
        if (msgs[i].convo == convo && !msgs[i].outgoing && !msgs[i].memo) n++;
    return n > 99 ? 99 : n;
}
static std::vector<std::pair<String,int>> convoList(
        const std::vector<InetMsg>& msgs, const std::vector<ConvoSeen>& seen,
        const String& active) {
    std::vector<std::pair<String,int>> out;
    auto ensure = [&](const String& c) {
        for (auto& e : out) if (e.first == c) return;
        out.push_back({c, convoUnread(msgs, seen, c)});
    };
    ensure(active);
    for (auto& m : msgs) if (m.convo.length()) ensure(m.convo);
    if (out.size() > 8) out.resize(8);
    return out;
}
static void convoMark(std::vector<ConvoSeen>& seen,
                      const std::vector<InetMsg>& msgs, const String& convo) {
    for (auto& c : seen) if (c.convo == convo) { c.seenUpTo = msgs.size(); return; }
    seen.push_back({convo, msgs.size()});
}
static std::vector<ConvoSeen> ircSeen, aprsSeen;

// Conversation API (sub-chats/DMs, switchable, per-convo unread badges)
int IrcClient::unread() const {
    int n = 0; for (auto& e : conversations()) if (e.first != _activeConvo) n += e.second;
    return n;
}
void IrcClient::markViewed() { convoMark(ircSeen, _msgs, _activeConvo); }
void IrcClient::setActiveConvo(const String& c) {
    if (!c.length()) return;
    _activeConvo = c; markViewed(); _dirty = true;
    if (c.startsWith("#") && lowerStr(c) != lowerStr(_channel)) joinChannel(c);
}
std::vector<std::pair<String,int>> IrcClient::conversations() const {
    return convoList(_msgs, ircSeen, _activeConvo);
}
int AprsClient::unread() const {
    int n = 0; for (auto& e : conversations()) if (e.first != _activeConvo) n += e.second;
    return n;
}
void AprsClient::markViewed() { convoMark(aprsSeen, _msgs, _activeConvo); }
void AprsClient::setActiveConvo(const String& c) {
    if (!c.length()) return;
    _activeConvo = c; markViewed(); _dirty = true;
}
std::vector<std::pair<String,int>> AprsClient::conversations() const {
    return convoList(_msgs, aprsSeen, _activeConvo);
}

// ---------------- IRC ----------------
void IrcClient::begin(AppConfig* cfg) {
    _cfg = cfg;
    if (cfg) {
        if (cfg->ircNick.length()) _nick = cfg->ircNick;
        if (cfg->ircChannel.length()) _channel = cfg->ircChannel;
    }
    if (_msgs.empty())
        addMsg("INTERmesh", "IRC (Libera.Chat). Tap a channel below or type /join #channel. "
                            "Works anywhere your hotspot does.", false, false, true);
}
void IrcClient::open() { _wantOpen = true; _nextRetryMs = 0; }
void IrcClient::close() { _wantOpen = false; dropSocket("closed"); }
bool IrcClient::consumeDirty() { bool d = _dirty; _dirty = false; return d; }
bool IrcClient::consumeAlert() { bool a = _alert; _alert = false; return a; }
String IrcClient::status() const {
    if (_registered && _joined)
        return "irc " + _channel + " CONNECTED (" + String(_users) + " users) as " + _nick +
               (_tls ? " [TLS]" : " [plain]");
    if (_sock) return "irc connecting to Libera.Chat as " + _nick + "...";
    if (_wantOpen) return wifiUp() ? "irc reconnecting..." : "irc: connect Wi-Fi/hotspot first";
    return "irc idle - open app to connect";
}
void IrcClient::addMsg(const String& sender, const String& body, bool out, bool mention, bool memo, const String& convo) {
    InetMsg m; m.convo = convo.length() ? convo : _activeConvo;
    m.sender = sender; m.body = body; m.outgoing = out; m.mention = mention; m.memo = memo;
    _msgs.push_back(m);
    while (_msgs.size() > 80) _msgs.erase(_msgs.begin());
    _dirty = true;
    if (!out && !memo && mention) _alert = true;
    // SD scrollback (LittleFS fallback inside fs layer)
    fsAppendNamedLog(INTERMESH_SD_IRCLOG, INTERMESH_LFS_IRCLOG,
                     sender + ": " + body);
}
static Client* asClient(void* p) { return (Client*)p; }
void IrcClient::raw(const String& line) {
    if (!_sock) return;
    asClient(_sock)->print(line);
    asClient(_sock)->print("\r\n");
    Serial.printf("[IRC] >> %s\n", line.substring(0, 80).c_str());
}
void IrcClient::dropSocket(const char* why) {
    if (_sock) {
        asClient(_sock)->stop();
        if (_tls) delete (WiFiClientSecure*)_sock; else delete (WiFiClient*)_sock;
        _sock = nullptr;
    }
    if (_registered) addMsg("INTERmesh", String("IRC disconnected (") + why + ").", false, false, true);
    _registered = false; _joined = false; _users = 0; _rxBuf = "";
    _dirty = true;
}
bool IrcClient::tryConnect() {
    if (!wifiUp()) return false;
    if (_cfg && _cfg->ircNick.length()) _nick = _cfg->ircNick;
    // TLS first (6697). mbedTLS needs a big contiguous internal block;
    // if heap is tight or TLS fails, fall back to plain 6667 with a memo.
    if (heapOkForTls()) {
        WiFiClientSecure* s = new WiFiClientSecure();
        s->setInsecure(); // no CA bundle in flash budget; transport-encrypted
        s->setTimeout(8);
        if (s->connect("irc.libera.chat", 6697)) {
            _sock = s; _tls = true;
        } else { delete s; }
    }
    if (!_sock) {
        WiFiClient* s = new WiFiClient();
        s->setTimeout(8);
        if (s->connect("irc.libera.chat", 6667)) {
            _sock = s; _tls = false;
            addMsg("INTERmesh", "IRC on plain port 6667 (TLS unavailable/low heap). "
                                "Do not send passwords here.", false, false, true);
        } else { delete s; return false; }
    }
    _lastRxMs = millis();
    bool wantSasl = _tls && _cfg && _cfg->ircPass.length() > 0;
    _saslPending = wantSasl;
    if (wantSasl) raw("CAP LS 302");
    raw("NICK " + _nick);
    raw("USER " + _nick + " 0 * :INTERmesh T-Deck");
    addMsg("INTERmesh", "Connecting to Libera.Chat" + String(_tls ? " (TLS 6697)" : " (6667)") +
                        " as " + _nick + "...", false, false, true);
    return true;
}
void IrcClient::joinChannel(const String& chan) {
    String c = chan;
    c.trim();
    if (!c.length()) return;
    if (c[0] != '#' && c[0] != '&') c = "#" + c;
    if (_joined && _channel.length() && lowerStr(_channel) != lowerStr(c))
        raw("PART " + _channel);
    _channel = c; _activeConvo = c;
    if (_cfg) { _cfg->ircChannel = c; configSave(*_cfg); }
    _joined = false; _users = 0;
    if (_registered) {
        raw("JOIN " + _channel);
        addMsg("INTERmesh", "Joining " + _channel + "...", false, false, true);
    } else {
        _wantOpen = true; _nextRetryMs = 0;
        addMsg("INTERmesh", "Will join " + _channel + " once connected.", false, false, true);
    }
    _dirty = true;
}
bool IrcClient::sendText(const String& textIn) {
    String text = textIn; text.trim();
    if (!text.length()) return false;
    if (text.startsWith("/join ")) { joinChannel(text.substring(6)); return true; }
    if (text.startsWith("/msg ")) {
        int sp = text.indexOf(' ', 5);
        if (sp > 5) {
            String target = text.substring(5, sp), body = text.substring(sp + 1);
            if (_registered) { raw("PRIVMSG " + target + " :" + body);
                _activeConvo = target; addMsg(_nick, body, true, false, false, target); return true; }
        }
        addMsg("INTERmesh", "Usage: /msg nick message", false, false, true);
        return false;
    }
    if (!_activeConvo.startsWith("#")) { // DM sub-chat
        if (!_registered) { addMsg("INTERmesh", "Not connected yet.", false, false, true); _wantOpen = true; return false; }
        raw("PRIVMSG " + _activeConvo + " :" + text);
        addMsg(_nick, text, true, false, false, _activeConvo);
        return true;
    }
    if (!_registered || !_joined) {
        addMsg("INTERmesh", "Not in a channel yet - connecting/joining " + _channel + ".", false, false, true);
        _wantOpen = true;
        return false;
    }
    if (text.length() > 400) text = text.substring(0, 400);
    raw("PRIVMSG " + _channel + " :" + text);
    addMsg(_nick, text, true, false, false, _channel);
    return true;
}
void IrcClient::handleLine(String line) {
    _lastRxMs = millis();
    if (line.startsWith("PING")) { raw("PONG" + line.substring(4)); return; }
    String prefix, rest = line;
    if (line.startsWith(":")) {
        int sp = line.indexOf(' ');
        if (sp < 0) return;
        prefix = line.substring(1, sp);
        rest = line.substring(sp + 1);
    }
    String sender = prefix;
    int bang = sender.indexOf('!');
    if (bang > 0) sender = sender.substring(0, bang);
    // command + params + :trailing
    String trailing;
    int tc = rest.indexOf(" :");
    String head = (tc >= 0) ? rest.substring(0, tc) : rest;
    if (tc >= 0) trailing = rest.substring(tc + 2);
    // split head
    String parts[6]; int np = 0;
    int start = 0;
    while (np < 6) {
        int sp = head.indexOf(' ', start);
        if (sp < 0) { parts[np++] = head.substring(start); break; }
        parts[np++] = head.substring(start, sp);
        start = sp + 1;
    }
    String cmd = parts[0];
    if (cmd == "CAP" && np >= 3 && parts[2] == "LS") {
        if (trailing.indexOf("sasl") >= 0) raw("CAP REQ :sasl");
        else { raw("CAP END"); _saslPending = false; }
    } else if (cmd == "CAP" && np >= 3 && parts[2] == "ACK") {
        raw("AUTHENTICATE PLAIN");
    } else if (cmd == "AUTHENTICATE") {
        // \0nick\0password base64
        String cred;
        cred += '\0'; cred += _nick; cred += '\0'; cred += (_cfg ? _cfg->ircPass : String(""));
        unsigned char out[256]; size_t olen = 0;
        if (mbedtls_base64_encode(out, sizeof(out), &olen,
                (const unsigned char*)cred.c_str(), cred.length()) == 0) {
            out[olen] = 0;
            raw(String("AUTHENTICATE ") + (char*)out);
        } else raw("CAP END");
    } else if (cmd == "903" || cmd == "904" || cmd == "905" || cmd == "906") {
        addMsg("INTERmesh", cmd == "903" ? "SASL login OK." : "SASL login failed - continuing as guest nick.",
               false, false, true);
        raw("CAP END"); _saslPending = false;
    } else if (cmd == "001") {
        _registered = true;
        addMsg("INTERmesh", "Connected to Libera.Chat as " + _nick + ". Joining " + _channel + "...",
               false, false, true);
        raw("JOIN " + _channel);
    } else if (cmd == "433") { // nick in use
        _nick += "_";
        raw("NICK " + _nick);
        addMsg("INTERmesh", "Nick taken, now " + _nick, false, false, true);
    } else if (cmd == "353") { // NAMES reply: count users
        int n = 0; bool inTok = false;
        for (size_t i = 0; i < trailing.length(); i++) {
            if (trailing[i] == ' ') inTok = false;
            else if (!inTok) { inTok = true; n++; }
        }
        if (n > _users) _users = n;
        _dirty = true;
    } else if (cmd == "366") { // end of NAMES
        _joined = true;
        addMsg("INTERmesh", "Joined " + _channel + " (" + String(_users) + " users). Say hello!",
               false, false, true);
    } else if (cmd == "JOIN") {
        if (sender == _nick) { _joined = true; }
        else if (_joined) { _users++; _dirty = true; }
    } else if (cmd == "PART" || cmd == "QUIT") {
        if (sender != _nick && _users > 0) { _users--; _dirty = true; }
    } else if (cmd == "PRIVMSG" || cmd == "NOTICE") {
        if (sender == _nick) return;
        bool mention = lowerStr(trailing).indexOf(lowerStr(_nick)) >= 0;
        bool isDm = !(np >= 2 && parts[1].startsWith("#"));
        String convo = isDm ? sender : parts[1];
        addMsg(sender, trailing, false, mention || isDm, false, convo);
    } else if (cmd == "ERROR") {
        addMsg("INTERmesh", "IRC error: " + trailing, false, false, true);
    }
    // MOTD / numeric noise intentionally not shown (memory + screen)
}
void IrcClient::poll() {
    if (!_wantOpen) return;
    if (!_sock) {
        if (millis() < _nextRetryMs) return;
        if (!tryConnect()) { _nextRetryMs = millis() + 15000; _dirty = true; }
        return;
    }
    Client* s = asClient(_sock);
    if (!s->connected()) { dropSocket("connection lost"); _nextRetryMs = millis() + 10000; return; }
    int budget = 4096;
    while (s->available() && budget-- > 0) {
        char c = (char)s->read();
        if (c == '\n') {
            String line = _rxBuf; _rxBuf = "";
            line.trim();
            if (line.length()) handleLine(line);
        } else if (c != '\r') {
            if (_rxBuf.length() < 1024) _rxBuf += c;
        }
    }
    if (_registered && millis() - _lastRxMs > 240000) { // dead link, no PINGs
        dropSocket("timeout");
        _nextRetryMs = millis() + 5000;
    }
}

// ---------------- APRS-IS ----------------
int AprsClient::passcodeFor(const String& callIn) {
    String call = callIn;
    int dash = call.indexOf('-');
    if (dash > 0) call = call.substring(0, dash);
    call.toUpperCase();
    int hash = 0x73e2;
    for (size_t i = 0; i + 1 < call.length(); i += 2) {
        hash ^= (uint8_t)call[i] << 8;
        hash ^= (uint8_t)call[i + 1];
    }
    if (call.length() % 2) hash ^= (uint8_t)call[call.length() - 1] << 8;
    return hash & 0x7fff;
}
String AprsClient::myCall() const {
    String base = (_cfg && _cfg->aprsCall.length()) ? _cfg->aprsCall : String("KF0TQR");
    base.toUpperCase();
    int ssid = _cfg ? _cfg->aprsSsid : 7;
    return ssid > 0 ? base + "-" + String(ssid) : base;
}
void AprsClient::begin(AppConfig* cfg) {
    _cfg = cfg;
    if (_msgs.empty())
        addMsg("INTERmesh", "APRS-IS over internet. Pick a group (HOTG = APRS Thursday) "
                            "or DM a callsign. No position beacon unless you turn it on in Setup.",
               false, true);
}
void AprsClient::open() { _wantOpen = true; _nextRetryMs = 0; }
void AprsClient::close() { _wantOpen = false; dropSocket("closed"); }
bool AprsClient::consumeDirty() { bool d = _dirty; _dirty = false; return d; }
bool AprsClient::consumeAlert() { bool a = _alert; _alert = false; return a; }
String AprsClient::status() const {
    if (_loggedIn) return "aprs-is CONNECTED as " + myCall() +
                          ((_cfg && _cfg->aprsBeacon) ? " [beacon ON]" : " [no beacon]");
    if (_sock) return "aprs-is logging in as " + myCall() + "...";
    if (_wantOpen) return wifiUp() ? "aprs-is reconnecting..." : "aprs: connect Wi-Fi/hotspot first";
    return "aprs idle - open app to connect";
}
void AprsClient::addMsg(const String& sender, const String& body, bool out, bool memo, const String& convo) {
    InetMsg m; m.convo = convo.length() ? convo : _activeConvo;
    m.sender = sender; m.body = body; m.outgoing = out; m.memo = memo;
    _msgs.push_back(m);
    while (_msgs.size() > 60) _msgs.erase(_msgs.begin());
    _dirty = true;
    if (!out && !memo) _alert = true;
    fsAppendNamedLog(INTERMESH_SD_APRSLOG, INTERMESH_LFS_APRSLOG, sender + ": " + body);
}
void AprsClient::raw(const String& line) {
    if (!_sock) return;
    asClient(_sock)->print(line);
    asClient(_sock)->print("\r\n");
    Serial.printf("[APRS] >> %s\n", line.c_str());
}
void AprsClient::dropSocket(const char* why) {
    if (_sock) { asClient(_sock)->stop(); delete (WiFiClient*)_sock; _sock = nullptr; }
    if (_loggedIn) addMsg("INTERmesh", String("APRS-IS disconnected (") + why + ").", false, true);
    _loggedIn = false; _rxBuf = ""; _dirty = true;
}
bool AprsClient::tryConnect() {
    if (!wifiUp()) return false;
    WiFiClient* s = new WiFiClient();
    s->setTimeout(8);
    if (!s->connect("rotate.aprs2.net", 14580)) { delete s; return false; }
    _sock = s;
    String me = myCall();
    // filter: messages addressed to me or ANSRVR group traffic
    raw("user " + me + " pass " + String(passcodeFor(me)) +
        " vers INTERmesh 1.0 filter g/" + me + "/ANSRVR");
    addMsg("INTERmesh", "Logging in to APRS-IS as " + me + "...", false, true);
    return true;
}
static String pad9(String s) { s.toUpperCase(); while (s.length() < 9) s += ' '; return s.substring(0, 9); }
bool AprsClient::sendText(const String& destIn, const String& group, const String& textIn) {
    String text = textIn; text.trim();
    if (!text.length()) return false;
    if (!_loggedIn) {
        addMsg("INTERmesh", "Not logged in to APRS-IS yet - connecting...", false, true);
        _wantOpen = true;
        return false;
    }
    String dest = destIn; dest.trim(); dest.toUpperCase();
    String body = text;
    String label;
    if (dest == "ANSRVR" && group.length()) {
        body = "CQ " + group + " " + text;
        label = "ANSRVR/" + group;
    } else {
        label = dest;
    }
    if (body.length() > 67) body = body.substring(0, 67);
    String id = String(_msgSeq++);
    if (_msgSeq > 99) _msgSeq = 1;
    String pkt = myCall() + ">APRS,TCPIP*::" + pad9(dest) + ":" + body + "{" + id;
    raw(pkt);
    Pending p; p.packet = pkt; p.id = id; p.lastMs = millis(); p.tries = 1; p.label = label;
    _pending.push_back(p);
    _activeConvo = (dest == "ANSRVR" && group.length()) ? group : dest;
    addMsg(myCall(), text + "  [.." + id + "]", true, false, _activeConvo);
    return true;
}
void AprsClient::handleLine(String line) {
    if (line.startsWith("#")) {
        if (line.indexOf("logresp") >= 0) {
            bool ok = line.indexOf("verified") >= 0 && line.indexOf("unverified") < 0;
            _loggedIn = true; // even unverified can receive; sends need verified
            addMsg("INTERmesh", ok ? "APRS-IS login verified as " + myCall() + ". Pick a group and say hello!"
                                   : "APRS-IS login UNVERIFIED (check callsign) - receive only.",
                   false, true);
            _dirty = true;
        }
        return;
    }
    // SRC>PATH::DEST     :body{id
    int gt = line.indexOf('>');
    int dd = line.indexOf("::");
    if (gt <= 0 || dd < 0) return; // positions/weather/etc: not chat, skip
    String src = line.substring(0, gt);
    String dest = line.substring(dd + 2, dd + 11); dest.trim(); dest.toUpperCase();
    String body = line.substring(dd + 12);
    String me = myCall(); me.toUpperCase();
    String myBase = me; int dash = myBase.indexOf('-'); if (dash > 0) myBase = myBase.substring(0, dash);
    bool forMe = (dest == me || dest == myBase || dest == "ANSRVR");
    if (!forMe) return;
    if (src == me) return;
    // ACK handling
    if (body.startsWith("ack")) {
        String id = body.substring(3); id.trim();
        for (size_t i = 0; i < _pending.size(); i++) {
            if (_pending[i].id == id) {
                addMsg("INTERmesh", "ACK from " + src + " - delivered to " + _pending[i].label + ".",
                       false, true);
                _pending.erase(_pending.begin() + i);
                break;
            }
        }
        return;
    }
    if (body.startsWith("rej")) {
        addMsg("INTERmesh", src + " rejected the message.", false, true);
        return;
    }
    // strip message id, send ACK back
    String msgId;
    int brace = body.lastIndexOf('{');
    if (brace >= 0 && brace > (int)body.length() - 6) {
        msgId = body.substring(brace + 1); msgId.trim();
        body = body.substring(0, brace);
    }
    addMsg(src, body, false, false, src == "ANSRVR" ? _activeConvo : src);
    if (msgId.length() && dest != "ANSRVR") {
        raw(myCall() + ">APRS,TCPIP*::" + pad9(src) + ":ack" + msgId);
    }
}
void AprsClient::maybeBeacon() {
    if (!_loggedIn || !_cfg || !_cfg->aprsBeacon) return; // OFF by default
    if (!_gpsFix) return;
    if (millis() - _lastBeaconMs < 600000) return; // 10 min
    _lastBeaconMs = millis();
    double la = fabs(_lat), lo = fabs(_lon);
    int laD = (int)la, loD = (int)lo;
    double laM = (la - laD) * 60.0, loM = (lo - loD) * 60.0;
    char buf[96];
    snprintf(buf, sizeof(buf), "%s>APRS,TCPIP*:!%02d%05.2f%c/%03d%05.2f%c>INTERmesh T-Deck",
             myCall().c_str(), laD, laM, _lat >= 0 ? 'N' : 'S',
             loD, loM, _lon >= 0 ? 'E' : 'W');
    raw(String(buf));
    addMsg("INTERmesh", "Position beacon sent (opt-in).", false, true);
}
void AprsClient::poll() {
    if (!_wantOpen) return;
    if (!_sock) {
        if (millis() < _nextRetryMs) return;
        if (!tryConnect()) { _nextRetryMs = millis() + 15000; _dirty = true; }
        return;
    }
    Client* s = asClient(_sock);
    if (!s->connected()) { dropSocket("connection lost"); _nextRetryMs = millis() + 10000; return; }
    int budget = 4096;
    while (s->available() && budget-- > 0) {
        char c = (char)s->read();
        if (c == '\n') {
            String line = _rxBuf; _rxBuf = ""; line.trim();
            if (line.length()) handleLine(line);
        } else if (c != '\r') {
            if (_rxBuf.length() < 512) _rxBuf += c;
        }
    }
    // ACK/retry: resend unacked every 30 s, give up after 4 tries
    for (size_t i = 0; i < _pending.size();) {
        Pending& p = _pending[i];
        if (millis() - p.lastMs > 30000) {
            if (p.tries >= 4) {
                addMsg("INTERmesh", "No ACK for message to " + p.label +
                                    " (may still have been heard).", false, true);
                _pending.erase(_pending.begin() + i);
                continue;
            }
            p.tries++; p.lastMs = millis();
            raw(p.packet);
            addMsg("INTERmesh", "Retrying message to " + p.label + " (" + String(p.tries) + "/4)...",
                   false, true);
        }
        i++;
    }
    maybeBeacon();
}
