# Adafruit SleepyDog Arduino Library [![Build Status](https://github.com/adafruit/Adafruit_SleepyDog/workflows/Arduino%20Library%20CI/badge.svg)](https://github.com/adafruit/Adafruit_SleepyDog/actions)[![Documentation](https://github.com/adafruit/ci-arduino/blob/master/assets/doxygen_badge.svg)](http://adafruit.github.io/Adafruit_SleepyDog/html/index.html)

Arduino library to use the watchdog timer for system reset. Also provides  simple API access for entering/exiting from low power sleep modes.

## Supported Platforms
| Support Level | Platform / Board Family | MCU(s) | Notes / Caveats |
|--------------|------------------------|--------|-----------------|
| **Full** | Raspberry Pi Pico | RP2040, RP2350 | Low-power sleep (light, deep) needs arduino-pico >= 6.4.0, see below. |
| **Full** | ESP32 Family | ESP32, ESP32-S2, ESP32-S3 | — |
| **Limited** | ESP8266 | ESP8266 | Software and hardware watchdog timers are fixed-interval and not programmable. See `utility/WatchdogESP8266.cpp`. |
| **Full** | Arduino Uno / ATmega328P Boards | ATmega328P | — |
| **Full** | Arduino Mega | ATmega2560, ATmega1280 | — |
| **Full** | Arduino Zero / Adafruit Feather M0 | ATSAMD21 | — |
| **Full** | Adafruit Feather M4 | ATSAMD51 | — |
| **Full** | Arduino Leonardo / 32u4 Boards | ATmega32u4 | USB Serial is disabled during sleep. Logic continues running but Serial appears frozen. Restore after wake with `USBDevice.attach();` and reconnect from host. |
| **Full** | ATtiny Series | ATtiny24/44/84, ATtiny25/45/85 | — |
| **Partial** | Teensy 3.x / LC | Teensy 3.x, LC | Watchdog supported; sleep not supported. |


## Low-power sleep on RP2040 / RP2350 (Pico, Pico W, Pico 2, Pico 2 W)

