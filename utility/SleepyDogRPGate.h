/*!
 * @file SleepyDogRPGate.h
 *
 * Compile-time gate for the RP2040/RP2350 sleep engine of Adafruit SleepyDog.
 * Plain C header (no Arduino.h), so the vendored pico_sleep C files can use it.
 *
 * SLEEPYDOG_RP_LOWPOWER is 1 when the arduino-pico core is 6.4.0 or newer
 * (the core ships the LowPower library and the SDK pico_low_power API), and
 * for an Adafruit TinyUSB host-mode build 6.5.0 or newer. The core version is
 * used, not __has_include(<LowPower.h>): under arduino-cli that test is false
 * until the LowPower library has been discovered.
 *
 * Host mode needs 6.5.0: on 6.4.x LowPower pulls libpico's TinyUSB device
 * objects into a host build, which then fails to link (duplicate tu_fifo_* /
 * tusb_* symbols), so a host-mode sketch that only used the watchdog would
 * stop linking. 6.5.0 adds weak tud_* stubs to LowPower
 * (earlephilhower/arduino-pico#3644) and the host-mode stdio_flush link fix
 * (earlephilhower/arduino-pico#3639).
 *
 * MIT License, all text here must be included in any redistribution.
 */
#ifndef SLEEPYDOG_RP_GATE_H_
#define SLEEPYDOG_RP_GATE_H_

#if defined(__has_include)
#if __has_include(<RP2040Version.h>)
#include <RP2040Version.h>
#endif
#endif

#if defined(ARDUINO_PICO_MAJOR) &&                                             \
    ((ARDUINO_PICO_MAJOR > 6) ||                                               \
     (ARDUINO_PICO_MAJOR == 6 && ARDUINO_PICO_MINOR >= 4))
/*! The arduino-pico core is 6.4.0 or newer (has LowPower). */
#define SLEEPYDOG_RP_CORE_HAS_LOWPOWER 1
#else
/*! The arduino-pico core is older than 6.4.0 (no LowPower). */
#define SLEEPYDOG_RP_CORE_HAS_LOWPOWER 0
#endif

#if defined(ARDUINO_PICO_MAJOR) &&                                             \
    ((ARDUINO_PICO_MAJOR > 6) ||                                               \
     (ARDUINO_PICO_MAJOR == 6 && ARDUINO_PICO_MINOR >= 5))
/*! The core's LowPower links in TinyUSB host-mode builds (6.5.0 or newer). */
#define SLEEPYDOG_RP_CORE_LOWPOWER_HOST 1
#else
/*! The core's LowPower does not link in TinyUSB host-mode builds (< 6.5.0). */
#define SLEEPYDOG_RP_CORE_LOWPOWER_HOST 0
#endif

#if SLEEPYDOG_RP_CORE_HAS_LOWPOWER &&                                          \
    (SLEEPYDOG_RP_CORE_LOWPOWER_HOST ||                                        \
     !(defined(USE_TINYUSB) && defined(USE_TINYUSB_HOST)))
/*! The LowPower based sleep engine is built. */
#define SLEEPYDOG_RP_LOWPOWER 1
#else
/*! The LowPower based sleep engine is not built (core < 6.4.0, or a
 * TinyUSB host-mode build on core < 6.5.0). */
#define SLEEPYDOG_RP_LOWPOWER 0
#endif

#endif // SLEEPYDOG_RP_GATE_H_
