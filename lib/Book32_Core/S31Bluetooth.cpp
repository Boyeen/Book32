#include "S31Bluetooth.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include <atomic>
#include <math.h>
#include <vector>
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <freertos/semphr.h>
#include "BatteryMgr.h"
#include <WiFi.h>
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_a2dp_legacy_api.h"
#include "esp_avrc_api.h"

namespace {
constexpr const char* PREFS = "s31-bt";
constexpr uint32_t RING_FRAMES = 16384;  // 370 ms at 44.1 kHz, in PSRAM
constexpr uint32_t RING_MASK = RING_FRAMES - 1;

struct Found {
    esp_bd_addr_t bda;
    String name;
    bool audio;
};

std::atomic<S31Bluetooth::State> s_state{S31Bluetooth::OFF};
std::atomic<bool> s_dropped{false};
std::atomic<bool> s_wantDisconnect{false};
std::atomic<bool> s_testTone{false};
std::atomic<uint32_t> s_devicesRevision{0};
SemaphoreHandle_t s_lock = nullptr;  // guards the strings and lists below
std::vector<Found> s_found;
String s_address, s_name;            // remembered earbuds ("aa:bb:..")
esp_bd_addr_t s_peer = {0};          // the earbuds being connected / connected
String s_peerName;
bool s_connectAfterScan = false;     // a connect asked for while scanning
std::atomic<bool> s_profileReady{false};   // A2DP source initialised (an event, after start())
std::atomic<bool> s_connectWhenReady{false};

// The ring: written by the producer (write(), only it moves s_head), drained
// by the Bluetooth task's data callback (only it moves s_tail).
int16_t* s_ring = nullptr;
std::atomic<uint32_t> s_head{0}, s_tail{0};
std::atomic<bool> s_flush{false};
std::atomic<uint32_t> s_sent{0}, s_silent{0}, s_underruns{0};
uint32_t s_toneSample = 0;

void lock() { xSemaphoreTake(s_lock, portMAX_DELAY); }
void unlock() { xSemaphoreGive(s_lock); }

String bdaText(const uint8_t* bda) {
    char b[18];
    snprintf(b, sizeof b, "%02x:%02x:%02x:%02x:%02x:%02x", bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
    return b;
}

bool parseBda(const String& text, esp_bd_addr_t out) {
    unsigned b[6];
    if (sscanf(text.c_str(), "%x:%x:%x:%x:%x:%x", b, b + 1, b + 2, b + 3, b + 4, b + 5) != 6) return false;
    for (int i = 0; i < 6; ++i) out[i] = uint8_t(b[i]);
    return true;
}

// Absolute volume (AVRCP 1.4): earbuds such as the WH-1000XM5 leave the
// volume to the player, so their swipes arrive as "set volume N" (0..127)
// and the samples are scaled here. Kept in NVS ("vol").
constexpr uint8_t DEFAULT_VOLUME = 70;
constexpr int VOLUME_STEP_FACTOR = 2;  // headphone swipe steps, made larger
std::atomic<uint8_t> s_absVolume{DEFAULT_VOLUME};
std::atomic<int32_t> s_volumeGain{0};          // Q15; set from s_absVolume
std::atomic<bool> s_absVolumeUsed{false};      // these earbuds asked for it
std::atomic<bool> s_volumeNotify{false};       // they want to hear of changes
std::atomic<uint32_t> s_volumeChangedAt{0};    // to save it once the swipes stop

void setGain(uint8_t volume) {
    const float v = volume / 127.0f;
    s_volumeGain = int32_t(32768 * v * v);  // the same square curve as the speaker
}

void loadEarbuds() {
    Preferences prefs;
    if (!prefs.begin(PREFS, true)) return;  // nothing saved yet
    const String a = prefs.getString("addr", ""), n = prefs.getString("name", "");
    s_absVolume = prefs.getUChar("vol", DEFAULT_VOLUME);
    prefs.end();
    setGain(s_absVolume);
    lock();
    s_address = a;
    s_name = n;
    unlock();
}

void saveEarbuds(const String& address, const String& name) {
    Preferences prefs;
    if (!prefs.begin(PREFS, false)) return;
    if (address.length()) {
        prefs.putString("addr", address);
        prefs.putString("name", name);
    } else {
        prefs.clear();
    }
    prefs.end();
    lock();
    s_address = address;
    s_name = name;
    unlock();
}

// The test sound of the trial: a beep in the left ear, then the right, then
// a sweep in both, every 6 s.
void testTone(int16_t* out, int frames) {
    for (int i = 0; i < frames; ++i, ++s_toneSample) {
        float l = 0, r = 0;
        const float t = s_toneSample / float(S31Bluetooth::SAMPLE_RATE);
        const float cycle = fmodf(t, 6.0f);
        if (cycle < 1.0f) l = sinf(2 * M_PI * 440.0f * t);
        else if (cycle >= 1.5f && cycle < 2.5f) r = sinf(2 * M_PI * 660.0f * t);
        else if (cycle >= 3.0f) {
            const float u = (cycle - 3.0f) / 3.0f, f0 = 200.0f, k = logf(8000.0f / f0);
            l = r = 0.7f * sinf(2 * M_PI * f0 * 3.0f * (expf(k * u) - 1) / k);
        }
        out[2 * i] = int16_t(l * 6000);
        out[2 * i + 1] = int16_t(r * 6000);
    }
}

// Bluedroid asks for the next len bytes of 16-bit stereo, from its own task.
int32_t onData(uint8_t* buf, int32_t len) {
    if (!buf || len <= 0) return 0;
    int16_t* out = reinterpret_cast<int16_t*>(buf);
    const uint32_t frames = uint32_t(len) / 4;
    if (s_flush.exchange(false)) s_tail.store(s_head.load());
    if (s_testTone.load()) {
        testTone(out, int(frames));
    } else {
        uint32_t tail = s_tail.load();
        const uint32_t available = s_ring ? s_head.load() - tail : 0;
        const uint32_t n = available < frames ? available : frames;
        for (uint32_t i = 0; i < n; ++i) {
            const int16_t* f = s_ring + 2 * ((tail + i) & RING_MASK);
            if (s_absVolumeUsed.load()) {
                const int32_t g = s_volumeGain.load();
                out[2 * i] = int16_t((f[0] * g) >> 15);
                out[2 * i + 1] = int16_t((f[1] * g) >> 15);
            } else {
                out[2 * i] = f[0];
                out[2 * i + 1] = f[1];
            }
        }
        if (n) s_tail.store(tail + n);
        if (n < frames) {
            memset(out + 2 * n, 0, (frames - n) * 4);
            s_silent += frames - n;
            if (available) ++s_underruns;  // ran dry mid-sound (not just idle)
        }
    }
    s_sent += frames;
    return int32_t(frames * 4);
}

void startConnect() {
    S31Bluetooth::State expected = s_state.load();
    if (expected == S31Bluetooth::CONNECTING || expected == S31Bluetooth::CONNECTED ||
        expected == S31Bluetooth::STREAMING) return;
    if (!s_profileReady) {  // just started: connect once A2DP is ready
        s_connectWhenReady = true;
        s_state = S31Bluetooth::CONNECTING;
        return;
    }
    s_state = S31Bluetooth::CONNECTING;
    Serial.printf("S31 Bluetooth: connecting to %s (%s)\n", bdaText(s_peer).c_str(), s_peerName.c_str());
    if (esp_a2d_source_connect(s_peer) != ESP_OK) {
        Serial.println("S31 Bluetooth: connect refused");
        s_state = S31Bluetooth::READY;
    }
}

void onGap(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param) {
    switch (event) {
        case ESP_BT_GAP_DISC_RES_EVT: {
            Found f;
            memcpy(f.bda, param->disc_res.bda, ESP_BD_ADDR_LEN);
            f.audio = false;
            for (int i = 0; i < param->disc_res.num_prop; ++i) {
                esp_bt_gap_dev_prop_t* p = param->disc_res.prop + i;
                if (p->type == ESP_BT_GAP_DEV_PROP_COD) {
                    const uint32_t cod = *(uint32_t*)p->val;
                    f.audio = esp_bt_gap_is_valid_cod(cod) &&
                              ((esp_bt_gap_get_cod_srvc(cod) & ESP_BT_COD_SRVC_RENDERING) ||
                               esp_bt_gap_get_cod_major_dev(cod) == ESP_BT_COD_MAJOR_DEV_AV);
                } else if (p->type == ESP_BT_GAP_DEV_PROP_BDNAME) {
                    f.name = String((const char*)p->val).substring(0, p->len);
                } else if (p->type == ESP_BT_GAP_DEV_PROP_EIR && !f.name.length()) {
                    uint8_t len = 0;
                    uint8_t* n = esp_bt_gap_resolve_eir_data((uint8_t*)p->val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
                    if (!n) n = esp_bt_gap_resolve_eir_data((uint8_t*)p->val, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
                    if (n) {
                        char b[ESP_BT_GAP_MAX_BDNAME_LEN + 1];
                        memcpy(b, n, len);
                        b[len] = 0;
                        f.name = b;
                    }
                }
            }
            lock();
            bool known = false;
            for (auto& g : s_found)
                if (!memcmp(g.bda, f.bda, ESP_BD_ADDR_LEN)) {
                    if (f.name.length()) g.name = f.name;
                    g.audio = g.audio || f.audio;
                    known = true;
                }
            if (!known && s_found.size() < 24) s_found.push_back(f);
            unlock();
            ++s_devicesRevision;
            if (!known) Serial.printf("S31 Bluetooth: found %s %s%s\n", bdaText(f.bda).c_str(),
                                      f.name.length() ? f.name.c_str() : "(no name)", f.audio ? " [audio]" : "");
            break;
        }
        case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
            if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
                if (s_state == S31Bluetooth::SCANNING) s_state = S31Bluetooth::READY;
                Serial.println("S31 Bluetooth: scan done");
                ++s_devicesRevision;
                if (s_connectAfterScan) {
                    s_connectAfterScan = false;
                    startConnect();
                }
            }
            break;
        case ESP_BT_GAP_AUTH_CMPL_EVT:
            Serial.printf("S31 Bluetooth: %s with %s\n",
                          param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS ? "paired" : "pairing failed",
                          (const char*)param->auth_cmpl.device_name);
            break;
        case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
            if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
                const String name = (const char*)param->read_rmt_name.rmt_name;
                Serial.printf("S31 Bluetooth: the earbuds are \"%s\"\n", name.c_str());
                s_peerName = name;
                saveEarbuds(bdaText(s_peer), name);
            }
            break;
        case ESP_BT_GAP_PIN_REQ_EVT: {
            esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
            break;
        }
        case ESP_BT_GAP_CFM_REQ_EVT:
            esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
            break;
        default:
            break;
    }
}

void onA2d(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* param) {
    switch (event) {
        case ESP_A2D_CONNECTION_STATE_EVT: {
            const auto st = param->conn_stat.state;
            if (st == ESP_A2D_CONNECTION_STATE_CONNECTED) {
                memcpy(s_peer, param->conn_stat.remote_bda, ESP_BD_ADDR_LEN);
                s_state = S31Bluetooth::CONNECTED;
                Serial.printf("S31 Bluetooth: connected to %s\n", bdaText(s_peer).c_str());
                // Remember them: the earbuds now in use.
                String name = s_peerName;
                saveEarbuds(bdaText(s_peer), name);
                if (!name.length()) esp_bt_gap_read_remote_name(s_peer);  // connected by address alone
                esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
            } else if (st == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
                const bool was = s_state == S31Bluetooth::CONNECTED || s_state == S31Bluetooth::STREAMING ||
                                 s_state == S31Bluetooth::CONNECTING;
                const bool asked = s_wantDisconnect.exchange(false);
                s_state = S31Bluetooth::READY;
                if (was && !asked) s_dropped = true;
                s_flush = true;  // what was queued for them is stale by the time they are back
                s_absVolumeUsed = false;  // the next earbuds say again whether they set it
                s_volumeNotify = false;
                Serial.printf("S31 Bluetooth: disconnected%s\n", asked ? "" : " (not asked)");
            }
            break;
        }
        case ESP_A2D_MEDIA_CTRL_ACK_EVT: {
            const auto cmd = param->media_ctrl_stat.cmd;
            const bool ok = param->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS;
            if (cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
                if (ok) esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
                else Serial.println("S31 Bluetooth: earbuds not ready for sound");
            } else if (cmd == ESP_A2D_MEDIA_CTRL_START) {
                if (ok) s_state = S31Bluetooth::STREAMING;
                Serial.println(ok ? "S31 Bluetooth: streaming" : "S31 Bluetooth: earbuds refused the stream");
            } else if (cmd == ESP_A2D_MEDIA_CTRL_SUSPEND && ok) {
                if (s_state == S31Bluetooth::STREAMING) s_state = S31Bluetooth::CONNECTED;
            }
            break;
        }
        case ESP_A2D_PROF_STATE_EVT:
            if (param->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS) {
                s_profileReady = true;
                if (s_connectWhenReady.exchange(false)) {
                    s_state = S31Bluetooth::READY;
                    startConnect();
                }
            }
            break;
        default:
            break;
    }
}

// As AVRCP controller: watch the earbuds' own volume (their swipes change
// it). Absolute-volume earbuds such as the WH-1000XM5 report each change and
// may wait for the player to confirm it.
void onAvrc(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t* param) {
    switch (event) {
        case ESP_AVRC_CT_CONNECTION_STATE_EVT:
            Serial.printf("S31 Bluetooth: remote control link %s\n", param->conn_stat.connected ? "up" : "down");
            if (param->conn_stat.connected) esp_avrc_ct_send_get_rn_capabilities_cmd(0);
            break;
        case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT: {
            const bool volume = esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_TEST,
                                                                   &param->get_rn_caps_rsp.evt_set, ESP_AVRC_RN_VOLUME_CHANGE);
            Serial.printf("S31 Bluetooth: earbuds report volume changes: %s\n", volume ? "yes" : "no");
            if (volume) esp_avrc_ct_send_register_notification_cmd(1, ESP_AVRC_RN_VOLUME_CHANGE, 0);
            break;
        }
        case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
            if (param->change_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
                // Their own steps are small; each swipe step counts twice
                // (our own setting echoing back is just noted).
                static int s_lastVolume = -1, s_sentVolume = -1;
                const int v = param->change_ntf.event_parameter.volume;
                esp_avrc_ct_send_register_notification_cmd(1, ESP_AVRC_RN_VOLUME_CHANGE, 0);  // the next one
                if (v == s_sentVolume || s_lastVolume < 0) {
                    Serial.printf("S31 Bluetooth: earbuds report volume %d of 127\n", v);
                    s_lastVolume = v;
                    s_sentVolume = -1;
                    break;
                }
                int target = s_lastVolume + VOLUME_STEP_FACTOR * (v - s_lastVolume);
                target = target < 0 ? 0 : (target > 127 ? 127 : target);
                Serial.printf("S31 Bluetooth: earbuds volume %d -> %d, set to %d\n", s_lastVolume, v, target);
                s_lastVolume = target;
                s_sentVolume = target;
                esp_avrc_ct_send_set_absolute_volume_cmd(2, uint8_t(target));
            }
            break;
        case ESP_AVRC_CT_SET_ABSOLUTE_VOLUME_RSP_EVT:
            Serial.printf("S31 Bluetooth: earbuds set volume %u\n", unsigned(param->set_volume_rsp.volume));
            break;
        case ESP_AVRC_CT_REMOTE_FEATURES_EVT:
            Serial.printf("S31 Bluetooth: earbuds remote-control features 0x%lx\n", (unsigned long)param->rmt_feats.feat_mask);
            break;
        default:
            break;
    }
}

// The earbuds' own buttons: AVRCP pass-through commands to us as the target.
// Taken by the main loop (takeRemoteKey()); this runs on Bluedroid's task.
std::atomic<uint8_t> s_remoteKey{0};
void onAvrcTarget(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t* param) {
    if (event == ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT && param->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
        s_absVolumeUsed = true;
        s_volumeNotify = true;
        esp_avrc_rn_param_t rn = {};
        rn.volume = s_absVolume.load();
        esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM, &rn);
        Serial.printf("S31 Bluetooth: the earbuds use absolute volume (now %u of 127)\n", unsigned(rn.volume));
        return;
    }
    if (event == ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT) {
        s_absVolumeUsed = true;
        s_absVolume = param->set_abs_vol.volume;
        setGain(param->set_abs_vol.volume);
        s_volumeChangedAt = millis() | 1;
        Serial.printf("S31 Bluetooth: earbuds volume %u of 127\n", unsigned(param->set_abs_vol.volume));
        if (s_volumeNotify.exchange(false)) {
            esp_avrc_rn_param_t rn = {};
            rn.volume = param->set_abs_vol.volume;
            esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_CHANGED, &rn);
        }
        return;
    }
    if (event != ESP_AVRC_TG_PASSTHROUGH_CMD_EVT || param->psth_cmd.key_state != ESP_AVRC_PT_CMD_STATE_PRESSED) return;
    S31Bluetooth::RemoteKey key = S31Bluetooth::KEY_NONE;
    switch (param->psth_cmd.key_code) {
        case ESP_AVRC_PT_CMD_PLAY:
        case ESP_AVRC_PT_CMD_PAUSE: key = S31Bluetooth::KEY_PLAY_PAUSE; break;
        case ESP_AVRC_PT_CMD_FORWARD: key = S31Bluetooth::KEY_FORWARD; break;
        case ESP_AVRC_PT_CMD_BACKWARD: key = S31Bluetooth::KEY_BACKWARD; break;
        default: break;
    }
    Serial.printf("S31 Bluetooth: earbuds button 0x%02X\n", param->psth_cmd.key_code);
    if (key != S31Bluetooth::KEY_NONE) s_remoteKey = key;
}
}  // namespace

