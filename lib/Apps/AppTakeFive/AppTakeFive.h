#pragma once
#include "Config.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include "BaseApp.h"
#include "../../Book32_Core/InputMgr.h"
#include <Arduino.h>

// TakeFive: find the hidden five-letter word in six guesses. After each guess
// every letter is marked: solid black, the right letter in the right place;
// a heavy frame, in the word but elsewhere; dotted, not in the word. The
// keyboard shows the same marks. The game in progress and the scores are kept
// in NVS ("takefive"), so leaving the app or sleeping resumes it.
class AppTakeFive : public App {
public:
    const char* getName() override { return "TakeFive"; }

    void start() override;
    void stop() override;
    void update() override {}
    void draw() override;
    void forceRedraw() override;

    enum Mark : uint8_t { NONE, ABSENT, PRESENT, EXACT };

private:
    static constexpr int ROWS = 6, LETTERS = 5;

    void handleInput(InputAction action);
    void handleTouch(uint16_t x, uint16_t y);
    void typeLetter(char c);
    void deleteLetter();
    void submit();
    void newGame();
    void load();
    void saveGame();
    void saveStats(bool won, int guesses);
    void score(const char* guess, Mark* marks) const;
    Mark keyMark(char c) const;

    int _answer = 0;               // index into TakeFiveWords::ANSWERS
    char _guesses[ROWS][LETTERS + 1] = {};
    int _used = 0;                 // guesses submitted
    char _typed[LETTERS + 1] = {};
    int _typedLen = 0;
    bool _over = false, _won = false;
    String _message;
    // Scores: games played and won, the current and best winning streaks,
    // and how many wins took 1..6 guesses.
    uint16_t _played = 0, _wins = 0, _streak = 0, _bestStreak = 0;
    uint16_t _dist[ROWS] = {};

    bool _needsRedraw = false;
    bool _fullRefresh = true;
};
#endif
