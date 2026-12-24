#include "GitHubMgr.h"
#include "VersionUtils.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <Update.h>
#include "../../include/Config.h"
#include "../Book32_Core/DisplayMgr.h"
#include "../Book32_Core/FontMgr.h"
#include "../Book32_Core/BatteryMgr.h"
#include "../Book32_Core/AppMgr.h"
#include <atomic>
#if BOOK32_PARALLEL_EPD
#include "NetworkWork.h"
#include <WiFiClientSecure.h>
#endif

// Draw OTA progress bar on display
static void drawOTAProgress(int progress, const char* title, const char* status) {
    auto& display = DisplayMgr::getInstance().getDisplay();
    auto& fontMgr = FontMgr::getInstance();

    int screenW = display.width();
    int screenH = display.height();

    // Progress bar dimensions
    int barWidth = screenW - 100;
    int barHeight = 30;
    int barX = 50;
    int barY = screenH / 2;
    int fillWidth = (barWidth * progress) / 100;

    // Clear and draw with partial refresh for faster updates
    display.setPartialWindow(0, 0, screenW, screenH);
    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);

        // Title (e.g., "Updating Firmware (1/2)" or "Updating Filesystem (2/2)")
        fontMgr.drawTextCentered(display, title, barY - 60, FONT_SIZE_TITLE, GxEPD_BLACK);

        // Status text
        fontMgr.drawTextCentered(display, status, barY - 25, FONT_SIZE_BODY, GxEPD_BLACK);

        // Progress bar outline
        display.drawRect(barX, barY, barWidth, barHeight, GxEPD_BLACK);
        display.drawRect(barX + 1, barY + 1, barWidth - 2, barHeight - 2, GxEPD_BLACK);

        // Progress bar fill
        if (fillWidth > 4) {
            display.fillRect(barX + 2, barY + 2, fillWidth - 4, barHeight - 4, GxEPD_BLACK);
        }

        // Percentage text
        char percentText[16];
        snprintf(percentText, sizeof(percentText), "%d%%", progress);
        fontMgr.drawTextCentered(display, percentText, barY + barHeight + 40, FONT_SIZE_TITLE, GxEPD_BLACK);

    } while (display.nextPage());
}

// A message on its own, before the download and when it fails.
static void drawOTAMessage(const char* title, const char* text, const char* more = nullptr) {
    auto& display = DisplayMgr::getInstance().getDisplay();
    auto& fontMgr = FontMgr::getInstance();
    const int y = display.height() / 2;
    display.setPartialWindow(0, 0, display.width(), display.height());
    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        fontMgr.drawTextCentered(display, title, y - 60, FONT_SIZE_TITLE, GxEPD_BLACK);
        fontMgr.drawTextCentered(display, text, y, FONT_SIZE_BODY, GxEPD_BLACK);
        if (more) fontMgr.drawTextCentered(display, more, y + 40, FONT_SIZE_BODY, GxEPD_BLACK);
    } while (display.nextPage());
}

GitHubMgr::GitHubMgr() {}

GitHubMgr& GitHubMgr::getInstance() {
    static GitHubMgr instance;
    return instance;
}

void GitHubMgr::init() {
    // any init?
}

UpdateInfo GitHubMgr::checkUpdate(const char* currentVersion) {
    UpdateInfo info = {false, "", "", "", "", false, false};
    // The reader idles the CPU at 80 MHz; a TLS handshake that slow starves
    // the idle task on this core and the task watchdog reboots the device.
    FullSpeedHold fullSpeed;
#if BOOK32_PARALLEL_EPD
    // Declared before the client: its lease is released only AFTER TLS/socket
    // destruction on every return path. Inkade waits for these owners.
    NetworkWork::Lease network;
    if (!network) return info;
    WiFiClientSecure client;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    client.useBuiltinCACertBundle();  // the reply names the files to install
#else
    client.setInsecure();
#endif
    client.setHandshakeTimeout(5);
#endif

    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("WiFi not connected, cannot check for updates");
        return info;
    }

    HTTPClient http;
    String apiURL = String("https://api.github.com/repos/") + GITHUB_REPO + "/releases/latest";

    Serial.printf("Checking: %s\n", apiURL.c_str());

#if BOOK32_PARALLEL_EPD
    http.begin(client, apiURL);
    http.setConnectTimeout(5000);
#else
    http.begin(apiURL);
