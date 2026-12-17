/*!
 * @file SleepyDogRPUsb.cpp
 *
 * Internal: keeps the RP2040 / RP2350 native USB device port in a state a USB
 * host can cope with across a sleep (see SleepyDogRPUsb.h).
 *
 * The SDK's dormant and power-down code (pico_low_power) tears the TinyUSB
 * device stack down before it switches the clocks, and brings it back up
 * right after a dormant wake, which turns the D+ pull-up on again (the
 * device reconnects to the host). For a sleep that reboots on wake that
 * reconnect is a short false attach, and if the power-down is refused the
 * stack is left torn down. So SleepyDog tears the stack down itself first:
 * the SDK then finds it not running and leaves it alone, and SleepyDog
 * brings it back only where the sketch resumes.
 *
 * Adafruit invests time and resources providing this open source code,
 * please support Adafruit and open-source hardware by purchasing
 * products from Adafruit!
 *
 * MIT License, all text here must be included in any redistribution.
 */
#if defined(ARDUINO_ARCH_RP2040)

#include "SleepyDogRPUsb.h"
#include "SleepyDogRPGate.h"
#include <string.h>

// Only with a USB device stack: none with NO_USB, and in Adafruit TinyUSB
// host mode the native port is a host (LowPower's weak tud_* stubs report no
// device stack, and tud_connect() etc. are not linked at all there). Not with
// FreeRTOS, where LowPower refuses every sleep.
#if SLEEPYDOG_RP_LOWPOWER && !defined(NO_USB) &&                               \
    !(defined(USE_TINYUSB) && defined(USE_TINYUSB_HOST)) &&                    \
    !defined(__FREERTOS)
#define SD_USB_DEVICE 1
#else
#define SD_USB_DEVICE 0
#endif

#if SD_USB_DEVICE
#include <hardware/irq.h>
#include <hardware/structs/resets.h>
#include <hardware/structs/usb.h>
#include <hardware/sync.h>
#include <pico/mutex.h>
#include <pico/time.h>

#if defined(USE_TINYUSB)
// Adafruit TinyUSB: its tusb.h is not on every include path (and <tusb.h> can
// resolve to the core's SDK copy), so declare the few device calls used here.
// The signatures are the same as in tusb.h. The enums mirror tusb_role_t and
// tusb_speed_t with the same value range, so they get the same size under any
// -fshort-enums setting.
typedef enum {
  SD_TUSB_ROLE_INVALID = 0,
  SD_TUSB_ROLE_DEVICE = 1,
  SD_TUSB_ROLE_HOST = 2
} sd_tusb_role_t;
typedef enum {
  SD_TUSB_SPEED_FULL = 0,
  SD_TUSB_SPEED_LOW = 1,
  SD_TUSB_SPEED_HIGH = 2,
  SD_TUSB_SPEED_AUTO = 0xaa,
  SD_TUSB_SPEED_INVALID = 0xff
} sd_tusb_speed_t;
typedef struct {
  sd_tusb_role_t role;
  sd_tusb_speed_t speed;
} sd_tusb_rhport_init_t;
extern "C" {
bool tud_inited(void);
bool tud_deinit(uint8_t rhport);
bool tud_rhport_init(uint8_t rhport, const sd_tusb_rhport_init_t *rh_init);
}
// The library's USB lock (Adafruit_TinyUSB_rp2040.cpp), taken by its USB
// task interrupt before every tud_task(). Weak: if a later library renames
// it, the address is NULL and the teardown runs without it (as the SDK's).
extern mutex_t __usb_mutex __attribute__((weak));
static mutex_t *sdUsbMutex(void) { return &__usb_mutex; }
static const sd_tusb_rhport_init_t sdRhInit = {SD_TUSB_ROLE_DEVICE,
                                               SD_TUSB_SPEED_FULL};