namespace S31Bluetooth {
bool start() {
    if (s_state != OFF) return true;
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_ring) {
        s_ring = static_cast<int16_t*>(heap_caps_calloc(RING_FRAMES * 2, sizeof(int16_t),
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!s_ring) { Serial.println("S31 Bluetooth: no memory for the sound ring"); return false; }
    }
    loadEarbuds();
    const size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    esp_err_t e;
    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE &&
        (e = esp_bt_controller_init(&cfg)) != ESP_OK) {
        Serial.printf("S31 Bluetooth: controller init: %s\n", esp_err_to_name(e));
        return false;
    }
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED &&
        (e = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT)) != ESP_OK) {
        Serial.printf("S31 Bluetooth: controller enable: %s\n", esp_err_to_name(e));
        return false;
    }
    esp_bluedroid_config_t bcfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    if ((e = esp_bluedroid_init_with_cfg(&bcfg)) != ESP_OK || (e = esp_bluedroid_enable()) != ESP_OK) {
        Serial.printf("S31 Bluetooth: Bluedroid: %s\n", esp_err_to_name(e));
        return false;
    }
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;  // "just works" pairing: no screen code
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap));
    esp_bt_pin_code_t pin;
    esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_VARIABLE, 0, pin);
    esp_bt_gap_set_device_name("InkDeck");
    esp_bt_gap_register_callback(onGap);
    esp_avrc_ct_init();
    esp_avrc_ct_register_callback(onAvrc);
    esp_avrc_tg_register_callback(onAvrcTarget);
    if (esp_avrc_tg_init() == ESP_OK) {
        esp_avrc_psth_bit_mask_t keys = {};
        for (uint8_t k : {ESP_AVRC_PT_CMD_PLAY, ESP_AVRC_PT_CMD_PAUSE, ESP_AVRC_PT_CMD_FORWARD, ESP_AVRC_PT_CMD_BACKWARD})
            esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &keys, esp_avrc_pt_cmd_t(k));
        esp_avrc_tg_set_psth_cmd_filter(ESP_AVRC_PSTH_FILTER_SUPPORTED_CMD, &keys);
        esp_avrc_rn_evt_cap_mask_t events = {};
        esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &events, ESP_AVRC_RN_VOLUME_CHANGE);
        esp_avrc_tg_set_rn_evt_cap(&events);
    }
    if ((e = esp_a2d_register_callback(onA2d)) != ESP_OK ||
        (e = esp_a2d_source_register_data_callback(onData)) != ESP_OK ||
        (e = esp_a2d_source_init()) != ESP_OK) {
        Serial.printf("S31 Bluetooth: A2DP: %s\n", esp_err_to_name(e));
        return false;
    }
    // Earbuds are reached by us; nothing needs to find or reach the reader.
    esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
    s_state = READY;
    const size_t after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    Serial.printf("S31 Bluetooth: up (%s), %u bytes of internal RAM, %u left\n",
                  bdaText(esp_bt_dev_get_address()).c_str(), unsigned(before - after), unsigned(after));
    return true;
}

