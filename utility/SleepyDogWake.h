/*!
 * @file SleepyDogWake.h
 *
 * Multi-pin and timer wake for Adafruit SleepyDog on ESP32xx and RP2xxx:
 *
 *   setup(): Watchdog.addWakePin(2, LOW, SLEEPYDOG_PULL_UP); // once per pin
 *            int rc = Watchdog.enableWakeup(SLEEPYDOG_DEEP, 60000);
 *   loop():  Watchdog.startSleep();
 *
 * What the chip can't do is reported by the two setup() calls, before any
 * sleep. Mixed into the ESP32, RP2040 and RP2350 watchdog classes.
 *
 * Adafruit invests time and resources providing this open source code,
 * please support Adafruit and open-source hardware by purchasing
 * products from Adafruit!
 *
 * MIT License, all text here must be included in any redistribution.
 */
#ifndef SLEEPYDOG_WAKE_H_
#define SLEEPYDOG_WAKE_H_

#include <Arduino.h>

/*! GPIOs that can wake this chip from deep sleep, bit n = GPIO n. */
#if defined(ARDUINO_ARCH_RP2040)
#define SLEEPYDOG_DEEP_PINS ((1ULL << NUM_BANK0_GPIOS) - 1) // all
#elif defined(CONFIG_IDF_TARGET_ESP32)
#define SLEEPYDOG_DEEP_PINS 0xFF0E00F015ULL // 0 2 4 12-15 25-27 32-39
#elif defined(CONFIG_IDF_TARGET_ESP32S2) || defined(CONFIG_IDF_TARGET_ESP32S3)
#define SLEEPYDOG_DEEP_PINS 0x3FFFFFULL // 0-21
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
#define SLEEPYDOG_DEEP_PINS 0x3FULL // 0-5
#elif defined(CONFIG_IDF_TARGET_ESP32C5)
#define SLEEPYDOG_DEEP_PINS 0x7FULL // 0-6
#elif defined(CONFIG_IDF_TARGET_ESP32C6) || defined(CONFIG_IDF_TARGET_ESP32S31)
#define SLEEPYDOG_DEEP_PINS 0xFFULL // 0-7
#elif defined(CONFIG_IDF_TARGET_ESP32H2)
#define SLEEPYDOG_DEEP_PINS 0x7F00ULL // 8-14
#elif defined(CONFIG_IDF_TARGET_ESP32P4)
#define SLEEPYDOG_DEEP_PINS 0xFFFFULL // 0-15
#else
#define SLEEPYDOG_DEEP_PINS 0ULL // unknown chip: timer only
#endif

/*! Can GPIO p wake this chip from deep sleep? A constant, so a sketch can
 * refuse to build:
 * static_assert(SLEEPYDOG_IS_DEEP_PIN(2), "GPIO 2 can't wake deep sleep"); */
#define SLEEPYDOG_IS_DEEP_PIN(p)                                               \
  ((p) >= 0 && (p) < 64 && ((SLEEPYDOG_DEEP_PINS >> (p)) & 1))

/*! Most pins that can wake deep sleep together. */
#if defined(PICO_RP2350) && PICO_RP2350
#define SLEEPYDOG_DEEP_PINS_MAX 4
#else
#define SLEEPYDOG_DEEP_PINS_MAX 64
#endif

/*! addWakePin(): the pin was added, but it can only wake light sleep. */
#define SLEEPYDOG_LIGHT_ONLY 1

/*! Slept time when it cannot be measured (RP2040 dormant pin wake). */
#define SLEEPYDOG_SLEPT_UNKNOWN 0xFFFFFFFFu

/*! How to sleep, see enableWakeup(). */
enum SleepyDogMode {
  SLEEPYDOG_LIGHT = 0, ///< startSleep() returns after the wake
  SLEEPYDOG_DEEP       ///< the board restarts on wake
};

/*! Internal pull applied to a wake pin before sleeping. */
enum SleepyDogPull {
  SLEEPYDOG_PULL_KEEP = 0, ///< leave the pull as the sketch configured it
  SLEEPYDOG_PULL_NONE,     ///< no internal pull (external resistor)
  SLEEPYDOG_PULL_UP,       ///< internal pull-up
  SLEEPYDOG_PULL_DOWN      ///< internal pull-down (RP2350 before A4: not with
                           ///< HIGH/RISING)
};

/*! What ended the last sleep. */
enum SleepyDogWake {
  SLEEPYDOG_WAKE_NONE = 0,   ///< no sleep yet, or the last sleep failed
  SLEEPYDOG_WAKE_TIMER,      ///< light sleep ended by its timer
  SLEEPYDOG_WAKE_PIN,        ///< light sleep ended by a wake pin
  SLEEPYDOG_WAKE_DEEP_TIMER, ///< this boot is a deep sleep wake by the timer
  SLEEPYDOG_WAKE_DEEP_PIN    ///< this boot is a deep sleep wake by a pin
};