Needs the [arduino-pico](https://github.com/earlephilhower/arduino-pico) core **6.4.0 or newer**; SleepyDog builds on its `LowPower` library. Adafruit TinyUSB **host**-mode builds need **6.5.0 or newer**. On older cores and with FreeRTOS, the sleep methods return an error and `sleepCapabilities()` returns 0. `Watchdog.enable()`, `reset()`, `disable()` and `sleep(ms)` work everywhere.

| | RP2040 (Pico, Pico W) | RP2350 (Pico 2, Pico 2 W) |
|---|---|---|
| **Light sleep**, timer and/or pin | yes: board about 0.8–1.5 mA (3.1 mA while a USB host uses the port) | yes: board about 1.6–4.7 mA |
| **Deep sleep**, timer | not supported (needs an external 32 kHz clock): `SLEEPYDOG_ERR_UNSUPPORTED` | yes: chip powered down (about 0.15 mA), reboots on wake |
| **Deep sleep**, pin | yes: dormant (board about 0.8 mA Pico, 1.2 mA Pico W), reboots on wake; slept time unknown | yes: powered down, reboots on wake |
| **Deep sleep**, pin or timer | no | yes |

* **Light sleep** gates the clocks and stops the PLLs. The sketch resumes right after the call. RAM and pin states are kept, and so are USB (while a host uses it) and a connected WiFi station. Pins are never parked.
* **Deep sleep** is a reboot on wake: `setup()` runs again. Only the wake reason and two `persist()` words survive. Anything bigger belongs in flash (EEPROM / LittleFS).

```cpp
#include <Adafruit_SleepyDog.h>

int rc = Watchdog.lightSleep(10000);                 // timer wake
rc = Watchdog.lightSleepUntilPin(2, FALLING, SLEEPYDOG_PULL_UP, 10000); // pin or timer
if (rc != SLEEPYDOG_OK) Serial.println(Watchdog.sleepErrorString(rc));

uint32_t sleptMs;
int why = Watchdog.wakeReason(&sleptMs); // SLEEPYDOG_WAKE_TIMER / _PIN ...

Watchdog.deepSleep(10000);                           // does not return on success
Watchdog.deepSleepUntilPin(2, FALLING, SLEEPYDOG_PULL_UP);
```

| method | meaning |
|---|---|
| `lightSleep(ms)` | light sleep, timer wake |
| `lightSleepUntilPin(pin, mode, pull = SLEEPYDOG_PULL_KEEP, timeoutMs = 0)` | light sleep until the pin, or the timeout (0 = none) |
| `deepSleep(ms)` | deep sleep, timer wake (at least 10 ms) |
| `deepSleepUntilPin(pin, mode, pull = SLEEPYDOG_PULL_KEEP, timeoutMs = 0)` | deep sleep until the pin, or the timeout (RP2350 only) |

* `mode` is `LOW` / `HIGH` (a level: returns at once if the pin is already there) or `RISING` / `FALLING` (an edge).
* `pull` is `SLEEPYDOG_PULL_KEEP` (leave as configured), `_NONE`, `_UP` or `_DOWN`.

Code that must also build with older SleepyDog releases can test `#if defined(SLEEPYDOG_RP_SLEEP_API)`; it is defined in every arduino-pico build of this version (value 1, bumped when the API changes). Use `sleepCapabilities()` to find out at run time whether sleep is available.

Setters for options that apply to every following sleep:

| setter | default | meaning |
|---|---|---|
| `setRadioPolicy(p)` | `SLEEPYDOG_RADIO_IGNORE` | see *WiFi* below |
| `keepPins(mask)` | `0` | RP2040 deep sleep only: GPIO bit mask left untouched while dormant |
| `keepRunning(mask)` | `0` | light sleep only: `SLEEPYDOG_KEEP_PWM`, `_PIO`, `_UART0`, `_UART1`, `_ADC`, `_DMA` (keeps PLL_SYS on, about 4 mA more) |

Other calls:

* `sleepCapabilities()` returns `SLEEPYDOG_CAP_*` bits: `LIGHT_TIMER`, `LIGHT_PIN`, `LIGHT_PIN_TIMER`, `DEEP_TIMER`, `DEEP_PIN`, `DEEP_PIN_TIMER` and `DEEP_LOW_POWER`. `DEEP_LOW_POWER` means deep sleep draws much less than light sleep, so it is worth the reboot.
* `wakeReason(&sleptMs)` returns one of these:
  * `SLEEPYDOG_WAKE_NONE`: power-on, reset, or the last sleep failed;
  * `_TIMER` / `_PIN`: after a light sleep;
  * `_DEEP_TIMER` / `_DEEP_PIN`: from the start of `setup()` after a deep sleep until the next sleep.

  `sleptMs` is measured. After an RP2350 deep sleep it comes from the always-on timer, including the boot time. It is `SLEEPYDOG_SLEPT_UNKNOWN` when no clock ran.
* `persist(words, count, write)` stores or reads 1–2 `uint32_t` words. They survive deep sleep, watchdog resets and reboots, but not a power cycle or the RUN pin. A read returns `false` when nothing has been stored since power-on.
* `radioIsOn()` tells whether the on-board CYW43 WiFi chip is powered: Pico W, Pico 2 W, and other boards whose core definition has one, such as Pimoroni's RM2 boards. It does not see AirLift / ESP32 coprocessors.
* `sleepErrorString(rc)` describes a return code. A return code is 0, a `SLEEPYDOG_ERR_*` code (−100 and below), or a Pico SDK `PICO_ERROR_*` code passed through, e.g. `PICO_ERROR_NOT_PERMITTED` with FreeRTOS.

**Watchdog.** `LowPower` never touches the hardware watchdog. SleepyDog stops a watchdog started with `Watchdog.enable()` for the sleep and re-arms it with the same timeout after a light sleep, so sleeping longer than the timeout is fine. A deep sleep wakes with the watchdog off. If the watchdog was enabled outside SleepyDog, it is re-armed at the hardware maximum (8.3 s RP2040, 16.7 s RP2350). `Watchdog.sleep(ms)` is `lightSleep(ms)` on RP2040 / RP2350 (as it is a light sleep on ESP32), with the same watchdog and USB handling. Until SleepyDog 1.8.4 it was `sleep_ms()`: USB kept working through it and the watchdog kept running. As a light sleep it also masks every other interrupt (`attachInterrupt()` callbacks and timers run after the wake), pauses core 1, stops PWM, PIO and UART clocks, holds a Pico W's WiFi driver, and sets `wakeReason()`. Unlike `lightSleep()`, it does not apply `keepRunning()`.

**Wake pin.**
* The `pull` argument sets the pull without changing the pin's function. A UART RX pin can wake the board and stays a UART pin; add `SLEEPYDOG_KEEP_UART0` to receive the first byte intact. A pin that was never configured is made a GPIO input.
* Deep sleep, both chips: when the sleep starts, the pin must not be at its wake level or already past the edge (high for `RISING`, low for `FALLING`). It would wake at once (RP2040) or the chip would refuse to power down (RP2350), so the sleep returns `SLEEPYDOG_ERR_PIN_ACTIVE` instead. A door switch that wakes on `RISING` when it opens has to wait for the door to shut: light-sleep until the pin goes low, then deep-sleep.
* A BOOT button that is also a GPIO (button 1 of a Fruit Jam) wakes an RP2350 deep sleep into the bootloader, because it is still held when the board restarts.
* RP2350 erratum **E9**, before chip stepping A4: an internal pull-down with a `HIGH` / `RISING` wake is unreliable, because the pin latches near 2 V. SleepyDog refuses it on those chips with `SLEEPYDOG_ERR_PULLDOWN_ERRATA`; that includes an unconfigured RP2350 pin, which resets with its pull-down on. Use an external pull-down with `SLEEPYDOG_PULL_NONE`, or a pull-up with `LOW` / `FALLING`.

**WiFi (Pico W, Pico 2 W and other boards with an on-board CYW43).** SleepyDog never switches the WiFi chip and, by default, never refuses to sleep because of it. A powered chip keeps drawing current through the sleep (about 20 mA), so for the lowest current the sketch does: close sockets / MQTT, `WiFi.disconnect()`, `WiFi.powerOff()`, sleep. After a light sleep, `WiFi.powerOn(true)` re-joins; after a deep sleep the reboot starts WiFi from scratch.
* The core powers the chip up as soon as WiFi **or the on-board LED** is used (the LED is wired to the WiFi chip), so a blinky sketch has it powered too. That doesn't block a sleep; it only costs current.
* `WiFi.powerOff()` and `powerOn()` exist on every board and do nothing without a CYW43, so the same sketch builds everywhere. The deep sleep examples call them unconditionally.
* `setRadioPolicy()`: `SLEEPYDOG_RADIO_IGNORE` (the default) never refuses. `SLEEPYDOG_RADIO_MUST_BE_OFF` makes a sleep return `SLEEPYDOG_ERR_RADIO_ON` while the chip is powered, for sketches that want to be sure it is off.
* AirLift / ESP32 WiFi coprocessors are not seen by SleepyDog. That includes the Fruit Jam's ESP32-C6 and AirLift breakouts or FeatherWings. If one should not draw current while asleep, end WiFi and hold it in reset yourself. On the Fruit Jam, `ESP32_RESETN` is defined as `PIN_PERIPHERAL_RESET`.

From the arduino-pico [WiFi docs](https://github.com/earlephilhower/arduino-pico/blob/master/docs/wifi.rst#powering-the-wifi-chip-off-pico-w--pico-2-w), measured on a Pico 2 W:
* Light sleep draws about 51 mA connected, about 19 mA after `WiFi.end()`, and about 4.4 mA after `WiFi.powerOff()`.
* Re-joining after `powerOn()` takes about 7 s (6–18 s seen), so powering off only pays for sleeps longer than about 9 s. The default 15 s `powerOn()` timeout can be too short for a slow access point.
* Sockets and servers do not survive `powerOff()`; a static IP is kept.
* Bluetooth stops too and must be restarted.

**USB and Serial.** SleepyDog handles the native USB port around a sleep, so a sketch normally needs no USB code there. It can't make a sleeping board answer the host, though (see the limits below).
* Everything here about light sleep applies to `Watchdog.sleep(ms)` too.
* A long light sleep, with no timer (pin only) or longer than 10 s, detaches USB for the whole sleep: the host sees an unplug, and the device is attached again on the wake (at least 100 ms after it left) and enumerates. The COM port (and a drive) disappears and comes back around each such sleep. Some terminal programs (e.g. PuTTY) don't reopen a port that came back; the Arduino IDE 2 serial monitor does.
* A shorter light sleep keeps the USB connection while a host uses it, but nothing answers the host until the wake. A serial monitor opening the port, or an upload's 1200-baud reset, waits for the wake. To reflash a board in a long sleep, use BOOTSEL / RUN.
* If the host resets the port during a short light sleep, it may give up on the device. SleepyDog then detaches the device after the wake and attaches it again 100 ms later, so the host enumerates it afresh; Serial is away for about a second. That happens when the device already had an address, or when the sleep lasted 1 s or more.
* With the core's Pico SDK USB stack, light sleep stops the USB clock while no host is using the port (none connected, or the PC asleep), on RP2040 and on the RP2350 Arm cores. The device is then detached for the sleep and attached again after it.
* Deep sleep and dormant drop USB (the host sees an unplug), and the host re-enumerates about 0.6 s after the wake. Output printed just before the sleep, or in the first second after the wake, can be lost. Before a deep sleep, call `Serial.flush()` and `yield()` for about 5 ms.
* USB drive (Adafruit TinyUSB MSC, e.g. a CircuitPython-style or WipperSnapper drive): a long sleep is a surprise removal for the host, so flush the filesystem and finish writes before sleeping, as before unplugging. A short sleep leaves the drive attached but unanswered; the host's polling retries, and it may reset the port, which the post-wake repair handles. SleepyDog doesn't mark the medium as removed (`setUnitReady(false)`): the sketch owns the MSC object.
* SleepyDog only re-attaches what it detached itself. A device the sketch detached (`TinyUSBDevice.detach()`, `USB.disconnect()`) stays detached until the sketch attaches it again.
* SleepyDog never waits for the host to enumerate. After a wake, wait for `Serial` (or `TinyUSBDevice.mounted()`) with a timeout, and feed the watchdog meanwhile if it is enabled.
* Limits: a host enumerates a device only while it is awake. A sketch that sleeps almost all the time in short sleeps (e.g. `lightSleep(500)` with a few ms awake) may never be enumerated, and Windows can then report it as a failed device. Stay awake for about a second after the wake if USB matters. The post-wake repair only works for sleeps called from core 0.
* A board in deep sleep cannot be reflashed until it wakes or is reset (RUN / BOOTSEL).

**Adafruit TinyUSB.** Repeated dormant cycles that resume in place (the legacy `goToSleepUntil(ms, true)` and `goToSleepUntilPin()`) need Adafruit TinyUSB **3.8.0** or newer; 3.7.7, bundled with core 6.4.0, panics on the 3rd wake. Deep sleep reboots after every wake, so it is not affected.

**USB host** (Adafruit TinyUSB host mode, or a Pico-PIO-USB host on core 1). Sleep pauses core 1 and the host stack, so a device that is unplugged, swapped or reset while the board sleeps is not noticed after the wake.
* Stop the host before sleeping and start it again after the wake: `USBHost.end()` before, `USBHost.begin()` after, called from the code that runs `USBHost.task()`.
* That API is coming in Adafruit TinyUSB (adafruit/Adafruit_TinyUSB_Arduino#634); it is not in a release yet.

**Feather RP2040 USB Host.** After a dormant wake, a device on the PIO-USB host port is only detected again if the sketch switches the USB-A 5 V supply (GPIO 18) off for about 300 ms.

**Not handled by SleepyDog:** Serial flushing before deep sleep, re-initialising sensors / I2C after a deep sleep reboot, and state larger than the two `persist()` words.

**Examples:**
* `RPSleepLightTimer`, `RPSleepLightPin`: light sleep, timer wake and pin wake with a timeout;
* `RPSleepDeepTimer`, `RPSleepDeepPin`: deep sleep;
* `RPSleepWiFi`: WiFi off, sleep, WiFi back on;
* `SleepRP2350Timer`, `SleepRP2350Pin`: the legacy RP2350 API (`goToSleepUntil()`, `goToSleepUntilPin()`), which still works and runs on `LowPower` from core 6.4.0. That should also let a Pico 2 W with WiFi connected wake up again (adafruit/Adafruit_SleepyDog#72), not yet confirmed on hardware.
