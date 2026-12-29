#include "fs_storage.h"
#include "startup_sound.h"
#include <SD.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>

static StorageStatus gFsStatus;

static bool tryMountLittleFS() {
    // Launcher may create a data partition labeled "littlefs" or "spiffs".
    // Probe safely BEFORE calling LittleFS.begin so we never panic/reboot-loop.
    const char* labels[] = { "littlefs", "spiffs" };
    for (const char* lbl : labels) {
        const esp_partition_t* part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, lbl);
        if (part) {
            if (LittleFS.begin(true, "/littlefs", 8, lbl)) {
                gFsStatus.littleFsMounted = true;
                gFsStatus.lfsTotalKB = (uint32_t)(LittleFS.totalBytes() / 1024);
                gFsStatus.lfsUsedKB  = (uint32_t)(LittleFS.usedBytes() / 1024);
                return true;
            }
        }
    }
    return false;
}

void fsInit(bool sdAlreadyMounted) {
    // Identify active OTA partition (useful to confirm Launcher boot slot)
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running) {
        gFsStatus.runningPart = String(running->label);
    }

    gFsStatus.sdMounted = sdAlreadyMounted;
    if (gFsStatus.sdMounted) {
        gFsStatus.sdTotalMB = (uint32_t)(SD.totalBytes() / (1024ULL * 1024ULL));
        gFsStatus.sdUsedMB  = (uint32_t)(SD.usedBytes() / (1024ULL * 1024ULL));
        if (!SD.exists(INTERMESH_SD_DIR)) {
            SD.mkdir(INTERMESH_SD_DIR);
        }
    }

    tryMountLittleFS();
    if (gFsStatus.littleFsMounted && !LittleFS.exists(INTERMESH_LFS_DIR)) {
        LittleFS.mkdir(INTERMESH_LFS_DIR);
    }

    if (gFsStatus.sdMounted && gFsStatus.littleFsMounted) {
        gFsStatus.activeLabel = "SD + LittleFS";
    } else if (gFsStatus.sdMounted) {
        gFsStatus.activeLabel = "SD (/INTERmesh)";
    } else if (gFsStatus.littleFsMounted) {
        gFsStatus.activeLabel = "LittleFS";
    } else {
        gFsStatus.activeLabel = "NVS Only";
    }
}

const StorageStatus& fsGetStatus() {
    return gFsStatus;
}

static bool parseJsonFile(File& f, AppConfig& cfg) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, f);
    if (err) return false;
    // Non-empty only: a starter/blank config.json on SD (wifiSsid:"") must
    // NEVER wipe credentials saved in NVS - that booted straight to
    // NoWiFi/TCP:-- despite a saved hotspot (Dec 28 photos).
    if (doc["nodeName"].is<const char*>() && doc["nodeName"].as<String>().length())
        cfg.nodeName = doc["nodeName"].as<String>();
    if (doc["wifiSsid"].is<const char*>() && doc["wifiSsid"].as<String>().length()) {
        cfg.wifiSsid = doc["wifiSsid"].as<String>();
        if (doc["wifiPass"].is<const char*>()) cfg.wifiPass = doc["wifiPass"].as<String>();
    }
    if (doc["tcpHost"].is<const char*>() && doc["tcpHost"].as<String>().length())
        cfg.tcpHost = doc["tcpHost"].as<String>();
    if (doc["tcpPort"].is<uint16_t>())         cfg.tcpPort        = doc["tcpPort"].as<uint16_t>();
    if (doc["localTcpServer"].is<bool>())      cfg.localTcpServer = doc["localTcpServer"].as<bool>();
    // blePeerEnabled intentionally NOT loaded from JSON: NVS opt-in is
    // authoritative. A stale SD config.json with true re-enabled BLE after
    // crash auto-disable and re-armed the stage-8 bootloop (Dec 28).
    if (doc["audioMuted"].is<bool>())          cfg.audioMuted     = doc["audioMuted"].as<bool>();
    if (doc["brightness"].is<uint8_t>())       cfg.brightness     = doc["brightness"].as<uint8_t>();
    if (doc["setupDone"].is<bool>())           cfg.setupDone      = cfg.setupDone || doc["setupDone"].as<bool>();
    if (doc["shareCityLoc"].is<bool>())        cfg.shareCityLoc   = doc["shareCityLoc"].as<bool>();
    if (doc["autoSwitchActive"].is<bool>())    cfg.autoSwitchActive = doc["autoSwitchActive"].as<bool>();
    if (doc["ircNick"].is<const char*>() && doc["ircNick"].as<String>().length()) cfg.ircNick = doc["ircNick"].as<String>();
    if (doc["ircChannel"].is<const char*>() && doc["ircChannel"].as<String>().length()) cfg.ircChannel = doc["ircChannel"].as<String>();
    if (doc["aprsCall"].is<const char*>() && doc["aprsCall"].as<String>().length()) cfg.aprsCall = doc["aprsCall"].as<String>();
    if (doc["aprsSsid"].is<uint8_t>()) cfg.aprsSsid = doc["aprsSsid"].as<uint8_t>();
    if (doc["aprsBeacon"].is<bool>()) cfg.aprsBeacon = doc["aprsBeacon"].as<bool>();
    return true;
}

