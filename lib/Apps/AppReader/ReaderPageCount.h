#pragma once

#include <Arduino.h>
#include <vector>

// Where every page of a book starts at the present text size, section by
// section: the page number of any place, and the pages in all. AppReader
// counts them while a page is being read; the result is kept on the card
// (one text size a book). Until then a page has no number: estimates were off
// by hundreds of pages in some books.
class ReaderPageCount {
public:
    void begin(const String& bookPath, uint32_t bookFingerprint, uint32_t layoutKey, int sections);
    void clear();
    void save();  // when something was counted since the last time
    static String pathFor(const String& bookPath);

    bool complete() const { return !_sections.empty() && _counted == _sections.size(); }
    bool counted(int section) const {
        return section >= 0 && section < static_cast<int>(_sections.size()) && _sections[section].counted;
    }
    void setSection(int section, std::vector<uint32_t> starts);
    // The section to count next, for a reader in `current`: that one, those
    // before it (its page numbers are then right), the rest. -1: none left.
    int nextSection(int current) const;

    int total() const;  // once complete
    // The page a place is on. False: not known (the sections up to it are not
    // all counted).
    bool pageAt(int section, uint32_t offset, int& page) const;

private:
    struct Section {
        bool counted = false;
        std::vector<uint32_t> starts;  // visible offsets
    };
    std::vector<Section> _sections;
    size_t _counted = 0;
    String _path;
    uint32_t _fingerprint = 0, _layoutKey = 0;
    bool _dirty = false;

    static int pagesBefore(const std::vector<uint32_t>& starts, uint32_t offset);
    bool load();
};
