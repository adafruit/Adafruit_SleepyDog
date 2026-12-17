/*!
 * @file SleepyDogRPUsb.h
 *
 * Internal: how the RP2040 / RP2350 sleep engine keeps the native USB device
 * port in a state a USB host can cope with across a sleep. Not part of the
 * public API.
 *
 * MIT License, all text here must be included in any redistribution.
 */
#ifndef SLEEPYDOG_RP_USB_H_
#define SLEEPYDOG_RP_USB_H_

#include <stdbool.h>
#include <stdint.h>

/*! Internal: what SleepyDog changed on the USB device for one sleep, so it
 * can be undone afterwards. Zero = nothing changed. */
struct SleepyDogRPUsb {
  bool stopped;     ///< device stack torn down by sleepydog_rp_usb_stop()
  bool wasAttached; ///< the pull-up was on when the sleep started
  bool locked;      ///< SleepyDog holds the USB stack's lock
  bool detached;    ///< light sleep: SleepyDog turned the pull-up off
  bool hostSaw;     ///< re-attach only after SD_USB_MIN_OFF_MS in all
  bool watched;     ///< light sleep: USB interrupt held off, bus watched
  bool irqWasOn;    ///< USBCTRL_IRQ was enabled before the sleep
  uint32_t offAtUs; ///< time_us_32() when the pull-up went off
};

void sleepydog_rp_usb_stop(SleepyDogRPUsb *u);
void sleepydog_rp_usb_restart(SleepyDogRPUsb *u);
void sleepydog_rp_usb_light_begin(SleepyDogRPUsb *u, bool untimed, uint32_t ms);
void sleepydog_rp_usb_light_end(SleepyDogRPUsb *u, uint32_t sleptMs);

#endif // SLEEPYDOG_RP_USB_H_
