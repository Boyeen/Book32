#include "TouchFeedback.h"
#include "AppAudiobook.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include "AppHeader.h"
#include "AppMgr.h"
#include "AudiobookPlayer.h"
#include "DisplayMgr.h"
#include "FontMgr.h"
#include "MetalioAudio.h"
#include "MetalioControls.h"
#include "SoundMgr.h"
#include "UiScale.h"
#include "icon_audiobook.h"
#include "../Book32_Core/Book32FS.h"
#include "../Book32_Core/ReaderFontSize.h"
#include <ArduinoJson.h>
#include <algorithm>

const uint8_t* AppAudiobook::getIconImage() { return icon_audiobook_160x160; }

namespace {
constexpr int SKIP_SECONDS = 30;
enum Option { OPT_BOOK, OPT_TOUCH, OPT_SLEEP, OPT_COUNT };

AudiobookPlayer& player() { return AudiobookPlayer::instance(); }

bool isMp3(const String& name) {
    return name.length() > 4 && name.substring(name.length() - 4).equalsIgnoreCase(".mp3");
}

String stripMp3(const String& name) {
    return isMp3(name) ? name.substring(0, name.length() - 4) : name;
}

String joinPath(const String& folder, const String& name) {
    return folder.endsWith("/") ? folder + name : folder + "/" + name;
}

String parentOf(const String& path) {
    const int slash = path.lastIndexOf('/');
    return slash <= 0 ? String("/") : path.substring(0, slash);
}

String lastPart(const String& path) {
    if (path == "/") return "SD card";
    return path.substring(path.lastIndexOf('/') + 1);
}

bool hiddenName(const String& name) {
    return name.startsWith(".") || name.equalsIgnoreCase("System Volume Information");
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
    char buf[20];
    if (s >= 3600) snprintf(buf, sizeof buf, "%u:%02u:%02u", unsigned(s / 3600), unsigned(s / 60 % 60), unsigned(s % 60));
    else snprintf(buf, sizeof buf, "%u:%02u", unsigned(s / 60), unsigned(s % 60));
    return buf;
}

String outputLabel() {
    if (MetalioAudio::earbudsConnected()) return "Earbuds: " + MetalioAudio::earbudsName();
    return "Speaker (pair earbuds in Settings)";
}

int listTop() { return AppHeader::height() + Ui::s(52); }
// The list's text follows the Reader's font size (/reader_config.json), as
// near as the UI fonts go: FreeSans 9, 12, 18 and 24 pt, at 141 dpi, so
// about 18, 24, 35 and 47 px. The row fits the text. Set in start().
int s_listFont = Ui::s(FONT_SIZE_MENU), s_smallFont = Ui::s(FONT_SIZE_SMALL), s_rowHeight = Ui::s(52);

void pickFonts() {
    int px = ReaderFontSize::defaultPx();
    File f = EbookFS.exists("/reader_config.json") ? EbookFS.open("/reader_config.json", "r")
                                                  : SystemFS.open("/reader_config.json", "r");
    if (f) {
        DynamicJsonDocument doc(768);
        if (!deserializeJson(doc, f)) px = ReaderFontSize::fromConfig(doc);
        f.close();
    }
    // FontMgr's sizes: 30 and up is 24 pt, 22 is 18 pt, 16 is 12 pt, below is 9 pt.
    s_listFont = px >= 41 ? 30 : px >= 30 ? 22 : px >= 21 ? 16 : 14;
    s_smallFont = s_listFont == 30 ? 22 : s_listFont == 22 ? 16 : 14;
    s_rowHeight = FontMgr::getInstance().getTextHeight(s_listFont) + Ui::s(14);
    Serial.printf("Audiobooks: reader font %d px -> list font %d, rows %d px\n", px, s_listFont, s_rowHeight);
}

int rowHeight() { return s_rowHeight; }
// The baseline that centres a line of `font` in a row starting at `y`.
int rowBaseline(int y, int font) {
    return y + (rowHeight() - Ui::s(4) + FontMgr::getInstance().getTextHeight(font) * 3 / 5) / 2;
}
constexpr int barWidth() { return Ui::s(58); }
constexpr int BAR_ROW = Ui::s(40);  // the least height of a letter group on the bar
int panelHeight() { return Ui::s(252); }
int optionsTop() { return Ui::s(96); }
int optionsHeight() { return Ui::s(52); }
int buttonsTop() { return Ui::s(160); }
enum Button { BTN_UP, BTN_BACK30, BTN_PLAY, BTN_FWD30, BTN_DOWN, BTN_COUNT };

bool isAudiobookFolderName(String name) {
    name.toLowerCase();
    return name == "audiobooks" || name == "audiobook" || name == "audio books";
}

// The card's audiobooks folder: "/audiobooks", else one a few folders down
// (the stock Metalio firmware keeps them in /metalio/e-ink/audiobooks), found
// breadth first so the shallowest wins. "/" when there is none. The card only
// changes over a restart (the USB drive restarts), so it is looked up once.
String findAudiobookRoot() {
    static String found;
    if (found.length()) return found;
    std::vector<String> level{"/"};
    for (int depth = 0; depth < 4 && !level.empty(); ++depth) {
        std::vector<String> next;
        for (const String& path : level) {
            AudiobookPlayer::listFolder(path, [&](const String& name, bool isFolder) {
                if (!isFolder || hiddenName(name) || name == "LOST.DIR") return true;
                const String child = joinPath(path, name);
                if (isAudiobookFolderName(name)) { found = child; return false; }
                next.push_back(child);
                return true;
            });
            if (found.length()) {
                Serial.printf("Audiobooks: folder %s\n", found.c_str());
                return found;
            }
        }
        level.swap(next);
    }
    Serial.println("Audiobooks: no audiobooks folder; showing the whole card");
    return found = "/";
}
}  // namespace

