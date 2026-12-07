// SPDX-License-Identifier: GPL-3.0-or-later
//
// Zephyr Korg M1 Synthesizer (ESP32-S3-N16R8 + Arturia MiniLab 3 + PCM5102A)
//
// Stage 1: Core 1 I2S DMA 440 Hz sine test tone
// Stage 2: Core 0 USB Host MIDI + MiniLab 3 OLED/RGB pads -> SPSC ringbuf -> Core 1 poly sine synth
// Stage 3: Full Korg M1 dual-OSC/VDF/VDA/EG/MFX engine + 4MB Flash->PSRAM wave ROM + dual-layer UI

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/logging/log.h>
#include <initializer_list>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "shared/lockfree_ringbuf.hpp"
#include "audio_engine/m1_synth.hpp"
#include "audio_engine/m1_rom_loader.hpp"
#include "midi_usb/usb_midi_host.hpp"
#include "midi_usb/minilab3_ui.hpp"

LOG_MODULE_REGISTER(zephyr_m1, LOG_LEVEL_INF);

namespace {

constexpr uint32_t kSampleRate  = CONFIG_ZEPHYR_M1_SAMPLE_RATE;
constexpr size_t   kBlockFrames = 128; // 2 x m1::kRenderBlock (64)
constexpr size_t   kChannels    = 2;
constexpr size_t   kWordBits    = 16;
constexpr size_t   kBlockBytes  = kBlockFrames * kChannels * (kWordBits / 8);
constexpr size_t   kBlockCount  = 4;

// Stage 1/2 precomputed sine & pitch LUTs in internal SRAM
constexpr size_t   kSineLutSize = 1024;
constexpr uint32_t kSineLutMask = kSineLutSize - 1;
float    s_sine_lut[kSineLutSize];
uint32_t s_note_inc_lut[128];

void init_basic_luts()
{
    constexpr float kTwoPi = 6.28318530717958647692f;
    for (size_t i = 0; i < kSineLutSize; ++i) {
        s_sine_lut[i] = sinf(kTwoPi * static_cast<float>(i) / static_cast<float>(kSineLutSize));
    }
    for (int note = 0; note < 128; ++note) {
        const float freq = 440.0f * powf(2.0f, static_cast<float>(note - 69) / 12.0f);
        s_note_inc_lut[note] = static_cast<uint32_t>(
            (freq * static_cast<float>(kSineLutSize) / static_cast<float>(kSampleRate)) * 65536.0f);
    }
}

// ============================================================================
// Core 1 M1 Engine & Internal SRAM FX Delay RAM (128 KB, zero PSRAM latency)
// ============================================================================
alignas(16) int16_t s_fx_delay_ram[65536];
zm1::M1RomLoader    s_rom_loader;
m1::Engine          s_m1_engine;
uint8_t             s_edit_prog[m1::kProgLen]; // Live 143-byte M1 Program edit buffer

// Lock-free SPSC MIDI/UI event queue: Core 0 (producer) -> Core 1 (consumer)
zm1::LockFreeSpscRingBuf<zm1::SynthEvent, 256> s_midi_queue;
zm1::UsbMidiHost s_usb_midi;
zm1::MiniLab3Ui  s_minilab_ui;

// Simple 16-voice polyphonic sine synth for Stage 2 fallback
struct SimpleVoice {
    bool     active  = false;
    bool     held    = false;
    uint8_t  note    = 0;
    uint32_t phase   = 0;
    uint32_t inc     = 0;
    float    env     = 0.0f;
    float    vel     = 0.0f;
};
SimpleVoice s_simple_voices[CONFIG_ZEPHYR_M1_MAX_VOICES];

inline uint8_t clamp_u8(int v, int lo, int hi) noexcept
{
    if (v < lo) return static_cast<uint8_t>(lo);
    if (v > hi) return static_cast<uint8_t>(hi);
    return static_cast<uint8_t>(v);
}

inline int8_t clamp_s8(int v, int lo, int hi) noexcept
{
    if (v < lo) return static_cast<int8_t>(lo);
    if (v > hi) return static_cast<int8_t>(hi);
    return static_cast<int8_t>(v);
}

void load_program_into_edit_buf(uint8_t prog_idx)
{
    const uint8_t idx = prog_idx % m1::kPrograms;
    memcpy(s_edit_prog, s_rom_loader.program(idx), m1::kProgLen);
    s_m1_engine.playProgram(s_edit_prog);
}

// Apply MiniLab 3 Performance & Edit layer changes directly to the live 143-byte M1 Program
void apply_m1_param_edit(const zm1::SynthEvent &ev)
{
    constexpr int P_OSC_MODE = 10, P_MS1 = 12, P_MS2 = 14, P_INTERVAL = 16, P_DETUNE = 17;
    constexpr int P_PMG_FREQ = 20, P_PMG_INT = 22, P_CMG_FREQ = 24, P_CMG_INT = 26;
    constexpr int P_FX = 38, P_OSC1 = 63, P_OSC2 = 103;
    constexpr int O_CUTOFF = 8, O_VDF_EGI = 11, O_LEVEL = 23;
    constexpr int O_VDA_AT = 29, O_VDA_DT = 31, O_VDA_SL = 34, O_VDA_RT = 35;

    const auto layer = static_cast<zm1::UiLayer>(ev.data2);
    const bool is_delta = (ev.type == zm1::EventType::ParamDelta);
    bool fx_dirty = false;

    if (layer == zm1::UiLayer::Performance) {
        const auto pid = static_cast<zm1::M1QuickParam>(ev.data1);
        switch (pid) {
        case zm1::M1QuickParam::VdfCutoff:
            for (int o : {P_OSC1, P_OSC2}) {
                int v = is_delta ? (s_edit_prog[o + O_CUTOFF] + ev.value) : ev.value;
                s_edit_prog[o + O_CUTOFF] = clamp_u8(v, 0, 99);
            }
            break;
        case zm1::M1QuickParam::VdfEgInt:
            for (int o : {P_OSC1, P_OSC2}) {
                int v = is_delta ? (s_edit_prog[o + O_VDF_EGI] + ev.value) : ev.value;
                s_edit_prog[o + O_VDF_EGI] = clamp_u8(v, 0, 99);
            }
            break;
        case zm1::M1QuickParam::Osc2Detune: {
            int v = is_delta ? (static_cast<int8_t>(s_edit_prog[P_DETUNE]) + ev.value)
                             : (ev.value - 50);
            s_edit_prog[P_DETUNE] = static_cast<uint8_t>(clamp_s8(v, -50, 50));
            break;
        }
        case zm1::M1QuickParam::LfoSpeed: {
            int v = is_delta ? (s_edit_prog[P_PMG_FREQ] + ev.value) : ev.value;
            s_edit_prog[P_PMG_FREQ] = clamp_u8(v, 0, 99);
            s_edit_prog[P_CMG_FREQ] = clamp_u8(v, 0, 99);
            break;
        }
        case zm1::M1QuickParam::LfoDepth: {
            int v = is_delta ? (s_edit_prog[P_PMG_INT] + ev.value) : ev.value;
            s_edit_prog[P_PMG_INT] = clamp_u8(v, 0, 99);
            s_edit_prog[P_CMG_INT] = clamp_u8(v, 0, 99);
            break;
        }
        case zm1::M1QuickParam::Mfx1Wet: {
            int v = is_delta ? (s_edit_prog[P_FX + 2] + ev.value) : ev.value;
            s_edit_prog[P_FX + 2] = clamp_u8(v, 0, 99);
            s_edit_prog[P_FX + 3] = s_edit_prog[P_FX + 2];
            fx_dirty = true;
            break;
        }
        case zm1::M1QuickParam::Mfx2Wet: {
            int v = is_delta ? (s_edit_prog[P_FX + 4] + ev.value) : ev.value;
            s_edit_prog[P_FX + 4] = clamp_u8(v, 0, 99);
            s_edit_prog[P_FX + 5] = s_edit_prog[P_FX + 4];
            fx_dirty = true;
            break;
        }
        case zm1::M1QuickParam::EnvAttack:
            for (int o : {P_OSC1, P_OSC2}) s_edit_prog[o + O_VDA_AT] = clamp_u8(ev.value, 0, 99);
            break;
        case zm1::M1QuickParam::EnvDecay:
            for (int o : {P_OSC1, P_OSC2}) s_edit_prog[o + O_VDA_DT] = clamp_u8(ev.value, 0, 99);
            break;
        case zm1::M1QuickParam::EnvSustain:
            for (int o : {P_OSC1, P_OSC2}) s_edit_prog[o + O_VDA_SL] = clamp_u8(ev.value, 0, 99);
            break;
        case zm1::M1QuickParam::EnvRelease:
            for (int o : {P_OSC1, P_OSC2}) s_edit_prog[o + O_VDA_RT] = clamp_u8(ev.value, 0, 99);
            break;
        default:
            break;
        }
    } else if (layer == zm1::UiLayer::EditOsc) {
        switch (ev.data1) {
        case 0: s_edit_prog[P_MS1] = clamp_u8(s_edit_prog[P_MS1] + ev.value, 0, 99); break;
        case 1: s_edit_prog[P_MS2] = clamp_u8(s_edit_prog[P_MS2] + ev.value, 0, 99); break;
        case 2: s_edit_prog[P_OSC_MODE] = clamp_u8(s_edit_prog[P_OSC_MODE] + ev.value, 0, 2); break;
        case 3: s_edit_prog[P_INTERVAL] = static_cast<uint8_t>(clamp_s8(
                    static_cast<int8_t>(s_edit_prog[P_INTERVAL]) + ev.value, -12, 12)); break;
        case 4: s_edit_prog[P_DETUNE] = static_cast<uint8_t>(clamp_s8(
                    static_cast<int8_t>(s_edit_prog[P_DETUNE]) + ev.value, -50, 50)); break;
        case 5: s_edit_prog[P_OSC1 + O_LEVEL] = clamp_u8(s_edit_prog[P_OSC1 + O_LEVEL] + ev.value, 0, 99); break;
        case 6: s_edit_prog[P_OSC2 + O_LEVEL] = clamp_u8(s_edit_prog[P_OSC2 + O_LEVEL] + ev.value, 0, 99); break;
        default: break;
        }
    } else if (layer == zm1::UiLayer::EditMfx1) {
        if (ev.data1 == 0) {
            s_edit_prog[P_FX + 0] = clamp_u8(s_edit_prog[P_FX + 0] + ev.value, 0, 33);
            fx_dirty = true;
        } else if (ev.data1 == 1) {
            s_edit_prog[P_FX + 2] = clamp_u8(s_edit_prog[P_FX + 2] + ev.value, 0, 99);
            s_edit_prog[P_FX + 3] = s_edit_prog[P_FX + 2];
            fx_dirty = true;
        }
    } else if (layer == zm1::UiLayer::EditMfx2) {
        if (ev.data1 == 0) {
            s_edit_prog[P_FX + 1] = clamp_u8(s_edit_prog[P_FX + 1] + ev.value, 0, 33);
            fx_dirty = true;
        } else if (ev.data1 == 1) {
            s_edit_prog[P_FX + 4] = clamp_u8(s_edit_prog[P_FX + 4] + ev.value, 0, 99);
            s_edit_prog[P_FX + 5] = s_edit_prog[P_FX + 4];
            fx_dirty = true;
        }
    }

    if (fx_dirty) {
        s_m1_engine.refreshEffects(s_edit_prog + P_FX);
    }
}

void simple_note_on(uint8_t note, uint8_t vel)
{
    if (note >= 128) return;
    int slot = 0;
    for (int i = 0; i < CONFIG_ZEPHYR_M1_MAX_VOICES; ++i) {
        if (!s_simple_voices[i].active) { slot = i; break; }
    }
    auto &v = s_simple_voices[slot];
    v.active = true;
    v.held   = true;
    v.note   = note;
    v.phase  = 0;
    v.inc    = s_note_inc_lut[note];
    v.vel    = static_cast<float>(vel) * (1.0f / 127.0f);
    v.env    = 0.001f;
}

void simple_note_off(uint8_t note)
{
    for (auto &v : s_simple_voices) {
        if (v.active && v.note == note) v.held = false;
    }
}

// 4 DMA blocks of 128 stereo 16-bit frames in internal SRAM
K_MEM_SLAB_DEFINE_STATIC(s_i2s_tx_slab, kBlockBytes, kBlockCount, 4);

// Core 1 dedicated hard real-time audio thread
constexpr size_t kAudioStackSize = 12288;
K_THREAD_STACK_DEFINE(s_audio_stack, kAudioStackSize);
struct k_thread s_audio_thread;

// Core 0 dedicated USB Host MIDI + MiniLab 3 UI thread
constexpr size_t kMidiStackSize = 4096;
K_THREAD_STACK_DEFINE(s_midi_stack, kMidiStackSize);
struct k_thread s_midi_thread;

void audio_dsp_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    const struct device *i2s_dev = DEVICE_DT_GET(DT_ALIAS(i2s_audio));
    if (!device_is_ready(i2s_dev)) {
        LOG_ERR("I2S device not ready!");
        return;
    }

