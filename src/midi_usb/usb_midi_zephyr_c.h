/* SPDX-License-Identifier: GPL-3.0-or-later */
/* C wrapper around Zephyr's C-only usbh.h / uhc.h headers */

#ifndef ZEPHYR_M1_USB_MIDI_ZEPHYR_C_H
#define ZEPHYR_M1_USB_MIDI_ZEPHYR_C_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*usb_midi_pkt_rx_cb_t)(const uint8_t pkt[4]);

int  usb_midi_c_init(usb_midi_pkt_rx_cb_t rx_cb);
void usb_midi_c_poll(void);
int  usb_midi_c_bulk_out(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_M1_USB_MIDI_ZEPHYR_C_H */
