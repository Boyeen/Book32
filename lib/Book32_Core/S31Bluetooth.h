#pragma once
#include "Config.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include <stdint.h>
#include <stddef.h>
#include <Arduino.h>

// Earbuds and headphones through the ESP32-S31's own classic Bluetooth
// (BR/EDR, Bluedroid, A2DP source, SBC at 44.1 kHz stereo), rather than the
// board's audio chip, which is limited to 16 kHz.
//
// Nothing runs until start() (or a call that needs it): the stack takes
// about 60 KB of internal RAM. Pairing keys are kept by Bluedroid itself
// (NVS "bt_config.conf"); this module remembers which earbuds to use
// (NVS "s31-bt": address, name, and whether they were in use).
//
// Sound: a ring of 44.1 kHz stereo frames that the Bluetooth task drains
// as it sends. A producer writes into it (write()) and paces itself by
// buffered(); a gap plays as silence and is counted.
namespace S31Bluetooth {
enum State : uint8_t {
    OFF,         // not started
    READY,       // started, no earbuds
    SCANNING,    // looking for devices (about 12 s)
    CONNECTING,  // linking to earbuds
    CONNECTED,   // linked, stream not started yet
    STREAMING,   // sending sound
};

constexpr uint32_t SAMPLE_RATE = 44100;

bool start();       // the controller, Bluedroid and A2DP; true when up
bool started();
State state();
const char* stateName(State s);
bool connected();   // CONNECTED or STREAMING
bool streaming();

// Devices seen by the last scan.
void scan();
bool scanning();
uint32_t devicesRevision();  // changes when the list does
size_t deviceCount();
bool device(size_t index, String& address, String& name, bool& audio);

// Earbuds: connect remembers them; reconnect uses the remembered ones
// (paired earbuds need no pairing mode, just to be switched on).
void connect(const String& address, const String& name);
bool reconnect();
void disconnect();
void disconnectForSleep(uint32_t waitMs = 1500);  // and wait for it (before sleep)
void forget();                // disconnect and drop the remembered earbuds
bool hasEarbuds();
String earbudsAddress();
String earbudsName();
bool takeDropped();           // true once after the earbuds went away unasked

// Sound to the earbuds: interleaved left/right 16-bit frames at 44.1 kHz.
// Returns the frames taken (the rest did not fit).
size_t write(const int16_t* leftRight, size_t frames);
uint32_t buffered();          // frames waiting
uint32_t capacity();
void flush();                 // drop what is buffered
void setTestTone(bool on);    // left beep, right beep, sweep (serial test)

// From the main loop: holds full CPU speed while scanning, connecting or
// connected. At the reader's idle 80 MHz the controller cannot keep up: the
// stream comes in pulses and its task starves CPU 0's idle task (watchdog).
void update();

// The earbuds' own buttons (AVRCP), once each: from the main loop.
enum RemoteKey : uint8_t { KEY_NONE, KEY_PLAY_PAUSE, KEY_FORWARD, KEY_BACKWARD };
RemoteKey takeRemoteKey();
// The earbuds set the volume themselves (AVRCP absolute volume, swipes on
// the WH-1000XM5): applied here, so the player sends full-level sound.
bool absoluteVolume();

String status();              // a short line for screens and the console
void printStatus();           // serial: state, memory, stream statistics
}
#endif
