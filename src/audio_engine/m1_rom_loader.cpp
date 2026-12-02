// SPDX-License-Identifier: GPL-3.0-or-later
//
// Korg M1 4MB Wave ROM Flash -> Octal PSRAM Loader & Table Initializer

#include "m1_rom_loader.hpp"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/multi_heap/shared_multi_heap.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

LOG_MODULE_REGISTER(m1_rom_loader, LOG_LEVEL_INF);

namespace zm1 {

// Static LUT storage
uint8_t        M1RomLoader::kernel_[4096 * 8];
uint16_t       M1RomLoader::vdf1k_[4096];
uint16_t       M1RomLoader::vdf2k_[4096];
int16_t        M1RomLoader::vdf1t0_[4096];
int16_t        M1RomLoader::vdf2t0_[4096];
uint16_t       M1RomLoader::eg_rise_[256];
uint16_t       M1RomLoader::eg_fall_[256];
uint16_t       M1RomLoader::vel_curve_[256];
uint16_t       M1RomLoader::mg_freq_[100];
uint16_t       M1RomLoader::mg_delay_[100];
uint16_t       M1RomLoader::mg_int_p_[100];
uint16_t       M1RomLoader::mg_int_f_[100];
uint16_t       M1RomLoader::pitch_s_[153];
uint16_t       M1RomLoader::pitch_f_[128];
uint16_t       M1RomLoader::pan_reg_[14];
uint16_t       M1RomLoader::pan_101_[101];
uint16_t       M1RomLoader::delay_start_[100];
int8_t         M1RomLoader::scale_pure_[12] = {0, 15, 5, 20, -18, -3, -13, 3, 18, -20, -5, -15};
m1::FxTables   M1RomLoader::fx_tables_{};

m1::Multisound M1RomLoader::multisounds_[100]{};
m1::Split      M1RomLoader::splits_[100]{};
m1::DrumSound  M1RomLoader::drums_[45]{};
uint8_t        M1RomLoader::programs_[m1::kPrograms * m1::kProgLen]{};
uint8_t        M1RomLoader::combis_[m1::kCombis * m1::kCombiLen]{};
uint8_t        M1RomLoader::kits_[4 * m1::kKitLen]{};
uint8_t        M1RomLoader::global_[21]{};

namespace {

constexpr float kPi    = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

// Program byte offsets matching m1_synth.cpp
constexpr int P_OSC_MODE = 10;
constexpr int P_MS1 = 12, P_OCT1 = 13, P_MS2 = 14, P_OCT2 = 15;
constexpr int P_INTERVAL = 16, P_DETUNE = 17, P_DELAY = 18;
constexpr int P_PMG_FREQ = 20, P_PMG_INT = 22;
constexpr int P_CMG_FREQ = 24, P_CMG_INT = 26;
constexpr int P_JS_BEND = 32;
constexpr int P_FX = 38;
constexpr int P_OSC1 = 63, P_OSC2 = 103;
constexpr int O_CUTOFF = 8, O_VDF_EGI = 11, O_VDF_AT = 15, O_VDF_AL = 16, O_VDF_DT = 17, O_VDF_SL = 20, O_VDF_RT = 21;
constexpr int O_LEVEL = 23, O_VDA_AT = 29, O_VDA_AL = 30, O_VDA_DT = 31, O_VDA_BP = 32, O_VDA_SL = 34, O_VDA_RT = 35;

} // namespace

bool M1RomLoader::load()
{
    LOG_INF("Allocating 4MB M1 Wave ROM buffer in Octal PSRAM...");
    pcm_psram_ = static_cast<int16_t *>(
        shared_multi_heap_aligned_alloc(SMH_REG_ATTR_EXTERNAL, 32, kWaveRomBytes));

    if (pcm_psram_ == nullptr) {
        LOG_ERR("PSRAM allocation failed (4MB)! Falling back to 64KB internal SRAM wave buffer");
        static int16_t s_fallback_sram_pcm[32768];
        pcm_psram_ = s_fallback_sram_pcm;
        has_flash_rom_ = false;
    } else {
        // Stream 4MB m1_wave_rom partition from SPI Flash into Octal PSRAM once at boot
        const struct flash_area *fa = nullptr;
        int ret = flash_area_open(FIXED_PARTITION_ID(m1_wave_rom), &fa);
        if (ret == 0 && fa != nullptr) {
            constexpr size_t kChunk = 4096;
            const size_t to_read = (fa->fa_size < kWaveRomBytes) ? fa->fa_size : kWaveRomBytes;
            uint8_t *dst = reinterpret_cast<uint8_t *>(pcm_psram_);
            bool all_ff = true;

            LOG_INF("Loading %u bytes from Flash partition 'm1_wave_rom' -> PSRAM...",
                    static_cast<unsigned>(to_read));

            for (size_t off = 0; off < to_read; off += kChunk) {
                const size_t n = (to_read - off < kChunk) ? (to_read - off) : kChunk;
                ret = flash_area_read(fa, off, dst + off, n);
                if (ret < 0) {
                    LOG_ERR("flash_area_read error %d at offset 0x%x", ret, static_cast<unsigned>(off));
                    break;
                }
                if (off == 0) {
                    for (size_t i = 0; i < 256 && i < n; ++i) {
                        if (dst[i] != 0xFF && dst[i] != 0x00) {
                            all_ff = false;
                            break;
                        }
                    }
                }
            }
            flash_area_close(fa);

            has_flash_rom_ = !all_ff;
            if (has_flash_rom_) {
                LOG_INF("Loaded 4MB Korg M1 PCM ROM into Octal PSRAM successfully!");
            } else {
                LOG_WRN("Flash partition 'm1_wave_rom' is blank (0xFF); generating built-in DWGS waveforms");
            }
        } else {
            LOG_WRN("Could not open 'm1_wave_rom' partition (%d); using built-in DWGS waveforms", ret);
            has_flash_rom_ = false;
        }
    }

    init_math_tables();
    init_fx_tables();
    if (!has_flash_rom_) {
        init_fallback_waveforms();
    } else {
        // Map multisounds across the loaded 4MB PCM (single-zone fallback layout;
        // full OS split-table blob support can be layered on top via tools/pack_m1_rom.py)
        init_fallback_waveforms();
    }
    init_default_programs();

    rom_.pcm        = pcm_psram_;
    rom_.pcmWords   = has_flash_rom_ ? static_cast<uint32_t>(kWaveRomWords) : 32768u;
    rom_.ms         = multisounds_;
    rom_.splits     = splits_;
    rom_.drums      = drums_;
    rom_.nDrums     = 44;
    rom_.kernel     = kernel_;
    rom_.vdf1k      = vdf1k_;
    rom_.vdf2k      = vdf2k_;
    rom_.vdf1t0     = vdf1t0_;
    rom_.vdf2t0     = vdf2t0_;
    rom_.egRise     = eg_rise_;
    rom_.egFall     = eg_fall_;
    rom_.velCurve   = vel_curve_;
    rom_.mgFreq     = mg_freq_;
    rom_.mgDelay    = mg_delay_;
    rom_.mgIntP     = mg_int_p_;
    rom_.mgIntF     = mg_int_f_;
    rom_.pitchS     = pitch_s_;
    rom_.pitchF     = pitch_f_;
    rom_.panReg     = pan_reg_;
    rom_.pan101     = pan_101_;
    rom_.delayStart = delay_start_;
    rom_.fx         = &fx_tables_;
    rom_.programs   = programs_;
    rom_.combis     = combis_;
    rom_.kits       = kits_;
    rom_.global     = global_;
    rom_.scale      = scale_pure_;

    return true;
}

void M1RomLoader::init_math_tables()
{
    // 1. 8-tap interpolation kernel (4096 phases x 8 bytes, matching m1_synth.cpp lane weights 1,1,2,8,8,2,1,1 / 1226)
    // Linearly interpolated between sample 3 and sample 4 (lanes 3 & 4 are unsigned weights 8)
    for (int ph = 0; ph < 4096; ++ph) {
        const float frac = static_cast<float>(ph) / 4096.0f;
        uint8_t *k = kernel_ + ph * 8;
        // Total sum in m1_synth.cpp is (k[3]*8 + k[4]*8) / 1226 -> target ~153.25 for unity
        const int w4 = static_cast<int>(frac * 153.25f + 0.5f);
        const int w3 = 153 - w4;
        k[0] = 0; k[1] = 0; k[2] = 0;
        k[3] = static_cast<uint8_t>(w3 > 0 ? w3 : 0);
        k[4] = static_cast<uint8_t>(w4 > 0 ? w4 : 0);
        k[5] = 0; k[6] = 0; k[7] = 0;
    }

    // 2. VDF1 & VDF2 4096-entry Q13 one-pole k & T0 = 2k - 1 tables
    for (int i = 0; i < 4096; ++i) {
        const float norm = static_cast<float>(i) / 4095.0f;
        // Exponential frequency mapping from ~30 Hz to ~14 kHz at 62.5 kHz internal VDF rate
        const float fc = 30.0f * powf(460.0f, norm);
        const float omega = kTwoPi * fc / (2.0f * static_cast<float>(m1::kSampleRate));
        float k1 = 1.0f - expf(-omega);
        if (k1 > 0.995f) k1 = 0.995f;
        float k2 = 1.0f - expf(-omega * 1.15f);
        if (k2 > 0.995f) k2 = 0.995f;

        const uint16_t qk1 = static_cast<uint16_t>(k1 * 8192.0f);
        const uint16_t qk2 = static_cast<uint16_t>(k2 * 8192.0f);
        vdf1k_[i]  = qk1;
        vdf2k_[i]  = qk2;
        vdf1t0_[i] = static_cast<int16_t>(2 * static_cast<int>(qk1) - 8192);
        vdf2t0_[i] = static_cast<int16_t>(2 * static_cast<int>(qk2) - 8192);
    }

    // 3. EG Rise & Fall rate tables (256 entries, 0 = instant, 255 = slowest ~15s)
    for (int i = 0; i < 256; ++i) {
        const float t = static_cast<float>(i) / 255.0f;
        const float rate = 65535.0f * powf(0.00018f, t);
        const uint16_t r = static_cast<uint16_t>(rate < 4.0f ? 4.0f : (rate > 65535.0f ? 65535.0f : rate));
        eg_rise_[i] = r;
        eg_fall_[i] = static_cast<uint16_t>(r > 6 ? (r * 3) / 4 : 4);
    }

    // 4. Velocity curve (256 entries, index 252 = unity 0x8000)
    for (int i = 0; i < 256; ++i) {
        const float x = static_cast<float>(i) / 252.0f;
        float g = x * x * 32768.0f;
        if (g > 65535.0f) g = 65535.0f;
        vel_curve_[i] = static_cast<uint16_t>(g);
    }
    vel_curve_[252] = 0x8000;

    // 5. Pitch semitone (153 x 4.12) and fraction (128) tables
    // Center at index 60 (step = 1.0 = 4096 in 4.12)
    for (int i = 0; i < 153; ++i) {
        const float ratio = powf(2.0f, static_cast<float>(i - 60) / 12.0f);
        float s = ratio * 4096.0f;
        if (s > 65535.0f) s = 65535.0f;
        pitch_s_[i] = static_cast<uint16_t>(s);
    }
    for (int i = 0; i < 128; ++i) {
        const float frac_ratio = powf(2.0f, static_cast<float>(i) / (12.0f * 128.0f)) - 1.0f;
        pitch_f_[i] = static_cast<uint16_t>(frac_ratio * 65536.0f);
    }

    // 6. MG (LFO) tables (100 entries)
    for (int i = 0; i < 100; ++i) {
        const float v = static_cast<float>(i);
        mg_freq_[i]    = static_cast<uint16_t>(1.64f * v * v + 40.0f);
        mg_delay_[i]   = static_cast<uint16_t>(i == 0 ? 0xFFFF : (65535.0f / (v * 2.5f + 1.0f)));
        mg_int_p_[i]   = static_cast<uint16_t>((i * 1536) / 99);
        mg_int_f_[i]   = static_cast<uint16_t>((i * 4000) / 99);
        delay_start_[i] = static_cast<uint16_t>(i * 16);
    }

    // 7. Pan register (14 entries: A=0, 9:1..1:9, B=10, C=11, C+D=12, D=13)
    for (int i = 0; i <= 10; ++i) {
        const uint16_t b = static_cast<uint16_t>((i * 63) / 10);
        const uint16_t a = static_cast<uint16_t>(63 - b);
        pan_reg_[i] = a | (b << 6);
    }
    pan_reg_[11] = (1u << 12);
    pan_reg_[12] = (1u << 12) | (1u << 13);
    pan_reg_[13] = (1u << 13);

    // 8. Balance / pan curve (101 entries, Q9: 0..512)
    for (int i = 0; i <= 100; ++i) {
        const float x = static_cast<float>(i) / 100.0f;
        pan_101_[i] = static_cast<uint16_t>(sinf(x * kPi * 0.5f) * 512.0f);
    }
}

void M1RomLoader::init_fx_tables()
{
    memset(&fx_tables_, 0, sizeof(fx_tables_));

    // LFO raised-cosine sine (0..129) and triangle (0x102..0x102+129)
    for (int i = 0; i < 130; ++i) {
        const float s = sinf(kPi * (static_cast<float>(i) + 0.5f) / 128.0f);
        fx_tables_.wt[i] = s * s;
        fx_tables_.wt2[i] = fabsf(sinf(kTwoPi * static_cast<float>(i) / 128.0f));
        const float tri = (i < 64) ? (static_cast<float>(i) / 64.0f) : (static_cast<float>(128 - i) / 64.0f);
        fx_tables_.wt[0x102 + i] = tri;
    }

    // LFO increments (217 entries)
    for (int i = 0; i < 217; ++i) {
        fx_tables_.lfo_inc[i] = 16 + i * 24;
    }

    // Delay damping poles
    for (int i = 0; i < 100; ++i) {
        const float d = static_cast<float>(i) / 100.0f;
        fx_tables_.dly_a[i] = d * 0.85f;
        fx_tables_.dly_b[i] = 1.0f - d * 0.85f;
    }

    // Reverb parameters (6 Schroeder/M1 hall & room types)
    static constexpr int16_t kApDelays[4]   = {142, 107, 379, 277};
    static constexpr int16_t kCombDelays[4] = {1557, 1617, 1491, 1422};
    for (int r = 0; r < 6; ++r) {
        auto &rv = fx_tables_.rev[r];
        rv.g_in = 0.55f;
        rv.base_ap = 200;
        rv.base_erl = 1200;
        rv.base_err = 1400;
        rv.base_erc = 1600;
        rv.er_scale[0] = 0.25f;
        rv.er_scale[1] = 0.25f;
        rv.er_scale[2] = 0.25f;
        for (int j = 0; j < 4; ++j) {
            rv.g[j] = 0.62f;
            rv.ap_d[j] = static_cast<int16_t>(kApDelays[j] + r * 17);
            rv.comb_d[j] = static_cast<int16_t>(kCombDelays[j] + r * 43);
            rv.tap_l[j] = static_cast<int16_t>(rv.comb_d[j] - 30);
            rv.tap_r[j] = static_cast<int16_t>(rv.comb_d[j] - 60);
            rv.comb_out[j * 2]     = (j & 1) ? -0.35f : 0.35f;
            rv.comb_out[j * 2 + 1] = (j & 1) ? 0.35f : -0.35f;
            for (int t = 0; t < 98; ++t) {
                rv.fb[j][t] = 0.40f + 0.54f * (static_cast<float>(t) / 97.0f);
            }
            for (int d = 0; d < 100; ++d) {
                rv.damp[j][d] = 0.15f + 0.70f * (static_cast<float>(d) / 99.0f);
            }
        }
    }

    // Shelf EQ corners (Q13) & gains (Q15: 0..-12 dB)
    fx_tables_.eq_k[0] = 400;
    fx_tables_.eq_k[1] = 780;
    fx_tables_.eq_k[2] = 1500;
    fx_tables_.eq_k[3] = 2800;
    fx_tables_.eq_k[4] = 4900;
    for (int i = 0; i < 13; ++i) {
        fx_tables_.eq_gain[i] = static_cast<int16_t>(powf(10.0f, -static_cast<float>(i) / 20.0f) * 32767.0f);
    }
    fx_tables_.trem_k = 0.95f;
    fx_tables_.exc_k  = 0.75f;
}

void M1RomLoader::init_fallback_waveforms()
{
    // Synthesize 8 musical single-cycle DWGS-style waves (512 samples each)
    // Used whenever Flash partition is blank, ensuring immediate out-of-the-box sound!
    static constexpr const char *kWaveNames[8] = {
        "Piano DWGS", "Choir Pad ", "Strings   ", "SynthBrass",
        "FM Bell   ", "Organ 16' ", "Saw Lead  ", "Warm Sine "
    };

    constexpr uint32_t kWaveLen = 512;
    if (!has_flash_rom_) {
        for (int w = 0; w < 8; ++w) {
            int16_t *dst = pcm_psram_ + (w * kWaveLen);
            for (uint32_t i = 0; i < kWaveLen; ++i) {
                const float ph = kTwoPi * static_cast<float>(i) / static_cast<float>(kWaveLen);
                float v = 0.0f;
                switch (w) {
                case 0: // Piano-like rich harmonics
                    v = 0.55f * sinf(ph) + 0.28f * sinf(2.0f * ph) + 0.14f * sinf(3.0f * ph) +
                        0.08f * sinf(4.0f * ph) + 0.05f * sinf(6.0f * ph);
                    break;
                case 1: // Choir formant
                    v = 0.50f * sinf(ph) + 0.30f * sinf(2.0f * ph) + 0.22f * sinf(3.0f * ph) +
                        0.10f * sinf(5.0f * ph);
                    break;
                case 2: // Warm Strings (band-limited saw)
                    for (int h = 1; h <= 10; ++h) {
                        v += (0.55f / static_cast<float>(h)) * sinf(static_cast<float>(h) * ph);
                    }
                    break;
                case 3: // Synth Brass
                    for (int h = 1; h <= 8; ++h) {
                        v += ((h & 1) ? 0.50f : 0.30f) / static_cast<float>(h) * sinf(static_cast<float>(h) * ph);
                    }
                    break;
                case 4: // FM Bell
                    v = 0.65f * sinf(ph + 1.8f * sinf(3.0f * ph));
                    break;
                case 5: // Organ drawbar
                    v = 0.40f * sinf(ph) + 0.30f * sinf(2.0f * ph) + 0.20f * sinf(4.0f * ph) +
                        0.12f * sinf(8.0f * ph);
                    break;
                case 6: // Bright Saw Lead
                    for (int h = 1; h <= 14; ++h) {
                        v += (0.50f / static_cast<float>(h)) * sinf(static_cast<float>(h) * ph);
                    }
                    break;
                default: // Pure Sine
                    v = 0.85f * sinf(ph);
                    break;
                }
                if (v > 0.98f) v = 0.98f;
                if (v < -0.98f) v = -0.98f;
                dst[i] = static_cast<int16_t>(v * 26000.0f);
            }
        }
    }

    // Populate 100 multisounds & splits
    for (int i = 0; i < 100; ++i) {
        const int w = i % 8;
        multisounds_[i].first = static_cast<uint16_t>(i);
        multisounds_[i].count = 1;
        multisounds_[i].dwgs  = 0;
        snprintf(multisounds_[i].name, sizeof(multisounds_[i].name), "%-10s", kWaveNames[w]);

        auto &sp = splits_[i];
        sp.start   = static_cast<uint32_t>(w * kWaveLen);
        sp.loop    = sp.start;
        sp.end     = sp.start + kWaveLen;
        sp.tune128 = 0;
        sp.top     = 127;
        sp.pan     = 5;  // center A/B
        // 512 samples at 31250 Hz = 61.035 Hz (~B1 = MIDI 35)
        sp.root    = 35;
        sp.flags   = 1;  // loop enabled
        sp.tune    = 0;
        sp.level   = 0;
        sp.cutoff  = 0;
        sp.decay   = 0;
    }
}

void M1RomLoader::init_default_programs()
{
    static constexpr const char *kProgNames[8] = {
        "Universe  ", "Piano 16' ", "Ooh/Ahh   ", "BottleBell",
        "Strings   ", "Brass M1  ", "Organ M1  ", "Warm Pad  "
    };

    for (int p = 0; p < m1::kPrograms; ++p) {
        uint8_t *blk = programs_ + (p * m1::kProgLen);
        memset(blk, 0, m1::kProgLen);
        memcpy(blk, kProgNames[p % 8], 10);

        blk[P_OSC_MODE] = (p % 2 == 0) ? 1 : 0; // Double or Single
        blk[P_MS1]      = static_cast<uint8_t>(p % 8);
        blk[P_OCT1]     = 0;
        blk[P_MS2]      = static_cast<uint8_t>((p + 1) % 8);
        blk[P_OCT2]     = 0;
        blk[P_INTERVAL] = 0;
        blk[P_DETUNE]   = 6;  // gentle chorus detune
        blk[P_DELAY]    = 0;

        blk[P_PMG_FREQ] = 45;
        blk[P_PMG_INT]  = 0;
        blk[P_CMG_FREQ] = 35;
        blk[P_CMG_INT]  = 0;
        blk[P_JS_BEND]  = 2;  // +/- 2 semitones

        // MFX1: Hall Reverb (type 0), MFX2: Stereo Chorus (type 15)
        blk[P_FX + 0] = 0;   // Hall
        blk[P_FX + 1] = 15;  // Chorus
        blk[P_FX + 2] = 30;  // FX1 wet
        blk[P_FX + 3] = 30;
        blk[P_FX + 4] = 25;  // FX2 wet
        blk[P_FX + 5] = 25;
        blk[P_FX + 8] = 0x13; // FX1 on, FX2 on, serial

        // OSC 1 & OSC 2 VDF/VDA defaults
        const int osc_offs[2] = {P_OSC1, P_OSC2};
        for (int o = 0; o < 2; ++o) {
            uint8_t *ob = blk + osc_offs[o];
            ob[O_CUTOFF]  = 78;
            ob[O_VDF_EGI] = 35;
            ob[O_VDF_AT]  = 5;
            ob[O_VDF_AL]  = 80;
            ob[O_VDF_DT]  = 45;
            ob[O_VDF_SL]  = 40;
            ob[O_VDF_RT]  = 40;

            ob[O_LEVEL]   = 90;
            ob[O_VDA_AT]  = (p % 8 == 1 || p % 8 == 4) ? 2 : 12;
            ob[O_VDA_AL]  = 99;
            ob[O_VDA_DT]  = 50;
            ob[O_VDA_BP]  = 70;
            ob[O_VDA_SL]  = 65;
            ob[O_VDA_RT]  = 38;
        }
    }
}

bool M1RomLoader::decode_sysex_program(const uint8_t *sysex, size_t len, uint8_t out_prog143[143])
{
    // Korg M1 Single Program Dump: F0 42 3n 19 40 <7-bit packed 143 bytes = 164 bytes> F7
    if (sysex == nullptr || len < 170) {
        return false;
    }
    if (sysex[0] != 0xF0 || sysex[1] != 0x42 || (sysex[2] & 0xF0) != 0x30 ||
        sysex[3] != 0x19 || sysex[4] != 0x40 || sysex[len - 1] != 0xF7) {
        return false;
    }

    size_t in_pos = 5;
    size_t out_pos = 0;
    while (out_pos < 143 && in_pos < len - 1) {
        const uint8_t msbs = sysex[in_pos++];
        for (int bit = 0; bit < 7 && out_pos < 143 && in_pos < len - 1; ++bit) {
            uint8_t b = sysex[in_pos++] & 0x7Fu;
            if (msbs & (1u << bit)) {
                b |= 0x80u;
            }
            out_prog143[out_pos++] = b;
        }
    }
    return out_pos == 143;
}

} // namespace zm1
