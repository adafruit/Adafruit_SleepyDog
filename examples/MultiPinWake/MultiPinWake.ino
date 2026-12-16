// Adafruit SleepyDog - wake on any of several pins, or a timer
//
// For ESP32xx and, with arduino-pico 6.4.0 or newer, RP2040 / RP2350.
// Connect a button from each wake pin to GND (a Fruit Jam has three on board).
// The board sleeps until one of them is pressed, or until the time is up.

#include <Adafruit_SleepyDog.h>
#ifdef USE_TINYUSB
#include <Adafruit_TinyUSB.h>
#endif

// SLEEPYDOG_LIGHT: carries on after startSleep(). SLEEPYDOG_DEEP: lower
// current, but the board restarts on wake and runs setup() again.
#ifndef SLEEP_MODE
#define SLEEP_MODE SLEEPYDOG_LIGHT
#endif

struct WakePin {
  int pin;
  int when; // LOW or HIGH; RP2040 / RP2350 also FALLING or RISING
};

// Which pins can wake a deep sleep depends on the chip, see addWakePin()
#if defined(ARDUINO_ADAFRUIT_FRUITJAM_RP2350)
const WakePin wakePins[] = {
    {PIN_BUTTON2, LOW}, {PIN_BUTTON3, LOW}, {PIN_BUTTON1, LOW}};
// Button 1 is also the BOOT button: it wakes a deep sleep too, but is still
// held down when the board restarts, which starts the bootloader. Leave it out.
const int numWakePins = SLEEP_MODE == SLEEPYDOG_DEEP ? 2 : 3;
#define NUM_WAKE_PINS_SET
#elif defined(CONFIG_IDF_TARGET_ESP32)
const WakePin wakePins[] = {{4, LOW}, {14, LOW}, {27, LOW}};
#elif defined(CONFIG_IDF_TARGET_ESP32H2)
const WakePin wakePins[] = {{10, LOW}, {11, LOW}, {12, LOW}};
#else
const WakePin wakePins[] = {{2, LOW}, {3, LOW}, {4, LOW}};
#endif
#ifndef NUM_WAKE_PINS_SET
const int numWakePins = sizeof(wakePins) / sizeof(wakePins[0]);
#endif

// RP2040 deep sleep has no timer
#if defined(PICO_RP2040) && PICO_RP2040
const uint32_t wakeMs = SLEEP_MODE == SLEEPYDOG_DEEP ? 0 : 30000;
#else
const uint32_t wakeMs = 30000;
#endif

void printWakeReason() {
  uint32_t sleptMs;
  uint64_t pins;
  switch (Watchdog.wakeReason(&sleptMs, &pins)) {
  case SLEEPYDOG_WAKE_TIMER:
  case SLEEPYDOG_WAKE_DEEP_TIMER:
    Serial.print("Woken by the timer");
    break;
  case SLEEPYDOG_WAKE_PIN:
  case SLEEPYDOG_WAKE_DEEP_PIN:
    Serial.print("Woken by GPIO");
    for (int i = 0; i < 64; i++) {
      if ((pins >> i) & 1) {
        Serial.print(" ");
        Serial.print(i);
      }
    }
    break;
  default:
    Serial.println("Not woken from sleep");
    return;
  }
  if (sleptMs != SLEEPYDOG_SLEPT_UNKNOWN) {
    Serial.print(" after ");
    Serial.print(sleptMs);
    Serial.print(" ms");
  }
  Serial.println();
}

void setup() {
  Serial.begin(115200);
  while (!Serial && millis() < 5000) {
    delay(10);
  }
  delay(500); // or the serial monitor misses the first lines after a wake
  Serial.println("\nAdafruit SleepyDog multi-pin wake");
  printWakeReason(); // after a deep sleep

  for (int i = 0; i < numWakePins; i++) {
    Watchdog.addWakePin(wakePins[i].pin, wakePins[i].when, SLEEPYDOG_PULL_UP);
  }
  // Reports anything this chip can't do, also in the addWakePin() calls above
  int rc = Watchdog.enableWakeup(SLEEP_MODE, wakeMs);
  if (rc != SLEEPYDOG_OK) {
    Serial.print("Can't sleep like this: ");
    Serial.println(Watchdog.sleepErrorString(rc));
    while (true) {
      delay(1000);
    }
  }
}

void loop() {
  // A button that is still down would end the sleep at once
  for (int i = 0; i < numWakePins; i++) {
    while (digitalRead(wakePins[i].pin) == LOW) {
      delay(10);
    }
  }
  Serial.println("Sleeping: press a button to wake");
  Serial.flush();
  delay(500);

  int rc = Watchdog.startSleep(); // SLEEPYDOG_DEEP: setup() runs next
  if (rc != SLEEPYDOG_OK) {
    Serial.println(Watchdog.sleepErrorString(rc));
  }
  printWakeReason();
  delay(1000);
}
