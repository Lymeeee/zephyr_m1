// SPDX-License-Identifier: GPL-3.0-or-later
//
// Core 0: Arturia MiniLab 3 OLED Screen, RGB Pad Controller & Dual-Layer UI State Machine
// Protocol reference: https://gist.github.com/Janiczek/04a87c2534b9d1435a1d8159c742d260

#ifndef ZEPHYR_M1_MINILAB3_UI_HPP
#define ZEPHYR_M1_MINILAB3_UI_HPP

#include <cstddef>
#include <cstdint>
#include "usb_midi_host.hpp"
#include "lockfree_ringbuf.hpp"
#include "m1_param_map.hpp"

namespace m1 {
struct Multisound;
}

namespace zm1 {

enum class UiLayer : uint8_t {
    Performance = 0, // Default: 8 endless encoders + 4 ADSR faders
    EditOsc,         // Shift + Pad 1: OSC 1/2
    EditVdf,         // Shift + Pad 2: VDF Cutoff / EG
    EditVda,         // Shift + Pad 3: VDA Level / EG
    EditLfo,         // Shift + Pad 4: Pitch / VDF MG (LFO)
    EditMfx1,        // Shift + Pad 5: Master Effect 1
    EditMfx2,        // Shift + Pad 6: Master Effect 2
    EditSave,        // Shift + Pad 7: User Program Save
};

// Performance & Edit parameter IDs forwarded to Core 1 over lock-free SPSC queue
enum class M1QuickParam : uint8_t {
    VdfCutoff = 0,
    VdfEgInt,
    Osc2Detune,
    LfoSpeed,
    LfoDepth,
    Mfx1Wet,
    Mfx2Wet,
    ProgramSelect,
    EnvAttack,
    EnvDecay,
    EnvSustain,
    EnvRelease,
    // Deep edit layer params
    Osc1Multi,
    Osc2Multi,
    OscMode,
    Osc2Interval,
    Mfx1Type,
    Mfx2Type,
    MfxPlacement,
    SaveSlot,
    Count
};

enum class ScreenStyle : uint8_t {
    TwoLineText = 0,
    KnobProgress,
    FaderProgress,
    PadProgress,
    ScrollList,
};

struct Rgb7 {
    uint8_t r; // 0x00..0x7F
    uint8_t g; // 0x00..0x7F
    uint8_t b; // 0x00..0x7F
};

class MiniLab3Ui {
public:
    // Arturia MiniLab 3 DAW-mode & Arturia-mode CC / Note mappings
    static constexpr uint8_t kCcEncoders[8]        = {86, 87, 89, 90, 110, 111, 116, 117};
    static constexpr uint8_t kCcArturiaEncoders[8] = {74, 71, 76, 77, 93, 18, 19, 16};
    static constexpr uint8_t kCcFaders[4]          = {14, 15, 30, 31};
    static constexpr uint8_t kCcArturiaFaders[4]   = {82, 83, 85, 17};
    static constexpr uint8_t kCcMainEnc            = 28;
    static constexpr uint8_t kCcArturiaMainEnc     = 114;
    static constexpr uint8_t kCcMainClick          = 118;
    static constexpr uint8_t kCcArturiaMainClick   = 115;
    static constexpr uint8_t kCcShift              = 27;
    static constexpr uint8_t kCcTransportLoop      = 105; // Shift+Pad 5 in DAW mode
    static constexpr uint8_t kCcTransportStop      = 106; // Shift+Pad 6 in DAW mode
    static constexpr uint8_t kCcTransportPlay      = 107; // Shift+Pad 7 in DAW mode
    static constexpr uint8_t kCcTransportRec       = 108; // Shift+Pad 8 in DAW mode
    static constexpr uint8_t kPadNoteBase          = 36; // Pads 1..8 = notes 36..43 on Ch 10 (0x99)
    static constexpr uint8_t kPadChannel           = 9;  // 0-indexed channel 10

    // MiniLab 3 SysEx LED button IDs (0..3 control buttons, 4..11 Pads 1..8)
    static constexpr uint8_t kLedShift   = 0x00;
    static constexpr uint8_t kLedOctDown = 0x01;
    static constexpr uint8_t kLedHold    = 0x02;
    static constexpr uint8_t kLedOctUp   = 0x03;
    static constexpr uint8_t kLedPadBase = 0x04;

