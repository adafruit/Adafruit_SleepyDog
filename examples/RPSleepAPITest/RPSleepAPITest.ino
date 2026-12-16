// Adafruit SleepyDog - RP sleep API compile test (per-mode methods API)
//
// NOT a demo: CI builds this sketch on every RP2040 / RP2350 target. It uses
// every public RP sleep method and enum value, so a build fails if any of them
// changes or disappears, and it refuses to build if the LowPower engine is not
// compiled in. The calls sit behind a flag that is never set, so running it
// does nothing harmful.

#include <Adafruit_SleepyDog.h>
#ifdef USE_TINYUSB
#include <Adafruit_TinyUSB.h>
#endif

#if !defined(SLEEPYDOG_RP_SLEEP_API) || SLEEPYDOG_RP_SLEEP_API < 2
#error "SLEEPYDOG_RP_SLEEP_API missing: this SleepyDog has no RP sleep API"
#endif
#if !SLEEPYDOG_RP_LOWPOWER
#error "SleepyDog RP sleep engine not built (needs arduino-pico >= 6.4.0)"
#endif

static_assert(SLEEPYDOG_PERSIST_WORDS == 2, "two persist words");
static_assert(SLEEPYDOG_SLEPT_UNKNOWN == 0xFFFFFFFFu, "unknown slept time");

volatile bool runApi = false; // never set: the calls are compiled and linked
volatile int sink;

void onWake() { sink = 1; }

void apiTest() {
  // options kept for every following sleep
  Watchdog.setRadioPolicy(SLEEPYDOG_RADIO_IGNORE);
  Watchdog.setRadioPolicy(SLEEPYDOG_RADIO_MUST_BE_OFF);
  Watchdog.keepPins(1ull << 3);
  Watchdog.keepRunning(SLEEPYDOG_KEEP_PWM | SLEEPYDOG_KEEP_PIO |
                       SLEEPYDOG_KEEP_UART0 | SLEEPYDOG_KEEP_UART1 |
                       SLEEPYDOG_KEEP_ADC | SLEEPYDOG_KEEP_DMA);

  int rc = Watchdog.lightSleep(1000);
  rc |= Watchdog.lightSleepUntilPin(2, LOW);
  rc |= Watchdog.lightSleepUntilPin(2, HIGH, SLEEPYDOG_PULL_NONE);
  rc |= Watchdog.lightSleepUntilPin(2, RISING, SLEEPYDOG_PULL_DOWN, 1000);
  rc |= Watchdog.lightSleepUntilPin(2, FALLING, SLEEPYDOG_PULL_UP, 1000);
  rc |= Watchdog.deepSleep(1000);
  rc |= Watchdog.deepSleepUntilPin(2, FALLING);
  rc |= Watchdog.deepSleepUntilPin(2, FALLING, SLEEPYDOG_PULL_KEEP);
  rc |= Watchdog.deepSleepUntilPin(2, LOW, SLEEPYDOG_PULL_UP, 1000);

  // several wake pins
  static_assert(SLEEPYDOG_IS_DEEP_PIN(2) && !SLEEPYDOG_IS_DEEP_PIN(-1) &&
                    !SLEEPYDOG_IS_DEEP_PIN(63),
                "deep sleep wake pins");
  static_assert(SLEEPYDOG_DEEP_PINS_MAX >= 4, "deep sleep wake pin count");
  rc |= Watchdog.addWakePin(2, LOW);
  rc |= Watchdog.addWakePin(3, HIGH, SLEEPYDOG_PULL_NONE);
  rc |= Watchdog.addWakePin(4, FALLING, SLEEPYDOG_PULL_UP);
  rc |= Watchdog.enableWakeup(SLEEPYDOG_LIGHT, 1000);
  rc |= Watchdog.startSleep();
  Watchdog.clearWakePins();
  rc |= Watchdog.addWakePin(5, RISING, SLEEPYDOG_PULL_NONE);
  rc |= Watchdog.enableWakeup(SLEEPYDOG_DEEP);
  rc |= Watchdog.startSleep();

  uint32_t caps = Watchdog.sleepCapabilities();
  const uint32_t allCaps = SLEEPYDOG_CAP_LIGHT_TIMER | SLEEPYDOG_CAP_LIGHT_PIN |
                           SLEEPYDOG_CAP_LIGHT_PIN_TIMER |
                           SLEEPYDOG_CAP_DEEP_TIMER | SLEEPYDOG_CAP_DEEP_PIN |
                           SLEEPYDOG_CAP_DEEP_PIN_TIMER |
                           SLEEPYDOG_CAP_DEEP_LOW_POWER;
  caps &= allCaps;

  const int errors[] = {SLEEPYDOG_OK,
                        SLEEPYDOG_ERR_UNSUPPORTED,
                        SLEEPYDOG_ERR_NO_WAKE_SOURCE,
                        SLEEPYDOG_ERR_BAD_PIN,
                        SLEEPYDOG_ERR_BAD_WAKE_MODE,
                        SLEEPYDOG_ERR_RADIO_ON,
                        SLEEPYDOG_ERR_PULLDOWN_ERRATA,
                        SLEEPYDOG_ERR_TOO_SHORT,
                        SLEEPYDOG_ERR_TOO_MANY_PINS,
                        SLEEPYDOG_ERR_NOT_DEEP_PIN,
                        SLEEPYDOG_ERR_NO_DEEP_TIMER,
                        SLEEPYDOG_ERR_LEVEL_ONLY,
                        SLEEPYDOG_ERR_NO_PULL,
                        SLEEPYDOG_ERR_NOT_ENABLED,
                        SLEEPYDOG_ERR_PIN_ACTIVE,
                        SLEEPYDOG_ERR_IDLE_EDGE,
                        SLEEPYDOG_LIGHT_ONLY};
  for (int e : errors) {
    sink = Watchdog.sleepErrorString(e)[0];
  }

  uint32_t sleptMs = 0;
  uint64_t wokenBy = 0;
  int why = Watchdog.wakeReason(&sleptMs, &wokenBy);
  why = Watchdog.wakeReason(&sleptMs);
  why = Watchdog.wakeReason();
  switch (why) {
  case SLEEPYDOG_WAKE_NONE:
  case SLEEPYDOG_WAKE_TIMER:
  case SLEEPYDOG_WAKE_PIN:
  case SLEEPYDOG_WAKE_DEEP_TIMER:
  case SLEEPYDOG_WAKE_DEEP_PIN:
    break;
  }
  if (sleptMs == SLEEPYDOG_SLEPT_UNKNOWN && wokenBy) {
    sink = 2;
  }

  uint32_t words[SLEEPYDOG_PERSIST_WORDS] = {1, 2};
  bool ok = Watchdog.persist(words, SLEEPYDOG_PERSIST_WORDS, true);
  ok &= Watchdog.persist(words, 1, false);
  ok &= Watchdog.radioIsOn();

  // watchdog API on RP
  int ms = Watchdog.enable(4000);
  Watchdog.reset();
  Watchdog.disable();
  ms += Watchdog.sleep(10);
  ms += Watchdog.sleep();

#if defined(PICO_RP2350)
  // legacy RP2350 API
  Watchdog.setWakeCb(onWake);
  Watchdog.goToSleepUntil(1000);
  Watchdog.goToSleepUntil(1000, true);
  Watchdog.goToSleepUntilPin(2, true, false);
  Watchdog.resumeFromSleep();
  long d = Watchdog.getSleepDuration();
  ms += (int)d;
#endif

  sink = rc + (int)caps + why + (int)ok + ms;
}

void setup() {
  if (runApi) {
    apiTest();
  }
}

void loop() {}
