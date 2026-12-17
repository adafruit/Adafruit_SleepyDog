/*!
 * @file SleepyDogRP.cpp
 *
 * RP2040 / RP2350 sleep engine for Adafruit SleepyDog, built on the
 * arduino-pico LowPower library (core >= 6.4.0). See SleepyDogRP.h.
 *
 * Adafruit invests time and resources providing this open source code,
 * please support Adafruit and open-source hardware by purchasing
 * products from Adafruit!
 *
 * MIT License, all text here must be included in any redistribution.
 */
#if defined(ARDUINO_ARCH_RP2040)

#include "SleepyDogRP.h"
#include "SleepyDogRPUsb.h"
#include <hardware/gpio.h>
#include <hardware/structs/watchdog.h>
#include <hardware/sync.h>
#include <hardware/watchdog.h>
#include <pico/error.h>
#include <pico/time.h>

#if SLEEPYDOG_RP_LOWPOWER
#include <LowPower.h>
#if PICO_RP2350
#include <hardware/powman.h>
#include <pico/aon_timer.h>
#include <pico/low_power.h>
#endif
#if defined(PICO_CYW43_SUPPORTED)
#include <pico/cyw43_arch.h>
#endif

// Present only if the sketch defines them (same test as the core and
// LowPower use to know whether core 1 is running)
extern void setup1() __attribute__((weak));
extern void loop1() __attribute__((weak));

static_assert((int)SLEEPYDOG_KEEP_PWM == (int)LowPowerClass::KR_PWM &&
                  (int)SLEEPYDOG_KEEP_PIO == (int)LowPowerClass::KR_PIO &&
                  (int)SLEEPYDOG_KEEP_UART0 == (int)LowPowerClass::KR_UART0 &&
                  (int)SLEEPYDOG_KEEP_UART1 == (int)LowPowerClass::KR_UART1 &&
                  (int)SLEEPYDOG_KEEP_ADC == (int)LowPowerClass::KR_ADC &&
                  (int)SLEEPYDOG_KEEP_DMA == (int)LowPowerClass::KR_DMA,
              "SLEEPYDOG_KEEP_* must match LowPowerClass::KR_*");
#endif // SLEEPYDOG_RP_LOWPOWER

// Timeout given to Watchdog.enable() (0 = not enabled through SleepyDog)
static int s_wdtTimeoutMs = 0;
// What ended the last sleep and how long it was (see wake_reason)
static SleepyDogWake s_reason = SLEEPYDOG_WAKE_NONE;
static uint32_t s_sleptMs = 0;

// persist(): marker word saying the user words are valid
#define SD_PERSIST_MAGIC 0x5D0DDA7Au

/**************************************************************************/
/*!
    @brief  Remember the timeout the watchdog was enabled with, so it can be
            re-armed with the same timeout after a light sleep.
    @param  timeoutMs
            Timeout passed to Watchdog.enable(), 0 when disabled.
*/
/**************************************************************************/
void sleepydog_rp_wdt_note(int timeoutMs) { s_wdtTimeoutMs = timeoutMs; }

/**************************************************************************/
/*!
    @brief  Human readable text for a sleep call's return code.
    @param  rc
            Return code of a SleepyDog sleep call.
    @return Constant string, never NULL.
*/
/**************************************************************************/
const char *sleepydog_rp_error_string(int rc) {
  switch (rc) {
  case SLEEPYDOG_OK:
    return "OK";
  case SLEEPYDOG_ERR_UNSUPPORTED:
    return "not supported on this chip/core (see sleepCapabilities())";
  case SLEEPYDOG_ERR_NO_WAKE_SOURCE:
    return "no wake source: give a duration and/or a wake pin";
  case SLEEPYDOG_ERR_BAD_PIN:
    return "wake pin number out of range";
  case SLEEPYDOG_ERR_BAD_WAKE_MODE:
    return "wake mode must be LOW, HIGH, RISING or FALLING";
  case SLEEPYDOG_ERR_RADIO_ON:
    return "WiFi chip is powered and the radio policy is MUST_BE_OFF: call "
           "WiFi.powerOff() before sleeping";
  case SLEEPYDOG_ERR_PULLDOWN_ERRATA:
    return "RP2350-E9 (before stepping A4): no internal pull-down with a "
           "HIGH/RISING wake; use an external pull-down, or a pull-up with "
           "LOW/FALLING";
  case SLEEPYDOG_ERR_TOO_SHORT:
    return "deep sleep must be at least 10 ms";
  case SLEEPYDOG_ERR_PIN_ACTIVE:
    return "the wake pin is already at its wake level, or past the edge";
  case SLEEPYDOG_ERR_IDLE_EDGE:
    return "RP2350 deep sleep: RISING needs a pin that idles low, FALLING one "
           "that idles high";
  case PICO_ERROR_NOT_PERMITTED:
    return "not permitted (LowPower does not support FreeRTOS)";
  case PICO_ERROR_INVALID_ARG:
    return "invalid argument (Pico SDK)";
  case PICO_ERROR_INSUFFICIENT_RESOURCES:
    return "no free hardware timer alarm";
  case PICO_ERROR_PRECONDITION_NOT_MET:
    return "precondition not met (Pico SDK)";
  case PICO_ERROR_INVALID_STATE:
    return "invalid power state (Pico SDK)";
  default:
    return rc < 0 ? "Pico SDK error" : "unknown result";
  }
}

