/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pure C bridge to Zephyr USB Host (usbh.h / uhc.h) */

#include "usb_midi_zephyr_c.h"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>

#if defined(CONFIG_USB_HOST_STACK)
#include <zephyr/usb/usbh.h>
#include <zephyr/drivers/usb/uhc.h>
#endif

LOG_MODULE_REGISTER(usb_midi_c, LOG_LEVEL_INF);

static usb_midi_pkt_rx_cb_t g_rx_cb = NULL;

#if defined(CONFIG_USB_HOST_STACK) && DT_NODE_HAS_STATUS(DT_NODELABEL(zephyr_uhc0), okay)
#define HAS_ZEPHYR_UHC 1
USBH_CONTROLLER_DEFINE(uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

static struct usb_device *g_active_udev = NULL;
static uint8_t g_active_ep_in = 0;
static uint8_t g_active_ep_out = 0;
static bool g_bulk_in_pending = false;

static int bulk_in_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
    ARG_UNUSED(udev);
    g_bulk_in_pending = false;

    if (xfer->err == 0 && xfer->buf != NULL && g_rx_cb != NULL) {
        size_t n = xfer->buf->len;
        const uint8_t *p = xfer->buf->data;
        for (size_t i = 0; i + 4 <= n; i += 4) {
            g_rx_cb(p + i);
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
    if (xfer->buf != NULL) {
        uhc_xfer_buf_free(uhs_ctx.dev, xfer->buf);
    }
    uhc_xfer_free(uhs_ctx.dev, xfer);
    return 0;
}
#else
#define HAS_ZEPHYR_UHC 0
#endif

int usb_midi_c_init(usb_midi_pkt_rx_cb_t rx_cb)
{
    g_rx_cb = rx_cb;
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
    if (g_active_udev == NULL || g_active_ep_in == 0 || g_bulk_in_pending) {
        return;
    }
    struct uhc_transfer *xfer = uhc_xfer_alloc(uhs_ctx.dev, g_active_ep_in,
                                               g_active_udev, (void *)bulk_in_cb, NULL);
    if (xfer == NULL) {
        return;
    }
    struct net_buf *buf = uhc_xfer_buf_alloc(uhs_ctx.dev, 64);
    if (buf == NULL) {
        uhc_xfer_free(uhs_ctx.dev, xfer);
        return;
    }
    xfer->buf = buf;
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
    struct uhc_transfer *xfer = uhc_xfer_alloc(uhs_ctx.dev, g_active_ep_out,
                                               g_active_udev, (void *)bulk_out_cb, NULL);
    if (xfer == NULL) {
        return -ENOMEM;
    }
    struct net_buf *buf = uhc_xfer_buf_alloc(uhs_ctx.dev, len);
    if (buf == NULL) {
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