    struct i2s_config cfg {};
    cfg.word_size = kWordBits;
    cfg.channels = kChannels;
    cfg.format = I2S_FMT_DATA_FORMAT_I2S;
    cfg.options = I2S_OPT_BIT_CLK_CONTROLLER | I2S_OPT_FRAME_CLK_CONTROLLER;
    cfg.frame_clk_freq = kSampleRate;
    cfg.mem_slab = &s_i2s_tx_slab;
    cfg.block_size = kBlockBytes;
    cfg.timeout = SYS_FOREVER_MS;

    int ret = i2s_configure(i2s_dev, I2S_DIR_TX, &cfg);
    if (ret < 0) {
        LOG_ERR("i2s_configure failed: %d", ret);
        return;
    }

    int16_t pcm_buf[kBlockFrames * kChannels];
    float   left_buf[kBlockFrames];
    float   right_buf[kBlockFrames];

    memset(pcm_buf, 0, sizeof(pcm_buf));
    for (int i = 0; i < 2; ++i) {
        if (i2s_buf_write(i2s_dev, pcm_buf, kBlockBytes) < 0) return;
    }
    if (i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_START) < 0) return;

    LOG_INF("Core 1 Hard-RT Audio DSP running (Stage %d, %u Hz, max %d voices)",
            CONFIG_ZEPHYR_M1_STAGE, kSampleRate, CONFIG_ZEPHYR_M1_MAX_VOICES);

    uint32_t test_phase = 0;
    const uint32_t test_inc = s_note_inc_lut[69]; // A4 = 440 Hz

    // Strictly paced by blocking i2s_buf_write(); zero k_msleep(), zero Flash access.
    while (true) {
        // 1. Drain all queued MIDI & MiniLab 3 UI events from lock-free SPSC ringbuf
        zm1::SynthEvent ev{};
        bool fx_dirty = false;
        while (s_midi_queue.pop(ev)) {
            if constexpr (CONFIG_ZEPHYR_M1_STAGE == 3) {
                switch (ev.type) {
                case zm1::EventType::NoteOn:
                    s_m1_engine.noteOn(ev.channel, ev.data1, ev.data2);
                    break;
                case zm1::EventType::NoteOff:
                    s_m1_engine.noteOff(ev.channel, ev.data1);
                    break;
                case zm1::EventType::PitchBend:
                    s_m1_engine.pitchBend(ev.channel, ev.value);
                    break;
                case zm1::EventType::Aftertouch:
                    s_m1_engine.aftertouch(ev.channel, ev.data1);
                    break;
                case zm1::EventType::Damper:
                    s_m1_engine.damper(ev.channel, ev.data1 != 0);
                    break;
                case zm1::EventType::AllNotesOff:
                    s_m1_engine.allNotesOff();
                    break;
                case zm1::EventType::ControlChange:
                    if (ev.data1 == 1) s_m1_engine.modWheel(ev.channel, ev.data2);
                    else if (ev.data1 == 2) s_m1_engine.modWheelNeg(ev.channel, ev.data2);
                    break;
                case zm1::EventType::ProgramChange:
                    load_program_into_edit_buf(ev.data1);
                    break;
                case zm1::EventType::ProgByteSet:
                    if (ev.data1 < m1::kProgLen) {
                        s_edit_prog[ev.data1] = ev.data2;
                        if (ev.data1 >= 38 && ev.data1 < 63) {
                            fx_dirty = true;
                        }
                    }
                    break;
                case zm1::EventType::ParamDelta:
                case zm1::EventType::ParamSet:
                    apply_m1_param_edit(ev);
                    break;
                case zm1::EventType::SaveUserPatch: {
                    uint8_t *slot = s_rom_loader.program_bank() +
                                    (static_cast<size_t>(ev.data1 % m1::kPrograms) * m1::kProgLen);
                    memcpy(slot, s_edit_prog, m1::kProgLen);
                    break;
                }
                default:
                    break;
                }
            } else if constexpr (CONFIG_ZEPHYR_M1_STAGE == 2) {
                if (ev.type == zm1::EventType::NoteOn) simple_note_on(ev.data1, ev.data2);
                else if (ev.type == zm1::EventType::NoteOff) simple_note_off(ev.data1);
                else if (ev.type == zm1::EventType::AllNotesOff) {
                    for (auto &v : s_simple_voices) v.held = false;
                }
            }
        }
        if constexpr (CONFIG_ZEPHYR_M1_STAGE == 3) {
            if (fx_dirty) {
                s_m1_engine.refreshEffects(s_edit_prog + 38);
            }
        }

        // 2. Render 128 stereo frames (pure single-precision float / fixed-point)
        if constexpr (CONFIG_ZEPHYR_M1_STAGE == 1) {
            for (size_t i = 0; i < kBlockFrames; ++i) {
                const uint32_t idx0 = (test_phase >> 16) & kSineLutMask;
                const uint32_t idx1 = (idx0 + 1) & kSineLutMask;
                const float frac = static_cast<float>(test_phase & 0xFFFFu) * (1.0f / 65536.0f);
                const float s = s_sine_lut[idx0] + frac * (s_sine_lut[idx1] - s_sine_lut[idx0]);
                const int16_t s16 = static_cast<int16_t>(s * 12000.0f);
                pcm_buf[i * 2]     = s16;
                pcm_buf[i * 2 + 1] = s16;
                test_phase += test_inc;
            }
        } else if constexpr (CONFIG_ZEPHYR_M1_STAGE == 2) {
            for (size_t i = 0; i < kBlockFrames; ++i) {
                float mix = 0.0f;
                for (int v_idx = 0; v_idx < CONFIG_ZEPHYR_M1_MAX_VOICES; ++v_idx) {
                    auto &v = s_simple_voices[v_idx];
                    if (!v.active) continue;
                    if (v.held) {
                        v.env += (1.0f - v.env) * 0.01f;
                    } else {
                        v.env *= 0.9992f;
                        if (v.env < 0.0005f) { v.active = false; continue; }
                    }
                    const uint32_t idx0 = (v.phase >> 16) & kSineLutMask;
                    const uint32_t idx1 = (idx0 + 1) & kSineLutMask;
                    const float frac = static_cast<float>(v.phase & 0xFFFFu) * (1.0f / 65536.0f);
                    const float s = s_sine_lut[idx0] + frac * (s_sine_lut[idx1] - s_sine_lut[idx0]);
                    mix += s * v.env * v.vel * 0.25f;
                    v.phase += v.inc;
                }
                if (mix > 1.0f) mix = 1.0f;
                if (mix < -1.0f) mix = -1.0f;
                const int16_t s16 = static_cast<int16_t>(mix * 30000.0f);
                pcm_buf[i * 2]     = s16;
                pcm_buf[i * 2 + 1] = s16;
            }
        } else {
            // Full Korg M1 engine: render 128 frames (2 x 64)
            s_m1_engine.render(left_buf, right_buf, static_cast<int>(kBlockFrames));
            for (size_t i = 0; i < kBlockFrames; ++i) {
                float l = left_buf[i];
                float r = right_buf[i];
                if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
                if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
                pcm_buf[i * 2]     = static_cast<int16_t>(l * 32000.0f);
                pcm_buf[i * 2 + 1] = static_cast<int16_t>(r * 32000.0f);
            }
        }

        // 3. Blocking I2S DMA write
        ret = i2s_buf_write(i2s_dev, pcm_buf, kBlockBytes);
        if (ret < 0) {
            i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_PREPARE);
            i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_START);
        }
    }
}

