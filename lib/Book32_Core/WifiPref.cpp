#include "WifiPref.h"
#include <Preferences.h>

namespace {
int8_t s_cached = -1;  // -1: not read yet
}

bool WifiPref::enabled() {
    if (s_cached < 0) {
        Preferences prefs;
        prefs.begin("wifipref", true);
        s_cached = prefs.getBool("on", true) ? 1 : 0;
        prefs.end();
    }
    return s_cached == 1;
}

void WifiPref::setEnabled(bool on) {
    s_cached = on ? 1 : 0;
    Preferences prefs;
    prefs.begin("wifipref", false);
    prefs.putBool("on", on);
    prefs.end();
}
