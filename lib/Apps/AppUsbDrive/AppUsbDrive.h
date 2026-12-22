#pragma once
#include "Config.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include "BaseApp.h"
#include "../../Book32_Core/InputMgr.h"
#include <Arduino.h>

// USB drive for the Metalio: the memory card on a computer, to copy books and
// audiobooks without taking the card out (see MetalioUsbDrive). Start shows
// the card on the computer; Done (after ejecting there) restarts the reader,
// which then finds what was copied. Finder's Eject sends the reader nothing
// (seen 2026-12-21), so only an eject that stops the disk (diskutil eject)
// restarts it by itself.
class AppUsbDrive : public App {
public:
    const char* getName() override { return "USB drive"; }

    void start() override;
    void stop() override;
    void update() override;
    void draw() override;
    void forceRedraw() override;
    bool allowsIdleCpu() override { return false; }  // keep the card and USB quick

private:
    enum class State { INTRO, ON, FINISHING, FAILED };

    void handleInput(InputAction action);
    void handleTouch(uint16_t x, uint16_t y);
    void startDrive();
    void finish(const char* why);
    int buttonTop() const;
    int buttonHeight() const;

    State _state = State::INTRO;
    String _failure;
    bool _needsRedraw = false;
    bool _fullRefresh = true;
    bool _wasMounted = false;
    uint32_t _lastStats = 0;
    uint32_t _unpluggedSince = 0;
    uint64_t _drawnRead = 0, _drawnWritten = 0;
};
#endif
