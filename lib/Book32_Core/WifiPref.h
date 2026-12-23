#pragma once

// Wi-Fi on or off, kept across restarts (Settings > Wi-Fi). Off: no
// connection at boot or on the home screen, and the radio is powered down;
// the web page is then unavailable until Wi-Fi is turned on again.
namespace WifiPref {
// Wi-Fi left on with no taps, keys or web page requests for this long turns
// itself off, as Settings > Wi-Fi > Turn off does (HomeServices::pollIdleOff).
constexpr unsigned long IDLE_OFF_MS = 10UL * 60 * 1000;

bool enabled();
void setEnabled(bool on);
}
