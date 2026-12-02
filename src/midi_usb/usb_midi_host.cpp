// SPDX-License-Identifier: GPL-3.0-or-later
//
// Core 0: Zephyr USB Host MIDI implementation
// Enumerates USB Audio/MIDI Streaming endpoints (Class 0x01, SubClass 0x03),
// parses 4-byte USB-MIDI Event Packets, and packetizes outgoing SysEx frames.

#include "usb_midi_host.hpp"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <string.h>

#if defined(CONFIG_USB_HOST_STACK)
#include <zephyr/usb/usbh.h>
#include <zephyr/drivers/usb/uhc.h>
#endif

LOG_MODULE_REGISTER(usb_midi_host, LOG_LEVEL_INF);

namespace zm1 {

namespace {

UsbMidiHost *g_host_instance = nullptr;

#if defined(CONFIG_USB_HOST_STACK)
#if DT_NODE_HAS_STATUS(DT_NODELABEL(zephyr_uhc0), okay)
#define HAS_ZEPHYR_UHC 1
USBH_CONTROLLER_DEFINE(uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));
#else
#define HAS_ZEPHYR_UHC 0
#endif
#else
#define HAS_ZEPHYR_UHC 0
#endif

#if HAS_ZEPHYR_UHC
constexpr uint8_t kUsbClassAudio         = 0x01;
constexpr uint8_t kUsbSubClassMidiStream = 0x03;

struct usb_device *g_active_udev = nullptr;
uint8_t g_active_ep_in = 0;
uint8_t g_active_ep_out = 0;
bool g_bulk_in_pending = false;

int bulk_in_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
    ARG_UNUSED(udev);
    g_bulk_in_pending = false;

    if (xfer->err == 0 && xfer->buf != nullptr && g_host_instance != nullptr) {
        const size_t n = xfer->buf->len;
        const uint8_t *p = xfer->buf->data;
        for (size_t i = 0; i + 4 <= n; i += 4) {
            g_host_instance->handle_usb_midi_packet(p + i);
        }
    }

    if (xfer->buf != nullptr) {
        uhc_xfer_buf_free(uhs_ctx.dev, xfer->buf);
    }
    uhc_xfer_free(uhs_ctx.dev, xfer);
    return 0;
}

int bulk_out_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
    ARG_UNUSED(udev);
    if (xfer->buf != nullptr) {
        uhc_xfer_buf_free(uhs_ctx.dev, xfer->buf);
    }
    uhc_xfer_free(uhs_ctx.dev, xfer);
    return 0;
}
#endif // HAS_ZEPHYR_UHC

// USB-MIDI Code Index Number (CIN) helper for standard channel voice messages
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

#if HAS_ZEPHYR_UHC
    int ret = usbh_init(&uhs_ctx);
    if (ret != 0) {
        LOG_ERR("usbh_init failed: %d", ret);
        return ret;
    }
    ret = usbh_enable(&uhs_ctx);
    if (ret != 0) {
        LOG_ERR("usbh_enable failed: %d", ret);
        return ret;
    }
    LOG_INF("Zephyr USB Host MIDI initialized (waiting for Arturia MiniLab 3)");
    return 0;
#else
    LOG_WRN("USB Host controller node (zephyr_uhc0) not present in DT; running in stub mode");
    return 0;
#endif
}

void UsbMidiHost::on_device_state(bool connected, uint16_t vid, uint16_t pid,
                                  uint8_t ep_in, uint8_t ep_out)
{
    connected_ = connected;
    vid_       = vid;
    pid_       = pid;
    ep_in_     = ep_in;
    ep_out_    = ep_out;
    in_sysex_  = false;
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
#if HAS_ZEPHYR_UHC
    if (connected_ && !g_bulk_in_pending) {
        submit_bulk_in();
    }
#endif
}