/**************************************************************************/
/*!
    @brief  What ended the last sleep (or, after a deep sleep reboot, what
            woke the chip) and how long it slept.
    @param  sleptMs
            If not NULL, receives the slept time in ms, 0 if nothing was
            slept, or SLEEPYDOG_SLEPT_UNKNOWN.
    @return A SleepyDogWake value.
*/
/**************************************************************************/
int sleepydog_rp_wake_reason(uint32_t *sleptMs) {
  if (sleptMs) {
    *sleptMs = s_sleptMs;
  }
  return s_reason;
}

#if SLEEPYDOG_RP_LOWPOWER

#if PICO_RP2350
// Deep sleep wake record in powman scratch 0..2 (the SDK owns 6 and 7):
//   [0] magic | flags | wake pin << 8, or with SD_REC_EARLY the cause << 8
//   [1] requested ms   [2] AON ms at start
#define SD_REC_MAGIC 0x5D060000u
#define SD_REC_MAGIC_MASK 0xFFFF0000u
#define SD_REC_ARMED 0x1u
#define SD_REC_PIN 0x2u
#define SD_REC_TIMER 0x4u
#define SD_REC_EARLY 0x8u // woken while going to sleep, SD_REC_CAUSE_SHIFT
#define SD_REC_PIN_SHIFT 8
#define SD_REC_CAUSE_SHIFT 8
#define SD_WDT_MAX_MS 16777
#else
#define SD_WDT_MAX_MS 8388
#endif

/**************************************************************************/
/*!
    @brief  Is the CYW43 WiFi/Bluetooth chip powered? Same test as the core's
            LowPower library: driver initialised and WL_ON driven high.
    @return true if powered, always false on boards without the chip.
*/
/**************************************************************************/
bool sleepydog_rp_radio_on(void) {
#if defined(PICO_CYW43_SUPPORTED)
  return cyw43_is_initialized(&cyw43_state) &&
         gpio_get_out_level(CYW43_PIN_WL_REG_ON);
#else
  return false;
#endif
}

// Arduino PinStatus -> the SDK's (edge, high) pair
static bool sdMapMode(PinStatus mode, bool *edge, bool *high) {
  switch (mode) {
  case LOW:
    *edge = false;
    *high = false;
    return true;
  case HIGH:
    *edge = false;
    *high = true;
    return true;
  case RISING:
    *edge = true;
    *high = true;
    return true;
  case FALLING:
    *edge = true;
    *high = false;
    return true;
  default:
    return false; // CHANGE: not supported by the hardware wake logic
  }
}

// LowPower never touches the hardware watchdog: stop it for the sleep...
static bool sdWdtPause(void) {
  // ENABLE stays set after a watchdog reboot (flashing a UF2 ends in one), with
  // the count at 0: that watchdog is not running
  const uint32_t ctrl = watchdog_hw->ctrl;
  const bool on =
      (ctrl & WATCHDOG_CTRL_ENABLE_BITS) && (ctrl & WATCHDOG_CTRL_TIME_BITS);
  if (on) {
    watchdog_disable();
  }
  return on;
}

