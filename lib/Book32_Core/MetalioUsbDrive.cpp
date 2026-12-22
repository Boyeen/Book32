#include "MetalioUsbDrive.h"
#if defined(BOARD_METALIO_EINK4_PLUS)
#include <SD_MMC.h>
#include <esp_heap_caps.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>
#include <soc/soc.h>
#include <atomic>
#include <cstring>
#include "USB.h"
#include "USBMSC.h"

extern "C" bool tud_disconnect(void);
extern "C" bool tud_connect(void);
extern "C" bool tud_mounted(void);

namespace MetalioUsbDrive {
namespace {
constexpr int USB_SWITCH_PIN = 36;  // low: the socket is the USB drive
// USB routing in the always-on LP domain and the serial/JTAG port's pads:
// put back before restarting, or the serial port can stay dead until the
// power is cut (seen in the first test, 2026-12-21).
constexpr uint32_t LP_SYS_USB_CTRL = 0x20700100, USJ_CONF0 = 0x20391018;
constexpr size_t SECTOR = 512;
// TinyUSB hands over at most its MSC buffer (4 KB) per call; the card's DMA
// wants internal, aligned memory, so blocks go through this buffer.
constexpr size_t BOUNCE_SIZE = 4096;
// Writes are gathered into one run of up to 256 KB (PSRAM: the S31's SD DMA
// reaches it) and written to the card in one go: each card write has a fixed
// cost, and 4 KB at a time gave 2.3 MB/s. The run goes to the card when the
// computer pauses (FLUSH_IDLE_MS), before any read, when the next write is
// elsewhere on the card, and on eject.
constexpr size_t CACHE_SIZE = 256 * 1024;
constexpr uint32_t FLUSH_IDLE_MS = 50;

USBMSC s_msc;
sdmmc_card_t* s_card = nullptr;
uint8_t* s_bounce = nullptr;
uint8_t* s_cache = nullptr;
uint32_t s_cacheLba = 0, s_cacheBlocks = 0;  // the run waiting for the card
std::atomic<uint32_t> s_lastWriteMs{0};
SemaphoreHandle_t s_lock = nullptr;  // the run: USB task and flush task
uint32_t s_savedUsbCtrl = 0, s_savedUsjConf0 = 0;
std::atomic<bool> s_active{false}, s_ejected{false};
std::atomic<uint64_t> s_read{0}, s_written{0};
std::atomic<uint32_t> s_errors{0};

// What the computer sent last, kept over the restart for the log.
RTC_NOINIT_ATTR uint32_t s_rtcMagic;
RTC_NOINIT_ATTR uint8_t s_rtcLog[16];
RTC_NOINIT_ATTR uint32_t s_rtcLogCount;
constexpr uint32_t RTC_MAGIC = 0x5553424Cu;  // "USBL"
std::atomic<bool> s_preventSeen{false};
void logOp(uint8_t op) {
    s_rtcLog[s_rtcLogCount % sizeof(s_rtcLog)] = op;
    ++s_rtcLogCount;
}

// SD_MMC keeps the card handle protected; a member pointer reaches it.
struct CardAccess : fs::SDMMCFS {
    static sdmmc_card_t* get(fs::SDMMCFS& fs) {
        sdmmc_card_t* fs::SDMMCFS::*member = &CardAccess::_card;
        return fs.*member;
    }
};

// The waiting run to the card. Call with s_lock held.
bool flushLocked() {
    if (!s_cacheBlocks) return true;
    const bool ok = sdmmc_write_sectors(s_card, s_cache, s_cacheLba, s_cacheBlocks) == ESP_OK;
    if (!ok) ++s_errors;
    s_cacheBlocks = 0;
    return ok;
}

bool flush() {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool ok = flushLocked();
    xSemaphoreGive(s_lock);
    return ok;
}

// Writes the run once the computer has paused, so nothing waits long.
void flushTask(void*) {
    for (;;) {
        delay(20);
        if (s_cacheBlocks && millis() - s_lastWriteMs.load() >= FLUSH_IDLE_MS) flush();
    }
}

// Whole blocks only: TinyUSB asks block by block at offset 0.
int32_t onRead(uint32_t lba, uint32_t offset, void* buffer, uint32_t bufsize) {
    if (offset || bufsize % SECTOR || bufsize > BOUNCE_SIZE) { ++s_errors; return -1; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = flushLocked();  // the card, not the run, answers reads
    ok = sdmmc_read_sectors(s_card, s_bounce, lba, bufsize / SECTOR) == ESP_OK && ok;
    xSemaphoreGive(s_lock);
    if (!ok) { ++s_errors; return -1; }
    memcpy(buffer, s_bounce, bufsize);
    s_read += bufsize;
    return int32_t(bufsize);
}

int32_t onWrite(uint32_t lba, uint32_t offset, uint8_t* buffer, uint32_t bufsize) {
    if (offset || bufsize % SECTOR || bufsize > CACHE_SIZE) { ++s_errors; return -1; }
    const uint32_t blocks = bufsize / SECTOR;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = true;
    // Not straight after the run, or no room: the run goes first.
    if (s_cacheBlocks && (lba != s_cacheLba + s_cacheBlocks || (s_cacheBlocks + blocks) * SECTOR > CACHE_SIZE))
        ok = flushLocked();
    if (!s_cacheBlocks) s_cacheLba = lba;
    memcpy(s_cache + size_t(s_cacheBlocks) * SECTOR, buffer, bufsize);
    s_cacheBlocks += blocks;
    s_lastWriteMs = millis();
    xSemaphoreGive(s_lock);
    if (!ok) return -1;
    s_written += bufsize;
    return int32_t(bufsize);
}

// Ejecting sends START STOP UNIT with start off: "diskutil eject" also asks
// to unload (LoEj), Finder's Eject may not. Either way the drive is done.
std::atomic<uint32_t> s_lastStartStop{0};
bool onStartStop(uint8_t power, bool start, bool loadEject) {
    logOp(start ? 0xB1 : 0xB0);  // B1 start, B0 stop
    s_lastStartStop = 0x80000000u | (uint32_t(power) << 8) | (start ? 2u : 0u) | (loadEject ? 1u : 0u);
    if (!start) {
        flush();
        s_ejected = true;
        s_msc.mediaPresent(false);  // or the computer mounts it again
    }
    return true;
}
}  // namespace
}  // namespace MetalioUsbDrive


// SCSI commands the Arduino layer answers itself, for the log.
extern "C" int32_t __real_tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void* buffer, uint16_t bufsize);
extern "C" int32_t __wrap_tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void* buffer, uint16_t bufsize) {
    MetalioUsbDrive::logOp(scsi_cmd[0]);
    return __real_tud_msc_scsi_cb(lun, scsi_cmd, buffer, bufsize);
}

