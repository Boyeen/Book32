#include "AudiobookPlayer.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include "AppMgr.h"
#include "BaseApp.h"
#include "BatteryMgr.h"
#include "MetalioAudio.h"
#include "MetalioControls.h"
#include "../Book32_Core/Book32FS.h"
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <algorithm>
#include <math.h>

// The decoder itself is compiled once, in AppMusic.cpp (MINIMP3_IMPLEMENTATION);
// this file only needs its declarations.
#include "../AppMusic/minimp3.h"

namespace {
constexpr uint32_t BUFFER_MS = 70;     // queued audio before the decoder waits
constexpr size_t IN_SIZE = 16384;      // MP3 read buffer
constexpr uint32_t SAVE_EVERY_MS = 20000;
constexpr uint32_t REWIND_ON_RESUME_MS = 3000;
constexpr uint8_t SLEEP_CHOICES[] = {0, 15, 30, 45, 60, 90};
const char* const PREFS = "abook";
const char* const POSITION_FILE = ".inkdeck-position";

void* psramAlloc(size_t bytes) {
    void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(bytes);
}

// Same windowed-sinc resampler as the Music app (32 taps, 128 phases), so
// 44.1/48 kHz recordings do not alias on the way down to the chip's 16 kHz.
class Resampler {
public:
    static constexpr int TAPS = 32, HALF = TAPS / 2, PHASES = 128;
    bool begin() {
        _table = static_cast<float*>(psramAlloc((PHASES + 1) * TAPS * sizeof(float)));
        _buf = static_cast<float*>(psramAlloc(BUF_SIZE * sizeof(float)));
        return _table && _buf;
    }
    void end() { free(_table); free(_buf); _table = _buf = nullptr; }
    void reset() { _rate = 0; }
    size_t process(const int16_t* in, size_t n, unsigned rate, unsigned outRate, int16_t* out, size_t maxOut) {
        if (rate != _rate || outRate != _outRate) setup(rate, outRate);
        size_t produced = 0, i = 0;
        while (i < n) {
            const size_t take = std::min(n - i, BUF_SIZE - _len);
            for (size_t k = 0; k < take; ++k) _buf[_len++] = in[i + k];
            i += take;
            while (_pos + HALF < double(_len) && produced < maxOut) {
                const int i0 = int(_pos);
                const int phase = int((_pos - i0) * PHASES + 0.5);
                const float* h = _table + phase * TAPS;
                const float* x = _buf + (i0 - HALF + 1);
                float acc = 0;
                for (int k = 0; k < TAPS; ++k) acc += x[k] * h[k];
                if (acc > 32767.f) acc = 32767.f;
                else if (acc < -32768.f) acc = -32768.f;
                out[produced++] = int16_t(lrintf(acc));
                _pos += _step;
            }
            const int drop = int(_pos) - HALF + 1;
            if (drop > 0) {
                memmove(_buf, _buf + drop, (_len - drop) * sizeof(float));
                _len -= drop;
                _pos -= drop;
            }
        }
        return produced;
    }

private:
    static constexpr size_t BUF_SIZE = 4096;
    void setup(unsigned rate, unsigned outRate) {
        _rate = rate;
        _outRate = outRate;
        _step = double(rate) / outRate;
        const double fc = 0.45 * std::min(rate, outRate) / double(rate);
        for (int p = 0; p <= PHASES; ++p) {
            double sum = 0;
            float* row = _table + p * TAPS;
            for (int k = 0; k < TAPS; ++k) {
                const double d = (k - HALF + 1) - double(p) / PHASES;
                const double x = 2 * fc * d;
                const double sinc = fabs(x) < 1e-9 ? 1.0 : sin(M_PI * x) / (M_PI * x);
                const double t = d / HALF;
                const double w = fabs(t) >= 1 ? 0 : 0.42 + 0.5 * cos(M_PI * t) + 0.08 * cos(2 * M_PI * t);
                row[k] = float(2 * fc * sinc * w);
                sum += row[k];
            }
            for (int k = 0; k < TAPS; ++k) row[k] = float(row[k] / sum);
        }
        _len = TAPS;
        for (int k = 0; k < TAPS; ++k) _buf[k] = 0;
        _pos = HALF;
    }
    unsigned _rate = 0, _outRate = 0;
    double _step = 1, _pos = 0;
    float* _table = nullptr;
    float* _buf = nullptr;
    size_t _len = 0;
};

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

bool isMp3(const String& name) {
    return name.length() > 4 && name.substring(name.length() - 4).equalsIgnoreCase(".mp3");
}

String joinPath(const String& folder, const String& name) {
    return folder.endsWith("/") ? folder + name : folder + "/" + name;
}

uint32_t bytesPerSecond(uint32_t kbps) { return (kbps ? kbps : 64) * 125; }

// An app that streams sound itself (Music, Inkade) has the audio to itself.
bool otherAppUsesAudio() {
    App* app = AppMgr::getInstance().getCurrentApp();
    return app && app->usesAudioStream();
}
}  // namespace