// ...and re-arm it afterwards with the timeout it had (hardware maximum if it
// was enabled outside SleepyDog and the timeout is unknown)
static void sdWdtResume(bool wasOn) {
  if (wasOn) {
    watchdog_enable(s_wdtTimeoutMs > 0 ? s_wdtTimeoutMs : SD_WDT_MAX_MS, true);
  }
}

static void sdSetResult(int rc, SleepyDogWake why, uint32_t ms) {
  s_reason = rc ? SLEEPYDOG_WAKE_NONE : why;
  s_sleptMs = rc ? 0 : ms;
}

#if PICO_RP2350
// Erratum E9 (below) is fixed from stepping A4 on. The boot ROM version tells
// the steppings apart; the chip version register reads the same for A3 and A4.
static bool sdPadHasE9(void) { return rp2350_rom_version() < 4; }
#endif

// Validate a request; nothing is changed yet
static int sdCheck(const SleepyDogRPRequest &r) {
#if defined(__FREERTOS)
  (void)r;
  return PICO_ERROR_NOT_PERMITTED; // as LowPower itself
#else
  const bool pin = r.wakePin >= 0;
  const bool timer = r.durationMs > 0;
  bool edge, high;
  if (r.wakePin < -1 || r.wakePin >= (int)NUM_BANK0_GPIOS) {
    return SLEEPYDOG_ERR_BAD_PIN;
  }
  if (pin && !sdMapMode(r.wakeOn, &edge, &high)) {
    return SLEEPYDOG_ERR_BAD_WAKE_MODE;
  }
  if (!pin && !timer) {
    return SLEEPYDOG_ERR_NO_WAKE_SOURCE;
  }
  if (r.deep) {
#if PICO_RP2350
    if (timer && r.durationMs < PICO_LOW_POWER_MIN_PSTATE_TIME_MS) {
      return SLEEPYDOG_ERR_TOO_SHORT;
    }
#else
    // RP2040 deep sleep wakes on a pin only: a timed dormant needs an
    // external 32 kHz clock (dormantFor), which the Pico / Pico W lack
    if (timer) {
      return SLEEPYDOG_ERR_UNSUPPORTED;
    }
#endif
  }
  // Only SLEEPYDOG_RADIO_MUST_BE_OFF refuses. By default a powered WiFi chip
  // never blocks a sleep: the on-board LED of a Pico W is wired to that chip,
  // so a plain blinky has it powered too. The sketch calls WiFi.powerOff()
  // when it wants the lower current.
  if (r.radio == SLEEPYDOG_RADIO_MUST_BE_OFF && sleepydog_rp_radio_on()) {
    return SLEEPYDOG_ERR_RADIO_ON;
  }
#if PICO_RP2350
  // RP2350-E9: with the pad input enabled, a pin pulled down internally and
  // driven high latches near 2 V when released, so a HIGH level wake fires
  // again at once and a RISING edge never comes back.  Checked against the
  // pad itself, so PULL_KEEP on a pin already pulled down (the reset state of
  // an unconfigured RP2350 pin) is caught too.
  if (pin && (r.wakeOn == HIGH || r.wakeOn == RISING) && sdPadHasE9()) {
    if (r.pull == SLEEPYDOG_PULL_DOWN ||
        (r.pull == SLEEPYDOG_PULL_KEEP && gpio_is_pulled_down(r.wakePin))) {
      return SLEEPYDOG_ERR_PULLDOWN_ERRATA;
    }
  }
#endif
  return SLEEPYDOG_OK;
#endif // __FREERTOS
}

// Wake pin: set up the pull (gpio_set_pulls keeps the pin's function, so a
// UART RX pin stays a UART pin).  A pin that was never configured (function
// NULL; isolated on RP2350) is made a plain GPIO input first, or it can't wake
static void sdSetupPin(const SleepyDogRPRequest &r) {
  if (r.wakePin < 0) {
    return;
  }
  const uint pin = (uint)r.wakePin;
  if (gpio_get_function(pin) == GPIO_FUNC_NULL) {
    gpio_init(pin);
  }
  switch (r.pull) {
  case SLEEPYDOG_PULL_NONE:
    gpio_disable_pulls(pin);
    break;
  case SLEEPYDOG_PULL_UP:
    gpio_pull_up(pin);
    break;
  case SLEEPYDOG_PULL_DOWN:
    gpio_pull_down(pin);
    break;
  default: // SLEEPYDOG_PULL_KEEP
    break;
  }
  gpio_set_input_enabled(pin, true);
}