// --- Lifecycle ----------------------------------------------------------------

void AppAudiobook::start() {
    // One clean flash on opening: the menu's icons showed through otherwise.
    DisplayMgr::getInstance().getDisplay().forceNextFull();
    const uint32_t startedAt = millis();
    _root = findAudiobookRoot();
    Serial.printf("Audiobooks: root found in %u ms\n", unsigned(millis() - startedAt));
    pickFonts();
    _firstDraw = true;
    _lastOutput = outputLabel();
    // Back to the book that plays, else the first screen.
    if (player().hasBook() && EbookFS.exists(player().folder())) showPlayingBook();
    else openFolder(_root);
    InputMgr::getInstance().setCallback(std::bind(&AppAudiobook::handleInput, this, std::placeholders::_1));
    InputMgr::getInstance().setTouchCallback(
        std::bind(&AppAudiobook::handleTouch, this, std::placeholders::_1, std::placeholders::_2));
    InputMgr::getInstance().setSwipeCallback([this](uint16_t, uint16_t, int dx, int dy) { handleSwipe(dx, dy); });
    Serial.printf("Audiobooks: ready in %u ms\n", unsigned(millis() - startedAt));
}

// Leaving the screen leaves the book playing.
void AppAudiobook::stop() {
    setLocked(false);
    InputMgr::getInstance().clearCallback();
    InputMgr::getInstance().clearTouchCallback();
    InputMgr::getInstance().clearSwipeCallback();
}

// --- The touch lock ------------------------------------------------------------

// "Touch Off", for listening with a cover closed over the screen: any side
// button turns touch on again. The light goes off with it, and comes back.
void AppAudiobook::setLocked(bool locked) {
    InputMgr& input = InputMgr::getInstance();
    if (locked == input.touchLocked()) return;
    Book32Display& display = DisplayMgr::getInstance().getDisplay();
    input.setTouchLocked(locked, [this] { setLocked(false); });
    if (locked) {
        _lightWasOn = display.frontlightOn();
        display.setFrontlight(false);
    } else if (_lightWasOn) {
        display.setFrontlight(true);
    }
    Serial.printf("Audiobooks: touch %s, light %s\n", locked ? "locked" : "unlocked", display.frontlightOn() ? "on" : "off");
    if (!_needsRedraw) { _needsRedraw = true; _panelOnly = true; }
}

// --- Browsing -----------------------------------------------------------------

