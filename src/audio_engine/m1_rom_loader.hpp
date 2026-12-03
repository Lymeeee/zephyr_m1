// SPDX-License-Identifier: GPL-3.0-or-later
//
// Korg M1 4MB Wave ROM Flash -> Octal PSRAM Loader & ROM Table Initializer
// - Allocates 4MB PCM + ~130KB ROM table block in ESP32-S3-N16R8 Octal PSRAM
//   (leaving internal SRAM free for the 128KB MFX Delay RAM & DMA buffers)
// - Streams the m1_wave_rom Flash partition into PSRAM once at boot
// - Generates mathematically matched M1 LUTs & playable fallback DWGS wavetables if Flash is blank

#ifndef ZEPHYR_M1_ROM_LOADER_HPP
#define ZEPHYR_M1_ROM_LOADER_HPP

#include <cstddef>
#include <cstdint>
#include "m1_synth.hpp"

namespace zm1 {

// All large M1 LUTs & patch banks grouped so they live in 8MB Octal PSRAM
// (cached by ESP32-S3's 64KB L1 Data Cache), keeping internal DRAM0 lean.
struct M1TableBlock {
    uint8_t        kernel[4096 * 8];
    uint16_t       vdf1k[4096];
    uint16_t       vdf2k[4096];
    int16_t        vdf1t0[4096];
    int16_t        vdf2t0[4096];
    uint16_t       eg_rise[256];
    uint16_t       eg_fall[256];
    uint16_t       vel_curve[256];
    uint16_t       mg_freq[100];
    uint16_t       mg_delay[100];
    uint16_t       mg_int_p[100];
    uint16_t       mg_int_f[100];
    uint16_t       pitch_s[153];
    uint16_t       pitch_f[128];
    uint16_t       pan_reg[14];
    uint16_t       pan_101[101];
    uint16_t       delay_start[100];
    int8_t         scale_pure[12];
    m1::FxTables   fx_tables;
    m1::Multisound multisounds[100];
    m1::Split      splits[512];
    m1::DrumSound  drums[45];
    uint8_t        programs[m1::kPrograms * m1::kProgLen];
    uint8_t        combis[m1::kCombis * m1::kCombiLen];
    uint8_t        kits[4 * m1::kKitLen];
    uint8_t        global[21];
};

class M1RomLoader {
public:
    static constexpr size_t kWaveRomBytes = 4u * 1024u * 1024u; // 4 MB = 2M x int16_t
    static constexpr size_t kWaveRomWords = kWaveRomBytes / sizeof(int16_t);

    bool load();

    const m1::RomTables &tables() const noexcept { return rom_; }
    bool has_flash_rom() const noexcept { return has_flash_rom_; }
    bool has_flash_tables() const noexcept { return has_flash_tables_; }

    uint8_t *program_bank() noexcept { return tbl_ ? tbl_->programs : nullptr; }
    const uint8_t *program(uint8_t index) const noexcept
    {
        return tbl_ ? (tbl_->programs + (static_cast<size_t>(index % 100) * m1::kProgLen)) : nullptr;
    }

    static bool decode_sysex_program(const uint8_t *sysex, size_t len, uint8_t out_prog143[143]);

private:
    bool load_flash_tables();
    void init_math_tables();
    void init_fx_tables();
    void init_fallback_waveforms();
    void init_default_programs();

    int16_t      *pcm_psram_        = nullptr;
    M1TableBlock *tbl_              = nullptr;
    bool          has_flash_rom_    = false;
    bool          has_flash_tables_ = false;
    m1::RomTables rom_{};
};

} // namespace zm1

#endif // ZEPHYR_M1_ROM_LOADER_HPP
