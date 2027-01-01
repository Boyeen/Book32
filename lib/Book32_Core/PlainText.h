#pragma once

#include <Arduino.h>

// UTF-8 as plain ASCII, for titles drawn in the interface's fonts. Those know
// nothing else: they drop a curly quote or an accented letter ("Frdric"), and
// the small built-in font shows its bytes as strays (pi, C cedilla, pound).
inline String plainText(const String& text) {
    static const char LATIN[] =  // U+00C0 to U+00FF
        "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    String out;
    out.reserve(text.length());
    const int length = text.length();
    for (int i = 0; i < length;) {
        const uint8_t lead = text[i++];
        if (lead < 0x80) { out += static_cast<char>(lead); continue; }
        const int extra = (lead & 0xE0) == 0xC0 ? 1 : (lead & 0xF0) == 0xE0 ? 2 : (lead & 0xF8) == 0xF0 ? 3 : 0;
        uint32_t code = lead & (0x3F >> extra);
        int got = 0;
        for (; got < extra && i < length && (static_cast<uint8_t>(text[i]) & 0xC0) == 0x80; ++got)
            code = (code << 6) | (static_cast<uint8_t>(text[i++]) & 0x3F);
        if (!extra || got < extra) continue;  // not UTF-8
        switch (code) {
            case 0xA0: case 0x2002: case 0x2003: case 0x2009: case 0x200A: case 0x202F: out += ' '; break;
            case 0x2018: case 0x2019: case 0x201A: case 0x2032: out += '\''; break;
            case 0x201C: case 0x201D: case 0x201E: case 0x2033: case 0xAB: case 0xBB: out += '"'; break;
            case 0x2010: case 0x2011: case 0x2013: case 0x2212: out += '-'; break;
            case 0x2014: case 0x2015: out += "--"; break;
            case 0x2026: out += "..."; break;
            case 0xC6: out += "AE"; break;
            case 0xE6: out += "ae"; break;
            case 0xDF: out += "ss"; break;
            case 0x152: out += "OE"; break;
            case 0x153: out += "oe"; break;
            case 0x160: out += 'S'; break;
            case 0x161: out += 's'; break;
            case 0x17D: out += 'Z'; break;
            case 0x17E: out += 'z'; break;
            default: if (code >= 0xC0 && code <= 0xFF) out += LATIN[code - 0xC0];
        }
    }
    return out;
}
