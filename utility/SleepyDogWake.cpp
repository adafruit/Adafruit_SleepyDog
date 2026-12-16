/*!
 * @file SleepyDogWake.cpp
 *
 * Multi-pin and timer wake for Adafruit SleepyDog: the parts shared by
 * ESP32xx and RP2xxx. See SleepyDogWake.h.
 *
 * Adafruit invests time and resources providing this open source code,
 * please support Adafruit and open-source hardware by purchasing
 * products from Adafruit!
 *
 * MIT License, all text here must be included in any redistribution.
 */
#if defined(ARDUINO_ARCH_ESP32) || defined(ARDUINO_ARCH_RP2040)

#include "SleepyDogWake.h"
#if defined(ARDUINO_ARCH_RP2040)
#include <pico/error.h>
#endif

/**************************************************************************/
/*!
    @brief  Adds a pin to the set, after setting up its pull. Replaces the
            pin's earlier condition, if it had one.
    @param  pin
            Pin number, changed to its GPIO number where they differ (ESP32
            boards with Arduino pin numbering).
    @param  when
            LOW, HIGH, RISING or FALLING.
    @param  pull
            Pull to apply.
    @return 0, or a negative SLEEPYDOG_ERR_* code (the set is unchanged).
*/
/**************************************************************************/
int SleepyDogPins::add(int &pin, int when, SleepyDogPull pull) {
  if (when != LOW && when != HIGH && when != RISING && when != FALLING) {
    return SLEEPYDOG_ERR_BAD_WAKE_MODE;
  }
  const int rc = sleepydog_setup_wake_pin(pin, when, pull);
  if (rc) {
    return rc;
  }
  const uint64_t bit = 1ULL << pin;
  low &= ~bit;
  high &= ~bit;
  fall &= ~bit;
  rise &= ~bit;
  // HIGH before RISING: they are the same value on ESP32
  uint64_t &mask = when == LOW       ? low
                   : when == HIGH    ? high
                   : when == FALLING ? fall
                                     : rise;
  mask |= bit;
  return SLEEPYDOG_OK;
}

/**************************************************************************/
/*!
    @brief  Adds a pin that wakes the board. Call once per pin in setup(), then
            enableWakeup(). Any one of the added pins wakes it.

            Pins add up until clearWakePins(), also across light sleeps; adding
            a pin again replaces its settings. A deep sleep restarts the
            sketch, so setup() starts from an empty list.

            Light sleep: any GPIO, any number of them.
            Deep sleep: only these GPIOs.
              ESP32        0, 2, 4, 12-15, 25-27, 32-39
              ESP32-S2/S3  0-21            ESP32-C3  0-5
              ESP32-C5     0-6             ESP32-C6  0-7
              ESP32-H2     8-14            ESP32-P4  0-15
              ESP32-S31    0-7
              RP2040       any             RP2350    any, 4 pins at most
    @param  pin
            GPIO number.
    @param  when
            LOW or HIGH: wake while the pin is at that level (every chip).
            RISING or FALLING: RP2040 / RP2350 only. ESP32 refuses FALLING;
            it can't refuse RISING, which is the same value as HIGH there and
            so means HIGH.
    @param  pull
            Internal pull, applied now. Default: as the sketch configured it.
            ESP32 GPIO 34-39 have none. ESP32-C3 deep sleep always pulls away
            from the wake level (up for LOW, down for HIGH), whatever is set
            here. RP2350 before stepping A4: no pull-down with HIGH / RISING
            (erratum E9).
    @return 0: the pin can wake light and deep sleep. SLEEPYDOG_LIGHT_ONLY (1):
            added, but enableWakeup(SLEEPYDOG_DEEP) will refuse it. Negative:
            not added, see sleepErrorString().
*/
/**************************************************************************/
int SleepyDogWakeSetup::addWakePin(int pin, int when, SleepyDogPull pull) {
  const int rc = _pins.add(pin, when, pull);
  _enabled = false; // the pins changed: enableWakeup() has to check them again
  if (rc) {
    if (!_addError) {
      _addError = rc;
    }
    return rc;
  }
  return SLEEPYDOG_IS_DEEP_PIN(pin) ? SLEEPYDOG_OK : SLEEPYDOG_LIGHT_ONLY;
}

