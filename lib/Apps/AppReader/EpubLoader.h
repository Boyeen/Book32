#ifndef EPUB_LOADER_H
#define EPUB_LOADER_H

#include <Arduino.h>
#include <vector>
#include <map>
#include <unzipLIB.h>
#include "EpubImage.h"

// Text formatting enums
enum TextStyle {
    STYLE_NORMAL,
    STYLE_BOLD,
    STYLE_ITALIC,
    STYLE_BOLD_ITALIC,
    STYLE_HEADER1,
    STYLE_HEADER2,
    STYLE_HEADER3,
    STYLE_HEADER4
};

enum TextAlign {
    ALIGN_LEFT,
    ALIGN_CENTER,
    ALIGN_RIGHT,
    ALIGN_JUSTIFY
};

// Rich text node for formatted content
struct RichTextNode {
    String text;
    TextStyle style;
    TextAlign align;
    bool isListItem;
    bool isBlockStart; // Starts a new paragraph/block
    bool joined = false; // No space before it: the rest of the word the node before ends with
    int indent; 
    
    RichTextNode() : style(STYLE_NORMAL), align(ALIGN_LEFT), isListItem(false), isBlockStart(true), indent(0) {}
};

// Table structures
struct TableCell {
    String content;
    int colspan;
    int rowspan;
    bool isHeader;
    
    TableCell() : colspan(1), rowspan(1), isHeader(false) {}
};

struct TableRow {
    std::vector<TableCell> cells;
};

struct Table {
    std::vector<TableRow> rows;
    int columnCount;
    
    Table() : columnCount(0) {}
};

// Font metadata
struct FontInfo {
    String family;
    String path;
    String style;  // normal, italic, bold, bold-italic
    String format; // ttf, otf, woff, woff2
};

struct ImageNode {
    String href;
    String alt;
    int sourceWidth;
    int sourceHeight;
    int requestedWidth;
    int requestedHeight;
    int widthPercent;
    int heightPercent;
    bool fromSvg;

    ImageNode()
        : sourceWidth(0), sourceHeight(0), requestedWidth(0), requestedHeight(0),
          widthPercent(0), heightPercent(0), fromSvg(false) {}
};

// Content node - can be text, an inline EPUB image, or a table.
enum ContentType {
    CONTENT_TEXT,
    CONTENT_IMAGE,
    CONTENT_TABLE
};

struct ContentNode {
    ContentType type;
    RichTextNode textNode;
    ImageNode imageNode;
    Table table;
    
    ContentNode() : type(CONTENT_TEXT) {}
};

class EpubLoader {
public:
    EpubLoader();
    ~EpubLoader();
    bool open(const char* path, bool buildReadingIndex = true);
    void close();
    
    // Metadata getters
    String getTitle();
    String getAuthor();
    String getPublisher();
    String getLanguage();
    String getPublicationDate();
    String getISBN();
    
    // Content getters
    int getChapterCount();
    String getChapterTitle(int index) const;
    // The publisher's chapters as (reading-order index, title), one entry per
    // section the table of contents points at, in reading order. Empty when
    // the book has no usable table of contents.
    std::vector<std::pair<int, String>> getTableOfContents() const;
    // Every table-of-contents entry in book order, with the place it points
    // to: a reading-order section, and an id inside it (or empty).
    struct TocPoint { int section; String fragment; String title; };
    std::vector<TocPoint> getTocPoints() const;
    // The content node an id marks in the section read last (by
    // getChapterContentRich), or -1.
    int anchorNode(int section, const String& id) const;
    float calculateBookProgress(int index, float chapterProgress) const;
    String getChapterContent(int index);  // Legacy plain text
    std::vector<ContentNode> getChapterContentRich(int index);  // Rich formatted content
    // Reads a section ahead of time: the next getChapterContentRich(index)
    // returns it at once. The section being read stays the current one.
    const std::vector<ContentNode>& peekChapterContent(int index);
    // Reads a section a few milliseconds at a time, for counting pages while a
    // page is read. Any other reading from the book drops it (scanning() is
    // then false before scanSection() returned true): start again.
    bool beginSectionScan(int index);
    bool scanSection(uint32_t milliseconds);  // true: read; take it
    bool scanning() const { return _scan != nullptr; }
    std::vector<ContentNode> takeSectionScan();
    void cancelSectionScan();
    String getCoverHref() const { return coverHref; }
    // A picture file as it is in the book; the caller frees it.
    uint8_t* readPicture(const String& href, size_t& size) { return readItemBytes(href, size); }
    bool getImageDimensions(const String& href, EpubImageInfo& info);
    bool decodeImage(const String& href, int maxWidth, int maxHeight, EpubBitmap& bitmap,
                     EpubImageQuality quality = EpubImageQuality::Thumbnail);
    
    // Font support
    std::vector<FontInfo> getFonts();
    uint8_t* getFontData(String path, size_t* outSize);

private:
    // Metadata
    String bookTitle;
    String bookAuthor;
    String bookPublisher;
    String bookLanguage;
    String bookPubDate;
    String bookISBN;
    
    // Paths
    String epubPath;
    String opfPath;
    String rootDir; // Directory of the OPF file
    String coverHref;
    
    // Fonts
    std::vector<FontInfo> fonts;
    std::vector<String> hiddenCssClasses;
    std::vector<String> italicCssClasses;

    struct SpineItem {
        String id;
        String href;
        uint32_t uncompressedSize;
        int tocIndex;

        SpineItem() : uncompressedSize(0), tocIndex(-1) {}
    };

    struct TocEntry {
        String title;
        String href;
        String fragment;  // the part after '#': an id inside the file, or empty
        int spineIndex;

        TocEntry() : spineIndex(-1) {}
    };

    std::vector<SpineItem> spine;
    std::vector<TocEntry> toc;
    std::map<String, String> manifest; // id -> href

    // Allocate UNZIP in PSRAM to avoid memory issues with the 41KB internal buffer
    UNZIP* zip;

    // Helper to parse XML for specific attribute
    String extractAttribute(const String& xml, const String& tag, const String& attr);
    // Helper to get text content of tag
    String extractTagContent(const String& xml, const String& tag);
    // Helper to extract metadata from OPF
    String extractMetadata(const String& xml, const String& tag);

    // Helper to read file from zip
    String readFileFromZip(const char* path);
    void populateSpineSizes();
    std::vector<ContentNode> readRichContentFromZip(const char* path);
    String sectionPath(int index) const;
    void measureImage(ContentNode& node);
    // Opens a file in the book; one at a time, so a scan's is dropped.
    bool openItem(const char* path);
    struct SectionScan;
    SectionScan* _scan = nullptr;
    std::vector<std::pair<String, int>> _lastAnchors;  // id -> node, section read last
    int _lastAnchorsSection = -1;
    // A section read ahead (peekChapterContent), until it is asked for.
    int _aheadSection = -1;
    std::vector<ContentNode> _aheadContent;
    std::vector<std::pair<String, int>> _aheadAnchors;
    uint8_t* readItemBytes(const String& path, size_t& size, size_t maximumBytes = 6 * 1024 * 1024);
    uint8_t* readItemPrefix(const String& path, size_t& size, size_t maximumBytes = 128 * 1024);
    
    // Rich content parsing
    std::vector<ContentNode> parseHtmlToRichContent(const String& html);
    Table parseTable(const String& tableHtml);
    TextStyle getStyleFromTag(String tag);
    TextAlign getAlignFromStyle(String styleAttr);

    bool parseContainer();
    bool parseOpf(bool buildReadingIndex);
    void parseToc(const String& navPath, const String& ncxPath);
    void mapTocToSpine();
};

#endif