#endif
    http.setUserAgent("InkDeck-ESP32");
    http.setTimeout(10000);  // 10 second timeout

    Serial.println("Using public GitHub release API");

    int httpCode = http.GET();
    Serial.printf("HTTP Response: %d\n", httpCode);

    if (httpCode == HTTP_CODE_OK) {
        String payload = http.getString();
        // A multi-device release has many assets. Ignore GitHub's repeated
        // uploader/metadata objects so they cannot exhaust the JSON arena.
        StaticJsonDocument<256> filter;
        filter["tag_name"] = true;
        filter["body"] = true;
        filter["assets"][0]["name"] = true;
        filter["assets"][0]["browser_download_url"] = true;
        DynamicJsonDocument doc(16384);
        DeserializationError err = deserializeJson(doc, payload, DeserializationOption::Filter(filter));

        if (err) {
            Serial.printf("JSON parse error: %s\n", err.c_str());
            http.end();
            return info;
        }

        const char* tagName = doc["tag_name"];
        info.version = tagName ? tagName : "";
        info.notes = doc["body"].as<String>();

        Serial.printf("Latest version: %s, Current: %s\n", info.version.c_str(), currentVersion);

        // Only offer true upgrades. Older, equal, and malformed release tags
        // are ignored so a stale GitHub release can never prompt a downgrade.
        if (VersionUtils::isNewer(info.version, String(currentVersion))) {
            info.available = true;
            Serial.println("Update IS available");

            // Find asset URLs
            JsonArray assets = doc["assets"];
            for (JsonObject asset : assets) {
                String name = asset["name"].as<String>();

                String url = asset["browser_download_url"].as<String>();

                if (name == OTA_FIRMWARE_ASSET) {
                    info.firmwareUrl = url;
                    info.hasFirmware = true;
                    Serial.printf("Found firmware: %s\n", name.c_str());
                }
                else if (name == OTA_FILESYSTEM_ASSET) {
                    info.filesystemUrl = url;
                    info.hasFilesystem = true;
                    Serial.printf("Found filesystem: %s\n", name.c_str());
                }
            }
        } else {
            Serial.println("No newer release available");
        }
    } else if (httpCode == 404) {
        Serial.println("No releases found on GitHub");
    } else if (httpCode == 403) {
        Serial.println("GitHub API rate limited - try again later");
    } else {
        Serial.printf("GitHub API Failed: %d\n", httpCode);
    }
    http.end();
    return info;
}

// Downloads one release file straight into its partition (U_FLASH or U_SPIFFS).
// On failure, _lastError says why in words for the screen.
bool GitHubMgr::installAsset(const char* url, int command, const char* name, bool restartAfter, int step,
                             int totalSteps) {
    _lastError = "Wi-Fi is not connected";
    if (WiFi.status() != WL_CONNECTED) return false;
    Serial.printf("Update: downloading %s from %s\n", name, url);

    char title[64];
    if (totalSteps > 1) snprintf(title, sizeof(title), "%s (%d/%d)", name, step, totalSteps);
    else snprintf(title, sizeof(title), "%s Update", name);

    HTTPClient http;
    http.begin(url);
    // Without a rule for whom to trust, the library refuses every https
    // connection: updates up to 1.6.1 never started downloading.
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    http.useBuiltinCACertBundle();
#endif
    http.setUserAgent("InkDeck-ESP32");
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    http.setTimeout(30000);
    http.addHeader("Accept", "application/octet-stream");

    const int httpCode = http.GET();
    const int size = http.getSize();
    if (httpCode != HTTP_CODE_OK || size <= 0) {
        Serial.printf("Update: %s download failed: %d (%s), size %d\n", name, httpCode,
                      HTTPClient::errorToString(httpCode).c_str(), size);
        _lastError = String("The download did not start (") + httpCode + ")";
        http.end();
        return false;
    }
    if (!Update.begin(size, command)) {
        Serial.printf("Update: cannot install %s: %s\n", name, Update.errorString());
        _lastError = "There is no room for the update";
        http.end();
        return false;
    }
    drawOTAProgress(0, title, "Downloading...");

    auto* stream = http.getStreamPtr();
    constexpr unsigned long STALLED_MS = 30000;
    uint8_t buff[4096];
    int written = 0, shown = 0;
    unsigned long lastDataAt = millis();
    while (written < size) {
        const int available = stream->available();
        if (available <= 0) {
            if (millis() - lastDataAt > STALLED_MS) break;
            delay(1);
            continue;
        }
        const size_t bytesRead = stream->readBytes(buff, min(size_t(available), min(sizeof(buff), size_t(size - written))));
        if (!bytesRead) continue;
        lastDataAt = millis();
        if (Update.write(buff, bytesRead) != bytesRead) {
            Serial.printf("Update: write error: %s\n", Update.errorString());
            _lastError = "The update could not be saved";
            Update.abort();
            http.end();
            return false;
        }
        written += bytesRead;
        const int progress = int(int64_t(written) * 100 / size);
        if (progress / 5 > shown / 5) {
            Serial.printf("Update: %s %d%%\n", name, progress);
            drawOTAProgress(progress, title, "Downloading...");
            shown = progress;
        }
        yield();
    }
    http.end();
    if (written < size) {
        Serial.printf("Update: %s stopped at %d of %d bytes\n", name, written, size);
        _lastError = "The download stopped part way";
        Update.abort();
        return false;
    }
    drawOTAProgress(100, title, "Installing...");
    if (!Update.end()) {
        Serial.printf("Update: %s check failed: %s\n", name, Update.errorString());
        _lastError = "The downloaded file was damaged";
        return false;
    }
    Serial.printf("Update: %s installed\n", name);
    if (restartAfter) ESP.restart();
    return true;
}

