#pragma once
#include <Arduino.h>
#include <Adafruit_GFX.h>

// Reader text fonts at any pixel size.
//
// Open Sans at 18/24/35/47 px and FreeSans at its three sizes come from the
// tables built into the firmware. Every other Open Sans size is rasterized on
// the device from the bundled TTF (FreeType, hinted for 1-bit output, the same
// way tools/generate_open_sans_gfx.py makes the built-in tables) into a
// GFXfont in PSRAM, so the rest of the reader draws it like any other font.
namespace ReaderFonts {

// Never null: falls back to the nearest built-in size when a size cannot be
// built. The pointer stays valid until a later get() evicts it, so call
// setFont() with a fresh get() before drawing.
// Italics need BOOK32_READER_ITALIC; other boards get the upright letters.
const GFXfont* get(bool openSans, bool bold, bool italic, int px);

// True when get() can return exactly `px` for this family.
bool exactSize(bool openSans, int px);

// Changes whenever a rasterized font is built or freed: a cached pointer from
// get() is only good while this stays the same.
uint32_t generation();

// Open Sans stroke weight: 0 as designed, 1 darker, 2 darkest (the outlines
// are thickened before rasterizing, so every size is built on the device).
// A change frees the rasterized fonts.
constexpr int WEIGHT_COUNT = 3;
void setWeight(int weight);
int weight();

// Frees the rasterized fonts (the reader calls this when a book closes).
void release();

}  // namespace ReaderFonts