AudiobookPlayer& AudiobookPlayer::instance() {
    static AudiobookPlayer player;
    return player;
}

// --- Books on the card --------------------------------------------------------

bool AudiobookPlayer::naturalLess(const String& a, const String& b) {
    size_t i = 0, j = 0;
    while (i < a.length() && j < b.length()) {
        const char ca = a[i], cb = b[j];
        if (isdigit((unsigned char)ca) && isdigit((unsigned char)cb)) {
            size_t ei = i, ej = j;
            while (ei < a.length() && a[ei] == '0') ++ei;
            while (ej < b.length() && b[ej] == '0') ++ej;
            size_t ni = ei, nj = ej;
            while (ni < a.length() && isdigit((unsigned char)a[ni])) ++ni;
            while (nj < b.length() && isdigit((unsigned char)b[nj])) ++nj;
            if (ni - ei != nj - ej) return (ni - ei) < (nj - ej);
            for (size_t k = 0; k < ni - ei; ++k)
                if (a[ei + k] != b[ej + k]) return a[ei + k] < b[ej + k];
            i = ni;
            j = nj;
            continue;
        }
        const char la = tolower((unsigned char)ca), lb = tolower((unsigned char)cb);
        if (la != lb) return la < lb;
        ++i;
        ++j;
    }
    return (a.length() - i) < (b.length() - j);
}

std::vector<String> AudiobookPlayer::listParts(const String& folder) {
    std::vector<String> files;
    File dir = EbookFS.open(folder);
    if (!dir || !dir.isDirectory()) return files;
    for (File f = dir.openNextFile(); f && files.size() < 1000; f = dir.openNextFile()) {
        String name = f.name();
        name = name.substring(name.lastIndexOf('/') + 1);
        if (!f.isDirectory() && !name.startsWith(".") && isMp3(name)) files.push_back(name);
    }
    std::sort(files.begin(), files.end(), naturalLess);
    return files;
}

bool AudiobookPlayer::loadPosition(const String& folder, String& file, uint32_t& bytes, uint32_t& ms) {
    File f = EbookFS.open(joinPath(folder, POSITION_FILE), FILE_READ);
    if (!f) return false;
    file = f.readStringUntil('\n');
    bytes = uint32_t(f.readStringUntil('\n').toInt());
    ms = uint32_t(f.readStringUntil('\n').toInt());
    f.close();
    file.trim();
    return file.length() > 0;
}

String AudiobookPlayer::lastBook() {
    Preferences prefs;
    String last;
    if (prefs.begin(PREFS, true)) {
        last = prefs.getString("last", "");
        prefs.end();
    }
    return last;
}

