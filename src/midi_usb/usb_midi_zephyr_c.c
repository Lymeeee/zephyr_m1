/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pure C bridge to Zephyr USB Host (usbh.h / uhc.h) */

#include "usb_midi_zephyr_c.h"

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

#if defined(CONFIG_USB_HOST_STACK)
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/drivers/usb/uhc.h>
#endif

LOG_MODULE_REGISTER(usb_midi_c, LOG_LEVEL_INF);

static usb_midi_pkt_rx_cb_t g_rx_cb = NULL;
static usb_midi_conn_cb_t g_conn_cb = NULL;

#if defined(CONFIG_USB_HOST_STACK) && DT_NODE_HAS_STATUS(DT_NODELABEL(zephyr_uhc0), okay)
#define HAS_ZEPHYR_UHC 1
USBH_CONTROLLER_DEFINE(uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

static struct usb_device *g_active_udev = NULL;
static uint16_t g_active_vid = 0;
static uint16_t g_active_pid = 0;
static uint8_t g_active_ep_in = 0;
static uint8_t g_active_ep_out = 0;
static uint16_t g_active_ep_in_mps = 64;
static bool g_bulk_in_pending = false;

/* Deferred connection state notification delivered on usb_midi_ui thread */
static volatile int8_t g_pending_conn_state = 0; /* 0=none, 1=connected, -1=disconnected */
K_SEM_DEFINE(g_bulk_out_sem, 1, 1);

static int bulk_in_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
    ARG_UNUSED(udev);
    g_bulk_in_pending = false;

    if (xfer->err == 0 && xfer->buf != NULL && g_rx_cb != NULL) {
        size_t n = xfer->buf->len;
        const uint8_t *p = xfer->buf->data;
        for (size_t i = 0; i + 4 <= n; i += 4) {
            if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 0 || p[i + 3] != 0) {
                g_rx_cb(p + i);
            }
        }
    }

    if (xfer->buf != NULL) {
        uhc_xfer_buf_free(uhs_ctx.dev, xfer->buf);
    }
    uhc_xfer_free(uhs_ctx.dev, xfer);
    return 0;
}

static int bulk_out_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
    ARG_UNUSED(udev);
    if (xfer->err != 0) {
        LOG_WRN("USB MIDI Bulk OUT err=%d", xfer->err);
    }
    if (xfer->buf != NULL) {
        uhc_xfer_buf_free(uhs_ctx.dev, xfer->buf);
    }
    uhc_xfer_free(uhs_ctx.dev, xfer);
    k_sem_give(&g_bulk_out_sem);
    return 0;
}

static int midi_class_init(struct usbh_class_data *const c_data)
{
    ARG_UNUSED(c_data);
    return 0;
}

static int midi_class_probe(struct usbh_class_data *const c_data,
                            struct usb_device *const udev,
                            const uint8_t iface)
{
    ARG_UNUSED(c_data);

    if (udev == NULL || udev->cfg_desc == NULL) {
        return -EINVAL;
    }

    /* Already bound to an active MIDI device */
    if (g_active_udev != NULL) {
        return -EBUSY;
    }

    const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)udev->cfg_desc;
    const uint16_t total_len = sys_le16_to_cpu(cfg->wTotalLength);
    const uint8_t *raw = (const uint8_t *)udev->cfg_desc;

    bool in_midi_iface = false;
    uint8_t found_ep_in = 0;
    uint8_t found_ep_out = 0;
    uint16_t found_ep_in_mps = 64;

    uint16_t off = 0;
    while (off + sizeof(struct usb_desc_header) <= total_len) {
        const struct usb_desc_header *hdr = (const struct usb_desc_header *)(raw + off);
        if (hdr->bLength < sizeof(struct usb_desc_header) || off + hdr->bLength > total_len) {
            break;
        }

        if (hdr->bDescriptorType == USB_DESC_INTERFACE &&
            hdr->bLength >= sizeof(struct usb_if_descriptor)) {
            const struct usb_if_descriptor *ifd = (const struct usb_if_descriptor *)hdr;
            /* USB Audio Class (0x01), MIDIStreaming SubClass (0x03) */
            in_midi_iface = (ifd->bInterfaceClass == 0x01 && ifd->bInterfaceSubClass == 0x03);
            if (in_midi_iface) {
                LOG_INF("Found USB MIDIStreaming interface #%u (probe iface=0x%02X)",
                        ifd->bInterfaceNumber, iface);
            }
        } else if (in_midi_iface &&
                   hdr->bDescriptorType == USB_DESC_ENDPOINT &&
                   hdr->bLength >= sizeof(struct usb_ep_descriptor)) {
            const struct usb_ep_descriptor *epd = (const struct usb_ep_descriptor *)hdr;
            const uint8_t xfer_type = epd->bmAttributes & USB_EP_TRANSFER_TYPE_MASK;
            if (xfer_type == USB_EP_TYPE_BULK) {
                if ((epd->bEndpointAddress & USB_EP_DIR_MASK) == USB_EP_DIR_IN) {
                    if (found_ep_in == 0) {
                        found_ep_in = epd->bEndpointAddress;
                        found_ep_in_mps = sys_le16_to_cpu(epd->wMaxPacketSize);
                    }
                } else {
                    if (found_ep_out == 0) {
                        found_ep_out = epd->bEndpointAddress;
                    }
                }
            }
        }

        off += hdr->bLength;
    }

    if (found_ep_in == 0 && found_ep_out == 0) {
        return -ENOTSUP;
    }

    g_active_udev = udev;
    g_active_vid = sys_le16_to_cpu(udev->dev_desc.idVendor);
    g_active_pid = sys_le16_to_cpu(udev->dev_desc.idProduct);
    g_active_ep_in = found_ep_in;
    g_active_ep_out = found_ep_out;
    g_active_ep_in_mps = (found_ep_in_mps > 0 && found_ep_in_mps <= 64) ? found_ep_in_mps : 64;
    g_bulk_in_pending = false;
    g_pending_conn_state = 1;

    LOG_INF("Bound USB MIDI device VID=0x%04X PID=0x%04X (EP IN=0x%02X MPS=%u, EP OUT=0x%02X)",
            g_active_vid, g_active_pid, g_active_ep_in, g_active_ep_in_mps, g_active_ep_out);
    return 0;
}