bool GitHubMgr::performFirmwareUpdate(const char* url, bool restartAfter, int step, int totalSteps) {
    return installAsset(url, U_FLASH, "Firmware", restartAfter, step, totalSteps);
}

// U_SPIFFS is used for both SPIFFS and LittleFS partitions.
bool GitHubMgr::performFilesystemUpdate(const char* url, bool restartAfter, int step, int totalSteps) {
    return installAsset(url, U_SPIFFS, "Web Interface", restartAfter, step, totalSteps);
}

// The update chosen on the device itself (Book32's Update button).
//
// It runs on its own task with a 16 KB stack, as the web page's update does,
// while the caller (the main loop) waits. Run directly on the main loop's 8 KB
// stack, the download's TLS handshake overflowed it and the device restarted
// with nothing installed. It also installs the web files, not only the
// firmware, so the two cannot end up at different versions.
void GitHubMgr::triggerUpdate(const char* currentVersion) {
    Serial.println("Triggering Update Check...");
    drawOTAMessage("Updating InkDeck", "Checking for the update...", "Please leave the device on");
    FullSpeedHold fullSpeed;  // taken here, on the main loop, which then waits below
    struct Job { const char* version; std::atomic<bool> done; };
    static Job job;
    job.version = currentVersion;
    job.done = false;
    if (xTaskCreatePinnedToCore([](void* argument) {
            Job* j = static_cast<Job*>(argument);
            GitHubMgr::getInstance().performFullUpdate(j->version);  // restarts when it installs something
            j->done = true;
            vTaskDelete(nullptr);
        }, "OTA_Task", 16384, &job, 1, nullptr, 1) != pdPASS) {
        Serial.println("Update: could not start the update task");
        _lastError = "Not enough memory; restart and try again";
        job.done = true;
    }
    while (!job.done.load()) delay(50);
    Serial.printf("Update: nothing was installed: %s\n", _lastError.c_str());
    drawOTAMessage("Update not installed", _lastError.c_str());
    delay(5000);
    if (App* app = AppMgr::getInstance().getCurrentApp()) app->forceRedraw();  // over the progress screen
}

bool GitHubMgr::performFullUpdate(const char* currentVersion) {
    Serial.println("Starting full update check...");
    // Full speed for the whole download: at the reader's 80 MHz idle clock
    // the 2 MB firmware took over a minute.
    FullSpeedHold fullSpeed;
    UpdateInfo info = checkUpdate(currentVersion);

    if (!info.available) {
        Serial.println("No update available.");
        _lastError = WiFi.status() == WL_CONNECTED ? "GitHub did not offer a newer version" : "Wi-Fi is not connected";
        return false;
    }

    Serial.printf("Update available: %s\n", info.version.c_str());

    bool firmwareUpdated = false;
    bool filesystemUpdated = false;

    // Calculate total steps for progress display
    int totalSteps = (info.hasFirmware ? 1 : 0) + (info.hasFilesystem ? 1 : 0);
    int currentStep = 0;

    // Update firmware first (don't restart yet)
    if (info.hasFirmware) {
        currentStep++;
        Serial.println("Updating firmware...");
        firmwareUpdated = performFirmwareUpdate(info.firmwareUrl.c_str(), false, currentStep, totalSteps);
        if (!firmwareUpdated) {
            Serial.println("Firmware update failed!");
            return false;
        }
    }

    // Then update filesystem (don't restart yet)
    if (info.hasFilesystem) {
        currentStep++;
        Serial.println("Updating filesystem...");
        filesystemUpdated = performFilesystemUpdate(info.filesystemUrl.c_str(), false, currentStep, totalSteps);
        if (!filesystemUpdated) {
            Serial.println("Filesystem update failed!");
            // Still restart if firmware was updated
            if (firmwareUpdated) {
                Serial.println("Restarting after firmware update...");
                ESP.restart();
            }
            return false;
        }
    }

    _lastError = "The release has no files for this device";
    // Restart after all updates complete
    if (firmwareUpdated || filesystemUpdated) {
        // Show restarting message
        drawOTAProgress(100, "Update Complete!", "Restarting...");
        delay(1000);
        Serial.println("All updates complete. Restarting...");
        ESP.restart();
        return true;
    }

    return false;
}
