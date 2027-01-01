#include "TextRenderer.h"
#include "ReaderFonts.h"
#include "ReaderFontSize.h"

// Unicode code points for Windows-1252 bytes 0x80-0x9F (0 = undefined).
static const uint16_t CP1252_HIGH[32] = {
    0x20AC, 0,      0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0,      0x017D, 0,
    0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0,      0x017E, 0x0178
};

// Reads one UTF-8 code point and returns the Windows-1252 byte the 8-bit
// GFX fonts are indexed by, or 0 when the font has nothing to draw for it.
static uint8_t nextFontByte(const char* text, int& pos, int end) {
    uint8_t lead = static_cast<uint8_t>(text[pos++]);
    if (lead < 0x80) return lead;
    int extra = (lead & 0xE0) == 0xC0 ? 1 : (lead & 0xF0) == 0xE0 ? 2 : (lead & 0xF8) == 0xF0 ? 3 : 0;
    uint32_t codepoint = lead & (0x3F >> extra);
    if (extra == 0) return 0;
    for (int i = 0; i < extra; i++) {
        if (pos >= end || (static_cast<uint8_t>(text[pos]) & 0xC0) != 0x80) return 0;
        codepoint = (codepoint << 6) | (static_cast<uint8_t>(text[pos++]) & 0x3F);
    }
    if (codepoint == 0xAD) return 0;  // Soft hyphen is a hint, never drawn
    if (codepoint >= 0xA0 && codepoint <= 0xFF) return static_cast<uint8_t>(codepoint);
    for (int i = 0; i < 32; i++) {
        if (CP1252_HIGH[i] == codepoint) return static_cast<uint8_t>(0x80 + i);
    }
    return 0;
}

// The same, as the bytes to draw: FreeSans has no curly quotes, long dashes or
// ellipsis (`last`: a font's last character), so it gets plain ones.
struct FontBytes {
    uint8_t count;
    char bytes[3];
};
static FontBytes nextFontBytes(const char* text, int& pos, int end, int last) {
    const uint8_t c = nextFontByte(text, pos, end);
    if (!c) return {0, {}};
    if (c > last) {
        switch (c) {
            case 0x82: case 0x91: case 0x92: return {1, {'\''}};
            case 0x84: case 0x93: case 0x94: return {1, {'"'}};
            case 0x85: return {3, {'.', '.', '.'}};
            case 0x96: return {1, {'-'}};
            case 0x97: return {2, {'-', '-'}};
        }
    }
    return {1, {static_cast<char>(c)}};
}

static String toFontText(const char* text, int start, int end, int last = 255) {
    String encoded;
    encoded.reserve(end - start);
    for (int pos = start; pos < end;) {
        const FontBytes next = nextFontBytes(text, pos, end, last);
        for (int i = 0; i < next.count; i++) encoded += next.bytes[i];
    }
    return encoded;
}

static bool startsWith(const char* text, const char* mark) { return strncmp(text, mark, strlen(mark)) == 0; }

// A line may break after a long dash ("balloon!\u2014My"), but not before a mark
// that closes what the dash is in.
static bool breaksAfterDash(const char* text, int dashEnd, const char* next) {
    if (dashEnd < 3 || !startsWith(text + dashEnd - 3, "\xE2\x80\x94") || !*next) return false;
    if (strchr("\"').,;:!?]", *next)) return false;
    for (const char* mark : {"\xE2\x80\x9D", "\xE2\x80\x99", "\xE2\x80\xA6", "\xE2\x80\x94"})
        if (startsWith(next, mark)) return false;
    return true;
}

// Where the piece of text that stays on one line ends: at a space, or after a
// long dash.
static int pieceEnd(const char* text, int start, int length) {
    int end = start;
    while (end < length && !isspace((unsigned char)text[end])) {
        end++;
        if (end < length && end - start >= 3 && breaksAfterDash(text, end, text + end)) break;
    }
    return end;
}

