#include <math.h>
#include "TouchFeedback.h"
#include "AppMainMenu.h"
#include "DisplayMgr.h"
#include "AppMgr.h"
#include "../Book32_Core/BatteryMgr.h"
#include "../Book32_Core/InputMgr.h"
#include "../Book32_Core/FontMgr.h"
#include "../Book32_Core/SoundMgr.h"
#include "../Book32_Web/WebMgr.h"
#include "../../include/Config.h"
#include "icon_update.h"
#include "../Book32_Update/GitHubMgr.h"
#include "HomeServices.h"
#include "HomeFooter.h"
#include "../Book32_Core/UiScale.h"
#if BOOK32_HAS_MUSIC
#include "../Apps/AppAudiobook/AudiobookPlayer.h"
#endif

// No title: the tiles start near the top; the footer names InkDeck.
#if defined(BOARD_SEEED_STICKY)
// With Inkade the Sticky and Book32 have five tiles: three tighter rows end above the
// footer on its 800 px screen.
static constexpr int MENU_START_Y = 40, MENU_ROW_HEIGHT = 200;
#else
static constexpr int MENU_START_Y = Ui::y(40), MENU_ROW_HEIGHT = Ui::y(240);
#endif
// The icons are 160 px bitmaps, drawn larger on big screens (UiScale.h).
static constexpr int ICON_BITMAP = 160;
static constexpr int ICON_SIZE = Ui::s(ICON_BITMAP);
// The icon size and rows in use: ICON_SIZE and MENU_ROW_HEIGHT unless more
// tiles (or the Now playing strip) need the room; see layoutMenu().
static int s_iconSize = ICON_SIZE;
static int s_rows = 3;
static constexpr int MENU_FONT = Ui::s(FONT_SIZE_MENU);

// The USB drive tile (Metalio): the USB symbol, drawn from shapes at the
// icon's size (160 px design, scaled to s_iconSize).
static void drawUsbIcon(Book32Display& display, int x, int y) {
    auto k = [](int v) { return v * s_iconSize / ICON_BITMAP; };
    // A thick straight line between two points, as two triangles.
    auto bar = [&](int x0, int y0, int x1, int y1, int t) {
        const float dx = float(x1 - x0), dy = float(y1 - y0);
        const float len = sqrtf(dx * dx + dy * dy);
        const int ox = int(-dy / len * k(t) / 2), oy = int(dx / len * k(t) / 2);
        const int ax = x + k(x0), ay = y + k(y0), bx = x + k(x1), by = y + k(y1);
        display.fillTriangle(ax + ox, ay + oy, ax - ox, ay - oy, bx + ox, by + oy, GxEPD_BLACK);
        display.fillTriangle(bx + ox, by + oy, bx - ox, by - oy, ax - ox, ay - oy, GxEPD_BLACK);
    };
    display.fillTriangle(x + k(80), y + k(8), x + k(60), y + k(40), x + k(100), y + k(40), GxEPD_BLACK);  // arrow
    display.fillRect(x + k(74), y + k(36), k(12), k(92), GxEPD_BLACK);                                   // stem
    display.fillCircle(x + k(80), y + k(134), k(16), GxEPD_BLACK);                                       // base
    bar(45, 66, 45, 88, 12);   // left arm, up to the round end
    bar(45, 86, 80, 108, 12);
    display.fillCircle(x + k(45), y + k(60), k(12), GxEPD_BLACK);
    bar(115, 58, 115, 76, 12); // right arm, up to the square end
    bar(115, 74, 80, 96, 12);
    display.fillRect(x + k(103), y + k(40), k(24), k(22), GxEPD_BLACK);
}