void on_midi_msg(uint8_t status, uint8_t d1, uint8_t d2, void *user)
{
    ARG_UNUSED(user);
    s_minilab_ui.on_midi_message(status, d1, d2);
}

void on_midi_sysex(const uint8_t *data, size_t len, void *user)
{
    ARG_UNUSED(user);
    uint8_t decoded[m1::kProgLen];
    if (zm1::M1RomLoader::decode_sysex_program(data, len, decoded)) {
        LOG_INF("Loaded Korg M1 Program via SysEx: %.10s", reinterpret_cast<const char *>(decoded));
        memcpy(s_edit_prog, decoded, m1::kProgLen);
        s_m1_engine.playProgram(s_edit_prog);
        s_minilab_ui.sync_edit_program(decoded);
        char name[11]{};
        memcpy(name, decoded, 10);
        s_minilab_ui.request_screen_text("SYSEX LOADED", name);
    }
}

void on_midi_conn(bool connected, uint16_t vid, uint16_t pid, void *user)
{
    ARG_UNUSED(user);
    ARG_UNUSED(vid);
    ARG_UNUSED(pid);
    if (connected) {
        s_minilab_ui.on_connected();
    }
}

void usb_midi_ui_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    s_minilab_ui.init(&s_usb_midi, &s_midi_queue);
    if constexpr (CONFIG_ZEPHYR_M1_STAGE == 3) {
        s_minilab_ui.set_program_bank(s_rom_loader.program_bank());
        s_minilab_ui.set_multisound_table(s_rom_loader.tables().ms);
    }
    s_usb_midi.init(on_midi_msg, on_midi_sysex, on_midi_conn, nullptr);

    LOG_INF("Core 0 USB Host MIDI & MiniLab 3 UI thread active");

    while (true) {
        s_usb_midi.poll();
        s_minilab_ui.tick(k_uptime_get());
        k_msleep(2);
    }
}

} // namespace