/**************************************************************************/
/*!
    @brief  Forgets every wake pin, e.g. before adding a different set. Their
            pulls stay as they are. Call enableWakeup() again before sleeping.
*/
/**************************************************************************/
void SleepyDogWakeSetup::clearWakePins() {
  _pins = SleepyDogPins();
  _addError = SLEEPYDOG_OK;
  _enabled = false;
}

/**************************************************************************/
/*!
    @brief  Checks the added pins and the timer against this chip and keeps
            them for startSleep(). Call in setup() after the last addWakePin()
            and check the result: everything that can be known before sleeping
            is reported here. Does not sleep.

            RP2040 deep sleep: pins only, it has no timer.
            RP2350 deep sleep: at most 4 pins, timer at least 10 ms. RISING
            can't be used with a pull-up, nor FALLING with a pull-down.
    @param  mode
            SLEEPYDOG_LIGHT: startSleep() returns after the wake.
            SLEEPYDOG_DEEP: the board restarts on wake, setup() runs again.
    @param  ms
            Also wake after this many ms, whichever comes first. 0 = pins only.
    @return 0 if this sleep is possible, otherwise a negative code, see
            sleepErrorString(). If an addWakePin() failed, its code is returned
            here again, so checking this one result is enough; clearWakePins()
            resets it.
*/
/**************************************************************************/
int SleepyDogWakeSetup::enableWakeup(SleepyDogMode mode, uint32_t ms) {
  const int rc = _addError
                     ? _addError
                     : sleepydog_check_sleep(mode == SLEEPYDOG_DEEP, ms, _pins);
  _enabled = rc == SLEEPYDOG_OK;
  _mode = mode;
  _wakeMs = ms;
  return rc;
}

/**************************************************************************/
/*!
    @brief  Human readable text for a sleep call's return code.
    @param  rc
            Return code of a SleepyDog sleep call.
    @return Constant string, never NULL.
*/
/**************************************************************************/
const char *sleepydog_error_string(int rc) {
  switch (rc) {
  case SLEEPYDOG_OK:
    return "OK";
  case SLEEPYDOG_LIGHT_ONLY:
    return "OK, but this pin can only wake light sleep";
  case SLEEPYDOG_ERR_UNSUPPORTED:
    return "not supported on this chip/core";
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
  case SLEEPYDOG_ERR_TOO_MANY_PINS:
    return "RP2350 deep sleep can wake on 4 pins at most";
  case SLEEPYDOG_ERR_NOT_DEEP_PIN:
    return "a wake pin can't wake this chip from deep sleep, only from light "
           "sleep (see addWakePin())";
  case SLEEPYDOG_ERR_NO_DEEP_TIMER:
    return "RP2040 deep sleep has no timer: wake on pins, or use light sleep";
  case SLEEPYDOG_ERR_LEVEL_ONLY:
    return "ESP32 wakes on LOW or HIGH, not on an edge";
  case SLEEPYDOG_ERR_NO_PULL:
    return "ESP32 GPIO 34-39 have no internal pull: use an external resistor "
           "and SLEEPYDOG_PULL_NONE";
  case SLEEPYDOG_ERR_NOT_ENABLED:
    return "call enableWakeup() after the last addWakePin(), and check that "
           "it returns 0";
  case SLEEPYDOG_ERR_PIN_ACTIVE:
    return "a wake pin is already at its wake level";
  case SLEEPYDOG_ERR_IDLE_EDGE:
    return "RP2350 deep sleep: RISING needs a pin that idles low, FALLING one "
           "that idles high";
#if defined(ARDUINO_ARCH_RP2040)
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
#else
  default:
    return rc < 0 ? esp_err_to_name(-rc) : "unknown result";
#endif
  }
}

#endif // ARDUINO_ARCH_ESP32 || ARDUINO_ARCH_RP2040