    // Anti-flood OLED refresh throttle (minimum 40 ms between SysEx display updates)
    static constexpr int64_t kScreenThrottleMs = 40;

    void init(UsbMidiHost *host, LockFreeSpscRingBuf<SynthEvent, 256> *tx_queue);

    // Called when MiniLab 3 connects: sends DAW handshake, lights RGB pads, shows splash
    void on_connected();

    // Process incoming MIDI from MiniLab 3 (routes keyboard notes to Core 1, controls to UI)
    void on_midi_message(uint8_t status, uint8_t d1, uint8_t d2);

    // Periodic tick on Core 0: flushes dirty OLED screen if >= 40 ms elapsed
    void tick(int64_t now_ms);

    // Update current program bank / multisound table / live edit shadow buffer
    void set_program_bank(const uint8_t *prog_bank) noexcept;
    void set_multisound_table(const m1::Multisound *ms) noexcept { ms_table_ = ms; }
    void sync_edit_program(const uint8_t *prog143) noexcept;
    void set_program_info(uint8_t prog_idx, const char *prog_name);

    // Queue a custom OLED screen update (throttled to >= 40ms)
    void request_screen_text(const char *line1, const char *line2);
    void request_screen_control(const char *line1, const char *line2,
                                uint8_t val_0_127, ScreenStyle style);
    void request_screen_scroll(const char *line1, const char *line2,
                               uint8_t pos, uint8_t length);

    // Send immediate RGB pad color SysEx (button_id: 0..11, r/g/b: 0..127)
    void set_button_rgb(uint8_t button_id, Rgb7 color);

    UiLayer current_layer() const noexcept { return layer_; }

private:
    void send_daw_handshake();
    void refresh_pad_leds();
    void flush_screen();
    void handle_encoder(int enc_idx, int8_t delta);
    void handle_arturia_encoder(int enc_idx, uint8_t cc_val);
    void handle_fader(int fader_idx, uint8_t val);
    void handle_main_encoder(int8_t delta);
    void handle_main_click();
    void handle_shift_pad(int pad_idx);
    void handle_edit_pad(int pad_idx);
    void show_current_page_banner();
    void cycle_osc_focus();
    void load_edit_prog_from_bank(uint8_t prog_idx);
    void write_prog_byte(uint8_t offset, uint8_t value);
    int16_t read_param_value(const M1ParamDesc &desc) const noexcept;
    void write_param_value(const M1ParamDesc &desc, int16_t val);
    void format_and_show_param(const M1ParamDesc &desc, int16_t val);
    void apply_param_delta(const M1ParamDesc &desc, int8_t delta);
    void apply_param_abs(const M1ParamDesc &desc, uint8_t cc_0_127);
    void push_event(const SynthEvent &ev);

    static int8_t decode_relative_cc(uint8_t cc_val) noexcept;

    UsbMidiHost *host_ = nullptr;
    LockFreeSpscRingBuf<SynthEvent, 256> *queue_ = nullptr;
    const uint8_t *prog_bank_ = nullptr;
    const m1::Multisound *ms_table_ = nullptr;

    UiLayer  layer_           = UiLayer::Performance;
    UiLayer  last_edit_layer_ = UiLayer::EditOsc;
    OscFocus osc_focus_       = OscFocus::Both;
    uint8_t  sub_page_[8]{};
    bool     shift_held_      = false;
    uint8_t  prog_index_      = 0;
    uint8_t  save_slot_       = 0;
    char     prog_name_[16]   = "00 Universe";
    uint8_t  edit_prog_[143]{};

    // Cached local UI values (0..99) for smooth relative encoder increments & OLED bars
    int16_t param_val_[static_cast<size_t>(M1QuickParam::Count)]{};

    // OLED & LED dirty state + 40 ms throttle
    bool        leds_dirty_     = false;
    bool        screen_dirty_   = false;
    int64_t     last_screen_ms_ = 0;
    ScreenStyle screen_style_   = ScreenStyle::TwoLineText;
    uint8_t     screen_val_     = 0;
    uint8_t     screen_len_     = 1;
    char        line1_[24]{};
    char        line2_[24]{};
};

} // namespace zm1

#endif // ZEPHYR_M1_MINILAB3_UI_HPP