static bool writeJsonFile(File& f, const AppConfig& cfg) {
    JsonDocument doc;
    doc["nodeName"]       = cfg.nodeName;
    doc["wifiSsid"]       = cfg.wifiSsid;
    doc["wifiPass"]       = cfg.wifiPass;
    doc["tcpHost"]        = cfg.tcpHost;
    doc["tcpPort"]        = cfg.tcpPort;
    doc["localTcpServer"] = cfg.localTcpServer;
    doc["blePeerEnabled"] = cfg.blePeerEnabled;
    doc["audioMuted"]     = cfg.audioMuted;
    doc["brightness"]     = cfg.brightness;
    doc["setupDone"]      = cfg.setupDone;
    doc["shareCityLoc"]   = cfg.shareCityLoc;
    doc["autoSwitchActive"] = cfg.autoSwitchActive;
    doc["ircNick"] = cfg.ircNick;
    doc["ircChannel"] = cfg.ircChannel;
    doc["aprsCall"] = cfg.aprsCall;
    doc["aprsSsid"] = cfg.aprsSsid;
    doc["aprsBeacon"] = cfg.aprsBeacon;
    return serializeJsonPretty(doc, f) > 0;
}

bool fsLoadConfigJson(AppConfig& cfg) {
    if (gFsStatus.sdMounted && SD.exists(INTERMESH_SD_CFG)) {
        File f = SD.open(INTERMESH_SD_CFG, FILE_READ);
        if (f) {
            bool ok = parseJsonFile(f, cfg);
            f.close();
            if (ok) return true;
        }
    }
    if (gFsStatus.littleFsMounted && LittleFS.exists(INTERMESH_LFS_CFG)) {
        File f = LittleFS.open(INTERMESH_LFS_CFG, FILE_READ);
        if (f) {
            bool ok = parseJsonFile(f, cfg);
            f.close();
            if (ok) return true;
        }
    }
    return false;
}

bool fsSaveConfigJson(const AppConfig& cfg) {
    bool anyOk = false;
    if (gFsStatus.sdMounted) {
        if (!SD.exists(INTERMESH_SD_DIR)) SD.mkdir(INTERMESH_SD_DIR);
        File f = SD.open(INTERMESH_SD_CFG, FILE_WRITE);
        if (f) {
            anyOk |= writeJsonFile(f, cfg);
            f.close();
        }
    }
    if (gFsStatus.littleFsMounted) {
        if (!LittleFS.exists(INTERMESH_LFS_DIR)) LittleFS.mkdir(INTERMESH_LFS_DIR);
        File f = LittleFS.open(INTERMESH_LFS_CFG, FILE_WRITE);
        if (f) {
            anyOk |= writeJsonFile(f, cfg);
            f.close();
        }
    }
    return anyOk;
}

