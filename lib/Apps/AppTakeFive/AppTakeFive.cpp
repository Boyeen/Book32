#include "AppTakeFive.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include "TakeFiveWords.h"
#include "AppHeader.h"
#include <Fonts/FreeSansBold18pt7b.h>
#include "TouchFeedback.h"
#include "../../Book32_Core/AppMgr.h"
#include "../../Book32_Core/DisplayMgr.h"
#include "../../Book32_Core/FontMgr.h"
#include "../../Book32_Core/SoundMgr.h"
#include "../../Book32_Core/UiScale.h"
#include <Preferences.h>
#include <esp_random.h>

namespace {

// --- Words --------------------------------------------------------------------

void answerAt(int index, char* out) {
    memcpy_P(out, TakeFiveWords::ANSWERS + index * 5, 5);
    out[5] = 0;
}

bool accepted(const char* word) {
    int lo = 0, hi = TakeFiveWords::VALID_COUNT - 1;
    char probe[6] = {};
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        memcpy_P(probe, TakeFiveWords::VALID + mid * 5, 5);
        const int c = strncmp(word, probe, 5);
        if (c == 0) return true;
        if (c < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return false;
}

// --- Layout (screen pixels; the Metalio is 668 x 1200) ------------------------

struct Rect {
    int x, y, w, h;
    bool contains(int px, int py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

const char* const KEY_ROWS[3] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
constexpr char KEY_ENTER = '\n', KEY_DELETE = '\b';

struct Layout {
    int w, h;
    int tile, tileGap, boardX, boardY;
    int messageY;
    int keyW, keyH, keyGap, keysY;
    Rect newGame;
    int statsY;

    explicit Layout(int width, int height) : w(width), h(height) {
        tileGap = Ui::s(6);
        tile = Ui::s(58);
        boardX = (w - (tile * 5 + tileGap * 4)) / 2;
        messageY = AppHeader::height() + Ui::s(34);
        boardY = AppHeader::height() + Ui::s(46);
        keyGap = Ui::s(5);
        keyW = (w - Ui::s(12) - keyGap * 9) / 10;
        keyH = Ui::s(58);
        keysY = boardY + tile * 6 + tileGap * 5 + Ui::s(18);
        // The header's right corner, as Home is in its left: away from Enter.
        const AppHeader::Rect home = AppHeader::button();
        const int newW = Ui::s(120);
        newGame = {w - home.x - newW, home.y, newW, home.h};
        statsY = keysY + 3 * keyH + 2 * keyGap + Ui::s(42);
    }
    Rect tileRect(int row, int col) const {
        return {boardX + col * (tile + tileGap), boardY + row * (tile + tileGap), tile, tile};
    }
    // Keys of a row; the last row has Enter first and Delete last.
    int keysInRow(int row) const { return row == 2 ? 9 : int(strlen(KEY_ROWS[row])); }
    Rect keyRect(int row, int i) const {
        const int y = keysY + row * (keyH + keyGap);
        if (row < 2) {
            const int n = strlen(KEY_ROWS[row]);
            const int x0 = (w - (n * keyW + (n - 1) * keyGap)) / 2;
            return {x0 + i * (keyW + keyGap), y, keyW, keyH};
        }
        const int wide = keyW * 3 / 2 + keyGap / 2;
        const int total = 2 * wide + 7 * keyW + 8 * keyGap;
        const int x0 = (w - total) / 2;
        if (i == 0) return {x0, y, wide, keyH};
        if (i == 8) return {x0 + wide + keyGap + 7 * (keyW + keyGap), y, wide, keyH};
        return {x0 + wide + keyGap + (i - 1) * (keyW + keyGap), y, keyW, keyH};
    }
    char keyChar(int row, int i) const {
        if (row < 2) return KEY_ROWS[row][i];
        if (i == 0) return KEY_ENTER;
        if (i == 8) return KEY_DELETE;
        return KEY_ROWS[2][i - 1];
    }
};

// --- Drawing --------------------------------------------------------------------

// Every fourth pixel, staggered row to row: reads as light grey at this
// pixel density. "Not in the word" (the panel has no colours, and real grey
// would need a second refresh). 50% looked too dark behind the letters.
void dots(Book32Display& d, const Rect& r) {
    for (int y = r.y; y < r.y + r.h; ++y) {
        const int phase = (y & 1) ? 2 : 0;
        for (int x = r.x + ((phase - r.x) & 3); x < r.x + r.w; x += 4) d.drawPixel(x, y, GxEPD_BLACK);
    }
}

void frame(Book32Display& d, const Rect& r, int thickness) {
    for (int i = 0; i < thickness; ++i) d.drawRect(r.x + i, r.y + i, r.w - 2 * i, r.h - 2 * i, GxEPD_BLACK);
}

void centredText(Book32Display& d, const GFXfont* font, const char* text, const Rect& r, uint16_t color) {
    d.setFont(font);
    d.setTextSize(1);
    int16_t bx, by;
    uint16_t bw, bh;
    d.getTextBounds(text, 0, 0, &bx, &by, &bw, &bh);
    d.setTextColor(color);
    d.setCursor(r.x + (r.w - int(bw)) / 2 - bx, r.y + (r.h - int(bh)) / 2 - by);
    d.print(text);
    d.setFont(nullptr);
}

// A tile or key with its mark. `pending` is a typed letter not yet guessed.
void markedBox(Book32Display& d, const Rect& r, const char* label, AppTakeFive::Mark mark, bool pending,
               const GFXfont* font) {
    uint16_t ink = GxEPD_BLACK;
    switch (mark) {
    case AppTakeFive::EXACT:
        d.fillRect(r.x, r.y, r.w, r.h, GxEPD_BLACK);
        ink = GxEPD_WHITE;
        break;
    case AppTakeFive::PRESENT:
        frame(d, r, max(5, r.w / 11));
        break;
    case AppTakeFive::ABSENT:
        dots(d, r);
        d.drawRect(r.x, r.y, r.w, r.h, GxEPD_BLACK);
        break;
    default:
        frame(d, r, pending ? 3 : 1);
        break;
    }
    if (label && *label) centredText(d, font, label, r, ink);
}

}  // namespace

// --- App --------------------------------------------------------------------------

void AppTakeFive::start() {
    InputMgr::getInstance().setCallback([this](InputAction a) { handleInput(a); });
    InputMgr::getInstance().setTouchCallback([this](uint16_t x, uint16_t y) { handleTouch(x, y); });
    load();
    // A real (flashing) full refresh: the menu left ghosts otherwise.
    DisplayMgr::getInstance().getDisplay().forceNextFull();
    _fullRefresh = true;
    _needsRedraw = true;
}

void AppTakeFive::stop() {
    InputMgr::getInstance().clearCallback();
    InputMgr::getInstance().clearTouchCallback();
}

void AppTakeFive::forceRedraw() {
    _fullRefresh = true;
    _needsRedraw = true;
}

void AppTakeFive::handleInput(InputAction action) {
    if (action == INPUT_BACK || action == INPUT_SELECT || action == INPUT_HOME) AppMgr::getInstance().switchTo(0);
}

void AppTakeFive::handleTouch(uint16_t x, uint16_t y) {
    if (AppHeader::hit(x, y)) {
        AppMgr::getInstance().switchTo(0);
        return;
    }
    const Layout L(SCREEN_WIDTH, SCREEN_HEIGHT);
    if (L.newGame.contains(x, y)) {
        newGame();
        return;
    }
    for (int row = 0; row < 3; ++row) {
        for (int i = 0; i < L.keysInRow(row); ++i) {
            if (!L.keyRect(row, i).contains(x, y)) continue;
            const char c = L.keyChar(row, i);
            if (c == KEY_ENTER) submit();
            else if (c == KEY_DELETE) deleteLetter();
            else typeLetter(c);
            return;
        }
    }
}

void AppTakeFive::typeLetter(char c) {
    if (_over || _typedLen >= LETTERS) return;
    _typed[_typedLen++] = c;
    _typed[_typedLen] = 0;
    _message = "";
    _needsRedraw = true;
}

void AppTakeFive::deleteLetter() {
    if (_over || _typedLen == 0) return;
    _typed[--_typedLen] = 0;
    _message = "";
    _needsRedraw = true;
}

void AppTakeFive::submit() {
    if (_over) return;
    if (_typedLen < LETTERS) {
        _message = "Five letters, please";
        _needsRedraw = true;
        return;
    }
    if (!accepted(_typed)) {
        _message = "Not in the word list";
        _needsRedraw = true;
        return;
    }
    memcpy(_guesses[_used], _typed, LETTERS + 1);
    ++_used;
    _typedLen = 0;
    _typed[0] = 0;
    char answer[6];
    answerAt(_answer, answer);
    _won = strncmp(_guesses[_used - 1], answer, LETTERS) == 0;
    _over = _won || _used == ROWS;
    if (_over) {
        saveStats(_won, _used);
        static const char* const PRAISE[ROWS] = {"Incredible!", "Brilliant!", "Excellent!", "Well done!",
                                                 "Good!", "Phew, just in time!"};
        String word = answer;
        word.toUpperCase();
        _message = _won ? String(PRAISE[_used - 1]) : "The word was " + word;
    } else {
        _message = "";
    }
    saveGame();
    _needsRedraw = true;
}

void AppTakeFive::newGame() {
    // A finished game, or one given up (counted as a loss once guessed at).
    if (!_over && _used > 0) saveStats(false, _used);
    int next = esp_random() % TakeFiveWords::ANSWER_COUNT;
    if (next == _answer) next = (next + 1) % TakeFiveWords::ANSWER_COUNT;
    _answer = next;
    _used = 0;
    _typedLen = 0;
    _typed[0] = 0;
    memset(_guesses, 0, sizeof(_guesses));
    _over = _won = false;
    _message = "New word - good luck";
    saveGame();
    DisplayMgr::getInstance().getDisplay().forceNextFull();
    _fullRefresh = true;  // clear the old board's ghosts
    _needsRedraw = true;
}

// The marks of a guess, as in the game's usual rules: exact letters first,
// then each remaining letter of the answer can mark one more as present.
void AppTakeFive::score(const char* guess, Mark* marks) const {
    char answer[6];
    answerAt(_answer, answer);
    int left[26] = {};
    for (int i = 0; i < LETTERS; ++i) {
        if (guess[i] == answer[i]) marks[i] = EXACT;
        else {
            marks[i] = ABSENT;
            ++left[answer[i] - 'a'];
        }
    }
    for (int i = 0; i < LETTERS; ++i) {
        if (marks[i] == EXACT) continue;
        int& n = left[guess[i] - 'a'];
        if (n > 0) {
            marks[i] = PRESENT;
            --n;
        }
    }
}

// A key's best mark over the guesses so far.
AppTakeFive::Mark AppTakeFive::keyMark(char c) const {
    Mark best = NONE;
    for (int g = 0; g < _used; ++g) {
        Mark marks[LETTERS];
        score(_guesses[g], marks);
        for (int i = 0; i < LETTERS; ++i)
            if (_guesses[g][i] == c && marks[i] > best) best = marks[i];
    }
    return best;
}

// --- Saved state ------------------------------------------------------------------

void AppTakeFive::load() {
    Preferences p;
    p.begin("takefive", true);
    _answer = p.getInt("answer", -1);
    String guesses = p.getString("guesses", "");
    _played = p.getUShort("played", 0);
    _wins = p.getUShort("wins", 0);
    _streak = p.getUShort("streak", 0);
    _bestStreak = p.getUShort("best", 0);
    if (p.getBytesLength("dist") == sizeof(_dist)) p.getBytes("dist", _dist, sizeof(_dist));
    p.end();

    _typedLen = 0;
    _typed[0] = 0;
    memset(_guesses, 0, sizeof(_guesses));
    _used = 0;
    if (_answer < 0 || _answer >= TakeFiveWords::ANSWER_COUNT) {
        newGame();
        _message = "Guess the five-letter word";
        return;
    }
    for (int g = 0; g < ROWS && int(guesses.length()) >= (g + 1) * LETTERS; ++g) {
        memcpy(_guesses[g], guesses.c_str() + g * LETTERS, LETTERS);
        _guesses[g][LETTERS] = 0;
        _used = g + 1;
    }
    char answer[6];
    answerAt(_answer, answer);
    _won = _used > 0 && strncmp(_guesses[_used - 1], answer, LETTERS) == 0;
    _over = _won || _used == ROWS;
    _message = _over ? "Tap New game to play again" : (_used ? "Welcome back" : "Guess the five-letter word");
}

void AppTakeFive::saveGame() {
    String guesses;
    for (int g = 0; g < _used; ++g) guesses += _guesses[g];
    Preferences p;
    p.begin("takefive", false);
    p.putInt("answer", _answer);
    p.putString("guesses", guesses);
    p.end();
}

void AppTakeFive::saveStats(bool won, int guesses) {
    ++_played;
    if (won) {
        ++_wins;
        ++_streak;
        if (_streak > _bestStreak) _bestStreak = _streak;
        if (guesses >= 1 && guesses <= ROWS) ++_dist[guesses - 1];
    } else {
        _streak = 0;
    }
    Preferences p;
    p.begin("takefive", false);
    p.putUShort("played", _played);
    p.putUShort("wins", _wins);
    p.putUShort("streak", _streak);
    p.putUShort("best", _bestStreak);
    p.putBytes("dist", _dist, sizeof(_dist));
    p.end();
}

// --- Drawing ----------------------------------------------------------------------

void AppTakeFive::draw() {
    if (!_needsRedraw) return;
    _needsRedraw = false;
    Book32Display& d = DisplayMgr::getInstance().getDisplay();
    FontMgr& fonts = FontMgr::getInstance();
    const Layout L(d.width(), d.height());
    if (_fullRefresh) d.setFullWindow();
    else d.setPartialWindow(0, 0, d.width(), d.height());
    _fullRefresh = false;

    const GFXfont* tileFont = fonts.getFontBold(40);
    const GFXfont* keyFont = fonts.getFontBold(24);
    const int small = Ui::s(FONT_SIZE_SMALL);

    d.firstPage();
    do {
        d.fillScreen(GxEPD_WHITE);
        // The header: Home, the title between the buttons, New game.
        AppHeader::draw(d, nullptr, AppHeader::HOME);
        const AppHeader::Rect home = AppHeader::button();
        const Rect& ng = L.newGame;
        const int titleX = home.x + home.w, radius = Ui::s(8);
        centredText(d, &FreeSansBold18pt7b, "TakeFive", Rect{titleX, home.y, ng.x - titleX, home.h}, GxEPD_BLACK);
        TouchFeedback::add(ng.x, ng.y, ng.w, ng.h, radius);
        if (_over) d.fillRoundRect(ng.x, ng.y, ng.w, ng.h, radius, GxEPD_BLACK);
        else {
            d.drawRoundRect(ng.x, ng.y, ng.w, ng.h, radius, GxEPD_BLACK);
            d.drawRoundRect(ng.x + 1, ng.y + 1, ng.w - 2, ng.h - 2, radius - 1, GxEPD_BLACK);
        }
        centredText(d, fonts.getFontBold(16), "New game", ng, _over ? GxEPD_WHITE : GxEPD_BLACK);
        if (_message.length()) fonts.drawTextCentered(d, _message.c_str(), L.messageY, small, GxEPD_BLACK);

        // The board: guesses with their marks, the typed row, empty rows.
        for (int row = 0; row < ROWS; ++row) {
            Mark marks[LETTERS] = {};
            if (row < _used) score(_guesses[row], marks);
            for (int col = 0; col < LETTERS; ++col) {
                char letter[2] = {0, 0};
                bool pending = false;
                if (row < _used) letter[0] = _guesses[row][col];
                else if (row == _used && col < _typedLen) {
                    letter[0] = _typed[col];
                    pending = true;
                }
                if (letter[0]) letter[0] = toupper(letter[0]);
                markedBox(d, L.tileRect(row, col), letter, row < _used ? marks[col] : NONE, pending, tileFont);
            }
        }

        // The keyboard, marked like the board.
        for (int row = 0; row < 3; ++row) {
            for (int i = 0; i < L.keysInRow(row); ++i) {
                const Rect r = L.keyRect(row, i);
                TouchFeedback::add(r.x, r.y, r.w, r.h);
                const char c = L.keyChar(row, i);
                if (c == KEY_ENTER || c == KEY_DELETE) {
                    markedBox(d, r, c == KEY_ENTER ? "Enter" : "Del", NONE, true, fonts.getFontBold(16));
                    continue;
                }
                const char label[2] = {char(toupper(c)), 0};
                markedBox(d, r, label, keyMark(c), false, keyFont);
            }
        }

        // The scores.
        const int winPct = _played ? (_wins * 100 + _played / 2) / _played : 0;
        String stats = "Played " + String(_played) + "  Won " + String(winPct) + "%  Streak " + String(_streak) +
                       " (best " + String(_bestStreak) + ")";
        fonts.drawTextCentered(d, stats.c_str(), L.statsY, small, GxEPD_BLACK);
    } while (d.nextPage());
}

#endif