int main(void)
{
    LOG_INF("=== Zephyr Korg M1 Synthesizer Boot (Stage %d) ===", CONFIG_ZEPHYR_M1_STAGE);

    init_basic_luts();

    if constexpr (CONFIG_ZEPHYR_M1_STAGE == 3) {
        if (!s_rom_loader.load()) {
            LOG_ERR("M1 ROM loader failed!");
            return -1;
        }
        memset(s_fx_delay_ram, 0, sizeof(s_fx_delay_ram));
        s_m1_engine.init(s_rom_loader.tables(), s_fx_delay_ram);
        s_m1_engine.setVoiceLimit(CONFIG_ZEPHYR_M1_MAX_VOICES);
        load_program_into_edit_buf(0);
        LOG_INF("Korg M1 engine initialized (%s PCM, %s Tables)",
                s_rom_loader.has_flash_rom() ? "4MB Flash->PSRAM" : "Built-in DWGS fallback",
                s_rom_loader.has_flash_tables() ? "Real Flash Rev19" : "Built-in approx");
    }

    // Launch Hard-RT Audio DSP thread pinned to CPU 1
    k_tid_t audio_tid = k_thread_create(
        &s_audio_thread,
        s_audio_stack,
        K_THREAD_STACK_SIZEOF(s_audio_stack),
        audio_dsp_thread,
        nullptr, nullptr, nullptr,
        K_PRIO_PREEMPT(0),
        K_FP_REGS,
        K_NO_WAIT);
    k_thread_name_set(audio_tid, "audio_dsp");
#if defined(CONFIG_SCHED_CPU_MASK)
    k_thread_cpu_pin(audio_tid, 1);
#endif

    // Launch USB Host MIDI + MiniLab 3 UI thread
    if constexpr (CONFIG_ZEPHYR_M1_STAGE >= 2) {
        k_tid_t midi_tid = k_thread_create(
            &s_midi_thread,
            s_midi_stack,
            K_THREAD_STACK_SIZEOF(s_midi_stack),
            usb_midi_ui_thread,
            nullptr, nullptr, nullptr,
            K_PRIO_PREEMPT(5),
            0,
            K_NO_WAIT);
        k_thread_name_set(midi_tid, "usb_midi_ui");
#if defined(CONFIG_SCHED_CPU_MASK)
        k_thread_cpu_pin(midi_tid, 0);
#endif
    }

    while (true) {
        k_sleep(K_SECONDS(10));
    }

    return 0;
}