// TinyUSB answers PREVENT ALLOW MEDIUM REMOVAL itself and tells us here.
// macOS locks the medium in when it mounts the drive; Finder's Eject
// unmounts and unlocks it again, without START STOP UNIT. Unlocked after a
// lock means the computer let go.
extern "C" bool tud_msc_prevent_allow_medium_removal_cb(uint8_t, uint8_t prohibit_removal, uint8_t) {
    using namespace MetalioUsbDrive;
    logOp(prohibit_removal ? 0xE1 : 0xE0);  // E1 locked, E0 unlocked
    if (prohibit_removal) s_preventSeen = true;
    else if (s_preventSeen) {
        flush();
        s_ejected = true;
        s_msc.mediaPresent(false);  // or the computer mounts it again
    }
    return true;
}

namespace MetalioUsbDrive {

bool start(String& why) {
    if (s_active) return true;
    s_card = CardAccess::get(SD_MMC);
    if (!s_card) { why = "No memory card"; return false; }
    s_bounce = static_cast<uint8_t*>(heap_caps_aligned_alloc(64, BOUNCE_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    s_cache = static_cast<uint8_t*>(heap_caps_aligned_alloc(128, CACHE_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_lock = xSemaphoreCreateMutex();
    if (!s_bounce || !s_cache || !s_lock) { why = "Not enough memory"; return false; }
    xTaskCreate(flushTask, "UsbDriveFlush", 3072, nullptr, 5, nullptr);
    // From here InkDeck cannot open files on the card: the computer owns it.
    // The card itself stays set up, for the raw block reads and writes.
    esp_vfs_fat_unregister_path("/ebooks");
    const uint32_t sectors = s_card->csd.capacity;
    const uint32_t blockSize = s_card->csd.sector_size;
    Serial.printf("USB drive: %lu blocks of %lu bytes (%llu MB); switching the socket (GPIO36 low)\n",
                  (unsigned long)sectors, (unsigned long)blockSize,
                  (unsigned long long)(uint64_t(sectors) * blockSize / 1048576));
    if (blockSize != SECTOR) { why = "Unusual memory card (block size)"; return false; }
    Serial.flush();
    delay(50);

    s_rtcMagic = RTC_MAGIC;
    s_rtcLogCount = 0;
    s_savedUsbCtrl = REG_READ(LP_SYS_USB_CTRL);
    s_savedUsjConf0 = REG_READ(USJ_CONF0);
    // Switch first, then start USB, then disconnect and connect: the
    // computer sees a fresh device (as the stock firmware does it).
    pinMode(USB_SWITCH_PIN, OUTPUT);
    digitalWrite(USB_SWITCH_PIN, LOW);
    delay(300);
    USB.manufacturerName("InkDeck");
    USB.productName("Metalio reader");
    s_msc.vendorID("InkDeck");
    s_msc.productID("Metalio SD card");
    s_msc.productRevision("1.0");
    s_msc.onRead(onRead);
    s_msc.onWrite(onWrite);
    s_msc.onStartStop(onStartStop);
    s_msc.isWritable(true);
    s_msc.mediaPresent(true);
    if (!s_msc.begin(sectors, SECTOR) || !USB.begin()) { why = "USB did not start"; return false; }
    delay(500);
    tud_disconnect();
    delay(500);
    tud_connect();
    s_active = true;
    return true;
}

void reportLastSession() {
    if (s_rtcMagic != RTC_MAGIC) return;
    s_rtcMagic = 0;
    String ops;
    const uint32_t n = s_rtcLogCount, from = n > sizeof(s_rtcLog) ? n - sizeof(s_rtcLog) : 0;
    for (uint32_t i = from; i < n; ++i) ops += String(s_rtcLog[i % sizeof(s_rtcLog)], HEX) + " ";
    Serial.printf("USB drive: last session ended; %lu other SCSI commands, last: %s\n", (unsigned long)n, ops.c_str());
}

bool active() { return s_active; }
bool mounted() { return s_active && tud_mounted(); }
bool ejected() { return s_ejected; }
uint64_t bytesRead() { return s_read; }
uint64_t bytesWritten() { return s_written; }
uint32_t errors() { return s_errors; }

void finishAndRestart() {
    if (const uint32_t ss = s_lastStartStop.load())
        Serial.printf("USB drive: last START STOP UNIT: power %lu, start %lu, eject %lu\n",
                      (unsigned long)((ss >> 8) & 0xFF), (unsigned long)((ss >> 1) & 1), (unsigned long)(ss & 1));
    if (s_active) {
        flush();  // nothing copied is left behind
        s_msc.mediaPresent(false);
        delay(200);
        tud_disconnect();
        delay(200);
    }
    // The socket back to the serial port, its routing as it was.
    pinMode(USB_SWITCH_PIN, OUTPUT);
    digitalWrite(USB_SWITCH_PIN, HIGH);
    if (s_active) {
        REG_WRITE(LP_SYS_USB_CTRL, s_savedUsbCtrl);
        REG_WRITE(USJ_CONF0, s_savedUsjConf0);
    }
    delay(300);
    ESP.restart();
    for (;;) {}
}

}  // namespace MetalioUsbDrive
#endif