bool started() { return s_state != OFF; }
State state() { return s_state; }
const char* stateName(State s) {
    switch (s) {
        case OFF: return "off";
        case READY: return "ready";
        case SCANNING: return "scanning";
        case CONNECTING: return "connecting";
        case CONNECTED: return "connected";
        case STREAMING: return "streaming";
    }
    return "?";
}
bool connected() { return s_state == CONNECTED || s_state == STREAMING; }
bool streaming() { return s_state == STREAMING; }

void scan() {
    if (!start() || s_state != READY) return;
    lock();
    s_found.clear();
    unlock();
    ++s_devicesRevision;
    s_state = SCANNING;
    if (esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0) != ESP_OK) s_state = READY;
}
bool scanning() { return s_state == SCANNING; }
uint32_t devicesRevision() { return s_devicesRevision; }
size_t deviceCount() {
    if (!s_lock) return 0;
    lock();
    const size_t n = s_found.size();
    unlock();
    return n;
}
bool device(size_t index, String& address, String& name, bool& audio) {
    if (!s_lock) return false;
    lock();
    const bool ok = index < s_found.size();
    if (ok) {
        address = bdaText(s_found[index].bda);
        name = s_found[index].name;
        audio = s_found[index].audio;
    }
    unlock();
    return ok;
}

