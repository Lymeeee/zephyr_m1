// SPDX-License-Identifier: GPL-3.0-or-later
//
// Core 0: Zephyr USB Host MIDI implementation (C++17 layer over usb_midi_zephyr_c.c)

#include "usb_midi_host.hpp"
#include "usb_midi_zephyr_c.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(usb_midi_host, LOG_LEVEL_INF);

namespace zm1 {

namespace {

UsbMidiHost *g_host_instance = nullptr;

void rx_pkt_trampoline(const uint8_t pkt[4])
{
    if (g_host_instance != nullptr) {
        g_host_instance->handle_usb_midi_packet(pkt);
    }
}

void conn_state_trampoline(bool connected, uint16_t vid, uint16_t pid,
                           uint8_t ep_in, uint8_t ep_out)
{
    if (g_host_instance != nullptr) {
        g_host_instance->on_device_state(connected, vid, pid, ep_in, ep_out);
    }
}

uint8_t status_to_cin(uint8_t status) noexcept
{
    return (status >> 4) & 0x0Fu;
}

} // namespace

int UsbMidiHost::init(MidiMsgCallback msg_cb,
                      MidiSysExCallback sysex_cb,
                      MidiConnCallback conn_cb,
                      void *user_data)
{
    msg_cb_   = msg_cb;
    sysex_cb_ = sysex_cb;
    conn_cb_  = conn_cb;
    user_     = user_data;
    g_host_instance = this;

    return usb_midi_c_init(rx_pkt_trampoline, conn_state_trampoline);
}

void UsbMidiHost::on_device_state(bool connected, uint16_t vid, uint16_t pid,
                                  uint8_t ep_in, uint8_t ep_out)
{
    connected_    = connected;
    vid_          = vid;
    pid_          = pid;
    ep_in_        = ep_in;
    ep_out_       = ep_out;
    in_sysex_     = false;
    sysex_rx_len_ = 0;

    if (connected) {
        LOG_INF("USB MIDI device connected: VID=0x%04X PID=0x%04X (IN=0x%02X OUT=0x%02X)",
                vid, pid, ep_in, ep_out);
    } else {
        LOG_INF("USB MIDI device disconnected");
    }

    if (conn_cb_ != nullptr) {
        conn_cb_(connected, vid, pid, user_);
    }
}

void UsbMidiHost::poll()
{
    usb_midi_c_poll();
}

int UsbMidiHost::submit_bulk_in()
{
    usb_midi_c_poll();
    return 0;
}

int UsbMidiHost::submit_bulk_out(const uint8_t *data, size_t len)
{
    if (!connected_ || data == nullptr || len == 0) {
        return -ENODEV;
    }
    return usb_midi_c_bulk_out(data, len);
}

int UsbMidiHost::send_midi(uint8_t status, uint8_t d1, uint8_t d2)
{
    const uint8_t pkt[4] = {
        status_to_cin(status),
        status,
        d1,
        d2
    };
    return submit_bulk_out(pkt, sizeof(pkt));
}

int UsbMidiHost::send_sysex(const uint8_t *sysex, size_t len)
{
    if (!connected_ || sysex == nullptr || len < 2 || sysex[0] != 0xF0 || sysex[len - 1] != 0xF7) {
        return -EINVAL;
    }

    size_t pos = 0;
    size_t tx_off = 0;

    while (pos < len) {
        const size_t rem = len - pos;
        uint8_t pkt[4] = {0, 0, 0, 0};

        if (rem > 3) {
            pkt[0] = 0x04;
            pkt[1] = sysex[pos];
            pkt[2] = sysex[pos + 1];
            pkt[3] = sysex[pos + 2];
            pos += 3;
        } else if (rem == 3) {
            pkt[0] = 0x07;
            pkt[1] = sysex[pos];
            pkt[2] = sysex[pos + 1];
            pkt[3] = sysex[pos + 2];
            pos += 3;
        } else if (rem == 2) {
            pkt[0] = 0x06;
            pkt[1] = sysex[pos];
            pkt[2] = sysex[pos + 1];
            pkt[3] = 0x00;
            pos += 2;
        } else {
            pkt[0] = 0x05;
            pkt[1] = sysex[pos];
            pkt[2] = 0x00;
            pkt[3] = 0x00;
            pos += 1;
        }

        memcpy(bulk_tx_buf_ + tx_off, pkt, 4);
        tx_off += 4;

        if (tx_off == kBulkMaxPkt || pos >= len) {
            int ret = submit_bulk_out(bulk_tx_buf_, tx_off);
            if (ret < 0) {
                return ret;
            }
            tx_off = 0;
        }
    }

    return 0;
}

void UsbMidiHost::handle_usb_midi_packet(const uint8_t pkt[4])
{
    const uint8_t cin = pkt[0] & 0x0Fu;

    switch (cin) {
    case 0x04:
        if (pkt[1] == 0xF0) {
            in_sysex_ = true;
            sysex_rx_len_ = 0;
        }
        if (in_sysex_ && sysex_rx_len_ + 3 <= kSysExBufSize) {
            sysex_rx_buf_[sysex_rx_len_++] = pkt[1];
            sysex_rx_buf_[sysex_rx_len_++] = pkt[2];
            sysex_rx_buf_[sysex_rx_len_++] = pkt[3];
        }
        break;

    case 0x05:
    case 0x06:
    case 0x07: {
        const size_t count = static_cast<size_t>(cin - 0x04);
        if (pkt[1] == 0xF0) {
            in_sysex_ = true;
            sysex_rx_len_ = 0;
        }
        if (in_sysex_) {
            for (size_t i = 0; i < count && sysex_rx_len_ < kSysExBufSize; ++i) {
                sysex_rx_buf_[sysex_rx_len_++] = pkt[1 + i];
            }
            in_sysex_ = false;
            if (sysex_cb_ != nullptr && sysex_rx_len_ >= 2) {
                sysex_cb_(sysex_rx_buf_, sysex_rx_len_, user_);
            }
            sysex_rx_len_ = 0;
        }
        break;
    }

    case 0x08:
    case 0x09:
        LOG_INF("MIDI %s ch=%u note=%u vel=%u",
                (cin == 0x09 && pkt[3] > 0) ? "NoteOn" : "NoteOff",
                (pkt[1] & 0x0Fu) + 1u, pkt[2], pkt[3]);
        if (msg_cb_ != nullptr) {
            msg_cb_(pkt[1], pkt[2], pkt[3], user_);
        }
        break;
    case 0x0A:
    case 0x0B:
    case 0x0C:
    case 0x0D:
    case 0x0E:
        if (msg_cb_ != nullptr) {
            msg_cb_(pkt[1], pkt[2], pkt[3], user_);
        }
        break;

    default:
        break;
    }
}

} // namespace zm1