// A square 1-bit bitmap at `dst` px, nearest neighbour, in horizontal runs.
static void drawIcon(Book32Display& display, int x, int y, const uint8_t* bitmap) {
    if (s_iconSize == ICON_BITMAP) {
        display.drawBitmap(x, y, bitmap, ICON_BITMAP, ICON_BITMAP, GxEPD_BLACK);
        return;
    }
    constexpr int stride = (ICON_BITMAP + 7) / 8;
    for (int dy = 0; dy < s_iconSize; ++dy) {
        const uint8_t* row = bitmap + (dy * ICON_BITMAP / s_iconSize) * stride;
        int run = -1;
        for (int dx = 0; dx <= s_iconSize; ++dx) {
            bool on = false;
            if (dx < s_iconSize) {
                const int sx = dx * ICON_BITMAP / s_iconSize;
                on = pgm_read_byte(row + (sx >> 3)) & (0x80 >> (sx & 7));
            }
            if (on && run < 0) run = dx;
            else if (!on && run >= 0) {
                display.drawFastHLine(x + run, y + dy, dx - run, GxEPD_BLACK);
                run = -1;
            }
        }
    }
}
// The footer's partial refresh: the Book32's hint line over the home footer.
static constexpr int FOOTER_H = BOOK32_HAS_TOUCH ? HomeFooter::HEIGHT + 6 : HomeFooter::HEIGHT + 34;

struct MenuDirtyRect {
    int x;
    int y;
    int w;
    int h;
};

// The update card. Every board shows one on the main menu when an update is
// ready: a tile in the next free place of the 2 x 3 grid, or, when all six
// places hold apps (the Metalio with every app), a bar under the tiles, whose
// rows move closer to make room.
enum class UpdateCard : uint8_t { NONE, TILE, BAR };
static constexpr int MENU_PLACES = 6;
static constexpr int MENU_ROW_COMPACT = Ui::y(215);
static UpdateCard updateCardFor(size_t tiles, bool available) {
    if (!available) return UpdateCard::NONE;
    return tiles < MENU_PLACES ? UpdateCard::TILE : UpdateCard::BAR;
}
// The layout as last drawn: taps are tested against what is on the screen.
static UpdateCard s_card = UpdateCard::NONE;
static int s_rowHeight = MENU_ROW_HEIGHT;

static MenuDirtyRect menuBarRect(int screenW) {
    return {Ui::s(30), MENU_START_Y + s_rows * s_rowHeight - Ui::s(4), screenW - 2 * Ui::s(30), Ui::s(50)};
}

// Now playing (background audiobooks): a strip above the footer, shown while
// a book plays or is paused. Tap it to open Audiobooks; its button pauses.
static constexpr int STRIP_H = Ui::s(60);
static bool s_strip = false;

static bool stripWanted() {
#if BOOK32_HAS_MUSIC
    return AudiobookPlayer::instance().playing();
#else
    return false;
#endif
}

static MenuDirtyRect stripRect(int screenW, int screenH) {
    return {Ui::s(20), screenH - FOOTER_H - STRIP_H - Ui::s(10), screenW - 2 * Ui::s(20), STRIP_H};
}

static MenuDirtyRect stripButtonRect(int screenW, int screenH);

