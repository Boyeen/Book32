#include "ReaderPageCount.h"
#include "Book32FS.h"
#include <algorithm>

namespace {

const char* COUNT_DIR = "/.chapters";  // with the chapter lists
constexpr uint32_t COUNT_MAGIC = 0x4E323342;  // B32N
constexpr uint32_t COUNT_VERSION = 1;
constexpr uint32_t NOT_COUNTED = 0xFFFFFFFF;
constexpr uint32_t MAX_WORDS = 200000;  // a damaged file asks for no more

}  // namespace

// The file is 32-bit words: magic, version, fingerprint, layout key, number of
// words after these five, then for each section its page count and the starts.
String ReaderPageCount::pathFor(const String& bookPath) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < bookPath.length(); i++) {
        hash ^= static_cast<uint8_t>(bookPath[i]);
        hash *= 16777619u;
    }
    char name[24];
    snprintf(name, sizeof(name), "/%08lx.pages", static_cast<unsigned long>(hash));
    return String(COUNT_DIR) + name;
}

void ReaderPageCount::begin(const String& bookPath, uint32_t bookFingerprint, uint32_t layoutKey, int sections) {
    clear();
    _path = pathFor(bookPath);
    _fingerprint = bookFingerprint;
    _layoutKey = layoutKey;
    _sections.resize(sections);
    if (!load()) {
        _sections.assign(sections, Section());
        _counted = 0;
    }
}

void ReaderPageCount::clear() {
    _sections.clear();
    _counted = 0;
    _path = "";
    _dirty = false;
}

bool ReaderPageCount::load() {
    if (!EbookFS.exists(_path)) return false;
    File file = EbookFS.open(_path, FILE_READ);
    uint32_t head[5] = {};
    if (!file || file.read(reinterpret_cast<uint8_t*>(head), sizeof(head)) != sizeof(head) || head[0] != COUNT_MAGIC ||
        head[1] != COUNT_VERSION || head[2] != _fingerprint || head[3] != _layoutKey || head[4] > MAX_WORDS) {
        if (file) file.close();
        return false;
    }
    std::vector<uint32_t> words(head[4]);
    const size_t bytes = words.size() * sizeof(uint32_t);
    const bool whole = file.read(reinterpret_cast<uint8_t*>(words.data()), bytes) == bytes;
    file.close();
    if (!whole) return false;
    size_t at = 0;
    for (Section& section : _sections) {
        if (at >= words.size()) return false;
        const uint32_t pages = words[at++];
        if (pages == NOT_COUNTED) continue;
        if (pages > words.size() - at) return false;
        section.starts.assign(words.begin() + at, words.begin() + at + pages);
        section.counted = true;
        ++_counted;
        at += pages;
    }
    return at == words.size();
}

void ReaderPageCount::save() {
    if (!_dirty || _path.length() == 0) return;
    _dirty = false;
    std::vector<uint32_t> words = {COUNT_MAGIC, COUNT_VERSION, _fingerprint, _layoutKey, 0};
    for (const Section& section : _sections) {
        words.push_back(section.counted ? static_cast<uint32_t>(section.starts.size()) : NOT_COUNTED);
        words.insert(words.end(), section.starts.begin(), section.starts.end());
    }
    words[4] = words.size() - 5;
    if (!EbookFS.exists(COUNT_DIR)) EbookFS.mkdir(COUNT_DIR);
    File file = EbookFS.open(_path, FILE_WRITE);
    if (!file) return;
    file.write(reinterpret_cast<const uint8_t*>(words.data()), words.size() * sizeof(uint32_t));
    file.close();
}

void ReaderPageCount::setSection(int section, std::vector<uint32_t> starts) {
    if (section < 0 || section >= static_cast<int>(_sections.size())) return;
    if (!_sections[section].counted) ++_counted;
    _sections[section].counted = true;
    _sections[section].starts = std::move(starts);
    _dirty = true;
}

int ReaderPageCount::nextSection(int current) const {
    const int count = static_cast<int>(_sections.size());
    if (current >= 0 && current < count && !_sections[current].counted) return current;
    for (int i = 0; i < count; ++i)
        if (!_sections[i].counted) return i;
    return -1;
}

int ReaderPageCount::total() const {
    size_t pages = 0;
    for (const Section& section : _sections) pages += section.starts.size();
    return static_cast<int>(pages);
}

// A page that starts between two of these is on the first of them.
int ReaderPageCount::pagesBefore(const std::vector<uint32_t>& starts, uint32_t offset) {
    const int at = std::upper_bound(starts.begin(), starts.end(), offset) - starts.begin();
    return std::max(0, at - 1);
}

bool ReaderPageCount::pageAt(int section, uint32_t offset, int& page) const {
    if (!counted(section)) return false;
    int before = 0;
    for (int i = 0; i < section; ++i) {
        if (!_sections[i].counted) return false;
        before += static_cast<int>(_sections[i].starts.size());
    }
    page = before + pagesBefore(_sections[section].starts, offset) + 1;
    return true;
}