namespace {
constexpr size_t MAX_DECODED_IMAGES = 6;
// Smaller ones (chapter ornaments) decode too fast to announce.
constexpr int64_t SLOW_PICTURE_PIXELS = 300000;
}  // namespace

TextRenderer::TextRenderer(int width, int height, int fontPx, bool useOpenSans) {
    _width = width;
    _height = height;
    _fontSize = ReaderFontSize::clampPx(fontPx);
    _useOpenSans = useOpenSans;
    _fontLoaded = true;
    _cachedPage = -1;
    _lastGFXFont = nullptr;
    memset(_gfxCharWidths, 0, sizeof(_gfxCharWidths));
    calculateDimensions();
}

void TextRenderer::setFontFamily(bool useOpenSans) {
    if (_useOpenSans == useOpenSans) return;
    _useOpenSans = useOpenSans;
    _lastGFXFont = nullptr;
    clearCache();
    calculateDimensions();
}

void TextRenderer::fontsChanged() {
    // Rebuilt fonts can land at the old addresses: forget the cached widths.
    _lastGFXFont = nullptr;
    memset(_gfxCharWidths, 0, sizeof(_gfxCharWidths));
    clearCache();
    calculateDimensions();
}

void TextRenderer::setJustify(bool justify) {
    if (_justify == justify) return;
    _justify = justify;
    clearCache();  // the cached page was drawn with the old spacing
}

bool TextRenderer::loadFont(const uint8_t* data, size_t size) {
    return true;
}

void TextRenderer::setFontSize(int size) {
    int normalized = ReaderFontSize::clampPx(size);
    if (normalized == _fontSize) return;
    _fontSize = normalized;
    // Force width cache + pagination to be recomputed for the new font.
    _lastGFXFont = nullptr;
    clearCache();
    calculateDimensions();
}

void TextRenderer::calculateDimensions() {
    int lh = 0;
    getGFXFont(STYLE_NORMAL, lh);
    _lineHeight = lh > 0 ? lh : 24;
    _linesPerPage = (_height - 70) / _lineHeight;
}

void TextRenderer::clearCache() {
    _lineCache.clear();
    _renderedImages.clear();
    // Decoded pictures outlive the page (one may be ready for the next); failed
    // ones get another try.
    for (size_t i = _decodedImages.size(); i-- > 0;)
        if (!_decodedImages[i].bitmap) _decodedImages.erase(_decodedImages.begin() + i);
    _cachedPage = -1;
    _hasCachedResult = false;
}

void TextRenderer::imageDimensions(const ImageNode& image, int maxWidth, int maxHeight,
                                   int& width, int& height) const {
    int sourceWidth = max(1, image.sourceWidth);
    int sourceHeight = max(1, image.sourceHeight);
    int requestedWidth = image.widthPercent > 0
                             ? max(1, (maxWidth * image.widthPercent) / 100)
                             : image.requestedWidth;
    int requestedHeight = image.heightPercent > 0
                              ? max(1, (maxHeight * image.heightPercent) / 100)
                              : image.requestedHeight;

    if (requestedWidth > 0 && requestedHeight > 0) {
        width = requestedWidth;
        height = requestedHeight;
    } else if (requestedWidth > 0) {
        width = requestedWidth;
        height = max(1, static_cast<int>((static_cast<int64_t>(sourceHeight) * width) / sourceWidth));
    } else if (requestedHeight > 0) {
        height = requestedHeight;
        width = max(1, static_cast<int>((static_cast<int64_t>(sourceWidth) * height) / sourceHeight));
    } else {
        width = sourceWidth;
        height = sourceHeight;
    }

    if (width > maxWidth) {
        height = static_cast<int>((static_cast<int64_t>(height) * maxWidth) / width);
        width = maxWidth;
    }
    if (height > maxHeight) {
        width = static_cast<int>((static_cast<int64_t>(width) * maxHeight) / height);
        height = maxHeight;
    }
    width = max(1, width);
    height = max(1, height);
}