static void drawStrip(Book32Display& display, int screenW, int screenH) {
#if BOOK32_HAS_MUSIC
    AudiobookPlayer& player = AudiobookPlayer::instance();
    FontMgr& fonts = FontMgr::getInstance();
    const MenuDirtyRect r = stripRect(screenW, screenH);
    const MenuDirtyRect b = stripButtonRect(screenW, screenH);
    const int radius = Ui::s(12);
    display.fillRoundRect(r.x, r.y, r.w, r.h, radius, GxEPD_BLACK);
    display.fillRoundRect(r.x + 3, r.y + 3, r.w - 6, r.h - 6, radius - 3, GxEPD_WHITE);
    TouchFeedback::add(r.x, r.y, b.x - r.x, r.h, radius);
    // The book and part, cut to fit before the button.
    String part = player.partName();
    if (part.length() > 4 && part.substring(part.length() - 4).equalsIgnoreCase(".mp3")) part.remove(part.length() - 4);
    const String& folder = player.folder();
    String text = String(player.paused() ? "Paused: " : "Playing: ") + folder.substring(folder.lastIndexOf('/') + 1) +
                  " - " + part;
    const int font = Ui::s(FONT_SIZE_BODY), room = b.x - r.x - Ui::s(28);
    if (fonts.getTextWidth(text.c_str(), font) > room) {
        while (text.length() > 1 && fonts.getTextWidth((text + "...").c_str(), font) > room) text.remove(text.length() - 1);
        text += "...";
    }
    fonts.drawText(display, text.c_str(), r.x + Ui::s(16), r.y + r.h / 2 + fonts.getTextHeight(font) / 3, font,
                   GxEPD_BLACK);
    // Pause / Play: black, like a button.
    display.fillRoundRect(b.x, b.y, b.w, b.h, radius - 4, GxEPD_BLACK);
    TouchFeedback::add(b.x, b.y, b.w, b.h, radius - 4);
    const char* label = player.paused() ? "Play" : "Pause";
    const int tw = fonts.getTextWidth(label, font);
    fonts.drawText(display, label, b.x + (b.w - tw) / 2, b.y + b.h / 2 + fonts.getTextHeight(font) / 3, font,
                   GxEPD_WHITE);
#else
    (void)display; (void)screenW; (void)screenH;
#endif
}

static MenuDirtyRect stripButtonRect(int screenW, int screenH) {
    const MenuDirtyRect r = stripRect(screenW, screenH);
    const int w = Ui::s(110);
    return {r.x + r.w - w - Ui::s(6), r.y + Ui::s(6), w, r.h - Ui::s(12)};
}

// Rows of two tiles, as tall as fit between the top and whatever is under
// them (update bar, Now playing strip, footer); icons shrink only when the
// rows must.
static void layoutMenu(int tiles, int screenH) {
    s_rows = max(1, (tiles + 1) / 2);
    int bottom = screenH - FOOTER_H - Ui::s(10);
    if (s_strip) bottom -= STRIP_H + Ui::s(10);
    if (s_card == UpdateCard::BAR) bottom -= Ui::s(60);
    const int fit = (bottom - MENU_START_Y) / s_rows;
    s_rowHeight = min(s_card == UpdateCard::BAR ? MENU_ROW_COMPACT : MENU_ROW_HEIGHT, fit);
    // A tile is its icon, then the name under it (Ui::s(25) to the baseline).
    s_iconSize = constrain(s_rowHeight - Ui::s(55), Ui::s(80), ICON_SIZE);
}

static MenuDirtyRect menuItemRect(int index, int screenW) {
    const int COLS = 2;
    const int ROW_HEIGHT = s_rowHeight;
    const int START_Y = MENU_START_Y;
    int colWidth = screenW / COLS;
    int idx = index - 1;
    int col = idx % COLS;
    int row = idx / COLS;
    int x = col * colWidth + (colWidth - s_iconSize) / 2;
    int y = START_Y + row * ROW_HEIGHT;
    return {x - Ui::s(14), y - Ui::s(14), s_iconSize + Ui::s(28), s_iconSize + Ui::s(70)};
}

static MenuDirtyRect unionRect(MenuDirtyRect a, MenuDirtyRect b) {
    int x1 = min(a.x, b.x);
    int y1 = min(a.y, b.y);
    int x2 = max(a.x + a.w, b.x + b.w);
    int y2 = max(a.y + a.h, b.y + b.h);
    return {x1, y1, x2 - x1, y2 - y1};
}

bool AppMainMenu::updateAvailable() const { return HomeServices::getInstance().updateAvailable(); }

