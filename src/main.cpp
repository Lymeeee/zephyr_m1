// SPDX-License-Identifier: GPL-3.0-or-later
//
// Zephyr Korg M1 Synthesizer (ESP32-S3-N16R8 + Arturia MiniLab 3 + PCM5102A)
// Stage 1: Hard real-time Core 1 I2S DMA audio path verification (440 Hz sine LUT)

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/logging/log.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

LOG_MODULE_REGISTER(zephyr_m1, LOG_LEVEL_INF);

namespace {

constexpr uint32_t kSampleRate = CONFIG_ZEPHYR_M1_SAMPLE_RATE;
constexpr size_t   kBlockFrames = 128;
constexpr size_t   kChannels = 2;
constexpr size_t   kWordBits = 16;
constexpr size_t   kBlockBytes = kBlockFrames * kChannels * (kWordBits / 8);
constexpr size_t   kBlockCount = 4;

// Precomputed 1024-entry single-precision sine LUT in internal SRAM
constexpr size_t kSineLutSize = 1024;
constexpr uint32_t kSineLutMask = kSineLutSize - 1;
float s_sine_lut[kSineLutSize];

void init_sine_lut()
{
    constexpr float kTwoPi = 6.28318530717958647692f;
    for (size_t i = 0; i < kSineLutSize; ++i) {
        s_sine_lut[i] = sinf(kTwoPi * static_cast<float>(i) / static_cast<float>(kSineLutSize));
    }
}

// 4 DMA blocks of 128 stereo 16-bit frames in internal SRAM
K_MEM_SLAB_DEFINE_STATIC(s_i2s_tx_slab, kBlockBytes, kBlockCount, 4);

// Core 1 dedicated hard real-time audio thread stack & TCB
constexpr size_t kAudioStackSize = 8192;
K_THREAD_STACK_DEFINE(s_audio_stack, kAudioStackSize);
struct k_thread s_audio_thread;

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

    // Pre-fill 2 silent blocks before starting DMA to prevent startup pop
    memset(pcm_buf, 0, sizeof(pcm_buf));
    for (int i = 0; i < 2; ++i) {
        ret = i2s_buf_write(i2s_dev, pcm_buf, kBlockBytes);
        if (ret < 0) {
            LOG_ERR("Initial i2s_buf_write failed: %d", ret);
            return;
        }
    }

    ret = i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_START);
    if (ret < 0) {
        LOG_ERR("i2s_trigger START failed: %d", ret);
        return;
    }

    LOG_INF("Core 1 Audio DSP started: %u Hz, %u frames/block, 440 Hz test tone",
            kSampleRate, static_cast<unsigned>(kBlockFrames));

    // Fixed-point 16.16 phase accumulator for 440 Hz sine wave (zero float sinf/powf in loop)
    constexpr uint32_t kPhaseInc =
        static_cast<uint32_t>((440.0f * static_cast<float>(kSineLutSize) /
                               static_cast<float>(kSampleRate)) * 65536.0f);
    constexpr float kGain = 12000.0f; // -8.7 dBFS clean headroom
    uint32_t phase = 0;

    // Paced strictly by blocking i2s_buf_write(); no k_msleep() permitted.
    while (true) {
        for (size_t i = 0; i < kBlockFrames; ++i) {
            const uint32_t idx0 = (phase >> 16) & kSineLutMask;
            const uint32_t idx1 = (idx0 + 1) & kSineLutMask;
            const float frac = static_cast<float>(phase & 0xFFFFu) * (1.0f / 65536.0f);
            const float sample = s_sine_lut[idx0] + frac * (s_sine_lut[idx1] - s_sine_lut[idx0]);
            const int16_t s16 = static_cast<int16_t>(sample * kGain);

            pcm_buf[i * 2]     = s16;
            pcm_buf[i * 2 + 1] = s16;
            phase += kPhaseInc;
        }

        ret = i2s_buf_write(i2s_dev, pcm_buf, kBlockBytes);
        if (ret < 0) {
            // Recover cleanly if an underrun ever occurs
            i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_PREPARE);
            i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_START);
        }
    }
}

} // namespace

int main(void)
{
    LOG_INF("=== Zephyr M1 Boot (Stage %d) ===", CONFIG_ZEPHYR_M1_STAGE);

    init_sine_lut();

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
    int pin_ret = k_thread_cpu_pin(audio_tid, 1);
    if (pin_ret < 0) {
        LOG_WRN("Failed to pin audio_dsp to CPU 1: %d", pin_ret);
    }

    // Core 0 stays idle in Stage 1
    while (true) {
        k_sleep(K_SECONDS(10));
    }

    return 0;
}