// The book's place: "<part file>\n<byte>\n<ms>\n", a few seconds back so the
// last words before stopping are heard again.
void AudiobookPlayer::savePosition(bool force) {
    const int index = _playingIndex.load();
    if (index < 0 || index >= int(_files.size()) || !_folder.length()) return;
    if (!force && millis() - _lastSave < SAVE_EVERY_MS) return;
    _lastSave = millis();
    const uint32_t back = bytesPerSecond(_bitrate.load()) * (REWIND_ON_RESUME_MS / 1000);
    uint32_t byte = _bytePos.load(), ms = _elapsedMs.load();
    byte = byte > back ? byte - back : 0;
    ms = ms > REWIND_ON_RESUME_MS ? ms - REWIND_ON_RESUME_MS : 0;
    File f = EbookFS.open(joinPath(_folder, POSITION_FILE), FILE_WRITE);
    if (!f) { Serial.println("Audiobook: cannot save the place"); return; }
    f.printf("%s\n%u\n%u\n", _files[index].c_str(), unsigned(byte), unsigned(ms));
    f.close();
}

// --- Control ------------------------------------------------------------------

void AudiobookPlayer::playPart(const String& folder, const String& name) {
    if (folder == _folder && _playingIndex.load() >= 0 && partName() == name) {
        togglePause();
        return;
    }
    savePosition(true);  // the book that was playing keeps its place
    _folder = folder;
    _files = listParts(folder);
    const auto it = std::find(_files.begin(), _files.end(), name);
    if (it == _files.end()) { changed(); return; }
    uint32_t bytes = 0, ms = 0;
    String saved;
    if (!loadPosition(folder, saved, bytes, ms) || saved != name) bytes = ms = 0;
    {
        Preferences prefs;
        if (prefs.begin(PREFS, false)) { prefs.putString("last", folder); prefs.end(); }
    }
    start(int(it - _files.begin()), bytes, ms);
}

void AudiobookPlayer::start(int index, uint32_t startByte, uint32_t startMs) {
    if (index < 0 || index >= int(_files.size()) || !ensureTask()) return;
    if (otherAppUsesAudio()) { _message = "Close Music or games to listen"; changed(); return; }
    _finished = false;
    _failed = false;
    _message = "";
    _current = index;
    {
        std::lock_guard<std::mutex> lock(_requestLock);
        _requestPath = joinPath(_folder, _files[index]);
    }
    _requestIndex = index;
    _requestByte = startByte;
    _requestMs = startMs;
    _requestSeq.fetch_add(1);
    _lastSave = millis();
    setActive(true);
    changed();
}

void AudiobookPlayer::togglePause() {
    if (_playingIndex.load() < 0) return;
    if (!_paused.load()) { pause(); return; }
    if (otherAppUsesAudio()) { _message = "Close Music or games to listen"; changed(); return; }
    _paused = false;
    _message = "";
    setActive(true);
    changed();
}

void AudiobookPlayer::pause() {
    if (_playingIndex.load() < 0 || _paused.load()) return;
    // (A reason set just before, such as another app's sound, stays shown.)
    _paused = true;
    MetalioAudio::streamStop();
    savePosition(true);
    setActive(false);
    changed();
}

// MP3 has no index, so a place in time is worked out from the bit rate:
// exact for constant-rate files (most radio recordings), close for others.
void AudiobookPlayer::skip(int seconds) {
    const int index = _playingIndex.load();
    if (index < 0) return;
    const int64_t bps = bytesPerSecond(_bitrate.load());
    const int64_t size = _fileSize.load();
    int64_t byte = int64_t(_bytePos.load()) + bps * seconds;
    int64_t ms = int64_t(_elapsedMs.load()) + int64_t(seconds) * 1000;
    if (byte >= size - bps / 2) {
        if (index + 1 < int(_files.size())) start(index + 1, 0, 0);
        return;
    }
    if (byte <= 0 || ms <= 0) byte = ms = 0;
    start(index, uint32_t(byte), uint32_t(ms));  // a skip plays on, even from pause
}

