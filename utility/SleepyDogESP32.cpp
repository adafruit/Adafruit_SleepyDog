/*!
 * @file SleepyDogESP32.cpp
 *
 * Multi-pin and timer wake for Adafruit SleepyDog on ESP32xx. See
 * SleepyDogWake.h.
 *
 * Light sleep: gpio_wakeup_enable() per pin, any GPIO, on every chip.
 * Deep sleep, by what the chip has:
 *  - ESP32, S2, S3: the same call, with the pads held. It also sets the pin's
 *    RTC IO wakeup, which works in deep sleep while the RTC_PERIPH domain is
 *    on; ESP-IDF keeps it on for this wake source. ESP-IDF documents this from
 *    6.1, as esp_sleep_enable_gpio_wakeup_on_hp_periph_powerdown().
 *    ext1 can't do it: on the ESP32 it has no "any pin low", and on S2 / S3 it
 *    has one level for all pins.
 *  - C5, C6, H2, P4, S31: ext1, which has a level per pin there.
 *  - C3: deep sleep GPIO wakeup.
 *
 * Adafruit invests time and resources providing this open source code,
 * please support Adafruit and open-source hardware by purchasing
 * products from Adafruit!
 *
 * MIT License, all text here must be included in any redistribution.
 */
#if defined(ARDUINO_ARCH_ESP32)

#include "WatchdogESP32.h"
#include <driver/gpio.h>
#include <esp_idf_version.h>
#include <soc/soc_caps.h>
#include <sys/time.h>

#if defined(CONFIG_IDF_TARGET_ESP32) || defined(CONFIG_IDF_TARGET_ESP32S2) ||  \
    defined(CONFIG_IDF_TARGET_ESP32S3)
#define SDG_DEEP_RTCIO 1 // deep sleep wake through the RTC IO wakeup
#include <driver/rtc_io.h>
#include <soc/rtc_io_reg.h>
#endif
#if defined(CONFIG_IDF_TARGET_ESP32)
#include <soc/rtc_cntl_reg.h>
#endif

// Survives deep sleep: when it started, 0 = not asleep through SleepyDog
static RTC_DATA_ATTR int64_t s_deepStartMs = 0;
#if SDG_DEEP_RTCIO
// Survives deep sleep: pins armed and held for it
static RTC_DATA_ATTR uint64_t s_deepPins = 0;
#endif

static SleepyDogWake s_reason = SLEEPYDOG_WAKE_NONE;
static uint32_t s_sleptMs = 0;
static uint64_t s_wokenBy = 0;

