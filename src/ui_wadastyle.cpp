#include "ui_wadastyle.h"
#include "boot_logo.h"
#include "fs_storage.h"
#include "internet_chat.h"
#include <ArduinoJson.h>
#include <lvgl.h>
#include <esp_heap_caps.h>
#include <time.h>
#include <esp_task_wdt.h>
#include <math.h>
#include <utility>

extern bool gIntermeshSafeMode;
// LVGL heap lives in PSRAM: internal RAM is already claimed by WiFi+BLE+
// NimBLE before UI builds hundreds of objects; malloc()->internal exhaustion
// + LV_ASSERT_MALLOC was a prime bootloop suspect after the glass revision.
extern "C" void* lv_mem_psram_alloc(size_t n){
    // PSRAM only: never fall back to internal RAM (starves BLE/WiFi).
    return heap_caps_malloc(n? n:1, MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
}
extern "C" void lv_mem_psram_free(void* p){ if(p) heap_caps_free(p); }
extern "C" void* lv_mem_psram_realloc(void* p,size_t n){
    if(!p) return lv_mem_psram_alloc(n);
    return heap_caps_realloc(p,n? n:1,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
}
static void bootYield(){ esp_task_wdt_reset(); yield(); }

// =============================================================================
// INTERmesh WadaMesh-Inspired LVGL 8.4 UI (Touch + Trackball + QWERTY)
// Color Palette matched to the INTERmesh Logo (#1A162C Indigo + #4FF6FB Cyan)
// =============================================================================

static AppConfig* gCfg = nullptr;
static String activePeerHash  = "public";
static String activePeerLabel = "Public channel";

// INTERmesh Brand Palette
// Windows Phone 8 Metro: black background, flat accent tiles, white text,
// square corners, no glass/borders/shadows (also far less UI memory).
static const lv_color_t COL_BG       = lv_color_hex(0x000000);
static const lv_color_t COL_SURFACE  = lv_color_hex(0x1F1F1F);
static const lv_color_t COL_BORDER   = lv_color_hex(0x333333);
static const lv_color_t COL_ACCENT   = lv_color_hex(0x1BA1E2); // WP blue
static const lv_color_t COL_OK       = lv_color_hex(0x60A917); // WP green
static const lv_color_t COL_WARN     = lv_color_hex(0xFA6800); // WP orange
static const lv_color_t COL_AMBER    = lv_color_hex(0xFFB000); // safe-mode amber
static const lv_color_t COL_DANGER   = lv_color_hex(0xE51400); // WP red
static const lv_color_t COL_MUTED    = lv_color_hex(0xA6A6A6);
static const lv_color_t COL_TEXT     = lv_color_hex(0xFFFFFF);
static const lv_color_t COL_BUB_OUT  = lv_color_hex(0x1BA1E2);
static const lv_color_t COL_BUB_IN   = lv_color_hex(0x2B2B2B);
static const lv_color_t TILE_TEAL    = lv_color_hex(0x00ABA9);
static const lv_color_t TILE_MAGENTA = lv_color_hex(0xD80073);
static const lv_color_t TILE_PURPLE  = lv_color_hex(0x6A00FF);
static const lv_color_t TILE_LIME    = lv_color_hex(0xA4C400);
static const lv_color_t TILE_COBALT  = lv_color_hex(0x0050EF);

// Embedded 18x18 INTERmesh top-bar emblem image descriptor
static const lv_img_dsc_t IMG_INTERMESH_MINI = {
    .header = {
        .cf = LV_IMG_CF_TRUE_COLOR,
        .always_zero = 0,
        .reserved = 0,
        .w = ICON_INTERMESH_W,
        .h = ICON_INTERMESH_H,
    },
    .data_size = ICON_INTERMESH_W * ICON_INTERMESH_H * 2,
    .data = (const uint8_t*)ICON_INTERMESH_LVGL,
};

// LVGL Display & Input Drivers
static lv_disp_draw_buf_t drawBuf;
static lv_color_t*        buf1 = nullptr;
static lv_group_t*        navGroup = nullptr;

// Top Bar Widgets
static lv_obj_t* lblWifi    = nullptr;
static lv_obj_t* lblTcp     = nullptr;
static lv_obj_t* lblBle     = nullptr;
static lv_obj_t* lblGps     = nullptr;
static lv_obj_t* lblBat     = nullptr;
static lv_obj_t* batFill    = nullptr;

// Tabs
static lv_obj_t* tabview    = nullptr;

// Minimal Metro "flip" when opening an app from a home tile / app list.
// One short LVGL transform animation on the tapped tile only: uniform zoom
// dips while it tilts a few degrees, then the tab switches. No persistent
// buffers or objects are allocated; LVGL may use a temporary PSRAM layer
// only while the transform is active. Skipped entirely when heap is low.
static lv_obj_t* flipSrc = nullptr;
static uint32_t  flipTab = 0;
static bool      flipBusy = false;
static void flipReset(lv_obj_t* o) {
    if (!o) return;
    lv_obj_set_style_transform_angle(o, 0, 0);
    lv_obj_set_style_transform_zoom(o, 256, 0);
}
static void flipExec(void* var, int32_t v) {
    lv_obj_t* o = (lv_obj_t*)var;
    float squeeze = sinf(3.14159265f * (float)v / 1000.0f); // 0 -> 1 -> 0
    lv_obj_set_style_transform_zoom(o, (lv_coord_t)(256.0f - 72.0f * squeeze), 0);
    lv_obj_set_style_transform_angle(o, (lv_coord_t)(-140.0f * squeeze), 0); // -14 deg peak
}
static void flipReady(lv_anim_t* a) {
    (void)a;
    flipReset(flipSrc);
    flipSrc = nullptr;
    flipBusy = false;
    if (tabview) lv_tabview_set_act(tabview, flipTab, LV_ANIM_OFF);
}
static void flipOpenTab(lv_obj_t* src, uint32_t tab) {
    if (!tabview) return;
    bool heapLow = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 70000 ||
                   heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 32000 ||
                   heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < 262144;
    if (!src || heapLow || flipBusy) {
        if (flipBusy) { lv_anim_del(flipSrc, flipExec); flipReset(flipSrc); flipBusy = false; flipSrc = nullptr; }
        lv_tabview_set_act(tabview, tab, LV_ANIM_ON);
        return;
    }
    flipSrc = src;
    flipTab = tab;
    flipBusy = true;
    lv_obj_set_style_transform_pivot_x(src, lv_obj_get_width(src) / 2, 0);
    lv_obj_set_style_transform_pivot_y(src, lv_obj_get_height(src) / 2, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, src);
    lv_anim_set_values(&a, 0, 1000);
    lv_anim_set_time(&a, 250);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_set_exec_cb(&a, flipExec);
    lv_anim_set_ready_cb(&a, flipReady);
    lv_anim_start(&a);
}
static lv_obj_t* chatList   = nullptr;
static lv_obj_t* chatHeader = nullptr;
static lv_obj_t* chatInput  = nullptr;
static lv_obj_t* peerList   = nullptr;

// Radio / Hardware / FS Diagnostics Labels
static lv_obj_t* lblRadioWifi = nullptr;
static lv_obj_t* lblRadioTcp  = nullptr;
static lv_obj_t* lblRadioBle  = nullptr;
static lv_obj_t* lblRadioGps  = nullptr;
static lv_obj_t* lblRadioFs   = nullptr;
static lv_obj_t* lblRadioHw   = nullptr;
static lv_obj_t* swBle        = nullptr;
static lv_obj_t* bleTileObj   = nullptr; // Metro app-list Bluetooth tile
static lv_obj_t* lblBleTile   = nullptr;
static lv_obj_t* swMute       = nullptr;

// Setup Widgets
static lv_obj_t* taName = nullptr;
static lv_obj_t* taSsid = nullptr;
static lv_obj_t* taPass = nullptr;
static lv_obj_t* taHost = nullptr;
static lv_obj_t* taPort = nullptr;
static lv_obj_t* lblToast = nullptr;
static lv_obj_t* wifiList = nullptr;
static lv_obj_t* lblWifiScan = nullptr;
static uint32_t  toastUntilMs = 0;
static lv_obj_t* lblHomePublic = nullptr;
static lv_obj_t* lblHomeUnread = nullptr;
static lv_obj_t* lblHomeClock = nullptr;
static lv_obj_t* lblHomeDate = nullptr;
static lv_obj_t* lblHomeWeather = nullptr;
static lv_obj_t* lblHomeNear = nullptr;
static lv_obj_t* tilePublic = nullptr;   // live tiles: light up on activity,
static lv_obj_t* tileMessages = nullptr; // no flip/animation (low memory)
static lv_obj_t* tileClock = nullptr;
static lv_obj_t* tileWeather = nullptr;
static lv_obj_t* tileNearest = nullptr;
static lv_obj_t* badgeChatNav = nullptr;  // red dot on Metro home icon
static lv_obj_t* metroSquares[4] = {nullptr}; // four-square Metro icon
static lv_obj_t* badgeChanPage = nullptr; // red dot on Channels page header
static lv_obj_t* lblBadgeChatNav = nullptr;
static lv_obj_t* lblBadgeChanPage = nullptr;
static lv_obj_t* flashChanPage = nullptr; // flashing # on Channels page header
static lv_obj_t* lblSendBtn = nullptr;
static lv_obj_t* btnSendObj = nullptr;
static lv_obj_t* lblCharCount = nullptr;
static lv_obj_t* btnDiscObj = nullptr;
static lv_obj_t* lblDiscBtn = nullptr;
static lv_obj_t* btnNextObj = nullptr;   // Next hub, beside Disconnect
static lv_obj_t* lblChatActivity = nullptr;
static String lastChatAct = "\x01"; // activity label cache
static lv_obj_t* chanListObj = nullptr;
static lv_obj_t* ddNode = nullptr; // Reticulum node/server dropdown
static lv_obj_t* lblNodeStatus = nullptr;
static lv_obj_t* lblWxDays[7] = {nullptr};
static lv_obj_t* wxIconCanvas = nullptr;
static lv_obj_t* overlayWizard = nullptr;
static lv_obj_t* overlayMap = nullptr;
static lv_obj_t* overlayConfirm = nullptr;
static lv_obj_t* overlayWx = nullptr;
static lv_obj_t* overlayContact = nullptr; // tap sender: Add/Message/Cancel
static lv_obj_t* lblContactName = nullptr;
static lv_obj_t* lblContactAddBtn = nullptr;
static lv_obj_t* contactList = nullptr;
static lv_obj_t* swAutoSwitch = nullptr;
// IRC + APRS-IS apps (tabs 8/9, lazy connect on open)
static lv_obj_t* lblIrcHeader=nullptr; static lv_obj_t* ircList=nullptr; static lv_obj_t* ircInput=nullptr;
static lv_obj_t* overlayIrcChans=nullptr; static lv_obj_t* ircChanList=nullptr; static lv_obj_t* taIrcSearch=nullptr;
static lv_obj_t* ircConvoRow=nullptr; static lv_obj_t* aprsConvoRow=nullptr;
static lv_obj_t* lblAprsHeader=nullptr; static lv_obj_t* aprsList=nullptr; static lv_obj_t* aprsInput=nullptr;
static lv_obj_t* taAprsDest=nullptr; static lv_obj_t* lblAprsCount=nullptr;
static String aprsGroup = "HOTG"; static bool aprsDmMode = false;
static lv_obj_t* taIrcNick=nullptr; static lv_obj_t* taIrcPass=nullptr;
static lv_obj_t* taAprsCall=nullptr; static lv_obj_t* taAprsSsid=nullptr; static lv_obj_t* swAprsBeacon=nullptr;
static void refreshIrc(); static void refreshAprs(); static void refreshIrcChanList();
static String emojiRender(String s);
static String pendContactName, pendContactDest, pendContactIdentity, pendContactNetwork;
static lv_obj_t* lblWxDetail = nullptr;
static lv_obj_t* lblMapInfo = nullptr;
static lv_obj_t* mapCanvas = nullptr;
static lv_obj_t* taWizName = nullptr;
static lv_obj_t* taWizSsid = nullptr;
static lv_obj_t* taWizPass = nullptr;
static lv_obj_t* swWizBle = nullptr;
static lv_obj_t* swWizLoc = nullptr;
static GpsStatus lastGps;
static bool wasJoined = false;

// ---- Display Flush Callback (LV_COLOR_16_SWAP=1 -> swap565_t) ----
static void lvFlushCb(lv_disp_drv_t* drv, const lv_area_t* area, lv_color_t* color_p) {
    uint32_t w = (area->x2 - area->x1 + 1);
    uint32_t h = (area->y2 - area->y1 + 1);
    tft.startWrite();
    tft.setAddrWindow(area->x1, area->y1, w, h);
    tft.writePixels((lgfx::swap565_t*)&color_p->full, w * h);
    tft.endWrite();
    lv_disp_flush_ready(drv);
}

static void lvTouchReadCb(lv_indev_drv_t* drv, lv_indev_data_t* data) {
    uint16_t tx = 0, ty = 0;
    if (tft.getTouch(&tx, &ty)) {
        data->state   = LV_INDEV_STATE_PR;
        data->point.x = tx;
        data->point.y = ty;
    } else {
        data->state = LV_INDEV_STATE_REL;
    }
}


// Visible Metro focus: thick white square outline on the focused tile/row.
static void applyMetroFocus(lv_obj_t* o) {
    lv_obj_set_style_border_color(o, lv_color_white(), LV_PART_MAIN | LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(o, 3, LV_PART_MAIN | LV_STATE_FOCUSED);
    lv_obj_set_style_border_opa(o, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_FOCUSED);
    lv_obj_set_style_outline_color(o, lv_color_black(), LV_PART_MAIN | LV_STATE_FOCUSED);
    lv_obj_set_style_outline_width(o, 1, LV_PART_MAIN | LV_STATE_FOCUSED);
    lv_obj_set_style_outline_pad(o, 0, LV_PART_MAIN | LV_STATE_FOCUSED);
}

static void lvTrackballReadCb(lv_indev_drv_t* drv, lv_indev_data_t* data) {
    TrackballDelta d = hwConsumeTrackball();
    data->enc_diff = d.steps; // up/down rolls focus over tiles/rows
    data->state    = d.clicked ? LV_INDEV_STATE_PR : LV_INDEV_STATE_REL; // click selects
    // Left/right roll: Home -> app drawer (right), drawer -> Home (left).
    static int16_t horizAcc = 0;
    if (d.horiz) {
        horizAcc += d.horiz;
        if (tabview && (horizAcc >= 3 || horizAcc <= -3)) {
            uint32_t cur = lv_tabview_get_tab_act(tabview);
            if (horizAcc >= 3 && cur == 0) lv_tabview_set_act(tabview, 6, LV_ANIM_ON);
            else if (horizAcc <= -3 && cur == 6) lv_tabview_set_act(tabview, 0, LV_ANIM_ON);
            horizAcc = 0;
        }
    }
}

static void lvKeyboardReadCb(lv_indev_drv_t* drv, lv_indev_data_t* data) {
    char c = hwPollKeyboard();
    if (c == 0) {
        data->state = LV_INDEV_STATE_REL;
        data->key   = 0;
        return;
    }
    data->state = LV_INDEV_STATE_PR;
    if (c == '\r' || c == '\n') {
        data->key = LV_KEY_ENTER;
    } else if (c == 0x08 || c == 0x7F) {
        data->key = LV_KEY_BACKSPACE;
    } else {
        data->key = (uint32_t)c;
    }
}

static lv_obj_t* makeCard(lv_obj_t* parent) {
    lv_obj_t* card = lv_obj_create(parent);
    lv_obj_set_width(card, lv_pct(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0); // flat Metro
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_radius(card, 0, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 6, 0);
    lv_obj_set_style_pad_row(card, 3, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    return card;
}

static lv_obj_t* makePill(lv_obj_t* parent, const char* txt, lv_color_t col, int width = 0) {
    lv_obj_t* lbl = lv_label_create(parent);
    lv_label_set_text(lbl, txt);
    lv_obj_set_style_text_color(lbl, col, 0);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_10, 0);
    if (width > 0) {
        lv_obj_set_width(lbl, width);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    }
    return lbl;
}

void uiToast(const char* text) {
    if (!lblToast) return;
    lv_label_set_text(lblToast, text);
    // Pill sized to text (capped), re-centered below the header row
    int w = (int)strlen(text) * 7 + 24;
    lv_obj_set_width(lblToast, w > 292 ? 292 : (w < 90 ? 90 : w));
    lv_obj_align(lblToast, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_clear_flag(lblToast, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(lblToast); // above chat list, below header row
    toastUntilMs = millis() + 2600;
}

// Chats header button state machine (user request Dec 28):
//  - public + joining/joined  -> red "Disconnect" (tap = confirmation)
//  - public + disconnected    -> green "Join" (tap = handshake-first rejoin)
//  - peer conversation        -> green "Join" (tap = back to public + join
//    if needed; LXMF peers have no session to disconnect from)
// Cached so uiTick can call it every loop without LVGL churn; it flips
// immediately on join/disconnect/peer-select, not on the 1 s status tick.
static void updateChatHeaderButton() {
    if (!btnDiscObj || !lblDiscBtn) return;
    bool pub = (activePeerHash == "public");
    bool connected = pub && (transport.rrcJoined() || transport.rrcWanted());
    static int lastState = -1; // 0 green Join, 1 red Disconnect + Next
    int state = connected ? 1 : 0;
    if (state == lastState) return;
    lastState = state;
    // Next only makes sense while in / joining the public room.
    if (btnNextObj) {
        if (connected) lv_obj_clear_flag(btnNextObj, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(btnNextObj, LV_OBJ_FLAG_HIDDEN);
    }
    if (connected) {
        lv_label_set_text(lblDiscBtn, "Disconnect");
        lv_obj_set_style_bg_color(btnDiscObj, COL_DANGER, 0);
        lv_obj_set_style_bg_opa(btnDiscObj, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(btnDiscObj, COL_DANGER, 0);
        lv_obj_set_style_text_color(lblDiscBtn, COL_TEXT, 0);
    } else {
        lv_label_set_text(lblDiscBtn, "Join");
        lv_obj_set_style_bg_color(btnDiscObj, COL_OK, 0);
        lv_obj_set_style_bg_opa(btnDiscObj, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(btnDiscObj, COL_OK, 0);
        lv_obj_set_style_text_color(lblDiscBtn, COL_BG, 0);
    }
    lv_obj_center(lblDiscBtn);
}


// Metro: plain black background. (Old mesh canvas cost 153KB PSRAM.)
static void drawMeshBackground(lv_obj_t* scr) {
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
}

// Weather icon: ONLY sun (day) or crescent moon (night) - a day/night
// indicator. No cloud/rain icons (user refinement Dec 28).
static void drawWxIcon(int code, bool isDay) {
    (void)code;
    if (!wxIconCanvas) return;
    static lv_color_t ibuf[30 * 30];
    lv_canvas_set_buffer(wxIconCanvas, ibuf, 30, 30, LV_IMG_CF_TRUE_COLOR);
    lv_canvas_fill_bg(wxIconCanvas, COL_SURFACE, LV_OPA_0);
    lv_draw_rect_dsc_t d; lv_draw_rect_dsc_init(&d); d.radius = LV_RADIUS_CIRCLE;
    if (isDay) {
        d.bg_color = lv_color_hex(0xFACC15); d.bg_opa = LV_OPA_COVER;
        lv_canvas_draw_rect(wxIconCanvas, 9, 9, 12, 12, &d);
        lv_draw_line_dsc_t ld; lv_draw_line_dsc_init(&ld);
        ld.color = lv_color_hex(0xFACC15); ld.width = 2;
        const int rays[8][4] = {{15,1,15,6},{15,24,15,29},{1,15,6,15},{24,15,29,15},
                                {5,5,8,8},{22,22,25,25},{25,5,22,8},{8,22,5,25}};
        for (auto& r : rays) {
            lv_point_t seg[2] = {{(lv_coord_t)r[0], (lv_coord_t)r[1]}, {(lv_coord_t)r[2], (lv_coord_t)r[3]}};
            lv_canvas_draw_line(wxIconCanvas, seg, 2, &ld);
        }
    } else {
        d.bg_color = lv_color_hex(0xE2E8F0); d.bg_opa = LV_OPA_COVER;
        lv_canvas_draw_rect(wxIconCanvas, 5, 4, 20, 20, &d);
        d.bg_color = TILE_TEAL;
        lv_canvas_draw_rect(wxIconCanvas, 13, 2, 18, 18, &d); // crescent cut (tile color)
    }
}
static const char* wxTag(int code, bool isDay) {
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82) || code >= 95) return "RAIN";
    if (code >= 71 && code <= 77) return "SNOW";
    if (code >= 2) return "CLD";
    return isDay ? "SUN" : "MOON";
}

// ---- Actions ----
static int chatCharLimit() {
    // Per-channel regulated limit: hub WELCOME body limit for #public,
    // LXMF single-frame content max (303) for direct peers.
    return activePeerHash == "public" ? transport.rrcBodyLimit() : 303;
}
static void sendCurrentChatMessage() {
    if (!chatInput) return;
    const char* raw = lv_textarea_get_text(chatInput);
    String body = raw ? String(raw) : String("");
    if (activePeerHash == "public" && !transport.rrcJoined()) {
        // Button reads "Send Handshake": handshake goes first, always.
        transport.rrcJoinPublic();
        if (body.length()) {
            transport.sendPublicMessage("public", body);
            lv_textarea_set_text(chatInput, "");
        } else {
        }
        return;
    }
    if (!body.length()) return;
    lv_textarea_set_text(chatInput, "");
    bool sent = (activePeerHash == "public")
        ? transport.sendPublicMessage("public", body)
        : transport.sendMessage(activePeerHash, body);
    uiToast(sent ? "Sent" : "Queued (Connect Wi-Fi/TCP)");
}

static void onSendBtn(lv_event_t* e)        { sendCurrentChatMessage(); }
static void onChatInputReady(lv_event_t* e) { sendCurrentChatMessage(); }

static void onAnnounceBtn(lv_event_t* e) {
    transport.sendAnnounce();
    uiToast("Reticulum Announce sent");
}

static void onPeerTap(lv_event_t* e) {
    size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    const auto& peers = transport.peers();
    if (idx < peers.size()) {
        activePeerHash  = peers[idx].destHash;
        activePeerLabel = peers[idx].displayName;
        lv_label_set_text_fmt(chatHeader, "To: %s", activePeerLabel.c_str());
        updateChatHeaderButton();
        lv_tabview_set_act(tabview, 1, LV_ANIM_ON);
    }
}

static void updateBleTile();
static void onBleSwitch(lv_event_t* e) {
    bool en = lv_obj_has_state(swBle, LV_STATE_CHECKED);
    gCfg->blePeerEnabled = en;
    configSave(*gCfg);
    transport.setBleEnabled(en);
    updateBleTile();
    uiToast(en ? "Bluetooth ON - reboot if peer does not start" : "Bluetooth OFF");
}

static void onMuteSwitch(lv_event_t* e) {
    gCfg->audioMuted = lv_obj_has_state(swMute, LV_STATE_CHECKED);
    configSave(*gCfg);
}

static lv_obj_t* lBrtVal = nullptr;
static void onBrightnessSlider(lv_event_t* e) {
    gCfg->brightness = (uint8_t)lv_slider_get_value(lv_event_get_target(e));
    hwSetBrightness(gCfg->brightness);  // apply immediately
    if (lBrtVal) {
        char buf[40];
        snprintf(buf, sizeof(buf), "Screen Brightness  %d%%", (int)(gCfg->brightness * 100 / 255));
        lv_label_set_text(lBrtVal, buf);
    }
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) configSave(*gCfg);  // persist NVS + SD config.json
}

static void onSaveSetup(lv_event_t* e) {
    gCfg->nodeName = lv_textarea_get_text(taName);
    gCfg->wifiSsid = lv_textarea_get_text(taSsid);
    gCfg->wifiPass = lv_textarea_get_text(taPass);
    gCfg->tcpHost  = lv_textarea_get_text(taHost);
    uint16_t p = (uint16_t)atoi(lv_textarea_get_text(taPort));
    if (p > 0) gCfg->tcpPort = p;
    if (taIrcNick && lv_textarea_get_text(taIrcNick)[0]) gCfg->ircNick = lv_textarea_get_text(taIrcNick);
    if (taIrcPass) gCfg->ircPass = lv_textarea_get_text(taIrcPass);
    if (taAprsCall && lv_textarea_get_text(taAprsCall)[0]) gCfg->aprsCall = lv_textarea_get_text(taAprsCall);
    if (taAprsSsid) { int ss = atoi(lv_textarea_get_text(taAprsSsid)); if (ss >= 0 && ss <= 15) gCfg->aprsSsid = (uint8_t)ss; }
    if (swAprsBeacon) gCfg->aprsBeacon = lv_obj_has_state(swAprsBeacon, LV_STATE_CHECKED);
    configSave(*gCfg);
    transport.reconfigure(*gCfg);
    uiToast("Saved to FS & NVS!");
}

static void onReloadFsBtn(lv_event_t* e) {
    if (fsLoadConfigJson(*gCfg)) {
        lv_textarea_set_text(taName, gCfg->nodeName.c_str());
        lv_textarea_set_text(taSsid, gCfg->wifiSsid.c_str());
        lv_textarea_set_text(taPass, gCfg->wifiPass.c_str());
        lv_textarea_set_text(taHost, gCfg->tcpHost.c_str());
        char portStr[8];
        snprintf(portStr, sizeof(portStr), "%u", gCfg->tcpPort);
        lv_textarea_set_text(taPort, portStr);
        configSave(*gCfg);
        transport.reconfigure(*gCfg);
        uiToast("Reloaded config.json!");
    } else {
        uiToast("No config.json on SD/FS");
    }
}

static void onPortalBtn(lv_event_t* e) {
    transport.startSetupPortal();
    uiToast("Wi-Fi 'INTERmesh-Setup' -> 192.168.4.1");
}

static void refreshWifiList() {
    if (!wifiList) return;
    lv_obj_clean(wifiList);
    const auto& nets = transport.wifiNetworks();
    if (nets.empty()) {
        lv_obj_t* l = lv_label_create(wifiList);
        lv_label_set_text(l, transport.wifiScanning() ? "Scanning..." : "No networks yet. Tap Scan.");
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        return;
    }
    for (size_t i = 0; i < nets.size(); i++) {
        lv_obj_t* btn = lv_btn_create(wifiList);
        lv_obj_set_width(btn, lv_pct(100));
        lv_obj_set_height(btn, 26);
        lv_obj_set_style_bg_color(btn, COL_BG, 0);
        lv_obj_set_style_border_color(btn, COL_BORDER, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_radius(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 4, 0);
        lv_obj_add_event_cb(btn, [](lv_event_t* e) {
            size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
            const auto& n = transport.wifiNetworks();
            if (idx < n.size()) {
                lv_textarea_set_text(taSsid, n[idx].ssid.c_str());
                lv_textarea_set_text(taPass, "");
                lv_group_focus_obj(taPass);
                uiToast("Enter Wi-Fi password, then Connect");
            }
        }, LV_EVENT_CLICKED, (void*)(uintptr_t)i);
        lv_group_add_obj(navGroup, btn);
        lv_obj_t* lbl = lv_label_create(btn);
        lv_label_set_text_fmt(lbl, "%s  %ld dBm%s", nets[i].ssid.c_str(), (long)nets[i].rssi, nets[i].secured ? "  [locked]" : "  [open]");
        lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 2, 0);
    }
}

static void onScanWifiBtn(lv_event_t* e) {
    transport.startWifiScan();
    if (lblWifiScan) lv_label_set_text(lblWifiScan, "Scanning for Wi-Fi networks...");
    refreshWifiList();
}

static void onConnectWifiBtn(lv_event_t* e) {
    String ssid = lv_textarea_get_text(taSsid);
    String pass = lv_textarea_get_text(taPass);
    if (ssid.isEmpty()) { uiToast("Pick a network first"); return; }
    gCfg->wifiSsid = ssid;
    gCfg->wifiPass = pass;
    configSave(*gCfg); // NVS + SD: remembered across boots
    transport.connectWifi(ssid, pass);
    uiToast("Connecting to Wi-Fi...");
}

static void onLauncherRebootBtn(lv_event_t* e) {
    uiToast("Rebooting to bmorcelli/Launcher...");
    lv_timer_handler();
    fsRebootToLauncher();
}

// ---- Contacts: tap a sender name in chat ----
static void refreshContacts();
static void showContactOptions(const String& name, const String& dest,
                               const String& identity, const String& network) {
    if (!overlayContact || dest.length() != 32) return;
    pendContactName = name; pendContactDest = dest;
    pendContactIdentity = identity; pendContactNetwork = network;
    if (lblContactName)
        lv_label_set_text_fmt(lblContactName, "%s\n%s...", name.c_str(),
                              dest.substring(0, 16).c_str());
    if (lblContactAddBtn)
        lv_label_set_text(lblContactAddBtn,
            transport.isContact(dest) ? "Remove contact" : "Add as contact");
    lv_obj_clear_flag(overlayContact, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(overlayContact);
}
static void onSenderTap(lv_event_t* e) {
    size_t mi = (size_t)(uintptr_t)lv_event_get_user_data(e);
    const auto& all = transport.messages();
    if (mi >= all.size()) return;
    const auto& m = all[mi];
    if (m.outgoing || m.senderDestHash.length() != 32) return;
    String network = (m.peerHash == "public")
        ? ("RRC #" + transport.rrcRoom() + " @ " + transport.rrcHubName())
        : String("Reticulum LXMF");
    showContactOptions(m.senderLabel, m.senderDestHash, m.senderIdentityHash, network);
}
static void openPeerChat(const String& dest, const String& label) {
    activePeerHash = dest; activePeerLabel = label;
    if (chatHeader) lv_label_set_text_fmt(chatHeader, "To: %s", label.c_str());
    updateChatHeaderButton();
    if (tabview) lv_tabview_set_act(tabview, 1, LV_ANIM_ON);
}
static void refreshContacts() {
    if (!contactList) return;
    lv_obj_clean(contactList);
    const auto& contacts = transport.contacts();
    if (contacts.empty()) {
        lv_obj_t* l = lv_label_create(contactList);
        lv_label_set_text(l, "No contacts yet.\nTap a sender's name in chat,\nthen Add as contact.");
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, lv_pct(100));
        return;
    }
    for (size_t i = 0; i < contacts.size(); i++) {
        const auto& c = contacts[i];
        lv_obj_t* btn = lv_btn_create(contactList);
        lv_obj_set_width(btn, lv_pct(100));
        lv_obj_set_height(btn, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(btn, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_radius(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 7, 0);
        lv_obj_add_event_cb(btn, [](lv_event_t* e) {
            size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
            const auto& cs = transport.contacts();
            if (idx < cs.size()) openPeerChat(cs[idx].destHash, cs[idx].name);
        }, LV_EVENT_CLICKED, (void*)(uintptr_t)i);
        lv_group_add_obj(navGroup, btn);
        lv_obj_t* lbl = lv_label_create(btn);
        lv_label_set_text_fmt(lbl, LV_SYMBOL_CALL " %s\n%s | %s...",
                              c.name.c_str(), c.network.c_str(),
                              c.destHash.substring(0, 12).c_str());
        lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
    }
}

// ---- Dynamic Refreshers ----
static void refreshChats() {
    lv_obj_clean(chatList);
    const auto& all = transport.messages();
    size_t start = all.size() > 30 ? all.size() - 30 : 0; // render window only
    for (size_t mi = start; mi < all.size(); mi++) {
        const auto& m = all[mi];
        lv_obj_t* row = lv_obj_create(chatList);
        lv_obj_set_width(row, lv_pct(100));
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 2, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row,
            m.outgoing ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
            LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        lv_obj_t* bub = lv_obj_create(row);
        lv_obj_set_width(bub, lv_pct(84));
        lv_obj_set_height(bub, LV_SIZE_CONTENT);
        bool isMemo = (m.senderLabel == "INTERmesh" && !m.outgoing);
        lv_obj_set_style_bg_color(bub, isMemo ? COL_SURFACE : (m.outgoing ? COL_BUB_OUT : COL_BUB_IN), 0);
        lv_obj_set_style_bg_opa(bub, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bub, 0, 0);
        lv_obj_set_style_radius(bub, 0, 0);
        lv_obj_set_style_pad_all(bub, isMemo ? 3 : 6, 0);
        lv_obj_set_flex_flow(bub, LV_FLEX_FLOW_COLUMN);

        lv_obj_t* hdr = lv_label_create(bub);
        char tbuf[16] = "";
        if (m.epochSec > 1700000000 && m.epochSec < 4102444800U) { // valid NTP/GPS time only
            time_t tt = m.epochSec; struct tm lt; localtime_r(&tt, &lt);
            strftime(tbuf, sizeof(tbuf), " %I:%M%p", &lt);
        }
        bool tappable = !m.outgoing && m.senderDestHash.length() == 32;
        lv_label_set_text_fmt(hdr, "%s%s %s%s", m.senderLabel.c_str(), tbuf,
                              m.outgoing ? (m.delivered ? "[OK]" : "[..]") : "",
                              tappable ? (transport.isContact(m.senderDestHash)
                                              ? "  [contact]" : "  [+]") : "");
        lv_obj_set_style_text_font(hdr, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(hdr, m.outgoing ? COL_TEXT : COL_ACCENT, 0);
        if (tappable) { // tap sender name/icon: Add as contact / Message peer
            lv_obj_add_flag(hdr, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_ext_click_area(hdr, 8);
            lv_obj_add_event_cb(hdr, onSenderTap, LV_EVENT_CLICKED,
                                (void*)(uintptr_t)mi);
        }

        lv_obj_t* txt = lv_label_create(bub);
        lv_label_set_text(txt, emojiRender(m.body).c_str());
        lv_label_set_long_mode(txt, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(txt, lv_pct(100));
        lv_obj_set_style_text_color(txt, isMemo ? COL_MUTED : COL_TEXT, 0);
        if (isMemo) lv_obj_set_style_text_font(txt, &lv_font_montserrat_10, 0);
    }
    // Scroll AFTER layout: bubble heights are unknown until laid out,
    // so scrolling immediately landed mid-list and the latest real
    // message (IYKYK, Dec 28) appeared to vanish under memos.
    lv_obj_update_layout(chatList);
    lv_obj_scroll_to_y(chatList, LV_COORD_MAX, LV_ANIM_OFF);
}

static void refreshPeers() {
    lv_obj_clean(peerList);
    const auto& peers = transport.peers();
    if (peers.empty()) {
        lv_obj_t* empty = lv_label_create(peerList);
        lv_label_set_text(empty,
            "No Reticulum peers discovered yet.\nConnect Wi-Fi/TCP or tap Announce.");
        lv_obj_set_style_text_color(empty, COL_MUTED, 0);
        lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(empty, lv_pct(100));
        return;
    }

    size_t showPeers = peers.size() > 20 ? 20 : peers.size();
    for (size_t i = 0; i < showPeers; i++) {
        const auto& p = peers[i];
        lv_obj_t* btn = lv_btn_create(peerList);
        lv_obj_set_width(btn, lv_pct(100));
        lv_obj_set_height(btn, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(btn, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_radius(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 7, 0);
        lv_obj_add_event_cb(btn, onPeerTap, LV_EVENT_CLICKED, (void*)(uintptr_t)i);
        lv_group_add_obj(navGroup, btn);

        lv_obj_t* lbl = lv_label_create(btn);
        lv_label_set_text_fmt(lbl, "%s  [%s | %s | %u hops]\n%s",
                              p.type == "unknown" ? p.destHash.substring(0, 12).c_str() : p.displayName.c_str(),
                              p.type.c_str(), p.via.c_str(),
                              p.hops, p.destHash.substring(0, 20).c_str());
        lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
    }
}

static lv_obj_t* addInputRow(lv_obj_t* parent, const char* label, const char* initial, bool isPass = false) {
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, label);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(l, COL_MUTED, 0);

    lv_obj_t* ta = lv_textarea_create(parent);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_password_mode(ta, isPass);
    lv_textarea_set_text(ta, initial);
    lv_obj_set_width(ta, lv_pct(100));
    lv_obj_set_style_bg_color(ta, COL_BG, 0);
    lv_obj_set_style_text_color(ta, COL_TEXT, 0);
    lv_obj_set_style_border_color(ta, COL_BORDER, 0);
    lv_obj_set_style_radius(ta, 0, 0);
    lv_obj_set_style_pad_all(ta, 3, 0);
    lv_obj_set_height(ta, 24);
    lv_group_add_obj(navGroup, ta);
    return ta;
}


// Red unread dot with count (capped 9+), non-clickable so it never
// steals taps from the nav icon underneath.
static lv_obj_t* makeUnreadBadge(lv_obj_t* parent, lv_obj_t** lblOut) {
    lv_obj_t* dot = lv_obj_create(parent);
    lv_obj_set_size(dot, 15, 15);
    lv_obj_set_style_bg_color(dot, COL_DANGER, 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dot, COL_TEXT, 0);
    lv_obj_set_style_border_width(dot, 1, 0);
    lv_obj_set_style_radius(dot, 0, 0); // square Metro badge
    lv_obj_set_style_pad_all(dot, 0, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(dot, LV_OBJ_FLAG_FLOATING);
    lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t* l = lv_label_create(dot);
    lv_label_set_text(l, "1");
    lv_obj_set_style_text_font(l, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(l, COL_TEXT, 0);
    lv_obj_center(l);
    *lblOut = l;
    return dot;
}

static void setBadge(lv_obj_t* dot, lv_obj_t* lbl, int count) {
    if (!dot || !lbl) return;
    if (count <= 0) { lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN); return; }
    lv_label_set_text(lbl, count > 9 ? "9+" : String(count).c_str());
    lv_obj_center(lbl);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(dot);
}

static lv_obj_t* makeFlashIcon(lv_obj_t* parent, const char* glyph) {
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, glyph);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(0xF97316), 0); // orange
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(l, LV_OBJ_FLAG_FLOATING);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    return l;
}

static void setFlash(lv_obj_t* icon, int count, lv_color_t col) {
    if (!icon) return;
    if (count <= 0) { lv_obj_add_flag(icon, LV_OBJ_FLAG_HIDDEN); return; }
    lv_obj_set_style_text_color(icon, col, 0);
    lv_obj_clear_flag(icon, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(icon);
}

// Called every uiTick; only touches LVGL when count or flash phase changes.
// Whole icon flashes orange <-> red while unread, clears when Chats viewed.
static void updateUnreadBadges() {
    int chat = transport.unreadChatCount();
    int pub = transport.unreadPublicCount();
    int inet = ircClient.unread() + aprsClient.unread();
    int phase = (millis() / 450) % 2;
    static int lastChat = -1, lastPub = -1, lastPhase = -1, lastInet = -1;
    if (chat == lastChat && pub == lastPub && inet == lastInet && phase == lastPhase) return;
    lastChat = chat; lastPub = pub; lastInet = inet; lastPhase = phase;
    lv_color_t col = phase ? COL_DANGER : lv_color_hex(0xF97316);
    int total = chat + pub + inet;
    setBadge(badgeChatNav, lblBadgeChatNav, total);
    setBadge(badgeChanPage, lblBadgeChanPage, pub);
    // Single Metro icon blinks orange/red while unread; white otherwise.
    for (lv_obj_t* sq : metroSquares)
        if (sq) lv_obj_set_style_bg_color(sq, total > 0 ? col : COL_TEXT, 0);
    // Message live tile blinks orange/red while unread; steady magenta else.
    if (tileMessages)
        lv_obj_set_style_bg_color(tileMessages, (chat + inet) > 0 ? col : TILE_MAGENTA, 0);
    setFlash(flashChanPage, pub, col);
    if (badgeChatNav && total > 0) lv_obj_move_foreground(badgeChatNav);
}

static void refreshChannels() {
    if (ddNode && gCfg) {
        for (size_t i = 0; i < PUBLIC_CHANNEL_COUNT; i++)
            if (gCfg->tcpHost == PUBLIC_CHANNELS[i].host && gCfg->tcpPort == PUBLIC_CHANNELS[i].port) {
                lv_dropdown_set_selected(ddNode, (uint16_t)i); break;
            }
    }
    if (lblNodeStatus && gCfg) {
        auto st = transport.stats();
        lv_label_set_text_fmt(lblNodeStatus, "Node: %s:%u  TCP:%s  %s",
            gCfg->tcpHost.c_str(), gCfg->tcpPort,
            st.tcpClientUp ? "ON" : "--",
            transport.rrcJoined() ? "CONNECTED" : (transport.rrcWanted() ? "HANDSHAKING" : "IDLE"));
    }
    if (!chanListObj) return;
    lv_obj_clean(chanListObj);
    // Known hub+room presets first (active rooms), then TCP nodes.
    for (size_t i = 0; i < RRC_PRESET_COUNT; i++) {
        lv_obj_t* row = lv_obj_create(chanListObj);
        lv_obj_set_width(row, lv_pct(100)); lv_obj_set_height(row, 26);
        lv_obj_set_style_bg_color(row, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 0, 0); lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 6, 0); lv_obj_set_style_pad_ver(row, 2, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t* lbl = lv_label_create(row);
        lv_label_set_text_fmt(lbl, "* %s\n#%s @ %s", RRC_PRESETS[i].label, RRC_PRESETS[i].room, RRC_PRESETS[i].hubMatch);
        lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_10, 0);
        lv_obj_t* btn = lv_btn_create(row);
        lv_obj_set_size(btn, 56, 22);
        lv_obj_set_style_bg_color(btn, COL_OK, 0); lv_obj_set_style_radius(btn, 0, 0);
        lv_obj_add_event_cb(btn, [](lv_event_t* e) {
            size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
            transport.joinPreset(idx);
            uiToast("Preset - handshaking");
        }, LV_EVENT_CLICKED, (void*)(uintptr_t)i);
        lv_group_add_obj(navGroup, btn);
        lv_obj_t* bl = lv_label_create(btn); lv_label_set_text(bl, "Join");
        lv_obj_set_style_text_color(bl, COL_BG, 0); lv_obj_center(bl);
    }
    for (size_t i = 0; i < PUBLIC_CHANNEL_COUNT; i++) {
        bool active = (gCfg->tcpHost == PUBLIC_CHANNELS[i].host && gCfg->tcpPort == PUBLIC_CHANNELS[i].port);
        lv_obj_t* row = lv_obj_create(chanListObj);
        lv_obj_set_width(row, lv_pct(100));
        lv_obj_set_height(row, 26);
        lv_obj_set_style_bg_color(row, active ? COL_BUB_OUT : COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 6, 0);
        lv_obj_set_style_pad_ver(row, 2, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t* lbl = lv_label_create(row);
        lv_label_set_text_fmt(lbl, "%s\n%s:%u", PUBLIC_CHANNELS[i].name,
                              PUBLIC_CHANNELS[i].host, PUBLIC_CHANNELS[i].port);
        lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_10, 0);
        lv_obj_t* btn = lv_btn_create(row);
        lv_obj_set_size(btn, 56, 22);
        lv_obj_set_style_bg_color(btn, active ? COL_BORDER : COL_OK, 0); // green Join
        lv_obj_set_style_radius(btn, 0, 0);
        if (!active) {
            lv_obj_add_event_cb(btn, [](lv_event_t* e) {
                size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
                if (idx >= PUBLIC_CHANNEL_COUNT) return;
                gCfg->tcpHost = PUBLIC_CHANNELS[idx].host;
                gCfg->tcpPort = PUBLIC_CHANNELS[idx].port;
                if (taHost) lv_textarea_set_text(taHost, gCfg->tcpHost.c_str());
                char ps[8]; snprintf(ps, sizeof(ps), "%u", gCfg->tcpPort);
                if (taPort) lv_textarea_set_text(taPort, ps);
                transport.joinChannel(gCfg->tcpHost, gCfg->tcpPort); // WiFi untouched
                refreshChannels();
                uiToast("Channel set - handshake auto-sends");
            }, LV_EVENT_CLICKED, (void*)(uintptr_t)i);
            lv_group_add_obj(navGroup, btn);
        }
        lv_obj_t* bl = lv_label_create(btn);
        lv_label_set_text(bl, active ? "Joined" : "Join");
        lv_obj_set_style_text_color(bl, active ? COL_TEXT : COL_BG, 0);
        lv_obj_center(bl);
    }
}

// Metro Bluetooth tile reflects opt-in state; BLE off by default.
static void updateBleTile() {
    if (!bleTileObj || !lblBleTile) return;
    bool en = gCfg && gCfg->blePeerEnabled;
    lv_obj_set_style_bg_color(bleTileObj, en ? COL_ACCENT : COL_SURFACE, 0);
    lv_label_set_text(lblBleTile, transport.stats().bleAdvertising ? "bluetooth  ON" : (en ? "bluetooth  tap to start" : "bluetooth  OFF"));
}

// ---- IRC + APRS-IS message lists (Metro bubbles, mention highlight) ----
static void refreshInetList(lv_obj_t* list, const std::vector<InetMsg>& all, const String& convo, int which) {
    if (!list) return;
    lv_obj_clean(list);
    // render window: last 20 in this conversation (lag control)
    size_t shown = 0;
    for (size_t i = all.size(); i-- > 0 && shown < 20;) if (all[i].convo == convo) shown++;
    size_t skip = 0; // count matching from end beyond window
    {
        size_t cnt = 0;
        for (size_t i = all.size(); i-- > 0;) if (all[i].convo == convo) { cnt++; if (cnt == 21) { skip = i + 1; break; } }
    }
    for (size_t i = skip; i < all.size(); i++) {
        const auto& m = all[i];
        if (m.convo != convo) continue;
        lv_obj_t* bub = lv_obj_create(list);
        lv_obj_set_width(bub, lv_pct(96));
        lv_obj_set_height(bub, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(bub, m.mention ? COL_WARN :
            (m.memo ? COL_SURFACE : (m.outgoing ? COL_BUB_OUT : COL_BUB_IN)), 0);
        lv_obj_set_style_bg_opa(bub, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bub, 0, 0);
        lv_obj_set_style_radius(bub, 0, 0);
        lv_obj_set_style_pad_all(bub, m.memo ? 3 : 5, 0);
        lv_obj_set_flex_flow(bub, LV_FLEX_FLOW_COLUMN);
        lv_obj_t* hdr = lv_label_create(bub);
        lv_label_set_text_fmt(hdr, "%s%s%s", m.sender.c_str(), m.mention ? "  [mention]" : "",
                              (!m.outgoing && !m.memo) ? "  [tap=DM]" : "");
        if (!m.outgoing && !m.memo && m.sender != "INTERmesh") {
            // Tap nick -> DM sub-chat (IRC nick / APRS callsign)
            lv_obj_add_flag(hdr, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_ext_click_area(hdr, 8);
            applyMetroFocus(hdr);
            lv_group_add_obj(navGroup, hdr); // trackball can focus + click
            String dm = m.sender;
            int sp = dm.indexOf(' '); if (sp > 0) dm = dm.substring(0, sp);
            // stash in a small static ring (LVGL user_data is a pointer)
            static String dmRing[16]; static int dmRingIdx = 0;
            dmRing[dmRingIdx] = String(which) + ":" + dm;
            const char* key = dmRing[dmRingIdx].c_str();
            dmRingIdx = (dmRingIdx + 1) % 16;
            lv_obj_add_event_cb(hdr, [](lv_event_t* e) {
                String k = (const char*)lv_event_get_user_data(e);
                int colon = k.indexOf(':');
                if (colon < 0) return;
                String who = k.substring(colon + 1);
                if (k[0] == '0') { ircClient.setActiveConvo(who); uiToast(("DM with " + who).c_str()); refreshIrc(); }
                else { aprsDmMode = true; aprsClient.setActiveConvo(who);
                       if (taAprsDest) lv_textarea_set_text(taAprsDest, who.c_str());
                       uiToast(("APRS DM " + who).c_str()); refreshAprs(); }
            }, LV_EVENT_CLICKED, (void*)key);
        }
        lv_obj_set_style_text_font(hdr, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(hdr, m.mention ? COL_BG : (m.outgoing ? COL_TEXT : COL_ACCENT), 0);
        lv_obj_t* txt = lv_label_create(bub);
        lv_label_set_text(txt, emojiRender(m.body).c_str());
        lv_label_set_long_mode(txt, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(txt, lv_pct(100));
        lv_obj_set_style_text_color(txt, m.mention ? COL_BG : (m.memo ? COL_MUTED : COL_TEXT), 0);
        if (m.memo) lv_obj_set_style_text_font(txt, &lv_font_montserrat_10, 0);
    }
    lv_obj_update_layout(list);
    lv_obj_scroll_to_y(list, LV_COORD_MAX, LV_ANIM_OFF);
}
// Conversation switcher strip: switchable sub-chats/DMs + unread badges.
// Rebuilt only when the signature (names+unread+active) changes (lag).
static void refreshConvoStrip(lv_obj_t* row, int which) {
    if (!row) return;
    auto convos = which == 0 ? ircClient.conversations() : aprsClient.conversations();
    String active = which == 0 ? ircClient.activeConvo() : aprsClient.activeConvo();
    String sig = active;
    for (auto& c : convos) sig += "|" + c.first + ":" + String(c.second);
    static String lastSig[2] = {"", ""};
    if (sig == lastSig[which]) return;
    lastSig[which] = sig;
    lv_obj_clean(row);
    for (auto& c : convos) {
        bool act = c.first == active;
        lv_obj_t* b = lv_btn_create(row);
        lv_obj_set_size(b, LV_SIZE_CONTENT, 20);
        lv_obj_set_style_bg_color(b, act ? COL_ACCENT : (c.second ? COL_WARN : COL_SURFACE), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_set_style_radius(b, 0, 0);
        lv_obj_set_style_pad_hor(b, 6, 0);
        applyMetroFocus(b); // trackball focus over conversations
        static String ring[16]; static int ringIdx = 0;
        ring[ringIdx] = String(which) + ":" + c.first;
        const char* key = ring[ringIdx].c_str(); ringIdx = (ringIdx + 1) % 16;
        lv_obj_add_event_cb(b, [](lv_event_t* e) {
            String k = (const char*)lv_event_get_user_data(e);
            int colon = k.indexOf(':'); if (colon < 0) return;
            String who = k.substring(colon + 1);
            if (k[0] == '0') { ircClient.setActiveConvo(who); refreshIrc(); }
            else {
                aprsClient.setActiveConvo(who);
                if (who == "HOTG" || who == "SOTA" || who == "POTA") { aprsDmMode = false; aprsGroup = who; }
                else { aprsDmMode = true; if (taAprsDest) lv_textarea_set_text(taAprsDest, who.c_str()); }
                refreshAprs();
            }
        }, LV_EVENT_CLICKED, (void*)key);
        lv_group_add_obj(navGroup, b);
        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text_fmt(l, "%s%s", c.first.c_str(),
                              c.second ? (" (" + String(c.second) + ")").c_str() : "");
        lv_obj_set_style_text_font(l, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(l, act || c.second ? COL_BG : COL_TEXT, 0);
        lv_obj_center(l);
    }
}
static void refreshIrc() {
    static String lastStatus = "";
    String st = ircClient.status();
    if (lblIrcHeader && st != lastStatus) { lastStatus = st; lv_label_set_text(lblIrcHeader, st.c_str()); }
    refreshConvoStrip(ircConvoRow, 0);
    refreshInetList(ircList, ircClient.messages(), ircClient.activeConvo(), 0);
}
static void refreshAprs() {
    static String lastStatus = "";
    String st = aprsClient.status();
    if (lblAprsHeader && st != lastStatus) { lastStatus = st; lv_label_set_text(lblAprsHeader, st.c_str()); }
    refreshConvoStrip(aprsConvoRow, 1);
    refreshInetList(aprsList, aprsClient.messages(), aprsClient.activeConvo(), 1);
}
// Channel list from SD /INTERmesh/irc_channels.json (user-editable),
// search-filtered, tap to join. Falls back to bundled list w/o SD.
static void refreshIrcChanList() {
    if (!ircChanList) return;
    lv_obj_clean(ircChanList);
    String json;
    fsLoadIrcChannels(json);
    JsonDocument doc;
    if (deserializeJson(doc, json)) {
        lv_obj_t* l = lv_label_create(ircChanList);
        lv_label_set_text(l, "irc_channels.json unreadable - check SD file");
        lv_obj_set_style_text_color(l, COL_DANGER, 0);
        return;
    }
    String q = taIrcSearch ? String(lv_textarea_get_text(taIrcSearch)) : String("");
    q.trim(); q.toLowerCase();
    int shown = 0;
    for (JsonObject ch : doc["channels"].as<JsonArray>()) {
        String name = ch["name"] | "";
        String cat = ch["category"] | "";
        String topic = ch["topic"] | "";
        if (!name.length()) continue;
        if (q.length()) {
            String hay = name + " " + cat + " " + topic; hay.toLowerCase();
            if (hay.indexOf(q) < 0) continue;
        }
        if (++shown > 40) break;
        lv_obj_t* btn = lv_btn_create(ircChanList);
        lv_obj_set_width(btn, lv_pct(100));
        lv_obj_set_height(btn, 26);
        lv_obj_set_style_bg_color(btn, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_radius(btn, 0, 0);
        lv_obj_set_style_pad_hor(btn, 6, 0);
        lv_obj_set_style_pad_ver(btn, 2, 0);
        applyMetroFocus(btn);
        // name stored in label; tap joins it
        lv_obj_add_event_cb(btn, [](lv_event_t* e) {
            lv_obj_t* l = lv_obj_get_child(lv_event_get_target(e), 0);
            String t = lv_label_get_text(l);
            int sp = t.indexOf(' ');
            String chan = sp > 0 ? t.substring(0, sp) : t;
            ircClient.joinChannel(chan);
            if (overlayIrcChans) lv_obj_add_flag(overlayIrcChans, LV_OBJ_FLAG_HIDDEN);
            uiToast("Joining channel...");
            refreshIrc();
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, btn);
        lv_obj_t* lbl = lv_label_create(btn);
        lv_label_set_text_fmt(lbl, "%s  [%s] %s", name.c_str(), cat.c_str(), topic.c_str());
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(lbl, lv_pct(100));
        lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_10, 0);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);
    }
    if (!shown) {
        lv_obj_t* l = lv_label_create(ircChanList);
        lv_label_set_text(l, "No channels match search");
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
    }
}


static void openArchiveApp(); static void openHamApp(); static void openUkrainianApp();
static void openWeatherApp(); static void openMusicApp();
// ================= Extra Metro apps (lazy overlays, SD-backed) =================
// maps / weather+ / notes / music / photos / ham tools / ukrainian /
// archive. One shared overlay rebuilt on open: near-zero idle memory.
#include <SD.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <AudioGeneratorMP3.h>
#include <AudioFileSourceSD.h>
#include <AudioOutputI2S.h>
static lv_obj_t* overlayApp = nullptr;
static lv_obj_t* appTitle = nullptr;
static lv_obj_t* appBody = nullptr;
static lv_obj_t* overlayEmoji = nullptr;
static AudioGeneratorMP3* musicMp3 = nullptr;
static AudioFileSourceSD* musicSrc = nullptr;
static AudioOutputI2S* musicOut = nullptr;
static String musicNow = "";
static void musicPoll() {
    if (musicMp3 && musicMp3->isRunning()) {
        if (!musicMp3->loop()) { musicMp3->stop(); }
    }
}
static void musicStop() {
    if (musicMp3) { musicMp3->stop(); delete musicMp3; musicMp3 = nullptr; }
    if (musicSrc) { delete musicSrc; musicSrc = nullptr; }
    if (musicOut) { delete musicOut; musicOut = nullptr; }
    musicNow = "";
}
static bool musicPlay(const String& path) {
    musicStop();
    musicSrc = new AudioFileSourceSD(path.c_str());
    musicOut = new AudioOutputI2S(0, AudioOutputI2S::EXTERNAL_I2S);
    musicOut->SetPinout(7, 5, 6); // T-Deck I2S BCK/WS/DOUT (see tdeck_pins)
    musicMp3 = new AudioGeneratorMP3();
    if (!musicMp3->begin(musicSrc, musicOut)) { musicStop(); return false; }
    musicNow = path;
    return true;
}
// Emoji subset: render common Unicode emoji as bracket labels locally
// (Montserrat has no emoji glyphs); picker inserts real UTF-8 for IRC.
static String emojiRender(String s) {
    struct E { const char* u; const char* t; };
    static const E map[] = {
        {"\xF0\x9F\x98\x80","[smile]"},{"\xF0\x9F\x98\x81","[grin]"},
        {"\xF0\x9F\x98\x82","[laugh]"},{"\xF0\x9F\x98\x8A","[happy]"},
        {"\xF0\x9F\x98\x8D","[love]"},{"\xF0\x9F\x98\x8E","[cool]"},
        {"\xF0\x9F\x98\xA2","[cry]"},{"\xF0\x9F\x98\xA1","[mad]"},
        {"\xF0\x9F\x91\x8D","[thumbsup]"},{"\xF0\x9F\x91\x8E","[thumbsdown]"},
        {"\xF0\x9F\x99\x8F","[pray]"},{"\xF0\x9F\x94\xA5","[fire]"},
        {"\xE2\x9D\xA4","[heart]"},{"\xF0\x9F\x8E\x89","[party]"},
        {"\xF0\x9F\x93\xBB","[radio]"},{"\xF0\x9F\x93\xA1","[antenna]"},
        {"\xE2\x98\x80","[sun]"},{"\xF0\x9F\x8C\x99","[moon]"},
        {"\xE2\x9B\x85","[cloud]"},{"\xE2\x9A\xA1","[zap]"},
        {"\xF0\x9F\x9A\x97","[car]"},{"\xF0\x9F\x90\xB6","[dog]"},
        {"\xF0\x9F\x87\xBA\xF0\x9F\x87\xA6","[UA]"},{"\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8","[US]"},
    };
    for (auto& e : map) s.replace(e.u, e.t);
    return s;
}
static void appClear(const char* title) {
    if (!overlayApp) return;
    lv_label_set_text(appTitle, title);
    lv_obj_clean(appBody);
    lv_obj_clear_flag(overlayApp, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(overlayApp);
}
static lv_obj_t* appLabel(const String& text, lv_color_t col = COL_TEXT, int font = 12) {
    lv_obj_t* l = lv_label_create(appBody);
    lv_label_set_text(l, text.c_str());
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_text_color(l, col, 0);
    lv_obj_set_style_text_font(l, font == 10 ? &lv_font_montserrat_10 :
                                   font == 14 ? &lv_font_montserrat_14 : &lv_font_montserrat_12, 0);
    return l;
}
static lv_obj_t* appBtn(const String& text, lv_color_t col) {
    lv_obj_t* b = lv_btn_create(appBody);
    lv_obj_set_width(b, lv_pct(100));
    lv_obj_set_height(b, 26);
    lv_obj_set_style_bg_color(b, col, 0);
    lv_obj_set_style_radius(b, 0, 0);
    applyMetroFocus(b);
    lv_group_add_obj(navGroup, b);
    lv_obj_t* l = lv_label_create(b);
    lv_label_set_text(l, text.c_str());
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(l, lv_pct(96));
    lv_obj_set_style_text_font(l, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(l, COL_BG, 0);
    lv_obj_center(l);
    return b;
}
static String sdReadAll(const char* path, size_t maxLen = 8192) {
    File f = SD.open(path, FILE_READ);
    if (!f) return "";
    String s;
    while (f.available() && s.length() < maxLen) s += (char)f.read();
    f.close();
    return s;
}
static bool sdWriteAll(const char* path, const String& data) {
    File f = SD.open(path, FILE_WRITE);
    if (!f) return false;
    f.print(data); f.close();
    return true;
}
static std::vector<String> sdListDir(const char* dir, const char* ext1, const char* ext2 = "") {
    std::vector<String> out;
    File d = SD.open(dir);
    if (!d) return out;
    File f = d.openNextFile();
    while (f && out.size() < 60) {
        String n = f.name();
        String low = n; low.toLowerCase();
        if (!f.isDirectory() && (low.endsWith(ext1) || (ext2[0] && low.endsWith(ext2))))
            out.push_back(String(dir) + "/" + n);
        f = d.openNextFile();
    }
    return out;
}
// Modal image view (maps/photos/radar): LovyanGFX decodes PNG/JPG from SD.
// Tap / trackball click / key exits. 60s timeout.
static void showImageModal(const String& path) {
    lv_obj_add_flag(overlayApp, LV_OBJ_FLAG_HIDDEN);
    tft.fillScreen(0x0000);
    bool ok = false;
    String low = path; low.toLowerCase();
    File img = SD.open(path, FILE_READ);
    if (img) {
        if (low.endsWith(".png")) ok = tft.drawPng(&img, 0, 0, 320, 240);
        else ok = tft.drawJpg(&img, 0, 0, 320, 240);
        img.close();
    }
    if (!ok) {
        tft.setTextColor(0xFFFF); tft.setCursor(8, 100);
        tft.printf("Could not decode %s", path.c_str());
    }
    uint32_t start = millis();
    delay(400); // ignore the tap that opened it
    while (millis() - start < 60000) {
        esp_task_wdt_reset();
        uint16_t tx, ty;
        if (tft.getTouch(&tx, &ty)) break;
        if (hwPollKeyboard()) break;
        if (hwConsumeTrackball().clicked) break;
        delay(30);
    }
    uiForceRedraw();
    lv_obj_clear_flag(overlayApp, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(overlayApp);
}
// --- Offline OSM maps: SD /INTERmesh/maps/{z}/{x}/{y}.png + GPS ---
static void openMapsApp() {
    appClear("offline maps (OSM SD tiles)");
    double lat = lastGps.hasFix ? lastGps.lat : 42.03;
    double lon = lastGps.hasFix ? lastGps.lon : -97.42;
    appLabel(String(lastGps.hasFix ? "GPS fix" : "No GPS fix - Norfolk default") +
             "  " + String(lat, 4) + "," + String(lon, 4) +
             "\nTiles: /INTERmesh/maps/{z}/{x}/{y}.png\nDownload tiles on PC, copy to SD.", COL_MUTED, 10);
    for (int z : {10, 12, 14, 16}) {
        double n = pow(2.0, z);
        int x = (int)((lon + 180.0) / 360.0 * n);
        double lr = lat * 3.14159265 / 180.0;
        int y = (int)((1.0 - log(tan(lr) + 1.0 / cos(lr)) / 3.14159265) / 2.0 * n);
        String path = "/INTERmesh/maps/" + String(z) + "/" + String(x) + "/" + String(y) + ".png";
        bool have = SD.exists(path);
        lv_obj_t* b = appBtn("Zoom " + String(z) + " tile " + String(x) + "/" + String(y) +
                             (have ? "  [on SD]" : "  [missing]"), have ? COL_OK : COL_SURFACE);
        if (have) {
            static String ring[8]; static int ri = 0;
            ring[ri] = path; const char* k = ring[ri].c_str(); ri = (ri + 1) % 8;
            lv_obj_add_event_cb(b, [](lv_event_t* e) {
                showImageModal(String((const char*)lv_event_get_user_data(e)));
            }, LV_EVENT_CLICKED, (void*)k);
        }
    }
    appLabel("Tip: zoom 12 tile covers Norfolk area; pre-load z10-14 around home/travel.", COL_MUTED, 10);
}
// --- Weather+: hourly + radar cache ---
static void openWeatherApp() {
    appClear("weather+ hourly / radar");
    String cache = sdReadAll("/INTERmesh/weather_hourly.json", 16384);
    if (cache.length()) {
        JsonDocument doc;
        if (!deserializeJson(doc, cache)) {
            JsonArray tm = doc["hourly"]["time"];
            JsonArray tp = doc["hourly"]["temperature_2m"];
            JsonArray pp = doc["hourly"]["precipitation_probability"];
            String out = "Hourly (cached):\n";
            time_t now = time(nullptr); struct tm lt; localtime_r(&now, &lt);
            int startH = lt.tm_hour;
            for (int i = startH; i < startH + 12 && i < (int)tm.size(); i++) {
                const char* t = tm[i] | "";
                out += String(strlen(t) >= 16 ? t + 11 : t) + "  " +
                       String((int)lround(tp[i].as<float>())) + "F  rain " +
                       String((int)pp[i]) + "%\n";
            }
            appLabel(out, COL_TEXT, 10);
        }
    } else appLabel("No hourly cache yet. Tap Fetch (Wi-Fi).", COL_MUTED, 10);
    lv_obj_t* bF = appBtn("Fetch hourly forecast (cache SD)", COL_ACCENT);
    lv_obj_add_event_cb(bF, [](lv_event_t* e) {
        if (WiFi.status() != WL_CONNECTED) { uiToast("Connect Wi-Fi first"); return; }
        HTTPClient http; http.setTimeout(8000);
        const char* url = "https://api.open-meteo.com/v1/forecast?latitude=42.03&longitude=-97.42"
            "&hourly=temperature_2m,precipitation_probability&temperature_unit=fahrenheit"
            "&timezone=America%2FChicago&forecast_days=2";
        if (http.begin(url) && http.GET() == 200) {
            sdWriteAll("/INTERmesh/weather_hourly.json", http.getString());
            uiToast("Hourly cached");
        } else uiToast("Fetch failed");
        http.end();
        openWeatherApp();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* bR = appBtn("Radar tile (RainViewer, cache SD)", TILE_TEAL);
    lv_obj_add_event_cb(bR, [](lv_event_t* e) {
        String path = "/INTERmesh/radar.png";
        if (WiFi.status() == WL_CONNECTED) {
            // RainViewer public tile (Norfolk z7 approx x30 y47)
            HTTPClient http; http.setTimeout(10000);
            const char* url = "https://tilecache.rainviewer.com/v2/radar/nowcast_0/256/7/30/47/2/1_1.png";
            if (http.begin(url) && http.GET() == 200) {
                File f = SD.open(path, FILE_WRITE);
                if (f) { http.writeToStream(&f); f.close(); }
            }
            http.end();
        }
        if (SD.exists(path)) showImageModal(path);
        else uiToast("No radar cache - connect Wi-Fi");
    }, LV_EVENT_CLICKED, nullptr);
}
// --- Notes editor SD ---
static lv_obj_t* notesTa = nullptr;
static void openNotesApp() {
    appClear("notes (SD /INTERmesh/notes.txt)");
    notesTa = lv_textarea_create(appBody);
    lv_textarea_set_one_line(notesTa, false);
    lv_obj_set_width(notesTa, lv_pct(100));
    lv_obj_set_height(notesTa, 104);
    lv_obj_set_style_bg_color(notesTa, COL_BG, 0);
    lv_obj_set_style_text_color(notesTa, COL_TEXT, 0);
    lv_obj_set_style_border_color(notesTa, COL_BORDER, 0);
    lv_obj_set_style_radius(notesTa, 0, 0);
    String cur = sdReadAll("/INTERmesh/notes.txt", 4096);
    lv_textarea_set_text(notesTa, cur.length() ? cur.c_str() : "Type notes here...");
    lv_group_add_obj(navGroup, notesTa);
    lv_obj_t* b = appBtn("Save notes to SD", COL_OK);
    lv_obj_add_event_cb(b, [](lv_event_t* e) {
        bool ok = sdWriteAll("/INTERmesh/notes.txt", lv_textarea_get_text(notesTa));
        uiToast(ok ? "Notes saved" : "Save failed (SD?)");
    }, LV_EVENT_CLICKED, nullptr);
}
// --- MP3 music player SD ---
static void openMusicApp() {
    appClear("music (SD /INTERmesh/music/*.mp3)");
    if (musicNow.length()) appLabel("Playing: " + musicNow, COL_ACCENT, 10);
    lv_obj_t* bStop = appBtn("Stop", COL_DANGER);
    lv_obj_set_style_text_color(lv_obj_get_child(bStop, 0), COL_TEXT, 0);
    lv_obj_add_event_cb(bStop, [](lv_event_t* e) { musicStop(); openMusicApp(); },
                        LV_EVENT_CLICKED, nullptr);
    auto files = sdListDir("/INTERmesh/music", ".mp3");
    if (files.empty()) appLabel("No MP3s. Copy files to /INTERmesh/music/ on SD.", COL_MUTED, 10);
    for (auto& f : files) {
        String name = f.substring(f.lastIndexOf('/') + 1);
        lv_obj_t* b = appBtn(name, COL_SURFACE);
        lv_obj_set_style_text_color(lv_obj_get_child(b, 0), COL_TEXT, 0);
        static String ring[16]; static int ri = 0;
        ring[ri] = f; const char* k = ring[ri].c_str(); ri = (ri + 1) % 16;
        lv_obj_add_event_cb(b, [](lv_event_t* e) {
            String path = (const char*)lv_event_get_user_data(e);
            uiToast(musicPlay(path) ? "Playing" : "Play failed");
            openMusicApp();
        }, LV_EVENT_CLICKED, (void*)k);
    }
}
// --- Photo viewer SD ---
static void openPhotosApp() {
    appClear("photos (SD /INTERmesh/photos)");
    auto files = sdListDir("/INTERmesh/photos", ".jpg", ".png");
    auto more = sdListDir("/INTERmesh/photos", ".jpeg");
    files.insert(files.end(), more.begin(), more.end());
    if (files.empty()) appLabel("No photos. Copy JPG/PNG to /INTERmesh/photos/ on SD.", COL_MUTED, 10);
    for (auto& f : files) {
        String name = f.substring(f.lastIndexOf('/') + 1);
        lv_obj_t* b = appBtn(name, COL_SURFACE);
        lv_obj_set_style_text_color(lv_obj_get_child(b, 0), COL_TEXT, 0);
        static String ring[16]; static int ri = 0;
        ring[ri] = f; const char* k = ring[ri].c_str(); ri = (ri + 1) % 16;
        lv_obj_add_event_cb(b, [](lv_event_t* e) {
            showImageModal(String((const char*)lv_event_get_user_data(e)));
        }, LV_EVENT_CLICKED, (void*)k);
    }
}
// --- Ham tools ---
static const char* DEFAULT_REPEATERS = R"JSON({"note":"Sample/editable - verify before use. Add your repeaters.","repeaters":[
{"call":"W0NE","freq":146.760,"offset":-0.6,"tone":123.0,"city":"Norfolk NE","lat":42.03,"lon":-97.42},
{"call":"K0NE","freq":147.030,"offset":0.6,"tone":123.0,"city":"Norfolk NE","lat":42.05,"lon":-97.40},
{"call":"W0OMA","freq":146.940,"offset":-0.6,"tone":131.8,"city":"Omaha NE","lat":41.26,"lon":-95.93},
{"call":"K0LNK","freq":146.850,"offset":-0.6,"tone":123.0,"city":"Lincoln NE","lat":40.81,"lon":-96.70},
{"call":"W0SUX","freq":146.970,"offset":-0.6,"tone":110.9,"city":"Sioux City IA","lat":42.50,"lon":-96.40}
]})JSON";
static double distKm(double la1, double lo1, double la2, double lo2) {
    double dLa = (la2 - la1) * 111.0;
    double dLo = (lo2 - lo1) * 85.0;
    return sqrt(dLa * dLa + dLo * dLo);
}
static void openHamApp() {
    appClear("ham tools");
    if (!SD.exists("/INTERmesh/repeaters.json"))
        sdWriteAll("/INTERmesh/repeaters.json", DEFAULT_REPEATERS);
    appLabel("Nearest repeaters (SD repeaters.json, sample - verify):", COL_ACCENT, 10);
    JsonDocument doc;
    String js = sdReadAll("/INTERmesh/repeaters.json", 16384);
    double lat = lastGps.hasFix ? lastGps.lat : 42.03;
    double lon = lastGps.hasFix ? lastGps.lon : -97.42;
    if (!deserializeJson(doc, js)) {
        struct R { String txt; double d; };
        std::vector<R> rs;
        for (JsonObject r : doc["repeaters"].as<JsonArray>()) {
            double d = distKm(lat, lon, r["lat"] | 0.0, r["lon"] | 0.0);
            char buf[96];
            snprintf(buf, sizeof(buf), "%s %.3f %+.1f tone %.1f %s %.0fkm",
                     (const char*)(r["call"] | "?"), (double)(r["freq"] | 0.0),
                     (double)(r["offset"] | 0.0), (double)(r["tone"] | 0.0),
                     (const char*)(r["city"] | ""), d);
            rs.push_back({buf, d});
        }
        std::sort(rs.begin(), rs.end(), [](const R& a, const R& b) { return a.d < b.d; });
        for (size_t i = 0; i < rs.size() && i < 6; i++) appLabel(rs[i].txt, COL_TEXT, 10);
    }
    lv_obj_t* bBand = appBtn("Band conditions (hamqsl, Wi-Fi)", COL_ACCENT);
    lv_obj_add_event_cb(bBand, [](lv_event_t* e) {
        if (WiFi.status() != WL_CONNECTED) { uiToast("Connect Wi-Fi first"); return; }
        HTTPClient http; http.setTimeout(8000);
        String out = "Band conditions fetch failed";
        if (http.begin("https://www.hamqsl.com/solarxml.php") && http.GET() == 200) {
            String x = http.getString();
            auto grab = [&](const char* tag) {
                int a = x.indexOf(String("<") + tag + ">");
                if (a < 0) return String("-");
                a += strlen(tag) + 2;
                int b = x.indexOf('<', a);
                return x.substring(a, b);
            };
            out = "SFI " + grab("solarflux") + "  A " + grab("aindex") +
                  "  K " + grab("kindex") + "\nSunspots " + grab("sunspots") +
                  "  Xray " + grab("xray");
            // band day/night conditions
            int idx = 0;
            while ((idx = x.indexOf("band name=", idx)) >= 0 && out.length() < 400) {
                int q1 = x.indexOf('"', idx), q2 = x.indexOf('"', q1 + 1);
                int t1 = x.indexOf("time=", idx);
                int tq1 = x.indexOf('"', t1), tq2 = x.indexOf('"', tq1 + 1);
                int gt = x.indexOf('>', idx), lt = x.indexOf('<', gt);
                out += "\n" + x.substring(q1 + 1, q2) + " " + x.substring(tq1 + 1, tq2) +
                       ": " + x.substring(gt + 1, lt);
                idx = lt;
            }
            sdWriteAll("/INTERmesh/band.txt", out);
        }
        http.end();
        appClear("band conditions");
        appLabel(out, COL_TEXT, 10);
        lv_obj_t* bb = appBtn("Back to ham tools", COL_SURFACE);
        lv_obj_set_style_text_color(lv_obj_get_child(bb, 0), COL_TEXT, 0);
        lv_obj_add_event_cb(bb, [](lv_event_t* e2) { openHamApp(); }, LV_EVENT_CLICKED, nullptr);
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* bDx = appBtn("DX cluster spots (telnet, Wi-Fi)", TILE_TEAL);
    lv_obj_add_event_cb(bDx, [](lv_event_t* e) {
        if (WiFi.status() != WL_CONNECTED) { uiToast("Connect Wi-Fi first"); return; }
        WiFiClient c; c.setTimeout(5);
        String out = "DX cluster connect failed";
        if (c.connect("dxc.nc7j.com", 7373)) {
            c.print("KF0TQR\r\n");
            uint32_t start = millis();
            String buf;
            while (millis() - start < 5000 && buf.length() < 4096) {
                while (c.available()) buf += (char)c.read();
                esp_task_wdt_reset(); delay(50);
            }
            c.stop();
            out = "";
            int lines = 0, pos = buf.length();
            while (pos > 0 && lines < 14) {
                int prev = buf.lastIndexOf('\n', pos - 2);
                String line = buf.substring(prev + 1, pos); line.trim();
                if (line.startsWith("DX de")) { out = line + "\n" + out; lines++; }
                pos = prev;
            }
            if (!out.length()) out = "Connected, no spots yet - try again";
            else sdWriteAll("/INTERmesh/dx.txt", out);
        }
        appClear("dx cluster");
        appLabel(out, COL_TEXT, 10);
        lv_obj_t* bb = appBtn("Back to ham tools", COL_SURFACE);
        lv_obj_set_style_text_color(lv_obj_get_child(bb, 0), COL_TEXT, 0);
        lv_obj_add_event_cb(bb, [](lv_event_t* e2) { openHamApp(); }, LV_EVENT_CLICKED, nullptr);
    }, LV_EVENT_CLICKED, nullptr);
}
// --- Ukrainian phrasebook / flashcards ---
static const char* DEFAULT_PHRASES = R"JSON({"phrases":[
["Hello","Pryvit","pry-VEET"],["Good morning","Dobroho ranku","dob-RO-ho RAN-koo"],
["Thank you","Diakuyu","DYAH-koo-yoo"],["Please","Bud laska","bood LAHS-kah"],
["Yes","Tak","tahk"],["No","Ni","nee"],["Goodbye","Do pobachennia","do po-bah-CHEN-nyah"],
["How are you?","Yak spravy?","yahk SPRAH-vy"],["I am fine","U mene vse dobre","oo MEH-neh vseh DOB-reh"],
["My name is Collin","Mene zvaty Collin","meh-NEH ZVAH-ty"],
["I am from Nebraska","Ya z Nebrasky","yah z neb-RAHS-ky"],
["I am learning Ukrainian","Ya vyvchaiu ukrainsku","yah vyv-CHAH-yoo oo-kra-YEEN-skoo"],
["Excuse me","Vybachte","vy-BAHCH-teh"],["Sorry","Vybach","VY-bahch"],
["Where is...?","De znakhodytsia...?","deh znah-KHO-dyt-syah"],
["How much?","Skilky koshtuie?","SKEEL-ky kosh-TOO-yeh"],
["Water","Voda","vo-DAH"],["Food","Yizha","YEE-zhah"],["Help!","Dopomozhit!","do-po-mo-ZHEET"],
["I love Ukraine","Ya liubliu Ukrainu","yah lyoo-BLYOO oo-kra-YEE-noo"],
["Glory to Ukraine","Slava Ukraini","SLAH-vah oo-kra-YEE-nee"],
["Good night","Nadobranich","nah-dob-RAH-neech"],["See you later","Do zustrichi","do ZOOS-tree-chee"],
["Radio","Radio","RAH-dee-o"],["Callsign","Pozyvnyi","po-zyv-NYI"],
["Family","Rodyna","ro-DY-nah"],["Grandmother","Babusia","bah-BOO-syah"],
["Village","Selo","se-LO"],["City","Misto","MEES-to"],["Friend","Druh","drooh"]
]})JSON";
static int flashIdx = 0;
static bool flashShowAnswer = false;
static void openUkrainianApp() {
    appClear("ukrainian phrasebook");
    if (!SD.exists("/INTERmesh/phrasebook.json"))
        sdWriteAll("/INTERmesh/phrasebook.json", DEFAULT_PHRASES);
    JsonDocument doc;
    String js = sdReadAll("/INTERmesh/phrasebook.json", 16384);
    if (deserializeJson(doc, js)) { appLabel("phrasebook.json unreadable", COL_DANGER, 10); return; }
    JsonArray arr = doc["phrases"];
    if (!arr.size()) { appLabel("No phrases", COL_MUTED, 10); return; }
    flashIdx = ((flashIdx % (int)arr.size()) + arr.size()) % arr.size();
    JsonArray p = arr[flashIdx];
    appLabel("Flashcard " + String(flashIdx + 1) + "/" + String(arr.size()), COL_MUTED, 10);
    appLabel(String((const char*)(p[0] | "")), COL_TEXT, 14);
    if (flashShowAnswer)
        appLabel(String((const char*)(p[1] | "")) + "\n[" + String((const char*)(p[2] | "")) + "]",
                 COL_ACCENT, 14);
    lv_obj_t* bFlip = appBtn(flashShowAnswer ? "Hide answer" : "Show answer", COL_OK);
    lv_obj_add_event_cb(bFlip, [](lv_event_t* e) { flashShowAnswer = !flashShowAnswer; openUkrainianApp(); },
                        LV_EVENT_CLICKED, nullptr);
    lv_obj_t* bNext = appBtn("Next card >", COL_ACCENT);
    lv_obj_add_event_cb(bNext, [](lv_event_t* e) { flashIdx++; flashShowAnswer = false; openUkrainianApp(); },
                        LV_EVENT_CLICKED, nullptr);
    lv_obj_t* bList = appBtn("All phrases list", COL_SURFACE);
    lv_obj_set_style_text_color(lv_obj_get_child(bList, 0), COL_TEXT, 0);
    lv_obj_add_event_cb(bList, [](lv_event_t* e) {
        appClear("ukrainian phrases");
        JsonDocument d2;
        if (!deserializeJson(d2, sdReadAll("/INTERmesh/phrasebook.json", 16384))) {
            for (JsonArray q : d2["phrases"].as<JsonArray>())
                appLabel(String((const char*)(q[0] | "")) + " = " + String((const char*)(q[1] | "")),
                         COL_TEXT, 10);
        }
        lv_obj_t* bb = appBtn("Back to flashcards", COL_OK);
        lv_obj_add_event_cb(bb, [](lv_event_t* e2) { openUkrainianApp(); }, LV_EVENT_CLICKED, nullptr);
    }, LV_EVENT_CLICKED, nullptr);
}
// --- Chat history archive searchable ---
static lv_obj_t* archiveSearch = nullptr;
static void archiveSearchRun() {
    String q = archiveSearch ? String(lv_textarea_get_text(archiveSearch)) : String("");
    q.trim(); q.toLowerCase();
    appClear("chat archive search");
    appLabel(q.length() ? "Results for: " + q : "Type search, tap Search", COL_MUTED, 10);
    int hits = 0;
    for (const char* path : {"/INTERmesh/irc_log.txt", "/INTERmesh/aprs_log.txt", "/INTERmesh/chatlog.txt"}) {
        String data = sdReadAll(path, 65536);
        int pos = 0;
        while (pos < (int)data.length() && hits < 30) {
            int nl = data.indexOf('\n', pos);
            if (nl < 0) nl = data.length();
            String line = data.substring(pos, nl);
            String low = line; low.toLowerCase();
            if (line.length() && (!q.length() || low.indexOf(q) >= 0)) {
                appLabel(String(path).substring(11) + " " + emojiRender(line), COL_TEXT, 10);
                hits++;
            }
            pos = nl + 1;
        }
    }
    if (!hits) appLabel("No matches in SD logs", COL_MUTED, 10);
    lv_obj_t* bb = appBtn("Search again", COL_OK);
    lv_obj_add_event_cb(bb, [](lv_event_t* e) { openArchiveApp(); }, LV_EVENT_CLICKED, nullptr);
}
static void openArchiveApp() {
    appClear("chat history archive");
    appLabel("Search IRC/APRS logs on SD:", COL_MUTED, 10);
    archiveSearch = lv_textarea_create(appBody);
    lv_textarea_set_one_line(archiveSearch, true);
    lv_textarea_set_placeholder_text(archiveSearch, "keyword / nick / callsign");
    lv_obj_set_width(archiveSearch, lv_pct(100));
    lv_obj_set_height(archiveSearch, 30);
    lv_obj_set_style_bg_color(archiveSearch, COL_BG, 0);
    lv_obj_set_style_text_color(archiveSearch, COL_TEXT, 0);
    lv_obj_set_style_border_color(archiveSearch, COL_BORDER, 0);
    lv_obj_set_style_radius(archiveSearch, 0, 0);
    lv_group_add_obj(navGroup, archiveSearch);
    lv_obj_t* b = appBtn("Search archive", COL_ACCENT);
    lv_obj_add_event_cb(b, [](lv_event_t* e) { archiveSearchRun(); }, LV_EVENT_CLICKED, nullptr);
}
static void openExtraApp(int id) {
    switch (id) {
        case 0: openMapsApp(); break;
        case 1: openWeatherApp(); break;
        case 2: openNotesApp(); break;
        case 3: openMusicApp(); break;
        case 4: openPhotosApp(); break;
        case 5: openHamApp(); break;
        case 6: openUkrainianApp(); break;
        case 7: openArchiveApp(); break;
    }
}

void uiInit(AppConfig* cfg) {
    gCfg = cfg;
    Serial.printf("[BOOT] uiInit heap int=%u psram=%u safe=%d\n",
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (int)gIntermeshSafeMode);
    lv_init();
    bootYield();

    size_t bufPixels = 320 * 20;
    buf1 = (lv_color_t*)heap_caps_malloc(bufPixels * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf1) { bufPixels = 320 * 10; buf1 = (lv_color_t*)heap_caps_malloc(bufPixels * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
    Serial.printf("[BOOT] lvgl drawbuf=%p px=%u\n", (void*)buf1, (unsigned)bufPixels);
    lv_disp_draw_buf_init(&drawBuf, buf1, nullptr, bufPixels);

    static lv_disp_drv_t dispDrv;
    lv_disp_drv_init(&dispDrv);
    dispDrv.hor_res  = 320;
    dispDrv.ver_res  = 240;
    dispDrv.flush_cb = lvFlushCb;
    dispDrv.draw_buf = &drawBuf;
    lv_disp_drv_register(&dispDrv);

    navGroup = lv_group_create();
    lv_group_set_default(navGroup);

    static lv_indev_drv_t touchDrv;
    lv_indev_drv_init(&touchDrv);
    touchDrv.type    = LV_INDEV_TYPE_POINTER;
    touchDrv.read_cb = lvTouchReadCb;
    lv_indev_drv_register(&touchDrv);

    static lv_indev_drv_t tbDrv;
    lv_indev_drv_init(&tbDrv);
    tbDrv.type    = LV_INDEV_TYPE_ENCODER;
    tbDrv.read_cb = lvTrackballReadCb;
    lv_indev_t* tbIndev = lv_indev_drv_register(&tbDrv);
    lv_indev_set_group(tbIndev, navGroup);

    static lv_indev_drv_t kbDrv;
    lv_indev_drv_init(&kbDrv);
    kbDrv.type    = LV_INDEV_TYPE_KEYPAD;
    kbDrv.read_cb = lvKeyboardReadCb;
    lv_indev_t* kbIndev = lv_indev_drv_register(&kbDrv);
    lv_indev_set_group(kbIndev, navGroup);

    lv_obj_t* scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_pad_all(scr, 0, 0);
    drawMeshBackground(scr);

    // ---- Top Status Bar (26px): Metro black, thin white bottom border,
    // white letters/icons, same info. Fixed label widths below keep the
    // amber SAFE / TCP:OFF / BLE:OFF safe-mode readout neatly in bounds.
    lv_obj_t* bar = lv_obj_create(scr);
    lv_obj_set_size(bar, 320, 26);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(bar, COL_BG, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(bar, COL_TEXT, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_hor(bar, 5, 0);
    lv_obj_set_style_pad_top(bar, 2, 0);
    lv_obj_set_style_pad_bottom(bar, 1, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t* brandBox = lv_obj_create(bar);
    lv_obj_set_size(brandBox, LV_SIZE_CONTENT, 20);
    lv_obj_set_style_bg_opa(brandBox, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(brandBox, 0, 0);
    lv_obj_set_style_pad_all(brandBox, 0, 0);
    lv_obj_set_style_pad_column(brandBox, 4, 0);
    lv_obj_set_flex_flow(brandBox, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(brandBox, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t* miniIcon = lv_img_create(brandBox);
    lv_img_set_src(miniIcon, &IMG_INTERMESH_MINI);
    makePill(brandBox, "INTERmesh", COL_TEXT);

    lblWifi = makePill(bar, "WiFi:--", COL_TEXT, 42);
    lblTcp  = makePill(bar, "TCP:--", COL_TEXT, 44);
    lblBle  = makePill(bar, "BLE:--", COL_TEXT, 44);
    lblGps  = makePill(bar, "G:--", COL_TEXT, 30);
    // Apple-style battery: outline + nub, fill level, % number inside
    {
        lv_obj_t* batBox = lv_obj_create(bar);
        lv_obj_set_size(batBox, 46, 18);
        lv_obj_set_style_bg_opa(batBox, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(batBox, 0, 0);
        lv_obj_set_style_pad_all(batBox, 0, 0);
        lv_obj_clear_flag(batBox, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t* shell = lv_obj_create(batBox);
        lv_obj_set_size(shell, 40, 16);
        lv_obj_align(shell, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_bg_opa(shell, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(shell, COL_BG, 0);
        lv_obj_set_style_border_color(shell, COL_TEXT, 0);
        lv_obj_set_style_border_width(shell, 1, 0);
        lv_obj_set_style_radius(shell, 0, 0);
        lv_obj_set_style_pad_all(shell, 1, 0);
        lv_obj_clear_flag(shell, LV_OBJ_FLAG_SCROLLABLE);
        batFill = lv_obj_create(shell);
        lv_obj_set_size(batFill, 36, 12);
        lv_obj_align(batFill, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_bg_color(batFill, COL_TEXT, 0);
        lv_obj_set_style_bg_opa(batFill, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(batFill, 0, 0);
        lv_obj_set_style_radius(batFill, 0, 0);
        lv_obj_clear_flag(batFill, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t* nub = lv_obj_create(batBox);
        lv_obj_set_size(nub, 3, 7);
        lv_obj_align(nub, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_bg_color(nub, COL_TEXT, 0);
        lv_obj_set_style_bg_opa(nub, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(nub, 0, 0);
        lv_obj_set_style_radius(nub, 0, 0);
        lblBat = lv_label_create(shell);
        lv_label_set_text(lblBat, "--%");
        lv_obj_set_style_text_font(lblBat, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(lblBat, COL_BG, 0); // black % on white fill
        lv_obj_center(lblBat);
    }

    // ---- Metro TabView: no bottom icon row. Content gets 188px
    // (was 182px under the old 32px nav); one slim 26px bar below holds
    // only the centered four-square Metro icon.
    tabview = lv_tabview_create(scr, LV_DIR_BOTTOM, 0);
    lv_obj_set_size(tabview, 320, 188);
    lv_obj_align(tabview, LV_ALIGN_TOP_MID, 0, 26);
    lv_obj_set_style_bg_opa(tabview, LV_OPA_TRANSP, 0);
    // No swipe page navigation (removed for memory/simplicity): pages
    // change only via Home tiles, the app drawer, and the four-square
    // Metro icon. Kill tabview content scrolling so drags cannot page.
    lv_obj_clear_flag(lv_tabview_get_content(tabview), LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* tabBtns = lv_tabview_get_tab_btns(tabview);
    lv_obj_add_flag(tabBtns, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(tabBtns, LV_OBJ_FLAG_CLICKABLE);

    // Single centered Metro button: tap = Home, tap on Home = app list.
    lv_obj_t* metroBar = lv_obj_create(scr);
    lv_obj_set_size(metroBar, 320, 26);
    lv_obj_align(metroBar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(metroBar, COL_BG, 0);
    lv_obj_set_style_bg_opa(metroBar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(metroBar, 0, 0);
    lv_obj_set_style_radius(metroBar, 0, 0);
    lv_obj_set_style_pad_all(metroBar, 0, 0);
    lv_obj_clear_flag(metroBar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* metroBtn = lv_btn_create(metroBar);
    lv_obj_set_size(metroBtn, 64, 26);
    lv_obj_align(metroBtn, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(metroBtn, COL_BG, 0);
    lv_obj_set_style_bg_color(metroBtn, COL_SURFACE, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(metroBtn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(metroBtn, 0, 0);
    lv_obj_set_style_radius(metroBtn, 0, 0);
    lv_obj_set_style_shadow_width(metroBtn, 0, 0);
    lv_obj_set_style_pad_all(metroBtn, 0, 0);
    lv_group_add_obj(navGroup, metroBtn);
    lv_obj_add_event_cb(metroBtn, [](lv_event_t* e) {
        if (!tabview) return;
        uint32_t cur = lv_tabview_get_tab_act(tabview);
        lv_tabview_set_act(tabview, cur == 0 ? 6 : 0, LV_ANIM_ON);
    }, LV_EVENT_CLICKED, nullptr);
    // Four white squares (8px + 2px gap), as in the user's Metro image.
    for (int i = 0; i < 4; i++) {
        lv_obj_t* sq = lv_obj_create(metroBtn);
        lv_obj_set_size(sq, 8, 8);
        lv_obj_align(sq, LV_ALIGN_CENTER, (i % 2) ? 5 : -5, (i / 2) ? 5 : -5);
        lv_obj_set_style_bg_color(sq, COL_TEXT, 0);
        lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(sq, 0, 0);
        lv_obj_set_style_radius(sq, 0, 0);
        lv_obj_set_style_pad_all(sq, 0, 0);
        lv_obj_clear_flag(sq, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(sq, LV_OBJ_FLAG_SCROLLABLE);
        metroSquares[i] = sq;
    }

    lv_obj_t* tHome = lv_tabview_add_tab(tabview, LV_SYMBOL_HOME);
    lv_obj_t* tChats = lv_tabview_add_tab(tabview, LV_SYMBOL_ENVELOPE);
    lv_obj_t* tPeers = lv_tabview_add_tab(tabview, LV_SYMBOL_LIST);
    lv_obj_t* tChan = lv_tabview_add_tab(tabview, "#");
    lv_obj_t* tRadio = lv_tabview_add_tab(tabview, LV_SYMBOL_WIFI);
    lv_obj_t* tSetup = lv_tabview_add_tab(tabview, LV_SYMBOL_SETTINGS);
    lv_obj_t* tApps = lv_tabview_add_tab(tabview, LV_SYMBOL_GPS);
    lv_obj_t* tContacts = lv_tabview_add_tab(tabview, LV_SYMBOL_CALL);
    lv_obj_t* tIrc = lv_tabview_add_tab(tabview, LV_SYMBOL_KEYBOARD);   // tab 8
    lv_obj_t* tAprs = lv_tabview_add_tab(tabview, LV_SYMBOL_GPS);       // tab 9
    for (lv_obj_t* pg : {tHome, tChats, tPeers, tChan, tRadio, tSetup, tApps, tContacts, tIrc, tAprs})
        lv_obj_set_style_bg_opa(pg, LV_OPA_TRANSP, 0);


    // ================= HOME DASHBOARD (WadaMesh-style) =================
    lv_obj_set_style_pad_all(tHome, 4, 0);
    lv_obj_clear_flag(tHome, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(tHome, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tHome, 5, 0);
    auto dashCard = [&](lv_obj_t* parent, int w, int h, lv_color_t col) {
        lv_obj_t* c = lv_btn_create(parent);
        lv_obj_set_size(c, w, h);
        lv_obj_set_style_bg_color(c, col, 0);
        lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(c, 0, 0);
        lv_obj_set_style_radius(c, 0, 0);
        lv_obj_set_style_shadow_width(c, 0, 0);
        lv_obj_set_style_pad_all(c, 8, 0);
        applyMetroFocus(c);
        lv_group_add_obj(navGroup, c);
        return c;
    };
    auto goTab = [](lv_event_t* e) {
        flipOpenTab(lv_event_get_target(e),
                    (uint32_t)(uintptr_t)lv_event_get_user_data(e));
    };
    lv_obj_t* row1 = lv_obj_create(tHome);
    lv_obj_set_size(row1, lv_pct(100), 52);
    lv_obj_set_style_bg_opa(row1, LV_OPA_TRANSP, 0); lv_obj_set_style_border_width(row1, 0, 0);
    lv_obj_set_style_pad_all(row1, 0, 0); lv_obj_set_flex_flow(row1, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row1, 5, 0);
    lv_obj_t* cPub = dashCard(row1, 168, 52, TILE_COBALT); tilePublic = cPub;
    lv_obj_add_event_cb(cPub, goTab, LV_EVENT_CLICKED, (void*)(uintptr_t)8); // IRC app
    lblHomePublic = lv_label_create(cPub);
    lv_label_set_text(lblHomePublic, "irc chat\nLibera #hamradio");
    lv_label_set_long_mode(lblHomePublic, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lblHomePublic, 152);
    lv_obj_set_style_text_color(lblHomePublic, COL_TEXT, 0);
    lv_obj_set_style_text_font(lblHomePublic, &lv_font_montserrat_12, 0);
    lv_obj_t* cUnread = dashCard(row1, 132, 52, TILE_MAGENTA); tileMessages = cUnread;
    lv_obj_add_event_cb(cUnread, goTab, LV_EVENT_CLICKED, (void*)(uintptr_t)8); // IRC
    lblHomeUnread = lv_label_create(cUnread);
    lv_label_set_text(lblHomeUnread, LV_SYMBOL_ENVELOPE " 0 unread");
    lv_label_set_long_mode(lblHomeUnread, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lblHomeUnread, 118);
    lv_obj_set_style_text_color(lblHomeUnread, COL_TEXT, 0);
    lv_obj_t* row2 = lv_obj_create(tHome);
    lv_obj_set_size(row2, lv_pct(100), 74);
    lv_obj_set_style_bg_opa(row2, LV_OPA_TRANSP, 0); lv_obj_set_style_border_width(row2, 0, 0);
    lv_obj_set_style_pad_all(row2, 0, 0); lv_obj_set_flex_flow(row2, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row2, 5, 0);
    // Larger clock tile: time and date on separate lines, no truncation.
    lv_obj_t* cClock = dashCard(row2, 126, 74, TILE_PURPLE); tileClock = cClock;
    lv_obj_set_flex_flow(cClock, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(cClock, 2, 0);
    lblHomeClock = lv_label_create(cClock);
    lv_label_set_text(lblHomeClock, "--:--");
    lv_obj_set_width(lblHomeClock, 110);
    lv_obj_set_style_text_font(lblHomeClock, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lblHomeClock, COL_TEXT, 0);
    lblHomeDate = lv_label_create(cClock);
    lv_label_set_text(lblHomeDate, "syncing time");
    lv_obj_set_width(lblHomeDate, 110);
    lv_obj_set_style_text_font(lblHomeDate, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lblHomeDate, COL_TEXT, 0);
    lv_obj_t* cWx = dashCard(row2, 174, 74, TILE_TEAL); tileWeather = cWx;
    lv_obj_add_event_cb(cWx, [](lv_event_t* e) {
        const auto& st = transport.stats();
        if (!st.wifiConnected) {
            // No WiFi: weather tap = WiFi connect page (scan + password)
            flipOpenTab(lv_event_get_target(e), 5); // Setup tab
            transport.startWifiScan();
            if (lblWifiScan) lv_label_set_text(lblWifiScan, "Scanning for Wi-Fi networks...");
            refreshWifiList();
            uiToast("Connect Wi-Fi for weather");
            return;
        }
        // Connected: 7-day detail overlay
        if (overlayWx && lblWxDetail) {
            String t = "7-day forecast";
            if (st.cityLabel.length()) t += " - " + st.cityLabel;
            t += "\n";
            if (!st.wxValid) t += "Weather loading...";
            else {
                const char* dn[7] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
                time_t now = time(nullptr); struct tm lt; localtime_r(&now, &lt);
                char line[64];
                // Compact: title + Today + 6 rows = 8 lines, Close visible
                snprintf(line, sizeof(line), "Today  H%d  L%d  %s\n",
                         st.wxHi[0], st.wxLo[0], wxTag(st.wxCode[0], true));
                t += line;
                for (int i = 1; i < 7; i++) {
                    snprintf(line, sizeof(line), "%s  H%d  L%d  %s\n",
                             dn[(lt.tm_wday + i) % 7], st.wxHi[i], st.wxLo[i], wxTag(st.wxCode[i], true));
                    t += line;
                }
            }
            lv_label_set_text(lblWxDetail, t.c_str());
            lv_obj_clear_flag(overlayWx, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(overlayWx);
        }
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_set_flex_flow(cWx, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(cWx, 1, 0);
    lv_obj_t* wxTop = lv_obj_create(cWx);
    lv_obj_set_size(wxTop, lv_pct(100), 30);
    lv_obj_set_style_bg_opa(wxTop, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(wxTop, 0, 0);
    lv_obj_set_style_pad_all(wxTop, 0, 0);
    lv_obj_set_style_pad_column(wxTop, 4, 0);
    lv_obj_set_flex_flow(wxTop, LV_FLEX_FLOW_ROW);
    wxIconCanvas = lv_canvas_create(wxTop);
    lv_obj_set_size(wxIconCanvas, 30, 30);
    lblHomeWeather = lv_label_create(wxTop);
    lv_label_set_text(lblHomeWeather, "Weather --");
    lv_label_set_long_mode(lblHomeWeather, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lblHomeWeather, 122);
    lv_obj_set_style_text_color(lblHomeWeather, COL_TEXT, 0);
    lv_obj_set_style_text_font(lblHomeWeather, &lv_font_montserrat_14, 0);
    lv_obj_t* row3 = lv_obj_create(tHome);
    lv_obj_set_size(row3, lv_pct(100), 38);
    lv_obj_set_style_bg_opa(row3, LV_OPA_TRANSP, 0); lv_obj_set_style_border_width(row3, 0, 0);
    lv_obj_set_style_pad_all(row3, 0, 0); lv_obj_set_flex_flow(row3, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row3, 5, 0);
    const char* quickNames[3] = {"aprs-is", "irc channels", "apps >"};
    const int quickTabs[3] = {9, 8, 6};
    const lv_color_t quickCols[3] = {COL_WARN, COL_OK, COL_ACCENT};
    for (int i = 0; i < 3; i++) {
        lv_obj_t* c = dashCard(row3, 100, 38, quickCols[i]);
        lv_obj_add_event_cb(c, goTab, LV_EVENT_CLICKED, (void*)(uintptr_t)quickTabs[i]);
        if (i == 1) tileNearest = c;
        lv_obj_t* l = lv_label_create(c);
        if (i == 0) { lblHomeNear = l; lv_label_set_text(l, "aprs-is\nKF0TQR-7"); }
        else lv_label_set_text(l, quickNames[i]);
        lv_obj_set_style_text_color(l, COL_TEXT, 0);
        lv_obj_center(l);
    }

    // ================= METRO APP DRAWER (four-square icon / apps tile) =================
    // Windows Phone style: square accent icon + lowercase name, black bg.
    lv_obj_set_style_pad_all(tApps, 4, 0);
    lv_obj_set_flex_flow(tApps, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tApps, 4, 0);
    lv_obj_set_scroll_dir(tApps, LV_DIR_VER); // drawer scrolls (15 apps)
    auto appRow = [&](const char* icon, const char* name, lv_color_t col) {
        lv_obj_t* row = lv_btn_create(tApps);
        lv_obj_set_size(row, lv_pct(100), 30);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_radius(row, 0, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        applyMetroFocus(row);
        lv_group_add_obj(navGroup, row);
        lv_obj_t* sq = lv_obj_create(row);
        lv_obj_set_size(sq, 30, 30);
        lv_obj_align(sq, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_bg_color(sq, col, 0);
        lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(sq, 0, 0);
        lv_obj_set_style_radius(sq, 0, 0);
        lv_obj_set_style_pad_all(sq, 0, 0);
        lv_obj_clear_flag(sq, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(sq, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t* ic = lv_label_create(sq);
        lv_label_set_text(ic, icon);
        lv_obj_set_style_text_font(ic, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(ic, COL_TEXT, 0);
        lv_obj_center(ic);
        lv_obj_t* nm = lv_label_create(row);
        lv_label_set_text(nm, name);
        lv_obj_set_style_text_font(nm, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(nm, COL_TEXT, 0);
        lv_obj_align(nm, LV_ALIGN_LEFT_MID, 40, 0);
        return row;
    };
    struct AppRow { const char* icon; const char* name; lv_color_t col; int tab; };
    const AppRow appRows[15] = {
        {LV_SYMBOL_KEYBOARD, "irc chat", TILE_PURPLE, 8},
        {LV_SYMBOL_GPS, "aprs-is", COL_WARN, 9},
        {LV_SYMBOL_WIFI, "wi-fi & radio", COL_WARN, 4},
        {LV_SYMBOL_SETTINGS, "settings", TILE_PURPLE, 5},
        {LV_SYMBOL_HOME, "home", COL_ACCENT, 0},
        {LV_SYMBOL_GPS, "maps", TILE_TEAL, -1},
        {LV_SYMBOL_ENVELOPE, "messages (log)", TILE_MAGENTA, 1},
        {LV_SYMBOL_GPS, "offline maps", TILE_TEAL, -10},
        {LV_SYMBOL_IMAGE, "weather+", COL_ACCENT, -11},
        {LV_SYMBOL_EDIT, "notes", TILE_LIME, -12},
        {LV_SYMBOL_AUDIO, "music", TILE_MAGENTA, -13},
        {LV_SYMBOL_IMAGE, "photos", TILE_PURPLE, -14},
        {LV_SYMBOL_CALL, "ham tools", COL_WARN, -15},
        {LV_SYMBOL_KEYBOARD, "ukrainian", TILE_COBALT, -16},
        {LV_SYMBOL_LIST, "chat archive", COL_OK, -17},
    };
    for (int i = 0; i < 15; i++) {
        lv_obj_t* row = appRow(appRows[i].icon, appRows[i].name, appRows[i].col);
        if (appRows[i].tab >= 0) {
            lv_obj_add_event_cb(row, goTab, LV_EVENT_CLICKED, (void*)(uintptr_t)appRows[i].tab);
        } else if (appRows[i].tab == -1) { // maps overlay
            lv_obj_add_event_cb(row, [](lv_event_t* e) {
                if (overlayMap) {
                    lv_obj_clear_flag(overlayMap, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_move_foreground(overlayMap);
                    transport.cacheMapTile();
                }
            }, LV_EVENT_CLICKED, nullptr);
        } else if (appRows[i].tab <= -10) { // extra Metro apps (lazy overlays)
            lv_obj_add_event_cb(row, [](lv_event_t* e) {
                openExtraApp(-10 - (int)(intptr_t)lv_event_get_user_data(e));
            }, LV_EVENT_CLICKED, (void*)(intptr_t)appRows[i].tab);
        } else { // Bluetooth toggle tile: off by default, tap toggles.
            bleTileObj = lv_obj_get_child(row, 0); // accent square
            lblBleTile = lv_obj_get_child(row, 1); // name label
            lv_obj_add_event_cb(row, [](lv_event_t* e) {
                if (transport.stats().bleAdvertising) { // running -> turn off
                    gCfg->blePeerEnabled = false; configSave(*gCfg);
                    transport.setBleEnabled(false);
                    if (swBle) lv_obj_clear_state(swBle, LV_STATE_CHECKED);
                    uiToast("Bluetooth OFF");
                } else if (gCfg->blePeerEnabled) { // opted in -> manual start (gated)
                    bool ok = transport.manualStartBle();
                    uiToast(ok ? "Bluetooth peer advertising" : "Bluetooth not started - see Chats memo");
                } else { // opt in only; never init on this tap
                    gCfg->blePeerEnabled = true; configSave(*gCfg);
                    transport.setBleEnabled(true);
                    if (swBle) lv_obj_add_state(swBle, LV_STATE_CHECKED);
                    uiToast("Bluetooth enabled - see Chats memo");
                }
                updateBleTile();
            }, LV_EVENT_CLICKED, nullptr);
        }
    }
    updateBleTile();

    // ================= TAB 7: CONTACTS =================
    lv_obj_set_style_pad_all(tContacts, 6, 0);
    lv_obj_set_flex_flow(tContacts, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tContacts, 4, 0);
    {
        lv_obj_t* l = lv_label_create(tContacts);
        lv_label_set_text(l, "contacts - tap to message");
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(l, COL_TEXT, 0);
        lv_obj_t* sub2 = lv_label_create(tContacts);
        lv_label_set_text(sub2, "Saved on SD /INTERmesh/contacts.json");
        lv_obj_set_style_text_font(sub2, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(sub2, COL_MUTED, 0);
    }
    contactList = lv_obj_create(tContacts);
    lv_obj_set_width(contactList, lv_pct(100));
    lv_obj_set_flex_grow(contactList, 1);
    lv_obj_set_style_bg_opa(contactList, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(contactList, 0, 0);
    lv_obj_set_style_pad_all(contactList, 0, 0);
    lv_obj_set_flex_flow(contactList, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(contactList, 5, 0);

    // ================= TAB 1: CHATS =================
    lv_obj_set_style_pad_all(tChats, 4, 0);
    lv_obj_set_flex_flow(tChats, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tChats, 4, 0);

    // Two-row header so "#public @ <hub> CONNECTED (N in room)" fits on
    // one line, with activity + Next/Disconnect on the second row.
    lv_obj_t* hdrRow = lv_obj_create(tChats);
    lv_obj_set_size(hdrRow, lv_pct(100), 52);
    lv_obj_set_style_bg_opa(hdrRow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hdrRow, 0, 0);
    lv_obj_set_style_pad_all(hdrRow, 0, 0);
    lv_obj_clear_flag(hdrRow, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(hdrRow, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(hdrRow, 2, 0);
    chatHeader = lv_label_create(hdrRow);
    lv_label_set_text_fmt(chatHeader, "To: %s", activePeerLabel.c_str());
    lv_obj_set_width(chatHeader, lv_pct(100));
    lv_label_set_long_mode(chatHeader, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(chatHeader, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(chatHeader, COL_TEXT, 0);
    lv_obj_t* hdrBtnRow = lv_obj_create(hdrRow);
    lv_obj_set_size(hdrBtnRow, lv_pct(100), 26);
    lv_obj_set_style_bg_opa(hdrBtnRow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hdrBtnRow, 0, 0);
    lv_obj_set_style_pad_all(hdrBtnRow, 0, 0);
    lv_obj_clear_flag(hdrBtnRow, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(hdrBtnRow, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(hdrBtnRow, 4, 0);
    lv_obj_set_flex_align(hdrBtnRow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lblChatActivity = lv_label_create(hdrBtnRow);
    lv_label_set_text(lblChatActivity, "");
    lv_obj_set_flex_grow(lblChatActivity, 1);
    lv_label_set_long_mode(lblChatActivity, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(lblChatActivity, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(lblChatActivity, COL_MUTED, 0);
    // Next: leave this hub, handshake the next discovered hub immediately.
    btnNextObj = lv_btn_create(hdrBtnRow);
    lv_obj_set_size(btnNextObj, 54, 24);
    lv_obj_set_style_bg_color(btnNextObj, COL_ACCENT, 0);
    lv_obj_set_style_bg_opa(btnNextObj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btnNextObj, COL_ACCENT, 0);
    lv_obj_set_style_border_width(btnNextObj, 1, 0);
    lv_obj_set_style_radius(btnNextObj, 0, 0);
    lv_obj_add_flag(btnNextObj, LV_OBJ_FLAG_HIDDEN); // shown when joined/joining
    lv_obj_add_event_cb(btnNextObj, [](lv_event_t* e) {
        if (gIntermeshSafeMode) { uiToast("Safe mode - retry radios first"); return; }
        if (activePeerHash != "public") return;
        transport.rrcNextHub(); // memo narrates switch + handshake
        updateChatHeaderButton();
    }, LV_EVENT_CLICKED, nullptr);
    lv_group_add_obj(navGroup, btnNextObj);
    lv_obj_t* lblNextBtn = lv_label_create(btnNextObj);
    lv_label_set_text(lblNextBtn, "Next >");
    lv_obj_set_style_text_color(lblNextBtn, COL_BG, 0);
    lv_obj_center(lblNextBtn);
    btnDiscObj = lv_btn_create(hdrBtnRow);
    lv_obj_set_size(btnDiscObj, 96, 24);
    lv_obj_set_style_bg_color(btnDiscObj, COL_OK, 0); // green Join until joined
    lv_obj_set_style_bg_opa(btnDiscObj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btnDiscObj, COL_OK, 0);
    lv_obj_set_style_border_width(btnDiscObj, 1, 0);
    lv_obj_set_style_radius(btnDiscObj, 0, 0);
    lv_obj_add_event_cb(btnDiscObj, [](lv_event_t* e) {
        if (gIntermeshSafeMode) { intermeshRetryRadios(); uiToast("Retrying radios..."); return; }
        if (activePeerHash != "public") {
            // Green Join from a peer chat: back to public, join if needed.
            activePeerHash = "public"; activePeerLabel = "Public channel";
            lv_label_set_text(chatHeader, "To: Public channel");
            if (!transport.rrcJoined() && !transport.rrcWanted()) {
                transport.rrcJoinPublic(); // handshake first, always
            } else {
                uiToast("Back to public channel");
            }
            updateChatHeaderButton();
        } else if (transport.rrcJoined() || transport.rrcWanted()) {
            // Red Disconnect: confirmation first, never instant.
            if (overlayConfirm) {
                lv_obj_clear_flag(overlayConfirm, LV_OBJ_FLAG_HIDDEN);
                lv_obj_move_foreground(overlayConfirm);
            }
        } else {
            // Green Join: rejoin #public, handshake sequence first.
            transport.rrcJoinPublic();
            updateChatHeaderButton();
        }
    }, LV_EVENT_CLICKED, nullptr);
    lv_group_add_obj(navGroup, btnDiscObj);
    lblDiscBtn = lv_label_create(btnDiscObj);
    lv_label_set_text(lblDiscBtn, "Join");
    lv_obj_set_style_text_color(lblDiscBtn, COL_BG, 0);
    lv_obj_center(lblDiscBtn);

    chatList = lv_obj_create(tChats);
    lv_obj_set_width(chatList, lv_pct(100));
    lv_obj_set_flex_grow(chatList, 1);
    lv_obj_set_style_bg_opa(chatList, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(chatList, 0, 0);
    lv_obj_set_style_pad_all(chatList, 2, 0);
    lv_obj_set_flex_flow(chatList, LV_FLEX_FLOW_COLUMN);

    lv_obj_t* composer = lv_obj_create(tChats);
    lv_obj_set_width(composer, lv_pct(100));
    lv_obj_set_height(composer, 46);
    lv_obj_set_style_bg_opa(composer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(composer, 0, 0);
    lv_obj_set_style_pad_all(composer, 0, 0);
    lv_obj_set_flex_flow(composer, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(composer, 4, 0);

    chatInput = lv_textarea_create(composer);
    lv_textarea_set_one_line(chatInput, false);       // wraps + scrolls vertically
    lv_textarea_set_max_length(chatInput, 350);
    lv_textarea_set_placeholder_text(chatInput, "Type message...");
    lv_obj_set_flex_grow(chatInput, 1);
    lv_obj_set_height(chatInput, 44);
    lv_obj_set_scroll_dir(chatInput, LV_DIR_VER);     // no horizontal swipe
    lv_obj_set_style_bg_color(chatInput, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(chatInput, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(chatInput, COL_TEXT, 0);
    lv_obj_set_style_border_color(chatInput, COL_BORDER, 0);
    lv_obj_set_style_radius(chatInput, 0, 0);
    lv_obj_add_event_cb(chatInput, [](lv_event_t* e) {
        if (lblCharCount) {
            const char* s = lv_textarea_get_text(chatInput);
            lv_label_set_text_fmt(lblCharCount, "%u/%d",
                (unsigned)(s ? strlen(s) : 0), chatCharLimit());
        }
    }, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_group_add_obj(navGroup, chatInput);

    lv_obj_t* sendCol = lv_obj_create(composer);
    lv_obj_set_size(sendCol, 74, 46);
    lv_obj_set_style_bg_opa(sendCol, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sendCol, 0, 0);
    lv_obj_set_style_pad_all(sendCol, 0, 0);
    lv_obj_set_flex_flow(sendCol, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(sendCol, 1, 0);
    btnSendObj = lv_btn_create(sendCol);
    lv_obj_set_size(btnSendObj, 74, 32);
    lv_obj_set_style_bg_color(btnSendObj, COL_ACCENT, 0);
    lv_obj_set_style_radius(btnSendObj, 0, 0);
    lv_obj_add_event_cb(btnSendObj, onSendBtn, LV_EVENT_CLICKED, nullptr);
    lv_group_add_obj(navGroup, btnSendObj);
    lblSendBtn = lv_label_create(btnSendObj);
    lv_label_set_text(lblSendBtn, "Send Handshake");
    lv_label_set_long_mode(lblSendBtn, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lblSendBtn, 68);
    lv_obj_set_style_text_align(lblSendBtn, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(lblSendBtn, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(lblSendBtn, COL_BG, 0);
    lv_obj_center(lblSendBtn);
    lblCharCount = lv_label_create(sendCol);
    lv_label_set_text(lblCharCount, "0/350");
    lv_obj_set_style_text_font(lblCharCount, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(lblCharCount, COL_MUTED, 0);

    // ================= TAB 2: PEERS =================
    lv_obj_set_style_pad_all(tPeers, 6, 0);
    lv_obj_set_flex_flow(tPeers, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tPeers, 6, 0);

    lv_obj_t* btnAnn = lv_btn_create(tPeers);
    lv_obj_set_width(btnAnn, lv_pct(100));
    lv_obj_set_height(btnAnn, 30);
    lv_obj_set_style_bg_color(btnAnn, COL_ACCENT, 0);
    lv_obj_set_style_radius(btnAnn, 0, 0);
    lv_obj_add_event_cb(btnAnn, onAnnounceBtn, LV_EVENT_CLICKED, nullptr);
    lv_group_add_obj(navGroup, btnAnn);
    lv_obj_t* lAnn = lv_label_create(btnAnn);
    lv_label_set_text(lAnn, "Broadcast Reticulum Announce");
    lv_obj_set_style_text_color(lAnn, COL_BG, 0);
    lv_obj_center(lAnn);

    peerList = lv_obj_create(tPeers);
    lv_obj_set_width(peerList, lv_pct(100));
    lv_obj_set_flex_grow(peerList, 1);
    lv_obj_set_style_bg_opa(peerList, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(peerList, 0, 0);
    lv_obj_set_style_pad_all(peerList, 0, 0);
    lv_obj_set_flex_flow(peerList, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(peerList, 5, 0);

    // ================= TAB 3: RADIO & FILESYSTEM =================
    lv_obj_set_style_pad_all(tRadio, 4, 0);
    lv_obj_clear_flag(tRadio, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(tRadio, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tRadio, 4, 0);

    lv_obj_t* cNet = makeCard(tRadio);
    lblRadioWifi = lv_label_create(cNet);
    lblRadioTcp  = lv_label_create(cNet);
    lv_obj_set_style_text_color(lblRadioWifi, COL_TEXT, 0);
    lv_obj_set_style_text_color(lblRadioTcp, COL_ACCENT, 0);
    lv_obj_set_style_text_font(lblRadioWifi, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_font(lblRadioTcp, &lv_font_montserrat_10, 0);

    lv_obj_t* cBle = makeCard(tRadio);
    lv_obj_t* bleRow = lv_obj_create(cBle);
    lv_obj_set_size(bleRow, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(bleRow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bleRow, 0, 0);
    lv_obj_set_style_pad_all(bleRow, 0, 0);
    lv_obj_set_flex_flow(bleRow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bleRow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lblRadioBle = lv_label_create(bleRow);
    lv_label_set_text(lblRadioBle, "BLE Peer (off = Wi-Fi RAM)");
    lv_obj_set_style_text_font(lblRadioBle, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(lblRadioBle, COL_TEXT, 0);

    swBle = lv_switch_create(bleRow);
    if (gCfg->blePeerEnabled) lv_obj_add_state(swBle, LV_STATE_CHECKED);
    lv_obj_add_event_cb(swBle, onBleSwitch, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_group_add_obj(navGroup, swBle);
    lv_obj_t* locRow = lv_obj_create(cBle);
    lv_obj_set_size(locRow, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(locRow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(locRow, 0, 0);
    lv_obj_set_style_pad_all(locRow, 0, 0);
    lv_obj_set_flex_flow(locRow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(locRow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t* lLoc = lv_label_create(locRow);
    lv_label_set_text(lLoc, "Share city loc (fuzzed)");
    lv_obj_set_style_text_font(lLoc, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(lLoc, COL_TEXT, 0);
    lv_obj_t* swLoc = lv_switch_create(locRow);
    if (gCfg->shareCityLoc) lv_obj_add_state(swLoc, LV_STATE_CHECKED);
    lv_obj_add_event_cb(swLoc, [](lv_event_t* e) {
        gCfg->shareCityLoc = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
        configSave(*gCfg);
        uiToast(gCfg->shareCityLoc ? "City location sharing ON" : "City location sharing OFF");
    }, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_group_add_obj(navGroup, swLoc);

    lv_obj_t* cGps = makeCard(tRadio);
    lblRadioGps = lv_label_create(cGps);
    lblRadioFs  = lv_label_create(cGps);
    lblRadioHw  = lv_label_create(cGps);
    lv_obj_set_style_text_color(lblRadioGps, COL_TEXT, 0);
    lv_obj_set_style_text_color(lblRadioFs, COL_ACCENT, 0);
    lv_obj_set_style_text_color(lblRadioHw, COL_MUTED, 0);
    lv_obj_set_style_text_font(lblRadioGps, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_font(lblRadioFs, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_font(lblRadioHw, &lv_font_montserrat_10, 0);

    lv_obj_t* audRow = lv_obj_create(cBle); // merged: radio page fits 188px
    lv_obj_set_size(audRow, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(audRow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(audRow, 0, 0);
    lv_obj_set_style_pad_all(audRow, 0, 0);
    lv_obj_set_flex_flow(audRow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(audRow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t* lMute = lv_label_create(audRow);
    lv_label_set_text(lMute, "Mute sounds");
    lv_obj_set_style_text_font(lMute, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(lMute, COL_TEXT, 0);
    swMute = lv_switch_create(audRow);
    if (gCfg->audioMuted) lv_obj_add_state(swMute, LV_STATE_CHECKED);
    lv_obj_add_event_cb(swMute, onMuteSwitch, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_group_add_obj(navGroup, swMute);

    // ================= TAB 4: SETUP & LAUNCHER =================
    lv_obj_set_style_pad_all(tSetup, 4, 0);
    lv_obj_set_flex_flow(tSetup, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tSetup, 4, 0);

    lv_obj_t* btnPortal = lv_btn_create(tSetup);
    lv_obj_set_width(btnPortal, lv_pct(100));
    lv_obj_set_height(btnPortal, 26);
    lv_obj_set_style_bg_color(btnPortal, COL_WARN, 0);
    lv_obj_set_style_radius(btnPortal, 0, 0);
    lv_obj_add_event_cb(btnPortal, onPortalBtn, LV_EVENT_CLICKED, nullptr);
    lv_group_add_obj(navGroup, btnPortal);
    lv_obj_t* lPor = lv_label_create(btnPortal);
    lv_label_set_text(lPor, "Phone Wi-Fi Setup (192.168.4.1)");
    lv_obj_set_style_text_color(lPor, COL_BG, 0);
    lv_obj_center(lPor);

    lv_obj_t* cWifi = makeCard(tSetup);
    lblWifiScan = lv_label_create(cWifi);
    lv_label_set_text(lblWifiScan, "Wi-Fi Networks");
    lv_obj_set_style_text_color(lblWifiScan, COL_ACCENT, 0);
    lv_obj_t* btnScan = lv_btn_create(cWifi);
    lv_obj_set_width(btnScan, lv_pct(100));
    lv_obj_set_height(btnScan, 24);
    lv_obj_set_style_bg_color(btnScan, COL_ACCENT, 0);
    lv_obj_set_style_radius(btnScan, 0, 0);
    lv_obj_add_event_cb(btnScan, onScanWifiBtn, LV_EVENT_CLICKED, nullptr);
    lv_group_add_obj(navGroup, btnScan);
    lv_obj_t* lScan = lv_label_create(btnScan);
    lv_label_set_text(lScan, "Scan for Wi-Fi Networks");
    lv_obj_set_style_text_color(lScan, COL_BG, 0);
    lv_obj_center(lScan);
    wifiList = lv_obj_create(cWifi);
    lv_obj_set_width(wifiList, lv_pct(100));
    lv_obj_set_height(wifiList, 62);
    lv_obj_set_style_bg_opa(wifiList, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(wifiList, 0, 0);
    lv_obj_set_style_pad_all(wifiList, 0, 0);
    lv_obj_set_flex_flow(wifiList, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(wifiList, 4, 0);

    lv_obj_set_style_pad_all(tChan, 6, 0);
    lv_obj_set_flex_flow(tChan, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tChan, 6, 0);
    lv_obj_t* cChan = makeCard(tChan);
    lv_obj_t* lChan = lv_label_create(cChan);
    lv_label_set_text(lChan, "Public Channels - tap Join");
    lv_obj_set_style_text_font(lChan, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lChan, COL_ACCENT, 0);
    badgeChanPage = makeUnreadBadge(cChan, &lblBadgeChanPage);
    lv_obj_align(badgeChanPage, LV_ALIGN_TOP_RIGHT, -4, 2);
    flashChanPage = makeFlashIcon(cChan, "#");
    lv_obj_align(flashChanPage, LV_ALIGN_TOP_RIGHT, -26, 0);
    {
        lv_obj_t* asRow = lv_obj_create(cChan);
        lv_obj_set_size(asRow, lv_pct(100), 24);
        lv_obj_set_style_bg_opa(asRow, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(asRow, 0, 0);
        lv_obj_set_style_pad_all(asRow, 0, 0);
        lv_obj_clear_flag(asRow, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(asRow, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(asRow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t* lAs = lv_label_create(asRow);
        lv_label_set_text(lAs, "Auto-switch to most active");
        lv_obj_set_style_text_font(lAs, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(lAs, COL_TEXT, 0);
        swAutoSwitch = lv_switch_create(asRow);
        if (gCfg->autoSwitchActive) lv_obj_add_state(swAutoSwitch, LV_STATE_CHECKED);
        lv_obj_add_event_cb(swAutoSwitch, [](lv_event_t* e) {
            bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
            gCfg->autoSwitchActive = on;
            transport.setAutoSwitchActive(on); // persists + memo
            uiToast(on ? "Auto-switch ON" : "Auto-switch OFF");
        }, LV_EVENT_VALUE_CHANGED, nullptr);
        lv_group_add_obj(navGroup, swAutoSwitch);
    }
    {
        lv_obj_t* lNode = lv_label_create(cChan);
        lv_label_set_text(lNode, "Reticulum node / server");
        lv_obj_set_style_text_font(lNode, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(lNode, COL_TEXT, 0);
        ddNode = lv_dropdown_create(cChan);
        lv_obj_set_width(ddNode, lv_pct(100));
        lv_obj_set_height(ddNode, 26);
        lv_obj_set_style_radius(ddNode, 0, 0);
        lv_obj_set_style_bg_color(ddNode, COL_SURFACE, 0);
        lv_obj_set_style_text_color(ddNode, COL_TEXT, 0);
        lv_obj_set_style_text_font(ddNode, &lv_font_montserrat_10, 0);
        String opts;
        for (size_t i = 0; i < PUBLIC_CHANNEL_COUNT; i++) {
            if (i) opts += "\n";
            opts += PUBLIC_CHANNELS[i].name;
            opts += "  ";
            opts += PUBLIC_CHANNELS[i].host;
            opts += ":";
            opts += String(PUBLIC_CHANNELS[i].port);
        }
        lv_dropdown_set_options(ddNode, opts.c_str());
        lv_dropdown_set_dir(ddNode, LV_DIR_BOTTOM);
        lv_obj_t* ddList = lv_dropdown_get_list(ddNode);
        if (ddList) {
            lv_obj_set_style_max_height(ddList, 150, 0);
            lv_obj_set_style_radius(ddList, 0, 0);
            lv_obj_set_style_bg_color(ddList, COL_SURFACE, 0);
            lv_obj_set_style_text_color(ddList, COL_TEXT, 0);
            lv_obj_set_style_text_font(ddList, &lv_font_montserrat_10, 0);
        }
        for (size_t i = 0; i < PUBLIC_CHANNEL_COUNT; i++)
            if (gCfg->tcpHost == PUBLIC_CHANNELS[i].host && gCfg->tcpPort == PUBLIC_CHANNELS[i].port)
                lv_dropdown_set_selected(ddNode, (uint16_t)i);
        lv_obj_add_event_cb(ddNode, [](lv_event_t* e) {
            uint16_t idx = lv_dropdown_get_selected(lv_event_get_target(e));
            if (idx >= PUBLIC_CHANNEL_COUNT) return;
            gCfg->tcpHost = PUBLIC_CHANNELS[idx].host;
            gCfg->tcpPort = PUBLIC_CHANNELS[idx].port;
            if (taHost) lv_textarea_set_text(taHost, gCfg->tcpHost.c_str());
            char ps[8]; snprintf(ps, sizeof(ps), "%u", gCfg->tcpPort);
            if (taPort) lv_textarea_set_text(taPort, ps);
            // TCP reconnect to chosen node + auto RRC handshake (stamp,
            // HELLO/WELCOME/JOIN, room variants) via joinChannel.
            transport.joinChannel(gCfg->tcpHost, gCfg->tcpPort);
            refreshChannels();
            uiToast("Node set - connecting + handshake");
        }, LV_EVENT_VALUE_CHANGED, nullptr);
        lv_group_add_obj(navGroup, ddNode);
        lblNodeStatus = lv_label_create(cChan);
        lv_label_set_text(lblNodeStatus, "Node: -");
        lv_obj_set_style_text_font(lblNodeStatus, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(lblNodeStatus, COL_ACCENT, 0);
    }
    chanListObj = lv_obj_create(cChan);
    lv_obj_set_width(chanListObj, lv_pct(100));
    lv_obj_set_height(chanListObj, 62);
    lv_obj_set_style_bg_opa(chanListObj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(chanListObj, 0, 0);
    lv_obj_set_style_pad_all(chanListObj, 0, 0);
    lv_obj_set_flex_flow(chanListObj, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(chanListObj, 4, 0);
    // rows built by refreshChannels() at end of uiInit

    lv_obj_t* cForm = makeCard(tSetup);
    taName = addInputRow(cForm, "Display Name", gCfg->nodeName.c_str());
    taSsid = addInputRow(cForm, "Wi-Fi SSID", gCfg->wifiSsid.c_str());
    taPass = addInputRow(cForm, "Wi-Fi Password", gCfg->wifiPass.c_str(), true);
    lv_obj_t* btnConn = lv_btn_create(cForm);
    lv_obj_set_width(btnConn, lv_pct(100));
    lv_obj_set_height(btnConn, 24);
    lv_obj_set_style_bg_color(btnConn, COL_OK, 0);
    lv_obj_set_style_radius(btnConn, 0, 0);
    lv_obj_add_event_cb(btnConn, onConnectWifiBtn, LV_EVENT_CLICKED, nullptr);
    lv_group_add_obj(navGroup, btnConn);
    lv_obj_t* lConn = lv_label_create(btnConn);
    lv_label_set_text(lConn, "Connect to Wi-Fi");
    lv_obj_set_style_text_color(lConn, COL_BG, 0);
    lv_obj_center(lConn);
    taHost = addInputRow(cForm, "Ratspeak / Reticulum TCP Host", gCfg->tcpHost.c_str());
    char portStr[8];
    snprintf(portStr, sizeof(portStr), "%u", gCfg->tcpPort);
    taPort = addInputRow(cForm, "TCP Port", portStr);
    taIrcNick = addInputRow(cForm, "IRC Nick (Libera.Chat)", gCfg->ircNick.c_str());
    taIrcPass = addInputRow(cForm, "IRC SASL Password (optional, TLS)", gCfg->ircPass.c_str(), true);
    taAprsCall = addInputRow(cForm, "APRS Callsign", gCfg->aprsCall.c_str());
    { char ss[4]; snprintf(ss, sizeof(ss), "%u", gCfg->aprsSsid);
      taAprsSsid = addInputRow(cForm, "APRS SSID (0-15)", ss); }
    {
        lv_obj_t* bcRow = lv_obj_create(cForm);
        lv_obj_set_size(bcRow, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(bcRow, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(bcRow, 0, 0);
        lv_obj_set_style_pad_all(bcRow, 0, 0);
        lv_obj_set_flex_flow(bcRow, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(bcRow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t* lbc = lv_label_create(bcRow);
        lv_label_set_text(lbc, "APRS position beacon (off = private)");
        lv_obj_set_style_text_font(lbc, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(lbc, COL_TEXT, 0);
        swAprsBeacon = lv_switch_create(bcRow);
        if (gCfg->aprsBeacon) lv_obj_add_state(swAprsBeacon, LV_STATE_CHECKED);
        lv_group_add_obj(navGroup, swAprsBeacon);
    }

    lv_obj_t* lBrt = lv_label_create(cForm);
    lBrtVal = lBrt;
    {
        char buf[40];
        snprintf(buf, sizeof(buf), "Screen Brightness  %d%%", (int)(gCfg->brightness * 100 / 255));
        lv_label_set_text(lBrt, buf);
    }
    lv_obj_set_style_text_font(lBrt, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(lBrt, COL_MUTED, 0);

    lv_obj_t* sldBrt = lv_slider_create(cForm);
    lv_slider_set_range(sldBrt, 30, 255);
    lv_slider_set_value(sldBrt, gCfg->brightness, LV_ANIM_OFF);
    lv_obj_set_width(sldBrt, lv_pct(100));
    lv_obj_add_event_cb(sldBrt, onBrightnessSlider, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_event_cb(sldBrt, onBrightnessSlider, LV_EVENT_RELEASED, nullptr);
    lv_group_add_obj(navGroup, sldBrt);

    lv_obj_t* btnSave = lv_btn_create(tSetup);
    lv_obj_set_width(btnSave, lv_pct(100));
    lv_obj_set_height(btnSave, 26);
    lv_obj_set_style_bg_color(btnSave, COL_OK, 0);
    lv_obj_set_style_radius(btnSave, 0, 0);
    lv_obj_add_event_cb(btnSave, onSaveSetup, LV_EVENT_CLICKED, nullptr);
    lv_group_add_obj(navGroup, btnSave);
    lv_obj_t* lSav = lv_label_create(btnSave);
    lv_label_set_text(lSav, "Save & Reconnect");
    lv_obj_set_style_text_color(lSav, COL_BG, 0);
    lv_obj_center(lSav);

    lv_obj_t* btnReload = lv_btn_create(tSetup);
    lv_obj_set_width(btnReload, lv_pct(100));
    lv_obj_set_height(btnReload, 24);
    lv_obj_set_style_bg_color(btnReload, COL_SURFACE, 0);
    lv_obj_set_style_border_color(btnReload, COL_ACCENT, 0);
    lv_obj_set_style_border_width(btnReload, 1, 0);
    lv_obj_set_style_radius(btnReload, 0, 0);
    lv_obj_add_event_cb(btnReload, onReloadFsBtn, LV_EVENT_CLICKED, nullptr);
    lv_group_add_obj(navGroup, btnReload);
    lv_obj_t* lRel = lv_label_create(btnReload);
    lv_label_set_text(lRel, "Reload /INTERmesh/config.json");
    lv_obj_set_style_text_color(lRel, COL_ACCENT, 0);
    lv_obj_center(lRel);

    lv_obj_t* btnLauncher = lv_btn_create(tSetup);
    lv_obj_set_width(btnLauncher, lv_pct(100));
    lv_obj_set_height(btnLauncher, 26);
    lv_obj_set_style_bg_color(btnLauncher, COL_DANGER, 0);
    lv_obj_set_style_radius(btnLauncher, 0, 0);
    lv_obj_add_event_cb(btnLauncher, onLauncherRebootBtn, LV_EVENT_CLICKED, nullptr);
    lv_group_add_obj(navGroup, btnLauncher);
    lv_obj_t* lLnch = lv_label_create(btnLauncher);
    lv_label_set_text(lLnch, "Reboot to bmorcelli/Launcher");
    lv_obj_set_style_text_color(lLnch, COL_TEXT, 0);
    lv_obj_center(lLnch);


    // ================= TAB 8: IRC (Libera.Chat, lazy connect) =================
    {
        lv_obj_set_style_pad_all(tIrc, 4, 0);
        lv_obj_set_flex_flow(tIrc, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(tIrc, 3, 0);
        lv_obj_clear_flag(tIrc, LV_OBJ_FLAG_SCROLLABLE);
        lblIrcHeader = lv_label_create(tIrc);
        lv_label_set_text(lblIrcHeader, "irc idle - open app to connect");
        lv_label_set_long_mode(lblIrcHeader, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(lblIrcHeader, lv_pct(100));
        lv_obj_set_style_text_font(lblIrcHeader, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(lblIrcHeader, COL_TEXT, 0);
        ircConvoRow = lv_obj_create(tIrc);
        lv_obj_set_size(ircConvoRow, lv_pct(100), 22);
        lv_obj_set_style_bg_opa(ircConvoRow, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(ircConvoRow, 0, 0);
        lv_obj_set_style_pad_all(ircConvoRow, 0, 0);
        lv_obj_set_flex_flow(ircConvoRow, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(ircConvoRow, 4, 0);
        lv_obj_set_scroll_dir(ircConvoRow, LV_DIR_HOR); // scrollable switcher
        ircList = lv_obj_create(tIrc);
        lv_obj_set_width(ircList, lv_pct(100));
        lv_obj_set_flex_grow(ircList, 1);
        lv_obj_set_style_bg_opa(ircList, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(ircList, 0, 0);
        lv_obj_set_style_pad_all(ircList, 2, 0);
        lv_obj_set_flex_flow(ircList, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(ircList, 3, 0);
        applyMetroFocus(ircList); lv_group_add_obj(navGroup, ircList);
        lv_obj_t* row = lv_obj_create(tIrc);
        lv_obj_set_size(row, lv_pct(100), 26);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 4, 0);
        auto ircBtn = [&](const char* txt, lv_color_t col, int w) {
            lv_obj_t* b = lv_btn_create(row);
            lv_obj_set_size(b, w, 24);
            lv_obj_set_style_bg_color(b, col, 0);
            lv_obj_set_style_radius(b, 0, 0);
            applyMetroFocus(b);
            lv_group_add_obj(navGroup, b);
            lv_obj_t* l = lv_label_create(b); lv_label_set_text(l, txt);
            lv_obj_set_style_text_font(l, &lv_font_montserrat_10, 0);
            lv_obj_set_style_text_color(l, COL_BG, 0); lv_obj_center(l);
            return b;
        };
        lv_obj_t* bChans = ircBtn("Channels", TILE_PURPLE, 64);
        lv_obj_set_style_text_color(lv_obj_get_child(bChans, 0), COL_TEXT, 0);
        lv_obj_add_event_cb(bChans, [](lv_event_t* e) {
            refreshIrcChanList(); // reads SD irc_channels.json fresh
            if (overlayIrcChans) {
                lv_obj_clear_flag(overlayIrcChans, LV_OBJ_FLAG_HIDDEN);
                lv_obj_move_foreground(overlayIrcChans);
            }
        }, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* bHam = ircBtn("#hamradio", COL_OK, 78);
        lv_obj_add_event_cb(bHam, [](lv_event_t* e) { ircClient.joinChannel("#hamradio"); refreshIrc(); },
                            LV_EVENT_CLICKED, nullptr);
        lv_obj_t* bEmo = ircBtn("emoji", TILE_MAGENTA, 52);
        lv_obj_set_style_text_color(lv_obj_get_child(bEmo, 0), COL_TEXT, 0);
        lv_obj_add_event_cb(bEmo, [](lv_event_t* e) {
            if (overlayEmoji) { lv_obj_clear_flag(overlayEmoji, LV_OBJ_FLAG_HIDDEN);
                                lv_obj_move_foreground(overlayEmoji); }
        }, LV_EVENT_CLICKED, nullptr);
        lv_obj_t* bSoc = ircBtn("#hamradio-social", COL_ACCENT, 104);
        lv_obj_add_event_cb(bSoc, [](lv_event_t* e) { ircClient.joinChannel("#hamradio-social"); refreshIrc(); },
                            LV_EVENT_CLICKED, nullptr);
        lv_obj_t* comp = lv_obj_create(tIrc);
        lv_obj_set_size(comp, lv_pct(100), 36);
        lv_obj_set_style_bg_opa(comp, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(comp, 0, 0);
        lv_obj_set_style_pad_all(comp, 0, 0);
        lv_obj_clear_flag(comp, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(comp, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(comp, 4, 0);
        ircInput = lv_textarea_create(comp);
        lv_textarea_set_one_line(ircInput, true);
        lv_textarea_set_max_length(ircInput, 400);
        lv_textarea_set_placeholder_text(ircInput, "Message or /join #channel");
        lv_obj_set_flex_grow(ircInput, 1);
        lv_obj_set_height(ircInput, 34);
        lv_obj_set_style_bg_color(ircInput, COL_SURFACE, 0);
        lv_obj_set_style_text_color(ircInput, COL_TEXT, 0);
        lv_obj_set_style_border_color(ircInput, COL_BORDER, 0);
        lv_obj_set_style_radius(ircInput, 0, 0);
        lv_group_add_obj(navGroup, ircInput);
        lv_obj_t* bSend = lv_btn_create(comp);
        lv_obj_set_size(bSend, 64, 34);
        lv_obj_set_style_bg_color(bSend, COL_ACCENT, 0);
        lv_obj_set_style_radius(bSend, 0, 0);
        applyMetroFocus(bSend);
        lv_obj_add_event_cb(bSend, [](lv_event_t* e) {
            const char* t = lv_textarea_get_text(ircInput);
            if (t && t[0] && ircClient.sendText(t)) lv_textarea_set_text(ircInput, "");
            refreshIrc();
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bSend);
        lv_obj_t* ls = lv_label_create(bSend); lv_label_set_text(ls, "Send");
        lv_obj_set_style_text_color(ls, COL_BG, 0); lv_obj_center(ls);
    }

    // ================= TAB 9: APRS-IS (lazy connect, no beacon default) =================
    {
        lv_obj_set_style_pad_all(tAprs, 4, 0);
        lv_obj_set_flex_flow(tAprs, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(tAprs, 3, 0);
        lv_obj_clear_flag(tAprs, LV_OBJ_FLAG_SCROLLABLE);
        lblAprsHeader = lv_label_create(tAprs);
        lv_label_set_text(lblAprsHeader, "aprs idle - open app to connect");
        lv_label_set_long_mode(lblAprsHeader, LV_LABEL_LONG_CLIP);
        lv_obj_set_width(lblAprsHeader, lv_pct(100));
        lv_obj_set_style_text_font(lblAprsHeader, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(lblAprsHeader, COL_TEXT, 0);
        aprsConvoRow = lv_obj_create(tAprs);
        lv_obj_set_size(aprsConvoRow, lv_pct(100), 22);
        lv_obj_set_style_bg_opa(aprsConvoRow, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(aprsConvoRow, 0, 0);
        lv_obj_set_style_pad_all(aprsConvoRow, 0, 0);
        lv_obj_set_flex_flow(aprsConvoRow, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(aprsConvoRow, 4, 0);
        lv_obj_set_scroll_dir(aprsConvoRow, LV_DIR_HOR);
        lv_obj_t* grow = lv_obj_create(tAprs);
        lv_obj_set_size(grow, lv_pct(100), 26);
        lv_obj_set_style_bg_opa(grow, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(grow, 0, 0);
        lv_obj_set_style_pad_all(grow, 0, 0);
        lv_obj_clear_flag(grow, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(grow, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(grow, 4, 0);
        const char* groups[4] = {"HOTG", "SOTA", "POTA", "DM"};
        for (int i = 0; i < 4; i++) {
            lv_obj_t* b = lv_btn_create(grow);
            lv_obj_set_size(b, 58, 24);
            lv_obj_set_style_bg_color(b, i == 0 ? COL_WARN : COL_SURFACE, 0);
            lv_obj_set_style_border_color(b, COL_WARN, 0);
            lv_obj_set_style_border_width(b, 1, 0);
            lv_obj_set_style_radius(b, 0, 0);
            applyMetroFocus(b);
            lv_obj_add_event_cb(b, [](lv_event_t* e) {
                const char* g = (const char*)lv_event_get_user_data(e);
                if (String(g) == "DM") {
                    aprsDmMode = true;
                    uiToast("DM mode: type callsign in dest box");
                    if (taAprsDest) lv_group_focus_obj(taAprsDest);
                } else {
                    aprsDmMode = false;
                    aprsGroup = g;
                    aprsClient.setActiveConvo(g);
                    uiToast((String("APRS group ") + g + " (ANSRVR)").c_str());
                }
                refreshAprs();
            }, LV_EVENT_CLICKED, (void*)groups[i]);
            lv_group_add_obj(navGroup, b);
            lv_obj_t* l = lv_label_create(b); lv_label_set_text(l, groups[i]);
            lv_obj_set_style_text_font(l, &lv_font_montserrat_10, 0);
            lv_obj_set_style_text_color(l, i == 0 ? COL_BG : COL_TEXT, 0);
            lv_obj_center(l);
        }
        {
            lv_obj_t* bEmo = lv_btn_create(grow);
            lv_obj_set_size(bEmo, 58, 24);
            lv_obj_set_style_bg_color(bEmo, COL_SURFACE, 0);
            lv_obj_set_style_border_color(bEmo, COL_MUTED, 0);
            lv_obj_set_style_border_width(bEmo, 1, 0);
            lv_obj_set_style_radius(bEmo, 0, 0);
            applyMetroFocus(bEmo);
            lv_obj_add_event_cb(bEmo, [](lv_event_t* e) {
                uiToast("APRS is ASCII only - no emoji");
            }, LV_EVENT_CLICKED, nullptr);
            lv_group_add_obj(navGroup, bEmo);
            lv_obj_t* le = lv_label_create(bEmo); lv_label_set_text(le, "emoji");
            lv_obj_set_style_text_font(le, &lv_font_montserrat_10, 0);
            lv_obj_set_style_text_color(le, COL_MUTED, 0); lv_obj_center(le);
        }
        aprsList = lv_obj_create(tAprs);
        lv_obj_set_width(aprsList, lv_pct(100));
        lv_obj_set_flex_grow(aprsList, 1);
        lv_obj_set_style_bg_opa(aprsList, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(aprsList, 0, 0);
        lv_obj_set_style_pad_all(aprsList, 2, 0);
        lv_obj_set_flex_flow(aprsList, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(aprsList, 3, 0);
        applyMetroFocus(aprsList); lv_group_add_obj(navGroup, aprsList);
        lv_obj_t* comp = lv_obj_create(tAprs);
        lv_obj_set_size(comp, lv_pct(100), 36);
        lv_obj_set_style_bg_opa(comp, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(comp, 0, 0);
        lv_obj_set_style_pad_all(comp, 0, 0);
        lv_obj_clear_flag(comp, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(comp, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(comp, 4, 0);
        taAprsDest = lv_textarea_create(comp);
        lv_textarea_set_one_line(taAprsDest, true);
        lv_textarea_set_max_length(taAprsDest, 9);
        lv_textarea_set_placeholder_text(taAprsDest, "CALL");
        lv_obj_set_size(taAprsDest, 76, 34);
        lv_obj_set_style_bg_color(taAprsDest, COL_SURFACE, 0);
        lv_obj_set_style_text_color(taAprsDest, COL_TEXT, 0);
        lv_obj_set_style_border_color(taAprsDest, COL_BORDER, 0);
        lv_obj_set_style_radius(taAprsDest, 0, 0);
        lv_group_add_obj(navGroup, taAprsDest);
        aprsInput = lv_textarea_create(comp);
        lv_textarea_set_one_line(aprsInput, true);
        lv_textarea_set_max_length(aprsInput, 67);
        lv_textarea_set_placeholder_text(aprsInput, "APRS message (67 max)");
        lv_obj_set_flex_grow(aprsInput, 1);
        lv_obj_set_height(aprsInput, 34);
        lv_obj_set_style_bg_color(aprsInput, COL_SURFACE, 0);
        lv_obj_set_style_text_color(aprsInput, COL_TEXT, 0);
        lv_obj_set_style_border_color(aprsInput, COL_BORDER, 0);
        lv_obj_set_style_radius(aprsInput, 0, 0);
        lv_obj_add_event_cb(aprsInput, [](lv_event_t* e) {
            if (lblAprsCount) {
                const char* s = lv_textarea_get_text(aprsInput);
                lv_label_set_text_fmt(lblAprsCount, "%u/67", (unsigned)(s ? strlen(s) : 0));
            }
        }, LV_EVENT_VALUE_CHANGED, nullptr);
        lv_group_add_obj(navGroup, aprsInput);
        lv_obj_t* sendCol2 = lv_obj_create(comp);
        lv_obj_set_size(sendCol2, 58, 36);
        lv_obj_set_style_bg_opa(sendCol2, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(sendCol2, 0, 0);
        lv_obj_set_style_pad_all(sendCol2, 0, 0);
        lv_obj_clear_flag(sendCol2, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(sendCol2, LV_FLEX_FLOW_COLUMN);
        lv_obj_t* bSend = lv_btn_create(sendCol2);
        lv_obj_set_size(bSend, 58, 24);
        lv_obj_set_style_bg_color(bSend, COL_WARN, 0);
        lv_obj_set_style_radius(bSend, 0, 0);
        applyMetroFocus(bSend);
        lv_obj_add_event_cb(bSend, [](lv_event_t* e) {
            const char* t = lv_textarea_get_text(aprsInput);
            if (!t || !t[0]) return;
            bool ok;
            if (aprsDmMode) {
                String dest = lv_textarea_get_text(taAprsDest);
                dest.trim();
                if (!dest.length()) { uiToast("Type destination callsign"); return; }
                ok = aprsClient.sendText(dest, "", t);
            } else {
                ok = aprsClient.sendText("ANSRVR", aprsGroup, t);
            }
            if (ok) lv_textarea_set_text(aprsInput, "");
            refreshAprs();
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bSend);
        lv_obj_t* ls = lv_label_create(bSend); lv_label_set_text(ls, "Send");
        lv_obj_set_style_text_color(ls, COL_BG, 0); lv_obj_center(ls);
        lblAprsCount = lv_label_create(sendCol2);
        lv_label_set_text(lblAprsCount, "0/67");
        lv_obj_set_style_text_font(lblAprsCount, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(lblAprsCount, COL_MUTED, 0);
    }

    // ================= OVERLAYS: confirm / map / first-boot wizard =================
    auto makeOverlay = [&](int w, int h) {
        lv_obj_t* o = lv_obj_create(scr);
        lv_obj_set_size(o, w, h);
        lv_obj_center(o);
        lv_obj_set_style_bg_color(o, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(o, COL_ACCENT, 0);
        lv_obj_set_style_border_width(o, 1, 0);
        lv_obj_set_style_radius(o, 0, 0);
        lv_obj_set_style_pad_all(o, 8, 0);
        lv_obj_set_flex_flow(o, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(o, 4, 0);
        lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE); // overlays fit, never scroll
        lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
        return o;
    };
    // Disconnect confirmation
    overlayConfirm = makeOverlay(250, 104);
    {
        lv_obj_t* l = lv_label_create(overlayConfirm);
        lv_label_set_text(l, "Disconnect from #public?");
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(l, COL_TEXT, 0);
        lv_obj_t* row = lv_obj_create(overlayConfirm);
        lv_obj_set_size(row, lv_pct(100), 24);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 8, 0);
        lv_obj_t* bYes = lv_btn_create(row);
        lv_obj_set_size(bYes, 104, 30);
        lv_obj_set_style_bg_color(bYes, COL_DANGER, 0);
        lv_obj_set_style_radius(bYes, 0, 0);
        lv_obj_add_event_cb(bYes, [](lv_event_t* e) {
            transport.rrcDisconnectPublic(); // adds the ONE disconnect memo
            lv_obj_add_flag(overlayConfirm, LV_OBJ_FLAG_HIDDEN);
            updateChatHeaderButton(); // flips to green Join immediately
            // No toast here: toast + memo showed the same line twice and
            // the toast covered the To:/button header row.
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bYes);
        lv_obj_t* ly = lv_label_create(bYes); lv_label_set_text(ly, "Disconnect");
        lv_obj_set_style_text_color(ly, COL_TEXT, 0); lv_obj_center(ly);
        lv_obj_t* bNo = lv_btn_create(row);
        lv_obj_set_size(bNo, 104, 30);
        lv_obj_set_style_bg_color(bNo, COL_BORDER, 0);
        lv_obj_set_style_radius(bNo, 0, 0);
        lv_obj_add_event_cb(bNo, [](lv_event_t* e) {
            lv_obj_add_flag(overlayConfirm, LV_OBJ_FLAG_HIDDEN);
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bNo);
        lv_obj_t* ln = lv_label_create(bNo); lv_label_set_text(ln, "Stay");
        lv_obj_set_style_text_color(ln, COL_TEXT, 0); lv_obj_center(ln);
    }
    // Sender options: Add as contact / Message peer / Cancel (fits screen)
    overlayContact = makeOverlay(260, 150);
    {
        lblContactName = lv_label_create(overlayContact);
        lv_label_set_text(lblContactName, "contact");
        lv_label_set_long_mode(lblContactName, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(lblContactName, lv_pct(100));
        lv_obj_set_style_text_font(lblContactName, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(lblContactName, COL_TEXT, 0);
        auto contactBtn = [&](const char* txt, lv_color_t col) {
            lv_obj_t* b = lv_btn_create(overlayContact);
            lv_obj_set_size(b, lv_pct(100), 28);
            lv_obj_set_style_bg_color(b, col, 0);
            lv_obj_set_style_radius(b, 0, 0);
            lv_group_add_obj(navGroup, b);
            lv_obj_t* l = lv_label_create(b); lv_label_set_text(l, txt);
            lv_obj_set_style_text_color(l, COL_BG, 0); lv_obj_center(l);
            return std::pair<lv_obj_t*, lv_obj_t*>(b, l);
        };
        auto addBtn = contactBtn("Add as contact", COL_OK);
        lblContactAddBtn = addBtn.second;
        lv_obj_add_event_cb(addBtn.first, [](lv_event_t* e) {
            if (transport.isContact(pendContactDest)) {
                transport.removeContact(pendContactDest);
                uiToast("Contact removed");
            } else {
                int r = transport.addContact(pendContactName, pendContactDest,
                                             pendContactIdentity, pendContactNetwork);
                uiToast(r == 1 ? "Contact saved to SD"
                        : r == -1 ? "Contact updated"
                        : r == 0 ? "Contact kept (no SD/LittleFS)"
                                 : "Could not add contact");
            }
            refreshContacts(); refreshChats();
            lv_obj_add_flag(overlayContact, LV_OBJ_FLAG_HIDDEN);
        }, LV_EVENT_CLICKED, nullptr);
        auto msgBtn = contactBtn("Message peer", COL_ACCENT);
        lv_obj_add_event_cb(msgBtn.first, [](lv_event_t* e) {
            lv_obj_add_flag(overlayContact, LV_OBJ_FLAG_HIDDEN);
            openPeerChat(pendContactDest, pendContactName);
        }, LV_EVENT_CLICKED, nullptr);
        auto cancelBtn = contactBtn("Cancel", COL_BORDER);
        lv_obj_set_style_text_color(cancelBtn.second, COL_TEXT, 0);
        lv_obj_add_event_cb(cancelBtn.first, [](lv_event_t* e) {
            lv_obj_add_flag(overlayContact, LV_OBJ_FLAG_HIDDEN);
        }, LV_EVENT_CLICKED, nullptr);
    }
    // Map + compass (GPS heading; T-Deck Plus has no magnetometer)
    overlayMap = makeOverlay(300, 198);
    {
        lv_obj_t* l = lv_label_create(overlayMap);
        lv_label_set_text(l, "Map & Compass (city-level only)");
        lv_obj_set_style_text_color(l, COL_ACCENT, 0);
        mapCanvas = lv_canvas_create(overlayMap);
        lv_obj_set_size(mapCanvas, 276, 72);
        lblMapInfo = lv_label_create(overlayMap);
        lv_label_set_text(lblMapInfo, "GPS searching...");
        lv_label_set_long_mode(lblMapInfo, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(lblMapInfo, 276);
        lv_obj_set_style_text_font(lblMapInfo, &lv_font_montserrat_10, 0);
        lv_obj_set_style_text_color(lblMapInfo, COL_TEXT, 0);
        lv_obj_t* row = lv_obj_create(overlayMap);
        lv_obj_set_size(row, lv_pct(100), 32);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_t* bShare = lv_btn_create(row);
        lv_obj_set_size(bShare, 170, 26);
        lv_obj_set_style_bg_color(bShare, COL_OK, 0);
        lv_obj_set_style_radius(bShare, 0, 0);
        lv_obj_add_event_cb(bShare, [](lv_event_t* e) {
            if (!gCfg->shareCityLoc) { uiToast("Enable city location in Setup wizard"); return; }
            String msg = "My location: " + transport.fuzzedCityText();
            if (activePeerHash == "public") transport.sendPublicMessage("public", msg);
            else transport.sendMessage(activePeerHash, msg);
            uiToast("City location shared");
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bShare);
        lv_obj_t* ls = lv_label_create(bShare); lv_label_set_text(ls, "Share city location");
        lv_obj_set_style_text_color(ls, COL_BG, 0); lv_obj_center(ls);
        lv_obj_t* bClose = lv_btn_create(row);
        lv_obj_set_size(bClose, 90, 26);
        lv_obj_set_style_bg_color(bClose, COL_BORDER, 0);
        lv_obj_set_style_radius(bClose, 0, 0);
        lv_obj_add_event_cb(bClose, [](lv_event_t* e) {
            lv_obj_add_flag(overlayMap, LV_OBJ_FLAG_HIDDEN);
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bClose);
        lv_obj_t* lc = lv_label_create(bClose); lv_label_set_text(lc, "Close");
        lv_obj_set_style_text_color(lc, COL_TEXT, 0); lv_obj_center(lc);
    }
    // 7-day weather detail (tap weather card while WiFi connected)
    overlayWx = makeOverlay(272, 186);
    {
        lblWxDetail = lv_label_create(overlayWx);
        lv_label_set_text(lblWxDetail, "7-day forecast");
        lv_label_set_long_mode(lblWxDetail, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(lblWxDetail, 252);
        lv_obj_set_style_text_color(lblWxDetail, COL_TEXT, 0);
        lv_obj_set_style_text_font(lblWxDetail, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_line_space(lblWxDetail, 2, 0);
        lv_obj_t* bClose = lv_btn_create(overlayWx);
        lv_obj_set_size(bClose, lv_pct(100), 26);
        lv_obj_set_style_bg_color(bClose, COL_BORDER, 0);
        lv_obj_set_style_radius(bClose, 0, 0);
        lv_obj_add_event_cb(bClose, [](lv_event_t* e) {
            lv_obj_add_flag(overlayWx, LV_OBJ_FLAG_HIDDEN);
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bClose);
        lv_obj_t* lc = lv_label_create(bClose); lv_label_set_text(lc, "Close");
        lv_obj_set_style_text_color(lc, COL_TEXT, 0); lv_obj_center(lc);
    }
    // IRC channel picker: search + tap-join, list from SD irc_channels.json
    overlayIrcChans = makeOverlay(304, 214);
    {
        lv_obj_t* l = lv_label_create(overlayIrcChans);
        lv_label_set_text(l, "IRC channels (SD irc_channels.json)");
        lv_obj_set_style_text_font(l, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(l, COL_ACCENT, 0);
        taIrcSearch = lv_textarea_create(overlayIrcChans);
        lv_textarea_set_one_line(taIrcSearch, true);
        lv_textarea_set_placeholder_text(taIrcSearch, "Search name/topic/category...");
        lv_obj_set_width(taIrcSearch, lv_pct(100));
        lv_obj_set_height(taIrcSearch, 28);
        lv_obj_set_style_bg_color(taIrcSearch, COL_BG, 0);
        lv_obj_set_style_text_color(taIrcSearch, COL_TEXT, 0);
        lv_obj_set_style_border_color(taIrcSearch, COL_BORDER, 0);
        lv_obj_set_style_radius(taIrcSearch, 0, 0);
        lv_obj_add_event_cb(taIrcSearch, [](lv_event_t* e) { refreshIrcChanList(); },
                            LV_EVENT_VALUE_CHANGED, nullptr);
        lv_group_add_obj(navGroup, taIrcSearch);
        ircChanList = lv_obj_create(overlayIrcChans);
        lv_obj_set_width(ircChanList, lv_pct(100));
        lv_obj_set_flex_grow(ircChanList, 1);
        lv_obj_set_style_bg_opa(ircChanList, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(ircChanList, 0, 0);
        lv_obj_set_style_pad_all(ircChanList, 0, 0);
        lv_obj_set_flex_flow(ircChanList, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(ircChanList, 3, 0);
        applyMetroFocus(ircChanList); lv_group_add_obj(navGroup, ircChanList);
        lv_obj_t* bClose = lv_btn_create(overlayIrcChans);
        lv_obj_set_size(bClose, lv_pct(100), 26);
        lv_obj_set_style_bg_color(bClose, COL_BORDER, 0);
        lv_obj_set_style_radius(bClose, 0, 0);
        applyMetroFocus(bClose);
        lv_obj_add_event_cb(bClose, [](lv_event_t* e) {
            lv_obj_add_flag(overlayIrcChans, LV_OBJ_FLAG_HIDDEN);
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bClose);
        lv_obj_t* lc = lv_label_create(bClose); lv_label_set_text(lc, "Close");
        lv_obj_set_style_text_color(lc, COL_TEXT, 0); lv_obj_center(lc);
    }
    // Shared extra-apps overlay (maps/weather/notes/music/photos/ham/UA/archive)
    overlayApp = makeOverlay(304, 214);
    {
        appTitle = lv_label_create(overlayApp);
        lv_label_set_text(appTitle, "app");
        lv_obj_set_style_text_font(appTitle, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(appTitle, COL_ACCENT, 0);
        appBody = lv_obj_create(overlayApp);
        lv_obj_set_width(appBody, lv_pct(100));
        lv_obj_set_flex_grow(appBody, 1);
        lv_obj_set_style_bg_opa(appBody, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(appBody, 0, 0);
        lv_obj_set_style_pad_all(appBody, 0, 0);
        lv_obj_set_flex_flow(appBody, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(appBody, 3, 0);
        lv_obj_set_scroll_dir(appBody, LV_DIR_VER);
        applyMetroFocus(appBody); lv_group_add_obj(navGroup, appBody);
        lv_obj_t* bClose = lv_btn_create(overlayApp);
        lv_obj_set_size(bClose, lv_pct(100), 24);
        lv_obj_set_style_bg_color(bClose, COL_BORDER, 0);
        lv_obj_set_style_radius(bClose, 0, 0);
        applyMetroFocus(bClose);
        lv_obj_add_event_cb(bClose, [](lv_event_t* e) {
            lv_obj_add_flag(overlayApp, LV_OBJ_FLAG_HIDDEN);
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bClose);
        lv_obj_t* lc = lv_label_create(bClose); lv_label_set_text(lc, "Close");
        lv_obj_set_style_text_color(lc, COL_TEXT, 0); lv_obj_center(lc);
    }
    // Emoji picker (IRC insert UTF-8; APRS ASCII-limited)
    overlayEmoji = makeOverlay(304, 190);
    {
        lv_obj_t* l = lv_label_create(overlayEmoji);
        lv_label_set_text(l, "emoji - tap to insert (IRC)");
        lv_obj_set_style_text_font(l, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(l, COL_ACCENT, 0);
        lv_obj_t* grid = lv_obj_create(overlayEmoji);
        lv_obj_set_width(grid, lv_pct(100));
        lv_obj_set_flex_grow(grid, 1);
        lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(grid, 0, 0);
        lv_obj_set_style_pad_all(grid, 0, 0);
        lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_style_pad_row(grid, 4, 0);
        lv_obj_set_style_pad_column(grid, 4, 0);
        lv_obj_set_scroll_dir(grid, LV_DIR_VER);
        struct Emo { const char* label; const char* utf8; };
        static const Emo emos[] = {
            {"smile","\xF0\x9F\x98\x80"},{"laugh","\xF0\x9F\x98\x82"},
            {"happy","\xF0\x9F\x98\x8A"},{"love","\xF0\x9F\x98\x8D"},
            {"cool","\xF0\x9F\x98\x8E"},{"cry","\xF0\x9F\x98\xA2"},
            {"mad","\xF0\x9F\x98\xA1"},{"+1","\xF0\x9F\x91\x8D"},
            {"-1","\xF0\x9F\x91\x8E"},{"pray","\xF0\x9F\x99\x8F"},
            {"fire","\xF0\x9F\x94\xA5"},{"heart","\xE2\x9D\xA4"},
            {"party","\xF0\x9F\x8E\x89"},{"radio","\xF0\x9F\x93\xBB"},
            {"antenna","\xF0\x9F\x93\xA1"},{"sun","\xE2\x98\x80"},
            {"moon","\xF0\x9F\x8C\x99"},{"zap","\xE2\x9A\xA1"},
            {"car","\xF0\x9F\x9A\x97"},{"dog","\xF0\x9F\x90\xB6"},
        };
        for (auto& em : emos) {
            lv_obj_t* b = lv_btn_create(grid);
            lv_obj_set_size(b, 64, 30);
            lv_obj_set_style_bg_color(b, COL_SURFACE, 0);
            lv_obj_set_style_radius(b, 0, 0);
            applyMetroFocus(b); // trackball/touch picker
            lv_obj_add_event_cb(b, [](lv_event_t* e) {
                const char* u = (const char*)lv_event_get_user_data(e);
                if (ircInput) {
                    String cur = lv_textarea_get_text(ircInput);
                    lv_textarea_set_text(ircInput, (cur + u).c_str());
                }
                lv_obj_add_flag(overlayEmoji, LV_OBJ_FLAG_HIDDEN);
            }, LV_EVENT_CLICKED, (void*)em.utf8);
            lv_group_add_obj(navGroup, b);
            lv_obj_t* bl = lv_label_create(b);
            lv_label_set_text(bl, em.label);
            lv_obj_set_style_text_font(bl, &lv_font_montserrat_10, 0);
            lv_obj_set_style_text_color(bl, COL_TEXT, 0);
            lv_obj_center(bl);
        }
        lv_obj_t* bClose = lv_btn_create(overlayEmoji);
        lv_obj_set_size(bClose, lv_pct(100), 24);
        lv_obj_set_style_bg_color(bClose, COL_BORDER, 0);
        lv_obj_set_style_radius(bClose, 0, 0);
        applyMetroFocus(bClose);
        lv_obj_add_event_cb(bClose, [](lv_event_t* e) {
            lv_obj_add_flag(overlayEmoji, LV_OBJ_FLAG_HIDDEN);
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bClose);
        lv_obj_t* lc = lv_label_create(bClose); lv_label_set_text(lc, "Close");
        lv_obj_set_style_text_color(lc, COL_TEXT, 0); lv_obj_center(lc);
    }
    // First-boot setup wizard (name + WiFi + BLE + location opt-in, persisted)
    overlayWizard = makeOverlay(300, 218);
    {
        lv_obj_t* l = lv_label_create(overlayWizard);
        lv_label_set_text(l, "Welcome to INTERmesh - setup");
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(l, COL_ACCENT, 0);
        taWizName = addInputRow(overlayWizard, "Your display name", gCfg->nodeName.c_str());
        taWizSsid = addInputRow(overlayWizard, "Wi-Fi SSID (hotspot ok)", gCfg->wifiSsid.c_str());
        taWizPass = addInputRow(overlayWizard, "Wi-Fi password", gCfg->wifiPass.c_str(), true);
        lv_obj_t* row = lv_obj_create(overlayWizard);
        lv_obj_set_size(row, lv_pct(100), 28);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t* lb = lv_label_create(row); lv_label_set_text(lb, "Bluetooth peer (off rec.)");
        lv_obj_set_style_text_color(lb, COL_TEXT, 0);
        swWizBle = lv_switch_create(row);
        if (gCfg->blePeerEnabled) lv_obj_add_state(swWizBle, LV_STATE_CHECKED);
        lv_group_add_obj(navGroup, swWizBle);
        lv_obj_t* ll = lv_label_create(row); lv_label_set_text(ll, "Share city loc");
        lv_obj_set_style_text_color(ll, COL_TEXT, 0);
        swWizLoc = lv_switch_create(row);
        if (gCfg->shareCityLoc) lv_obj_add_state(swWizLoc, LV_STATE_CHECKED);
        lv_group_add_obj(navGroup, swWizLoc);
        lv_obj_t* bSave = lv_btn_create(overlayWizard);
        lv_obj_set_width(bSave, lv_pct(100));
        lv_obj_set_height(bSave, 28);
        lv_obj_set_style_bg_color(bSave, COL_OK, 0);
        lv_obj_set_style_radius(bSave, 0, 0);
        lv_obj_add_event_cb(bSave, [](lv_event_t* e) {
            String nm = lv_textarea_get_text(taWizName);
            if (nm.length()) gCfg->nodeName = nm.substring(0, 31);
            gCfg->wifiSsid = lv_textarea_get_text(taWizSsid);
            gCfg->wifiPass = lv_textarea_get_text(taWizPass);
            gCfg->blePeerEnabled = lv_obj_has_state(swWizBle, LV_STATE_CHECKED);
            gCfg->shareCityLoc = lv_obj_has_state(swWizLoc, LV_STATE_CHECKED);
            gCfg->setupDone = true;
            configSave(*gCfg);              // NVS + SD config.json: remembered
            if (taName) lv_textarea_set_text(taName, gCfg->nodeName.c_str());
            if (taSsid) lv_textarea_set_text(taSsid, gCfg->wifiSsid.c_str());
            transport.reconfigure(*gCfg);
            lv_obj_add_flag(overlayWizard, LV_OBJ_FLAG_HIDDEN);
            uiToast("Saved - setup complete");
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bSave);
        lv_obj_t* lsv = lv_label_create(bSave); lv_label_set_text(lsv, "Save & Start");
        lv_obj_set_style_text_color(lsv, COL_BG, 0); lv_obj_center(lsv);
        // Wizard deferred: shown by uiMaybeShowWizard() after transport
        // stages finish, so it can never block WiFi/BLE/protocol bring-up.
        // Saved WiFi connects regardless of wizard completion.
    }

    // Safe-mode 'Retry radios now' button: radios restart in place,
    // no reboot (safe mode used to require one). Hidden once tapped.
    if (gIntermeshSafeMode) {
        lv_obj_t* bRetry = lv_btn_create(scr);
        lv_obj_set_size(bRetry, 220, 32);
        lv_obj_align(bRetry, LV_ALIGN_TOP_MID, 0, 58); // below top bar+header, never over chat input
        lv_obj_set_style_bg_color(bRetry, COL_OK, 0);
        lv_obj_set_style_radius(bRetry, 0, 0);
        lv_obj_add_event_cb(bRetry, [](lv_event_t* e) {
            intermeshRetryRadios();
            lv_obj_add_flag(lv_event_get_target(e), LV_OBJ_FLAG_HIDDEN);
            uiToast("Retrying radios - Wi-Fi first");
        }, LV_EVENT_CLICKED, nullptr);
        lv_group_add_obj(navGroup, bRetry);
        lv_obj_t* lr = lv_label_create(bRetry);
        lv_label_set_text(lr, "Retry radios now");
        lv_obj_set_style_text_color(lr, COL_BG, 0);
        lv_obj_center(lr);
        lv_obj_move_foreground(bRetry);
    }

    // Floating Toast Overlay: BELOW the Chats header row (top bar 26px +
    // header 26px), never covering To:/Join-Disconnect. At y=30 it sat
    // right on top of them (Dec 28 photos).
    lblToast = lv_label_create(scr);
    lv_label_set_long_mode(lblToast, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lblToast, 292);
    lv_obj_set_style_text_align(lblToast, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(lblToast, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(lblToast, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_set_style_bg_color(lblToast, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(lblToast, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(lblToast, COL_TEXT, 0);
    lv_obj_set_style_border_color(lblToast, COL_ACCENT, 0);
    lv_obj_set_style_border_width(lblToast, 1, 0);
    lv_obj_set_style_radius(lblToast, 0, 0);
    lv_obj_set_style_pad_hor(lblToast, 10, 0);
    lv_obj_set_style_pad_ver(lblToast, 4, 0);
    lv_obj_add_flag(lblToast, LV_OBJ_FLAG_HIDDEN);

    // One unread badge at the Metro icon's top-right; the four squares
    // themselves blink orange/red (see updateUnreadBadges).
    badgeChatNav = makeUnreadBadge(scr, &lblBadgeChatNav);
    lv_obj_align(badgeChatNav, LV_ALIGN_BOTTOM_MID, 17, -15);

    // Swipe page navigation removed: Home tiles + app drawer only.
    lv_obj_add_event_cb(tabview, [](lv_event_t* e) {
        uint32_t tab = lv_tabview_get_tab_act(tabview);
        if (tab == 1) { transport.markChatsViewed(); refreshChats(); }
        else if (tab == 2) refreshPeers();
        else if (tab == 3) refreshChannels(); // dot/flash persist until Chats viewed
        else if (tab == 7) refreshContacts();
        else if (tab == 8) { ircClient.open(); ircClient.markViewed(); refreshIrc(); }
        else if (tab == 9) { aprsClient.open(); aprsClient.markViewed(); refreshAprs(); }
        updateUnreadBadges();
    }, LV_EVENT_VALUE_CHANGED, nullptr);
    {   // Metro: no rounded corners anywhere, incl. theme-default parts
        // (switch/slider knobs, indicators, scrollbars).
        struct Sq { static void walk(lv_obj_t* o) {
            lv_obj_set_style_radius(o, 0, LV_PART_MAIN);
            lv_obj_set_style_radius(o, 0, LV_PART_KNOB);
            lv_obj_set_style_radius(o, 0, LV_PART_INDICATOR);
            lv_obj_set_style_radius(o, 0, LV_PART_SCROLLBAR);
            lv_obj_set_style_shadow_width(o, 0, LV_PART_MAIN);
            uint32_t n = lv_obj_get_child_cnt(o);
            for (uint32_t i = 0; i < n; i++) walk(lv_obj_get_child(o, i));
        }};
        Sq::walk(scr);
    }
    bootYield(); refreshChats();
    bootYield(); refreshPeers();
    bootYield(); refreshChannels();
    bootYield(); refreshContacts();
    ircClient.begin(gCfg); aprsClient.begin(gCfg); // lazy: no connect until app opened
    bootYield(); refreshIrc(); refreshAprs();
    Serial.printf("[BOOT] uiInit done heap int=%u psram=%u\n",
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

void uiMaybeShowWizard() {
    if (!gCfg || gCfg->setupDone || gIntermeshSafeMode || !overlayWizard) return;
    lv_obj_clear_flag(overlayWizard, LV_OBJ_FLAG_HIDDEN);
    if (taWizName) lv_group_focus_obj(taWizName);
}
void uiForceRedraw(){ if(lv_scr_act()) lv_obj_invalidate(lv_scr_act()); }
void uiTick(const GpsStatus& gps, float batVolts, int batPct) {
    lastGps = gps;
    lv_timer_handler();
    // Internet chat: lazy clients, poll only (connect happens on app open)
    if (!gIntermeshSafeMode) {
        musicPoll();
        ircClient.poll();
        aprsClient.setGps(gps.hasFix, gps.lat, gps.lon);
        aprsClient.poll();
        if (ircClient.consumeAlert() || aprsClient.consumeAlert())
            hwPlayMessageSound(gCfg ? gCfg->audioMuted : false); // mention/DM sound
    }

    if (toastUntilMs && millis() > toastUntilMs) {
        lv_obj_add_flag(lblToast, LV_OBJ_FLAG_HIDDEN);
        toastUntilMs = 0;
    }

    static uint32_t lastBarMs = 0;
    static uint32_t lastChatMs = 0, lastPeerMs = 0;
    bool dirty = transport.consumeUiDirty();
    uint32_t activeTab = lv_tabview_get_tab_act(tabview);
    // Viewing Chats clears dot + flash. Channels page keeps its dot/flash
    // until the messages are actually viewed in Chats.
    if (activeTab == 1) transport.markChatsViewed();
    if (activeTab == 8) ircClient.markViewed();
    if (activeTab == 9) aprsClient.markViewed();
    {   // throttle list rebuilds: input priority, no redraw storms
        static uint32_t lastInetMs = 0;
        bool id = ircClient.consumeDirty(), ad = aprsClient.consumeDirty();
        if ((id || ad) && millis() - lastInetMs > 400) {
            lastInetMs = millis();
            if (id && activeTab == 8) refreshIrc();
            if (ad && activeTab == 9) refreshAprs();
        }
    }
    updateUnreadBadges();
    // Granular, tab-aware refresh: announce floods no longer rebuild every
    // list every 300ms (that was the 20-30s of insanely slow UI).
    if (transport.consumeChatDirty() && activeTab == 1 && millis() - lastChatMs > 250) {
        lastChatMs = millis(); refreshChats();
    }
    bool peersDirty = transport.consumePeersDirty();
    if (activeTab == 2 && peersDirty && millis() - lastPeerMs > 1500) {
        lastPeerMs = millis(); refreshPeers();
    }
    if (transport.consumeWifiDirty()) {
        refreshWifiList();
        if (lblWifiScan && !transport.wifiScanning())
            lv_label_set_text(lblWifiScan, "Wi-Fi Networks (tap one)");
    }
    bool joinedNow = transport.rrcJoined();
    // No toast on join: the "Handshake successfully found" chat memo is
    // the confirmation (toast + memo = duplicate lines).
    wasJoined = joinedNow;
    updateChatHeaderButton(); // immediate Join<->Disconnect flips
    if (chatHeader && activePeerHash == "public") {
        // Which room, on which hub, how many in it - always visible.
        String hub = transport.rrcHubName();
        String hdr;
        if (transport.rrcWanted() && !transport.rrcJoined())
            hdr = hub.length() ? "#" + transport.rrcRoom() + " - Handshaking with " + hub + "..."
                               : "#" + transport.rrcRoom() + " - Handshaking... listening for a hub";
        else {
            hdr = "#" + transport.rrcRoom() +
                  (hub.length() ? " @ " + hub : String("")) +
                  " " + transport.rrcStateText();
            if (transport.rrcJoined() && transport.rrcRoster() > 0)
                hdr += " (" + String(transport.rrcRoster()) + " in room)";
            if (transport.rrcJoined())
                hdr += " as " + transport.rrcNick();
        }
        static String lastHdr = "";
        if (hdr != lastHdr) { lastHdr = hdr; lv_label_set_text(chatHeader, hdr.c_str()); }
        if (lblChatActivity) {
            String act;
            if (transport.rrcJoined()) {
                uint32_t lastIn = transport.rrcLastIncomingMs();
                if (!lastIn) act = "No activity yet";
                else {
                    uint32_t agoS = (millis() - lastIn) / 1000;
                    act = agoS < 10 ? "Last activity just now"
                        : agoS < 90 ? "Last activity " + String(agoS) + "s ago"
                        : agoS < 5400 ? "Last activity " + String(agoS / 60) + "m ago"
                        : "Last activity " + String(agoS / 3600) + "h ago";
                }
            } else if (transport.rrcWanted()) {
                act = transport.rrcStatus(); // "Handshaking with <hub>... (n/5 ...)"
            } else act = "Not connected";
            if (act != lastChatAct) { lastChatAct = act; lv_label_set_text(lblChatActivity, act.c_str()); }
        }
    } else if (lblChatActivity) {
        if (lastChatAct != "Direct peer") {
            lastChatAct = "Direct peer";
            lv_label_set_text(lblChatActivity, "Direct peer");
        }
    }

    if (dirty || millis() - lastBarMs > 1000) {
        lastBarMs = millis();
        const auto& st = transport.stats();
        const auto& fs = fsGetStatus();

        // Safe mode must read as SAFE MODE, not as a Wi-Fi failure:
        // NoWiFi/TCP:--/BLE:0 in safe mode looked like broken radios.
        lv_label_set_text(lblWifi, gIntermeshSafeMode ? "SAFE" :
            (st.setupPortalActive ? "AP" : (st.wifiConnected ? "WiFi" : "NoWiFi")));
        lv_obj_set_style_text_color(lblWifi, gIntermeshSafeMode ? COL_AMBER : COL_TEXT, 0);

        lv_label_set_text(lblTcp, gIntermeshSafeMode ? "TCP:OFF" :
            (st.tcpClientUp ? "TCP:ON" : "TCP:--"));
        lv_obj_set_style_text_color(lblTcp, COL_TEXT, 0);

        if (gIntermeshSafeMode) lv_label_set_text(lblBle, "BLE:OFF");
        else lv_label_set_text_fmt(lblBle, "BLE:%d", st.bleConnectedPeers);
        lv_obj_set_style_text_color(lblBle, COL_TEXT, 0);

        lv_label_set_text_fmt(lblGps, "G:%lu", (unsigned long)gps.sats);
        lv_obj_set_style_text_color(lblGps, COL_TEXT, 0);

        lv_label_set_text_fmt(lblBat, "%d%%", batPct);
        lv_obj_center(lblBat);
        if (batFill) {
            int pct = batPct < 0 ? 0 : (batPct > 100 ? 100 : batPct);
            lv_obj_set_width(batFill, 36 * pct / 100);
            lv_obj_set_style_bg_color(batFill,
                pct > 20 ? COL_TEXT : (pct > 10 ? COL_AMBER : COL_DANGER), 0);
            lv_obj_set_style_text_color(lblBat, pct > 20 ? COL_BG : COL_TEXT, 0);
        }

        {
            time_t now = time(nullptr); char tb[32] = "";
            if (now > 1700000000) { struct tm lt; localtime_r(&now, &lt); strftime(tb, sizeof(tb), "%a %b %d %I:%M %p", &lt); }
            lv_label_set_text_fmt(lblRadioWifi, "Wi-Fi: %s (%ld dBm) IP: %s\n%s  %s",
                              st.setupPortalActive ? "Setup AP" : (st.wifiConnected ? "Connected" : "Offline"),
                              (long)st.wifiRssi, st.localIp.c_str(), tb, st.weather.c_str());
        }

        lv_label_set_text_fmt(lblRadioTcp, "TCP: %s:%u [%s] | LAN:%d | RX:%lu TX:%lu",
                              gCfg->tcpHost.c_str(), gCfg->tcpPort,
                              st.tcpClientUp ? "UP" : "DOWN",
                              st.tcpServerClients,
                              (unsigned long)st.rxPackets, (unsigned long)st.txPackets);

        lv_label_set_text_fmt(lblRadioBle, "BLE Peer (Ratspeak 1.1+): %s (%d peer)",
                              st.bleAdvertising ? "Active" : "Off", st.bleConnectedPeers);

        if (gps.hasFix) {
            lv_label_set_text_fmt(lblRadioGps, "GPS Fix (%lu sats): %s | %s",
                                  (unsigned long)gps.sats, transport.fuzzedCityText().c_str(), gps.utcTime.c_str());
        } else {
            lv_label_set_text_fmt(lblRadioGps, "GPS Searching (%lu sats, %lu B) | %s",
                                  (unsigned long)gps.sats, (unsigned long)gps.charsRx, gps.utcTime.c_str());
        }

        lv_label_set_text_fmt(lblRadioFs, "FS: %s | Slot: %s | SD: %lu/%luMB",
                              fs.activeLabel.c_str(), fs.runningPart.c_str(),
                              (unsigned long)fs.sdUsedMB, (unsigned long)fs.sdTotalMB);

        {
            time_t now = time(nullptr);
            bool clockValid = now > 1700000000;
            struct tm lt; if (clockValid) localtime_r(&now, &lt);
            if (lblHomeClock) {
                char tb[24] = "--:--";
                // Local Central time only. Never show GPS UTC as if local
                // (that was the wrong-time tile); GPS epoch sets the clock
                // in transport, then this renders it with the TZ rules.
                if (clockValid) strftime(tb, sizeof(tb), "%I:%M%p", &lt);
                lv_label_set_text(lblHomeClock, tb);
            }
            if (lblHomeDate) {
                char db[28] = "syncing time";
                if (clockValid) strftime(db, sizeof(db), "%a %b %d %Y", &lt);
                lv_label_set_text(lblHomeDate, db);
            }
            if (lblHomeWeather) {
                // Today only: high/low. Icon is ONLY sun (day) or crescent
                // moon (night) - a day/night indicator, no cloud/rain icons.
                int nowMin = clockValid ? lt.tm_hour * 60 + lt.tm_min : 720;
                bool isDay = clockValid ? (nowMin >= st.wxSunriseMin && nowMin < st.wxSunsetMin) : true;
                if (st.wxValid)
                    lv_label_set_text_fmt(lblHomeWeather, "today\nH%d  L%d",
                        st.wxHi[0], st.wxLo[0]);
                else
                    lv_label_set_text(lblHomeWeather, st.wifiConnected ? "weather loading..." : "weather: tap for wi-fi");
                static int lastIsDay = -1;
                if ((int)isDay != lastIsDay) {
                    lastIsDay = (int)isDay;
                    drawWxIcon(0, isDay); // code 0 + day=sun, night=crescent moon
                }
            }
            const auto& msgs = transport.messages();
            String prev = transport.rrcStatus();
            if (transport.rrcJoined() && transport.rrcLastMsgMs() == 0)
                prev = "joined #public - quiet so far";
            for (int i = (int)msgs.size() - 1; i >= 0; i--)
                if (msgs[i].peerHash == "public" && !msgs[i].outgoing) { prev = msgs[i].senderLabel + ": " + msgs[i].body.substring(0, 42); break; }
            if (lblHomePublic)
                lv_label_set_text_fmt(lblHomePublic, "irc chat\n%s", ircClient.status().c_str());
            String last = "";
            for (auto& m : msgs) if (!m.outgoing && m.peerHash != "system") last = m.senderLabel + ": " + m.body.substring(0, 30);
            if (lblHomeUnread) lv_label_set_text_fmt(lblHomeUnread, LV_SYMBOL_ENVELOPE " %d unread\nIRC/APRS", ircClient.unread() + aprsClient.unread());
            if (lblHomeNear)
                lv_label_set_text_fmt(lblHomeNear, "aprs-is\n%s", aprsClient.status().c_str());
            {   // Tiles light up (brighten) on activity, then settle back.
                // No flip/animation objects: just bg color, zero extra RAM.
                static uint32_t lastPeers = 0, lastRrcMsg = 0, lastMinute = 0;
                static bool lastWx = false;
                static uint32_t litUntil[4] = {0,0,0,0};
                uint32_t nowMs = millis();
                if (transport.peers().size() != lastPeers) { lastPeers = transport.peers().size(); litUntil[0] = nowMs + 1200; }
                if (transport.rrcLastMsgMs() != lastRrcMsg) { lastRrcMsg = transport.rrcLastMsgMs(); litUntil[1] = nowMs + 1200; }
                if (st.wxValid != lastWx) { lastWx = st.wxValid; litUntil[2] = nowMs + 1200; }
                uint32_t minute = (uint32_t)(now > 1700000000 ? now / 60 : 0);
                if (minute && minute != lastMinute) { lastMinute = minute; litUntil[3] = nowMs + 800; }
                auto lit = [&](lv_obj_t* t, lv_color_t base, int i) {
                    if (t) lv_obj_set_style_bg_color(t,
                        nowMs < litUntil[i] ? lv_color_mix(lv_color_white(), base, 110) : base, 0);
                };
                lit(tileNearest, COL_OK, 0);
                lit(tilePublic, TILE_COBALT, 1);
                lit(tileWeather, TILE_TEAL, 2);
                lit(tileClock, TILE_PURPLE, 3);
            }
        }
        if (chatInput) {
            lv_textarea_set_placeholder_text(chatInput,
                activePeerHash != "public" ? "Type message..." :
                transport.rrcJoined() ? "Message #public..." : "Handshake first - type to queue...");
            int lim = chatCharLimit();
            if ((int)lv_textarea_get_max_length(chatInput) != lim)
                lv_textarea_set_max_length(chatInput, lim);
            if (lblCharCount) {
                const char* s = lv_textarea_get_text(chatInput);
                lv_label_set_text_fmt(lblCharCount, "%u/%d", (unsigned)(s ? strlen(s) : 0), lim);
            }
        }
        if (lblSendBtn)
            lv_label_set_text(lblSendBtn,
                (activePeerHash == "public" && !transport.rrcJoined()) ? "Send Handshake" : "Send");
        if (overlayMap && !lv_obj_has_flag(overlayMap, LV_OBJ_FLAG_HIDDEN)) {
            // Schematic map: mesh dots + city marker + compass arrow (GPS heading)
            static lv_color_t* mbuf = (lv_color_t*)heap_caps_malloc(276 * 72 * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!mbuf) return;
            lv_canvas_set_buffer(mapCanvas, mbuf, 276, 72, LV_IMG_CF_TRUE_COLOR);
            lv_canvas_fill_bg(mapCanvas, lv_color_hex(0x04141D), LV_OPA_COVER);
            lv_draw_line_dsc_t ld; lv_draw_line_dsc_init(&ld);
            ld.color = lv_color_hex(0x14505F); ld.width = 1;
            for (int gx = 0; gx < 276; gx += 34) {
                lv_point_t seg[2] = {{(lv_coord_t)gx, 0}, {(lv_coord_t)gx, 72}};
                lv_canvas_draw_line(mapCanvas, seg, 2, &ld);
            }
            for (int gy = 0; gy < 72; gy += 18) {
                lv_point_t seg[2] = {{0, (lv_coord_t)gy}, {276, (lv_coord_t)gy}};
                lv_canvas_draw_line(mapCanvas, seg, 2, &ld);
            }
            lv_draw_rect_dsc_t dd; lv_draw_rect_dsc_init(&dd);
            dd.bg_color = COL_ACCENT; dd.radius = LV_RADIUS_CIRCLE; dd.bg_opa = LV_OPA_COVER;
            lv_canvas_draw_rect(mapCanvas, 132, 30, 12, 12, &dd); // city marker (center)
            if (gps.hasCourse) {
                double rad = (gps.courseDeg - 90.0) * 3.14159265 / 180.0;
                lv_draw_line_dsc_t ad; lv_draw_line_dsc_init(&ad);
                ad.color = lv_color_hex(0xFACC15); ad.width = 3;
                lv_point_t seg[2] = {{138, 36},
                    {(lv_coord_t)(138 + 34 * cos(rad)), (lv_coord_t)(36 + 30 * sin(rad))}};
                lv_canvas_draw_line(mapCanvas, seg, 2, &ad);
            }
            const char* dirs[8] = {"N","NE","E","SE","S","SW","W","NW"};
            lv_label_set_text_fmt(lblMapInfo, "%s\n%s | %s\nCompass: %s",
                transport.fuzzedCityText().c_str(),
                gps.hasFix ? "GPS fix" : "GPS searching",
                st.mapTileStatus.c_str(),
                gps.hasCourse ? (String(dirs[((int)((gps.courseDeg + 22.5) / 45.0)) % 8]) +
                                 " " + String((int)gps.courseDeg) + "deg (GPS heading)").c_str()
                              : "move for GPS heading (no magnetometer)");
        }
        if (activeTab == 8 && lblIrcHeader) lv_label_set_text(lblIrcHeader, ircClient.status().c_str());
        if (activeTab == 9 && lblAprsHeader) lv_label_set_text(lblAprsHeader, aprsClient.status().c_str());
        lv_label_set_text_fmt(lblRadioHw, "LXMF: %s | Bat: %.2fV", st.protocolReady ? st.localAddressHex.substring(0,16).c_str() : "protocol not ready", batVolts);
    }
}
