/*!
 * @file SleepyDogRP.h
 *
 * RP2040 / RP2350 sleep engine shared by the Adafruit SleepyDog RP watchdog
 * classes, plus the public SLEEPYDOG_* enums used by the RP sleep API.
 *
 * The engine is built on the arduino-pico LowPower library (core >= 6.4.0):
 *  - light sleep (both chips) = LowPower.sleepFor() / sleepUntilPin(): the
 *    sketch resumes where it stopped, RAM and pins are kept;
 *  - deep sleep on RP2350 = SDK power-down (Pstate) woken by the AON timer
 *    and/or a GPIO; the chip reboots on wake, only a small wake record and
 *    two user words survive (powman scratch registers);
 *  - deep sleep on RP2040 = dormant until a GPIO, then a watchdog reboot
 *    (pin wake only; the wake record lives in watchdog scratch 0).
 *
 * Adafruit invests time and resources providing this open source code,
 * please support Adafruit and open-source hardware by purchasing
 * products from Adafruit!
 *
 * MIT License, all text here must be included in any redistribution.
 */
#ifndef SLEEPYDOG_RP_H_
#define SLEEPYDOG_RP_H_

#include "SleepyDogRPGate.h"
#include "SleepyDogWake.h"
#include <Arduino.h>

/*! What a sleep requires of the on-board CYW43 WiFi/Bluetooth chip (Pico W,
 * Pico 2 W and other boards whose core definition has one). SleepyDog never
 * switches the radio itself and by default never refuses because of it. A
 * powered chip keeps drawing current through the sleep: power it off with
 * WiFi.powerOff() before sleeping and back on with WiFi.powerOn() after.
 * AirLift / ESP32 coprocessors (e.g. Fruit Jam) are not seen. */
enum SleepyDogRadio {
  SLEEPYDOG_RADIO_IGNORE = 0, ///< default: never refuse because of the radio
  SLEEPYDOG_RADIO_MUST_BE_OFF ///< refuse to sleep while the radio is powered
};

/*! Capability bits, see sleepCapabilities(). */
enum SleepyDogCapability {
  SLEEPYDOG_CAP_LIGHT_TIMER = 1u << 0,     ///< light sleep, timer wake
  SLEEPYDOG_CAP_LIGHT_PIN = 1u << 1,       ///< light sleep, pin wake
  SLEEPYDOG_CAP_LIGHT_PIN_TIMER = 1u << 2, ///< light sleep, pin or timer
  SLEEPYDOG_CAP_DEEP_TIMER = 1u << 3,      ///< deep sleep, timer wake
  SLEEPYDOG_CAP_DEEP_PIN = 1u << 4,        ///< deep sleep, pin wake
  SLEEPYDOG_CAP_DEEP_PIN_TIMER = 1u << 5,  ///< deep sleep, pin or timer
  /*! deep sleep draws much less than light sleep (worth the reboot) */
  SLEEPYDOG_CAP_DEEP_LOW_POWER = 1u << 6
};

/*! Peripherals kept running during light sleep (OR them together). Same
 * values as LowPowerClass::KR_*. Any of them keeps PLL_SYS on (~4 mA). */
enum SleepyDogKeepRunning {
  SLEEPYDOG_KEEP_PWM = 1,   ///< PWM slices
  SLEEPYDOG_KEEP_PIO = 2,   ///< PIO blocks
  SLEEPYDOG_KEEP_UART0 = 4, ///< UART0 (Serial1)
  SLEEPYDOG_KEEP_UART1 = 8, ///< UART1 (Serial2)
  SLEEPYDOG_KEEP_ADC = 16,  ///< ADC (and DMA, PLL_USB: ~5 mA more)
  SLEEPYDOG_KEEP_DMA = 32   ///< DMA
};

/*! Number of 32-bit words persist() keeps across deep sleep and resets. */
#define SLEEPYDOG_PERSIST_WORDS 2

/*! Internal: one sleep request handed from the public API to the engine. */
struct SleepyDogRPRequest {
  bool deep;            ///< true = deep sleep (reboots on wake)
  uint32_t durationMs;  ///< timer wake after this many ms, 0 = no timer
  SleepyDogPins pins;   ///< GPIOs to wake on, may be empty
  SleepyDogRadio radio; ///< radio policy
  uint64_t keepPins;    ///< RP2040 deep sleep: GPIOs not parked
  uint32_t keepRunning; ///< light sleep: SLEEPYDOG_KEEP_* mask
};

int sleepydog_rp_sleep(const SleepyDogRPRequest &req);
uint32_t sleepydog_rp_capabilities(void);
int sleepydog_rp_wake_reason(uint32_t *sleptMs, uint64_t *pins);
bool sleepydog_rp_persist(uint32_t *words, uint8_t count, bool write);
bool sleepydog_rp_radio_on(void);
void sleepydog_rp_wdt_note(int timeoutMs);
int sleepydog_rp_watchdog_sleep(int ms);
int sleepydog_rp_legacy_dormant(int pin, PinStatus mode, uint32_t ms);

#endif // SLEEPYDOG_RP_H_