// The RTC clock: runs on through light and deep sleep
static int64_t sdNowMs(void) {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

// What woke the chip, as a mask of 1 << ESP_SLEEP_WAKEUP_*
static uint32_t sdCauses(void) {
#if ESP_IDF_VERSION_MAJOR >= 6
  return esp_sleep_get_wakeup_causes();
#else
  return 1UL << esp_sleep_get_wakeup_cause();
#endif
}

// Pins of the set that are at their wake level now
static uint64_t sdActivePins(const SleepyDogPins &p) {
  uint64_t active = 0;
  for (uint64_t m = p.all(); m; m &= m - 1) {
    const int pin = __builtin_ctzll(m);
    const uint64_t bit = 1ULL << pin;
    if (gpio_get_level((gpio_num_t)pin) == ((p.high & bit) ? 1 : 0)) {
      active |= bit;
    }
  }
  return active;
}

/**************************************************************************/
/*!
    @brief  Checks a wake pin and sets up its input and pull.
    @param  pin
            Arduino pin number, changed to its GPIO number.
    @param  when
            LOW or HIGH.
    @param  pull
            Pull to apply.
    @return 0 or a SLEEPYDOG_ERR_* code (the pin is then unchanged).
*/
/**************************************************************************/
int sleepydog_setup_wake_pin(int &pin, int when, SleepyDogPull pull) {
  const int gpio = pin < 0 || pin > 63 ? -1 : digitalPinToGPIONumber(pin);
  if (gpio < 0 || !GPIO_IS_VALID_GPIO(gpio)) {
    return SLEEPYDOG_ERR_BAD_PIN;
  }
  if (when == FALLING) {
    return SLEEPYDOG_ERR_LEVEL_ONLY;
  }
#if defined(CONFIG_IDF_TARGET_ESP32)
  if (gpio >= 34 &&
      (pull == SLEEPYDOG_PULL_UP || pull == SLEEPYDOG_PULL_DOWN)) {
    return SLEEPYDOG_ERR_NO_PULL;
  }
#endif
#if SDG_DEEP_RTCIO
  // A reset just before a deep sleep can leave the pad held
  if (rtc_gpio_is_valid_gpio((gpio_num_t)gpio)) {
    rtc_gpio_hold_dis((gpio_num_t)gpio);
  }
#endif
  if (pull == SLEEPYDOG_PULL_KEEP) {
    gpio_set_direction((gpio_num_t)gpio, GPIO_MODE_INPUT);
  } else {
    pinMode(pin, pull == SLEEPYDOG_PULL_UP     ? INPUT_PULLUP
                 : pull == SLEEPYDOG_PULL_DOWN ? INPUT_PULLDOWN
                                               : INPUT);
  }
  pin = gpio;
  return SLEEPYDOG_OK;
}

/**************************************************************************/
/*!
    @brief  Can this chip do this sleep? Nothing is changed.
    @param  deep
            true = deep sleep.
    @param  ms
            Timer wake after this many ms, 0 = none.
    @param  pins
            Wake pins.
    @return 0 or a SLEEPYDOG_ERR_* code.
*/
/**************************************************************************/
int sleepydog_check_sleep(bool deep, uint32_t ms, const SleepyDogPins &pins) {
  if (!pins.all() && !ms) {
    return SLEEPYDOG_ERR_NO_WAKE_SOURCE;
  }
  if (deep && (pins.all() & ~SLEEPYDOG_DEEP_PINS)) {
    return SLEEPYDOG_ERR_NOT_DEEP_PIN;
  }
  return SLEEPYDOG_OK;
}

// gpio_wakeup_enable() per pin, then the wake source
static esp_err_t sdArmGpio(const SleepyDogPins &p) {
  esp_err_t err = ESP_OK;
  for (uint64_t m = p.all(); m && !err; m &= m - 1) {
    const int pin = __builtin_ctzll(m);
    err = gpio_wakeup_enable((gpio_num_t)pin, ((p.high >> pin) & 1)
                                                  ? GPIO_INTR_HIGH_LEVEL
                                                  : GPIO_INTR_LOW_LEVEL);
  }
  return err ? err : esp_sleep_enable_gpio_wakeup();
}

// Arm the pins for deep sleep
static esp_err_t sdArmDeep(const SleepyDogPins &p) {
#if SDG_DEEP_RTCIO
  s_deepPins = p.all();
  const esp_err_t err = sdArmGpio(p);
  // Hold the pads as they are: the pulls are lost in deep sleep otherwise, and
  // an idle pin wakes the chip at once (seen on an ESP32-S3)
  for (uint64_t m = p.all(); m && !err; m &= m - 1) {
    rtc_gpio_hold_en((gpio_num_t)__builtin_ctzll(m));
  }
  return err;
#elif SOC_PM_SUPPORT_EXT1_WAKEUP
  esp_err_t err = ESP_OK;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
  if (p.low) {
    err = esp_sleep_enable_ext1_wakeup_io(p.low, ESP_EXT1_WAKEUP_ANY_LOW);
  }
  if (p.high && !err) {
    err = esp_sleep_enable_ext1_wakeup_io(p.high, ESP_EXT1_WAKEUP_ANY_HIGH);
  }
#else
  err = esp_sleep_enable_ext1_wakeup_with_level_mask(p.all(), p.high);
#endif
  return err;
#elif SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
#if ESP_IDF_VERSION_MAJOR >= 6
#define SDG_DEEP_GPIO_WAKEUP esp_sleep_enable_gpio_wakeup_on_hp_periph_powerdown
#else
#define SDG_DEEP_GPIO_WAKEUP esp_deep_sleep_enable_gpio_wakeup
#endif
  esp_err_t err = ESP_OK;
  if (p.low) {
    err = SDG_DEEP_GPIO_WAKEUP(p.low, ESP_GPIO_WAKEUP_GPIO_LOW);
  }
  if (p.high && !err) {
    err = SDG_DEEP_GPIO_WAKEUP(p.high, ESP_GPIO_WAKEUP_GPIO_HIGH);
  }
  return err;
#else
  (void)p;
  return ESP_ERR_NOT_SUPPORTED;
#endif
}

// Undo what a light sleep armed (or a sleep that failed): wake sources stay
// armed otherwise, and the next sleep would wake on them too
static void sdDisarm(uint32_t ms, const SleepyDogPins &p) {
  if (ms) {
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
  }
  if (p.all()) {
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
#if !SDG_DEEP_RTCIO && SOC_PM_SUPPORT_EXT1_WAKEUP
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
#endif
  }
  for (uint64_t m = p.all(); m; m &= m - 1) {
    gpio_wakeup_disable((gpio_num_t)__builtin_ctzll(m));
  }
}

static int sdSleep(bool deep, uint32_t ms, const SleepyDogPins &p) {
  s_reason = SLEEPYDOG_WAKE_NONE;
  s_sleptMs = 0;
  s_wokenBy = 0;
  esp_err_t err = ESP_OK;
  if (ms) {
    err = esp_sleep_enable_timer_wakeup((uint64_t)ms * 1000);
  }
  if (p.all() && !err) {
    err = deep ? sdArmDeep(p) : sdArmGpio(p);
  }
  const int64_t start = sdNowMs();
  if (deep && !err) {
    s_deepStartMs = start;
#if defined(CONFIG_IDF_TARGET_ESP32)
    // A light sleep sets this and ESP-IDF never clears it, on this chip only:
    // a pin at its wake level then makes esp_deep_sleep_start() abort()
    REG_CLR_BIT(RTC_CNTL_SLP_REJECT_CONF_REG, RTC_CNTL_GPIO_REJECT_EN);
#endif
    esp_deep_sleep_start(); // does not return
  }
  uint64_t active = 0;
  if (!err) {
    err = esp_light_sleep_start();
    active = sdActivePins(p);
    const uint32_t causes = sdCauses();
    if (err && active) {
      err =
          ESP_OK; // refused because a pin is at its wake level: that is a wake
      s_reason = SLEEPYDOG_WAKE_PIN;
    } else if (!err) {
      s_reason = (causes & (1UL << ESP_SLEEP_WAKEUP_GPIO))
                     ? SLEEPYDOG_WAKE_PIN
                     : SLEEPYDOG_WAKE_TIMER;
      s_sleptMs = (uint32_t)(sdNowMs() - start);
    }
  }
  sdDisarm(ms, p);
  if (s_reason == SLEEPYDOG_WAKE_PIN) {
    s_wokenBy = active;
  }
  return -(int)err;
}

// Runs before setup(): if this boot is a wake from deep sleep, record why, for
// how long and by which pins
static void __attribute__((constructor)) sdCaptureDeepWake(void) {
  const int64_t start = s_deepStartMs;
  s_deepStartMs = 0;
  if (esp_reset_reason() != ESP_RST_DEEPSLEEP || !start) {
    return;
  }
  s_sleptMs = (uint32_t)(sdNowMs() - start);
  const uint32_t causes = sdCauses();
  s_reason = (causes & (1UL << ESP_SLEEP_WAKEUP_TIMER))
                 ? SLEEPYDOG_WAKE_DEEP_TIMER
                 : SLEEPYDOG_WAKE_DEEP_PIN;
#if SDG_DEEP_RTCIO
  if (causes & (1UL << ESP_SLEEP_WAKEUP_GPIO)) {
    // numbered by RTC IO, which is not the GPIO number on the ESP32
    const uint32_t status =
        REG_GET_FIELD(RTC_GPIO_STATUS_REG, RTC_GPIO_STATUS_INT);
    for (uint64_t m = SLEEPYDOG_DEEP_PINS; m; m &= m - 1) {
      const int gpio = __builtin_ctzll(m);
      const int rtc = rtc_io_number_get((gpio_num_t)gpio);
      if (rtc >= 0 && ((status >> rtc) & 1)) {
        s_wokenBy |= 1ULL << gpio;
      }
    }
  }
  // The RTC IO settings outlive deep sleep: disarm the pins, or they would wake
  // the next sleep too, and let go of the pads. In this order, see ESP-IDF's
  // esp_deep_sleep_wakeup_io_reset()
  for (uint64_t m = s_deepPins; m; m &= m - 1) {
    const gpio_num_t gpio = (gpio_num_t)__builtin_ctzll(m);
    rtc_gpio_wakeup_disable(gpio);
    rtc_gpio_hold_dis(gpio);
  }
  s_deepPins = 0;
  REG_WRITE(RTC_GPIO_STATUS_W1TC_REG,
            RTC_GPIO_STATUS_INT_M); // or the next wake reports them again
#elif SOC_PM_SUPPORT_EXT1_WAKEUP
  if (causes & (1UL << ESP_SLEEP_WAKEUP_EXT1)) {
    s_wokenBy = esp_sleep_get_ext1_wakeup_status();
  }
#elif SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
  if (causes & (1UL << ESP_SLEEP_WAKEUP_GPIO)) {
    s_wokenBy = esp_sleep_get_gpio_wakeup_status();
  }
#endif
}

/**************************************************************************/
/*!
    @brief  Sleeps until one of the pins or the timer set with enableWakeup().
            Can be called again and again without repeating the setup.
            wakeReason() says what woke it. Stop WiFi and Bluetooth first.

            A pin that is already at its wake level can't be caught in setup():
            light sleep returns at once, deep sleep restarts at once. Wait for
            a button to be released first.

            Light sleep takes over the wake pins' interrupts: call
            attachInterrupt() again afterwards if one of them has a handler.
    @return Light sleep: 0 after the wake. Deep sleep: only returns on error.
            Negative: it did not sleep, see sleepErrorString();
            SLEEPYDOG_ERR_NOT_ENABLED if enableWakeup() failed, or the pins
            changed since.
*/
/**************************************************************************/
int WatchdogESP32::startSleep() {
  return _enabled ? sdSleep(_mode == SLEEPYDOG_DEEP, _wakeMs, _pins)
                  : SLEEPYDOG_ERR_NOT_ENABLED;
}

/**************************************************************************/
/*!
    @brief  What ended the last startSleep(). After a deep sleep this is valid
            from the start of setup() until the next sleep.
    @param  sleptMs
            If not NULL, receives how long it slept in ms (deep sleep: with the
            start of the boot), 0 if it did not sleep.
    @param  pins
            If not NULL, receives the GPIOs that woke it, bit n = GPIO n; 0 if
            it was not a pin. After a light sleep these are the pins still at
            their wake level, so a very short pulse gives 0.
    @return A SleepyDogWake value; SLEEPYDOG_WAKE_NONE after a normal reset
            or a failed sleep.
*/
/**************************************************************************/
int WatchdogESP32::wakeReason(uint32_t *sleptMs, uint64_t *pins) {
  if (sleptMs) {
    *sleptMs = s_sleptMs;
  }
  if (pins) {
    *pins = s_wokenBy;
  }
  return s_reason;
}

/**************************************************************************/
/*!
    @brief  Human readable text for a sleep method's return code.
    @param  rc
            Value returned by a sleep method.
    @return Constant string, never NULL.
*/
/**************************************************************************/
const char *WatchdogESP32::sleepErrorString(int rc) {
  return sleepydog_error_string(rc);
}

#endif // ARDUINO_ARCH_ESP32