const DecodedImageCacheEntry* TextRenderer::findDecoded(const RenderedImage& image) const {
    for (const auto& cached : _decodedImages)
        if (cached.href == image.href && cached.maxWidth == image.width && cached.maxHeight == image.height) return &cached;
    return nullptr;
}

std::shared_ptr<EpubBitmap> TextRenderer::decodePicture(const RenderedImage& image) {
    if (!_imageSource) return nullptr;
    std::shared_ptr<EpubBitmap> decoded(new (std::nothrow) EpubBitmap());
    if (!decoded || !_imageSource->decodeImage(image.href, image.width, image.height, *decoded)) decoded = nullptr;
    // One bit a pixel: a full page is under 100 KB of PSRAM. A failed one is
    // kept as such until the page is turned.
    if (_decodedImages.size() >= MAX_DECODED_IMAGES) _decodedImages.erase(_decodedImages.begin());
    _decodedImages.push_back({image.href, image.width, image.height, decoded});
    return decoded;
}

float TextRenderer::pictureShare() const {
    int64_t area = 0;
    for (const auto& image : _renderedImages) area += static_cast<int64_t>(image.width) * image.height;
    return static_cast<float>(area) / (static_cast<float>(_width) * _height);
}

const RenderedImage* TextRenderer::pictureAt(int x, int y) const {
    constexpr int TINY = 100;
    for (const auto& image : _renderedImages)
        if (image.width >= TINY && image.height >= TINY && x >= image.x && x < image.x + image.width &&
            y >= image.y && y < image.y + image.height)
            return &image;
    return nullptr;
}

bool TextRenderer::slowPicturesPending() const {
    int64_t pixels = 0;
    for (const auto& image : _renderedImages)
        if (!findDecoded(image)) pixels += image.sourcePixels;
    return pixels >= SLOW_PICTURE_PIXELS;
}

bool TextRenderer::preparePicture(Book32Display& display, const std::vector<ContentNode>& content,
                                  int startNode, int startOffset) {
    std::vector<RenderedLine> lines = std::move(_lineCache);
    std::vector<RenderedImage> images = std::move(_renderedImages);
    const int page = _cachedPage;
    const RenderResult result = _cachedResult;
    const bool hasResult = _hasCachedResult;
    renderRichPageDynamic(display, content, startNode, startOffset, -2, 0, false);
    const std::vector<RenderedImage> upcoming = std::move(_renderedImages);
    _lineCache = std::move(lines);
    _renderedImages = std::move(images);
    _cachedPage = page;
    _cachedResult = result;
    _hasCachedResult = hasResult;
    // More than are kept would only push each other out.
    for (size_t i = 0; i < upcoming.size() && i < MAX_DECODED_IMAGES; ++i) {
        if (findDecoded(upcoming[i])) continue;
        decodePicture(upcoming[i]);
        return true;
    }
    return false;
}

void TextRenderer::drawImage(Book32Display& display, const RenderedImage& image) {
    const DecodedImageCacheEntry* cached = findDecoded(image);
    const std::shared_ptr<EpubBitmap> bitmap = cached ? cached->bitmap : decodePicture(image);

    if (bitmap && bitmap->valid()) {
        int drawX = image.x + (image.width - bitmap->width) / 2;
        int drawY = image.y + (image.height - bitmap->height) / 2;
        bitmap->draw(display, drawX, drawY);
        return;
    }

    display.drawRect(image.x, image.y, image.width, image.height, GxEPD_BLACK);
    display.drawLine(image.x, image.y, image.x + image.width - 1, image.y + image.height - 1, GxEPD_BLACK);
    display.drawLine(image.x + image.width - 1, image.y, image.x, image.y + image.height - 1, GxEPD_BLACK);
}