void AppAudiobook::openFolder(const String& path, const String& selectName) {
    if (!_groups.empty()) { _leftFolder = _folder; _leftGroup = _group; _leftTop = _top; }
    _folder = path;
    _all.clear();
    _selected = 0;
    _top = 0;

    // "Continue" on the first screen: the last book, if its place is saved.
    _resumeFolder = "";
    _resumeFile = "";
    if (_folder == _root) {
        const String last = AudiobookPlayer::lastBook();
        uint32_t bytes, ms;
        String file;
        if (last.length() && AudiobookPlayer::loadPosition(last, file, bytes, ms) && EbookFS.exists(joinPath(last, file))) {
            _resumeFolder = last;
            _resumeFile = file;
            _all.push_back({String(""), false, true});
        }
    }

    // Read afresh each time, so changes on the card always show. Folders sort
    // as titles (TitleIndex); parts by name, the order they play in.
    struct Folder { String name, key; };
    std::vector<Folder> folders;
    std::vector<String> files;
    const uint32_t startedAt = millis();
    AudiobookPlayer::listFolder(path, [&](const String& name, bool isFolder) {
        if (hiddenName(name)) return true;
        if (isFolder) folders.push_back({name, String(TitleIndex::sortKey(name.c_str()).c_str())});
        else if (isMp3(name)) files.push_back(name);
        return folders.size() + files.size() < 2000;
    });
    const uint32_t readAt = millis();
    std::sort(folders.begin(), folders.end(),
              [](const Folder& a, const Folder& b) { return AudiobookPlayer::naturalLess(a.key, b.key); });
    std::sort(files.begin(), files.end(), AudiobookPlayer::naturalLess);
    for (const Folder& f : folders) _all.push_back({f.name, true, false, TitleIndex::letterOf(f.key.c_str())});
    for (const String& n : files)
        _all.push_back({n, false, false, TitleIndex::letterOf(TitleIndex::sortKey(n.c_str()))});
    _group = 0;
    _entries = _all;
    buildLetterBar();
    Serial.printf("Audiobooks: %u folders, %u parts read in %u ms, sorted in %u ms\n", unsigned(folders.size()),
                  unsigned(files.size()), unsigned(readAt - startedAt), unsigned(millis() - readAt));

    // The cursor: the asked-for name, else the saved part of this book.
    String want = selectName;
    if (!want.length()) {
        uint32_t bytes, ms;
        String file;
        if (AudiobookPlayer::loadPosition(_folder, file, bytes, ms)) want = file;
    }
    if (want.length())
        for (size_t i = 0; i < _entries.size(); ++i)
            if (!_entries[i].resume && _entries[i].name == want) { _selected = int(i); break; }
    ensureVisible();
    _panelOnly = false;
    _needsRedraw = true;
}

void AppAudiobook::showPlayingBook() {
    openFolder(player().folder(), player().partName());
}

void AppAudiobook::goUp() {
    if (_folder == _root || _folder == "/") { AppMgr::getInstance().switchTo(0); return; }
    const String parent = parentOf(_folder), name = lastPart(_folder);
    openFolder(parent, name);
    if (_leftFolder != parent || _groups.empty()) return;
    // Back to the long list as it was left: the same letters, the same page.
    if (_leftGroup > 0) {
        int group = std::min(_leftGroup, int(_groups.size()));
        for (const Entry& e : _all)
            if (!e.resume && e.name == name)
                for (size_t g = 0; g < _groups.size(); ++g)
                    if (_groups[g].contains(e.letter)) group = int(g) + 1;
        showGroup(group);
        for (size_t i = 0; i < _entries.size(); ++i)
            if (_entries[i].name == name) { _selected = int(i); break; }
    }
    if (_leftTop < int(_entries.size())) _top = _leftTop;
    ensureVisible();
}

// --- The letter bar -----------------------------------------------------------

// Worth its width only for a list of several pages whose names start with
// different letters (not for "Part 1" to "Part 60").
void AppAudiobook::buildLetterBar() {
    _groups.clear();
    if (int(_all.size()) <= visibleRows() * 2) return;
    int counts[TitleIndex::LETTERS] = {};
    for (const Entry& e : _all)
        if (!e.resume) ++counts[e.letter];
    if (TitleIndex::distinctLetters(counts) < 4) return;
    const int height = DisplayMgr::getInstance().getDisplay().height() - panelHeight() - listTop();
    _groups = TitleIndex::divide(counts, std::max(2, height / BAR_ROW - 1));  // less the All row
}

