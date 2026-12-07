"""Exercise the on-device audio directory reader using NAND page failures."""

from pathlib import Path
from tempfile import TemporaryDirectory
import shutil
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[2]
WZH = ROOT / "main/boards/common/wzh"


class AudioStoreDirectoryTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("g++"), "g++ required")
    def test_recovers_valid_directory_slots_and_keeps_unknown_data_read_only(self):
        headers = {
            "driver/gpio.h": "using gpio_num_t = int;",
            "driver/spi_master.h": "using spi_host_device_t = int;",
            "esp_err.h": """
                using esp_err_t = int;
                constexpr int ESP_OK = 0, ESP_FAIL = -1;
                inline const char* esp_err_to_name(esp_err_t) { return "mock ESP error"; }
            """,
            "esp_heap_caps.h": """
                #include <cstdlib>
                constexpr int MALLOC_CAP_SPIRAM=1, MALLOC_CAP_8BIT=2, MALLOC_CAP_DEFAULT=4;
                inline void* heap_caps_malloc_prefer(size_t size, size_t, ...) { return std::malloc(size); }
                inline void heap_caps_free(void* pointer) { std::free(pointer); }
            """,
            "esp_log.h": """
                template<class... Args> void Log(Args...) {}
                #define ESP_LOGI(...) Log(__VA_ARGS__)
                #define ESP_LOGW(...) Log(__VA_ARGS__)
                #define ESP_LOGE(...) Log(__VA_ARGS__)
            """,
            "esp_random.h": "inline unsigned esp_random() { return 1; }",
            "esp_rom_crc.h": """
                #include <cstdint>
                inline uint32_t esp_rom_crc32_le(uint32_t value, const uint8_t* data, uint32_t length) {
                    while (length--) {
                        value ^= *data++;
                        for (int bit=0; bit<8; ++bit)
                            value = (value >> 1) ^ ((value & 1) ? 0xedb88320u : 0);
                    }
                    return value;
                }
            """,
            "freertos/FreeRTOS.h": "constexpr int pdPASS=1;",
            "freertos/task.h": """
                inline int xTaskCreate(void(*)(void*), const char*, unsigned, void*, int, void*) { return 0; }
                inline void vTaskDelete(void*) {}
            """,
        }
        program = r"""
#include <cassert>
#include <cstring>
#include <set>
#include <vector>
#include "esp_rom_crc.h"
#include "wzh_audio_store.h"

using wzh::AudioStore;
constexpr uint32_t kEraseSize = 128 * 1024, kPage = 2048, kSlot = 4096;
std::vector<uint8_t> flash(2 * kEraseSize, 0xff);
std::set<uint32_t> unreadable_pages;
unsigned write_calls = 0;
bool present = true;

namespace wzh {
const ProductConfig& Product() {
    static const ProductConfig product{};
    return product;
}
}

esp_err_t wzh_flash_init(const wzh_flash_pins_t*) { return present ? ESP_OK : ESP_FAIL; }
wzh_flash_type_t wzh_flash_type() { return WZH_FLASH_NAND_W25N01GV; }
const char* wzh_flash_type_name() { return "mock NAND"; }
uint64_t wzh_flash_capacity() { return flash.size(); }
uint32_t wzh_flash_erase_size() { return kEraseSize; }
uint32_t wzh_flash_program_size() { return kPage; }
const uint8_t* wzh_flash_jedec_id() { static const uint8_t id[]{0xef, 0xaa, 0x21}; return id; }
esp_err_t wzh_flash_unit_ok(uint32_t, bool* ok) { *ok = true; return ESP_OK; }
esp_err_t wzh_flash_read(uint32_t address, void* buffer, size_t length) {
    assert(length && address + length <= flash.size());
    for (uint32_t page = address / kPage; page <= (address + length - 1) / kPage; ++page) {
        if (unreadable_pages.count(page))
            return ESP_FAIL;
    }
    std::memcpy(buffer, flash.data() + address, length);
    return ESP_OK;
}
esp_err_t wzh_flash_write(uint32_t, const uint8_t*, size_t) { ++write_calls; return ESP_FAIL; }
esp_err_t wzh_flash_erase_unit(uint32_t) { ++write_calls; return ESP_FAIL; }
esp_err_t wzh_flash_erase_all() { ++write_calls; return ESP_FAIL; }

void put(uint8_t* data, uint32_t value) { std::memcpy(data, &value, sizeof(value)); }

void entry(uint8_t* data) {
    std::memset(data, 0, 96);
    std::memcpy(data, "old-audio", 9);
    put(data + 68, 456);
    put(data + 72, 48000);
    std::memcpy(data + 80, "animal", 6);
}

void toc_v3(unsigned slot, uint32_t count) {
    auto* data = flash.data() + slot * kSlot;
    if (count)
        entry(data + 32);
    put(data, 0x33485a57);
    put(data + 4, 3);
    put(data + 8, slot + 1);
    put(data + 12, count);
    auto crc = esp_rom_crc32_le(0, data + 32, count * 96);
    put(data + 16, esp_rom_crc32_le(crc, data + 8, 4));
}

void reset() {
    std::fill(flash.begin(), flash.end(), 0xff);
    unreadable_pages.clear();
}

int main() {
    {
        toc_v3(2, 1);
        unreadable_pages = {0, 5};  // An earlier slot and unused page of the valid slot.
        AudioStore store;
        assert(store.Init());
        const auto status = store.GetDirectoryStatus();
        assert(status.layout == AudioStore::Layout::kV3 && status.file_count == 1);
        assert(store.FindByName("old-audio") == 0);
        assert(store.free_bytes() == 0); // The last data block is occupied.
    }
    reset();
    {
        auto* data = flash.data();
        put(data, 0x41444e50);
        put(data + 4, 2);
        put(data + 8, 1);
        entry(data + 12);
        unreadable_pages = {1};  // The v2 directory ends in page 0.
        AudioStore store;
        assert(store.Init());
        assert(store.GetDirectoryStatus().layout == AudioStore::Layout::kLegacy);
        assert(store.GetDirectoryStatus().file_count == 1);
    }
    reset();
    {
        AudioStore store;
        assert(store.Init());
        assert(store.GetDirectoryStatus().layout == AudioStore::Layout::kEmpty);
        assert(store.free_bytes() == flash.size() - kEraseSize);
        assert(store.GetDirectoryStatus().file_count == 0);
    }
    std::memcpy(flash.data() + kEraseSize, "OggS", 4);  // Audio bytes survive the missing directory.
    {
        AudioStore store;
        assert(!store.Init());
        assert(store.GetDirectoryStatus().layout == AudioStore::Layout::kUnreadable);
        assert(store.GetDirectoryStatus().file_count < 0);
        assert(store.free_bytes() == 0);
        bool fetched = false;
        assert(!store.WriteFile("replace", 400, 48000, 10, "animal",
                                [&](uint8_t*, size_t) { fetched = true; return 0; }));
        assert(!fetched);
        toc_v3(1, 1);
        store.RetryUnreadableDirectory();
        assert(store.GetDirectoryStatus().file_count == 1);
    }
    {
        toc_v3(1, 0);  // A committed empty directory after normal deletions is still valid.
        AudioStore store;
        assert(store.Init());
        assert(store.GetDirectoryStatus().layout == AudioStore::Layout::kV3);
        assert(store.GetDirectoryStatus().file_count == 0);
    }
    reset();
    {
        toc_v3(1, 1);
        flash[kSlot + 16] ^= 1;  // CRC cannot be verified.
        AudioStore store;
        assert(!store.Init());
        assert(store.GetDirectoryStatus().file_count < 0);
    }
    reset();
    {
        for (unsigned i = 0; i < kEraseSize / kSlot; ++i)
            toc_v3(i, 1);
        AudioStore store;
        assert(store.Init());
        unreadable_pages.insert(6); // A read error must not trigger directory compaction.
        assert(!store.DeleteFile("old-audio"));
        assert(write_calls == 0 && store.GetDirectoryStatus().file_count == 1);
        unreadable_pages.clear();
        assert(!store.DeleteFile("old-audio")); // Mock erase now fails on a truly full directory.
        assert(write_calls == 1 && store.GetDirectoryStatus().file_count < 0);
        store.RetryUnreadableDirectory();
        assert(store.GetDirectoryStatus().file_count == 1);
    }
    present = false;
    AudioStore absent;
    assert(!absent.Init());
    assert(absent.GetDirectoryStatus().file_count < 0 && absent.free_bytes() == 0);
    assert(write_calls == 1);
}
"""
        with TemporaryDirectory() as directory:
            path = Path(directory)
            for name, body in headers.items():
                header = path / name
                header.parent.mkdir(parents=True, exist_ok=True)
                header.write_text("#pragma once\n" + body)
            source = path / "test.cc"
            source.write_text(program)
            test = path / "test"
            result = subprocess.run(
                ["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(path),
                 "-I", str(WZH), str(source), str(WZH / "wzh_audio_store.cc"), "-o", str(test)],
                capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([str(test)], check=True, timeout=10)

