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
  uint32_t offAtUs; ///< time_us_32() when the pull-up went off
};

void sleepydog_rp_usb_stop(SleepyDogRPUsb *u);
void sleepydog_rp_usb_restart(SleepyDogRPUsb *u);

#endif // SLEEPYDOG_RP_USB_H_