#else
// Pico SDK stack in the core: tusb.h and the core's USB lock
#include <USB.h>
// LowPower stops PLL_USB and clk_usb in light sleep while no host is using
// the port (its usbInUse(): connected and not suspended), on RP2040 and on
// the RP2350 Arm cores (its LP_LIGHT_SLEEP_CLOCKS)
#if PICO_RP2040 || !defined(__riscv)
#define SD_USB_LIGHT_GATES_CLOCK 1
#endif
static mutex_t *sdUsbMutex(void) { return &USB.mutex; }
static const tusb_rhport_init_t sdRhInit = {TUSB_ROLE_DEVICE, TUSB_SPEED_FULL};
#endif

/*! Shortest time the pull-up stays off when SleepyDog detaches the device
 * and attaches it again in place, so the host sees a clean unplug. A hub
 * sees a disconnect after 2.5 us of SE0 (USB 2.0 TDDIS); this is far longer,
 * the length of a host's attach debounce (TATTDB, 100 ms), to give its
 * software time to handle the unplug. Provisional. */
#define SD_USB_MIN_OFF_MS 100

// USB task interrupts take the same lock with a try (they skip a turn when
// it is held), so holding it keeps tud_task() off while the stack changes.
// The core's Serial takes it too (CoreMutex: waits if the other core holds
// it, gives up at once if this core does), so while SleepyDog holds it a
// loop1() can't print into a torn-down stack. Bounded: a core 1 stopped
// while holding it must not hang the sleep.
static bool sdUsbLock(void) {
  mutex_t *m = sdUsbMutex();
  return m && mutex_enter_timeout_ms(m, 100);
}

static void sdUsbUnlock(bool locked) {
  if (locked) {
    mutex_exit(sdUsbMutex());
  }
}

// The native port is a device, out of reset, with its D+ pull-up on (the host
// sees it attached)
static bool sdUsbAttached(void) {
  return (resets_hw->reset_done & RESETS_RESET_USBCTRL_BITS) &&
         (usb_hw->main_ctrl & USB_MAIN_CTRL_CONTROLLER_EN_BITS) &&
         !(usb_hw->main_ctrl & USB_MAIN_CTRL_HOST_NDEVICE_BITS) &&
         (usb_hw->sie_ctrl & USB_SIE_CTRL_PULLUP_EN_BITS);
}

/*! A light sleep at least this long that missed a host bus reset ends with
 * a re-enumeration even if the device had no address yet: the host's
 * requests went unanswered that long and it may have given up. Shorter
 * sleeps leave it to the host's own retries, so a sketch that sleeps in
 * short steps can still be enumerated. Provisional. */
#define SD_USB_HEAL_MIN_SLEEP_MS 1000

/*! A timed light sleep longer than this, or one with no timer at all (pin
 * only, unbounded), detaches the USB device for the whole sleep, so the host
 * never meets a device that doesn't answer: the COM port / drive goes away
 * and comes back after the wake. Shorter sleeps stay attached (with the
 * post-wake repair). 10 s: longer than the RP2040 watchdog maximum (8.4 s),
 * so the classic "Watchdog.sleep() up to the watchdog period" loop keeps its
 * port; well below the 30 s Windows sleeps that passed 16/16 attached and
 * the ~40 s pin-only sleep after which Windows failed the port. Provisional. */
#define SD_USB_LONG_SLEEP_MS 10000

// Wait until the pull-up has been off for SD_USB_MIN_OFF_MS
static void sdUsbHoldOff(uint32_t offAtUs) {
  while (time_us_32() - offAtUs < SD_USB_MIN_OFF_MS * 1000u) {
    tight_loop_contents();
  }
}
#endif // SD_USB_DEVICE

