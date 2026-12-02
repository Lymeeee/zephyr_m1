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

namespace {

constexpr float kPi    = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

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

constexpr int8_t kPureScaleInit[12] = {0, 15, 5, 20, -18, -3, -13, 3, 18, -20, -5, -15};

} // namespace

bool M1RomLoader::load()
{
    LOG_INF("Allocating M1 ROM tables (%u KB) & 4MB Wave ROM in Octal PSRAM...",
            static_cast<unsigned>(sizeof(M1TableBlock) / 1024u));

    tbl_ = static_cast<M1TableBlock *>(
        shared_multi_heap_aligned_alloc(SMH_REG_ATTR_EXTERNAL, 32, sizeof(M1TableBlock)));
    if (tbl_ == nullptr) {
        LOG_ERR("PSRAM allocation failed for M1TableBlock!");
        return false;
    }
    memset(tbl_, 0, sizeof(M1TableBlock));
    memcpy(tbl_->scale_pure, kPureScaleInit, sizeof(kPureScaleInit));

    pcm_psram_ = static_cast<int16_t *>(
        shared_multi_heap_aligned_alloc(SMH_REG_ATTR_EXTERNAL, 32, kWaveRomBytes));

    if (pcm_psram_ == nullptr) {
        LOG_ERR("PSRAM allocation failed (4MB)! Falling back to 8KB internal SRAM wave buffer");
        static int16_t s_fallback_sram_pcm[4096];
        pcm_psram_ = s_fallback_sram_pcm;
        has_flash_rom_ = false;
    } else {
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
    init_fallback_waveforms();
    init_default_programs();

    rom_.pcm        = pcm_psram_;
    rom_.pcmWords   = has_flash_rom_ ? static_cast<uint32_t>(kWaveRomWords) : 4096u;
    rom_.ms         = tbl_->multisounds;
    rom_.splits     = tbl_->splits;
    rom_.drums      = tbl_->drums;
    rom_.nDrums     = 44;
    rom_.kernel     = tbl_->kernel;
    rom_.vdf1k      = tbl_->vdf1k;
    rom_.vdf2k      = tbl_->vdf2k;
    rom_.vdf1t0     = tbl_->vdf1t0;
    rom_.vdf2t0     = tbl_->vdf2t0;
    rom_.egRise     = tbl_->eg_rise;
    rom_.egFall     = tbl_->eg_fall;
    rom_.velCurve   = tbl_->vel_curve;
    rom_.mgFreq     = tbl_->mg_freq;
    rom_.mgDelay    = tbl_->mg_delay;
    rom_.mgIntP     = tbl_->mg_int_p;
    rom_.mgIntF     = tbl_->mg_int_f;
    rom_.pitchS     = tbl_->pitch_s;
    rom_.pitchF     = tbl_->pitch_f;
    rom_.panReg     = tbl_->pan_reg;
    rom_.pan101     = tbl_->pan_101;
    rom_.delayStart = tbl_->delay_start;
    rom_.fx         = &tbl_->fx_tables;
    rom_.programs   = tbl_->programs;
    rom_.combis     = tbl_->combis;
    rom_.kits       = tbl_->kits;
    rom_.global     = tbl_->global;
    rom_.scale      = tbl_->scale_pure;

    return true;
}

void M1RomLoader::init_math_tables()
{
    for (int ph = 0; ph < 4096; ++ph) {
        const float frac = static_cast<float>(ph) / 4096.0f;
        uint8_t *k = tbl_->kernel + ph * 8;
        const int w4 = static_cast<int>(frac * 153.25f + 0.5f);
        const int w3 = 153 - w4;
        k[0] = 0; k[1] = 0; k[2] = 0;
        k[3] = static_cast<uint8_t>(w3 > 0 ? w3 : 0);
        k[4] = static_cast<uint8_t>(w4 > 0 ? w4 : 0);
        k[5] = 0; k[6] = 0; k[7] = 0;
    }

    for (int i = 0; i < 4096; ++i) {
        const float norm = static_cast<float>(i) / 4095.0f;
        const float fc = 30.0f * powf(460.0f, norm);
        const float omega = kTwoPi * fc / (2.0f * static_cast<float>(m1::kSampleRate));
        float k1 = 1.0f - expf(-omega);
        if (k1 > 0.995f) k1 = 0.995f;
        float k2 = 1.0f - expf(-omega * 1.15f);
        if (k2 > 0.995f) k2 = 0.995f;

        const uint16_t qk1 = static_cast<uint16_t>(k1 * 8192.0f);
        const uint16_t qk2 = static_cast<uint16_t>(k2 * 8192.0f);
        tbl_->vdf1k[i]  = qk1;
        tbl_->vdf2k[i]  = qk2;
        tbl_->vdf1t0[i] = static_cast<int16_t>(2 * static_cast<int>(qk1) - 8192);
        tbl_->vdf2t0[i] = static_cast<int16_t>(2 * static_cast<int>(qk2) - 8192);
    }

    for (int i = 0; i < 256; ++i) {
        const float t = static_cast<float>(i) / 255.0f;
        const float rate = 65535.0f * powf(0.00018f, t);
        const uint16_t r = static_cast<uint16_t>(rate < 4.0f ? 4.0f : (rate > 65535.0f ? 65535.0f : rate));
        tbl_->eg_rise[i] = r;
        tbl_->eg_fall[i] = static_cast<uint16_t>(r > 6 ? (r * 3) / 4 : 4);
    }

    for (int i = 0; i < 256; ++i) {
        const float x = static_cast<float>(i) / 252.0f;
        float g = x * x * 32768.0f;
        if (g > 65535.0f) g = 65535.0f;
        tbl_->vel_curve[i] = static_cast<uint16_t>(g);
    }
    tbl_->vel_curve[252] = 0x8000;

    for (int i = 0; i < 153; ++i) {
        const float ratio = powf(2.0f, static_cast<float>(i - 60) / 12.0f);
        float s = ratio * 4096.0f;
        if (s > 65535.0f) s = 65535.0f;
        tbl_->pitch_s[i] = static_cast<uint16_t>(s);
    }
    for (int i = 0; i < 128; ++i) {
        const float frac_ratio = powf(2.0f, static_cast<float>(i) / (12.0f * 128.0f)) - 1.0f;
        tbl_->pitch_f[i] = static_cast<uint16_t>(frac_ratio * 65536.0f);
    }

    for (int i = 0; i < 100; ++i) {
        const float v = static_cast<float>(i);
        tbl_->mg_freq[i]     = static_cast<uint16_t>(1.64f * v * v + 40.0f);
        tbl_->mg_delay[i]    = static_cast<uint16_t>(i == 0 ? 0xFFFF : (65535.0f / (v * 2.5f + 1.0f)));
        tbl_->mg_int_p[i]    = static_cast<uint16_t>((i * 1536) / 99);
        tbl_->mg_int_f[i]    = static_cast<uint16_t>((i * 4000) / 99);
        tbl_->delay_start[i] = static_cast<uint16_t>(i * 16);
    }

    for (int i = 0; i <= 10; ++i) {
        const uint16_t b = static_cast<uint16_t>((i * 63) / 10);
        const uint16_t a = static_cast<uint16_t>(63 - b);
        tbl_->pan_reg[i] = a | (b << 6);
    }
    tbl_->pan_reg[11] = (1u << 12);
    tbl_->pan_reg[12] = (1u << 12) | (1u << 13);
    tbl_->pan_reg[13] = (1u << 13);

    for (int i = 0; i <= 100; ++i) {
        const float x = static_cast<float>(i) / 100.0f;
        tbl_->pan_101[i] = static_cast<uint16_t>(sinf(x * kPi * 0.5f) * 512.0f);
    }
}

void M1RomLoader::init_fx_tables()
{
    auto &fx = tbl_->fx_tables;
    memset(&fx, 0, sizeof(fx));

    for (int i = 0; i < 130; ++i) {
        const float s = sinf(kPi * (static_cast<float>(i) + 0.5f) / 128.0f);
        fx.wt[i] = s * s;
        fx.wt2[i] = fabsf(sinf(kTwoPi * static_cast<float>(i) / 128.0f));
        const float tri = (i < 64) ? (static_cast<float>(i) / 64.0f) : (static_cast<float>(128 - i) / 64.0f);
        fx.wt[0x102 + i] = tri;
    }

    for (int i = 0; i < 217; ++i) {
        fx.lfo_inc[i] = 16 + i * 24;
    }

    for (int i = 0; i < 100; ++i) {
        const float d = static_cast<float>(i) / 100.0f;
        fx.dly_a[i] = d * 0.85f;
        fx.dly_b[i] = 1.0f - d * 0.85f;
    }

    static constexpr int16_t kApDelays[4]   = {142, 107, 379, 277};
    static constexpr int16_t kCombDelays[4] = {1557, 1617, 1491, 1422};
    for (int r = 0; r < 6; ++r) {
        auto &rv = fx.rev[r];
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

    fx.eq_k[0] = 400;
    fx.eq_k[1] = 780;
    fx.eq_k[2] = 1500;
    fx.eq_k[3] = 2800;
    fx.eq_k[4] = 4900;
    for (int i = 0; i < 13; ++i) {
        fx.eq_gain[i] = static_cast<int16_t>(powf(10.0f, -static_cast<float>(i) / 20.0f) * 32767.0f);
    }
    fx.trem_k = 0.95f;
    fx.exc_k  = 0.75f;
}

void M1RomLoader::init_fallback_waveforms()
{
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
                case 0:
                    v = 0.55f * sinf(ph) + 0.28f * sinf(2.0f * ph) + 0.14f * sinf(3.0f * ph) +
                        0.08f * sinf(4.0f * ph) + 0.05f * sinf(6.0f * ph);
                    break;
                case 1:
                    v = 0.50f * sinf(ph) + 0.30f * sinf(2.0f * ph) + 0.22f * sinf(3.0f * ph) +
                        0.10f * sinf(5.0f * ph);
                    break;
                case 2:
                    for (int h = 1; h <= 10; ++h) {
                        v += (0.55f / static_cast<float>(h)) * sinf(static_cast<float>(h) * ph);
                    }
                    break;
                case 3:
                    for (int h = 1; h <= 8; ++h) {
                        v += ((h & 1) ? 0.50f : 0.30f) / static_cast<float>(h) * sinf(static_cast<float>(h) * ph);
                    }
                    break;
                case 4:
                    v = 0.65f * sinf(ph + 1.8f * sinf(3.0f * ph));
                    break;
                case 5:
                    v = 0.40f * sinf(ph) + 0.30f * sinf(2.0f * ph) + 0.20f * sinf(4.0f * ph) +
                        0.12f * sinf(8.0f * ph);
                    break;
                case 6:
                    for (int h = 1; h <= 14; ++h) {
                        v += (0.50f / static_cast<float>(h)) * sinf(static_cast<float>(h) * ph);
                    }
                    break;
                default:
                    v = 0.85f * sinf(ph);
                    break;
                }
                if (v > 0.98f) v = 0.98f;
                if (v < -0.98f) v = -0.98f;
                dst[i] = static_cast<int16_t>(v * 26000.0f);
            }
        }
    }

    for (int i = 0; i < 100; ++i) {
        const int w = i % 8;
        tbl_->multisounds[i].first = static_cast<uint16_t>(i);
        tbl_->multisounds[i].count = 1;
        tbl_->multisounds[i].dwgs  = 0;
        snprintf(tbl_->multisounds[i].name, sizeof(tbl_->multisounds[i].name), "%-10s", kWaveNames[w]);

        auto &sp = tbl_->splits[i];
        sp.start   = static_cast<uint32_t>(w * kWaveLen);
        sp.loop    = sp.start;
        sp.end     = sp.start + kWaveLen;
        sp.tune128 = 0;
        sp.top     = 127;
        sp.pan     = 5;
        sp.root    = 35;
        sp.flags   = 1;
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
        uint8_t *blk = tbl_->programs + (p * m1::kProgLen);
        memset(blk, 0, m1::kProgLen);
        memcpy(blk, kProgNames[p % 8], 10);

        blk[P_OSC_MODE] = (p % 2 == 0) ? 1 : 0;
        blk[P_MS1]      = static_cast<uint8_t>(p % 8);
        blk[P_OCT1]     = 0;
        blk[P_MS2]      = static_cast<uint8_t>((p + 1) % 8);
        blk[P_OCT2]     = 0;
        blk[P_INTERVAL] = 0;
        blk[P_DETUNE]   = 6;
        blk[P_DELAY]    = 0;

        blk[P_PMG_FREQ] = 45;
        blk[P_PMG_INT]  = 0;
        blk[P_CMG_FREQ] = 35;
        blk[P_CMG_INT]  = 0;
        blk[P_JS_BEND]  = 2;

        blk[P_FX + 0] = 0;
        blk[P_FX + 1] = 15;
        blk[P_FX + 2] = 30;
        blk[P_FX + 3] = 30;
        blk[P_FX + 4] = 25;
        blk[P_FX + 5] = 25;
        blk[P_FX + 8] = 0x13;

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
