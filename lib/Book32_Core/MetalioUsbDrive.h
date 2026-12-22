#pragma once
// USB drive (mass storage) for the Metalio: the SD card on the computer, for
// copying books and audiobooks without taking the card out.
//
// The board has an analog USB switch on GPIO36: high (the default), the
// USB-C socket is the ESP32-S31's serial/JTAG port; low, it is the chip's
// high-speed USB controller, which TinyUSB turns into a USB drive.
//
// While the drive is on, InkDeck lets go of the card: its FAT filesystem is
// detached, so nothing on the reader can write to the card behind the
// computer's back. The computer sees the card's raw blocks. Going back
// (the drive ejected, or Done) restarts the reader, which mounts the card
// afresh and sees what was copied.
#if defined(BOARD_METALIO_EINK4_PLUS)
#include <Arduino.h>

namespace MetalioUsbDrive {

// Detaches the card from InkDeck and connects it to the computer. The caller
// has stopped everything that uses the card (audio, web server). False (and
// a reason in `why`) when the card or USB could not be set up; the card is
// then still detached, so restart.
bool start(String& why);
bool active();
// After a restart: what the computer sent last in the drive session (log).
void reportLastSession();
// The computer has the drive set up (it shows in Finder or Explorer).
bool mounted();
// The computer ejected the drive: time to finish.
bool ejected();
uint64_t bytesRead();
uint64_t bytesWritten();
uint32_t errors();
// Takes the drive away from the computer, gives the socket back to the
// serial port and restarts the reader. Does not return.
[[noreturn]] void finishAndRestart();

}  // namespace MetalioUsbDrive
#endif