void AppAudiobook::showGroup(int group) {
    _group = group;
    if (!group) {
        _entries = _all;
    } else {
        _entries.clear();
        for (const Entry& e : _all)
            if (!e.resume && _groups[group - 1].contains(e.letter)) _entries.push_back(e);
    }
    _selected = 0;
    _top = 0;
    _panelOnly = false;
    _needsRedraw = true;
}

int AppAudiobook::listWidth() const {
    return DisplayMgr::getInstance().getDisplay().width() - (_groups.empty() ? 0 : barWidth());
}

int AppAudiobook::visibleRows() const {
    const int h = DisplayMgr::getInstance().getDisplay().height();
    return std::max(1, (h - panelHeight() - listTop()) / rowHeight());
}

void AppAudiobook::ensureVisible() {
    const int rows = visibleRows();
    if (_selected < _top) _top = _selected;
    if (_selected >= _top + rows) _top = _selected - rows + 1;
    if (_top < 0) _top = 0;
}

void AppAudiobook::activate(int row) {
    if (row < 0 || row >= int(_entries.size())) return;
    const Entry e = _entries[row];
    if (e.resume) {
        const String folder = _resumeFolder, file = _resumeFile;
        openFolder(folder, file);
        player().playPart(folder, file);
        return;
    }
    if (e.folder) { openFolder(joinPath(_folder, e.name)); return; }
    player().playPart(_folder, e.name);
}

// --- Updates ------------------------------------------------------------------

void AppAudiobook::update() {
    const uint32_t now = millis();
    const int volume = MetalioControls::instance().settings().volume;
    if (volume != _lastVolume && !_needsRedraw) { _needsRedraw = true; _panelOnly = true; }

    // The player moved on (next part, pause, the end): follow it in the list.
    if (player().revision() != _drawnRevision && !_needsRedraw) {
        if (player().playing() && _folder == player().folder())
            for (size_t i = 0; i < _entries.size(); ++i)
                if (!_entries[i].folder && !_entries[i].resume && _entries[i].name == player().partName()) {
                    _selected = int(i);
                    ensureVisible();
                    break;
                }
        _needsRedraw = true;
        _panelOnly = false;
    }
    // The output (speaker or earbuds) is checked every second; the clock is
    // redrawn on a tap, else every CLOCK_EVERY_MS only, as each e-ink update
    // costs ~340 ms and battery, and darkens the page a little. Seeking,
    // pausing and part changes redraw at once.
    if (now - _lastOutputCheck > 1000) {
        _lastOutputCheck = now;
        const String out = outputLabel();
        if (out != _lastOutput) { _lastOutput = out; _needsRedraw = true; _panelOnly = false; }
    }
    if ((_tapped || now - _lastPanelDraw >= CLOCK_EVERY_MS) && !_needsRedraw &&
        ((player().playing() && !player().paused()) || player().sleepMinutes())) {
        _needsRedraw = true;
        _panelOnly = true;  // the clock
    }
    _tapped = false;  // whatever is drawn now has the time right
}

void AppAudiobook::forceRedraw() {
    _firstDraw = true;
    _panelOnly = false;
    _needsRedraw = true;
}

void AppAudiobook::draw() {
    if (!_needsRedraw) return;
    _needsRedraw = false;
    if (++_partials > PARTIALS_PER_CLEAN) {
        DisplayMgr::getInstance().getDisplay().forceNextFull();
        _firstDraw = true;
        _panelOnly = false;
    }
    drawScreen(_panelOnly);
    _panelOnly = false;
}

// --- Input --------------------------------------------------------------------

void AppAudiobook::handleInput(InputAction action) {
    if (action == INPUT_NONE) return;
    if (action == INPUT_HOME) { AppMgr::getInstance().switchTo(0); return; }
    if (action == INPUT_BACK) { goUp(); return; }
    if (_entries.empty()) return;
    const int count = int(_entries.size());
    if (action == INPUT_NEXT) _selected = (_selected + 1) % count;
    else if (action == INPUT_PREV) _selected = (_selected + count - 1) % count;
    else if (action == INPUT_SELECT) { activate(_selected); return; }
    else return;
    ensureVisible();
    _needsRedraw = true;
}