// Light sleep: LowPower resumes in place and never parks pins.  A short
// sleep keeps the USB device attached, a long one detaches it; see
// sleepydog_rp_usb_light_begin().
static int sdLight(const SleepyDogRPRequest &r) {
  const bool pin = r.wakePin >= 0;
  const bool timer = r.durationMs > 0;
  LowPower.keepRunning(r.keepRunning);
  const bool wdt = sdWdtPause();
  SleepyDogRPUsb usb;
  sleepydog_rp_usb_light_begin(&usb, pin && !timer, r.durationMs);
  int rc;
  if (pin && timer) {
    rc = LowPower.sleepUntilPin((pin_size_t)r.wakePin, r.wakeOn, r.durationMs);
  } else if (pin) {
    rc = LowPower.sleepUntilPin((pin_size_t)r.wakePin, r.wakeOn);
  } else {
    rc = LowPower.sleepFor(r.durationMs);
  }
  LowPower.keepRunning(0);
  // before the watchdog is re-armed: this may hold USB off for 100 ms
  sleepydog_rp_usb_light_end(&usb, LowPower.lastSleepMs());
  sdWdtResume(wdt);
  sdSetResult(rc,
              LowPower.wakeReason() == LowPowerClass::WAKE_PIN
                  ? SLEEPYDOG_WAKE_PIN
                  : SLEEPYDOG_WAKE_TIMER,
              LowPower.lastSleepMs());
  return rc;
}

#if PICO_RP2350
// Deep sleep: SDK power-down (Pstate) with everything but the always-on domain
// off (the core's linker script keeps no persistent RAM).  Wakes by rebooting;
// only returns on error.
static int sdDeepRP2350(const SleepyDogRPRequest &r) {
  const bool pin = r.wakePin >= 0;
  const bool timer = r.durationMs > 0;
  bool edge = false, high = false;
  if (pin) {
    sdMapMode(r.wakeOn, &edge, &high);
    // Level or edge alike: with the pin already there the wake fires as soon as
    // it is armed, and the chip then refuses to power down
    busy_wait_us_32(100); // the pull may have been set just now
    if (gpio_get(r.wakePin) == high) {
      sdSetResult(SLEEPYDOG_ERR_PIN_ACTIVE, SLEEPYDOG_WAKE_NONE, 0);
      return SLEEPYDOG_ERR_PIN_ACTIVE;
    }
  }
  // the AON (powman) timer is the alarm source and measures the sleep
  if (!aon_timer_is_running()) {
    struct timespec ts = {0, 0};
    aon_timer_start(&ts);
  }
  powman_hw->scratch[0] = SD_REC_MAGIC | SD_REC_ARMED | (pin ? SD_REC_PIN : 0) |
                          (timer ? SD_REC_TIMER : 0) |
                          (pin ? ((uint32_t)r.wakePin << SD_REC_PIN_SHIFT) : 0);
  powman_hw->scratch[1] = r.durationMs;
  powman_hw->scratch[2] = (uint32_t)powman_timer_get_ms();

  // USB device stack down first (the SDK would do it too, but leave it down
  // if the power-down is refused); core 1 is still running, so the USB lock
  // can be taken
  SleepyDogRPUsb usb;
  sleepydog_rp_usb_stop(&usb);
  const bool core1 = setup1 || loop1;
  if (core1) {
    rp2040.idleOtherCore();
  }
  const bool wdt = sdWdtPause();
  // The SDK returns with interrupts off if the power-down is refused
  const uint32_t irqs = save_and_disable_interrupts();
  restore_interrupts(irqs);
  int rc;
  if (timer) {
    if (pin) {
      // the SDK's way to wake from either: arm the GPIO, sleep on the timer
      powman_enable_gpio_wakeup(0, (uint32_t)r.wakePin, edge, high);
    }
    rc = low_power_pstate_until_aon_timer(
        aon_timer_make_timeout_time_ms(r.durationMs), nullptr, nullptr);
  } else {
    rc = low_power_pstate_until_gpio_pin_state((uint)r.wakePin, edge, high,
                                               nullptr, nullptr);
  }
  // Only reached if the power-down was refused
  const uint32_t pending = powman_hw->current_pwrup_req;
  powman_disable_all_wakeups();
  if (rc == PICO_ERROR_PRECONDITION_NOT_MET && pending) {
    // The pin or the timer fired on the way down. USB is down by now: restart,
    // as after any other deep sleep wake
    powman_hw->scratch[0] = SD_REC_MAGIC | SD_REC_ARMED | SD_REC_EARLY |
                            (pending << SD_REC_CAUSE_SHIFT);
    watchdog_reboot(0, 0, 10);
    while (true) {
      tight_loop_contents();
    }
  }
  restore_interrupts(irqs);
  powman_hw->scratch[0] = 0;
  if (core1) {
    rp2040.resumeOtherCore();
  }
  // Refused: USB back as it was (before the watchdog is re-armed: this may
  // hold the pull-up off for up to 100 ms)
  sleepydog_rp_usb_restart(&usb);
  sdWdtResume(wdt);
  if (!rc) {
    rc = PICO_ERROR_GENERIC;
  }
  sdSetResult(rc, SLEEPYDOG_WAKE_NONE, 0);
  return rc;
}