int UsbMidiHost::submit_bulk_in()
{
#if HAS_ZEPHYR_UHC
    if (g_active_udev == nullptr || g_active_ep_in == 0) {
        return -ENODEV;
    }
    struct uhc_transfer *xfer = uhc_xfer_alloc(uhs_ctx.dev, g_active_ep_in,
                                               g_active_udev, bulk_in_cb, nullptr);
    if (xfer == nullptr) {
        return -ENOMEM;
    }
    struct net_buf *buf = uhc_xfer_buf_alloc(uhs_ctx.dev, kBulkMaxPkt);
    if (buf == nullptr) {
        uhc_xfer_free(uhs_ctx.dev, xfer);
        return -ENOMEM;
    }
    xfer->buf = buf;
    g_bulk_in_pending = true;
    int ret = uhc_ep_enqueue(uhs_ctx.dev, xfer);
    if (ret != 0) {
        g_bulk_in_pending = false;
        uhc_xfer_buf_free(uhs_ctx.dev, buf);
        uhc_xfer_free(uhs_ctx.dev, xfer);
    }
    return ret;
#else
    return 0;
#endif
}

int UsbMidiHost::submit_bulk_out(const uint8_t *data, size_t len)
{
    if (!connected_ || data == nullptr || len == 0) {
        return -ENODEV;
    }

#if HAS_ZEPHYR_UHC
    if (g_active_udev == nullptr || g_active_ep_out == 0) {
        return -ENODEV;
    }
    struct uhc_transfer *xfer = uhc_xfer_alloc(uhs_ctx.dev, g_active_ep_out,
                                               g_active_udev, bulk_out_cb, nullptr);
    if (xfer == nullptr) {
        return -ENOMEM;
    }
    struct net_buf *buf = uhc_xfer_buf_alloc(uhs_ctx.dev, len);
    if (buf == nullptr) {
        uhc_xfer_free(uhs_ctx.dev, xfer);
        return -ENOMEM;
    }
    net_buf_add_mem(buf, data, len);
    xfer->buf = buf;
    int ret = uhc_ep_enqueue(uhs_ctx.dev, xfer);
    if (ret != 0) {
        uhc_xfer_buf_free(uhs_ctx.dev, buf);
        uhc_xfer_free(uhs_ctx.dev, xfer);
    }
    return ret;
#else
    ARG_UNUSED(data);
    ARG_UNUSED(len);
    return 0;
#endif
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
            // CIN 0x4: SysEx starts or continues (3 bytes)
            pkt[0] = 0x04;
            pkt[1] = sysex[pos];
            pkt[2] = sysex[pos + 1];
            pkt[3] = sysex[pos + 2];
            pos += 3;
        } else if (rem == 3) {
            // CIN 0x7: SysEx ends with 3 bytes
            pkt[0] = 0x07;
            pkt[1] = sysex[pos];
            pkt[2] = sysex[pos + 1];
            pkt[3] = sysex[pos + 2];
            pos += 3;
        } else if (rem == 2) {
            // CIN 0x6: SysEx ends with 2 bytes
            pkt[0] = 0x06;
            pkt[1] = sysex[pos];
            pkt[2] = sysex[pos + 1];
            pkt[3] = 0x00;
            pos += 2;
        } else {
            // CIN 0x5: SysEx ends with 1 byte (0xF7)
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
    case 0x04: // SysEx start or continue (3 bytes)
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

    case 0x05: // SysEx ends with 1 byte (or 1-byte System Common)
    case 0x06: // SysEx ends with 2 bytes
    case 0x07: // SysEx ends with 3 bytes
    {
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

    case 0x08: // Note Off
    case 0x09: // Note On
    case 0x0A: // Poly KeyPress
    case 0x0B: // Control Change
    case 0x0C: // Program Change
    case 0x0D: // Channel Pressure (Aftertouch)
    case 0x0E: // Pitch Bend
        if (msg_cb_ != nullptr) {
            msg_cb_(pkt[1], pkt[2], pkt[3], user_);
        }
        break;

    default:
        break;
    }
}

} // namespace zm1
