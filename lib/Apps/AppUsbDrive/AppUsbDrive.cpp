#include "AppUsbDrive.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include "AppHeader.h"
#include "AppMgr.h"
#include "../AppAudiobook/AudiobookPlayer.h"
#include "BatteryMgr.h"
#include "DisplayMgr.h"
#include "FontMgr.h"
#include "GamepadMgr.h"
#include "MetalioUsbDrive.h"
#include "SoundMgr.h"
#include "TouchFeedback.h"
#include "UiScale.h"
#include "../../Book32_Web/WebMgr.h"
#include <functional>

namespace {
// Draws `text` wrapped to `width` from (x, y); returns the y under it.
int drawWrapped(Book32Display& display, FontMgr& fonts, const String& text, int x, int y, int width, int size,
                int lineHeight) {
    String line;
    int start = 0;
    while (start <= int(text.length())) {
        int space = text.indexOf(' ', start);
        if (space < 0) space = text.length();
        const String word = text.substring(start, space);
        const String tryLine = line.length() ? line + " " + word : word;
        if (line.length() && fonts.getTextWidth(tryLine.c_str(), size) > width) {
            fonts.drawText(display, line.c_str(), x, y, size, GxEPD_BLACK);
            y += lineHeight;
            line = word;
        } else {
            line = tryLine;
        }
        start = space + 1;
    }
    if (line.length()) {
        fonts.drawText(display, line.c_str(), x, y, size, GxEPD_BLACK);
        y += lineHeight;
    }
    return y;
}

String megabytes(uint64_t bytes) {
    const uint64_t mb = bytes / 1048576;
    if (mb >= 1024) return String(double(bytes) / 1073741824.0, 1) + " GB";
    return String(unsigned(mb)) + " MB";
}
}  // namespace

void AppUsbDrive::start() {
    _state = MetalioUsbDrive::active() ? State::ON : State::INTRO;
    _fullRefresh = true;
    _needsRedraw = true;
    InputMgr::getInstance().setCallback(std::bind(&AppUsbDrive::handleInput, this, std::placeholders::_1));
    InputMgr::getInstance().setTouchCallback(
        std::bind(&AppUsbDrive::handleTouch, this, std::placeholders::_1, std::placeholders::_2));
}

// Leaving while the drive is on (Home) ends it: the reader restarts.
void AppUsbDrive::stop() {
    InputMgr::getInstance().clearCallback();
    InputMgr::getInstance().clearTouchCallback();
    if (_state != State::INTRO) MetalioUsbDrive::finishAndRestart();
}

void AppUsbDrive::forceRedraw() {
    _fullRefresh = true;
    _needsRedraw = true;
}

void AppUsbDrive::startDrive() {
    // Everything that could touch the card stops first: the audiobook (its
    // place is saved), the web page's uploads, the radio.
    AudiobookPlayer::instance().stopForSleep();
    WebMgr::getInstance().stop();
    GamepadMgr::wifiOff();
    BatteryMgr& battery = BatteryMgr::getInstance();
    battery.setIdleSleepSuspended(true);
    battery.setSleepBlocked(true);  // sleep cuts the power: not mid-copy
    String why;
    if (MetalioUsbDrive::start(why)) {
        _state = State::ON;
        _wasMounted = false;
        _unpluggedSince = 0;
        _lastStats = millis();
    } else {
        Serial.printf("USB drive: could not start: %s\n", why.c_str());
        _failure = why;
        _state = State::FAILED;
    }
    _fullRefresh = true;
    _needsRedraw = true;
}

void AppUsbDrive::finish(const char* why) {
    Serial.printf("USB drive: %s; restarting\n", why);
    _state = State::FINISHING;
    _fullRefresh = false;
    _needsRedraw = true;
}

void AppUsbDrive::update() {
    const uint32_t now = millis();
    if (_state == State::FINISHING) {
        if (!_needsRedraw) MetalioUsbDrive::finishAndRestart();  // once "Restarting..." is up
        return;
    }
    if (_state == State::FAILED) {
        static uint32_t since = 0;
        if (!since) since = now;
        if (now - since > 4000) finish("could not start");
        return;
    }
    if (_state != State::ON) return;
    if (MetalioUsbDrive::ejected()) { finish("ejected on the computer"); return; }
    const bool mounted = MetalioUsbDrive::mounted();
    if (mounted != _wasMounted && mounted) { _needsRedraw = true; }
    if (mounted) { _wasMounted = true; _unpluggedSince = 0; }
    else if (_wasMounted) {
        // Unplugged (or the computer went to sleep) without ejecting.
        if (!_unpluggedSince) { _unpluggedSince = now; _needsRedraw = true; }
        else if (now - _unpluggedSince > 5000) { finish("the computer went away"); return; }
    }
    if (now - _lastStats > 5000) {
        _lastStats = now;
        if (MetalioUsbDrive::bytesRead() != _drawnRead || MetalioUsbDrive::bytesWritten() != _drawnWritten)
            _needsRedraw = true;
    }
}

int AppUsbDrive::buttonTop() const {
    return DisplayMgr::getInstance().getDisplay().height() - Ui::s(150);
}
int AppUsbDrive::buttonHeight() const { return Ui::s(96); }