void AppAudiobook::turnPage(int step) {
    const int rows = visibleRows();
    const int top = std::max(0, _top + step * rows);
    if (top == _top || top >= int(_entries.size())) return;
    _top = top;
    _panelOnly = false;
    _needsRedraw = true;
}

// The list runs down the screen: a swipe up shows more of it, down goes back.
void AppAudiobook::handleSwipe(int dx, int dy) {
    if (abs(dy) > abs(dx)) turnPage(dy < 0 ? 1 : -1);
}

void AppAudiobook::handleTouch(uint16_t x, uint16_t y) {
    _tapped = true;  // update() shows the time played, unless the tap redraws anyway
    Book32Display& display = DisplayMgr::getInstance().getDisplay();
    const int w = display.width(), h = display.height();
    if (AppHeader::hit(x, y)) {
        SoundMgr::getInstance().beep();
        goUp();
        return;
    }
    const int panelTop = h - panelHeight();
    const int rows = visibleRows();
    if (y >= panelTop + optionsTop() - Ui::s(4) && y < panelTop + optionsTop() + optionsHeight() + Ui::s(4)) {
        const int option = std::min(int(OPT_COUNT) - 1, int(x) * OPT_COUNT / w);
        if (option == OPT_BOOK) {
            if (player().hasBook() && player().folder() != _folder) {
                SoundMgr::getInstance().beep();
                showPlayingBook();
            }
        } else if (option == OPT_TOUCH) {
            SoundMgr::getInstance().beep();
            setLocked(true);
        } else {
            SoundMgr::getInstance().beep();
            player().cycleSleepTimer();
        }
        return;
    }
    if (y >= panelTop + buttonsTop()) {
        SoundMgr::getInstance().beep();
        const int b = std::min(int(BTN_COUNT) - 1, int(x) * BTN_COUNT / w);
        switch (b) {
            case BTN_UP: turnPage(-1); break;
            case BTN_DOWN: turnPage(1); break;
            case BTN_PLAY:
                if (player().playing()) player().togglePause();
                else activate(_selected);
                break;
            case BTN_BACK30: player().skip(-SKIP_SECONDS); break;
            case BTN_FWD30: player().skip(SKIP_SECONDS); break;
        }
        return;
    }
    if (!_groups.empty() && x >= listWidth() && y >= listTop() && y < panelTop) {
        const int count = int(_groups.size()) + 1;
        SoundMgr::getInstance().beep();
        showGroup(std::min(count - 1, (int(y) - listTop()) * count / (panelTop - listTop())));
        return;
    }
    if (y >= listTop() && y < panelTop) {
        const int r = (int(y) - listTop()) / rowHeight();
        const int index = _top + r;
        if (r < rows && index < int(_entries.size())) {
            SoundMgr::getInstance().beep();
            _selected = index;
            activate(index);
        }
    }
}

// --- Drawing ------------------------------------------------------------------

