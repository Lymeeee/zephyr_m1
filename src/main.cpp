// SPDX-License-Identifier: GPL-3.0-or-later
//
// Zephyr Korg M1 Synthesizer (ESP32-S3-N16R8 + Arturia MiniLab 3 + PCM5102A)
// Stage 1: Core 1 I2S DMA 440 Hz sine test tone
// Stage 2: Core 0 USB Host MIDI + MiniLab 3 OLED/RGB pads -> SPSC ringbuf -> Core 1 poly sine synth

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/logging/log.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "shared/lockfree_ringbuf.hpp"
#include "midi_usb/usb_midi_host.hpp"
#include "midi_usb/minilab3_ui.hpp"

LOG_MODULE_REGISTER(zephyr_m1, LOG_LEVEL_INF);

namespace {

constexpr uint32_t kSampleRate  = CONFIG_ZEPHYR_M1_SAMPLE_RATE;
constexpr size_t   kBlockFrames = 128;
constexpr size_t   kChannels    = 2;
constexpr size_t   kWordBits    = 16;
constexpr size_t   kBlockBytes  = kBlockFrames * kChannels * (kWordBits / 8);
constexpr size_t   kBlockCount  = 4;

// Precomputed LUTs in internal SRAM (no sinf()/powf() inside audio render loop)
constexpr size_t   kSineLutSize = 1024;
constexpr uint32_t kSineLutMask = kSineLutSize - 1;
float    s_sine_lut[kSineLutSize];
uint32_t s_note_inc_lut[128];

void init_dsp_luts()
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

// Lock-free SPSC MIDI/UI event queue: Core 0 (producer) -> Core 1 (consumer)
zm1::LockFreeSpscRingBuf<zm1::SynthEvent, 256> s_midi_queue;
zm1::UsbMidiHost s_usb_midi;
zm1::MiniLab3Ui  s_minilab_ui;

// Simple 16-voice polyphonic sine synth for Stage 2 verification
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

void simple_note_on(uint8_t note, uint8_t vel)
{
    if (note >= 128) return;
    int slot = -1;
    for (int i = 0; i < CONFIG_ZEPHYR_M1_MAX_VOICES; ++i) {
        if (!s_simple_voices[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) slot = 0; // steal oldest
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
    for (int i = 0; i < CONFIG_ZEPHYR_M1_MAX_VOICES; ++i) {
        if (s_simple_voices[i].active && s_simple_voices[i].note == note) {
            s_simple_voices[i].held = false;
        }
    }
}

// 4 DMA blocks of 128 stereo 16-bit frames in internal SRAM
K_MEM_SLAB_DEFINE_STATIC(s_i2s_tx_slab, kBlockBytes, kBlockCount, 4);

// Core 1 dedicated hard real-time audio thread
constexpr size_t kAudioStackSize = 8192;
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
    cfg.options = I2S_OPT_BIT_CLK_MASTER | I2S_OPT_FRAME_CLK_MASTER;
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
    memset(pcm_buf, 0, sizeof(pcm_buf));
    for (int i = 0; i < 2; ++i) {
        if (i2s_buf_write(i2s_dev, pcm_buf, kBlockBytes) < 0) {
            return;
        }
    }
    if (i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_START) < 0) {
        return;
    }

    LOG_INF("Core 1 Audio DSP running (Stage %d, %u Hz)", CONFIG_ZEPHYR_M1_STAGE, kSampleRate);

    uint32_t test_phase = 0;
    const uint32_t test_inc = s_note_inc_lut[69]; // A4 = 440 Hz

    // Hard real-time render loop paced strictly by blocking i2s_buf_write()
    while (true) {
        // 1. Drain all pending MIDI/UI events from lock-free SPSC queue
        zm1::SynthEvent ev{};
        while (s_midi_queue.pop(ev)) {
            if (ev.type == zm1::EventType::NoteOn) {
                simple_note_on(ev.data1, ev.data2);
            } else if (ev.type == zm1::EventType::NoteOff) {
                simple_note_off(ev.data1);
            } else if (ev.type == zm1::EventType::AllNotesOff) {
                for (auto &v : s_simple_voices) v.held = false;
            }
        }

        // 2. Render 128 stereo frames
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
        } else {
            for (size_t i = 0; i < kBlockFrames; ++i) {
                float mix = 0.0f;
                for (int v_idx = 0; v_idx < CONFIG_ZEPHYR_M1_MAX_VOICES; ++v_idx) {
                    auto &v = s_simple_voices[v_idx];
                    if (!v.active) continue;
                    if (v.held) {
                        v.env += (1.0f - v.env) * 0.01f;
                    } else {
                        v.env *= 0.9992f;
                        if (v.env < 0.0005f) {
                            v.active = false;
                            continue;
                        }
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
        }

        // 3. Blocking DMA handoff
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
    LOG_DBG("Received SysEx (%u bytes)", static_cast<unsigned>(len));
    ARG_UNUSED(data);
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
    s_usb_midi.init(on_midi_msg, on_midi_sysex, on_midi_conn, nullptr);

    LOG_INF("Core 0 USB MIDI & MiniLab 3 UI thread started");

    while (true) {
        s_usb_midi.poll();
        s_minilab_ui.tick(k_uptime_get());
        k_msleep(2);
    }
}

} // namespace

int main(void)
{
    LOG_INF("=== Zephyr M1 Boot (Stage %d) ===", CONFIG_ZEPHYR_M1_STAGE);

    init_dsp_luts();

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
    k_thread_cpu_pin(audio_tid, 1);

    // Launch USB Host MIDI + MiniLab 3 UI thread pinned to CPU 0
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
        k_thread_cpu_pin(midi_tid, 0);
    }

    while (true) {
        k_sleep(K_SECONDS(10));
    }

    return 0;
}
