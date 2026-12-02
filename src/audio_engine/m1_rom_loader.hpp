// SPDX-License-Identifier: GPL-3.0-or-later
//
// Korg M1 4MB Wave ROM Flash -> Octal PSRAM Loader & ROM Table Initializer
// - Allocates 4MB buffer in ESP32-S3-N16R8 Octal PSRAM via Zephyr shared_multi_heap
// - Streams the m1_wave_rom Flash partition into PSRAM once at boot (never accesses Flash in DSP)
// - Generates mathematically matched M1 LUTs & playable fallback DWGS wavetables if Flash is blank

#ifndef ZEPHYR_M1_ROM_LOADER_HPP
#define ZEPHYR_M1_ROM_LOADER_HPP

#include <cstddef>
#include <cstdint>
#include "m1_synth.hpp"

namespace zm1 {

class M1RomLoader {
public:
    static constexpr size_t kWaveRomBytes = 4u * 1024u * 1024u; // 4 MB = 2M x int16_t
    static constexpr size_t kWaveRomWords = kWaveRomBytes / sizeof(int16_t);

    // Allocates 4MB in PSRAM, reads m1_wave_rom partition from Flash, and populates RomTables.
    // Returns true if PSRAM allocation & table init succeeded.
    bool load();

    const m1::RomTables &tables() const noexcept { return rom_; }
    bool has_flash_rom() const noexcept { return has_flash_rom_; }

    // Mutable access to the 100 x 143-byte Program bank (for live editing / user save / SysEx)
    uint8_t *program_bank() noexcept { return programs_; }
    const uint8_t *program(uint8_t index) const noexcept
    {
        return programs_ + (static_cast<size_t>(index % 100) * m1::kProgLen);
    }

    // Decode a Korg M1 7-bit packed single-program SysEx message (F0 42 3n 19 40 ... F7)
    static bool decode_sysex_program(const uint8_t *sysex, size_t len, uint8_t out_prog143[143]);

private:
    void init_math_tables();
    void init_fx_tables();
    void init_fallback_waveforms();
    void init_default_programs();

    int16_t *pcm_psram_ = nullptr;
    bool has_flash_rom_ = false;
    m1::RomTables rom_{};

    // Precomputed LUTs kept in internal SRAM / PSRAM (initialized once at boot)
    static uint8_t      kernel_[4096 * 8];
    static uint16_t     vdf1k_[4096];
    static uint16_t     vdf2k_[4096];
    static int16_t      vdf1t0_[4096];
    static int16_t      vdf2t0_[4096];
    static uint16_t     eg_rise_[256];
    static uint16_t     eg_fall_[256];
    static uint16_t     vel_curve_[256];
    static uint16_t     mg_freq_[100];
    static uint16_t     mg_delay_[100];
    static uint16_t     mg_int_p_[100];
    static uint16_t     mg_int_f_[100];
    static uint16_t     pitch_s_[153];
    static uint16_t     pitch_f_[128];
    static uint16_t     pan_reg_[14];
    static uint16_t     pan_101_[101];
    static uint16_t     delay_start_[100];
    static int8_t       scale_pure_[12];
    static m1::FxTables fx_tables_;

    static m1::Multisound multisounds_[100];
    static m1::Split      splits_[100];
    static m1::DrumSound  drums_[45];
    static uint8_t        programs_[m1::kPrograms * m1::kProgLen];
    static uint8_t        combis_[m1::kCombis * m1::kCombiLen];
    static uint8_t        kits_[4 * m1::kKitLen];
    static uint8_t        global_[21];
};

} // namespace zm1

#endif // ZEPHYR_M1_ROM_LOADER_HPP