void AppUsbDrive::draw() {
    if (!_needsRedraw) return;
    _needsRedraw = false;
    Book32Display& display = DisplayMgr::getInstance().getDisplay();
    FontMgr& fonts = FontMgr::getInstance();
    const int w = display.width();
    const int pad = Ui::s(24), textWidth = w - 2 * pad;
    const int body = Ui::s(FONT_SIZE_BODY), small = Ui::s(FONT_SIZE_SMALL), menu = Ui::s(FONT_SIZE_MENU);
    const int line = Ui::s(34), gap = Ui::s(18);
    if (_fullRefresh) display.setFullWindow();
    else display.setPartialWindow(0, 0, w, display.height());
    _fullRefresh = false;
    _drawnRead = MetalioUsbDrive::bytesRead();
    _drawnWritten = MetalioUsbDrive::bytesWritten();

    String button;
    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        TouchFeedback::clear();
        int y = AppHeader::height() + Ui::s(56);
        if (_state == State::INTRO) {
            AppHeader::draw(display, "USB drive", AppHeader::HOME);
            y = drawWrapped(display, fonts, "Copy books and audiobooks from a computer without taking the memory card out.",
                            pad, y, textWidth, body, line) + gap;
            y = drawWrapped(display, fonts, "1. Connect the reader to the computer with a USB cable.", pad, y, textWidth, body, line) + gap;
            y = drawWrapped(display, fonts, "2. Tap Start. The card shows up on the computer as a drive.", pad, y, textWidth, body, line) + gap;
            y = drawWrapped(display, fonts, "3. Copy books anywhere on the card. Audiobooks go in the audiobooks folder, a folder for each book.",
                            pad, y, textWidth, body, line) + gap;
            y = drawWrapped(display, fonts, "4. Eject the drive on the computer, then tap Done here. The reader restarts and finds what you copied.",
                            pad, y, textWidth, body, line) + gap;
            drawWrapped(display, fonts, "While the drive is on, audio stops and the reader stays awake.", pad, y + gap, textWidth,
                        small, Ui::s(28));
            button = "Start USB drive";
        } else if (_state == State::ON) {
            fonts.drawTextCentered(display, "USB drive", AppHeader::height() - Ui::s(16), Ui::s(FONT_SIZE_TITLE), GxEPD_BLACK);
            display.fillRect(0, AppHeader::height(), w, Ui::s(3), GxEPD_BLACK);
            const bool mounted = MetalioUsbDrive::mounted();
            const char* status = mounted ? "Connected to the computer"
                                 : _unpluggedSince ? "The computer let go of the drive..."
                                                   : "Waiting for the computer...";
            fonts.drawTextCentered(display, status, y, menu, GxEPD_BLACK);
            y += line + gap * 2;
            y = drawWrapped(display, fonts, "Copy your books and audiobooks. When you have finished, eject the drive on the computer, then tap Done.", pad, y,
                            textWidth, body, line) + gap;
            y = drawWrapped(display, fonts, "Ejecting first makes sure the computer has finished writing.", pad, y, textWidth, body, line) + gap * 2;
            String stats = "Written " + megabytes(_drawnWritten) + ", read " + megabytes(_drawnRead);
            if (MetalioUsbDrive::errors()) stats += ", " + String(MetalioUsbDrive::errors()) + " card errors";
            fonts.drawTextCentered(display, stats.c_str(), y, small, GxEPD_BLACK);
            button = "Done";
        } else if (_state == State::FINISHING) {
            fonts.drawTextCentered(display, "USB drive", AppHeader::height() - Ui::s(16), Ui::s(FONT_SIZE_TITLE), GxEPD_BLACK);
            display.fillRect(0, AppHeader::height(), w, Ui::s(3), GxEPD_BLACK);
            fonts.drawTextCentered(display, "Restarting...", y + Ui::s(120), menu, GxEPD_BLACK);
            fonts.drawTextCentered(display, "The library will show what you copied.", y + Ui::s(180), small, GxEPD_BLACK);
        } else {  // FAILED
            fonts.drawTextCentered(display, "USB drive", AppHeader::height() - Ui::s(16), Ui::s(FONT_SIZE_TITLE), GxEPD_BLACK);
            display.fillRect(0, AppHeader::height(), w, Ui::s(3), GxEPD_BLACK);
            y = drawWrapped(display, fonts, "The USB drive did not start: " + _failure + ".", pad, y + Ui::s(60), textWidth,
                            body, line) + gap;
            drawWrapped(display, fonts, "The reader restarts in a moment.", pad, y, textWidth, body, line);
        }
        if (button.length()) {
            const int bx = pad, bw = w - 2 * pad, by = buttonTop(), bh = buttonHeight();
            display.fillRoundRect(bx, by, bw, bh, Ui::s(14), GxEPD_BLACK);
            TouchFeedback::add(bx, by, bw, bh, Ui::s(14));
            const int tw = fonts.getTextWidth(button.c_str(), menu);
            fonts.drawText(display, button.c_str(), (w - tw) / 2, by + bh / 2 + fonts.getTextHeight(menu) / 3, menu,
                           GxEPD_WHITE);
        }
    } while (display.nextPage());
}

void AppUsbDrive::handleInput(InputAction action) {
    if (action == INPUT_SELECT) {
        if (_state == State::INTRO) startDrive();
        else if (_state == State::ON) finish("Done");
    } else if (action == INPUT_BACK && _state == State::INTRO) {
        AppMgr::getInstance().switchTo(0);
    }
}

void AppUsbDrive::handleTouch(uint16_t x, uint16_t y) {
    if (_state == State::INTRO && AppHeader::hit(x, y)) {
        SoundMgr::getInstance().beep();
        AppMgr::getInstance().switchTo(0);
        return;
    }
    if (y >= uint16_t(buttonTop()) && y < uint16_t(buttonTop() + buttonHeight())) {
        SoundMgr::getInstance().beep();
        if (_state == State::INTRO) startDrive();
        else if (_state == State::ON) finish("Done");
    }
}
#endif