void AppMainMenu::start() {
    selectedIndex = 1; // Start with first app (skip main menu itself)
    _needsRedraw = true;
    _firstDraw = true;  // Force full refresh on first draw
    _selectionOnlyRedraw = false;
    _batteryOnlyRedraw = false;
    _previousSelectedIndex = selectedIndex;
    _lastWifiFooterText = "";
    _lastBatteryPoll = millis();
    _lastBatteryStatus = BatteryMgr::getInstance().refreshNow();
#if BOOK32_HAS_MUSIC
    _shownPlayerRevision = AudiobookPlayer::instance().revision();
#endif
    _stripOnlyRedraw = false;
    InputMgr::getInstance().setCallback(std::bind(&AppMainMenu::handleInput, this, std::placeholders::_1));
    InputMgr::getInstance().setTouchCallback(std::bind(&AppMainMenu::handleTouch, this,
                                                       std::placeholders::_1, std::placeholders::_2));
    HomeServices::getInstance().enter();
}

void AppMainMenu::stop() {
    HomeServices::getInstance().leave();
    InputMgr::getInstance().clearCallback();
    InputMgr::getInstance().clearTouchCallback();
}

void AppMainMenu::handleTouch(uint16_t x, uint16_t y) {
    AppMgr& appMgr = AppMgr::getInstance();
    std::vector<App*>& apps = appMgr.getApps();
#if BOOK32_HAS_MUSIC
    if (s_strip) {
        const int w = DisplayMgr::getInstance().getDisplay().width(), h = DisplayMgr::getInstance().getDisplay().height();
        const MenuDirtyRect r = stripRect(w, h), b = stripButtonRect(w, h);
        if (x >= b.x && x < b.x + b.w && y >= r.y && y < r.y + r.h) {
            SoundMgr::getInstance().beep();
            AudiobookPlayer::instance().togglePause();
            return;
        }
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) {
            SoundMgr::getInstance().beep();
            appMgr.switchTo("Audiobooks");
            return;
        }
    }
#endif
    // The update card as it is on the screen (s_card): a tile after the apps, or a bar.
    const int updateIndex = static_cast<int>(apps.size());
    const int maxSelectable = updateIndex - 1 + (s_card == UpdateCard::TILE ? 1 : 0);
    if (s_card == UpdateCard::BAR) {
        const MenuDirtyRect bar = menuBarRect(SCREEN_WIDTH);
        if (x >= bar.x && x < bar.x + bar.w && y >= bar.y && y < bar.y + bar.h) {
            SoundMgr::getInstance().beep();
            GitHubMgr::getInstance().triggerUpdate(SYSTEM_VERSION);
            return;
        }
    }
    for (int index = 1; index <= maxSelectable; ++index) {
        MenuDirtyRect rect = menuItemRect(index, SCREEN_WIDTH);
        if (x >= rect.x && x < rect.x + rect.w && y >= rect.y && y < rect.y + rect.h) {
            selectedIndex = index;
            SoundMgr::getInstance().beep();
            if (index == updateIndex) GitHubMgr::getInstance().triggerUpdate(SYSTEM_VERSION);
            else appMgr.switchTo(index);
            return;
        }
    }
}

void AppMainMenu::forceRedraw() {
    _firstDraw = true;  // Full-frame repaint at the new orientation
    _selectionOnlyRedraw = false;
    _batteryOnlyRedraw = false;
    _footerOnlyRedraw = false;
    _needsRedraw = true;
}

void AppMainMenu::handleInput(InputAction action) {
#if BOOK32_HAS_TOUCH
    // Sticky launches apps directly by touch; its hardware buttons are used as
    // back controls inside apps rather than navigating an invisible selection.
    (void)action;
    return;
#else
    AppMgr& appMgr = AppMgr::getInstance();
    std::vector<App*>& apps = appMgr.getApps();

    int maxSelectable = apps.size() - 1 + (updateAvailable() ? 1 : 0);
    int updateIndex = static_cast<int>(apps.size());

    if (action == INPUT_NEXT) {
        _previousSelectedIndex = selectedIndex;
        selectedIndex++;
        if (selectedIndex > maxSelectable) selectedIndex = 1;
        if (selectedIndex == 0) selectedIndex = 1; // Should not happen but safety
        _selectionOnlyRedraw = !_firstDraw;
        _needsRedraw = true;
    }
    else if (action == INPUT_SELECT) {
        if (updateAvailable() && selectedIndex == updateIndex) {
            // Update selected
             GitHubMgr::getInstance().triggerUpdate(SYSTEM_VERSION);
        }
        else if (selectedIndex > 0 && selectedIndex < (int)apps.size()) {
            appMgr.switchTo(selectedIndex);
        }
    }
#endif
}