void connect(const String& address, const String& name) {
    if (!start()) return;
    esp_bd_addr_t bda;
    if (!parseBda(address, bda)) return;
    if (connected()) {
        if (!memcmp(bda, s_peer, ESP_BD_ADDR_LEN)) return;  // already these
        disconnect();
    }
    memcpy(s_peer, bda, ESP_BD_ADDR_LEN);
    s_peerName = name;
    if (s_state == SCANNING) {
        s_connectAfterScan = true;  // the radio is busy: connect once the scan stops
        esp_bt_gap_cancel_discovery();
        return;
    }
    startConnect();
}

bool reconnect() {
    if (!start()) return false;
    lock();
    const String a = s_address, n = s_name;
    unlock();
    if (!a.length()) return false;
    connect(a, n);
    return true;
}

void disconnect() {
    if (!connected() && s_state != CONNECTING) return;
    s_wantDisconnect = true;
    esp_a2d_source_disconnect(s_peer);
}

void disconnectForSleep(uint32_t waitMs) {
    if (!connected() && s_state != CONNECTING) return;
    const uint32_t start = millis();
    disconnect();
    // The earbuds hear the link close (rather than lose it), so they are
    // free at once and come back quickly when the device wakes.
    while ((connected() || s_state == CONNECTING) && millis() - start < waitMs) delay(20);
    Serial.printf("S31 Bluetooth: %s for sleep after %u ms\n", connected() ? "still connected" : "disconnected",
                  unsigned(millis() - start));
}