void fsEnsureDefaultAssets(const AppConfig& cfg) {
    fsEnsureIrcChannels();
    // Export editable config.json and default startup.mp3 to SD (for Launcher WUI)
    if (gFsStatus.sdMounted) {
        if (!SD.exists(INTERMESH_SD_DIR)) SD.mkdir(INTERMESH_SD_DIR);
        if (!SD.exists(INTERMESH_SD_CFG)) {
            File f = SD.open(INTERMESH_SD_CFG, FILE_WRITE);
            if (f) {
                writeJsonFile(f, cfg);
                f.close();
            }
        }
        if (!SD.exists(INTERMESH_SD_SOUND)) {
            File f = SD.open(INTERMESH_SD_SOUND, FILE_WRITE);
            if (f) {
                f.write(STARTUP_SOUND_MP3, STARTUP_SOUND_MP3_LEN);
                f.close();
            }
        }
    }
}

bool fsLoadWeatherCache(String& outJson) {
    if (gFsStatus.sdMounted && SD.exists(INTERMESH_SD_WEATHER)) {
        File f = SD.open(INTERMESH_SD_WEATHER, FILE_READ);
        if (f) { outJson = f.readString(); f.close(); if (outJson.length()) return true; }
    }
    if (gFsStatus.littleFsMounted && LittleFS.exists(INTERMESH_LFS_WEATHER)) {
        File f = LittleFS.open(INTERMESH_LFS_WEATHER, FILE_READ);
        if (f) { outJson = f.readString(); f.close(); if (outJson.length()) return true; }
    }
    return false;
}

bool fsSaveWeatherCache(const String& json) {
    bool anyOk = false;
    if (gFsStatus.sdMounted) {
        if (!SD.exists(INTERMESH_SD_DIR)) SD.mkdir(INTERMESH_SD_DIR);
        File f = SD.open(INTERMESH_SD_WEATHER, FILE_WRITE);
        if (f) { anyOk |= f.print(json) > 0; f.close(); }
    }
    if (gFsStatus.littleFsMounted) {
        if (!LittleFS.exists(INTERMESH_LFS_DIR)) LittleFS.mkdir(INTERMESH_LFS_DIR);
        File f = LittleFS.open(INTERMESH_LFS_WEATHER, FILE_WRITE);
        if (f) { anyOk |= f.print(json) > 0; f.close(); }
    }
    return anyOk;
}

bool fsLoadContactsJson(String& outJson) {
    if (gFsStatus.sdMounted && SD.exists(INTERMESH_SD_CONTACTS)) {
        File f = SD.open(INTERMESH_SD_CONTACTS, FILE_READ);
        if (f) { outJson = f.readString(); f.close(); if (outJson.length()) return true; }
    }
    if (gFsStatus.littleFsMounted && LittleFS.exists(INTERMESH_LFS_CONTACTS)) {
        File f = LittleFS.open(INTERMESH_LFS_CONTACTS, FILE_READ);
        if (f) { outJson = f.readString(); f.close(); if (outJson.length()) return true; }
    }
    return false;
}

bool fsSaveContactsJson(const String& json) {
    bool anyOk = false;
    if (gFsStatus.sdMounted) {
        if (!SD.exists(INTERMESH_SD_DIR)) SD.mkdir(INTERMESH_SD_DIR);
        File f = SD.open(INTERMESH_SD_CONTACTS, FILE_WRITE);
        if (f) { anyOk |= f.print(json) > 0; f.close(); }
    }
    if (gFsStatus.littleFsMounted) {
        if (!LittleFS.exists(INTERMESH_LFS_DIR)) LittleFS.mkdir(INTERMESH_LFS_DIR);
        File f = LittleFS.open(INTERMESH_LFS_CONTACTS, FILE_WRITE);
        if (f) { anyOk |= f.print(json) > 0; f.close(); }
    }
    return anyOk;
}

void fsAppendChatLog(const String& sender, const String& peerHash, const String& body, bool outgoing) {
    String line = String("[") + String(millis() / 1000) + "s] " +
                  (outgoing ? "OUT " : "IN  ") + sender + " (" + peerHash.substring(0, 8) + "): " + body + "\n";

    if (gFsStatus.sdMounted) {
        File f = SD.open(INTERMESH_SD_CHATLOG, FILE_APPEND);
        if (f) {
            f.print(line);
            f.close();
            return;
        }
    }
    if (gFsStatus.littleFsMounted) {
        File f = LittleFS.open(INTERMESH_LFS_CHATLOG, FILE_APPEND);
        if (f) {
            f.print(line);
            f.close();
        }
    }
}

