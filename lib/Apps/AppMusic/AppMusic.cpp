#include "AudioResampler.h"
#include "TouchFeedback.h"
#include "AppMusic.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include "AppHeader.h"
#include "AppMgr.h"
#include "BatteryMgr.h"
#include "FastRam.h"
#include "DisplayMgr.h"
#include "FontMgr.h"
#include "MetalioAudio.h"
#include "MetalioControls.h"
#include "SoundMgr.h"
#include "UiScale.h"
#include "icon_music.h"
#include "../Book32_Core/Book32FS.h"
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <algorithm>
#include <math.h>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "minimp3.h"

const uint8_t* AppMusic::getIconImage() { return icon_music_160x160; }


namespace {
// Samples queued before we wait: ~70 ms at the output rate (16 kHz, on the
// speaker and to earbuds; MetalioAudio::outputRate()).
constexpr uint32_t BUFFER_MS = 70;
constexpr uint32_t EARBUDS_BUFFER_MS = 200;  // of the S31Bluetooth ring's 370 ms
// The Metalio draws its panel from the main loop, row by row, on core 1: a
// decoder there (above the loop's priority) slowed full redraws by 70% while
// a book played. Core 0 has Bluetooth and Wi-Fi above it, which the 200 ms
// earbuds buffer rides out.
#if defined(BOARD_METALIO_EINK4_PLUS)
constexpr BaseType_t DECODE_CORE = 0;
#else
constexpr BaseType_t DECODE_CORE = 1;
#endif
constexpr size_t IN_SIZE = 16384;      // MP3 read buffer
std::atomic<uint8_t> s_volume{60};
std::atomic<const char*> s_stage{"not running"};

void* psramAlloc(size_t bytes) {
    void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(bytes);
}

// Any rate to the output rate with a windowed-sinc low-pass (32 taps, 128 phases), so
// 44.1/48 kHz music does not alias the way a plain average would.
// The fixed-point resampler (AudioResampler.h); left and right fed alike.
using Resampler = AudioResampler;

// Skips an ID3v2 tag (album art can be large) so decoding starts on audio.
void skipId3(File& f) {
    uint8_t h[10];
    if (f.read(h, 10) == 10 && h[0] == 'I' && h[1] == 'D' && h[2] == '3') {
        const uint32_t size = (uint32_t(h[6] & 0x7F) << 21) | (uint32_t(h[7] & 0x7F) << 14) |
                              (uint32_t(h[8] & 0x7F) << 7) | (h[9] & 0x7F);
        f.seek(10 + size + ((h[5] & 0x10) ? 10 : 0));
    } else {
        f.seek(0);
    }
}

String baseName(const String& path) {
    String name = path.substring(path.lastIndexOf('/') + 1);
    if (name.length() > 4 && name.substring(name.length() - 4).equalsIgnoreCase(".mp3"))
        name.remove(name.length() - 4);
    return name;
}

String fitText(const String& text, int width, int size) {
    FontMgr& fonts = FontMgr::getInstance();
    if (fonts.getTextWidth(text.c_str(), size) <= width) return text;
    String t = text;
    while (t.length() > 1 && fonts.getTextWidth((t + "...").c_str(), size) > width) t.remove(t.length() - 1);
    return t + "...";
}

String clock(uint32_t ms) {
    const uint32_t s = ms / 1000;
    char buf[16];
    snprintf(buf, sizeof buf, "%u:%02u", unsigned(s / 60), unsigned(s % 60));
    return buf;
}

String outputLabel() {
    if (MetalioAudio::earbudsConnected()) return "Earbuds: " + MetalioAudio::earbudsName();
    return "Speaker (pair earbuds in Settings)";
}

// Layout (portrait, scaled like the other Metalio screens).
int listTop() { return AppHeader::height() + Ui::s(52); }
int rowHeight() { return Ui::s(52); }
int panelHeight() { return Ui::s(252); }
// In the panel: the title and time, the Shuffle and Repeat choices, then the
// five buttons.
int optionsTop() { return Ui::s(96); }
int optionsHeight() { return Ui::s(52); }
int buttonsTop() { return Ui::s(160); }
enum Button { BTN_UP, BTN_PREV, BTN_PLAY, BTN_NEXT, BTN_DOWN, BTN_COUNT };
const char* const PREFS = "music";
}  // namespace

