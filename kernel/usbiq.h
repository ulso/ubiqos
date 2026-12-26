#ifndef UBIQOS_USBIQ_H
#define UBIQOS_USBIQ_H

#include <stdint.h>
#include "../common/ubiqos_abi.h"

// A FUNcube Dongle Pro+ on the PIO USB host, in builds with UBIQOS_FUNCUBE.
// See usbiq.c.

// Core 1, from the frame timer, after pio_usb_host_frame. began is the timer's
// low word when the frame started.
void ubiqos_iq_frame(uint32_t began);

// Core 1, once a pass of its loop.
void ubiqos_iq_task(void);

// Core 1, from TinyUSB's HID callbacks. Other devices' are ignored.
void ubiqos_iq_hid_mounted(uint8_t addr, uint8_t instance);
void ubiqos_iq_hid_report(uint8_t addr, uint8_t instance, const uint8_t *report, uint16_t len);

extern const ubiqos_driver_t ubiqos_iq_driver;

#endif
