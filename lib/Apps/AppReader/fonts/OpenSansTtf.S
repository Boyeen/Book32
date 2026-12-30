// The Open Sans TTFs the reader rasterizes on the device (ReaderFonts.cpp).
// Open Sans is licensed under the SIL Open Font License 1.1.
// Paths are relative to the project directory, where PlatformIO runs the
// assembler.
// Boards that read the TTFs from the MicroSD card (BOOK32_READER_TTF_SD) leave
// them out of the firmware.
#if BOOK32_READER_TTF && !BOOK32_READER_TTF_SD

    .section .rodata.reader_ttf, "a"

    .balign 4
    .global reader_ttf_open_sans_regular
reader_ttf_open_sans_regular:
    .incbin "Open_Sans/static/OpenSans-Regular.ttf"
    .global reader_ttf_open_sans_regular_end
reader_ttf_open_sans_regular_end:

    .balign 4
    .global reader_ttf_open_sans_bold
reader_ttf_open_sans_bold:
    .incbin "Open_Sans/static/OpenSans-Bold.ttf"
    .global reader_ttf_open_sans_bold_end
reader_ttf_open_sans_bold_end:

#endif

// The italics, on boards with room for them (BOOK32_READER_ITALIC).
#if BOOK32_READER_ITALIC

    .section .rodata.reader_ttf_italic, "a"

    .balign 4
    .global reader_ttf_open_sans_italic
reader_ttf_open_sans_italic:
    .incbin "Open_Sans/static/OpenSans-Italic.ttf"
    .global reader_ttf_open_sans_italic_end
reader_ttf_open_sans_italic_end:

    .balign 4
    .global reader_ttf_open_sans_bold_italic
reader_ttf_open_sans_bold_italic:
    .incbin "Open_Sans/static/OpenSans-BoldItalic.ttf"
    .global reader_ttf_open_sans_bold_italic_end
reader_ttf_open_sans_bold_italic_end:

#endif
