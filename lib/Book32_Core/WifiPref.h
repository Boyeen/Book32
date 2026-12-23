#pragma once

// Wi-Fi on or off, kept across restarts (Settings > Wi-Fi). Off: no
// connection at boot or on the home screen, and the radio is powered down;
// the web page is then unavailable until Wi-Fi is turned on again.
namespace WifiPref {
bool enabled();
void setEnabled(bool on);
}