void forget() {
    disconnect();
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    lock();
    const String a = s_address;
    unlock();
    esp_bd_addr_t bda;
    if (started() && parseBda(a, bda)) esp_bt_gap_remove_bond_device(bda);  // its pairing key too
    saveEarbuds("", "");
}

bool hasEarbuds() { return earbudsAddress().length() > 0; }
String earbudsAddress() {
    if (!s_lock) { s_lock = xSemaphoreCreateMutex(); loadEarbuds(); }
    lock();
    const String a = s_address;
    unlock();
    return a;
}
String earbudsName() {
    if (!s_lock) { s_lock = xSemaphoreCreateMutex(); loadEarbuds(); }
    lock();
    const String n = s_name.length() ? s_name : s_address;
    unlock();
    return n;
}
bool takeDropped() { return s_dropped.exchange(false); }

size_t write(const int16_t* leftRight, size_t frames) {
    if (!s_ring || !leftRight) return 0;
    uint32_t head = s_head.load();
    const uint32_t room = RING_FRAMES - (head - s_tail.load());
    const size_t n = frames < room ? frames : room;
    for (size_t i = 0; i < n; ++i) {
        int16_t* f = s_ring + 2 * ((head + i) & RING_MASK);
        f[0] = leftRight[2 * i];
        f[1] = leftRight[2 * i + 1];
    }
    s_head.store(head + uint32_t(n));
    return n;
}
uint32_t buffered() { return s_head.load() - s_tail.load(); }
uint32_t capacity() { return RING_FRAMES; }
void flush() { s_flush = true; }
void setTestTone(bool on) {
    s_toneSample = 0;
    s_testTone = on;
}