const GFXfont* TextRenderer::getGFXFont(TextStyle style, int& lineHeight) {
    // Body font follows the user-selected size. Headers step up from the body
    // size (and are always >= body) so the hierarchy holds at every size; the
    // floors keep chapter titles prominent over small body text.
    const int body = _fontSize;
    const int top = max(body, ReaderFontSize::MAX_PX);
    int px = body;
    bool bold = true;
    const bool italic = style == STYLE_ITALIC || style == STYLE_BOLD_ITALIC;
    switch (style) {
        case STYLE_HEADER1: px = min(top, max(47, (body * 135 + 50) / 100)); break;
        case STYLE_HEADER2: px = min(top, max(35, (body * 120 + 50) / 100)); break;
        case STYLE_HEADER3: px = min(top, max(24, (body * 110 + 50) / 100)); break;
        case STYLE_HEADER4: break;
        case STYLE_BOLD:
        case STYLE_BOLD_ITALIC: break;
        default:            bold = false; break;
    }
    const GFXfont* font = ReaderFonts::get(_useOpenSans, bold, italic, px);

    // Line height = the font's own advance plus a little leading. Deriving it
    // from the font keeps vertical spacing, word-wrap and page breaks correct
    // for any size instead of relying on hand-tuned constants.
    lineHeight = font->yAdvance + 2;
    return font;
}

int TextRenderer::joinedWidth(const std::vector<ContentNode>& content, int node) {
    int width = 0;
    for (size_t i = node + 1; i < content.size() && content[i].type == CONTENT_TEXT && content[i].textNode.joined; ++i) {
        const RichTextNode& next = content[i].textNode;
        const String& before = content[i - 1].textNode.text;
        if (breaksAfterDash(before.c_str(), before.length(), next.text.c_str())) break;
        int unused;
        const GFXfont* font = getGFXFont(next.style, unused);
        const char* text = next.text.c_str();
        const int length = next.text.length();
        const int end = pieceEnd(text, 0, length);
        for (int k = 0; k < end;) {
            const FontBytes bytes = nextFontBytes(text, k, end, font->last);
            for (int b = 0; b < bytes.count; b++) {
                const uint8_t c = bytes.bytes[b];
                if (c >= 32 && c >= font->first && c <= font->last) width += font->glyph[c - font->first].xAdvance;
            }
        }
        if (end < length) break;
    }
    return width;
}

// Text runs from x = 35 to the same distance from the right edge.
static const int TEXT_MARGIN = 35;

void TextRenderer::flushLine(Book32Display& display, bool wrapped, bool draw) {
    if (_pendingLine.empty()) return;
    const int count = static_cast<int>(_pendingLine.size());
    const int lineStart = _pendingLine.front().x;
    const int lineEnd = _pendingLine.back().x + _pendingLine.back().width;

    int shift = 0;
    if (_pendingLine.front().centered) shift = (_width - (lineEnd - lineStart)) / 2 - lineStart;

    // Spread what is left of the line over its gaps. Only lines that wrapped:
    // a paragraph's last line and one before a forced break stay as they are.
    int extra = 0, gaps = 0;
    for (int i = 1; i < count; i++) gaps += !_pendingLine[i].joined;
    if (wrapped && _justify && gaps > 0) {
        bool justifiable = true;
        for (const LineWord& word : _pendingLine) {
            if (!word.justify || word.centered) { justifiable = false; break; }
        }
        if (justifiable) extra = max(0, (_width - TEXT_MARGIN) - lineEnd);
    }

    int lastStyle = -1, gap = 0;
    for (int i = 0; i < count; i++) {
        LineWord& word = _pendingLine[i];
        if (i > 0 && !word.joined) gap++;
        const int x = word.x + shift + (extra > 0 ? (extra * gap) / gaps : 0);
        if (draw) {
            if (word.style != lastStyle) {
                int unused;
                display.setFont(getGFXFont(static_cast<TextStyle>(word.style), unused));
                lastStyle = word.style;
            }
            display.setCursor(x, _pendingY);
            display.print(word.text);
        }
        _lineCache.push_back({x, _pendingY, word.style, false, std::move(word.text)});
    }
    _pendingLine.clear();
}

