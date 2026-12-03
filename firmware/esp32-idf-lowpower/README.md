# ESP32 low-power node (C, ESP-IDF) — runs free on Wokwi

Plain C firmware: wake up, read a Sharp GP2Y1010 dust sensor, connect Wi-Fi, publish **one** MQTT
message (QoS 1, waits for the broker's ack), then **deep sleep** for 60 s. Same JSON and topic as the
simulator: `aeria/sensors/<SENSOR_ID>/measurements`.

All the logic is in [`main/aeria_node.c`](main/aeria_node.c), using ESP-IDF APIs only
(`esp_wifi`, `esp-mqtt`, `adc_oneshot` + calibration, `esp_sleep`, SNTP).

Low-power choices:
- deep sleep between readings (~10 µA for the chip instead of ~80 mA awake with Wi-Fi);
- sensor read **before** the radio starts (Wi-Fi current peaks disturb the ADC);
- NTP only after a power-on: the RTC keeps time through deep sleep;
- name/position sent only in the first message (flag kept in RTC memory);
- Wi-Fi and broker timeouts: no access point → straight back to sleep instead of draining the battery;
- sensor LED pin held off during sleep.

## Simulate on wokwi.com (free, nothing to install)

1. Open <https://wokwi.com/projects/new/esp32>.
2. Replace `sketch.ino` with [`wokwi/sketch.ino`](wokwi/sketch.ino) and `diagram.json` with
   [`wokwi/diagram.json`](wokwi/diagram.json).
3. Add a file `aeria_node.c` (tab menu ▸ *New file…*) and paste [`main/aeria_node.c`](main/aeria_node.c).
   Optional: add `#define SLEEP_SECONDS 15` at its top to see wake-ups sooner.
4. Start the simulation. Turn the potentiometer (the dust sensor's output) and watch the next reading.

The web editor compiles ESP-IDF code through the Arduino core, which owns `app_main()`; the 3-line
`sketch.ino` just calls `aeria_node_run()`. The free build queue can take a few minutes.

To see the messages: `mosquitto_sub -h broker.hivemq.com -t 'aeria/sensors/WOKWI-001/#' -v`
(public broker: test data only; `test.mosquitto.org` refused connections from the simulator).

What was checked on wokwi.com (2026-12-03): ADC reading follows the potentiometer, Wi-Fi + NTP,
QoS 1 publish acknowledged by HiveMQ with a valid UTC timestamp, timer wake-up from deep sleep
(`DEEPSLEEP_RESET`, wakeup cause 4, boot counter kept in RTC memory).

Known simulator quirk: under the web editor (Arduino core), entering deep sleep is followed by a
`TG1WDT_SYS_RESET` boot that loses RTC memory before the real timer wake-up — it happens even with
Wi-Fi disabled, so it is not caused by the firmware. On that boot the "describe once" flag and the
NTP skip are reset; the data stay valid. Wi-Fi to `Wokwi-GUEST` also fails on some cycles (15 s
timeout, then back to sleep as designed).

## Build with ESP-IDF 5.2–5.x / Wokwi for VS Code

```sh
idf.py set-target esp32 && idf.py build
```

Not built here (no ESP-IDF toolchain on the dev machine): only the wokwi.com path was tested.
ESP-IDF 6 moved `mqtt` to the component registry; add `espressif/mqtt` there before building with it.

`wokwi.toml` + `diagram.json` let the Wokwi VS Code extension (free community licence) or `wokwi-cli`
simulate the build. To flash a real board, override the defaults:

```sh
idf.py -DCMAKE_C_FLAGS='-DWIFI_SSID=\"home\" -DWIFI_PASSWORD=\"...\" -DMQTT_URI=\"mqtt://broker:1883\" -DSENSOR_ID=\"LH-007\" -DMQTT_PASSWORD=\"...\"' build
```

## Real wiring

| GP2Y1010 | ESP32 |
|---|---|
| V-LED (via 150 Ω + 220 µF) | 5 V |
| LED (through a PNP, active low) | GPIO25 |
| Vo → 10 k / 10 k divider | GPIO34 (ADC1) |
| VCC / GND | 5 V / GND |

Calibrate `DUST_VOC_V` (output in clean air, ~0.6 V) for each sensor. The GP2Y1010 is cheap
(~5 €) but less accurate than the SDS011 used by the [Arduino firmware](../esp32-sds011); its value is
sent as `pm25`.

Not done: TLS (`mqtts://` needs the certificate bundle attached in the MQTT config — required by the
production broker, audit finding F2) and buffering readings while offline.