void AppMainMenu::update() {
    unsigned long now = millis();

#if BOOK32_HAS_MUSIC
    // The player changed (paused, next part, the end): the strip, or the whole
    // menu when the strip comes or goes (the tiles make room for it).
    const uint32_t revision = AudiobookPlayer::instance().revision();
    if (revision != _shownPlayerRevision && !_needsRedraw) {
        _shownPlayerRevision = revision;
        const bool layout = stripWanted() != s_strip;
        _selectionOnlyRedraw = false;
        _batteryOnlyRedraw = false;
        _footerOnlyRedraw = false;
        _stripOnlyRedraw = !layout && !_firstDraw;
        _needsRedraw = true;
    }
#endif

    if (HomeServices::getInstance().poll()) {
        // A new update notice adds a tile; Wi-Fi changes only touch the footer.
        const bool update = updateAvailable() != _shownUpdate;
        _selectionOnlyRedraw = false;
        _batteryOnlyRedraw = false;
        _footerOnlyRedraw = !_firstDraw && !update;
        _needsRedraw = true;
    }

    if (now - _lastBatteryPoll >= 10000) {
        _lastBatteryPoll = now;
        BatteryStatus status = BatteryMgr::getInstance().refreshNow();
#if BOOK32_HAS_TOUCH
        bool changed = status.charging != _lastBatteryStatus.charging ||
                       status.percentage != _lastBatteryStatus.percentage ||
                       fabsf(status.voltage - _lastBatteryStatus.voltage) >= 0.03f;
#else
        // The XIAO's ADC reading wobbles by a percent or two, and every
        // partial update drives the whole 7.5" panel. Only repaint the
        // icon-only indicator for a visible change.
        bool changed = status.charging != _lastBatteryStatus.charging ||
                       abs(status.percentage - _lastBatteryStatus.percentage) >= 5 ||
                       (status.percentage == 0) != (_lastBatteryStatus.percentage == 0);
#endif
        if (changed) {
            _lastBatteryStatus = status;
            _selectionOnlyRedraw = false;
            _batteryOnlyRedraw = !_firstDraw;
            _needsRedraw = true;
        }
    }
}

