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
#include <hardware/gpio.h>
#include <hardware/irq.h>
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
static uint64_t s_wokenBy = 0; // GPIOs that ended it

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
    @brief  What ended the last sleep (or, after a deep sleep reboot, what
            woke the chip) and how long it slept.
    @param  sleptMs
            If not NULL, receives the slept time in ms, 0 if nothing was
            slept, or SLEEPYDOG_SLEPT_UNKNOWN.
    @param  pins
            If not NULL, receives the GPIOs that ended the sleep (bit n =
            GPIO n), 0 if it was not a pin.
    @return A SleepyDogWake value.
*/
/**************************************************************************/
int sleepydog_rp_wake_reason(uint32_t *sleptMs, uint64_t *pins) {
  if (pins) {
    *pins = s_wokenBy;
  }
  if (sleptMs) {
    *sleptMs = s_sleptMs;
  }
  return s_reason;
}

#if SLEEPYDOG_RP_LOWPOWER

#if PICO_RP2350
// Deep sleep wake record in powman scratch 0..2 (the SDK owns 6 and 7):
//   [0] magic | flags   [1] wake pins, 8 bits per powman slot   [2] AON ms at
//   start
#define SD_REC_MAGIC 0x5D060000u
#define SD_REC_MAGIC_MASK 0xFFFF0000u
#define SD_REC_ARMED 0x1u
#define SD_REC_PIN 0x2u
#define SD_REC_TIMER 0x4u
#define SD_REC_EARLY 0x8u // woken while going to sleep: cause in bits 8..14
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

// The lowest GPIO of a non-empty mask
static uint sdFirstPin(uint64_t mask) { return (uint)__builtin_ctzll(mask); }

// The condition a pin of the set wakes on
static PinStatus sdWakeOn(const SleepyDogPins &p, uint pin) {
  const uint64_t bit = 1ULL << pin;
  return (p.low & bit)    ? LOW
         : (p.high & bit) ? HIGH
         : (p.fall & bit) ? FALLING
                          : RISING;
}