bool fsHasSdStartupMp3() {
    return gFsStatus.sdMounted && SD.exists(INTERMESH_SD_SOUND);
}

bool fsHasLfsStartupMp3() {
    return gFsStatus.littleFsMounted && LittleFS.exists(INTERMESH_LFS_SOUND);
}

void fsRebootToLauncher() {
    // bmorcelli/Launcher typically resides in app0/ota_0 or factory partition.
    // Find a valid Launcher app partition other than our current running slot if available.
    const esp_partition_t* running = esp_ota_get_running_partition();
    const esp_partition_t* target  = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);

    if (!target || target == running) {
        const esp_partition_t* ota0 = esp_partition_find_first(
            ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);
        if (ota0 && ota0 != running) {
            target = ota0;
        }
    }
    if (target && target != running) {
        esp_ota_set_boot_partition(target);
    }
    delay(150);
    esp_restart();
}

// ---- IRC/APRS scrollback + curated IRC channel list (SD-editable) ----
void fsAppendNamedLog(const char* sdPath, const char* lfsPath, const String& line) {
    if (gFsStatus.sdMounted) {
        File f = SD.open(sdPath, FILE_APPEND);
        if (f) { f.print(line); f.print("\n"); f.close(); return; }
    }
    if (gFsStatus.littleFsMounted) {
        File f = LittleFS.open(lfsPath, FILE_APPEND);
        if (f) { f.print(line); f.print("\n"); f.close(); }
    }
}

