#pragma once
#include "Config.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include "BaseApp.h"
#include "../Book32_Core/InputMgr.h"
#include <Arduino.h>
#include <vector>

// Audiobooks and radio plays for the Metalio: the screen for AudiobookPlayer.
//
// Browses the SD card by folder, starting in /audiobooks when there is one
// (otherwise the card's top folder). A folder is a book; choosing one of its
// .mp3 files plays it, and the rest of the book follows. Playing carries on
// in the background when you leave this app (for the reader, or any other app
// that does not make sound itself); come back here to pause or skip.
class AppAudiobook : public App {
public:
    const char* getName() override { return "Audiobooks"; }
    const uint8_t* getIconImage() override;

    void start() override;
    void stop() override;
    void update() override;
    void draw() override;
    void forceRedraw() override;

private:
    struct Entry {
        String name;   // file or folder name, no path
        bool folder;
        bool resume;   // the "Continue" row (book in _resumeFolder)
    };

    void handleInput(InputAction action);
    void handleTouch(uint16_t x, uint16_t y);
    void openFolder(const String& path, const String& selectName = "");
    void goUp();
    void activate(int row);
    void showPlayingBook();
    void drawScreen(bool panelOnly);
    int visibleRows() const;
    void ensureVisible();

    String _root;                 // /audiobooks, or /
    String _folder;               // the folder shown
    std::vector<Entry> _entries;  // what the list shows
    String _resumeFolder, _resumeFile;
    int _selected = 0, _top = 0;

    bool _needsRedraw = false, _panelOnly = false, _firstDraw = true;
    static constexpr uint32_t CLOCK_EVERY_MS = 30000;
    uint32_t _lastPanelDraw = 0;
    uint32_t _lastOutputCheck = 0;
    String _lastOutput;
    int _lastVolume = -1;
    uint32_t _drawnRevision = 0;
    // The list as last drawn: a new folder or page gets a clean refresh, as
    // quick partial updates leave a shadow of the text that was there.
    String _drawnFolder;
    int _drawnTop = -1;
};
#endif
