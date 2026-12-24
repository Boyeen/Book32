#pragma once
#include "Config.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include <Arduino.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <vector>

// Plays audiobooks in the background, whichever app is open.
//
// A book is a folder; its .mp3 files are its parts, played in name order
// ("Part 2" before "Part 10"), one after another. Each book's place is kept
// in a small ".inkdeck-position" file in its folder (saved every 20 s, on
// pause and before sleep), and the last book played in preferences.
//
// The decoder runs in its own task. update() must be called from the main
// loop on every pass (main.cpp does): it moves to the next part, saves the
// place, runs the sleep timer, keeps the amplifier on, the CPU at full speed
// and the device awake while a book plays, and pauses for apps that use the
// audio stream themselves (Music, Inkade).
class AudiobookPlayer {
public:
    static AudiobookPlayer& instance();

    // Plays part `name` of the book in `folder`: from its saved place when it
    // is the saved part, else from the start. The part already playing
    // pauses or plays on instead.
    void playPart(const String& folder, const String& name);
    void togglePause();
    void pause();
    void skip(int seconds);  // within the part; past its end, the next part
    void cycleSleepTimer();  // off, 15, 30, 45, 60, 90 minutes

    void update();          // main loop, every pass
    void stopForSleep();    // the device is going to sleep: save, stop
    // True (once) when the device slept with Audiobooks on screen or a book
    // playing: startup then opens Audiobooks (without playing).
    static bool takeWakeRequest();

    // State, for screens.
    bool hasBook() const { return _folder.length() > 0; }
    bool playing() const { return _playingIndex.load() >= 0; }  // playing or paused
    bool paused() const { return _paused.load(); }
    // A part is chosen but waits for the audio chip (starting, or connecting
    // to earbuds): nothing is decoded, so none of the book is missed.
    bool waitingForAudio() const { return _waitingForAudio; }
    const String& folder() const { return _folder; }
    String partName() const;      // file name of the part playing (or "")
    int partIndex() const { return _playingIndex.load(); }
    int partCount() const { return int(_files.size()); }
    uint32_t elapsedMs() const { return _elapsedMs.load(); }
    uint32_t durationMs() const;  // from the file's header, else its average bit rate; 0 when unknown
    uint8_t sleepMinutes() const { return _sleepChoice; }
    uint32_t sleepLeftMs() const;
    const String& message() const { return _message; }
    // Changes whenever something a screen shows changes (not the clock).
    uint32_t revision() const { return _revision; }

    // The saved place of the book in `folder`.
    static bool loadPosition(const String& folder, String& file, uint32_t& bytes, uint32_t& ms);
    static String lastBook();  // folder of the last book played (or "")
    static std::vector<String> listParts(const String& folder);
    // Calls entry(name, isFolder) for everything in `folder`, in card order,
    // until it returns false. Reads the names in one pass: openNextFile()
    // opens each entry, and each open searches the folder from its start
    // (8 s for 247 books).
    static bool listFolder(const String& folder, const std::function<bool(const String&, bool)>& entry);
    static bool naturalLess(const String& a, const String& b);

private:
    AudiobookPlayer() = default;
    void start(int index, uint32_t startByte, uint32_t startMs);
    void savePosition(bool force);
    void setActive(bool active);
    bool ensureTask();
    void changed() { ++_revision; }
    static void decodeTask(void* arg);
    void decodeLoop();

    String _folder;               // the book
    std::vector<String> _files;   // its parts, names only, in order
    int _current = -1;            // the part last asked for
    uint32_t _lastSave = 0, _lastIdleReset = 0;
    uint8_t _sleepChoice = 0;
    uint32_t _sleepAt = 0;
    String _message;
    std::atomic<uint32_t> _revision{0};  // bumped by the UI and the decoder task
    bool _active = false;         // holding full CPU speed
    bool _onEarbuds = false;
    bool _waitingForAudio = false;  // shown: the audio chip is not ready yet

    std::mutex _requestLock;      // guards _requestPath
    String _requestPath;
    std::atomic<int> _requestIndex{-1};
    std::atomic<uint32_t> _requestByte{0}, _requestMs{0}, _requestSeq{0};
    std::atomic<int> _playingIndex{-1};
    std::atomic<bool> _paused{false}, _finished{false}, _failed{false}, _stopRequest{false};
    std::atomic<uint32_t> _elapsedMs{0}, _bytePos{0}, _fileSize{0};
    // The part's average bytes per second (0: unknown), and its length when its header has it.
    std::atomic<uint32_t> _byteRate{0}, _lengthMs{0};
    uint32_t byteRate() const { const uint32_t r = _byteRate.load(); return r ? r : 8000; }
    TaskHandle_t _task = nullptr;
};
#endif