void AppAudiobook::drawScreen(bool panelOnly) {
    Book32Display& display = DisplayMgr::getInstance().getDisplay();
#if BOOK32_PARALLEL_EPD
    const LilygoDisplay::OwnCleaning ownCleaning(display);  // PARTIALS_PER_CLEAN
#endif
    FontMgr& fonts = FontMgr::getInstance();
    const int w = display.width(), h = display.height();
    const int panelTop = h - panelHeight();
    const int pad = Ui::s(16);
    // The list follows the reader's text size (pickFonts).
    const int body = s_listFont, small = s_smallFont, menu = s_listFont;

    AudiobookPlayer& p = player();
    _drawnRevision = p.revision();
    const bool playing = p.playing();
    const String playingName = p.partName();

    const bool listChanged = _folder != _drawnFolder || _top != _drawnTop || _group != _drawnGroup;
    // Into or out of a folder: a flash, as another screen. Pages of one list turn without.
    if (!panelOnly && _folder != _drawnFolder) display.forceNextFull();
    if (!panelOnly) { _drawnFolder = _folder; _drawnTop = _top; _drawnGroup = _group; }
    if (_firstDraw || (!panelOnly && listChanged)) {
        display.setFullWindow();
        _firstDraw = false;
        _partials = 0;
    }
    else if (panelOnly) display.setPartialWindow(0, panelTop, w, panelHeight());
    else display.setPartialWindow(0, 0, w, h);

    display.firstPage();
    do {
        if (panelOnly) display.fillRect(0, panelTop, w, panelHeight(), GxEPD_WHITE);
        else display.fillScreen(GxEPD_WHITE);
        if (!panelOnly) {
            const String title = _folder == _root ? String("Audiobooks") : lastPart(_folder);
            AppHeader::draw(display, title.c_str(), _folder == _root ? AppHeader::HOME : AppHeader::BACK);
            fonts.drawText(display, fitText(_lastOutput, w * 2 / 3 - pad, small).c_str(), pad,
                           AppHeader::height() + Ui::s(32), small, GxEPD_BLACK);
            const int rows = visibleRows(), listW = listWidth();
            if (_entries.empty()) {
                fonts.drawText(display, "No folders or MP3 files here.", pad, listTop() + Ui::s(36), body, GxEPD_BLACK);
                fonts.drawText(display, "Put each book or play in its own folder", pad, listTop() + Ui::s(72), small, GxEPD_BLACK);
                fonts.drawText(display, "inside /audiobooks on the SD card.", pad, listTop() + Ui::s(100), small, GxEPD_BLACK);
            }
            // One row has the outline: the part that plays, in its own list;
            // else the one last chosen.
            int chosen = _selected;
            if (playing && _folder == p.folder())
                for (size_t i = 0; i < _entries.size(); ++i)
                    if (!_entries[i].folder && !_entries[i].resume && _entries[i].name == playingName) { chosen = int(i); break; }
            for (int r = 0; r < rows && _top + r < int(_entries.size()); ++r) {
                const int i = _top + r;
                const Entry& e = _entries[i];
                const int y = listTop() + r * rowHeight();
                const bool isPlaying = playing && !e.folder && !e.resume && _folder == p.folder() && e.name == playingName;
                TouchFeedback::outlinedRow(display, Ui::s(4), y, listW - Ui::s(8), rowHeight() - Ui::s(4), i == chosen);
                // Moved to with a page turner while another part plays.
                if (i == _selected && i != chosen)
                    display.drawRect(Ui::s(4), y, listW - Ui::s(8), rowHeight() - Ui::s(4), GxEPD_BLACK);
                String label;
                if (e.resume) label = "Continue: " + lastPart(_resumeFolder) + " - " + stripMp3(_resumeFile);
                else if (e.folder) label = e.name + "  >";
                else label = (isPlaying ? (p.paused() ? "|| " : "> ") : "") + stripMp3(e.name);
                fonts.drawText(display, fitText(label, listW - 2 * pad, menu).c_str(), pad, rowBaseline(y, menu), menu,
                               GxEPD_BLACK);
                if (e.resume) display.drawFastHLine(pad, y + rowHeight() - Ui::s(2), listW - 2 * pad, GxEPD_BLACK);
            }
            // The letter bar: All, then the groups; the one shown is black.
            const int segments = _groups.empty() ? 0 : int(_groups.size()) + 1;
            for (int s = 0; s < segments; ++s) {
                const int barH = panelTop - listTop();
                const int y0 = listTop() + s * barH / segments, y1 = listTop() + (s + 1) * barH / segments;
                const int bx = listW + Ui::s(2), bw = barWidth() - Ui::s(6), bh = y1 - y0 - Ui::s(4);
                const bool on = s == _group;
                if (on) display.fillRoundRect(bx, y0, bw, bh, Ui::s(8), GxEPD_BLACK);
                else display.drawRoundRect(bx, y0, bw, bh, Ui::s(8), GxEPD_BLACK);
                TouchFeedback::add(bx, y0, bw, bh, Ui::s(8));
                const String label = s ? String(_groups[s - 1].label().c_str()) : String("All");
                const int size = Ui::s(FONT_SIZE_BODY);
                const int tw = fonts.getTextWidth(label.c_str(), size);
                fonts.drawText(display, label.c_str(), bx + (bw - tw) / 2,
                               y0 + bh / 2 + fonts.getTextHeight(size) / 3, size, on ? GxEPD_WHITE : GxEPD_BLACK);
            }
            if (!_entries.empty()) {
                char pos[32];
                snprintf(pos, sizeof pos, "%d-%d of %d", _top + 1, std::min(_top + rows, int(_entries.size())),
                         int(_entries.size()));
                fonts.drawTextRight(display, pos, w - pad, AppHeader::height() + Ui::s(32), small, GxEPD_BLACK);
            }
        }

        // Now-playing panel. Its rows are at fixed heights, so its text keeps
        // the UI's own sizes rather than following the reader's (a large
        // reader size ran the volume into the buttons below it).
        const int body = Ui::s(FONT_SIZE_BODY), small = Ui::s(FONT_SIZE_SMALL), menu = Ui::s(FONT_SIZE_MENU);
        display.fillRect(0, panelTop, w, Ui::s(3), GxEPD_BLACK);
        // The book's name is in the list above (and the header): just the part.
        const String title = playing ? stripMp3(playingName) : String("Nothing playing");
        fonts.drawText(display, fitText(title, w - 2 * pad, body).c_str(), pad, panelTop + Ui::s(38), body, GxEPD_BLACK);
        String info;
        if (playing && p.waitingForAudio()) {
            info = MetalioAudio::hasEarbuds() ? "Connecting to " + MetalioAudio::earbudsName() + "..."
                                              : String("Starting the speaker...");
        } else if (playing) {
            info = clock(p.elapsedMs());
            if (p.durationMs()) info += " / " + clock(p.durationMs());
            info += "   part " + String(p.partIndex() + 1) + " of " + String(p.partCount());
            if (p.paused()) info += p.message().length() ? "  " + p.message() : String("  paused");
        } else {
            info = p.message().length() ? p.message() : String("Choose a book, then a part");
        }
        if (p.sleepMinutes()) info += "   sleep " + String((p.sleepLeftMs() + 59999) / 60000) + "m";
        fonts.drawText(display, fitText(info, w * 2 / 3, small).c_str(), pad, panelTop + Ui::s(74), small, GxEPD_BLACK);
        _lastVolume = MetalioControls::instance().settings().volume;
        const String volume = _lastVolume ? "Volume " + String(_lastVolume) + "%" : String("Volume off");
        fonts.drawTextRight(display, volume.c_str(), w - pad, panelTop + Ui::s(74), body, GxEPD_BLACK);

        // Options: back to the book that plays (when browsing elsewhere), touch
        // off, and the sleep timer. With touch off: how to turn it on.
        const bool locked = InputMgr::getInstance().touchLocked();
        const bool showBook = p.hasBook() && p.folder() != _folder;
        const String sleepLabel = p.sleepMinutes() ? "Sleep: " + String(p.sleepMinutes()) + " min" : String("Sleep: Off");
        for (int o = 0; o < (locked ? 1 : int(OPT_COUNT)); ++o) {
            if (!locked && o == OPT_BOOK && !showBook) continue;
            const String label = locked ? String("Touch is off: press any side button")
                                 : o == OPT_BOOK ? String("Now playing")
                                 : o == OPT_TOUCH ? String("Touch Off") : sleepLabel;
            const bool on = locked || (o == OPT_SLEEP && p.sleepMinutes());
            const int cell = locked ? w : w / OPT_COUNT;
            const int x0 = o * cell + Ui::s(6), ow = cell - Ui::s(12);
            const int oy = panelTop + optionsTop(), oh = optionsHeight();
            if (on) display.fillRoundRect(x0, oy, ow, oh, Ui::s(10), GxEPD_BLACK);
            else display.drawRoundRect(x0, oy, ow, oh, Ui::s(10), GxEPD_BLACK);
            // Not Touch Off: its banner covers it at once, and the part a tap
            // had darkened would stay a lighter black than the rest.
            if (!locked && o != OPT_TOUCH) TouchFeedback::add(x0, oy, ow, oh, Ui::s(10));
            const int size = locked ? body : small;  // three side by side: "Sleep: 15 min" is wide
            const int tw = fonts.getTextWidth(label.c_str(), size);
            fonts.drawText(display, label.c_str(), x0 + (ow - tw) / 2, oy + oh / 2 + fonts.getTextHeight(size) / 3,
                           size, on ? GxEPD_WHITE : GxEPD_BLACK);
        }

        const char* labels[BTN_COUNT] = {"Up", "-30s", (playing && !p.paused()) ? "Pause" : "Play", "+30s", "Down"};
        const int by = panelTop + buttonsTop(), bh = panelHeight() - buttonsTop() - Ui::s(12);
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
#endif