// Runs before setup(): if this boot is the wake from a SleepyDog deep sleep,
// record why and for how long.  The record is accepted only when the last
// reset really was a switched-core power-down, and is cleared once read, so a
// later RUN-pin or watchdog reset is never reported as a deep sleep wake.
static void __attribute__((constructor)) sdCaptureDeepWake(void) {
  const uint32_t rec = powman_hw->scratch[0];
  if ((rec & SD_REC_MAGIC_MASK) != SD_REC_MAGIC || !(rec & SD_REC_ARMED)) {
    return;
  }
  powman_hw->scratch[0] = 0;
  const bool early = rec & SD_REC_EARLY;
  if (!early &&
      !(powman_hw->chip_reset & POWMAN_CHIP_RESET_HAD_SWCORE_PD_BITS)) {
    return;
  }
  // LAST_SWCORE_PWRUP is one-hot (as the SDK's own pico_low_power_test reads
  // it; the register header's list looks like plain numbers): bit 1 = pwrup0
  // (the GPIO wake the SDK arms), bit 6 = alarm
  const uint32_t src =
      early ? (rec >> SD_REC_CAUSE_SHIFT) & 0x7F : powman_hw->last_swcore_pwrup;
  const uint32_t armed = rec & (SD_REC_PIN | SD_REC_TIMER);
  SleepyDogWake why = SLEEPYDOG_WAKE_NONE;
  if (src & (1u << 1)) {
    why = SLEEPYDOG_WAKE_DEEP_PIN;
  } else if (src & (1u << 6)) {
    why = SLEEPYDOG_WAKE_DEEP_TIMER;
  } else if (armed == SD_REC_PIN) {
    why = SLEEPYDOG_WAKE_DEEP_PIN;
  } else if (armed == SD_REC_TIMER) {
    why = SLEEPYDOG_WAKE_DEEP_TIMER;
  }
  if (why != SLEEPYDOG_WAKE_NONE) {
    s_reason = why;
    s_sleptMs = (uint32_t)powman_timer_get_ms() - powman_hw->scratch[2];
  }
}
#else // RP2040

// Deep sleep wake record in watchdog scratch 0 (scratch 4..7 belong to the
// SDK / bootrom, 1..3 hold the persist() words): magic | flags | pin << 8
#define SD_REC_MAGIC 0x5D040000u
#define SD_REC_MAGIC_MASK 0xFFFF0000u
#define SD_REC_ARMED 0x1u
#define SD_REC_WOKEN 0x2u // set only once dormant has returned on the pin
#define SD_REC_PIN_SHIFT 8