RenderResult TextRenderer::renderRichPageDynamic(Book32Display& display, const std::vector<ContentNode>& content, 
                                                 int startNode, int startOffset, int pageNum, int pageNumForDisplay, bool draw) {
    if (draw) {
        display.setTextColor(GxEPD_BLACK);
    }

    if (draw && _cachedPage == pageNum && !_lineCache.empty() && _hasCachedResult) {
        for (const auto& line : _lineCache) {
            int unused;
            display.setFont(getGFXFont((TextStyle)line.fontSize, unused)); 
            display.setCursor(line.x, line.y);
            display.print(line.text);
        }
        for (const auto& image : _renderedImages) drawImage(display, image);
        // Page number drawing moved to AppReader for consistency
        return _cachedResult;
    }

    _lineCache.clear();
    _renderedImages.clear();
    _pendingLine.clear();
    _cachedPage = pageNum;

    int y = 40; 
    int maxY = _height - 40;
    RenderResult result = {0, 0, false, startNode, startOffset};
    int currentNode = startNode;
    int currentOffset = startOffset;
    
    int line_width = 0;
    int x_margin = TEXT_MARGIN;
    int currentX = x_margin;

    while (currentNode < (int)content.size() && y < maxY) {
        auto& node = content[currentNode];
        if (node.type == CONTENT_TEXT) {
            int nodeLineHeight = 0;
            const GFXfont* font = getGFXFont(node.textNode.style, nodeLineHeight);
            display.setFont(font);
            
            if (font != _lastGFXFont || _lastFontGeneration != ReaderFonts::generation()) {
                for (int c = 0; c < 256; c++) {
                    if (c >= 32 && c >= font->first && c <= font->last) {
                        _gfxCharWidths[c] = font->glyph[c - font->first].xAdvance;
                    } else {
                        _gfxCharWidths[c] = 0;
                    }
                }
                _lastGFXFont = font;
                _lastFontGeneration = ReaderFonts::generation();
            }

            const TextStyle style = node.textNode.style;
            const bool centered = style == STYLE_HEADER1 || style == STYLE_HEADER2;
            const bool justifiable = style != STYLE_HEADER1 && style != STYLE_HEADER2 &&
                                     style != STYLE_HEADER3 && style != STYLE_HEADER4 &&
                                     node.textNode.align != ALIGN_CENTER &&
                                     node.textNode.align != ALIGN_RIGHT;
            auto addWord = [&](String text, int x, int width, bool joined = false) {
                if (_pendingLine.empty()) _pendingY = y;
                _pendingLine.push_back({std::move(text), x, width, static_cast<int16_t>(style),
                                        justifiable, centered, joined});
            };

            if (node.textNode.isBlockStart && currentOffset == 0) {
                flushLine(display, false, draw);  // the paragraph before ends here
                if (line_width > 0) { y += nodeLineHeight; line_width = 0; }
                currentX = x_margin + node.textNode.indent;
                
                // Add extra spacing before headers
                if (node.textNode.style == STYLE_HEADER1) {
                    y += 30; // Big gap before chapter title
                    currentX = 0; // Will be centered below
                } else if (node.textNode.style == STYLE_HEADER2) {
                    y += 20;
                    currentX = 0; // Centered
                } else if (node.textNode.style == STYLE_HEADER3) {
                    y += 12;
                }
            }

            const char* text = node.textNode.text.c_str();
            int textLen = node.textNode.text.length();
            int pos = currentOffset;

            while (pos < textLen && y < maxY) {
                int line_chars = 0;
                int segment_width = 0;
                
                if (node.textNode.isListItem && pos == currentOffset) {
                    addWord("-", currentX + line_width, _gfxCharWidths['-']);
                    segment_width = _gfxCharWidths['-'] + _gfxCharWidths[' '];
                }

                while (pos + line_chars < textLen) {
                    int wordStart = pos + line_chars;
                    while (wordStart < textLen && isspace((unsigned char)text[wordStart])) wordStart++;
                    if (wordStart >= textLen) { line_chars = textLen - pos; break; }

                    const int wordEnd = pieceEnd(text, wordStart, textLen);
                    
                    int wordWidth = 0;
                    for (int k = wordStart; k < wordEnd;) {
                        const FontBytes bytes = nextFontBytes(text, k, wordEnd, font->last);
                        for (int b = 0; b < bytes.count; b++)
                            wordWidth += _gfxCharWidths[static_cast<uint8_t>(bytes.bytes[b])];
                    }

                    // The rest of a word begun in another style ("Hamlet" in
                    // italics, then a comma) stays with it; the whole word
                    // was measured when its first part was placed.
                    bool joined = wordStart == 0 && node.textNode.joined && line_width > 0;
                    // What follows a long dash has no space before it either,
                    // but may go to the next line.
                    bool afterDash = wordStart > 0 && !isspace((unsigned char)text[wordStart - 1]) &&
                                     line_width + segment_width > 0;
                    if (joined) {
                        const String& before = content[currentNode - 1].textNode.text;
                        afterDash = breaksAfterDash(before.c_str(), before.length(), text);
                        joined = !afterDash;
                    }
                    int spaceWidth = (line_width + segment_width > 0 && !joined && !afterDash) ? _gfxCharWidths[' '] : 0;
                    const int fitWidth = wordWidth + (wordEnd == textLen && !joined ? joinedWidth(content, currentNode) : 0);
                    int usableWidth = _width - x_margin;

                    if (!joined && currentX + line_width + segment_width + spaceWidth + fitWidth > usableWidth && (line_width + segment_width) > 0) {
                        // Word doesn't fit on this line
                        if (y + nodeLineHeight > maxY) {
                            flushLine(display, true, draw);

                            int nextOffset = pos + line_chars;
                            result.pageFull = true;
                            result.charsConsumedInLastNode = nextOffset;
                            result.nextNodeIndex = currentNode;
                            result.nextCharOffset = nextOffset;
                            _cachedResult = result;
                            _hasCachedResult = true;
                            return result;
                        }
                        
                        // The line is full: draw it and start the next
                        flushLine(display, true, draw);
                        
                        y += nodeLineHeight;
                        line_width = 0;
                        currentX = x_margin;
                        segment_width = 0;
                        
                        // Retest the word on the new line
                        spaceWidth = 0; 
                        afterDash = false;
                    }

                    if (segment_width > 0 || line_width > 0) {
                        segment_width += spaceWidth;
                    }
                    addWord(toFontText(text, wordStart, wordEnd, font->last), currentX + line_width + segment_width, wordWidth,
                            joined || afterDash);
                    segment_width += wordWidth;
                    line_chars = wordEnd - pos;
                }

                // The line may go on in the next node (bold or italic text).
                line_width += segment_width;
                
                pos += line_chars;
                if (pos < textLen) {
                    // We filled the line but the node has more text
                    flushLine(display, true, draw);
                    y += nodeLineHeight;
                    line_width = 0;
                    currentX = x_margin;
                }
                yield();
            }
            
            // CRITICAL: Check if we exited the text loop because page is full but text remains
            if (pos < textLen && y >= maxY) {
                // Page full but this node has more text - return position in this node
                flushLine(display, false, draw);
                result.pageFull = true;
                result.charsConsumedInLastNode = pos;
                result.nextNodeIndex = currentNode;
                result.nextCharOffset = pos;
                // nodesConsumed is the count of COMPLETED nodes before this one
                _cachedResult = result;
                _hasCachedResult = true;
                return result;
            }
            
            if (node.textNode.isBlockStart && currentNode < (int)content.size() - 1 &&
                content[currentNode + 1].type == CONTENT_TEXT &&
                content[currentNode + 1].textNode.isBlockStart) {
                y += 8; // Paragraph gap
            }
            // Add extra spacing after headers
            if (node.textNode.style == STYLE_HEADER1) {
                y += 25; // Extra gap after chapter title
            } else if (node.textNode.style == STYLE_HEADER2) {
                y += 15;
            } else if (node.textNode.style == STYLE_HEADER3) {
                y += 10;
            }
        } else if (node.type == CONTENT_IMAGE) {
            flushLine(display, false, draw);
            if (line_width > 0) {
                y += _lineHeight;
                line_width = 0;
                currentX = x_margin;
            }

            const int horizontalMargin = 35;
            const int imagePadding = 10;
            const int maximumImageWidth = _width - horizontalMargin * 2;
            const int maximumImageHeight = maxY - 40 - imagePadding * 2;
            int imageWidth = 0;
            int imageHeight = 0;
            imageDimensions(node.imageNode, maximumImageWidth, maximumImageHeight, imageWidth, imageHeight);
            int requiredHeight = imageHeight + imagePadding * 2;

            if (y > 40 && y + requiredHeight > maxY) {
                result.pageFull = true;
                result.nextNodeIndex = currentNode;
                result.nextCharOffset = 0;
                _cachedResult = result;
                _hasCachedResult = true;
                return result;
            }

            RenderedImage rendered = {
                node.imageNode.href,
                node.imageNode.alt,
                (_width - imageWidth) / 2,
                y + imagePadding,
                imageWidth,
                imageHeight,
                static_cast<int32_t>(node.imageNode.sourceWidth) * node.imageNode.sourceHeight
            };
            _renderedImages.push_back(rendered);
            if (draw) drawImage(display, rendered);
            // y is the next line's baseline: leave room above it for the
            // letters, or the line is drawn over the image's bottom edge
            // (a cover over "Dear Reader", a chapter ornament's dark band
            // through the first line).
            y += requiredHeight + (_lineHeight * 3) / 4;
            currentX = x_margin;
        }
        currentNode++;
        currentOffset = 0;
        result.nodesConsumed++;
        result.nextNodeIndex = currentNode;
        result.nextCharOffset = currentOffset;
    }

    flushLine(display, false, draw);  // the page's last line ends a paragraph

    // CRITICAL: Check if we stopped because the page is full but there's more content
    // This happens when y >= maxY but we haven't processed all nodes
    if (currentNode < (int)content.size()) {
        // There's still more content to display
        result.pageFull = true;
        result.charsConsumedInLastNode = currentOffset; // Position in current node
        result.nextNodeIndex = currentNode;
        result.nextCharOffset = currentOffset;
        // nodesConsumed already reflects completed nodes
    }
    // If currentNode >= content.size(), all content was displayed -> pageFull stays false (true end of chapter)

    // Page number drawing moved to AppReader for consistency
    _cachedResult = result;
    _hasCachedResult = true;
    return result;
}

std::vector<String> TextRenderer::wrapText(const String& text) { return std::vector<String>(); }
std::vector<String> TextRenderer::paginate(const String& text) { return std::vector<String>(); }
void TextRenderer::renderPage(Book32Display& display, const String& pageText, int pageNum, int totalPages) {}
std::vector<String> TextRenderer::paginateRich(std::vector<ContentNode>& content) { return std::vector<String>(); }
void TextRenderer::renderRichPage(Book32Display& display, const String& pageData, int pageNum, int totalPages) {}
void TextRenderer::renderTextNode(Book32Display& display, RichTextNode& node, int& y, int maxY) {}
void TextRenderer::renderTable(Book32Display& display, Table& table, int& y, int maxY) {}