void AppMainMenu::draw() {
    if (!_needsRedraw) return;
    _needsRedraw = false;

    DisplayMgr& dispMgr = DisplayMgr::getInstance();
    Book32Display& display = dispMgr.getDisplay();
    FontMgr& fontMgr = FontMgr::getInstance();
    AppMgr& appMgr = AppMgr::getInstance();
    std::vector<App*>& apps = appMgr.getApps();

    int16_t screenW = display.width();   // 480
    int16_t screenH = display.height();  // 800

    // Layout constants
    _shownUpdate = updateAvailable();
    s_card = updateCardFor(apps.size() - 1, _shownUpdate);
    s_strip = stripWanted();
    layoutMenu(int(apps.size()) - 1 + (s_card == UpdateCard::TILE ? 1 : 0), screenH);
    const int COLS = 2;
    const int ROW_HEIGHT = s_rowHeight;
    const int START_Y = MENU_START_Y;

#if !BOOK32_HAS_TOUCH
    // Partial updates slowly accumulate ghosting on the 7.5" panel; clear it
    // with an occasional full refresh, as the reader does every N pages.
    if (!_firstDraw && ++_partialRefreshes >= MENU_FULL_REFRESH_INTERVAL) {
        _firstDraw = true;
        _selectionOnlyRedraw = false;
        _batteryOnlyRedraw = false;
        _footerOnlyRedraw = false;
    }
    if (_firstDraw) _partialRefreshes = 0;
#endif

    // Use full refresh only on first draw, partial refresh for navigation
    if (_firstDraw) {
        display.setFullWindow();
        _firstDraw = false;
    } else if (_selectionOnlyRedraw) {
        MenuDirtyRect dirty = unionRect(menuItemRect(_previousSelectedIndex, screenW),
                                       menuItemRect(selectedIndex, screenW));
        dirty.x = max(0, dirty.x);
        dirty.y = max(0, dirty.y);
        if (dirty.x + dirty.w > screenW) dirty.w = screenW - dirty.x;
        if (dirty.y + dirty.h > screenH) dirty.h = screenH - dirty.y;
        display.setPartialWindow(dirty.x, dirty.y, dirty.w, dirty.h);
    } else if (_stripOnlyRedraw && s_strip) {
        const MenuDirtyRect r = stripRect(screenW, screenH);
        display.setPartialWindow(r.x, r.y, r.w, r.h);
    } else if (_batteryOnlyRedraw || _footerOnlyRedraw) {  // the battery is in the footer
        display.setPartialWindow(0, screenH - FOOTER_H, screenW, FOOTER_H);
    } else {
        display.setPartialWindow(0, 0, screenW, screenH);
    }
    _selectionOnlyRedraw = false;
    _batteryOnlyRedraw = false;
    _footerOnlyRedraw = false;
    _stripOnlyRedraw = false;

    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        display.setTextColor(GxEPD_BLACK);

        // === App Icons Grid ===
        int colWidth = screenW / COLS;

        for (size_t i = 0; i < apps.size(); i++) {
            if (i == 0) continue;

            App* app = apps[i];
            int idx = i - 1;
            int col = idx % COLS;
            int row = idx / COLS;

            int x = col * colWidth + (colWidth - s_iconSize) / 2;
            int y = START_Y + row * ROW_HEIGHT;

#if !BOOK32_HAS_TOUCH
            if ((int)i == selectedIndex) {
                display.drawRect(x - 8, y - 8, s_iconSize + 16, s_iconSize + 16, GxEPD_BLACK);
                display.drawRect(x - 7, y - 7, s_iconSize + 14, s_iconSize + 14, GxEPD_BLACK);
            }
#endif

            TouchFeedback::add(x, y, s_iconSize, s_iconSize, Ui::s(24));
            const uint8_t* icon = app->getIconImage();
            if (icon) {
                drawIcon(display, x, y, icon);
#if BOOK32_HAS_INKBOY
            } else if (strcmp(app->getName(), "Inkade") == 0) {
                // A 4 px frame as a filled shape minus its inside: nested
                // outlines with one radius leave gaps in the corners.
                // Drawn for the 160 px icon; Ui::s scales it with s_iconSize.
                using Ui::s;
                display.fillRoundRect(x+s(10),y+s(32),s(140),s(98),s(24),GxEPD_BLACK);
                display.fillRoundRect(x+s(14),y+s(36),s(132),s(90),s(20),GxEPD_WHITE);
                display.fillRoundRect(x+s(35),y+s(65),s(46),s(14),s(3),GxEPD_BLACK);
                display.fillRoundRect(x+s(51),y+s(49),s(14),s(46),s(3),GxEPD_BLACK);
                display.fillCircle(x+s(119),y+s(63),s(10),GxEPD_BLACK);
                display.fillCircle(x+s(98),y+s(86),s(10),GxEPD_BLACK);
                display.fillRoundRect(x+s(61),y+s(111),s(17),s(5),s(2),GxEPD_BLACK);
                display.fillRoundRect(x+s(88),y+s(111),s(17),s(5),s(2),GxEPD_BLACK);
#endif
            } else if (strcmp(app->getName(), "USB drive") == 0) {
                drawUsbIcon(display, x, y);
            } else {
                display.drawRect(x, y, s_iconSize, s_iconSize, GxEPD_BLACK);
            }

#if BOOK32_HAS_TOUCH
            String name = app->getName();
            int nameWidth = fontMgr.getTextWidth(name.c_str(), MENU_FONT);
            int nameX = x + (s_iconSize - nameWidth) / 2;
            fontMgr.drawText(display, name.c_str(), nameX, y + s_iconSize + Ui::s(25), MENU_FONT, GxEPD_BLACK);
#else
            const char* name = app->getName();
            int nameWidth = fontMgr.getTextWidth(name, MENU_FONT);
            int nameX = x + (s_iconSize - nameWidth) / 2;
            fontMgr.drawText(display, name, nameX, y + s_iconSize + Ui::s(25), MENU_FONT, GxEPD_BLACK);
#endif
        }

        // The update card (see UpdateCard): a tile after the apps on every board...
        if (s_card == UpdateCard::TILE) {
            int i = apps.size(); // Index for update app (virtual index)
            int idx = i - 1;
            int col = idx % COLS;
            int row = idx / COLS;

            int x = col * colWidth + (colWidth - s_iconSize) / 2;
            int y = START_Y + row * ROW_HEIGHT;

#if !BOOK32_HAS_TOUCH
             if ((int)i == selectedIndex) {
                 // Selection Box
                display.drawRect(x - 8, y - 8, s_iconSize + 16, s_iconSize + 16, GxEPD_BLACK);
                display.drawRect(x - 7, y - 7, s_iconSize + 14, s_iconSize + 14, GxEPD_BLACK);
            }
#endif

            TouchFeedback::add(x, y, s_iconSize, s_iconSize, Ui::s(24));
            drawIcon(display, x, y, icon_update_160x160);

            String updateText = "Update " + HomeServices::getInstance().updateVersion();
            int nameWidth = fontMgr.getTextWidth(updateText.c_str(), MENU_FONT);
            int nameX = x + (s_iconSize - nameWidth) / 2;
            fontMgr.drawText(display, updateText.c_str(), nameX, y + s_iconSize + Ui::s(25), MENU_FONT, GxEPD_BLACK);
        }
        // ...or a bar under them when every place holds an app.
        if (s_card == UpdateCard::BAR) {
            const MenuDirtyRect bar = menuBarRect(screenW);
            const int radius = Ui::s(12);
            display.fillRoundRect(bar.x, bar.y, bar.w, bar.h, radius, GxEPD_BLACK);
            display.fillRoundRect(bar.x + 3, bar.y + 3, bar.w - 6, bar.h - 6, radius - 3, GxEPD_WHITE);
            TouchFeedback::add(bar.x, bar.y, bar.w, bar.h, radius);
            const String text = "Update " + HomeServices::getInstance().updateVersion() + "  -  tap to install";
            const int textW = fontMgr.getTextWidth(text.c_str(), MENU_FONT);
            fontMgr.drawText(display, text.c_str(), bar.x + (bar.w - textW) / 2, bar.y + bar.h / 2 + Ui::s(7),
                             MENU_FONT, GxEPD_BLACK);
        }

        // === Footer: the buttons' hint on the Book32, then the home footer ===
#if !BOOK32_HAS_TOUCH
        fontMgr.drawTextCentered(display, "Press: Next  |  Hold: Select", screenH - FOOTER_H + 22,
                                 FONT_SIZE_SMALL, GxEPD_BLACK);
#endif
        if (s_strip) drawStrip(display, screenW, screenH);
        HomeFooter::draw(display, true);
        _lastWifiFooterText = HomeServices::getInstance().footerText();

    } while (display.nextPage());
}