// Deep sleep on RP2040: dormant until the pin (oscillators stopped, unused
// pins parked in a low-leakage state), then a watchdog reboot, so it behaves
// like deep sleep elsewhere.  The USB device stack is torn down first, so the
// SDK does not bring it back up (D+ pull-up on, the host sees an attach)
// between the wake and the reboot.  Only returns on error.
static int sdDeepRP2040(const SleepyDogRPRequest &r) {
  // With the pin already at its wake level, or already past the armed edge,
  // dormant returns at once: the board would reboot and sleep again in a loop.
  // Edges included: measured on a Pico W, RISING with the pin high and
  // FALLING with it low both wake at once, as on the RP2350.
  bool edge = false, high = false;
  sdMapMode(r.wakeOn, &edge, &high);
  (void)edge;
  busy_wait_us_32(100); // the pull may have been set just now
  if (gpio_get(r.wakePin) == high) {
    sdSetResult(SLEEPYDOG_ERR_PIN_ACTIVE, SLEEPYDOG_WAKE_NONE, 0);
    return SLEEPYDOG_ERR_PIN_ACTIVE;
  }
  uint64_t keep = r.keepPins;
#if defined(PICO_CYW43_SUPPORTED)
  // WL_ON keeps driving the (powered-off) WiFi chip's enable low instead of
  // floating while parked
  keep |= 1ULL << CYW43_PIN_WL_REG_ON;
#endif
  watchdog_hw->scratch[0] =
      SD_REC_MAGIC | SD_REC_ARMED | ((uint32_t)r.wakePin << SD_REC_PIN_SHIFT);
  const bool wdt = sdWdtPause();
  SleepyDogRPUsb usb;
  sleepydog_rp_usb_stop(&usb);
  LowPower.keepPins(keep);
  LowPower.setPinRestore(false); // rebooting anyway: leave them parked
  const int rc = LowPower.dormantUntilPin((pin_size_t)r.wakePin, r.wakeOn);
  if (rc == 0) {
    watchdog_hw->scratch[0] |= SD_REC_WOKEN;
    watchdog_reboot(0, 0, 10);
    while (true) {
      tight_loop_contents();
    }
  }
  // dormant refused: put everything back
  LowPower.setPinRestore(true);
  LowPower.keepPins(0);
  watchdog_hw->scratch[0] = 0;
  sleepydog_rp_usb_restart(&usb);
  sdWdtResume(wdt);
  sdSetResult(rc, SLEEPYDOG_WAKE_NONE, 0);
  return rc;
}

// Runs before setup(): if this boot is SleepyDog's reboot after an RP2040
// deep sleep, report a pin wake (no clock runs while dormant, so the slept
// time is unknown).  Accepted only if dormant returned on the pin (the WOKEN
// flag, set just before the reboot) and the reset really was a watchdog one,
// so no other reset is reported as a pin wake.  Cleared once read.
static void __attribute__((constructor)) sdCaptureDeepWake(void) {
  const uint32_t rec = watchdog_hw->scratch[0];
  if ((rec & SD_REC_MAGIC_MASK) != SD_REC_MAGIC || !(rec & SD_REC_ARMED)) {
    return;
  }
  watchdog_hw->scratch[0] = 0;
  if (!(rec & SD_REC_WOKEN) || !watchdog_hw->reason) {
    return; // reset before the wake, or power-on / RUN reset since
  }
  s_reason = SLEEPYDOG_WAKE_DEEP_PIN;
  s_sleptMs = SLEEPYDOG_SLEPT_UNKNOWN;
}
#endif // PICO_RP2350

/**************************************************************************/
/*!
    @brief  Sleep as described by a request (the engine behind every public
            RP sleep call).
    @param  r
            The request.
    @return 0 after a light sleep, an error code otherwise. A successful
            deep sleep does not return (the chip reboots on wake).
*/
/**************************************************************************/
int sleepydog_rp_sleep(const SleepyDogRPRequest &r) {
  const int rc = sdCheck(r);
  if (rc) {
    sdSetResult(rc, SLEEPYDOG_WAKE_NONE, 0);
    return rc;
  }
  sdSetupPin(r);
  if (!r.deep) {
    return sdLight(r);
  }
#if PICO_RP2350
  return sdDeepRP2350(r);
#else
  return sdDeepRP2040(r);
#endif
}

