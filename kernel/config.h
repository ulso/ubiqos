#ifndef UBIQOS_CONFIG_H
#define UBIQOS_CONFIG_H

#include <stdbool.h>

// /sd/config.txt: what this machine is called, and what network it belongs to.
//
// Read once, at boot, by the filesystem server as soon as the card is up and
// before /sd/startup runs. Nothing here is a system call: the values are the
// kernel's, and the file is the kernel's to read -- see the note on secrecy in
// config.c, which is the whole reason this is not simply a file like any other.

void ubiqos_config_read(void);

// True once the card has been tried, whether or not there was one and whether
// or not it held a file. Anything that needs the hostname waits for this rather
// than racing it: mDNS announces a name once, and announcing the wrong one and
// correcting it later is worse than starting a moment after the card.
bool ubiqos_config_done(void);
void ubiqos_config_give_up(void);   // no filesystem server: nothing is coming

// Never null. "ubiqos" when the file said nothing, which is what the machine
// has always been called.
const char *ubiqos_config_hostname(void);

// Empty when the file did not say. Empty is the question `wifi connect` asks;
// a value is the answer it does not have to.
const char *ubiqos_config_ssid(void);
bool ubiqos_config_has_password(void);

// "ssid\0password\0", the shape ubiqos_wifi_join wants, or null when the file
// did not give both. This is the only way the password leaves config.c, and it
// goes to the wifi service and nowhere else. The password itself is never
// returned on its own, because there is no caller that needs to see it.
const char *ubiqos_config_credentials(void);

// The board's own address on the USB cable, host byte order: 192.168.7.1
// unless the file said otherwise. The computer at the other end is offered the
// next one, by DHCP, on a /24 -- see kernel/lwipdhcpd.c.
#include <stdint.h>
uint32_t ubiqos_config_usb_address(void);

// Whether there is a network on the USB cable, which is what usb_address is
// the board's end of: on every RP2350 build, and on an STM32 built with both
// the USB device and lwIP -- the Feather STM32F405. The NUCLEO boards' network
// is Ethernet, and an address kept for a link that does not exist is a
// setting that does nothing.
#if UBIQOS_CHIP_STM32
#define UBIQOS_HAS_USB_NETWORK (UBIQOS_STM32_USB && UBIQOS_LWIP)
#else
#define UBIQOS_HAS_USB_NETWORK 1
#endif
void ubiqos_config_address_text(uint32_t a, char out[16]);

// Seconds between the keepalives the WiFi sends its router, 10 unless the
// file said otherwise; 0 means none. See keep_alive in kernel/ehnet.c.
uint32_t ubiqos_config_wifi_keepalive(void);

// The settings kept in flash for a board with no card: their text into out,
// and its length, 0 when none are kept. And keeping one, or forgetting it with
// an empty value -- a sector erase, so the filesystem server's to call. 0, or
// one of UBIQOS_CFG_E*. See the note in config.c.
int32_t ubiqos_config_stored(char *out, uint32_t cap);
int32_t ubiqos_config_store(const char *key, const char *value);

#endif