/**************************************************************************/
/*!
    @brief  Before a deep sleep or dormant: tear the USB device stack down
            (D+ pull-up off, controller reset), so the host sees an unplug
            and the SDK does not bring the stack back up after a dormant
            wake. Does nothing without a running device stack.
    @param  u
            Receives what was changed, for sleepydog_rp_usb_restart(). The
            USB stack's lock stays held until then.
*/
/**************************************************************************/
void sleepydog_rp_usb_stop(SleepyDogRPUsb *u) {
  memset(u, 0, sizeof(*u));
#if SD_USB_DEVICE
  if (!tud_inited()) {
    return;
  }
  u->wasAttached = sdUsbAttached();
  // held until restart() (or the reboot): with the core's stack, tud_deinit()
  // leaves the "mounted" state set, so Serial would still try to send
  u->locked = sdUsbLock();
  tud_deinit(0);
  u->stopped = true;
  u->offAtUs = time_us_32();
#endif
}

/**************************************************************************/
/*!
    @brief  After a sleep that returned (light-resume dormant, or a refused
            deep sleep): bring the USB device stack back up as it was. If the
            device was attached the host has seen it leave, so the pull-up
            stays off for at least SD_USB_MIN_OFF_MS in all. If the sketch
            had detached it, it is detached again straight away.
    @param  u
            What sleepydog_rp_usb_stop() changed.
*/
/**************************************************************************/
void sleepydog_rp_usb_restart(SleepyDogRPUsb *u) {
#if SD_USB_DEVICE
  if (!u->stopped) {
    return;
  }
  u->stopped = false;
  if (u->wasAttached) {
    sdUsbHoldOff(u->offAtUs);
  }
  if (u->wasAttached) {
    tud_rhport_init(0, &sdRhInit);
  } else {
    // dcd_init() ends by turning the pull-up on: with interrupts off it goes
    // off again within a microsecond, far below what a host can see
    const uint32_t irqs = save_and_disable_interrupts();
    tud_rhport_init(0, &sdRhInit);
    hw_clear_bits(&usb_hw->sie_ctrl, USB_SIE_CTRL_PULLUP_EN_BITS);
    restore_interrupts(irqs);
  }
  sdUsbUnlock(u->locked);
  u->locked = false;
#else
  (void)u;
#endif
}

/**************************************************************************/
/*!
    @brief  Before a light sleep. Light sleep keeps the USB controller
            clocked (where a host uses it) but masks its interrupt, so the
            device stays attached and the hardware acknowledges the host's
            requests, but nothing answers them. If the host resets the port
            meanwhile, the device keeps its old address (only software clears
            it), the host's requests to address 0 go unanswered, and after
            its retries the host gives the port up ("Device Descriptor
            Request Failed") and never tries again. So the USB interrupt is
            held off here too (LowPower and the SDK only re-enable what was
            enabled when the sleep started), and light_end() looks at the bus
            before the stack runs again.

            A long sleep (no timer, or longer than SD_USB_LONG_SLEEP_MS) is
            not watched but detached for its whole length instead, and so is
            any sleep with the core's Pico SDK stack while no host is using
            the port (not connected, or suspended), when LowPower stops the
            USB clock. The pull-up bit is what tud_disconnect(),
            TinyUSBDevice.detach() and USB.disconnect() clear, on both
            stacks; a device the sketch detached itself is left alone, so a
            second detach or attach is harmless.
    @param  u
            Receives what was changed, for sleepydog_rp_usb_light_end().
    @param  untimed
            true if the sleep has no timer (wakes on a pin only).
    @param  ms
            The sleep's timer in ms (ignored if untimed).
*/
/**************************************************************************/
void sleepydog_rp_usb_light_begin(SleepyDogRPUsb *u, bool untimed,
                                  uint32_t ms) {
  memset(u, 0, sizeof(*u));
#if SD_USB_DEVICE
  if (!tud_inited() || !sdUsbAttached()) {
    return; // no device stack, or the sketch detached it: leave it alone
  }
  u->wasAttached = true;
  // Long sleep: the host would go unanswered for long enough to give up
  bool detach = untimed || ms > SD_USB_LONG_SLEEP_MS;
  bool holdOff = detach;
#if defined(SD_USB_LIGHT_GATES_CLOCK)
  // LowPower makes the same test later, after core 1 is idled. tud_task()
  // (run from a 1 ms alarm) changes the answer when it handles a bus reset,
  // so keep it off until the sleep is over and both tests agree.
  u->locked = sdUsbLock();
  if (!detach && !(tud_connected() && !tud_suspended())) {
    // LowPower is about to stop the USB clock: an unclocked device can't
    // even see a bus reset, so a host that comes (cable plugged in, PC woken
    // from sleep) would meet a dead device. Detach for the sleep instead.
    detach = true;
    holdOff = tud_connected(); // suspended: the host has it enumerated
  }
#endif
  if (detach) {
    hw_clear_bits(&usb_hw->sie_ctrl, USB_SIE_CTRL_PULLUP_EN_BITS);
    u->detached = true;
    u->hostSaw = holdOff;
    u->offAtUs = time_us_32();
    return;
  }
  if (get_core_num() != 0) {
    // USBCTRL_IRQ belongs to core 0 (USB starts there) and irq_set_enabled()
    // only reaches the calling core's NVIC: from core 1 the bus can't be
    // watched, and core 0 handles any reset as soon as it is resumed
    return;
  }
  u->watched = true;
  u->irqWasOn = irq_is_enabled(USBCTRL_IRQ);
  irq_set_enabled(USBCTRL_IRQ, false);
#else
  (void)untimed;
  (void)ms;
#endif
}

