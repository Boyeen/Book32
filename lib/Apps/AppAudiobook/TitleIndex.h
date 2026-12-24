#pragma once
#include <ctype.h>
#include <stdint.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <vector>

// Sorting titles and dividing them over the A-Z bar. Plain C++, no Arduino,
// so it can be tested on a computer.
namespace TitleIndex {
constexpr int LETTERS = 27;  // 0: digits and anything else, 1-26: A-Z

// The base letter of an accented Latin-1 letter in UTF-8 (0xC3 `second`), or 0.
inline char baseLetter(uint8_t second) {
    static const char* const BASE = "aaaaaaaceeeeiiiidnooooo ouuuuy  aaaaaaaceeeeiiiidnooooo ouuuuy y";
    const char c = second >= 0x80 && second < 0xC0 ? BASE[second - 0x80] : ' ';
    return c == ' ' ? 0 : c;
}

// What a title sorts by: without leading punctuation, or a leading "The",
// "A" or "An" ("The Hobbit" is under H).
inline std::string sortKey(const char* title) {
    std::string key(title);
    auto trim = [&key] {
        size_t i = 0;
        while (i < key.size() && uint8_t(key[i]) < 0x80 && !isalnum(uint8_t(key[i]))) ++i;
        if (i < key.size()) key.erase(0, i);
    };
    trim();
    for (const char* article : {"the", "an", "a"}) {
        const size_t n = strlen(article);
        if (key.size() <= n + 1 || (key[n] != ' ' && key[n] != '_')) continue;
        bool same = true;
        for (size_t i = 0; i < n; ++i) same = same && tolower(uint8_t(key[i])) == article[i];
        // "A - Z of ..." keeps its A: a word must follow.
        if (!same || (uint8_t(key[n + 1]) < 0x80 && !isalnum(uint8_t(key[n + 1])))) continue;
        key.erase(0, n + 1);
        break;
    }
    if (key.size() > 1 && uint8_t(key[0]) == 0xC3)
        if (const char base = baseLetter(uint8_t(key[1]))) key.replace(0, 2, 1, base);
    return key;
}

inline uint8_t letterOf(const std::string& key) {
    const int c = key.empty() ? 0 : tolower(uint8_t(key[0]));
    return c >= 'a' && c <= 'z' ? uint8_t(c - 'a' + 1) : 0;
}

// Neighbouring letters shown together: first..last.
struct Group {
    uint8_t first, last;
    bool contains(uint8_t letter) const { return letter >= first && letter <= last; }
    std::string label() const {
        auto name = [](uint8_t l) { return l ? char('A' + l - 1) : '#'; };
        std::string s(1, name(first));
        if (last != first) { s += '-'; s += name(last); }
        return s;
    }
};

inline int distinctLetters(const int (&counts)[LETTERS]) {
    return int(std::count_if(counts, counts + LETTERS, [](int n) { return n > 0; }));
}

// Divides the alphabet into at most `most` groups with about as many titles
// in each (the smallest sum of squares), none of them empty.
inline std::vector<Group> divide(const int (&counts)[LETTERS], int most) {
    const int start = counts[0] ? 0 : 1;  // no '#' without such titles
    const int groups = std::min(most, distinctLetters(counts));
    std::vector<Group> result;
    if (groups < 1) return result;
    constexpr uint32_t NONE = UINT32_MAX;
    // best[g][e]: letters start..e-1 in g groups; from[g][e]: where the last begins.
    std::vector<std::vector<uint32_t>> best(groups + 1, std::vector<uint32_t>(LETTERS + 1, NONE));
    std::vector<std::vector<uint8_t>> from(groups + 1, std::vector<uint8_t>(LETTERS + 1, 0));
    best[0][start] = 0;
    for (int g = 1; g <= groups; ++g)
        for (int e = start + 1; e <= LETTERS; ++e) {
            uint32_t n = 0;
            for (int b = e - 1; b >= start; --b) {
                n += uint32_t(counts[b]);
                if (!n || best[g - 1][b] == NONE) continue;
                const uint32_t cost = best[g - 1][b] + n * n;
                if (cost < best[g][e]) { best[g][e] = cost; from[g][e] = uint8_t(b); }
            }
        }
    for (int g = groups, e = LETTERS; g > 0; --g) {
        const int b = from[g][e];
        result.push_back({uint8_t(b), uint8_t(e - 1)});
        e = b;
    }
    std::reverse(result.begin(), result.end());
    return result;
}
}  // namespace TitleIndex
