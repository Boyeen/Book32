#ifndef TEXT_RENDERER_H
#define TEXT_RENDERER_H

#include <Arduino.h>
#include <vector>
#include <memory>
#include <Adafruit_GFX.h>
#include "DisplayMgr.h"
#include "EpubLoader.h"
#include "ReaderPosition.h"

struct RenderResult {
    int nodesConsumed;
    int charsConsumedInLastNode;
    bool pageFull;
    int nextNodeIndex;
    int nextCharOffset;
};

struct RenderedLine {
    int x, y, fontSize;
    bool isBold;
    String text;
};

struct RenderedImage {
    String href;
    String alt;
    int x, y, width, height;
    int32_t sourcePixels;
};

struct DecodedImageCacheEntry {
    String href;
    int maxWidth, maxHeight;
    std::shared_ptr<EpubBitmap> bitmap;
};

class TextRenderer {
public:
    // `fontPx` is the body text's em size in pixels (ReaderFontSize).
    TextRenderer(int width, int height, int fontPx = 18, bool useOpenSans = false);
    
    bool loadFont(const uint8_t* data, size_t size);
    // Body text size in pixels (18-80). Open Sans is drawn at exactly this
    // size; FreeSans uses the nearest of its three built-in sizes.
    // Invalidates caches so word-wrap and pagination recompute at the new size.
    void setFontSize(int size);
    int getFontSize() const { return _fontSize; }
    void setFontFamily(bool useOpenSans);
    void fontsChanged();  // ReaderFonts rebuilt (weight change)
    // Full justification: wrapped lines of body paragraphs are spread to the
    // right margin. Line breaks (and so page breaks) are the same either way.
    void setJustify(bool justify);
    bool isJustified() const { return _justify; }
    void setImageSource(EpubLoader* source) {
        _imageSource = source;
        _decodedImages.clear();
    }
    bool isUsingOpenSans() const { return _useOpenSans; }

    void calculateDimensions();

    // New Dynamic Rendering
    RenderResult renderRichPageDynamic(Book32Display& display, const std::vector<ContentNode>& content, 
                                     int startNode, int startOffset, int pageNum, int pageNumForDisplay, bool draw = true);

    void clearCache();

    // Pictures, after renderRichPageDynamic laid the page out (draw or not).
    // The part of the page (0-1) they cover.
    float pictureShare() const;
    // The one at a point of the page, or null. Chapter ornaments and other
    // tiny ones don't count.
    const RenderedImage* pictureAt(int x, int y) const;
    // Whether drawing the page must first decode one that takes a while.
    bool slowPicturesPending() const;
    // Decodes one not yet decoded picture of the page starting there, without
    // disturbing the page laid out now. False: none left.
    bool preparePicture(Book32Display& display, const std::vector<ContentNode>& content, int startNode, int startOffset);

    // Keep legacy for now to avoid breaking AppReader during transition
    std::vector<String> paginate(const String& text);
    void renderPage(Book32Display& display, const String& pageText, int pageNum, int totalPages);
    
    std::vector<String> paginateRich(std::vector<ContentNode>& content);
    void renderRichPage(Book32Display& display, const String& pageData, int pageNum, int totalPages);

private:
    int _width;
    int _height;
    int _fontSize;
    bool _useOpenSans;
    bool _justify = false;
    int _charsPerLine;
    int _linesPerPage;
    int _lineHeight; 
    
    bool _fontLoaded = true; // GFX fonts are always "loaded"
    std::vector<RenderedLine> _lineCache;

    // The words of the line being laid out, at their natural positions; drawn
    // by flushLine once the line ends.
    struct LineWord {
        String text;     // font-encoded
        int x, width;
        int16_t style;
        bool justify;    // from a paragraph that may be justified
        bool centered;   // H1 / H2
        bool joined;     // no space before it: goes on from the word before
    };
    std::vector<LineWord> _pendingLine;
    int _pendingY = 0;
    // `wrapped`: the line ends because the next word didn't fit (not at the
    // end of a paragraph or before a forced break).
    void flushLine(Book32Display& display, bool wrapped, bool draw);
    std::vector<RenderedImage> _renderedImages;
    std::vector<DecodedImageCacheEntry> _decodedImages;
    int _cachedPage = -1;
    RenderResult _cachedResult = {0, 0, false, 0, 0};
    bool _hasCachedResult = false;
    
    // Fast character width cache
    uint8_t _gfxCharWidths[256];  // Indexed by Windows-1252 byte
    const GFXfont* _lastGFXFont = nullptr;
    uint32_t _lastFontGeneration = 0;

    const GFXfont* getGFXFont(TextStyle style, int& lineHeight);
    // The width of what the nodes after `node` add to its last word.
    int joinedWidth(const std::vector<ContentNode>& content, int node);
public:
    // The body font, for previews of the current size and family.
    const GFXfont* bodyFont() { int unused; return getGFXFont(STYLE_NORMAL, unused); }
private:
    void drawImage(Book32Display& display, const RenderedImage& image);
    const DecodedImageCacheEntry* findDecoded(const RenderedImage& image) const;
    std::shared_ptr<EpubBitmap> decodePicture(const RenderedImage& image);
    void imageDimensions(const ImageNode& image, int maxWidth, int maxHeight, int& width, int& height) const;

    std::vector<String> wrapText(const String& text);
    void renderTextNode(Book32Display& display, RichTextNode& node, int& y, int maxY);
    void renderTable(Book32Display& display, Table& table, int& y, int maxY);
    EpubLoader* _imageSource = nullptr;
};

#endif