// The same as a GPIO_IRQ_* event
static uint32_t sdEvent(const SleepyDogPins &p, uint pin) {
  switch (sdWakeOn(p, pin)) {
  case LOW:
    return GPIO_IRQ_LEVEL_LOW;
  case HIGH:
    return GPIO_IRQ_LEVEL_HIGH;
  case FALLING:
    return GPIO_IRQ_EDGE_FALL;
  default:
    return GPIO_IRQ_EDGE_RISE;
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

static void sdSetResult(int rc, SleepyDogWake why, uint32_t ms,
                        uint64_t pins = 0) {
  s_reason = rc ? SLEEPYDOG_WAKE_NONE : why;
  s_sleptMs = rc ? 0 : ms;
  s_wokenBy = s_reason == SLEEPYDOG_WAKE_PIN ? pins : 0;
}

#if PICO_RP2350
// Erratum E9 (below) is fixed from stepping A4 on. The boot ROM version tells
// the steppings apart; the chip version register reads the same for A3 and A4.
static bool sdPadHasE9(void) { return rp2350_rom_version() < 4; }
#endif

/**************************************************************************/
/*!
    @brief  Can this chip do this sleep? Nothing is changed.
    @param  deep
            true = deep sleep.
    @param  ms
            Timer wake after this many ms, 0 = none.
    @param  pins
            Wake pins, already set up by sleepydog_setup_wake_pin().
    @return 0 or an error code.
*/
/**************************************************************************/
int sleepydog_check_sleep(bool deep, uint32_t ms, const SleepyDogPins &pins) {
#if defined(__FREERTOS)
  (void)deep;
  (void)ms;
  (void)pins;
  return PICO_ERROR_NOT_PERMITTED; // as LowPower itself
#else
  if (!pins.all() && !ms) {
    return SLEEPYDOG_ERR_NO_WAKE_SOURCE;
  }
  if (deep) {
#if PICO_RP2350
    if (__builtin_popcountll(pins.all()) > SLEEPYDOG_DEEP_PINS_MAX) {
      return SLEEPYDOG_ERR_TOO_MANY_PINS;
    }
    if (ms && ms < PICO_LOW_POWER_MIN_PSTATE_TIME_MS) {
      return SLEEPYDOG_ERR_TOO_SHORT;
    }
    // An edge wake fires as soon as it is armed if the pin is already past the
    // edge, so RISING can't work on a pin that idles high, nor FALLING on one
    // that idles low
    for (uint64_t m = pins.rise | pins.fall; m; m &= m - 1) {
      const uint pin = sdFirstPin(m);
      if ((pins.rise >> pin) & 1 ? gpio_is_pulled_up(pin)
                                 : gpio_is_pulled_down(pin)) {
        return SLEEPYDOG_ERR_IDLE_EDGE;
      }
    }
#else
    // RP2040 deep sleep wakes on pins only: a timed dormant needs an external
    // 32 kHz clock (dormantFor), which the Pico / Pico W lack
    if (ms) {
      return SLEEPYDOG_ERR_NO_DEEP_TIMER;
    }
#endif
  }
  return SLEEPYDOG_OK;
#endif // __FREERTOS
}

/**************************************************************************/
/*!
    @brief  Checks a wake pin and sets up its pull and input. gpio_set_pulls()
            keeps the pin's function, so a UART RX pin stays a UART pin. A pin
            that was never configured (function NULL; isolated on RP2350) is
            made a plain GPIO input first, or it can't wake.
    @param  pin
            GPIO number.
    @param  when
            LOW, HIGH, RISING or FALLING.
    @param  pull
            Pull to apply.
    @return 0 or a SLEEPYDOG_ERR_* code (the pin is then unchanged).
*/
/**************************************************************************/
int sleepydog_setup_wake_pin(int &pin, int when, SleepyDogPull pull) {
  if (pin < 0 || pin >= (int)NUM_BANK0_GPIOS) {
    return SLEEPYDOG_ERR_BAD_PIN;
  }
#if PICO_RP2350
  // RP2350-E9: with the pad input enabled, a pin pulled down internally and
  // driven high latches near 2 V when released, so a HIGH level wake fires
  // again at once and a RISING edge never comes back.  Checked against the
  // pad itself, so PULL_KEEP on a pin already pulled down (the reset state of
  // an unconfigured RP2350 pin) is caught too.
  if ((when == HIGH || when == RISING) && sdPadHasE9() &&
      (pull == SLEEPYDOG_PULL_DOWN ||
       (pull == SLEEPYDOG_PULL_KEEP && gpio_is_pulled_down(pin)))) {
    return SLEEPYDOG_ERR_PULLDOWN_ERRATA;
  }
#else
  (void)when;
#endif
  if (gpio_get_function(pin) == GPIO_FUNC_NULL) {
    gpio_init(pin);
  }
  if (pull != SLEEPYDOG_PULL_KEEP) {
    gpio_set_pulls(pin, pull == SLEEPYDOG_PULL_UP, pull == SLEEPYDOG_PULL_DOWN);
  }
  gpio_set_input_enabled(pin, true);
  return SLEEPYDOG_OK;
}

// Light sleep with more than one pin. LowPower.sleepUntilPin() watches one pin,
// the "main" one; this handler watches the others and, when one fires, forces
// the main pin's interrupt (INTF), which ends LowPower's sleep as if the main
// pin had fired.
static SleepyDogPins s_lightPins;     // the whole set
static uint64_t s_otherPins = 0;      // without the main pin
static uint s_mainPin = 0;            // the pin LowPower watches
static volatile uint64_t s_fired = 0; // other pins that fired

static void sdOtherPinsIrq(void) {
  for (uint64_t m = s_otherPins; m; m &= m - 1) {
    const uint pin = sdFirstPin(m);
    const uint32_t event = sdEvent(s_lightPins, pin);
    if (gpio_get_irq_event_mask(pin) & event) {
      gpio_set_irq_enabled(pin, event, false); // acknowledges it too
      s_fired |= 1ULL << pin;
    }
  }
  if (!s_fired) {
    return;
  }
  io_bank0_irq_ctrl_hw_t *ctrl = get_core_num() ? &io_bank0_hw->proc1_irq_ctrl
                                                : &io_bank0_hw->proc0_irq_ctrl;
  const uint32_t event = sdEvent(s_lightPins, s_mainPin)
                         << (4 * (s_mainPin % 8));
  // LowPower's handler disables the main pin's interrupt once it has seen it:
  // force it until then, and stop after (or this interrupt never ends)
  if (ctrl->inte[s_mainPin / 8] & event) {
    hw_set_bits(&ctrl->intf[s_mainPin / 8], event);
  } else {
    hw_clear_bits(&ctrl->intf[s_mainPin / 8], event);
  }
}

static void sdWatchOtherPins(bool on) {
  if (!s_otherPins) {
    return;
  }
  if (on) {
    gpio_add_raw_irq_handler_masked64(s_otherPins, sdOtherPinsIrq);
  }
  for (uint64_t m = s_otherPins; m; m &= m - 1) {
    const uint pin = sdFirstPin(m);
    gpio_set_irq_enabled(pin, sdEvent(s_lightPins, pin), on);
  }
  if (!on) {
    gpio_remove_raw_irq_handler_masked64(s_otherPins, sdOtherPinsIrq);
  }
}

// Light sleep: LowPower resumes in place and never parks pins
static int sdLight(const SleepyDogRPRequest &r) {
  const uint64_t pins = r.pins.all();
  const bool timer = r.durationMs > 0;
  LowPower.keepRunning(r.keepRunning);
  const bool wdt = sdWdtPause();
  int rc;
  if (pins) {
    s_lightPins = r.pins;
    s_mainPin = sdFirstPin(pins);
    s_otherPins = pins & (pins - 1);
    s_fired = 0;
    const PinStatus on = sdWakeOn(r.pins, s_mainPin);
    // Hold the GPIO interrupt back until LowPower enables it, after it has
    // armed the main pin: a pin that is active already would otherwise fire
    // before LowPower listens, and be missed
    const bool irqWasOn = irq_is_enabled(IO_IRQ_BANK0);
    if (s_otherPins) {
      irq_set_enabled(IO_IRQ_BANK0, false);
    }
    sdWatchOtherPins(true);
    rc = timer ? LowPower.sleepUntilPin(s_mainPin, on, r.durationMs)
               : LowPower.sleepUntilPin(s_mainPin, on);
    sdWatchOtherPins(false);
    if (rc) { // refused: LowPower did not get to enable it
      irq_set_enabled(IO_IRQ_BANK0, irqWasOn);
    }
  } else {
    rc = LowPower.sleepFor(r.durationMs);
  }
  LowPower.keepRunning(0);
  sdWdtResume(wdt);
  const uint64_t woken = s_fired ? s_fired : pins & -pins; // else the main pin
  sdSetResult(rc,
              LowPower.wakeReason() == LowPowerClass::WAKE_PIN
                  ? SLEEPYDOG_WAKE_PIN
                  : SLEEPYDOG_WAKE_TIMER,
              LowPower.lastSleepMs(), woken);
  return rc;
}

#if PICO_RP2350
// Deep sleep: SDK power-down (Pstate) with everything but the always-on domain
// off (the core's linker script keeps no persistent RAM).  Wakes by rebooting;
// only returns on error.
static int sdDeepRP2350(const SleepyDogRPRequest &r) {
  const uint64_t pins = r.pins.all();
  const bool timer = r.durationMs > 0;
  // Levels and edges alike: with the pin already there the wake fires as soon
  // as it is armed, and the chip then refuses to power down
  busy_wait_us_32(100); // a pull may have been set just now
  const uint64_t levels = gpio_get_all64();
  if ((levels & (r.pins.high | r.pins.rise)) ||
      (~levels & (r.pins.low | r.pins.fall))) {
    sdSetResult(SLEEPYDOG_ERR_PIN_ACTIVE, SLEEPYDOG_WAKE_NONE, 0);
    return SLEEPYDOG_ERR_PIN_ACTIVE;
  }
  // the AON (powman) timer is the alarm source and measures the sleep
  if (!aon_timer_is_running()) {
    struct timespec ts = {0, 0};
    aon_timer_start(&ts);
  }
  const bool core1 = setup1 || loop1;
  if (core1) {
    rp2040.idleOtherCore();
  }
  const bool wdt = sdWdtPause();
  // One powman slot per pin. Start from none: slots keep what was armed before
  powman_disable_all_wakeups();
  uint32_t slotPins = 0;
  uint slot = 0;
  for (uint64_t m = pins; m; m &= m - 1, slot++) {
    const uint pin = sdFirstPin(m);
    const PinStatus on = sdWakeOn(r.pins, pin);
    powman_enable_gpio_wakeup(slot, pin, on == RISING || on == FALLING,
                              on == HIGH || on == RISING);
    slotPins |= (uint32_t)pin << (8 * slot);
  }
  powman_hw->scratch[0] = SD_REC_MAGIC | SD_REC_ARMED |
                          (pins ? SD_REC_PIN : 0) | (timer ? SD_REC_TIMER : 0);
  powman_hw->scratch[1] = slotPins;
  powman_hw->scratch[2] = (uint32_t)powman_timer_get_ms();
  // The SDK returns with interrupts off if the power-down is refused
  const uint32_t irqs = save_and_disable_interrupts();
  restore_interrupts(irqs);
  int rc;
  if (timer) {
    rc = low_power_pstate_until_aon_timer(
        aon_timer_make_timeout_time_ms(r.durationMs), nullptr, nullptr);
  } else {
    // arms slot 0 again, with the same pin
    const uint pin = sdFirstPin(pins);
    const PinStatus on = sdWakeOn(r.pins, pin);
    rc = low_power_pstate_until_gpio_pin_state(
        pin, on == RISING || on == FALLING, on == HIGH || on == RISING, nullptr,
        nullptr);
  }
  // Only reached if the power-down was refused
  const uint32_t pending = powman_hw->current_pwrup_req;
  powman_disable_all_wakeups();
  if (rc == PICO_ERROR_PRECONDITION_NOT_MET && pending) {
    // A pin or the timer fired on the way down. USB is off by now: restart, as
    // after any other deep sleep wake
    powman_hw->scratch[0] |= SD_REC_EARLY | (pending << SD_REC_CAUSE_SHIFT);
    watchdog_reboot(0, 0, 10);
    while (true) {
      tight_loop_contents();
    }
  }
  restore_interrupts(irqs);
  powman_hw->scratch[0] = 0;
  sdWdtResume(wdt);
  if (core1) {
    rp2040.resumeOtherCore();
  }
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
  // it; the register header's list looks like plain numbers): bits 1..4 =
  // pwrup0..3, the pins in slot order, bit 6 = alarm
  const uint32_t src =
      early ? (rec >> SD_REC_CAUSE_SHIFT) & 0x7F : powman_hw->last_swcore_pwrup;
  const uint32_t armed = rec & (SD_REC_PIN | SD_REC_TIMER);
  SleepyDogWake why = SLEEPYDOG_WAKE_NONE;
  for (uint slot = 0; slot < SLEEPYDOG_DEEP_PINS_MAX; slot++) {
    if (src & (2u << slot)) {
      why = SLEEPYDOG_WAKE_DEEP_PIN;
      s_wokenBy |= 1ULL << ((powman_hw->scratch[1] >> (8 * slot)) & 0x3F);
    }
  }
  if (why != SLEEPYDOG_WAKE_NONE) {
    // a pin, found above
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
#define SD_REC_PIN_SHIFT 8

// Deep sleep on RP2040: dormant until the pin (oscillators stopped, unused
// pins parked in a low-leakage state), then a watchdog reboot, so it behaves
// like deep sleep elsewhere (and never resumes an Adafruit TinyUSB stack in
// place).  Only returns on error.
static int sdDeepRP2040(const SleepyDogRPRequest &r) {
  uint64_t keep = r.keepPins;
#if defined(PICO_CYW43_SUPPORTED)
  // WL_ON keeps driving the (powered-off) WiFi chip's enable low instead of
  // floating while parked
  keep |= 1ULL << CYW43_PIN_WL_REG_ON;
#endif
  // LowPower arms one pin, the first. Arm the others here, and keep them from
  // being parked with their input off, or they can't wake
  const uint64_t pins = r.pins.all();
  const uint first = sdFirstPin(pins);
  const uint64_t others = pins & (pins - 1);
  keep |= others;
  const bool wdt = sdWdtPause();
  LowPower.keepPins(keep);
  LowPower.setPinRestore(false); // rebooting anyway: leave them parked
  for (uint64_t m = others; m; m &= m - 1) {
    const uint pin = sdFirstPin(m);
    gpio_set_dormant_irq_enabled(pin, sdEvent(r.pins, pin), true);
  }
  const int rc = LowPower.dormantUntilPin(first, sdWakeOn(r.pins, first));
  // Which one? There is room to keep one pin across the reboot
  uint woken = first;
  for (uint64_t m = others; m; m &= m - 1) {
    const uint pin = sdFirstPin(m);
    const uint32_t status = io_bank0_hw->dormant_wake_irq_ctrl.ints[pin / 8];
    if ((status >> (4 * (pin % 8))) & sdEvent(r.pins, pin)) {
      woken = pin;
    }
    gpio_set_dormant_irq_enabled(pin, sdEvent(r.pins, pin), false);
  }
  if (rc == 0) {
    watchdog_hw->scratch[0] =
        SD_REC_MAGIC | SD_REC_ARMED | (woken << SD_REC_PIN_SHIFT);
    watchdog_reboot(0, 0, 10);
    while (true) {
      tight_loop_contents();
    }
  }
  // dormant refused: put everything back
  LowPower.setPinRestore(true);
  LowPower.keepPins(0);
  sdWdtResume(wdt);
  sdSetResult(rc, SLEEPYDOG_WAKE_NONE, 0);
  return rc;
}

// Runs before setup(): if this boot is SleepyDog's reboot after an RP2040
// deep sleep, report a pin wake (no clock runs while dormant, so the slept
// time is unknown).  Accepted only after a watchdog reboot, cleared once read.
static void __attribute__((constructor)) sdCaptureDeepWake(void) {
  const uint32_t rec = watchdog_hw->scratch[0];
  if ((rec & SD_REC_MAGIC_MASK) != SD_REC_MAGIC || !(rec & SD_REC_ARMED)) {
    return;
  }
  watchdog_hw->scratch[0] = 0;
  if (!watchdog_hw->reason) {
    return; // power-on / RUN reset since: not a deep sleep wake
  }
  s_reason = SLEEPYDOG_WAKE_DEEP_PIN;
  s_sleptMs = SLEEPYDOG_SLEPT_UNKNOWN;
  s_wokenBy = 1ULL << ((rec >> SD_REC_PIN_SHIFT) & 0x1F);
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
  int rc = sleepydog_check_sleep(r.deep, r.durationMs, r.pins);
  // Only SLEEPYDOG_RADIO_MUST_BE_OFF refuses. By default a powered WiFi chip
  // never blocks a sleep: the on-board LED of a Pico W is wired to that chip,
  // so a plain blinky has it powered too. The sketch calls WiFi.powerOff()
  // when it wants the lower current.
  if (!rc && r.radio == SLEEPYDOG_RADIO_MUST_BE_OFF &&
      sleepydog_rp_radio_on()) {
    rc = SLEEPYDOG_ERR_RADIO_ON;
  }
  if (rc) {
    sdSetResult(rc, SLEEPYDOG_WAKE_NONE, 0);
    return rc;
  }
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
    @brief  Watchdog.sleep() on RP: a light timer sleep. Falls back to a plain
            sleep_ms() if LowPower refuses (FreeRTOS), so it never returns
            early.
    @param  ms
            Time to sleep in ms; 0 or less returns at once.
    @return The time slept in ms.
*/
/**************************************************************************/
int sleepydog_rp_watchdog_sleep(int ms) {
  if (ms <= 0) {
    return 0;
  }
  SleepyDogRPRequest r = {};
  r.durationMs = (uint32_t)ms;
  if (sleepydog_rp_sleep(r) != SLEEPYDOG_OK) {
    sleep_ms((uint32_t)ms);
  }
  return ms;
}

/**************************************************************************/
/*!
    @brief  Dormant that resumes in place, for the legacy RP2350 API
            (goToSleepUntil(ms, true), goToSleepUntilPin()). Watchdog paused.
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
  const int rc = pin >= 0 ? LowPower.dormantUntilPin((pin_size_t)pin, mode)
                          : LowPower.dormantFor(ms);
  sdWdtResume(wdt);
  sdSetResult(rc, pin >= 0 ? SLEEPYDOG_WAKE_PIN : SLEEPYDOG_WAKE_TIMER,
              LowPower.lastSleepMs(), pin >= 0 ? 1ULL << pin : 0);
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
    @param  deep
            Ignored.
    @param  ms
            Ignored.
    @param  pins
            Ignored.
    @return SLEEPYDOG_ERR_UNSUPPORTED
*/
/**************************************************************************/
int sleepydog_check_sleep(bool deep, uint32_t ms, const SleepyDogPins &pins) {
  (void)deep;
  (void)ms;
  (void)pins;
  return SLEEPYDOG_ERR_UNSUPPORTED;
}

/**************************************************************************/
/*!
    @brief  Pin wake is unavailable without the LowPower engine.
    @param  pin
            Ignored.
    @param  when
            Ignored.
    @param  pull
            Ignored.
    @return SLEEPYDOG_ERR_UNSUPPORTED
*/
/**************************************************************************/
int sleepydog_setup_wake_pin(int &pin, int when, SleepyDogPull pull) {
  (void)pin;
  (void)when;
  (void)pull;
  return SLEEPYDOG_ERR_UNSUPPORTED;
}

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
    @brief  Watchdog.sleep() without the LowPower engine: busy sleep_ms(),
            as before.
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