// Bundled curated Libera channel list (ham/tech/general). Written to SD
// /INTERmesh/irc_channels.json on first boot; user edits win after that.
static const char* DEFAULT_IRC_CHANNELS_JSON = R"JSON({
 "network": "irc.libera.chat",
 "note": "Edit this file on SD to add/remove channels. GUI search reads it. name/category/topic per channel.",
 "channels": [
  {
   "name": "#hamradio",
   "category": "ham",
   "topic": "Amateur radio general (biggest ham room)"
  },
  {
   "name": "#hamradio-social",
   "category": "ham",
   "topic": "Ham social chat"
  },
  {
   "name": "#hamradio-offtopic",
   "category": "ham",
   "topic": "Ham off-topic"
  },
  {
   "name": "#amateurradio",
   "category": "ham",
   "topic": "Amateur radio"
  },
  {
   "name": "#sota",
   "category": "ham",
   "topic": "Summits on the Air"
  },
  {
   "name": "#pota",
   "category": "ham",
   "topic": "Parks on the Air"
  },
  {
   "name": "#aprs",
   "category": "ham",
   "topic": "APRS packet radio"
  },
  {
   "name": "#meshcore",
   "category": "ham",
   "topic": "MeshCore LoRa mesh"
  },
  {
   "name": "#meshtastic",
   "category": "ham",
   "topic": "Meshtastic LoRa mesh"
  },
  {
   "name": "#reticulum",
   "category": "ham",
   "topic": "Reticulum network"
  },
  {
   "name": "#lora",
   "category": "ham",
   "topic": "LoRa radio"
  },
  {
   "name": "#sdr",
   "category": "ham",
   "topic": "Software defined radio"
  },
  {
   "name": "#gnuradio",
   "category": "ham",
   "topic": "GNU Radio"
  },
  {
   "name": "#shortwave",
   "category": "ham",
   "topic": "Shortwave listening"
  },
  {
   "name": "#scanner",
   "category": "ham",
   "topic": "Radio scanners"
  },
  {
   "name": "#cb",
   "category": "ham",
   "topic": "Citizens band radio"
  },
  {
   "name": "#gmrs",
   "category": "ham",
   "topic": "GMRS radio"
  },
  {
   "name": "#qrp",
   "category": "ham",
   "topic": "Low power ham radio"
  },
  {
   "name": "#cw",
   "category": "ham",
   "topic": "Morse code"
  },
  {
   "name": "#ft8",
   "category": "ham",
   "topic": "FT8 digital mode"
  },
  {
   "name": "#satellite",
   "category": "ham",
   "topic": "Amateur satellites"
  },
  {
   "name": "#emcomm",
   "category": "ham",
   "topic": "Emergency communications"
  },
  {
   "name": "#ares",
   "category": "ham",
   "topic": "ARES"
  },
  {
   "name": "#skywarn",
   "category": "ham",
   "topic": "Severe weather spotters"
  },
  {
   "name": "#wx",
   "category": "ham",
   "topic": "Weather"
  },
  {
   "name": "#linux",
   "category": "tech",
   "topic": "Linux general (huge)"
  },
  {
   "name": "#archlinux",
   "category": "tech",
   "topic": "Arch Linux"
  },
  {
   "name": "#debian",
   "category": "tech",
   "topic": "Debian"
  },
  {
   "name": "#ubuntu",
   "category": "tech",
   "topic": "Ubuntu"
  },
  {
   "name": "#fedora",
   "category": "tech",
   "topic": "Fedora"
  },
  {
   "name": "#raspberrypi",
   "category": "tech",
   "topic": "Raspberry Pi"
  },
  {
   "name": "#arduino",
   "category": "tech",
   "topic": "Arduino"
  },
  {
   "name": "#esp32",
   "category": "tech",
   "topic": "ESP32 microcontrollers"
  },
  {
   "name": "#electronics",
   "category": "tech",
   "topic": "Electronics"
  },
  {
   "name": "#python",
   "category": "tech",
   "topic": "Python programming"
  },
  {
   "name": "#rust",
   "category": "tech",
   "topic": "Rust programming"
  },
  {
   "name": "#c",
   "category": "tech",
   "topic": "C programming"
  },
  {
   "name": "#cplusplus",
   "category": "tech",
   "topic": "C++ programming"
  },
  {
   "name": "#javascript",
   "category": "tech",
   "topic": "JavaScript"
  },
  {
   "name": "#networking",
   "category": "tech",
   "topic": "Networking"
  },
  {
   "name": "#selfhosted",
   "category": "tech",
   "topic": "Self-hosting services"
  },
  {
   "name": "#homelab",
   "category": "tech",
   "topic": "Home lab"
  },
  {
   "name": "#retrocomputing",
   "category": "tech",
   "topic": "Retro computing"
  },
  {
   "name": "#vintagecomputing",
   "category": "tech",
   "topic": "Vintage computers"
  },
  {
   "name": "#macintosh",
   "category": "tech",
   "topic": "Classic Macintosh"
  },
  {
   "name": "#amiga",
   "category": "tech",
   "topic": "Amiga"
  },
  {
   "name": "#commodore",
   "category": "tech",
   "topic": "Commodore"
  },
  {
   "name": "#security",
   "category": "tech",
   "topic": "Computer security"
  },
  {
   "name": "#privacy",
   "category": "tech",
   "topic": "Privacy"
  },
  {
   "name": "#openstreetmap",
   "category": "tech",
   "topic": "OpenStreetMap"
  },
  {
   "name": "#wikipedia",
   "category": "tech",
   "topic": "Wikipedia"
  },
  {
   "name": "#libera",
   "category": "tech",
   "topic": "Libera.Chat network help"
  },
  {
   "name": "#irchelp",
   "category": "tech",
   "topic": "IRC help"
  },
  {
   "name": "#libera-social",
   "category": "general",
   "topic": "Libera social"
  },
  {
   "name": "#chat",
   "category": "general",
   "topic": "General chat"
  },
  {
   "name": "#casual",
   "category": "general",
   "topic": "Casual conversation"
  },
  {
   "name": "#books",
   "category": "general",
   "topic": "Books"
  },
  {
   "name": "#music",
   "category": "general",
   "topic": "Music"
  },
  {
   "name": "#movies",
   "category": "general",
   "topic": "Movies"
  },
  {
   "name": "#gaming",
   "category": "general",
   "topic": "Gaming"
  },
  {
   "name": "#cars",
   "category": "general",
   "topic": "Cars"
  },
  {
   "name": "#automotive",
   "category": "general",
   "topic": "Automotive"
  },
  {
   "name": "#trains",
   "category": "general",
   "topic": "Trains / railfan"
  },
  {
   "name": "#aviation",
   "category": "general",
   "topic": "Aviation"
  },
  {
   "name": "#camping",
   "category": "general",
   "topic": "Camping / outdoors"
  },
  {
   "name": "#hiking",
   "category": "general",
   "topic": "Hiking"
  },
  {
   "name": "#fishing",
   "category": "general",
   "topic": "Fishing"
  },
  {
   "name": "#cooking",
   "category": "general",
   "topic": "Cooking"
  },
  {
   "name": "#coffee",
   "category": "general",
   "topic": "Coffee"
  },
  {
   "name": "#photography",
   "category": "general",
   "topic": "Photography"
  },
  {
   "name": "#astronomy",
   "category": "general",
   "topic": "Astronomy"
  },
  {
   "name": "#space",
   "category": "general",
   "topic": "Space"
  },
  {
   "name": "#science",
   "category": "general",
   "topic": "Science"
  },
  {
   "name": "#history",
   "category": "general",
   "topic": "History"
  },
  {
   "name": "#geography",
   "category": "general",
   "topic": "Geography"
  },
  {
   "name": "#languages",
   "category": "general",
   "topic": "Languages"
  },
  {
   "name": "#ukrainian",
   "category": "general",
   "topic": "Ukrainian language"
  },
  {
   "name": "#russian",
   "category": "general",
   "topic": "Russian language"
  },
  {
   "name": "#nebraska",
   "category": "general",
   "topic": "Nebraska"
  },
  {
   "name": "#midwest",
   "category": "general",
   "topic": "Midwest USA"
  },
  {
   "name": "#usa",
   "category": "general",
   "topic": "USA"
  },
  {
   "name": "#canada",
   "category": "general",
   "topic": "Canada"
  },
  {
   "name": "#europe",
   "category": "general",
   "topic": "Europe"
  },
  {
   "name": "#travel",
   "category": "general",
   "topic": "Travel"
  },
  {
   "name": "#weather",
   "category": "general",
   "topic": "Weather chat"
  },
  {
   "name": "#news",
   "category": "general",
   "topic": "News discussion"
  },
  {
   "name": "#sports",
   "category": "general",
   "topic": "Sports"
  },
  {
   "name": "#football",
   "category": "general",
   "topic": "Football"
  },
  {
   "name": "#baseball",
   "category": "general",
   "topic": "Baseball"
  }
 ]
})JSON";

