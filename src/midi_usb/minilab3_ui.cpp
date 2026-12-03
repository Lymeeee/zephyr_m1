// SPDX-License-Identifier: GPL-3.0-or-later
//
// Core 0: Arturia MiniLab 3 SysEx OLED & RGB Pad Controller + Dual-Layer State Machine

#include "minilab3_ui.hpp"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <stdio.h>
#include <string.h>

LOG_MODULE_REGISTER(minilab3_ui, LOG_LEVEL_INF);

namespace zm1 {

namespace {

// Pad color palette for the 7 edit pages + Performance home button
constexpr Rgb7 kPageColors[8] = {
    {0x7F, 0x10, 0x10}, // Pad 1: OSC 1/2 (Red)
    {0x7F, 0x38, 0x00}, // Pad 2: VDF     (Orange)
    {0x7F, 0x70, 0x00}, // Pad 3: VDA     (Yellow)
    {0x00, 0x7F, 0x18}, // Pad 4: LFO/MG  (Green)
    {0x00, 0x68, 0x7F}, // Pad 5: MFX 1   (Cyan)
    {0x10, 0x20, 0x7F}, // Pad 6: MFX 2   (Blue)
    {0x68, 0x00, 0x7F}, // Pad 7: SAVE    (Purple)
    {0x40, 0x40, 0x40}, // Pad 8: PERF    (White)
};

constexpr const char *kLayerTitles[8] = {
    "M1 PERFORM",
    "EDIT: OSC 1/2",
    "EDIT: VDF",
    "EDIT: VDA",
    "EDIT: LFO/MG",
    "EDIT: MFX 1",
    "EDIT: MFX 2",
    "SAVE PROGRAM",
};

constexpr const char *kPerfEncoderNames[8] = {
    "VDF Cutoff",
    "VDF EG Int",
    "OSC2 Detune",
    "LFO Speed",
    "LFO Depth",
    "MFX1 Wet",
    "MFX2 Wet",
    "Program",
};

constexpr const char *kFaderNames[4] = {
    "EG Attack",
    "EG Decay",
    "EG Sustain",
    "EG Release",
};

Rgb7 dim_color(Rgb7 c) noexcept
{
    return {
        static_cast<uint8_t>(c.r >> 2),
        static_cast<uint8_t>(c.g >> 2),
        static_cast<uint8_t>(c.b >> 2),
    };
}

int16_t clamp_i16(int16_t v, int16_t lo, int16_t hi) noexcept
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

} // namespace

void MiniLab3Ui::init(UsbMidiHost *host, LockFreeSpscRingBuf<SynthEvent, 256> *tx_queue)
{
    host_  = host;
    queue_ = tx_queue;
    layer_ = UiLayer::Performance;
    shift_held_ = false;
    prog_index_ = 0;
    save_slot_  = 0;

    // Sensible initial display values
    param_val_[static_cast<size_t>(M1QuickParam::VdfCutoff)]     = 75;
    param_val_[static_cast<size_t>(M1QuickParam::VdfEgInt)]      = 40;
    param_val_[static_cast<size_t>(M1QuickParam::Osc2Detune)]    = 50; // 50 = center (0)
    param_val_[static_cast<size_t>(M1QuickParam::LfoSpeed)]      = 35;
    param_val_[static_cast<size_t>(M1QuickParam::LfoDepth)]      = 20;
    param_val_[static_cast<size_t>(M1QuickParam::Mfx1Wet)]       = 35;
    param_val_[static_cast<size_t>(M1QuickParam::Mfx2Wet)]       = 30;
    param_val_[static_cast<size_t>(M1QuickParam::ProgramSelect)] = 0;
    param_val_[static_cast<size_t>(M1QuickParam::EnvAttack)]     = 5;
    param_val_[static_cast<size_t>(M1QuickParam::EnvDecay)]      = 45;
    param_val_[static_cast<size_t>(M1QuickParam::EnvSustain)]    = 70;
    param_val_[static_cast<size_t>(M1QuickParam::EnvRelease)]    = 35;
}

void MiniLab3Ui::on_connected()
{
    LOG_INF("Initializing Arturia MiniLab 3 DAW mode, RGB pads, and OLED");
    send_daw_handshake();
    k_msleep(150);
    refresh_pad_leds();
    k_msleep(20);
    if (prog_bank_ != nullptr) {
        char nm[11]{};
        memcpy(nm, prog_bank_ + (static_cast<size_t>(prog_index_ % 100) * 143u), 10);
        snprintf(prog_name_, sizeof(prog_name_), "%02u %.10s",
                 static_cast<unsigned>(prog_index_), nm);
    }
    request_screen_scroll("KORG M1 ZEPHYR", prog_name_, prog_index_, 100);
    // Force immediate splash flush on connect
    last_screen_ms_ = 0;
}

void MiniLab3Ui::send_daw_handshake()
{
    if (host_ == nullptr) {
        return;
    }
    // 1. Arturia MiniLab 3 DAW Mode Init SysEx:
    // F0 00 20 6B 7F 42 02 02 40 6A 21 F7
    static constexpr uint8_t kDawInitSysex[] = {
        0xF0, 0x00, 0x20, 0x6B, 0x7F, 0x42,
        0x02, 0x02, 0x40, 0x6A, 0x21, 0xF7
    };
    host_->send_sysex(kDawInitSysex, sizeof(kDawInitSysex));

    // 2. Arturia Mode Display Connect SysEx:
    // F0 00 20 6B 7F 42 04 01 60 01 00 02 00 F7
    static constexpr uint8_t kArturiaInitSysex[] = {
        0xF0, 0x00, 0x20, 0x6B, 0x7F, 0x42,
        0x04, 0x01, 0x60, 0x01, 0x00, 0x02, 0x00, 0xF7
    };
    host_->send_sysex(kArturiaInitSysex, sizeof(kArturiaInitSysex));
}

void MiniLab3Ui::set_button_rgb(uint8_t button_id, Rgb7 color)
{
    if (host_ == nullptr || button_id > 11) {
        return;
    }
    // F0 00 20 6B 7F 42 02 02 16 <ID> <RR> <GG> <BB> F7
    const uint8_t sysex[] = {
        0xF0, 0x00, 0x20, 0x6B, 0x7F, 0x42,
        0x02, 0x02, 0x16,
        button_id,
        static_cast<uint8_t>(color.r & 0x7F),
        static_cast<uint8_t>(color.g & 0x7F),
        static_cast<uint8_t>(color.b & 0x7F),
        0xF7
    };
    host_->send_sysex(sysex, sizeof(sysex));
}

void MiniLab3Ui::refresh_pad_leds()
{
    // Shift LED indicates shift state
    set_button_rgb(kLedShift, shift_held_ ? Rgb7{0x7F, 0x7F, 0x7F} : Rgb7{0x10, 0x10, 0x20});

    for (uint8_t i = 0; i < 8; ++i) {
        bool active = false;
        if (layer_ == UiLayer::Performance && i == 7) {
            active = true;
        } else if (layer_ != UiLayer::Performance &&
                   static_cast<uint8_t>(layer_) == (i + 1)) {
            active = true;
        }
        set_button_rgb(static_cast<uint8_t>(kLedPadBase + i),
                       active ? kPageColors[i] : dim_color(kPageColors[i]));
    }
}

void MiniLab3Ui::set_program_info(uint8_t prog_idx, const char *prog_name)
{
    prog_index_ = prog_idx;
    param_val_[static_cast<size_t>(M1QuickParam::ProgramSelect)] = prog_idx;
    snprintf(prog_name_, sizeof(prog_name_), "%02u %.11s",
             static_cast<unsigned>(prog_idx),
             (prog_name != nullptr) ? prog_name : "Init Prog");
    request_screen_scroll("KORG M1 PROG", prog_name_, prog_idx, 100);
}

void MiniLab3Ui::request_screen_text(const char *line1, const char *line2)
{
    snprintf(line1_, sizeof(line1_), "%.20s", line1 ? line1 : "");
    snprintf(line2_, sizeof(line2_), "%.20s", line2 ? line2 : "");
    screen_style_ = ScreenStyle::TwoLineText;
    screen_dirty_ = true;
}

void MiniLab3Ui::request_screen_control(const char *line1, const char *line2,
                                        uint8_t val_0_127, ScreenStyle style)
{
    snprintf(line1_, sizeof(line1_), "%.20s", line1 ? line1 : "");
    snprintf(line2_, sizeof(line2_), "%.20s", line2 ? line2 : "");
    screen_style_ = style;
    screen_val_   = val_0_127 & 0x7F;
    screen_dirty_ = true;
}

void MiniLab3Ui::request_screen_scroll(const char *line1, const char *line2,
                                       uint8_t pos, uint8_t length)
{
    snprintf(line1_, sizeof(line1_), "%.20s", line1 ? line1 : "");
    snprintf(line2_, sizeof(line2_), "%.20s", line2 ? line2 : "");
    screen_style_ = ScreenStyle::ScrollList;
    screen_len_   = (length > 0) ? (length & 0x7F) : 1;
    screen_val_   = (pos < screen_len_) ? pos : static_cast<uint8_t>(screen_len_ - 1);
    screen_dirty_ = true;
}

void MiniLab3Ui::tick(int64_t now_ms)
{
    if (host_ == nullptr || !host_->is_connected()) {
        return;
    }
    if (leds_dirty_) {
        leds_dirty_ = false;
        refresh_pad_leds();
    }
    if (!screen_dirty_) {
        return;
    }
    if ((now_ms - last_screen_ms_) < kScreenThrottleMs) {
        return;
    }
    flush_screen();
    screen_dirty_   = false;
    last_screen_ms_ = now_ms;
}

void MiniLab3Ui::flush_screen()
{
    auto send_for_target = [&](uint8_t target_mem) {
        uint8_t buf[96];
        size_t idx = 0;

        // Header: F0 00 20 6B 7F 42 04 <target_mem: 01=Arturia, 02=DAW> 60
        const uint8_t hdr[] = {
            0xF0, 0x00, 0x20, 0x6B, 0x7F, 0x42, 0x04, target_mem, 0x60
        };
        memcpy(buf, hdr, sizeof(hdr));
        idx += sizeof(hdr);

        switch (screen_style_) {
        case ScreenStyle::TwoLineText:
            // Plain 2-line text (page_type 1 in Arturia script; avoids black-screen 1F 02)
            break;

        case ScreenStyle::KnobProgress:
        case ScreenStyle::FaderProgress:
        case ScreenStyle::PadProgress: {
            // Info display: 1F <CC> 01 <VV> 00 00 (verified working on MiniLab 3 hardware)
            const uint8_t cc = (screen_style_ == ScreenStyle::KnobProgress) ? 0x03 :
                               (screen_style_ == ScreenStyle::FaderProgress) ? 0x04 : 0x05;
            buf[idx++] = 0x1F;
            buf[idx++] = cc;
            buf[idx++] = 0x01;
            buf[idx++] = screen_val_ & 0x7F;
            buf[idx++] = 0x00;
            buf[idx++] = 0x00;
            break;
        }

        case ScreenStyle::ScrollList: {
            // Use verified KnobProgress (1F 03 01 <pos> 00 00) so Program browsing
            // displays the real M1 patch name clearly instead of black screen
            const uint8_t pos_127 = (screen_len_ > 1)
                ? static_cast<uint8_t>((static_cast<uint16_t>(screen_val_) * 127u) / (screen_len_ - 1u))
                : 0u;
            buf[idx++] = 0x1F;
            buf[idx++] = 0x03;
            buf[idx++] = 0x01;
            buf[idx++] = pos_127 & 0x7F;
            buf[idx++] = 0x00;
            buf[idx++] = 0x00;
            break;
        }
        }

        // Line 1: 01 <ASCII...> 00
        buf[idx++] = 0x01;
        for (const char *p = line1_; *p != '\0' && idx < sizeof(buf) - 24; ++p) {
            buf[idx++] = static_cast<uint8_t>(*p) & 0x7F;
        }
        buf[idx++] = 0x00;

        // Line 2: 02 <ASCII...> 00
        buf[idx++] = 0x02;
        for (const char *p = line2_; *p != '\0' && idx < sizeof(buf) - 2; ++p) {
            buf[idx++] = static_cast<uint8_t>(*p) & 0x7F;
        }
        buf[idx++] = 0x00;

        buf[idx++] = 0xF7;

        host_->send_sysex(buf, idx);
    };

    // Update both Arturia (0x01) and DAW (0x02) screen targets so OLED always shows custom text
    send_for_target(0x01);
    send_for_target(0x02);
}

int8_t MiniLab3Ui::decode_relative_cc(uint8_t cc_val) noexcept
{
    // Arturia Relative #1 (offset 64): 65..127 = +1..+63, 63..0 = -1..-64
    return static_cast<int8_t>(static_cast<int>(cc_val) - 64);
}

void MiniLab3Ui::push_event(const SynthEvent &ev)
{
    if (queue_ != nullptr) {
        (void)queue_->push(ev);
    }
}

void MiniLab3Ui::on_midi_message(uint8_t status, uint8_t d1, uint8_t d2)
{
    const uint8_t type = status & 0xF0u;
    const uint8_t ch   = status & 0x0Fu;

    // Pads 1..8 on Channel 10 (Note 36..43)
    if ((type == 0x90 || type == 0x80) && ch == kPadChannel &&
        d1 >= kPadNoteBase && d1 < (kPadNoteBase + 8)) {
        const int pad_idx = static_cast<int>(d1 - kPadNoteBase);
        if (type == 0x90 && d2 > 0) {
            if (shift_held_) {
                handle_pad_press(pad_idx);
                return;
            }
        } else {
            // Restore custom RGB color after pad release (MiniLab 3 flashes white on press)
            leds_dirty_ = true;
        }
        // When Shift is not held, forward pad hits as normal MIDI notes (e.g. for M1 Drums)
    }

    // Standard keyboard / performance MIDI events -> push straight to Core 1
    if (type == 0x90) {
        SynthEvent ev{};
        ev.type    = (d2 > 0) ? EventType::NoteOn : EventType::NoteOff;
        ev.channel = ch;
        ev.data1   = d1;
        ev.data2   = d2;
        push_event(ev);
        return;
    }
    if (type == 0x80) {
        SynthEvent ev{};
        ev.type    = EventType::NoteOff;
        ev.channel = ch;
        ev.data1   = d1;
        ev.data2   = d2;
        push_event(ev);
        return;
    }
    if (type == 0xE0) {
        SynthEvent ev{};
        ev.type    = EventType::PitchBend;
        ev.channel = ch;
        ev.value   = static_cast<int16_t>(((static_cast<int>(d2) << 7) | d1) - 8192);
        push_event(ev);
        return;
    }
    if (type == 0xD0) {
        SynthEvent ev{};
        ev.type    = EventType::Aftertouch;
        ev.channel = ch;
        ev.data1   = d1;
        push_event(ev);
        return;
    }
    if (type == 0xC0) {
        SynthEvent ev{};
        ev.type    = EventType::ProgramChange;
        ev.channel = ch;
        ev.data1   = d1 % 100;
        push_event(ev);
        return;
    }

    if (type != 0xB0) {
        return;
    }

    LOG_INF("MIDI CC ch=%u cc=%u val=%u", ch + 1u, d1, d2);

    // Control Change handling
    if (d1 == kCcShift) {
        shift_held_ = (d2 >= 64);
        leds_dirty_ = true;
        return;
    }
    if (d1 == kCcMainEnc || d1 == kCcArturiaMainEnc) {
        const int8_t raw_delta = decode_relative_cc(d2);
        if (raw_delta != 0) {
            handle_main_encoder(raw_delta > 0 ? 1 : -1);
        }
        return;
    }
    if ((d1 == kCcMainClick || d1 == kCcArturiaMainClick) && d2 >= 64) {
        handle_main_click();
        return;
    }

    // Check 8 endless encoders (DAW mode relative)
    for (int i = 0; i < 8; ++i) {
        if (d1 == kCcEncoders[i]) {
            const int8_t delta = decode_relative_cc(d2);
            if (delta != 0) {
                handle_encoder(i, delta);
            }
            return;
        }
    }

    // Check 8 encoders in Arturia mode (absolute 0..127 -> mapped to 0..99)
    for (int i = 0; i < 8; ++i) {
        if (d1 == kCcArturiaEncoders[i]) {
            const int16_t target = static_cast<int16_t>((static_cast<int>(d2) * 99) / 127);
            const auto pid = static_cast<M1QuickParam>(i);
            const int8_t delta = static_cast<int8_t>(target - param_val_[static_cast<size_t>(pid)]);
            if (delta != 0) {
                handle_encoder(i, delta);
            }
            return;
        }
    }

    // Check 4 faders (DAW mode or Arturia mode)
    for (int i = 0; i < 4; ++i) {
        if (d1 == kCcFaders[i] || d1 == kCcArturiaFaders[i]) {
            handle_fader(i, d2);
            return;
        }
    }

    // Standard MIDI CCs (Mod Wheel CC1, Breath CC2, Sustain Damper CC64, All Notes Off CC123)
    SynthEvent ev{};
    if (d1 == 64) {
        ev.type    = EventType::Damper;
        ev.channel = ch;
        ev.data1   = (d2 >= 64) ? 1 : 0;
    } else if (d1 == 123) {
        ev.type    = EventType::AllNotesOff;
        ev.channel = ch;
    } else {
        ev.type    = EventType::ControlChange;
        ev.channel = ch;
        ev.data1   = d1;
        ev.data2   = d2;
    }
    push_event(ev);
}

void MiniLab3Ui::handle_pad_press(int pad_idx)
{
    if (pad_idx >= 0 && pad_idx <= 6) {
        layer_ = static_cast<UiLayer>(pad_idx + 1);
    } else {
        layer_ = UiLayer::Performance;
    }

    leds_dirty_ = true;

    if (layer_ == UiLayer::Performance) {
        request_screen_text(kLayerTitles[0], prog_name_);
    } else if (layer_ == UiLayer::EditSave) {
        char line2[24];
        snprintf(line2, sizeof(line2), "Slot %02u [Press]", static_cast<unsigned>(save_slot_));
        request_screen_text(kLayerTitles[7], line2);
    } else {
        request_screen_text(kLayerTitles[static_cast<size_t>(layer_)], "Turn Knobs 1-8");
    }
}

void MiniLab3Ui::handle_encoder(int enc_idx, int8_t delta)
{
    if (layer_ == UiLayer::Performance) {
        const auto pid = static_cast<M1QuickParam>(enc_idx);
        int16_t &val = param_val_[static_cast<size_t>(pid)];
        val = clamp_i16(static_cast<int16_t>(val + delta), 0, 99);

        if (pid == M1QuickParam::ProgramSelect) {
            prog_index_ = static_cast<uint8_t>(val);
            SynthEvent ev{};
            ev.type  = EventType::ProgramChange;
            ev.data1 = prog_index_;
            push_event(ev);
            if (prog_bank_ != nullptr) {
                char nm[11]{};
                memcpy(nm, prog_bank_ + (static_cast<size_t>(prog_index_ % 100) * 143u), 10);
                snprintf(prog_name_, sizeof(prog_name_), "%02u %.10s",
                         static_cast<unsigned>(prog_index_), nm);
            } else {
                snprintf(prog_name_, sizeof(prog_name_), "Program %02u",
                         static_cast<unsigned>(prog_index_));
            }
            request_screen_scroll("KORG M1 PROG", prog_name_, prog_index_, 100);
        } else {
            SynthEvent ev{};
            ev.type  = EventType::ParamDelta;
            ev.data1 = static_cast<uint8_t>(pid);
            ev.data2 = static_cast<uint8_t>(layer_);
            ev.value = delta;
            push_event(ev);

            char val_str[24];
            snprintf(val_str, sizeof(val_str), "%d / 99", static_cast<int>(val));
            const uint8_t bar = static_cast<uint8_t>((val * 127) / 99);
            request_screen_control(kPerfEncoderNames[enc_idx], val_str, bar,
                                   ScreenStyle::KnobProgress);
        }
        return;
    }

    // Deep Edit Layer (enc_idx 0..7 selects parameter on current edit page)
    SynthEvent ev{};
    ev.type  = EventType::ParamDelta;
    ev.data1 = static_cast<uint8_t>(enc_idx);
    ev.data2 = static_cast<uint8_t>(layer_);
    ev.value = delta;
    push_event(ev);

    char sub[24];
    snprintf(sub, sizeof(sub), "Knob %d (%+d)", enc_idx + 1, static_cast<int>(delta));
    request_screen_text(kLayerTitles[static_cast<size_t>(layer_)], sub);
}

void MiniLab3Ui::handle_fader(int fader_idx, uint8_t val)
{
    const auto pid = static_cast<M1QuickParam>(
        static_cast<uint8_t>(M1QuickParam::EnvAttack) + fader_idx);
    const int16_t scaled = static_cast<int16_t>((static_cast<int>(val) * 99) / 127);
    param_val_[static_cast<size_t>(pid)] = scaled;

    SynthEvent ev{};
    ev.type  = EventType::ParamSet;
    ev.data1 = static_cast<uint8_t>(pid);
    ev.data2 = static_cast<uint8_t>(layer_);
    ev.value = scaled;
    push_event(ev);

    char val_str[24];
    snprintf(val_str, sizeof(val_str), "%d / 99", static_cast<int>(scaled));
    request_screen_control(kFaderNames[fader_idx], val_str, val, ScreenStyle::FaderProgress);
}

void MiniLab3Ui::handle_main_encoder(int8_t delta)
{
    if (layer_ == UiLayer::EditSave) {
        int next = static_cast<int>(save_slot_) + delta;
        if (next < 0) next = 99;
        if (next > 99) next = 0;
        save_slot_ = static_cast<uint8_t>(next);

        char sub[24];
        snprintf(sub, sizeof(sub), "Slot %02u [Press]", static_cast<unsigned>(save_slot_));
        request_screen_scroll("SAVE PROGRAM", sub, save_slot_, 100);
        return;
    }

    // Browse programs 0..99 directly with the main encoder
    int next = static_cast<int>(prog_index_) + delta;
    if (next < 0) next = 99;
    if (next > 99) next = 0;
    prog_index_ = static_cast<uint8_t>(next);

    SynthEvent ev{};
    ev.type  = EventType::ProgramChange;
    ev.data1 = prog_index_;
    push_event(ev);

    LOG_INF("Program -> %02u", static_cast<unsigned>(prog_index_));

    if (prog_bank_ != nullptr) {
        char nm[11]{};
        memcpy(nm, prog_bank_ + (static_cast<size_t>(prog_index_ % 100) * 143u), 10);
        snprintf(prog_name_, sizeof(prog_name_), "%02u %.10s",
                 static_cast<unsigned>(prog_index_), nm);
    } else {
        snprintf(prog_name_, sizeof(prog_name_), "Program %02u",
                 static_cast<unsigned>(prog_index_));
    }
    request_screen_scroll("KORG M1 PROG", prog_name_, prog_index_, 100);
}

void MiniLab3Ui::handle_main_click()
{
    if (layer_ == UiLayer::EditSave) {
        SynthEvent ev{};
        ev.type  = EventType::SaveUserPatch;
        ev.data1 = save_slot_;
        push_event(ev);

        char sub[24];
        snprintf(sub, sizeof(sub), "Saved -> %02u!", static_cast<unsigned>(save_slot_));
        request_screen_text("SAVE COMPLETE", sub);
        layer_ = UiLayer::Performance;
        leds_dirty_ = true;
        return;
    }

    // Pressing main encoder in Edit layers returns to Performance layer
    if (layer_ != UiLayer::Performance) {
        layer_ = UiLayer::Performance;
        leds_dirty_ = true;
        request_screen_text("M1 PERFORM", prog_name_);
    }
}

} // namespace zm1