void update() {
    // The earbuds' volume, saved once the swipes have stopped for 2 s.
    const uint32_t changedAt = s_volumeChangedAt.load();
    if (changedAt && millis() - changedAt > 2000) {
        s_volumeChangedAt = 0;
        Preferences prefs;
        if (prefs.begin(PREFS, false)) { prefs.putUChar("vol", s_absVolume.load()); prefs.end(); }
    }
    // A connect can go unanswered (seen while Wi-Fi was busy): give up after 15 s.
    static uint32_t connectingSince = 0;
    if (s_state.load() == CONNECTING) {
        if (!connectingSince) connectingSince = millis() | 1;
        else if (millis() - connectingSince > 15000) {
            Serial.println("S31 Bluetooth: no answer from the earbuds; giving up");
            s_connectWhenReady = false;
            s_wantDisconnect = true;
            esp_a2d_source_disconnect(s_peer);
            s_state = READY;
            connectingSince = 0;
        }
    } else connectingSince = 0;
    // While earbuds play, no background Wi-Fi reconnects: each scans every
    // channel, and the shared radio then starves the stream for a second or
    // more (a gap heard in testing). Checked once per session, so a network
    // picked on the Wi-Fi page meanwhile is left alone; restored afterwards.
    static bool wifiChecked = false, wifiParked = false;
    if (s_state.load() == STREAMING) {
        if (!wifiChecked) {
            wifiChecked = true;
            if ((WiFi.getMode() & WIFI_MODE_STA) && WiFi.status() != WL_CONNECTED && WiFi.getAutoReconnect()) {
                WiFi.setAutoReconnect(false);
                wifiParked = true;
                Serial.println("S31 Bluetooth: Wi-Fi reconnects paused while the earbuds play");
            }
        }
    } else if (wifiChecked) {
        wifiChecked = false;
        if (wifiParked) { WiFi.setAutoReconnect(true); wifiParked = false; }
    }
    static bool holding = false;
    const State s = s_state.load();
    const bool want = s == SCANNING || s == CONNECTING || s == CONNECTED || s == STREAMING;
    if (want == holding) return;
    holding = want;
    if (want) BatteryMgr::getInstance().holdFullSpeed();  // the main loop: at once
    else BatteryMgr::getInstance().releaseFullSpeed();
}