void AudiobookPlayer::cycleSleepTimer() {
    size_t i = 0;
    while (i < sizeof SLEEP_CHOICES && SLEEP_CHOICES[i] != _sleepChoice) ++i;
    _sleepChoice = SLEEP_CHOICES[(i + 1) % sizeof SLEEP_CHOICES];
    _sleepAt = _sleepChoice ? millis() + uint32_t(_sleepChoice) * 60000 : 0;
    changed();
}

uint32_t AudiobookPlayer::sleepLeftMs() const {
    if (!_sleepAt) return 0;
    const int32_t left = int32_t(_sleepAt - millis());
    return left > 0 ? uint32_t(left) : 0;
}

// The part asked for, while something plays: _playingIndex trails a new
// choice until the decoder task opens it, and _files is already the new
// book's list, so it would name the wrong part (the old place in the new list).
String AudiobookPlayer::partName() const {
    if (_playingIndex.load() < 0) return String("");
    const int index = _current;
    return (index >= 0 && index < int(_files.size())) ? _files[index] : String("");
}

uint32_t AudiobookPlayer::durationMs() const {
    const uint32_t kbps = _bitrate.load();
    return kbps ? uint32_t(uint64_t(_fileSize.load()) * 8 / kbps) : 0;
}

// While a book plays: the CPU stays at full speed (decoding at the 80 MHz
// idle clock cannot keep up), whatever the app on screen allows.
void AudiobookPlayer::setActive(bool active) {
    if (active == _active) return;
    _active = active;
    if (active) BatteryMgr::getInstance().holdFullSpeed();
    else BatteryMgr::getInstance().releaseFullSpeed();
}

void AudiobookPlayer::stopForSleep() {
    // Wake back into Audiobooks if it was on screen, or a book was playing
    // behind another app (the reader's own resume, when a book is open in
    // it, comes first).
    {
        App* current = AppMgr::getInstance().getCurrentApp();
        const bool onScreen = current && strcmp(current->getName(), "Audiobooks") == 0;
        const bool listening = _playingIndex.load() >= 0 && !_paused.load();
        Preferences prefs;
        if (prefs.begin(PREFS, false)) { prefs.putBool("wake", onScreen || listening); prefs.end(); }
    }
    savePosition(true);
    _stopRequest = true;
    for (int i = 0; i < 100 && _playingIndex.load() >= 0; ++i) delay(10);
    MetalioAudio::streamStop();
    setActive(false);
}

bool AudiobookPlayer::takeWakeRequest() {
    Preferences prefs;
    if (!prefs.begin(PREFS, false)) return false;
    const bool wake = prefs.getBool("wake", false);
    if (wake) prefs.putBool("wake", false);
    prefs.end();
    return wake;
}

// --- Main loop ----------------------------------------------------------------

void AudiobookPlayer::update() {
    if (_playingIndex.load() < 0 && !_finished.load() && !_failed.load() && !_sleepAt) return;
    const uint32_t now = millis();
    const bool listening = _playingIndex.load() >= 0 && !_paused.load();
    const bool waiting = listening && MetalioAudio::settling();
    if (waiting != _waitingForAudio) {
        static uint32_t waitFrom = 0;
        if (waiting) { waitFrom = now; Serial.println("Audiobook: waiting for the audio chip"); }
        else Serial.printf("Audiobook: audio ready after %lu ms\n", (unsigned long)(now - waitFrom));
        _waitingForAudio = waiting;
        changed();
    }

    if (listening && otherAppUsesAudio()) {
        _message = "paused for another app's sound";
        pause();
        return;
    }
    // Earbuds gone mid-part: pause, rather than carry on through the speaker.
    const bool earbuds = MetalioAudio::earbudsConnected();
    if (_onEarbuds && !earbuds && listening) pause();
    _onEarbuds = earbuds;

    if (listening) {
        if (MetalioAudio::streaming()) MetalioControls::instance().holdAmplifier();
        if (now - _lastIdleReset > 5000) {
            _lastIdleReset = now;
            BatteryMgr::getInstance().resetIdleTimer();  // no idle sleep while listening
        }
        savePosition(false);
    }
    if (_sleepAt && int32_t(now - _sleepAt) >= 0) {
        _sleepAt = 0;
        _sleepChoice = 0;
        _message = "paused by the sleep timer";
        if (listening) pause();
        changed();
    }
    if (_failed.exchange(false)) {
        _message = "Could not read this part from the card";
        setActive(false);
        changed();
    }
    if (_finished.exchange(false)) {
        if (_current + 1 < int(_files.size())) {
            start(_current + 1, 0, 0);
        } else {
            // The end of the book: next time it starts again from the beginning.
            File f = EbookFS.open(joinPath(_folder, POSITION_FILE), FILE_WRITE);
            if (f && _files.size()) f.printf("%s\n0\n0\n", _files[0].c_str());
            if (f) f.close();
            _playingIndex = -1;
            _message = "The end";
            setActive(false);
            changed();
        }
    }
}

