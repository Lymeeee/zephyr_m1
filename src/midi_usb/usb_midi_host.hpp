// SPDX-License-Identifier: GPL-3.0-or-later
//
// Core 0: Zephyr USB Host MIDI driver for Arturia MiniLab 3 (and class-compliant USB MIDI)

#ifndef ZEPHYR_M1_USB_MIDI_HOST_HPP
#define ZEPHYR_M1_USB_MIDI_HOST_HPP

#include <cstddef>
#include <cstdint>

namespace zm1 {

// Callback signatures invoked on Core 0 when MIDI data arrives or device state changes
using MidiMsgCallback    = void (*)(uint8_t status, uint8_t d1, uint8_t d2, void *user);
using MidiSysExCallback  = void (*)(const uint8_t *data, size_t len, void *user);
using MidiConnCallback   = void (*)(bool connected, uint16_t vid, uint16_t pid, void *user);

class UsbMidiHost {
public:
    static constexpr uint16_t kArturiaVid   = 0x1C75;
    static constexpr uint16_t kMiniLab3Pid  = 0x028B;

    int init(MidiMsgCallback msg_cb,
             MidiSysExCallback sysex_cb,
             MidiConnCallback conn_cb,
             void *user_data);

    // Poll USB Host events & dispatch incoming MIDI packets (call periodically on Core 0)
    void poll();

    // Send a standard 3-byte MIDI message (wrapped into a 4-byte USB-MIDI Event Packet)
    int send_midi(uint8_t status, uint8_t d1, uint8_t d2);

    // Send a raw SysEx message (must begin with 0xF0 and end with 0xF7)
    // Automatically packetizes into 4-byte USB-MIDI Bulk OUT packets (CIN 0x4/0x5/0x6/0x7)
    int send_sysex(const uint8_t *sysex, size_t len);

    bool is_connected() const noexcept { return connected_; }
    bool is_minilab3() const noexcept
    {
        return connected_ && (vid_ == kArturiaVid) && (pid_ == kMiniLab3Pid);
    }

    // Internal hook called when a 4-byte USB-MIDI packet arrives from Bulk IN
    void handle_usb_midi_packet(const uint8_t pkt[4]);

    // Internal hook called on USB attach / detach
    void on_device_state(bool connected, uint16_t vid, uint16_t pid,
                         uint8_t ep_in, uint8_t ep_out);

private:
    int submit_bulk_out(const uint8_t *data, size_t len);
    int submit_bulk_in();

    MidiMsgCallback   msg_cb_   = nullptr;
    MidiSysExCallback sysex_cb_ = nullptr;
    MidiConnCallback  conn_cb_  = nullptr;
    void             *user_     = nullptr;

    bool     connected_ = false;
    uint16_t vid_       = 0;
    uint16_t pid_       = 0;
    uint8_t  ep_in_     = 0x81;
    uint8_t  ep_out_    = 0x01;

    // SysEx reassembly buffer (supports Korg M1 Program/Combi SysEx dumps too)
    static constexpr size_t kSysExBufSize = 512;
    uint8_t sysex_rx_buf_[kSysExBufSize]{};
    size_t  sysex_rx_len_ = 0;
    bool    in_sysex_     = false;

    // Bulk OUT scratch buffer (up to 64 bytes = 16 USB-MIDI packets per FS Bulk frame)
    static constexpr size_t kBulkMaxPkt = 64;
    uint8_t bulk_tx_buf_[kBulkMaxPkt]{};
};

} // namespace zm1

#endif // ZEPHYR_M1_USB_MIDI_HOST_HPP