bool absoluteVolume() { return s_absVolumeUsed.load(); }

RemoteKey takeRemoteKey() { return RemoteKey(s_remoteKey.exchange(0)); }

String status() {
    switch (s_state.load()) {
        case OFF: return "Bluetooth off";
        case READY: return hasEarbuds() ? earbudsName() + " not connected" : "No earbuds";
        case SCANNING: return "Looking for earbuds...";
        case CONNECTING: return "Connecting to " + (s_peerName.length() ? s_peerName : bdaText(s_peer)) + "...";
        case CONNECTED:
        case STREAMING: return "Connected: " + earbudsName();
    }
    return "";
}

void printStatus() {
    static uint32_t lastMs = 0, lastSent = 0;
    const uint32_t now = millis(), sent = s_sent.load();
    const float secs = lastMs ? (now - lastMs) / 1000.0f : 0;
    Serial.printf("S31 Bluetooth: %s, earbuds %s (%s), buffered %u, %.0f frames/s sent, silent %u, underruns %u, "
                  "internal free %u, test tone %d\n",
                  stateName(s_state), earbudsName().c_str(), earbudsAddress().c_str(), unsigned(buffered()),
                  secs > 0 ? (sent - lastSent) / secs : 0.0f, unsigned(s_silent.load()),
                  unsigned(s_underruns.load()),
                  unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)), int(s_testTone.load()));
    lastMs = now;
    lastSent = sent;
}
}  // namespace S31Bluetooth
#endif