/*! SleepyDog's own error codes. Every sleep call returns 0 on success, one
 * of these, or a code of the SDK underneath: RP2040 / RP2350 a Pico SDK
 * PICO_ERROR_* (all > -100), ESP32 an esp_err_t made negative (<= -257). */
enum SleepyDogError {
  SLEEPYDOG_OK = 0, ///< success
  /*! this mode / wake combination is not available on this chip or core */
  SLEEPYDOG_ERR_UNSUPPORTED = -100,
  SLEEPYDOG_ERR_NO_WAKE_SOURCE = -101, ///< neither a duration nor a wake pin
  SLEEPYDOG_ERR_BAD_PIN = -102,        ///< wake pin number out of range
  SLEEPYDOG_ERR_BAD_WAKE_MODE = -103,  ///< not LOW, HIGH, RISING or FALLING
  SLEEPYDOG_ERR_RADIO_ON = -104, ///< radio powered and policy is MUST_BE_OFF:
                                 ///< call WiFi.powerOff() first
  /*! RP2350-E9, before stepping A4: internal pull-down with a HIGH/RISING
   * wake is unreliable; use an external pull-down, or FALLING/LOW with a
   * pull-up */
  SLEEPYDOG_ERR_PULLDOWN_ERRATA = -105,
  SLEEPYDOG_ERR_TOO_SHORT = -106, ///< deep sleep shorter than 10 ms
  /*! RP2040 / RP2350 deep sleep: a wake pin is already at its wake level, or
   * already past its edge (high for RISING, low for FALLING) */
  SLEEPYDOG_ERR_PIN_ACTIVE = -107,
  /*! no longer returned: a pull doesn't decide where a pin idles (a switch to
   * GND idles low with a pull-up), SLEEPYDOG_ERR_PIN_ACTIVE checks the pin */
  SLEEPYDOG_ERR_IDLE_EDGE = -108,
  SLEEPYDOG_ERR_TOO_MANY_PINS = -109, ///< RP2350 deep sleep: at most 4 pins
  SLEEPYDOG_ERR_NOT_DEEP_PIN = -110,  ///< a pin can only wake light sleep
  SLEEPYDOG_ERR_NO_DEEP_TIMER = -111, ///< RP2040 deep sleep has no timer
  SLEEPYDOG_ERR_LEVEL_ONLY = -112,    ///< ESP32: wake on LOW or HIGH only
  SLEEPYDOG_ERR_NO_PULL = -113,       ///< ESP32 GPIO 34-39 have no pulls
  SLEEPYDOG_ERR_NOT_ENABLED = -114    ///< enableWakeup() first
};

/*! A set of wake pins: one GPIO bit mask per condition. */
struct SleepyDogPins {
  uint64_t low = 0;  ///< wake while low
  uint64_t high = 0; ///< wake while high
  uint64_t fall = 0; ///< wake on a falling edge
  uint64_t rise = 0; ///< wake on a rising edge
  /*! @brief All pins of the set. @return GPIO bit mask. */
  uint64_t all() const { return low | high | fall | rise; }
  int add(int &pin, int when, SleepyDogPull pull);
};

// Implemented per platform (SleepyDogESP32.cpp, SleepyDogRP.cpp)
int sleepydog_setup_wake_pin(int &pin, int when, SleepyDogPull pull);
int sleepydog_check_sleep(bool deep, uint32_t ms, const SleepyDogPins &pins);

const char *sleepydog_error_string(int rc);

/**************************************************************************/
/*!
    @brief  The wake pins and timer of startSleep(), inherited by the watchdog
            classes and used as Watchdog.addWakePin() etc.
*/
/**************************************************************************/
class SleepyDogWakeSetup {
public:
  int addWakePin(int pin, int when, SleepyDogPull pull = SLEEPYDOG_PULL_KEEP);
  void clearWakePins();
  int enableWakeup(SleepyDogMode mode, uint32_t ms = 0);

protected:
  SleepyDogPins _pins;                   ///< pins added so far
  uint32_t _wakeMs = 0;                  ///< timer, 0 = none
  SleepyDogMode _mode = SLEEPYDOG_LIGHT; ///< sleep mode
  int _addError = SLEEPYDOG_OK;          ///< first addWakePin() that failed
  bool _enabled = false; ///< enableWakeup() accepted the current pins
};

#endif // SLEEPYDOG_WAKE_H_
