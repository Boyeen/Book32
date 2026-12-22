#include "MetalioAudio.h"
#include "S31Bluetooth.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include <Arduino.h>
#include <driver/i2s_std.h>
#include <atomic>
#include <math.h>
#include <vector>
#include <Preferences.h>
#include "DisplayMgr.h"
#include "FastRam.h"
#include "MetalioBoard.h"
#include <freertos/queue.h>
#include <freertos/semphr.h>

namespace {
constexpr int UART_TX = 39, UART_RX = 38;  // to / from the Bluetooth audio chip
constexpr int AUDIO_BCLK = 42, AUDIO_WS = 43, AUDIO_DOUT = 44;
// The chip is the I2S clock master, at 16 kHz, in both of its modes used here
// (speaker and Bluetooth transmit), as in the vendor's firmware. Never drive
// BCLK/WS from this side: against the chip's own clock the earbuds get static,
// and the chip then stops answering until its power is cut (2026-12-16).
// AT+SAMPLE (a higher rate) is refused by this chip's firmware, V1.00.
constexpr uint32_t SAMPLE_RATE = 16000;
constexpr int CLICK_LEAD_MS = 12;   // silence while the amplifier wakes
constexpr int CLICK_MS = 28;
constexpr int CLICK_SAMPLES = SAMPLE_RATE * (CLICK_LEAD_MS + CLICK_MS) / 1000;

std::atomic<bool> s_ready{false};
std::atomic<bool> s_started{false};
std::atomic<bool> s_chipSettled{false};  // the chip's start-up finished (ready or not)
i2s_chan_handle_t s_tx = nullptr;
int32_t* s_click = nullptr;  // stereo frames at full volume
uint8_t s_clickVolume = 255;          // what s_scaled holds (the sound task's)
std::atomic<uint8_t> s_clickRequest{0};   // a click to play, at this volume (0 = none)
std::atomic<uint16_t> s_clickDelay{0};    // ms before it
std::atomic<uint32_t> s_clicks{0}, s_clicksCut{0};
int32_t* s_scaled = nullptr;
// Game sound: one task writes 15 ms chunks while a tone is set or a stream
// is on: the square-wave tone plus the streamed samples.
constexpr int TONE_FRAMES = 240;  // 15 ms per write
std::atomic<uint32_t> s_toneHz{0};
std::atomic<uint8_t> s_toneVolume{0};
TaskHandle_t s_toneTask = nullptr;
int32_t* s_toneBuffer = nullptr;

// The stream: a ring of 16 kHz stereo frames (PSRAM, 32 KB), filled by the
// emulator (stream(), the only writer of s_head) and drained by the task
// (the only writer of s_tail). Play starts with STREAM_PREFILL buffered
// (covers the 33 ms batches of two frames at 30 fps); the producer nudges
// its output rate by 0.5% to keep the fill between LOW and HIGH (clock
// drift), and drops what would pass STREAM_CAP (latency bound).
constexpr uint32_t RING_SIZE = 8192, RING_MASK = RING_SIZE - 1;  // room for the music player's 70 ms
// Fill target 720 (45 ms: frames arrive in bursts of 2-3 per 37 ms scan);
// playback (re)starts at 400 (25 ms).
constexpr uint32_t STREAM_PREFILL = 400, STREAM_LOW = 480, STREAM_HIGH = 960, STREAM_CAP = 1800;
constexpr uint32_t STREAM_TIMEOUT_MS = 250;
int16_t* s_ring = nullptr;  // RING_SIZE frames of left, right
// Earbuds get the two channels; the speaker (one) gets their mix.
std::atomic<bool> s_earbuds{false};      // connected, sound goes there
std::atomic<uint32_t> s_head{0}, s_tail{0};
std::atomic<bool> s_streaming{false}, s_flush{false};
std::atomic<uint8_t> s_streamVolume{0};
std::atomic<uint32_t> s_streamAt{0};  // millis() of the last samples
std::atomic<uint32_t> s_underruns{0}, s_droppedSamples{0};
// Diagnostics (serial "audio"): I2S frames written and writes that timed out.
std::atomic<uint32_t> s_i2sFrames{0}, s_i2sTimeouts{0};
// Guards s_tx: releasePins() takes the link away (serial "chip reset").
SemaphoreHandle_t s_i2sMutex = nullptr;
std::atomic<bool> s_i2sReleased{false};
// Sound was sent for well over a second and the chip took none (it sends no
// clock): the chip's task then enters the mode afresh, which brings it back.
std::atomic<bool> s_noClock{false};
// The chip did not answer at start-up: the main loop cuts its power and
// restarts (powerCycleChip()).
std::atomic<bool> s_powerCycleWanted{false};
// The producer's resampler (emulator task only).
struct Resampler {
    unsigned rate = 0;
    uint32_t pos = 0;      // box filter: output phase, in input-rate units
    int32_t sum[2] = {0, 0};
    int count = 0;
    uint32_t frac = 0;     // linear: position past `prev`, Q16
    int32_t prev[2] = {0, 0};
    int32_t dcIn[2] = {0, 0}, dcOut[2] = {0, 0};  // DC blocker
} s_rs;

// A touch click, from the sound task: after the wait an amplifier that was
// just switched on needs, and written whole (the main loop's own write had a
// short timeout, and could cut it).
void playClick(uint8_t volume) {
    if (volume != s_clickVolume) {
        // Loudness follows the square of the setting, as the vendor's volume.
        const float gain = float(volume) * volume / 10000.0f;
        for (int i = 0; i < CLICK_SAMPLES * 2; ++i) s_scaled[i] = int32_t(s_click[i] * gain);
        s_clickVolume = volume;
    }
    if (const uint32_t wait = s_clickDelay.load()) delay(wait);
    size_t written = 0;
    const size_t size = CLICK_SAMPLES * 2 * sizeof(int32_t);
    if (!s_i2sReleased.load() && xSemaphoreTake(s_i2sMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (s_tx) i2s_channel_write(s_tx, s_scaled, size, &written, 100);
        xSemaphoreGive(s_i2sMutex);
    }
    ++s_clicks;
    if (written < size) ++s_clicksCut;
}

void soundTask(void*) {
    uint32_t phase = 0;  // in 1/65536 of a period
    bool primed = false;
    for (;;) {
        if (s_flush.exchange(false)) { s_tail.store(s_head.load()); primed = false; }
        bool streaming = s_streaming.load();
        if (streaming && millis() - s_streamAt.load() > STREAM_TIMEOUT_MS) {
            // The emulator stopped sending (paused, closed): stop with it.
            s_streaming = false;
            streaming = false;
            s_tail.store(s_head.load());
            primed = false;
        }
        const uint32_t hz = s_toneHz.load();
        if (!hz && !streaming) {
            if (const uint8_t volume = s_clickRequest.exchange(0)) { playClick(volume); continue; }
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            phase = 0;
            continue;
        }
        s_clickRequest = 0;  // no click over a tone or a stream
        int n = 0;
        uint32_t tail = s_tail.load();
        if (streaming) {
            const uint32_t available = s_head.load() - tail;
            if (!primed && available >= STREAM_PREFILL) primed = true;
            if (primed) {
                n = min<uint32_t>(available, TONE_FRAMES);
                if (n < TONE_FRAMES) { primed = false; ++s_underruns; }  // the rest silent
            }
        }
        const uint8_t streamVolume = s_streamVolume.load();
        // Samples at full scale for full volume: Game Boy and NES channels
        // peak near a quarter of full scale each, as loud as a tone.
        const int32_t gain = int32_t(65536.0f * (float(streamVolume) * streamVolume / 10000.0f));
        int32_t level = 0;
        uint32_t step = 0;
        if (hz) {
            const uint8_t volume = s_toneVolume.load();
            // Squares are loud: a quarter of full scale, then the volume curve.
            level = int32_t(0x7FFFFFFF * 0.25f * (float(volume) * volume / 10000.0f));
            step = uint32_t((uint64_t(hz) << 16) / SAMPLE_RATE);
        }
        const bool earbuds = s_earbuds.load();
        for (int i = 0; i < TONE_FRAMES; ++i) {
            int64_t l = 0, r = 0;
            if (i < n) {
                const int16_t* f = s_ring + 2 * ((tail + i) & RING_MASK);
                l = f[0];
                r = f[1];
                if (!earbuds) l = r = (l + r) / 2;
                l *= gain;
                r *= gain;
            }
            if (hz) {
                const int64_t v = (phase & 0x8000) ? -level : level;
                phase += step;
                l += v;
                r += v;
            }
            s_toneBuffer[2 * i] = int32_t(l > INT32_MAX ? INT32_MAX : l < INT32_MIN ? INT32_MIN : l);
            s_toneBuffer[2 * i + 1] = int32_t(r > INT32_MAX ? INT32_MAX : r < INT32_MIN ? INT32_MIN : r);
        }
        if (n) s_tail.store(tail + n);
        size_t written = 0;
        // Paced by the DMA ring: blocks until there is room. The timeout keeps
        // a missing clock (the chip not answering) from holding the task for good.
        esp_err_t wr = ESP_FAIL;
        if (s_i2sReleased.load()) { delay(20); continue; }
        if (xSemaphoreTake(s_i2sMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            if (s_tx) wr = i2s_channel_write(s_tx, s_toneBuffer, TONE_FRAMES * 2 * sizeof(int32_t), &written, 100);
            xSemaphoreGive(s_i2sMutex);
        }
        static int stalled = 0;
        if (written) stalled = 0;
        if (wr != ESP_OK) {
            ++s_i2sTimeouts;
            if (!written) { delay(15); if (++stalled == 15) s_noClock = true; }
        }
        s_i2sFrames += written / (2 * sizeof(int32_t));
    }
}

// The task and its buffers, made on first use.
bool soundTaskReady() {
    if (s_toneTask) return true;
    if (!s_toneBuffer) {
        s_toneBuffer = static_cast<int32_t*>(
            heap_caps_malloc(TONE_FRAMES * 2 * sizeof(int32_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (!s_toneBuffer) return false;
    }
    if (createFastTask(soundTask, "MetalioTone", 3072, nullptr, 4, &s_toneTask, tskNO_AFFINITY) != pdPASS) {
        s_toneTask = nullptr;
        return false;
    }
    return true;
}

// DC blocker (about 13 Hz) for one channel: y = x - x[-1] + 0.995 y[-1].
inline int16_t dcBlock(int c, int32_t x) {
    const int32_t y = x - s_rs.dcIn[c] + ((s_rs.dcOut[c] * 32604) >> 15);
    s_rs.dcIn[c] = x;
    s_rs.dcOut[c] = y;
    return int16_t(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
}

// Earbuds (S31Bluetooth, 44.1 kHz): frames are batched here, at the stream
// volume, then written to its ring. The fill band scales with the rate.
constexpr uint32_t BT_BATCH = 2048;
int16_t* s_btBatch = nullptr;    // BT_BATCH frames of left, right (PSRAM)
uint32_t s_btBatchFrames = 0;
int32_t s_btGain = 0;            // 1.0 = 65536
uint32_t s_streamCap = STREAM_CAP;
bool s_toEarbuds = false;        // where the producer sends now (its task only)
std::atomic<uint32_t> s_btStreamAt{0};  // millis() of the last frames to the earbuds (0: none)

inline int16_t clip16(int32_t v) { return int16_t(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

// One resampled frame, DC blocked, into the ring (or the earbuds' batch).
inline void pushSample(int32_t l, int32_t r, uint32_t& head, uint32_t& fill) {
    const int16_t yl = dcBlock(0, l), yr = dcBlock(1, r);
    if (fill >= s_streamCap) { ++s_droppedSamples; return; }
    if (s_toEarbuds) {
        if (s_btBatchFrames >= BT_BATCH) { ++s_droppedSamples; return; }
        int16_t* f = s_btBatch + 2 * s_btBatchFrames++;
        f[0] = clip16((int32_t(yl) * s_btGain) >> 16);
        f[1] = clip16((int32_t(yr) * s_btGain) >> 16);
        ++fill;
        return;
    }
    int16_t* f = s_ring + 2 * (head & RING_MASK);
    f[0] = yl;
    f[1] = yr;
    ++head;
    ++fill;
}

bool startI2s();
void buildClick();

// --- The audio chip's UART: one task owns it --------------------------------
enum Request : uint8_t { REQ_RAW };
struct Message { Request request; char address[13]; char name[40]; };
struct Device { String address, name; };
QueueHandle_t s_requests = nullptr;
SemaphoreHandle_t s_lock = nullptr;  // guards the strings below (they allocate)
std::vector<Device> s_devices;
String s_status = "Speaker";
String s_savedAddress, s_savedName;
std::atomic<uint32_t> s_devicesRevision{0};
std::atomic<uint8_t> s_mode{0};          // the chip's mode, from "SET MODE n"
// The chip's own view of the link: it reconnects remembered earbuds by itself
// when it enters mode 2 ("RECONNECT DEVICE NAME", then "CONNECT SUCCESS").
std::atomic<bool> s_linkUp{false};
std::atomic<bool> s_reconnecting{false};  // the chip said it is reconnecting
String s_reconnectName;                   // ...these earbuds (chip task only)
// A scan was made since transmit mode was entered: the chip then stays linked
// but sends no audio clock (no sound, nothing plays) until the mode is entered again.
bool s_scanned = false;
std::atomic<bool> s_scanning{false};
std::atomic<bool> s_connectResult{false}, s_connectDone{false};
std::atomic<bool> s_dropped{false};      // earbuds went away: back to the speaker
uint32_t s_transmitUntil = 0;            // mode 2 kept after a scan, for a pick
String s_rx;
uint32_t s_lines = 0;  // lines the chip has sent (chip task only)
String s_rdata;  // the calibration record read back ("V1|-1650|panel")

void lockStrings() {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();  // begin() makes it first
    xSemaphoreTake(s_lock, portMAX_DELAY);
}
void unlockStrings() { xSemaphoreGive(s_lock); }

void setStatus(const String& text) {
    lockStrings();
    s_status = text;
    unlockStrings();
}

void handleLine(const String& line) {
    ++s_lines;
    Serial.printf("Metalio audio chip: %s\n", line.c_str());
    if (line.startsWith("AT+RDATA=470,")) { s_rdata = line.substring(13); return; }
    int at = line.indexOf("SET MODE ");
    if (at >= 0) { s_mode = uint8_t(line.charAt(at + 9) - '0'); return; }
    if (line.startsWith("AT+BT:") && line.length() >= 18) {
        Device d{line.substring(6, 18), line.substring(18)};
        d.name.trim();
        lockStrings();
        bool found = false;
        for (auto& e : s_devices) if (e.address == d.address) { e = d; found = true; }
        if (!found && s_devices.size() < 24) s_devices.push_back(d);
        unlockStrings();
        ++s_devicesRevision;
        return;
    }
    if (line.indexOf("INQ COMPLETE") >= 0) { s_scanning = false; return; }
    if (line.indexOf("SLC CONNECT") >= 0) return;  // the hands-free link, after the main one
    at = line.indexOf("RECONNECT DEVICE NAME:");
    if (at >= 0) { s_reconnectName = line.substring(at + 22); s_reconnectName.trim(); s_reconnecting = true; return; }
    if (line.indexOf("CONNECT SUCCESS") >= 0) { s_linkUp = true; s_connectResult = true; s_connectDone = true; return; }
    if (line.indexOf("CONNECT TIMEOUT") >= 0) { s_connectResult = false; s_connectDone = true; return; }
    // The vendor firmware names no disconnect message: any DISCON (seen:
    // "REMOTE DISCON") that is not about the call (SCO) link means the earbuds
    // have gone.
    // ("DISCON" itself holds the letters SCO: look for them outside it.)
    if (line.indexOf("DISCON") < 0) return;
    String rest = line;
    rest.replace("DISCON", "");
    if (rest.indexOf("SCO") >= 0) return;
    s_linkUp = false;
    if (s_earbuds.exchange(false)) s_dropped = true;
}

// Reads whatever the chip has sent, handling each complete line.
void pumpLines() {
    while (Serial1.available()) {
        const char c = Serial1.read();
        if (c == '\r' || c == '\n') {
            if (s_rx.length()) handleLine(s_rx);
            s_rx = "";
        } else if (c >= 32 && c < 127 && s_rx.length() < 120) {
            s_rx += c;
        }
    }
}

void send(const char* text) {
    pumpLines();
    Serial1.print(text);
    Serial1.print("\r\n");
}

// Waits up to ms for done(), handling lines meanwhile.
template <typename F> bool waitFor(uint32_t ms, F done) {
    const uint32_t start = millis();
    while (millis() - start < ms) {
        pumpLines();
        if (done()) return true;
        delay(10);
    }
    return false;
}

// Mode 1: the speaker (I2S in). Mode 2: transmit to Bluetooth earbuds.
bool setMode(uint8_t mode) {
    s_mode = 0;
    // Any change of mode drops the link (not always with a DISCON line).
    s_linkUp = false;
    s_reconnecting = false;
    s_reconnectName = "";
    s_scanned = false;
    send(mode == 2 ? "AT+TX=1" : "AT+RX=2");
    // The vendor waits 700 ms here, but on this chip (firmware V1.00) a mode
    // command that soon after is often ignored with no reply (measured
    // 2026-12-16). The mode command alone always worked, so wait longer and
    // repeat it until the chip confirms.
    waitFor(1500, [] { return false; });
    for (int attempt = 0; attempt < 3; ++attempt) {
        send(mode == 2 ? "AT+MODE=2" : "AT+MODE=1");
        if (waitFor(2500, [mode] { return s_mode == mode; })) return true;
        Serial.printf("Metalio audio chip: no reply to mode %u (attempt %d)\n", mode, attempt + 1);
    }
    return false;
}

// Whether sound last went to the earbuds ("used" in metalio-bt). Start-up
// reconnects the remembered earbuds (S31Bluetooth) only then: Bluetooth
// takes about 60 KB of internal RAM, wasted when they are not being used.
void saveEarbudsInUse(bool used) {
    Preferences prefs;
    if (!prefs.begin("metalio-bt", false)) return;
    if (prefs.getBool("used", true) != used) prefs.putBool("used", used);
    prefs.end();
}

void chipTask(void*) {
    // The vendor waits 700 ms after the rail comes up before the first command.
    delay(700);
    bool ok = false;
    for (int attempt = 0; attempt < 4 && !ok; ++attempt) {
        if (attempt) delay(1000);
        ok = setMode(1);
        if (ok) break;
        // Only ignoring mode commands (it does that), or answering nothing?
        const uint32_t seen = s_lines;
        send("AT+GVER=1");
        if (!waitFor(1000, [seen] { return s_lines != seen; })) break;
    }
    {
        // The chip keeps its power across a restart of the ESP32, so one that
        // has stopped answering (it happens: firmware V1.00) stays that way
        // until its power is cut. Do that once; "rst" marks the try, so a chip
        // that still does not answer is left alone until the start after.
        Preferences prefs;
        if (prefs.begin("metalio-bt", false)) {
            const bool tried = prefs.getBool("rst", false);
            if (!ok || tried) prefs.putBool("rst", !ok && !tried);
            prefs.end();
            if (!ok && !tried) s_powerCycleWanted = true;
        }
    }
    if (ok) {
        buildClick();
        ok = s_click && s_scaled && startI2s();
    }
    Serial.printf("Metalio speaker: %s\n", ok ? "ready" : "unavailable");
    if (ok) {
        // The panel's factory VCOM, kept in this chip (slot 470, as the vendor
        // firmware reads it): "V1|<mV>|<panel id>". A wrong VCOM leaves a DC
        // bias that burns the picture in during long game scans.
        s_rdata = "";
        send("AT+RDATA=470");
        waitFor(1800, [] { return s_rdata.length() > 0; });
        int mv = 0;
        if (s_rdata.startsWith("V1|")) mv = s_rdata.substring(3, s_rdata.indexOf('|', 3)).toInt();
        if (mv <= -1000 && mv >= -3000 && mv % 10 == 0) {
            DisplayMgr::getInstance().getDisplay().setVcom(mv);
            Serial.printf("Metalio panel: calibrated VCOM %d mV (%s)\n", mv, s_rdata.c_str());
        } else {
            Serial.printf("Metalio panel: no VCOM calibration (\"%s\"); keeping %d mV\n", s_rdata.c_str(),
                          DisplayMgr::getInstance().getDisplay().vcom());
        }
    }
    s_ready = ok;
    if (!ok) {
        s_chipSettled = true;
        setStatus("Audio chip not answering");
        vTaskDelete(nullptr);
        return;
    }
    setStatus("Speaker");
    s_chipSettled = true;
    Message m;
    for (;;) {
        if (xQueueReceive(s_requests, &m, pdMS_TO_TICKS(50)) == pdTRUE) {
            switch (m.request) {
            case REQ_RAW:  // serial "chip <command>": replies are logged by handleLine
                send(m.name);
                break;
            }
            continue;
        }
        pumpLines();
        static uint32_t healedMs = 0;
        if (s_noClock.exchange(false) && millis() - healedMs > 30000) {
            healedMs = millis();
            Serial.println("Metalio audio chip: no audio clock; entering the mode again");
            const bool ok = setMode(1);
            setStatus(ok ? "Speaker" : "Audio chip not answering");
        }
    }
}

void request(Request r, const String& address = "", const String& name = "") {
    if (!s_requests) return;
    Message m{};
    m.request = r;
    strlcpy(m.address, address.c_str(), sizeof(m.address));
    strlcpy(m.name, name.c_str(), sizeof(m.name));
    xQueueSend(s_requests, &m, 0);
}

bool startI2s() {
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_SLAVE);
    // 4 x 15 ms: a 40 ms click fits without waiting, and streamed game
    // sound waits at most 60 ms here.
    chan.dma_desc_num = 3;    // 30 ms in the DMA ring: less delay before sound
    chan.dma_frame_num = 160;
    chan.auto_clear_after_cb = true;  // silence once a click has played
    if (i2s_new_channel(&chan, &s_tx, nullptr) != ESP_OK) return false;
    i2s_std_config_t cfg = {};
    cfg.clk_cfg.sample_rate_hz = SAMPLE_RATE;
    cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_32BIT;
    cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO;
    cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
    cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    cfg.slot_cfg.ws_width = I2S_DATA_BIT_WIDTH_32BIT;
    cfg.slot_cfg.ws_pol = false;
    cfg.slot_cfg.bit_shift = true;
#if SOC_I2S_HW_VERSION_2
    cfg.slot_cfg.left_align = true;
    cfg.slot_cfg.big_endian = false;
    cfg.slot_cfg.bit_order_lsb = false;
#endif
    cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    cfg.gpio_cfg.bclk = gpio_num_t(AUDIO_BCLK);
    cfg.gpio_cfg.ws = gpio_num_t(AUDIO_WS);
    cfg.gpio_cfg.dout = gpio_num_t(AUDIO_DOUT);
    cfg.gpio_cfg.din = I2S_GPIO_UNUSED;
    if (i2s_channel_init_std_mode(s_tx, &cfg) != ESP_OK || i2s_channel_enable(s_tx) != ESP_OK) {
        i2s_del_channel(s_tx);
        s_tx = nullptr;
        return false;
    }
    return true;
}

void buildClick() {
    s_click = static_cast<int32_t*>(heap_caps_malloc(CLICK_SAMPLES * 2 * sizeof(int32_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    s_scaled = static_cast<int32_t*>(heap_caps_malloc(CLICK_SAMPLES * 2 * sizeof(int32_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!s_click || !s_scaled) return;
    const int lead = SAMPLE_RATE * CLICK_LEAD_MS / 1000;
    for (int i = 0; i < CLICK_SAMPLES; ++i) {
        float v = 0;
        if (i >= lead) {
            // A soft "tick": 1.6 kHz with a little 3.2 kHz, quick attack,
            // exponential decay.
            const float t = float(i - lead) / SAMPLE_RATE;
            const float envelope = min(1.0f, t / 0.002f) * expf(-t / 0.007f);
            v = envelope * (0.8f * sinf(2 * PI * 1600 * t) + 0.2f * sinf(2 * PI * 3200 * t));
        }
        const int32_t sample = int32_t(v * 0x7FFFFFFF * 0.6f);
        s_click[2 * i] = s_click[2 * i + 1] = sample;
    }
}

}  // namespace

namespace {
// Remembered earbuds that were in use when the device slept. Until start-up
// reconnects them (reconnectAtStart(), after start-up Wi-Fi), a player waits
// (settling()) rather than start on the speaker: at most 30 s from boot.
bool earbudsInUse() {
    if (!S31Bluetooth::hasEarbuds()) return false;
    bool used = true;
    Preferences prefs;
    if (prefs.begin("metalio-bt", true)) { used = prefs.getBool("used", true); prefs.end(); }
    return used;
}
std::atomic<bool> s_earbudsExpected{false};
}  // namespace

namespace MetalioAudio {
void begin() {
    if (s_started.exchange(true)) return;
    s_earbudsExpected = earbudsInUse();
    Serial1.begin(115200, SERIAL_8N1, UART_RX, UART_TX);
    s_lock = xSemaphoreCreateMutex();
    s_i2sMutex = xSemaphoreCreateMutex();
    s_requests = xQueueCreate(4, sizeof(Message));
    if (!s_requests || xTaskCreate(chipTask, "MetalioAudio", 6144, nullptr, 1, nullptr) != pdPASS) {
        Serial.println("Metalio speaker: no memory for the setup task");
    }
}

bool ready() { return s_ready; }


void reconnectAtStart() {
    const bool expected = s_earbudsExpected.load() || earbudsInUse();
    if (!expected) {
        if (S31Bluetooth::hasEarbuds()) Serial.println("Metalio audio: the speaker was in use; not reconnecting the earbuds");
        return;
    }
    S31Bluetooth::reconnect();  // CONNECTING from here: settling() covers it
    s_earbudsExpected = false;
}

void tone(unsigned hz, uint8_t volume) {
    if (!s_ready || !s_tx) return;
    if (hz && (volume == 0 || hz < 40 || hz > SAMPLE_RATE / 2)) hz = 0;
    if (hz && !soundTaskReady()) return;
    s_toneVolume = min<uint8_t>(volume, 100);
    const bool starting = hz && !s_toneHz.load();
    s_toneHz = hz;
    if (starting) xTaskNotifyGive(s_toneTask);
}

namespace {
// Resamples frames of `channels` samples from `rate` to `out` Hz into the
// chip's ring or the earbuds' batch (pushSample).
void resampleInto(const int16_t* data, int channels, size_t frames, unsigned rate, uint32_t out, uint32_t& head,
                  uint32_t& fill) {
    if (rate >= out * 3 / 2) {
        // Down (Game Boy 44.1 kHz): the average of the inputs in each output.
        for (size_t i = 0; i < frames; ++i) {
            const int16_t* f = data + i * channels;
            s_rs.sum[0] += f[0];
            s_rs.sum[1] += f[channels - 1];
            ++s_rs.count;
            s_rs.pos += out;
            if (s_rs.pos >= rate) {
                s_rs.pos -= rate;
                pushSample(s_rs.sum[0] / s_rs.count, s_rs.sum[1] / s_rs.count, head, fill);
                s_rs.sum[0] = s_rs.sum[1] = 0;
                s_rs.count = 0;
            }
        }
    } else {
        // Near or up (NES 16 kHz): linear interpolation.
        const uint32_t step = uint32_t((uint64_t(rate) << 16) / out);
        for (size_t i = 0; i < frames; ++i) {
            const int32_t xl = data[i * channels], xr = data[i * channels + channels - 1];
            while (s_rs.frac < 65536) {
                pushSample(s_rs.prev[0] + int32_t((int64_t(xl - s_rs.prev[0]) * s_rs.frac) >> 16),
                           s_rs.prev[1] + int32_t((int64_t(xr - s_rs.prev[1]) * s_rs.frac) >> 16), head, fill);
                s_rs.frac += step;
            }
            s_rs.frac -= 65536;
            s_rs.prev[0] = xl;
            s_rs.prev[1] = xr;
        }
    }
}

// data: frames of `channels` (1 or 2) samples.
void streamFrames(const int16_t* data, int channels, size_t frames, unsigned rate, uint8_t volume, bool exactRate) {
    static uint8_t reported = 0;  // each reason once
    auto refuse = [](uint8_t bit, const char* why) {
        if (!(reported & bit)) { reported |= bit; Serial.printf("Metalio audio: no game sound: %s\n", why); }
    };
    if (!data || !frames || rate < 1000) { refuse(2, "no samples from the emulator"); return; }
    if (!volume) { if (streaming()) streamStop(); return; }
    const bool earbuds = S31Bluetooth::streaming();
    if (earbuds != s_toEarbuds) {
        // The route changed (earbuds came or went): start afresh there.
        if (earbuds) { s_streaming = false; s_flush = true; }
        else { S31Bluetooth::flush(); s_btStreamAt = 0; }
        s_toEarbuds = earbuds;
        s_rs = Resampler();
    }
    if (earbuds) {
        if (!s_btBatch) {
            s_btBatch = static_cast<int16_t*>(heap_caps_malloc(BT_BATCH * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!s_btBatch) { refuse(16, "no memory for the earbuds' batch"); return; }
        }
        const uint8_t v = min<uint8_t>(volume, 100);
        // Earbuds with absolute volume set their own level (S31Bluetooth
        // scales the samples); the reader's volume is for the speaker then.
        s_btGain = S31Bluetooth::absoluteVolume() ? 65536 : int32_t(65536.0f * (float(v) * v / 10000.0f));
        s_btBatchFrames = 0;
        const bool starting = !s_btStreamAt.load();
        s_btStreamAt = millis() | 1;
        if (starting || rate != s_rs.rate) { s_rs = Resampler(); s_rs.rate = rate; }
        const uint32_t outRate = S31Bluetooth::SAMPLE_RATE;
        s_streamCap = S31Bluetooth::capacity() - BT_BATCH;  // the players queue up to 200 ms
        uint32_t fill = S31Bluetooth::buffered(), unused = 0;
        static float btAverage = 0;
        const float middle = float(STREAM_LOW + STREAM_HIGH) / 2 * outRate / SAMPLE_RATE;
        if (starting) btAverage = fill;
        btAverage += (float(fill) - btAverage) * 0.04f;
        // As below: the rate follows the fill unless the producer paces itself.
        const uint32_t out = exactRate ? outRate
                                       : uint32_t(constrain(int32_t(outRate) - int32_t(8 * (btAverage - middle) * SAMPLE_RATE / outRate),
                                                            int32_t(outRate * 80 / 100), int32_t(outRate * 120 / 100)));
        resampleInto(data, channels, frames, rate, out, unused, fill);
        if (s_btBatchFrames) {
            const size_t taken = S31Bluetooth::write(s_btBatch, s_btBatchFrames);
            s_droppedSamples += s_btBatchFrames - uint32_t(taken);
        }
        return;
    }
    s_streamCap = STREAM_CAP;
    if (!s_ready || !s_tx) { refuse(1, s_ready ? "I2S not running" : "speaker not ready"); return; }
    if (!s_ring) {
        s_ring = static_cast<int16_t*>(heap_caps_calloc(RING_SIZE * 2, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!s_ring) s_ring = static_cast<int16_t*>(heap_caps_calloc(RING_SIZE * 2, sizeof(int16_t), MALLOC_CAP_8BIT));
        if (!s_ring) { refuse(4, "no memory for the ring"); return; }
    }
    if (!soundTaskReady()) { refuse(8, "sound task or its DMA buffer could not be made (internal RAM)"); return; }
    s_streamVolume = min<uint8_t>(volume, 100);
    s_streamAt = millis();
    const bool starting = !s_streaming.load();
    if (starting || rate != s_rs.rate) {
        s_rs = Resampler();
        s_rs.rate = rate;
    }
    uint32_t head = s_head.load();
    uint32_t fill = head - s_tail.load();
    // Keep the fill in its band: a little more or less output per input.
    // The emulator runs at the panel's pace (about 53.5 of 59.7 fps), so the
    // rate follows the fill: 8 Hz per sample off the middle, within +-20%
    // (it only absorbs clock drift now that the emulator keeps full speed).
    // The fill swings within each scan (frames come in pairs), so the rate
    // follows its average over about half a second: no audible warble.
    static float averageFill = (STREAM_LOW + STREAM_HIGH) / 2;
    if (starting) averageFill = fill;
    averageFill += (float(fill) - averageFill) * 0.04f;
    const int32_t err = int32_t(averageFill) - int32_t((STREAM_LOW + STREAM_HIGH) / 2);
    // exactRate: the producer paces itself by streamStats(); no nudging.
    const uint32_t out = exactRate ? SAMPLE_RATE
                                   : uint32_t(constrain(int32_t(SAMPLE_RATE) - 8 * err, int32_t(SAMPLE_RATE * 80 / 100),
                                                        int32_t(SAMPLE_RATE * 120 / 100)));
    resampleInto(data, channels, frames, rate, out, head, fill);
    s_head.store(head);
    if (starting) {
        s_streaming = true;
        xTaskNotifyGive(s_toneTask);
    }
}
}  // namespace

void stream(const int16_t* mono, size_t frames, unsigned rate, uint8_t volume, bool exactRate) {
    streamFrames(mono, 1, frames, rate, volume, exactRate);
}

void streamStereo(const int16_t* leftRight, size_t frames, unsigned rate, uint8_t volume, bool exactRate) {
    streamFrames(leftRight, 2, frames, rate, volume, exactRate);
}

void streamStop() {
    s_streaming = false;
    s_flush = true;
    if (s_btStreamAt.exchange(0)) S31Bluetooth::flush();
}

bool streaming() {
    const uint32_t at = s_btStreamAt.load();
    if (at && millis() - at <= STREAM_TIMEOUT_MS && S31Bluetooth::streaming()) return true;
    return s_streaming.load();
}

void streamStats(uint32_t& underruns, uint32_t& dropped, uint32_t& buffered) {
    underruns = s_underruns.exchange(0);
    dropped = s_droppedSamples.exchange(0);
    if (S31Bluetooth::streaming()) buffered = s_btStreamAt.load() ? S31Bluetooth::buffered() : 0;
    else buffered = s_streaming.load() ? s_head.load() - s_tail.load() : 0;
}

void click(uint8_t volume, uint16_t delayMs) {
    if (!s_ready || !s_tx || volume == 0 || s_toneHz.load() || s_streaming.load()) return;
    if (!soundTaskReady()) return;
    // The sound task plays it: never a wait here, whatever the chip's clock does.
    s_clickDelay = delayMs;
    s_clickRequest = min<uint8_t>(volume, 100);
    xTaskNotifyGive(s_toneTask);
}
bool earbudsConnected() { return S31Bluetooth::connected(); }
// The chip is starting, or earbuds are being connected.
bool settling() {
    if (s_earbudsExpected.load() && millis() > 30000) s_earbudsExpected = false;
    return !s_chipSettled || s_earbudsExpected.load() || S31Bluetooth::state() == S31Bluetooth::CONNECTING;
}

void rememberOutputForSleep() {
    // Mid-connect counts as earbuds: they were being asked for.
    const S31Bluetooth::State state = S31Bluetooth::state();
    const bool earbuds = S31Bluetooth::connected() || state == S31Bluetooth::CONNECTING;
    saveEarbudsInUse(earbuds);
    Serial.printf("Metalio audio: sleeping with sound on the %s\n", earbuds ? "earbuds" : "speaker");
    S31Bluetooth::disconnectForSleep();
}
// Earbuds: the S31's own Bluetooth (S31Bluetooth). The chip only drives the speaker.
bool scanning() { return S31Bluetooth::scanning(); }
uint32_t devicesRevision() { return S31Bluetooth::devicesRevision(); }
bool hasEarbuds() { return S31Bluetooth::hasEarbuds(); }
String earbudsName() { return S31Bluetooth::earbudsName(); }
// Only audio devices (headphones, speakers) are listed.
size_t deviceCount() {
    String a, n;
    bool audio;
    size_t count = 0;
    for (size_t i = 0; S31Bluetooth::device(i, a, n, audio); ++i) count += audio;
    return count;
}
bool device(size_t index, String& address, String& name) {
    bool audio;
    for (size_t i = 0; S31Bluetooth::device(i, address, name, audio); ++i)
        if (audio && index-- == 0) return true;
    return false;
}
void rawCommand(const String& text) { request(REQ_RAW, "", text); }
void testSpeaker() {  // serial "earbuds off": the speaker, earbuds still remembered
    saveEarbudsInUse(false);
    S31Bluetooth::disconnect();
}
// Before the chip's rail is cut: stop the UART and I2S and float their pins.
void releasePins() {
    if (s_i2sMutex && xSemaphoreTake(s_i2sMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        s_i2sReleased = true;  // the sound task stays off the link
        if (s_tx) { i2s_channel_disable(s_tx); i2s_del_channel(s_tx); s_tx = nullptr; }
        xSemaphoreGive(s_i2sMutex);
    }
    Serial1.end();
    for (int pin : {UART_TX, UART_RX, AUDIO_BCLK, AUDIO_WS, AUDIO_DOUT}) pinMode(pin, INPUT);
}
bool powerCycleWanted() { return s_powerCycleWanted.load(); }
// Call from the main loop only (between screen updates: the rail also feeds
// the panel's power chip). As the vendor's Bluetooth reset: the rail off for
// 3 s, the motor (fed by it) draining it; a shorter cut without the motor
// left the chip as it was. Then a restart sets every rail up again.
void powerCycleChip() {
    Serial.println("Metalio audio chip: cutting its power, then restarting");
    Serial.flush();
    DisplayMgr::getInstance().getDisplay().hibernate();  // the panel's supplies off first
    releasePins();  // nothing may feed the chip through its pins
    MetalioBoard::setOutput(MetalioBoard::PIN_AMP, false);
    MetalioBoard::setOutput(MetalioBoard::PIN_RADIO_POWER, false);
    MetalioBoard::setOutput(MetalioBoard::PIN_MOTOR, true);
    delay(3000);
    MetalioBoard::setOutput(MetalioBoard::PIN_MOTOR, false);
    ESP.restart();
}
uint32_t outputRate() { return S31Bluetooth::streaming() ? S31Bluetooth::SAMPLE_RATE : SAMPLE_RATE; }
void printDiagnostics() {
    static uint32_t lastMs = 0, lastFrames = 0;
    const uint32_t now = millis(), frames = s_i2sFrames.load();
    const float secs = lastMs ? (now - lastMs) / 1000.0f : 0;
    // Frames per second written since the last call: the chip's clock (16000
    // while sound plays; 0 with timeouts counting up means it sends none).
    Serial.printf("Audio: mode %u, earbuds %d, streaming %d, buffered %u, I2S %.0f frames/s, timeouts %u, "
                  "clicks %u (%u cut short)\n",
                  unsigned(s_mode), int(s_earbuds.load()), int(s_streaming.load()),
                  unsigned(s_head.load() - s_tail.load()), secs > 0 ? (frames - lastFrames) / secs : 0.0f,
                  unsigned(s_i2sTimeouts.load()), unsigned(s_clicks.load()), unsigned(s_clicksCut.load()));
    lastMs = now; lastFrames = frames;
}
String bluetoothStatus() {
    if (S31Bluetooth::state() == S31Bluetooth::READY && deviceCount()) return "Tap your earbuds below to connect";
    if (S31Bluetooth::started()) return S31Bluetooth::status();
    if (S31Bluetooth::hasEarbuds()) return S31Bluetooth::earbudsName() + " not connected";
    lockStrings();
    String s = s_status;  // the chip's: "Speaker" or "Audio chip not answering"
    unlockStrings();
    return s;
}
void scanEarbuds() { S31Bluetooth::scan(); }
void connectEarbuds(const String& address, const String& name) {
    saveEarbudsInUse(true);
    S31Bluetooth::connect(address, name);
}
void reconnectEarbuds() {
    saveEarbudsInUse(true);
    S31Bluetooth::reconnect();
}
void forgetEarbuds() { S31Bluetooth::forget(); }
}  // namespace MetalioAudio
#endif