// --- App lifecycle ------------------------------------------------------------

void AppMusic::start() {
    scanFiles();
    _selected = 0;
    _top = 0;
    _firstDraw = true;
    _needsRedraw = true;
    _panelOnly = false;
    _lastOutput = outputLabel();
    {
        Preferences prefs;
        if (prefs.begin(PREFS, true)) {
            _shuffle = prefs.getBool("shuffle", false);
            _repeat = Repeat(std::min<uint8_t>(prefs.getUChar("repeat", REPEAT_OFF), REPEAT_ONE));
            prefs.end();
        }
    }
    _order.clear();
    _orderPos = -1;
    _current = -1;
    _playing = false;
    _paused = false;
    _finished = false;
    _failed = false;
    _message = "";
    _playingIndex = -1;
    _quit = false;
    s_volume = MetalioControls::instance().settings().volume;
    _taskDone = false;
    // minimp3 keeps ~16 KB of scratch on the stack. The stack is in PSRAM:
    // the main heap rarely has 24 KB in one piece, and what is left over is
    // the slow RTC region (FastRam.h), where decoding cannot keep up.
    if (xTaskCreatePinnedToCoreWithCaps(decodeTask, "MusicDecode", 24576, this, 3, &_task, DECODE_CORE,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        _task = nullptr;
        _taskDone = true;
        Serial.println("Music: decode task could not start (internal RAM)");
    }
    InputMgr::getInstance().setCallback(std::bind(&AppMusic::handleInput, this, std::placeholders::_1));
    InputMgr::getInstance().setTouchCallback(
        std::bind(&AppMusic::handleTouch, this, std::placeholders::_1, std::placeholders::_2));
}

void AppMusic::stop() {
    _quit = true;
    for (int i = 0; i < 500 && !_taskDone.load(); ++i) delay(10);
    // The task waits, suspended, to be deleted from here (its stack was
    // allocated for it). One still busy after 5 s (a card that does not
    // answer) is left alone rather than killed while it holds the card.
    if (_task && _taskDone.load()) vTaskDeleteWithCaps(_task);
    else if (_task) Serial.println("Music: the decoder did not stop; left running");
    _task = nullptr;
    MetalioAudio::streamStop();
    _playing = false;
    InputMgr::getInstance().clearCallback();
    InputMgr::getInstance().clearTouchCallback();
}

void AppMusic::scanFiles() {
    _files.clear();
    auto scan = [this](const char* dir) {
        File root = EbookFS.open(dir);
        if (!root || !root.isDirectory()) return;
        for (File f = root.openNextFile(); f && _files.size() < 500; f = root.openNextFile()) {
            if (f.isDirectory()) continue;
            String name = f.name();
            if (name.startsWith(".")) continue;  // macOS "._" files
            if (name.length() > 4 && name.substring(name.length() - 4).equalsIgnoreCase(".mp3")) {
                String path = String(dir);
                if (!path.endsWith("/")) path += "/";
                _files.push_back(path + name.substring(name.lastIndexOf('/') + 1));
            }
        }
    };
    scan("/music");
    scan("/");
    std::sort(_files.begin(), _files.end(), [](const String& a, const String& b) {
        return baseName(a).compareTo(baseName(b)) < 0;  // case-sensitive is fine for a test app
    });
    Serial.printf("Music: %u MP3 files\n", unsigned(_files.size()));
}

void AppMusic::play(int index) {
    if (index < 0 || index >= int(_files.size())) return;
    _finished = false;
    _failed = false;
    _message = "";
    BatteryMgr::getInstance().resetIdleTimer();  // full CPU speed before the decoder starts
    _current = index;
    _requestIndex = index;
    _requestSeq.fetch_add(1);
    _selected = index;
    const int rows = std::max(1, (DisplayMgr::getInstance().getDisplay().height() - panelHeight() - listTop()) / rowHeight());
    if (_selected < _top || _selected >= _top + rows) _top = std::max(0, _selected - rows / 2);
    _panelOnly = false;
    _needsRedraw = true;
}

// A song the user chose: with shuffle on, the others follow it in a new order.
void AppMusic::pick(int index) {
    if (_shuffle) shuffleFrom(index);
    play(index);
}

// A new order for every song, with `first` (if any) at its start.
void AppMusic::shuffleFrom(int first) {
    const int count = int(_files.size());
    _order.resize(count);
    for (int i = 0; i < count; ++i) _order[i] = uint16_t(i);
    for (int i = count - 1; i > 0; --i) std::swap(_order[i], _order[esp_random() % uint32_t(i + 1)]);
    if (first >= 0 && first < count) {
        std::swap(*std::find(_order.begin(), _order.end(), uint16_t(first)), _order[0]);
        _orderPos = 0;
    } else {
        _orderPos = -1;
    }
}

// The song after the one that plays, or -1 at the end (wrap: start again).
// With shuffle on this also moves along the order, so play what it returns.
int AppMusic::nextIndex(bool wrap) {
    const int count = int(_files.size());
    if (!count) return -1;
    const int cur = _current;
    if (!_shuffle) {
        if (cur + 1 < count) return cur + 1;
        return wrap ? 0 : -1;
    }
    if (int(_order.size()) != count) shuffleFrom(cur);
    if (_orderPos + 1 < count) return _order[++_orderPos];
    if (!wrap) return -1;
    // Round again in a new order, which does not open with the song just heard.
    shuffleFrom(-1);
    if (count > 1 && _order[0] == cur) std::swap(_order[0], _order[1 + esp_random() % uint32_t(count - 1)]);
    _orderPos = 0;
    return _order[0];
}

int AppMusic::prevIndex(bool wrap) {
    const int count = int(_files.size());
    if (!count) return -1;
    const int cur = _current;
    if (!_shuffle) {
        if (cur > 0) return cur - 1;
        return wrap ? count - 1 : (cur == 0 ? 0 : -1);
    }
    if (int(_order.size()) != count) shuffleFrom(cur);
    if (_orderPos > 0) return _order[--_orderPos];
    return cur;  // the first of the order: nothing before it
}

void AppMusic::saveOptions() {
    Preferences prefs;
    if (!prefs.begin(PREFS, false)) return;
    prefs.putBool("shuffle", _shuffle);
    prefs.putUChar("repeat", _repeat);
    prefs.end();
}

void AppMusic::togglePause() {
    if (_playingIndex.load() < 0) { pick(_selected); return; }
    const bool pause = !_paused.load();
    _paused = pause;
    if (pause) MetalioAudio::streamStop();
    _panelOnly = false;  // the song's row shows the state too
    _needsRedraw = true;
}

void AppMusic::update() {
    const uint32_t now = millis();
    auto& controls = MetalioControls::instance();
    s_volume = controls.settings().volume;
    if (int(s_volume.load()) != _lastVolume && !_needsRedraw) {
        _needsRedraw = true;
        _panelOnly = true;
    }
    if (MetalioAudio::streaming()) controls.holdAmplifier();
    // Earbuds gone mid-song: pause, rather than carry on through the speaker.
    const bool earbuds = MetalioAudio::earbudsConnected();
    if (_onEarbuds && !earbuds && _playingIndex.load() >= 0 && !_paused.load()) togglePause();
    _onEarbuds = earbuds;
    if (_playing.load() && !_paused.load() && now - _lastIdleReset > 5000) {
        _lastIdleReset = now;
        BatteryMgr::getInstance().resetIdleTimer();  // no idle sleep mid-song
    }
    if (_failed.exchange(false)) {
        _playingIndex = -1; _current = -1; _orderPos = -1;
        _message = "Could not read the song from the card";
        _needsRedraw = true; _panelOnly = false;
    }
    if (_finished.exchange(false)) {
        const int next = _repeat == REPEAT_ONE ? _playingIndex.load() : nextIndex(_repeat == REPEAT_ALL);
        if (next >= 0) play(next);
        else { _playingIndex = -1; _current = -1; _orderPos = -1; _needsRedraw = true; _panelOnly = false; }
    }
    if (now - _lastPanelDraw > 1000) {
        const String out = outputLabel();
        if (out != _lastOutput) { _lastOutput = out; _needsRedraw = true; _panelOnly = false; }
        else if (_playing.load() && !_paused.load() && !_needsRedraw) { _needsRedraw = true; _panelOnly = true; }
        _lastPanelDraw = now;
        uint32_t u = _underruns.exchange(0);
        if (u && _playing.load()) Serial.printf("Music: %u underruns\n", unsigned(u));
    }
}

void AppMusic::forceRedraw() {
    _firstDraw = true;
    _panelOnly = false;
    _needsRedraw = true;
}

void AppMusic::draw() {
    if (!_needsRedraw) return;
    _needsRedraw = false;
    drawScreen(_panelOnly);
    _panelOnly = false;
}

// --- Input ----------------------------------------------------------------------

void AppMusic::handleInput(InputAction action) {
    if (action == INPUT_NONE) return;
    if (action == INPUT_BACK || action == INPUT_HOME) { AppMgr::getInstance().switchTo(0); return; }
    if (_files.empty()) return;
    const int rows = std::max(1, (DisplayMgr::getInstance().getDisplay().height() - panelHeight() - listTop()) / rowHeight());
    if (action == INPUT_NEXT) _selected = (_selected + 1) % int(_files.size());
    else if (action == INPUT_PREV) _selected = (_selected + int(_files.size()) - 1) % int(_files.size());
    else if (action == INPUT_SELECT) {
        if (_selected == _playingIndex.load()) togglePause();
        else pick(_selected);
        return;
    } else return;
    if (_selected < _top) _top = _selected;
    if (_selected >= _top + rows) _top = _selected - rows + 1;
    _needsRedraw = true;
}

void AppMusic::handleTouch(uint16_t x, uint16_t y) {
    Book32Display& display = DisplayMgr::getInstance().getDisplay();
    const int w = display.width(), h = display.height();
    if (AppHeader::hit(x, y)) {
        SoundMgr::getInstance().beep();
        AppMgr::getInstance().switchTo(0);
        return;
    }
    const int panelTop = h - panelHeight();
    const int rows = std::max(1, (panelTop - listTop()) / rowHeight());
    if (y >= panelTop + optionsTop() - Ui::s(4) && y < panelTop + optionsTop() + optionsHeight() + Ui::s(4)) {
        SoundMgr::getInstance().beep();
        if (x < w / 2) {
            _shuffle = !_shuffle;
            // From the song that plays, the rest follow in a new order.
            if (_shuffle) shuffleFrom(_current);
        } else {
            _repeat = Repeat((_repeat + 1) % 3);
        }
        saveOptions();
        Serial.printf("Music: shuffle %s, repeat %s\n", _shuffle ? "on" : "off",
                      _repeat == REPEAT_ONE ? "one" : _repeat == REPEAT_ALL ? "all" : "off");
        if (!_needsRedraw) _panelOnly = true;
        _needsRedraw = true;
        return;
    }
    if (y >= panelTop + buttonsTop()) {
        SoundMgr::getInstance().beep();
        const int b = std::min(int(BTN_COUNT) - 1, int(x) * BTN_COUNT / w);
        const int count = int(_files.size());
        // Next and Prev go round the list when either repeat is on.
        const bool wrap = _repeat != REPEAT_OFF;
        switch (b) {
            case BTN_UP: _top = std::max(0, _top - rows); _needsRedraw = true; break;
            case BTN_DOWN: if (_top + rows < count) _top += rows; _needsRedraw = true; break;
            case BTN_PLAY: togglePause(); break;
            case BTN_PREV: {
                const int cur = _playingIndex.load();
                // Restart the song unless it has only just begun.
                if (cur >= 0 && _elapsedMs.load() > 3000) play(cur);
                else if (cur >= 0) play(prevIndex(wrap));
                break;
            }
            case BTN_NEXT: {
                play(nextIndex(wrap));
                break;
            }
        }
        return;
    }
    if (y >= listTop() && y < panelTop) {
        const int index = _top + (int(y) - listTop()) / rowHeight();
        if (index < int(_files.size()) && (int(y) - listTop()) / rowHeight() < rows) {
            SoundMgr::getInstance().beep();
            if (index == _playingIndex.load()) togglePause();
            else pick(index);
        }
    }
}

// --- Drawing --------------------------------------------------------------------

void AppMusic::drawScreen(bool panelOnly) {
    Book32Display& display = DisplayMgr::getInstance().getDisplay();
    FontMgr& fonts = FontMgr::getInstance();
    const int w = display.width(), h = display.height();
    const int panelTop = h - panelHeight();
    const int pad = Ui::s(16);
    const int body = Ui::s(FONT_SIZE_BODY), small = Ui::s(FONT_SIZE_SMALL), menu = Ui::s(FONT_SIZE_MENU);

    const int playing = _playingIndex.load();
    // The list marks the song that plays: another song (or none) is a whole redraw.
    if (playing != _drawnPlaying) panelOnly = false;
    if (!panelOnly) _drawnPlaying = playing;

    if (_firstDraw) { display.setFullWindow(); _firstDraw = false; }
    else if (panelOnly) display.setPartialWindow(0, panelTop, w, panelHeight());
    else display.setPartialWindow(0, 0, w, h);

    display.firstPage();
    do {
        // The drawing is one whole frame: a panel-only update keeps the list
        // and header already in it, and clears just the panel.
        if (panelOnly) display.fillRect(0, panelTop, w, panelHeight(), GxEPD_WHITE);
        else display.fillScreen(GxEPD_WHITE);
        if (!panelOnly) {
            AppHeader::draw(display, "Music", AppHeader::HOME);
            fonts.drawText(display, fitText(_lastOutput, w - 2 * pad, small).c_str(), pad,
                           AppHeader::height() + Ui::s(32), small, GxEPD_BLACK);
            const int rows = std::max(1, (panelTop - listTop()) / rowHeight());
            if (_files.empty()) {
                fonts.drawText(display, "No MP3 files found.", pad, listTop() + Ui::s(36), body, GxEPD_BLACK);
                fonts.drawText(display, "Copy .mp3 files to a /music folder", pad, listTop() + Ui::s(72), small, GxEPD_BLACK);
                fonts.drawText(display, "on the SD card, then reopen Music.", pad, listTop() + Ui::s(100), small, GxEPD_BLACK);
            }
            for (int r = 0; r < rows && _top + r < int(_files.size()); ++r) {
                const int i = _top + r;
                const int y = listTop() + r * rowHeight();
                const bool isPlaying = i == playing;
                TouchFeedback::add(0, y, w, rowHeight() - Ui::s(4));
                if (isPlaying) display.fillRect(0, y, w, rowHeight() - Ui::s(4), GxEPD_BLACK);
                else if (i == _selected) display.drawRect(Ui::s(4), y, w - Ui::s(8), rowHeight() - Ui::s(4), GxEPD_BLACK);
                String label = (isPlaying ? (_paused.load() ? "|| " : "> ") : "") + baseName(_files[i]);
                fonts.drawText(display, fitText(label, w - 2 * pad, menu).c_str(), pad, y + Ui::s(34), menu,
                               isPlaying ? GxEPD_WHITE : GxEPD_BLACK);
            }
            if (!_files.empty()) {
                char pos[32];
                snprintf(pos, sizeof pos, "%d-%d of %d", _top + 1, std::min(_top + rows, int(_files.size())), int(_files.size()));
                fonts.drawTextRight(display, pos, w - pad, AppHeader::height() + Ui::s(32), small, GxEPD_BLACK);
            }
        }

        // Now-playing panel and buttons.
        display.fillRect(0, panelTop, w, Ui::s(3), GxEPD_BLACK);
        String title = playing >= 0 ? baseName(_files[playing]) : String("Nothing playing");
        fonts.drawText(display, fitText(title, w - 2 * pad, body).c_str(), pad, panelTop + Ui::s(38), body, GxEPD_BLACK);
        String info;
        if (playing >= 0) {
            info = clock(_elapsedMs.load());
            if (_paused.load()) info += "  paused";
            if (_bitrate.load()) info += "   " + String(_bitrate.load()) + " kbps, " + String(_sampleRate.load() / 1000.0f, 1) + " kHz";
        } else {
            info = _message.length() ? _message : String("Tap a song to play it");
        }
        fonts.drawText(display, info.c_str(), pad, panelTop + Ui::s(74), small, GxEPD_BLACK);
        // Volume, on the right of the title line; it follows the volume keys.
        _lastVolume = s_volume.load();
        const String volume = _lastVolume ? "Volume " + String(_lastVolume) + "%" : String("Volume off");
        fonts.drawTextRight(display, volume.c_str(), w - pad, panelTop + Ui::s(74), body, GxEPD_BLACK);
        // Shuffle and Repeat: black while on.
        const char* options[2] = {
            _shuffle ? "Shuffle: On" : "Shuffle: Off",
            _repeat == REPEAT_ONE ? "Repeat: One" : _repeat == REPEAT_ALL ? "Repeat: All" : "Repeat: Off"};
        const bool optionOn[2] = {_shuffle, _repeat != REPEAT_OFF};
        for (int o = 0; o < 2; ++o) {
            const int x0 = o * w / 2 + Ui::s(6), ow = w / 2 - Ui::s(12);
            const int oy = panelTop + optionsTop(), oh = optionsHeight();
            if (optionOn[o]) display.fillRoundRect(x0, oy, ow, oh, Ui::s(10), GxEPD_BLACK);
            else display.drawRoundRect(x0, oy, ow, oh, Ui::s(10), GxEPD_BLACK);
            TouchFeedback::add(x0, oy, ow, oh, Ui::s(10));
            const int tw = fonts.getTextWidth(options[o], body);
            fonts.drawText(display, options[o], x0 + (ow - tw) / 2, oy + oh / 2 + fonts.getTextHeight(body) / 3, body,
                           optionOn[o] ? GxEPD_WHITE : GxEPD_BLACK);
        }
        const char* labels[BTN_COUNT] = {"Up", "Prev", (playing >= 0 && !_paused.load()) ? "Pause" : "Play", "Next", "Down"};
        const int by = panelTop + buttonsTop(), bh = panelHeight() - buttonsTop() - Ui::s(12);
        // One text size for the five buttons: the largest in which every label fits.
        int labelSize = small;
        for (int size : {menu, body}) {
            bool fits = true;
            for (const char* label : labels) fits = fits && fonts.getTextWidth(label, size) <= w / BTN_COUNT - Ui::s(20);
            if (fits) { labelSize = size; break; }
        }
        for (int b = 0; b < BTN_COUNT; ++b) {
            const int x0 = b * w / BTN_COUNT, x1 = (b + 1) * w / BTN_COUNT;
            display.drawRoundRect(x0 + Ui::s(6), by, x1 - x0 - Ui::s(12), bh, Ui::s(10), GxEPD_BLACK);
            TouchFeedback::add(x0 + Ui::s(6), by, x1 - x0 - Ui::s(12), bh, Ui::s(10));
            display.drawRoundRect(x0 + Ui::s(7), by + 1, x1 - x0 - Ui::s(14), bh - 2, Ui::s(9), GxEPD_BLACK);
            const int tw = fonts.getTextWidth(labels[b], labelSize);
            fonts.drawText(display, labels[b], (x0 + x1 - tw) / 2, by + bh / 2 + fonts.getTextHeight(labelSize) / 3,
                           labelSize, GxEPD_BLACK);
        }
    } while (display.nextPage());
    _lastPanelDraw = millis();
}

// --- Decoding -------------------------------------------------------------------

const char* AppMusic::decodeStage() { return s_stage.load(); }

void AppMusic::decodeTask(void* arg) {
    static_cast<AppMusic*>(arg)->decodeLoop();
    s_stage = "not running";
    static_cast<AppMusic*>(arg)->_taskDone = true;
    vTaskSuspend(nullptr);  // stop() deletes it
}

void AppMusic::decodeLoop() {
    auto* dec = static_cast<mp3dec_t*>(psramAlloc(sizeof(mp3dec_t)));
    auto* in = static_cast<uint8_t*>(psramAlloc(IN_SIZE));
    auto* pcm = static_cast<int16_t*>(psramAlloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t)));
    constexpr size_t OUT_MAX = 4096;  // one MP3 frame at the output rate, even from 8 kHz MP3s
    auto* out = static_cast<int16_t*>(psramAlloc(OUT_MAX * sizeof(int16_t)));
    Resampler rs;
    if (!dec || !in || !pcm || !out || !rs.begin()) {
        Serial.println("Music: no memory for the decoder");
        free(dec); free(in); free(pcm); free(out); rs.end();
        return;
    }
    File file;
    size_t inLen = 0;
    bool eof = false;
    uint32_t seq = _requestSeq.load();
    uint64_t decoded = 0;
    uint32_t started = 0, framesTotal = 0;
    int readErrors = 0;

    while (!_quit.load()) {
        const uint32_t want = _requestSeq.load();
        if (want != seq) {
            seq = want;
            s_stage = "opening the song";
            if (file) file.close();
            MetalioAudio::streamStop();
            const int index = _requestIndex.load();
            inLen = 0;
            eof = false;
            decoded = 0;
            framesTotal = 0;
            readErrors = 0;
            _elapsedMs = 0;
            _bitrate = 0;
            if (index >= 0 && index < int(_files.size())) file = EbookFS.open(_files[index], FILE_READ);
            if (file) {
                skipId3(file);
                mp3dec_init(dec);
                rs.reset();
                _playingIndex = index;
                _paused = false;
                _playing = true;
                started = millis();
                Serial.printf("Music: playing %s\n", _files[index].c_str());
            } else {
                Serial.printf("Music: cannot open %s\n", index >= 0 && index < int(_files.size()) ? _files[index].c_str() : "?");
                _playing = false;
            }
            continue;
        }
        if (!file || _paused.load()) { s_stage = "idle"; vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        s_stage = "waiting for room";

        uint32_t underruns, dropped, buffered;
        MetalioAudio::streamStats(underruns, dropped, buffered);
        if (MetalioAudio::streaming()) _underruns += underruns;
        const unsigned outRate = MetalioAudio::outputRate();
        // Earbuds (44.1 kHz) take sound in bursts: keep more queued there.
        const uint32_t bufferMs = outRate > 16000 ? EARBUDS_BUFFER_MS : BUFFER_MS;
        if (buffered > outRate * bufferMs / 1000) { vTaskDelay(pdMS_TO_TICKS(8)); continue; }

        if (!eof && inLen < IN_SIZE / 2) {
            s_stage = "reading the card";
            const size_t n = file.read(in + inLen, IN_SIZE - inLen);
            if (n == 0) {
                // The end, or a read that failed (the card, or no memory for
                // the SD driver): try again a few times, then stop rather
                // than run through the list as if every song had ended.
                if (file.position() >= file.size()) eof = true;
                else if (++readErrors > 20) {
                    Serial.printf("Music: cannot read the song at %u of %u bytes\n", unsigned(file.position()), unsigned(file.size()));
                    file.close();
                    MetalioAudio::streamStop();
                    _playing = false;
                    _failed = true;
                    continue;
                } else { vTaskDelay(pdMS_TO_TICKS(50)); continue; }
            } else readErrors = 0;
            inLen += n;
        }
        mp3dec_frame_info_t info;
        s_stage = "decoding";
        const int samples = mp3dec_decode_frame(dec, in, int(inLen), pcm, &info);
        if (info.frame_bytes > 0) {
            memmove(in, in + info.frame_bytes, inLen - info.frame_bytes);
            inLen -= info.frame_bytes;
        }
        if (samples > 0 && info.hz > 0) {
            if (info.channels == 2)
                for (int i = 0; i < samples; ++i) pcm[i] = int16_t((int32_t(pcm[2 * i]) + pcm[2 * i + 1]) / 2);
            s_stage = "resampling";
            const size_t n = rs.process(pcm, samples, unsigned(info.hz), outRate, out, OUT_MAX);
            s_stage = "sending";
            // Volume 0 still sends (inaudibly) so the song keeps its pace.
            if (n) MetalioAudio::stream(out, n, outRate, std::max<uint8_t>(1, s_volume.load()), true);
            decoded += samples;
            ++framesTotal;
            // This task outranks the main loop on its core: always leave it a
            // turn, even when decoding cannot keep up (the CPU on its idle
            // clock), or the loop that speeds the CPU up again never runs.
            vTaskDelay(1);
            _elapsedMs = uint32_t(decoded * 1000 / info.hz);
            _bitrate = info.bitrate_kbps;
            _sampleRate = info.hz;
        } else if (info.frame_bytes == 0) {
            if (eof) {
                Serial.printf("Music: song done, %u frames in %u ms\n", unsigned(framesTotal), unsigned(millis() - started));
                file.close();
                _playing = false;
                _finished = true;
            } else if (inLen >= IN_SIZE) {
                inLen = 0;  // a full buffer with no frame in it: skip the junk
            }
        }
    }
    if (file) file.close();
    MetalioAudio::streamStop();
    rs.end();
    free(dec); free(in); free(pcm); free(out);
}
#endif