// --- Decoding -----------------------------------------------------------------

// The task starts with the first book played and then stays, idle between
// books (its buffers are in PSRAM).
bool AudiobookPlayer::ensureTask() {
    if (_task) return true;
    if (xTaskCreatePinnedToCoreWithCaps(decodeTask, "BookDecode", 24576, this, 3, &_task, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        _task = nullptr;
        _message = "Not enough memory to play";
        Serial.println("Audiobook: decode task could not start");
        changed();
        return false;
    }
    return true;
}

void AudiobookPlayer::decodeTask(void* arg) {
    static_cast<AudiobookPlayer*>(arg)->decodeLoop();
    static_cast<AudiobookPlayer*>(arg)->_task = nullptr;
    vTaskDeleteWithCaps(nullptr);
}

void AudiobookPlayer::decodeLoop() {
    auto* dec = static_cast<mp3dec_t*>(psramAlloc(sizeof(mp3dec_t)));
    auto* in = static_cast<uint8_t*>(psramAlloc(IN_SIZE));
    auto* pcm = static_cast<int16_t*>(psramAlloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t)));
    // Stereo: each channel through its own resampler, then interleaved again.
    constexpr size_t CH_MAX = MINIMP3_MAX_SAMPLES_PER_FRAME / 2, OUT_MAX = 4096;
    auto* ch = static_cast<int16_t*>(psramAlloc(2 * CH_MAX * sizeof(int16_t)));
    // out: left, right (OUT_MAX each), then the interleaved frames (2 * OUT_MAX).
    auto* out = static_cast<int16_t*>(psramAlloc(4 * OUT_MAX * sizeof(int16_t)));
    Resampler rs, rsRight;
    if (!dec || !in || !pcm || !ch || !out || !rs.begin() || !rsRight.begin()) {
        Serial.println("Audiobook: no memory for the decoder");
        free(dec); free(in); free(pcm); free(ch); free(out); rs.end(); rsRight.end();
        return;
    }
    File file;
    size_t inLen = 0;
    bool eof = false;
    uint32_t seq = 0;  // so the request that started the task is seen
    uint64_t decoded = 0;
    uint32_t baseMs = 0;
    int readErrors = 0;

    for (;;) {
        if (_stopRequest.exchange(false)) {
            if (file) file.close();
            MetalioAudio::streamStop();
            _playingIndex = -1;
            seq = _requestSeq.load();
            continue;
        }
        const uint32_t want = _requestSeq.load();
        if (want != seq) {
            seq = want;
            if (file) file.close();
            MetalioAudio::streamStop();
            String path;
            {
                std::lock_guard<std::mutex> lock(_requestLock);
                path = _requestPath;
            }
            const int index = _requestIndex.load();
            const uint32_t startByte = _requestByte.load();
            baseMs = _requestMs.load();
            inLen = 0;
            eof = false;
            decoded = 0;
            readErrors = 0;
            _elapsedMs = baseMs;
            file = EbookFS.open(path, FILE_READ);
            if (file) {
                _fileSize = file.size();
                skipId3(file);
                if (startByte > file.position() && startByte < file.size()) file.seek(startByte);
                _bytePos = file.position();
                mp3dec_init(dec);
                rs.reset();
                rsRight.reset();
                _playingIndex = index;
                _paused = false;
                changed();  // the screen shows the part now playing
                Serial.printf("Audiobook: playing %s from byte %u\n", path.c_str(), unsigned(startByte));
            } else {
                Serial.printf("Audiobook: cannot open %s\n", path.c_str());
                _playingIndex = -1;
                _failed = true;
            }
            continue;
        }
        if (!file || _paused.load()) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        // Just after a wake the chip is still starting or reconnecting the
        // earbuds: sound sent now would be lost, so wait for it.
        if (MetalioAudio::settling()) { vTaskDelay(pdMS_TO_TICKS(50)); continue; }

        uint32_t underruns, dropped, buffered;
        MetalioAudio::streamStats(underruns, dropped, buffered);
        const unsigned outRate = MetalioAudio::outputRate();
        if (buffered > outRate * BUFFER_MS / 1000) { vTaskDelay(pdMS_TO_TICKS(8)); continue; }

        if (!eof && inLen < IN_SIZE / 2) {
            const size_t n = file.read(in + inLen, IN_SIZE - inLen);
            if (n == 0) {
                if (file.position() >= file.size()) eof = true;
                else if (++readErrors > 20) {
                    Serial.printf("Audiobook: cannot read at %u of %u bytes\n", unsigned(file.position()), unsigned(file.size()));
                    file.close();
                    MetalioAudio::streamStop();
                    _playingIndex = -1;
                    _failed = true;
                    continue;
                } else { vTaskDelay(pdMS_TO_TICKS(50)); continue; }
            } else readErrors = 0;
            inLen += n;
        }
        mp3dec_frame_info_t info;
        const int samples = mp3dec_decode_frame(dec, in, int(inLen), pcm, &info);
        if (info.frame_bytes > 0) {
            memmove(in, in + info.frame_bytes, inLen - info.frame_bytes);
            inLen -= info.frame_bytes;
        }
        _bytePos = uint32_t(file.position() - inLen);
        if (samples > 0 && info.hz > 0) {
            const bool stereo = info.channels == 2;
            int16_t* left = ch;
            int16_t* right = ch + CH_MAX;
            for (int i = 0; i < samples; ++i) {
                left[i] = stereo ? pcm[2 * i] : pcm[i];
                right[i] = stereo ? pcm[2 * i + 1] : pcm[i];
            }
            // Both resamplers get the same input lengths, so they stay in step.
            int16_t* outLeft = out;
            int16_t* outRight = out + OUT_MAX;
            int16_t* frameOut = out + 2 * OUT_MAX;
            const size_t n = rs.process(left, samples, unsigned(info.hz), outRate, outLeft, OUT_MAX);
            const size_t nr = rsRight.process(right, samples, unsigned(info.hz), outRate, outRight, OUT_MAX);
            const size_t frames = std::min(n, nr);
            for (size_t i = 0; i < frames; ++i) {
                frameOut[2 * i] = outLeft[i];
                frameOut[2 * i + 1] = outRight[i];
            }
            const uint8_t volume = MetalioControls::instance().settings().volume;
            if (frames) MetalioAudio::streamStereo(frameOut, frames, outRate, std::max<uint8_t>(1, volume), true);
            decoded += samples;
            vTaskDelay(1);  // leave the main loop a turn on this core
            _elapsedMs = baseMs + uint32_t(decoded * 1000 / info.hz);
            if (info.bitrate_kbps) _bitrate = info.bitrate_kbps;
        } else if (info.frame_bytes == 0 && eof) {
            // The part has ended. _playingIndex stays until update() moves on,
            // so the screen does not flicker to "nothing playing" between parts.
            file.close();
            _finished = true;
        } else if (info.frame_bytes == 0 && inLen >= IN_SIZE) {
            inLen = 0;  // a full buffer with no frame in it: skip the junk
        }
    }
}
#endif