void fsEnsureIrcChannels() {
    if (gFsStatus.sdMounted && !SD.exists(INTERMESH_SD_IRCCHANS)) {
        if (!SD.exists(INTERMESH_SD_DIR)) SD.mkdir(INTERMESH_SD_DIR);
        File f = SD.open(INTERMESH_SD_IRCCHANS, FILE_WRITE);
        if (f) { f.print(DEFAULT_IRC_CHANNELS_JSON); f.close(); }
    }
    if (gFsStatus.littleFsMounted && !LittleFS.exists(INTERMESH_LFS_IRCCHANS)) {
        File f = LittleFS.open(INTERMESH_LFS_IRCCHANS, FILE_WRITE);
        if (f) { f.print(DEFAULT_IRC_CHANNELS_JSON); f.close(); }
    }
}
bool fsLoadIrcChannels(String& outJson) {
    fsEnsureIrcChannels();
    if (gFsStatus.sdMounted && SD.exists(INTERMESH_SD_IRCCHANS)) {
        File f = SD.open(INTERMESH_SD_IRCCHANS, FILE_READ);
        if (f) { outJson = f.readString(); f.close(); if (outJson.length()) return true; }
    }
    if (gFsStatus.littleFsMounted && LittleFS.exists(INTERMESH_LFS_IRCCHANS)) {
        File f = LittleFS.open(INTERMESH_LFS_IRCCHANS, FILE_READ);
        if (f) { outJson = f.readString(); f.close(); if (outJson.length()) return true; }
    }
    outJson = DEFAULT_IRC_CHANNELS_JSON; // no storage: bundled list still works
    return true;
}
