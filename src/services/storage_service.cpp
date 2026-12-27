#include "services/storage_service.h"
#include "config/pins.h"
#include <Preferences.h>
#include <LittleFS.h>
#include <SD_MMC.h>
#include <atomic>
#include <mutex>

static std::atomic<int> current_device{0};
static std::atomic<bool> flash_mounted{false};
static std::atomic<bool> sd_mounted{false};
static std::mutex sd_mount_mutex;

void storage_init() {
    Preferences prefs;
    if (!prefs.begin("storage", true)) return;
    const int stored = prefs.getInt("device", 0);
    prefs.end();
    if (stored == 0 || stored == 1) {
        current_device = stored;
    } else {
        Serial.printf("Unknown storage device: %d\n", stored);
    }
}

int storage_get() {
    return current_device;
}

bool storage_is_available(int device) {
    if (device == 0) return flash_mounted;
    return device == 1 && sd_mounted;
}

bool storage_prepare(int device) {
    if (device != 1) return storage_is_available(device);
    const std::lock_guard<std::mutex> lock(sd_mount_mutex);
    if (sd_mounted) return true;

    const bool ready = SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0) &&
                       SD_MMC.begin("/sdcard", true, false, SDMMC_FREQ_DEFAULT) &&
                       SD_MMC.cardType() != CARD_NONE;
    sd_mounted = ready;
    if (ready) {
        Serial.printf("microSD: mounted, %llu MiB\n", (unsigned long long)(SD_MMC.cardSize() / (1024 * 1024)));
    } else {
        Serial.println("microSD: mount failed");
    }
    return ready;
}

void storage_mount_filesystems() {
    flash_mounted = LittleFS.begin(true);
    if (flash_mounted) {
        Serial.printf("LittleFS: %u KiB free\n", (unsigned)(storage_flash_free_bytes() / 1024));
    }
    storage_prepare(1);
    Serial.printf("Storage selected: %s%s\n", storage_get() == 1 ? "microSD" : "Flash",
                  storage_is_available(storage_get()) ? "" : " (unavailable)");
}

bool storage_set(int device) {
    if (!storage_prepare(device)) return false;
    if (device == current_device) return true;

    Preferences prefs;
    if (!prefs.begin("storage", false)) return false;
    const bool saved = prefs.putInt("device", device) == sizeof(int);
    prefs.end();
    if (!saved) {
        Serial.println("Storage selection could not be saved");
        return false;
    }
    current_device = device;
    Serial.printf("Storage selected: %s\n", device == 1 ? "microSD" : "Flash");
    return true;
}

size_t storage_flash_free_bytes() {
    const size_t total = LittleFS.totalBytes();
    const size_t used = LittleFS.usedBytes();
    return used < total ? total - used : 0;
}

bool storage_flash_can_write(size_t bytes) {
    // LittleFS in Arduino 2.0.17 can panic instead of returning ENOSPC.
    // Leave room for block overhead, directory updates and small parallel writes.
    constexpr size_t reserve = 64 * 1024;
    const size_t available = storage_flash_free_bytes();
    return available >= reserve && bytes <= available - reserve;
}