static int midi_class_removed(struct usbh_class_data *const c_data)
{
    if (c_data != NULL && c_data->udev == g_active_udev) {
        g_active_udev = NULL;
        g_active_ep_in = 0;
        g_active_ep_out = 0;
        g_bulk_in_pending = false;
        g_pending_conn_state = -1;
        LOG_INF("USB MIDI device removed");
    }
    return 0;
}

static struct usbh_class_api g_midi_class_api = {
    .init = midi_class_init,
    .probe = midi_class_probe,
    .removed = midi_class_removed,
};

USBH_DEFINE_CLASS(usb_midi_class, &g_midi_class_api, NULL, NULL);

#else
#define HAS_ZEPHYR_UHC 0
#endif

int usb_midi_c_init(usb_midi_pkt_rx_cb_t rx_cb, usb_midi_conn_cb_t conn_cb)
{
    g_rx_cb = rx_cb;
    g_conn_cb = conn_cb;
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
    LOG_INF("Zephyr USB Host controller enabled");
    return 0;
#else
    LOG_WRN("USB Host controller node (zephyr_uhc0) not enabled in DT; MIDI USB in stub mode");
    return 0;
#endif
}

void usb_midi_c_poll(void)
{
#if HAS_ZEPHYR_UHC
    int8_t conn_ev = g_pending_conn_state;
    if (conn_ev != 0) {
        g_pending_conn_state = 0;
        if (g_conn_cb != NULL) {
            if (conn_ev > 0) {
                g_conn_cb(true, g_active_vid, g_active_pid, g_active_ep_in, g_active_ep_out);
            } else {
                g_conn_cb(false, 0, 0, 0, 0);
            }
        }
    }

    if (g_active_udev == NULL || g_active_ep_in == 0 || g_bulk_in_pending) {
        return;
    }
    struct uhc_transfer *xfer = uhc_xfer_alloc(uhs_ctx.dev, g_active_ep_in,
                                               g_active_udev, (void *)bulk_in_cb, NULL);
    if (xfer == NULL) {
        return;
    }
    struct net_buf *buf = uhc_xfer_buf_alloc(uhs_ctx.dev, g_active_ep_in_mps);
    if (buf == NULL) {
        uhc_xfer_free(uhs_ctx.dev, xfer);
        return;
    }
    if (uhc_xfer_buf_add(uhs_ctx.dev, xfer, buf) != 0) {
        uhc_xfer_buf_free(uhs_ctx.dev, buf);
        uhc_xfer_free(uhs_ctx.dev, xfer);
        return;
    }
    g_bulk_in_pending = true;
    if (uhc_ep_enqueue(uhs_ctx.dev, xfer) != 0) {
        g_bulk_in_pending = false;
        uhc_xfer_buf_free(uhs_ctx.dev, buf);
        uhc_xfer_free(uhs_ctx.dev, xfer);
    }
#endif
}

int usb_midi_c_bulk_out(const uint8_t *data, size_t len)
{
#if HAS_ZEPHYR_UHC
    if (g_active_udev == NULL || g_active_ep_out == 0 || data == NULL || len == 0) {
        return -ENODEV;
    }
    if (k_sem_take(&g_bulk_out_sem, K_MSEC(100)) != 0) {
        LOG_WRN("USB MIDI Bulk OUT timeout waiting for previous transfer");
        return -EBUSY;
    }
    struct uhc_transfer *xfer = uhc_xfer_alloc(uhs_ctx.dev, g_active_ep_out,
                                               g_active_udev, (void *)bulk_out_cb, NULL);
    if (xfer == NULL) {
        k_sem_give(&g_bulk_out_sem);
        LOG_WRN("USB MIDI Bulk OUT xfer alloc failed");
        return -ENOMEM;
    }
    struct net_buf *buf = uhc_xfer_buf_alloc(uhs_ctx.dev, len);
    if (buf == NULL) {
        uhc_xfer_free(uhs_ctx.dev, xfer);
        k_sem_give(&g_bulk_out_sem);
        LOG_WRN("USB MIDI Bulk OUT buf alloc failed");
        return -ENOMEM;
    }
    net_buf_add_mem(buf, data, len);
    if (uhc_xfer_buf_add(uhs_ctx.dev, xfer, buf) != 0) {
        uhc_xfer_buf_free(uhs_ctx.dev, buf);
        uhc_xfer_free(uhs_ctx.dev, xfer);
        k_sem_give(&g_bulk_out_sem);
        return -EINVAL;
    }
    int ret = uhc_ep_enqueue(uhs_ctx.dev, xfer);
    if (ret != 0) {
        uhc_xfer_buf_free(uhs_ctx.dev, buf);
        uhc_xfer_free(uhs_ctx.dev, xfer);
        k_sem_give(&g_bulk_out_sem);
        LOG_WRN("USB MIDI Bulk OUT enqueue failed: %d", ret);
    }
    return ret;
#else
    ARG_UNUSED(data);
    ARG_UNUSED(len);
    return 0;
#endif
}