/**************************************************************************/
/*!
    @brief  After a light sleep. A device detached for the sleep (a long
            sleep, or the core's stack with the USB clock stopped) is
            attached again, after SD_USB_MIN_OFF_MS in all (for the clock
            case only if a host had it enumerated). SleepyDog never waits
            for the host to enumerate it. If the
            host reset the port while the device slept, and it may have
            given up (the device still had an address, or the sleep was at
            least SD_USB_HEAL_MIN_SLEEP_MS), the device is detached, the
            stack handles the reset, and after
            SD_USB_MIN_OFF_MS it is attached again: the host sees a clean
            unplug and replug and enumerates afresh. Otherwise the USB
            interrupt is simply given back.
    @param  u
            What sleepydog_rp_usb_light_begin() changed.
    @param  sleptMs
            How long the sleep was.
*/
/**************************************************************************/
void sleepydog_rp_usb_light_end(SleepyDogRPUsb *u, uint32_t sleptMs) {
#if SD_USB_DEVICE
  sdUsbUnlock(u->locked);
  u->locked = false;
  if (u->detached) {
    u->detached = false;
    if (u->hostSaw) {
      sdUsbHoldOff(u->offAtUs); // the host saw it leave
    }
    hw_set_bits(&usb_hw->sie_ctrl, USB_SIE_CTRL_PULLUP_EN_BITS);
    return;
  }
  if (!u->watched) {
    return;
  }
  u->watched = false;
  const bool missedReset =
      (usb_hw->sie_status & USB_SIE_STATUS_BUS_RESET_BITS) &&
      ((usb_hw->dev_addr_ctrl & USB_ADDR_ENDP_ADDRESS_BITS) ||
       sleptMs >= SD_USB_HEAL_MIN_SLEEP_MS) &&
      sdUsbAttached();
  uint32_t offAtUs = 0;
  if (missedReset) {
    hw_clear_bits(&usb_hw->sie_ctrl, USB_SIE_CTRL_PULLUP_EN_BITS);
    offAtUs = time_us_32();
  }
  // the stack now handles the reset (address 0, unmounted) while detached
  irq_set_enabled(USBCTRL_IRQ, u->irqWasOn);
  if (missedReset) {
    sdUsbHoldOff(offAtUs);
    hw_set_bits(&usb_hw->sie_ctrl, USB_SIE_CTRL_PULLUP_EN_BITS);
  }
#else
  (void)u;
  (void)sleptMs;
#endif
}

#endif // ARDUINO_ARCH_RP2040