/**************************************************************************/
/*!
    @brief  Sleep modes and wake sources available on this chip and core.
    @return SLEEPYDOG_CAP_* bits OR-ed together, 0 if sleep is unavailable.
*/
/**************************************************************************/
uint32_t sleepydog_rp_capabilities(void) {
#if defined(__FREERTOS)
  return 0;
#else
  uint32_t caps = SLEEPYDOG_CAP_LIGHT_TIMER | SLEEPYDOG_CAP_LIGHT_PIN |
                  SLEEPYDOG_CAP_LIGHT_PIN_TIMER;
#if PICO_RP2350
  caps |= SLEEPYDOG_CAP_DEEP_TIMER | SLEEPYDOG_CAP_DEEP_PIN |
          SLEEPYDOG_CAP_DEEP_PIN_TIMER | SLEEPYDOG_CAP_DEEP_LOW_POWER;
#else
  // RP2040: dormant until a pin + reboot. Not DEEP_LOW_POWER: dormant is
  // about 0.8 mA on a Pico, 1.2 mA on a Pico W, barely below light sleep.
  caps |= SLEEPYDOG_CAP_DEEP_PIN;
#endif
  return caps;
#endif
}

/**************************************************************************/
/*!
    @brief  Keep or read up to two 32-bit words that survive a deep sleep
            reboot and other soft resets (not a power cycle or RUN reset).
            RP2350: powman scratch 3..5. RP2040: watchdog scratch 1..3.
    @param  words
            Words to store, or buffer for the words read.
    @param  count
            Number of words, 1 to SLEEPYDOG_PERSIST_WORDS.
    @param  write
            true to store, false to read.
    @return true on success; on read, false if nothing was stored since the
            last power-on (the buffer is then zeroed).
*/
/**************************************************************************/
bool sleepydog_rp_persist(uint32_t *words, uint8_t count, bool write) {
  if (!words || count == 0 || count > SLEEPYDOG_PERSIST_WORDS) {
    return false;
  }
#if PICO_RP2350
  io_rw_32 *mark = &powman_hw->scratch[3];
  io_rw_32 *store = &powman_hw->scratch[4];
#else
  io_rw_32 *mark = &watchdog_hw->scratch[1];
  io_rw_32 *store = &watchdog_hw->scratch[2];
#endif
  if (write) {
    for (uint8_t i = 0; i < SLEEPYDOG_PERSIST_WORDS; i++) {
      store[i] = i < count ? words[i] : 0;
    }
    *mark = SD_PERSIST_MAGIC;
    return true;
  }
  const bool valid = *mark == SD_PERSIST_MAGIC;
  for (uint8_t i = 0; i < count; i++) {
    words[i] = valid ? store[i] : 0;
  }
  return valid;
}

/**************************************************************************/
/*!
    @brief  Watchdog.sleep() on RP: a light sleep with a timer, as
            Watchdog.sleep() is on ESP32. The watchdog is paused and
            re-armed, and USB is handled as for lightSleep(): a sleep of up
            to 10 s keeps the device attached (with the post-wake repair), a
            longer one detaches it for the sleep. Like any light sleep it
            masks every other interrupt and idles core 1 until the wake.
            Falls back to a plain sleep_ms() if the sleep is refused
            (FreeRTOS, or no free timer alarm), so it never returns early.
    @param  ms
            Time to sleep in ms; 0 or less returns at once.
    @return The time slept in ms.
*/
/**************************************************************************/
int sleepydog_rp_watchdog_sleep(int ms) {
  if (ms <= 0) {
    return 0;
  }
  SleepyDogRPRequest r = {false,
                          (uint32_t)ms,
                          -1,
                          LOW,
                          SLEEPYDOG_PULL_KEEP,
                          SLEEPYDOG_RADIO_IGNORE,
                          0,
                          0};
  if (sleepydog_rp_sleep(r) != SLEEPYDOG_OK) {
    sleep_ms((uint32_t)ms);
  }
  return ms;
}

