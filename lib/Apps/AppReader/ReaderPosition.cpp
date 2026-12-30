#include "ReaderPosition.h"

namespace {

// Saved places count a long dash as the " -- " it was once turned into (at
// either end of a text: without the space there), a short one as " - " and an
// ellipsis as "...": places saved by an older version still hold.
uint32_t charactersAt(const String& text, int i) {
    const char* at = text.c_str() + i;
    if (at[0] != '\xE2' || at[1] != '\x80') return 1;
    if (at[2] == '\xA6') return 3;
    if (at[2] != '\x94' && at[2] != '\x93') return 1;
    return (at[2] == '\x94' ? 4 : 3) - (i == 0 ? 1 : 0) - (i + 3 == static_cast<int>(text.length()) ? 1 : 0);
}

uint32_t countCodepoints(const String& text, int byteLimit = -1) {
    int limit = byteLimit < 0 ? static_cast<int>(text.length()) : min(byteLimit, static_cast<int>(text.length()));
    uint32_t count = 0;
    for (int i = 0; i < limit; i++) {
        if ((static_cast<uint8_t>(text[i]) & 0xC0) != 0x80) count += charactersAt(text, i);
    }
    return count;
}

int byteOffsetForCodepoints(const String& text, uint32_t codepoints) {
    if (codepoints == 0) return 0;
    uint32_t seen = 0;
    for (int i = 0; i < static_cast<int>(text.length()); i++) {
        if ((static_cast<uint8_t>(text[i]) & 0xC0) != 0x80) {
            seen += charactersAt(text, i);
            if (seen > codepoints) return i;
        }
    }
    return text.length();
}

}  // namespace

namespace ReaderPosition {

uint32_t toVisibleOffset(const std::vector<ContentNode>& content, const PagePointer& pointer) {
    uint32_t offset = 0;
    bool sawContent = false;
    for (int i = 0; i < static_cast<int>(content.size()); i++) {
        const ContentNode& node = content[i];
        if (node.type == CONTENT_IMAGE) {
            if (i == pointer.nodeIndex) return offset;
            offset++;
            sawContent = true;
            continue;
        }
        if (node.type != CONTENT_TEXT) continue;

        if (node.textNode.isBlockStart && sawContent) offset++;
        if (i == pointer.nodeIndex) {
            return offset + countCodepoints(node.textNode.text, max(0, pointer.charOffset));
        }

        offset += countCodepoints(node.textNode.text);
        if (node.textNode.text.length() > 0) sawContent = true;
    }
    return offset;
}

PagePointer fromVisibleOffset(const std::vector<ContentNode>& content, uint32_t visibleOffset) {
    uint32_t cursor = 0;
    bool sawContent = false;
    PagePointer previousEnd = {0, 0};
    for (int i = 0; i < static_cast<int>(content.size()); i++) {
        const ContentNode& node = content[i];
        if (node.type == CONTENT_IMAGE) {
            if (visibleOffset <= cursor) return {i, 0};
            cursor++;
            previousEnd = {i + 1, 0};
            sawContent = true;
            if (visibleOffset <= cursor) return previousEnd;
            continue;
        }
        if (node.type != CONTENT_TEXT) continue;

        if (node.textNode.isBlockStart && sawContent) {
            if (visibleOffset <= cursor) return previousEnd;
            cursor++;
        }
        if (visibleOffset <= cursor) return {i, 0};

        uint32_t length = countCodepoints(node.textNode.text);
        if (visibleOffset <= cursor + length) {
            return {i, byteOffsetForCodepoints(node.textNode.text, visibleOffset - cursor)};
        }
        cursor += length;
        if (length > 0) sawContent = true;
        previousEnd = {i, static_cast<int>(node.textNode.text.length())};
    }
    return {static_cast<int>(content.size()), 0};
}

uint32_t totalVisibleLength(const std::vector<ContentNode>& content) {
    return toVisibleOffset(content, {static_cast<int>(content.size()), 0});
}

}  // namespace ReaderPosition
