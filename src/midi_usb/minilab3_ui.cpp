// SPDX-License-Identifier: GPL-3.0-or-later
//
// Core 0: Arturia MiniLab 3 SysEx OLED & RGB Pad Controller + Dual-Layer State Machine

#include "minilab3_ui.hpp"
#include "m1_synth.hpp"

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

constexpr Rgb7 kPerfDrumPadColor = {0x24, 0x12, 0x00}; // Warm amber glow in Drum/Perf mode

constexpr const char *kLayerTitles[8] = {
    "M1 PERFORM",
    "OSC 1/2",
    "VDF FILTER",
    "VDA AMP",
    "LFO / MOD",
    "MFX 1",
    "MFX 2",
    "SAVE PROGRAM",
};

constexpr const char *kFaderNames[4] = {
    "EG Attack",
    "EG Decay",
    "EG Sustain",
    "EG Release",
};

constexpr uint8_t kFaderVdaOffsets[4] = {
    29, // O_VDA_AT
    31, // O_VDA_DT
    34, // O_VDA_SL
    35, // O_VDA_RT
};

// Performance mode knobs 1..7 (knob 8 is Program Select)
constexpr M1ParamDesc kPerfKnobDescs[7] = {
    {"VDF Cutoff",   8,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
    {"VDF EG Int",  11,   0,  99, 0x00, 0, ParamScope::Osc,    ParamFmt::Unsigned},
    {"OSC2 Detune", 17, -50,  50, 0x00, 0, ParamScope::Global, ParamFmt::Signed},
    {"LFO Speed",   20,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
    {"LFO Depth",   22,   0,  99, 0x00, 0, ParamScope::Global, ParamFmt::Unsigned},
    {"MFX1 Wet",    40,   0, 100, 0x00, 0, ParamScope::Fx1,    ParamFmt::Unsigned},
    {"MFX2 Wet",    42,   0, 100, 0x00, 0, ParamScope::Fx2,    ParamFmt::Unsigned},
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

bool is_module_layer(UiLayer layer) noexcept
{
    const auto idx = static_cast<uint8_t>(layer);
    return idx >= static_cast<uint8_t>(UiLayer::EditOsc) &&
           idx <= static_cast<uint8_t>(UiLayer::EditMfx2);
}

bool is_osc_aware_layer(UiLayer layer) noexcept
{
    return layer == UiLayer::EditOsc ||
           layer == UiLayer::EditVdf ||
           layer == UiLayer::EditVda;
}

uint8_t scale_to_127(int16_t val, int8_t min_val, int8_t max_val) noexcept
{
    if (max_val <= min_val) {
        return 0;
    }
    const int32_t span = static_cast<int32_t>(max_val) - static_cast<int32_t>(min_val);
    const int32_t pos  = static_cast<int32_t>(val) - static_cast<int32_t>(min_val);
    return static_cast<uint8_t>((pos * 127) / span);
}

int16_t scale_from_127(uint8_t cc_val, int8_t min_val, int8_t max_val) noexcept
{
    const int32_t span = static_cast<int32_t>(max_val) - static_cast<int32_t>(min_val);
    return static_cast<int16_t>(static_cast<int32_t>(min_val) + (static_cast<int32_t>(cc_val) * span) / 127);
}

} // namespace

void MiniLab3Ui::init(UsbMidiHost *host, LockFreeSpscRingBuf<SynthEvent, 256> *tx_queue)
{
    host_  = host;
    queue_ = tx_queue;
    layer_           = UiLayer::Performance;
    last_edit_layer_ = UiLayer::EditOsc;
    osc_focus_       = OscFocus::Both;
    memset(sub_page_, 0, sizeof(sub_page_));
    shift_held_ = false;
    prog_index_ = 0;
    save_slot_  = 0;
    memset(edit_prog_, 0, sizeof(edit_prog_));
}

void MiniLab3Ui::set_program_bank(const uint8_t *prog_bank) noexcept
{
    prog_bank_ = prog_bank;
    if (prog_bank_ != nullptr) {
        load_edit_prog_from_bank(prog_index_);
    }
}

void MiniLab3Ui::sync_edit_program(const uint8_t *prog143) noexcept
{
    if (prog143 == nullptr) {
        return;
    }
    memcpy(edit_prog_, prog143, sizeof(edit_prog_));
    char nm[11]{};
    memcpy(nm, edit_prog_, 10);
    snprintf(prog_name_, sizeof(prog_name_), "%02u %.10s",
             static_cast<unsigned>(prog_index_), nm);
}

void MiniLab3Ui::load_edit_prog_from_bank(uint8_t prog_idx)
{
    prog_index_ = prog_idx % 100;
    if (prog_bank_ != nullptr) {
        const uint8_t *src = prog_bank_ + (static_cast<size_t>(prog_index_) * 143u);
        memcpy(edit_prog_, src, sizeof(edit_prog_));
        char nm[11]{};
        memcpy(nm, src, 10);
        snprintf(prog_name_, sizeof(prog_name_), "%02u %.10s",
                 static_cast<unsigned>(prog_index_), nm);
    } else {
        snprintf(prog_name_, sizeof(prog_name_), "Program %02u",
                 static_cast<unsigned>(prog_index_));
    }
}

void MiniLab3Ui::on_connected()
{
    LOG_INF("Initializing Arturia MiniLab 3 DAW mode, RGB pads, and OLED");
    send_daw_handshake();
    k_msleep(150);
    refresh_pad_leds();
    k_msleep(20);
    if (prog_bank_ != nullptr) {
        load_edit_prog_from_bank(prog_index_);
    }
    request_screen_scroll("KORG M1 ZEPHYR", prog_name_, prog_index_, 100);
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
    set_button_rgb(kLedShift, shift_held_ ? Rgb7{0x7F, 0x7F, 0x7F} : Rgb7{0x10, 0x10, 0x20});

    if (layer_ == UiLayer::Performance) {
        for (uint8_t i = 0; i < 8; ++i) {
            set_button_rgb(static_cast<uint8_t>(kLedPadBase + i), kPerfDrumPadColor);
        }
        return;
    }

    for (uint8_t i = 0; i < 8; ++i) {
        const bool active = (static_cast<uint8_t>(layer_) == (i + 1));
        set_button_rgb(static_cast<uint8_t>(kLedPadBase + i),
                       active ? kPageColors[i] : dim_color(kPageColors[i]));
    }
}

void MiniLab3Ui::set_program_info(uint8_t prog_idx, const char *prog_name)
{
    prog_index_ = prog_idx % 100;
    snprintf(prog_name_, sizeof(prog_name_), "%02u %.11s",
             static_cast<unsigned>(prog_index_),
             (prog_name != nullptr) ? prog_name : "Init Prog");
    request_screen_scroll("KORG M1 PROG", prog_name_, prog_index_, 100);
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

        const uint8_t hdr[] = {
            0xF0, 0x00, 0x20, 0x6B, 0x7F, 0x42, 0x04, target_mem, 0x60
        };
        memcpy(buf, hdr, sizeof(hdr));
        idx += sizeof(hdr);

        switch (screen_style_) {
        case ScreenStyle::TwoLineText:
            break;

        case ScreenStyle::KnobProgress:
        case ScreenStyle::FaderProgress:
        case ScreenStyle::PadProgress: {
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

        buf[idx++] = 0x01;
        for (const char *p = line1_; *p != '\0' && idx < sizeof(buf) - 24; ++p) {
            buf[idx++] = static_cast<uint8_t>(*p) & 0x7F;
        }
        buf[idx++] = 0x00;

        buf[idx++] = 0x02;
        for (const char *p = line2_; *p != '\0' && idx < sizeof(buf) - 2; ++p) {
            buf[idx++] = static_cast<uint8_t>(*p) & 0x7F;
        }
        buf[idx++] = 0x00;

        buf[idx++] = 0xF7;
        host_->send_sysex(buf, idx);
    };

    send_for_target(0x01);
    send_for_target(0x02);
}

int8_t MiniLab3Ui::decode_relative_cc(uint8_t cc_val) noexcept
{
    return static_cast<int8_t>(static_cast<int>(cc_val) - 64);
}

void MiniLab3Ui::push_event(const SynthEvent &ev)
{
    if (queue_ != nullptr) {
        (void)queue_->push(ev);
    }
}

void MiniLab3Ui::write_prog_byte(uint8_t offset, uint8_t value)
{
    if (offset >= sizeof(edit_prog_)) {
        return;
    }
    edit_prog_[offset] = value;

    SynthEvent ev{};
    ev.type  = EventType::ProgByteSet;
    ev.data1 = offset;
    ev.data2 = value;
    push_event(ev);
}

int16_t MiniLab3Ui::read_param_value(const M1ParamDesc &desc) const noexcept
{
    uint8_t addr = desc.offset;
    if (desc.scope == ParamScope::Osc) {
        const uint8_t base = (osc_focus_ == OscFocus::Osc2) ? kM1Osc2Base : kM1Osc1Base;
        addr = static_cast<uint8_t>(base + desc.offset);
    }
    const uint8_t raw = edit_prog_[addr];

    if (desc.mask != 0) {
        const uint8_t field = static_cast<uint8_t>((raw & desc.mask) >> desc.shift);
        if (desc.fmt == ParamFmt::OnOff && (desc.mask == 0x03 || desc.mask == 0x0C)) {
            return (field != 0) ? 1 : 0;
        }
        return static_cast<int16_t>(field);
    }

    if (desc.min_val < 0) {
        return static_cast<int16_t>(static_cast<int8_t>(raw));
    }
    return static_cast<int16_t>(raw);
}

void MiniLab3Ui::write_param_value(const M1ParamDesc &desc, int16_t val)
{
    const int16_t clamped = clamp_i16(val, desc.min_val, desc.max_val);

    auto write_at = [&](uint8_t addr) {
        if (desc.mask != 0) {
            uint8_t bits = 0;
            if (desc.fmt == ParamFmt::OnOff && (desc.mask == 0x03 || desc.mask == 0x0C)) {
                bits = (clamped != 0) ? desc.mask : 0x00;
            } else {
                bits = static_cast<uint8_t>((static_cast<uint8_t>(clamped) << desc.shift) & desc.mask);
            }
            const uint8_t next = static_cast<uint8_t>((edit_prog_[addr] & ~desc.mask) | bits);
            write_prog_byte(addr, next);
        } else {
            const uint8_t byte_val = (desc.min_val < 0)
                ? static_cast<uint8_t>(static_cast<int8_t>(clamped))
                : static_cast<uint8_t>(clamped);
            write_prog_byte(addr, byte_val);
        }
    };

    if (desc.scope == ParamScope::Osc) {
        if (osc_focus_ == OscFocus::Both || osc_focus_ == OscFocus::Osc1) {
            write_at(static_cast<uint8_t>(kM1Osc1Base + desc.offset));
        }
        if (osc_focus_ == OscFocus::Both || osc_focus_ == OscFocus::Osc2) {
            write_at(static_cast<uint8_t>(kM1Osc2Base + desc.offset));
        }
        return;
    }

    write_at(desc.offset);
}

void MiniLab3Ui::format_and_show_param(const M1ParamDesc &desc, int16_t val)
{
    char l1[24];
    char l2[24];

    if (desc.scope == ParamScope::Osc) {
        snprintf(l1, sizeof(l1), "%s [%s]", desc.name, kOscFocusTags[static_cast<uint8_t>(osc_focus_)]);
    } else {
        snprintf(l1, sizeof(l1), "%s", desc.name);
    }

    switch (desc.fmt) {
    case ParamFmt::Multisound: {
        const int idx = clamp_i16(val, 0, 99);
        if (ms_table_ != nullptr) {
            snprintf(l2, sizeof(l2), "%02d %.10s", idx, ms_table_[idx].name);
        } else {
            snprintf(l2, sizeof(l2), "Wave %02d", idx);
        }
        break;
    }
    case ParamFmt::OscMode:
        snprintf(l2, sizeof(l2), "%s", kOscModeNames[clamp_i16(val, 0, 2)]);
        break;
    case ParamFmt::Octave:
        if (val < 0) snprintf(l2, sizeof(l2), "16' (-1 Oct)");
        else if (val > 0) snprintf(l2, sizeof(l2), "4' (+1 Oct)");
        else snprintf(l2, sizeof(l2), "8' (Normal)");
        break;
    case ParamFmt::OnOff:
        snprintf(l2, sizeof(l2), "%s", (val != 0) ? "ON" : "OFF");
        break;
    case ParamFmt::MgWave:
        snprintf(l2, sizeof(l2), "%s", kMgWaveNames[clamp_i16(val, 0, 3)]);
        break;
    case ParamFmt::FxType:
        snprintf(l2, sizeof(l2), "%s", kFxTypeNames[clamp_i16(val, 0, 33)]);
        break;
    case ParamFmt::FxRouting:
        snprintf(l2, sizeof(l2), "%s", (val != 0) ? "Serial" : "Parallel");
        break;
    case ParamFmt::Signed:
        snprintf(l2, sizeof(l2), "%+d", static_cast<int>(val));
        break;
    case ParamFmt::Unsigned:
    default:
        snprintf(l2, sizeof(l2), "%d / %d", static_cast<int>(val), static_cast<int>(desc.max_val));
        break;
    }

    const uint8_t bar = scale_to_127(val, desc.min_val, desc.max_val);
    request_screen_control(l1, l2, bar, ScreenStyle::KnobProgress);
}

void MiniLab3Ui::apply_param_delta(const M1ParamDesc &desc, int8_t delta)
{
    const int16_t cur  = read_param_value(desc);
    const int16_t next = clamp_i16(static_cast<int16_t>(cur + delta), desc.min_val, desc.max_val);
    write_param_value(desc, next);
    format_and_show_param(desc, next);
}

void MiniLab3Ui::apply_param_abs(const M1ParamDesc &desc, uint8_t cc_0_127)
{
    const int16_t next = clamp_i16(scale_from_127(cc_0_127, desc.min_val, desc.max_val),
                                   desc.min_val, desc.max_val);
    write_param_value(desc, next);
    format_and_show_param(desc, next);
}

void MiniLab3Ui::show_current_page_banner()
{
    if (layer_ == UiLayer::Performance) {
        request_screen_text(kLayerTitles[0], prog_name_);
        return;
    }
    if (layer_ == UiLayer::EditSave) {
        char line2[24];
        snprintf(line2, sizeof(line2), "Slot %02u [Press]", static_cast<unsigned>(save_slot_));
        request_screen_scroll(kLayerTitles[7], line2, save_slot_, 100);
        return;
    }

    const uint8_t mod_idx = static_cast<uint8_t>(layer_) - 1u;
    const uint8_t sp      = sub_page_[static_cast<uint8_t>(layer_)] % kSubPagesPerModule;
    char l1[24];
    if (is_osc_aware_layer(layer_)) {
        snprintf(l1, sizeof(l1), "%s [%s]",
                 kLayerTitles[static_cast<uint8_t>(layer_)],
                 kOscFocusTags[static_cast<uint8_t>(osc_focus_)]);
    } else {
        snprintf(l1, sizeof(l1), "%s", kLayerTitles[static_cast<uint8_t>(layer_)]);
    }
    request_screen_text(l1, kEditPages[mod_idx][sp].title);
}

void MiniLab3Ui::cycle_osc_focus()
{
    osc_focus_ = static_cast<OscFocus>((static_cast<uint8_t>(osc_focus_) + 1u) % 3u);
    if (is_module_layer(layer_)) {
        show_current_page_banner();
    } else {
        char l2[24];
        snprintf(l2, sizeof(l2), "Target: %s", kOscFocusTags[static_cast<uint8_t>(osc_focus_)]);
        request_screen_text("OSC EDIT FOCUS", l2);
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

        // Shift + Pad 5..8 = Global Hotkeys (Shift + Pad 1..4 are reserved by MiniLab 3 MCU)
        if (shift_held_ && pad_idx >= 4) {
            if (type == 0x90 && d2 > 0) {
                handle_shift_pad(pad_idx);
            } else {
                leds_dirty_ = true;
            }
            return;
        }

        // Bare Pads 1..8 in Edit mode = One-handed Module Selectors
        if (!shift_held_ && layer_ != UiLayer::Performance) {
            if (type == 0x90 && d2 > 0) {
                handle_edit_pad(pad_idx);
            } else {
                leds_dirty_ = true;
            }
            return;
        }

        // In Performance mode (without Shift), forward pads as normal MIDI drum notes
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
        const uint8_t prog = d1 % 100;
        load_edit_prog_from_bank(prog);
        SynthEvent ev{};
        ev.type  = EventType::ProgramChange;
        ev.data1 = prog;
        push_event(ev);
        if (layer_ == UiLayer::Performance) {
            request_screen_scroll("KORG M1 PROG", prog_name_, prog_index_, 100);
        }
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

    // DAW-mode Transport CC fallback for Shift + Pad 5..8 (CC 105..108)
    if (d1 >= kCcTransportLoop && d1 <= kCcTransportRec) {
        if (d2 >= 64) {
            handle_shift_pad(4 + static_cast<int>(d1 - kCcTransportLoop));
        }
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

    // Check 8 encoders in Arturia mode (absolute 0..127)
    for (int i = 0; i < 8; ++i) {
        if (d1 == kCcArturiaEncoders[i]) {
            handle_arturia_encoder(i, d2);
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

void MiniLab3Ui::handle_shift_pad(int pad_idx)
{
    switch (pad_idx) {
    case 4: // Shift + Pad 5: Toggle Performance <-> Edit mode
        if (layer_ == UiLayer::Performance) {
            layer_ = is_module_layer(last_edit_layer_) ? last_edit_layer_ : UiLayer::EditOsc;
        } else {
            if (is_module_layer(layer_)) {
                last_edit_layer_ = layer_;
            }
            layer_ = UiLayer::Performance;
        }
        leds_dirty_ = true;
        show_current_page_banner();
        break;

    case 5: // Shift + Pad 6: Cycle OSC Edit Focus (BOTH -> OSC1 -> OSC2)
        cycle_osc_focus();
        break;

    case 6: // Shift + Pad 7: Jump to Save Program
        if (is_module_layer(layer_)) {
            last_edit_layer_ = layer_;
        }
        layer_ = UiLayer::EditSave;
        leds_dirty_ = true;
        show_current_page_banner();
        break;

    case 7: // Shift + Pad 8: Return to Performance home
        if (is_module_layer(layer_)) {
            last_edit_layer_ = layer_;
        }
        layer_ = UiLayer::Performance;
        leds_dirty_ = true;
        show_current_page_banner();
        break;

    default:
        break;
    }
}

void MiniLab3Ui::handle_edit_pad(int pad_idx)
{
    if (pad_idx >= 0 && pad_idx <= 5) {
        const auto target = static_cast<UiLayer>(pad_idx + 1);
        if (layer_ == target) {
            // Pressing already-active module pad cycles sub-page
            sub_page_[pad_idx + 1] = static_cast<uint8_t>(
                (sub_page_[pad_idx + 1] + 1u) % kSubPagesPerModule);
        } else {
            layer_ = target;
            last_edit_layer_ = target;
        }
    } else if (pad_idx == 6) {
        layer_ = UiLayer::EditSave;
    } else {
        if (is_module_layer(layer_)) {
            last_edit_layer_ = layer_;
        }
        layer_ = UiLayer::Performance;
    }

    leds_dirty_ = true;
    show_current_page_banner();
}

void MiniLab3Ui::handle_encoder(int enc_idx, int8_t delta)
{
    if (enc_idx < 0 || enc_idx >= 8) {
        return;
    }

    if (layer_ == UiLayer::Performance) {
        if (enc_idx == 7) {
            handle_main_encoder(delta > 0 ? 1 : -1);
            return;
        }
        const M1ParamDesc &desc = kPerfKnobDescs[enc_idx];
        const int16_t cur  = read_param_value(desc);
        const int16_t next = clamp_i16(static_cast<int16_t>(cur + delta), desc.min_val, desc.max_val);

        // Linked macro writes in Performance mode
        if (enc_idx == 3) { // LFO Speed: both PMG & CMG freq
            write_prog_byte(20, static_cast<uint8_t>(next));
            write_prog_byte(24, static_cast<uint8_t>(next));
        } else if (enc_idx == 4) { // LFO Depth: both PMG & CMG depth
            write_prog_byte(22, static_cast<uint8_t>(next));
            write_prog_byte(26, static_cast<uint8_t>(next));
        } else if (enc_idx == 5) { // MFX1 Wet L+R
            write_prog_byte(40, static_cast<uint8_t>(next));
            write_prog_byte(41, static_cast<uint8_t>(next));
        } else if (enc_idx == 6) { // MFX2 Wet L+R
            write_prog_byte(42, static_cast<uint8_t>(next));
            write_prog_byte(43, static_cast<uint8_t>(next));
        } else {
            write_param_value(desc, next);
        }
        format_and_show_param(desc, next);
        return;
    }

    if (is_module_layer(layer_)) {
        const uint8_t mod_idx = static_cast<uint8_t>(layer_) - 1u;
        const uint8_t sp      = sub_page_[static_cast<uint8_t>(layer_)] % kSubPagesPerModule;
        apply_param_delta(kEditPages[mod_idx][sp].knobs[enc_idx], delta);
    }
}

void MiniLab3Ui::handle_arturia_encoder(int enc_idx, uint8_t cc_val)
{
    if (enc_idx < 0 || enc_idx >= 8) {
        return;
    }

    if (layer_ == UiLayer::Performance) {
        if (enc_idx == 7) {
            const uint8_t prog = static_cast<uint8_t>((static_cast<int>(cc_val) * 99) / 127);
            if (prog != prog_index_) {
                load_edit_prog_from_bank(prog);
                SynthEvent ev{};
                ev.type  = EventType::ProgramChange;
                ev.data1 = prog_index_;
                push_event(ev);
                request_screen_scroll("KORG M1 PROG", prog_name_, prog_index_, 100);
            }
            return;
        }
        const M1ParamDesc &desc = kPerfKnobDescs[enc_idx];
        const int16_t next = clamp_i16(scale_from_127(cc_val, desc.min_val, desc.max_val),
                                       desc.min_val, desc.max_val);
        if (enc_idx == 3) {
            write_prog_byte(20, static_cast<uint8_t>(next));
            write_prog_byte(24, static_cast<uint8_t>(next));
        } else if (enc_idx == 4) {
            write_prog_byte(22, static_cast<uint8_t>(next));
            write_prog_byte(26, static_cast<uint8_t>(next));
        } else if (enc_idx == 5) {
            write_prog_byte(40, static_cast<uint8_t>(next));
            write_prog_byte(41, static_cast<uint8_t>(next));
        } else if (enc_idx == 6) {
            write_prog_byte(42, static_cast<uint8_t>(next));
            write_prog_byte(43, static_cast<uint8_t>(next));
        } else {
            write_param_value(desc, next);
        }
        format_and_show_param(desc, next);
        return;
    }

    if (is_module_layer(layer_)) {
        const uint8_t mod_idx = static_cast<uint8_t>(layer_) - 1u;
        const uint8_t sp      = sub_page_[static_cast<uint8_t>(layer_)] % kSubPagesPerModule;
        apply_param_abs(kEditPages[mod_idx][sp].knobs[enc_idx], cc_val);
    }
}

void MiniLab3Ui::handle_fader(int fader_idx, uint8_t val)
{
    if (fader_idx < 0 || fader_idx >= 4) {
        return;
    }
    const uint8_t scaled = static_cast<uint8_t>((static_cast<int>(val) * 99) / 127);
    const uint8_t off = kFaderVdaOffsets[fader_idx];

    if (osc_focus_ == OscFocus::Both || osc_focus_ == OscFocus::Osc1 || layer_ == UiLayer::Performance) {
        write_prog_byte(static_cast<uint8_t>(kM1Osc1Base + off), scaled);
    }
    if (osc_focus_ == OscFocus::Both || osc_focus_ == OscFocus::Osc2 || layer_ == UiLayer::Performance) {
        write_prog_byte(static_cast<uint8_t>(kM1Osc2Base + off), scaled);
    }

    char val_str[24];
    snprintf(val_str, sizeof(val_str), "%u / 99", static_cast<unsigned>(scaled));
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

    if (is_module_layer(layer_)) {
        // Rotate main encoder in Edit mode switches sub-pages within the active module
        const uint8_t lid = static_cast<uint8_t>(layer_);
        int next = static_cast<int>(sub_page_[lid]) + (delta > 0 ? 1 : -1);
        if (next < 0) next = kSubPagesPerModule - 1;
        if (next >= kSubPagesPerModule) next = 0;
        sub_page_[lid] = static_cast<uint8_t>(next);
        show_current_page_banner();
        return;
    }

    // Performance mode: browse programs 0..99 directly with the main encoder
    int next = static_cast<int>(prog_index_) + delta;
    if (next < 0) next = 99;
    if (next > 99) next = 0;
    load_edit_prog_from_bank(static_cast<uint8_t>(next));

    SynthEvent ev{};
    ev.type  = EventType::ProgramChange;
    ev.data1 = prog_index_;
    push_event(ev);

    LOG_INF("Program -> %02u", static_cast<unsigned>(prog_index_));
    request_screen_scroll("KORG M1 PROG", prog_name_, prog_index_, 100);
}

void MiniLab3Ui::handle_main_click()
{
    if (layer_ == UiLayer::EditSave) {
        SynthEvent ev{};
        ev.type  = EventType::SaveUserPatch;
        ev.data1 = save_slot_;
        push_event(ev);

        // Also copy into local bank view if writable, and update prog_index_
        char sub[24];
        snprintf(sub, sizeof(sub), "Saved -> %02u!", static_cast<unsigned>(save_slot_));
        request_screen_text("SAVE COMPLETE", sub);
        layer_ = UiLayer::Performance;
        leds_dirty_ = true;
        return;
    }

    if (layer_ == UiLayer::Performance) {
        // Click main encoder in Performance mode enters Edit mode
        layer_ = is_module_layer(last_edit_layer_) ? last_edit_layer_ : UiLayer::EditOsc;
        leds_dirty_ = true;
        show_current_page_banner();
        return;
    }

    if (is_osc_aware_layer(layer_)) {
        // Click main encoder on OSC-aware edit pages cycles BOTH -> OSC1 -> OSC2
        cycle_osc_focus();
        return;
    }

    // Click main encoder on global edit pages (LFO / MFX1 / MFX2) returns to Performance
    last_edit_layer_ = layer_;
    layer_ = UiLayer::Performance;
    leds_dirty_ = true;
    show_current_page_banner();
}

} // namespace zm1