/**************************************************************************/
/*!
    @brief  Dormant that resumes in place, for the legacy RP2350 API
            (goToSleepUntil(ms, true), goToSleepUntilPin()). Watchdog paused.
            USB: the device stack is torn down for the dormant (the host
            sees an unplug) and brought back after it as the sketch left
            it: attached again after at least 100 ms off, or still detached
            if the sketch had detached it (USB.disconnect(),
            TinyUSBDevice.detach()), so its own connect / attach after the
            wake makes the host enumerate.
    @param  pin
            GPIO to wake on, or -1 for a timed dormant.
    @param  mode
            LOW, HIGH, RISING or FALLING (pin wake only).
    @param  ms
            Dormant time in ms (timed dormant only).
    @return 0 on success, error code otherwise.
*/
/**************************************************************************/
int sleepydog_rp_legacy_dormant(int pin, PinStatus mode, uint32_t ms) {
  const bool wdt = sdWdtPause();
  // Owned here rather than by the SDK, which brings the stack back up
  // attached (undoing a sketch's detach) and at once (an instant pin wake
  // would be a sub-millisecond unplug).  Only when the dormant will go
  // ahead: LowPower / the SDK refuse a bad pin or mode, or a timed dormant
  // shorter than the SDK's minimum, before they touch USB, and the host
  // must not see an unplug for a sleep that never happens.
  bool edge, high;
#if PICO_RP2350
  const bool goes =
      pin >= 0 ? pin < (int)NUM_BANK0_GPIOS && sdMapMode(mode, &edge, &high)
               : ms > PICO_LOW_POWER_MIN_DORMANT_TIME_MS;
#else
  // a timed RP2040 dormant needs an external clock, which LowPower lacks
  const bool goes =
      pin >= 0 && pin < (int)NUM_BANK0_GPIOS && sdMapMode(mode, &edge, &high);
#endif
  SleepyDogRPUsb usb = {};
  if (goes) {
    sleepydog_rp_usb_stop(&usb);
  }
  const int rc = pin >= 0 ? LowPower.dormantUntilPin((pin_size_t)pin, mode)
                          : LowPower.dormantFor(ms);
  sleepydog_rp_usb_restart(&usb);
  sdWdtResume(wdt);
  sdSetResult(rc, pin >= 0 ? SLEEPYDOG_WAKE_PIN : SLEEPYDOG_WAKE_TIMER,
              LowPower.lastSleepMs());
  return rc;
}

#else // !SLEEPYDOG_RP_LOWPOWER: core < 6.4.0, or TinyUSB host < 6.5.0

/**************************************************************************/
/*!
    @brief  Radio state is not tracked without the LowPower engine.
    @return false
*/
/**************************************************************************/
bool sleepydog_rp_radio_on(void) { return false; }

/**************************************************************************/
/*!
    @brief  Sleep is unavailable without the LowPower engine.
    @param  r
            Ignored.
    @return SLEEPYDOG_ERR_UNSUPPORTED
*/
/**************************************************************************/
int sleepydog_rp_sleep(const SleepyDogRPRequest &r) {
  (void)r;
  return SLEEPYDOG_ERR_UNSUPPORTED;
}

/**************************************************************************/
/*!
    @brief  No sleep capabilities without the LowPower engine.
    @return 0
*/
/**************************************************************************/
uint32_t sleepydog_rp_capabilities(void) { return 0; }

/**************************************************************************/
/*!
    @brief  persist() needs the LowPower engine (core >= 6.4.0).
    @param  words
            Ignored.
    @param  count
            Ignored.
    @param  write
            Ignored.
    @return false
*/
/**************************************************************************/
bool sleepydog_rp_persist(uint32_t *words, uint8_t count, bool write) {
  (void)words;
  (void)count;
  (void)write;
  return false;
}

/**************************************************************************/
/*!
    @brief  Watchdog.sleep() without the LowPower engine (core < 6.4.0,
            TinyUSB host mode on core < 6.5.0): sleep_ms(), as before.
    @param  ms
            Time to sleep in ms; 0 or less returns at once.
    @return The time slept in ms.
*/
/**************************************************************************/
int sleepydog_rp_watchdog_sleep(int ms) {
  if (ms <= 0) {
    return 0;
  }
  sleep_ms((uint32_t)ms);
  return ms;
}

/**************************************************************************/
/*!
    @brief  Legacy dormant needs the LowPower engine.
    @param  pin
            Ignored.
    @param  mode
            Ignored.
    @param  ms
            Ignored.
    @return SLEEPYDOG_ERR_UNSUPPORTED
*/
/**************************************************************************/
int sleepydog_rp_legacy_dormant(int pin, PinStatus mode, uint32_t ms) {
  (void)pin;
  (void)mode;
  (void)ms;
  return SLEEPYDOG_ERR_UNSUPPORTED;
}

#endif // SLEEPYDOG_RP_LOWPOWER

#endif // ARDUINO_ARCH_RP2040
