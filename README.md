# ESP32 Märklin Quadrant Controller

An ESP32-S3 sketch that reads throttle axes from a Thrustmaster TCA Quadrant
USB controller and sends Märklin Power Control Stick (PCS) infrared commands
to two trains.

## Throttle and train mapping

| Quadrant control | Märklin PCS channel | RC-5 address |
|---|---:|---:|
| Throttle 1 | A | 24 |
| Throttle 2 | D | 28 |

Each throttle controls its train's forward speed in 14 steps. The idle
detent is approximately 26%; readings at or below 30% are treated as stop.
The remaining travel up to full throttle maps to the 14 speed steps.

## Wiring

Connect the 360-degree IR transmitter/receiver module to the ESP32-S3:

| IR module | ESP32-S3 |
|---|---|
| VCC | 3V3 |
| GND | GND |
| SND | GPIO4 |
| REC | Leave disconnected |

The module listing specifies 3.3 V operation. Do not power it from 5 V or
connect a 5 V signal to an ESP32-S3 GPIO. The ESP32-S3 also needs USB host/OTG
support and suitable 5 V power for the Quadrant; exact connections depend on
the development board.

## Arduino setup

1. Select the correct ESP32-S3 board and configure its USB host/OTG mode as
   required by the development board.
2. Install the **EspUsbHost** and **IRremoteESP8266** libraries.
3. Open `ESP32.QuadrantMaerklin.ino`, compile, and upload.
4. Open Serial Monitor at **115200 baud**.
5. Connect the Quadrant and check that the sketch reports VID `044F`, PID
   `0407`, and changing throttle percentages.

The sketch expects HID report ID 1, with throttle 1 in bytes 3–4 and throttle
2 in bytes 5–6.

## Operating notes

- Turn on track power with the Märklin controller before driving.
- Set both trains to forward using the Märklin controller. This sketch sends
  speed-up and speed-down commands only; it does not change direction.
- On Quadrant connection, the sketch sends 14 speed-down commands to each
  train to synchronize its estimated speed to zero. IR delivery cannot be
  confirmed by the sketch.
- Move each throttle to its idle range (30% or below) to arm it. Then move it
  forward to control speed. Moving into the reverse/idle range requests stop;
  it does not reverse the train.
- The PCS protocol uses relative speed commands. The sketch tracks an
  estimated speed locally, so do not control the trains with another remote
  while using the Quadrant. Missed IR commands can make the estimate differ
  from the train's actual speed. Reconnecting the Quadrant triggers the
  startup speed-down synchronization again.
- The infrared transmitter sends 36 kHz RC-5 frames on GPIO4. Place it within
  line of sight of the Märklin IR receiver.

## Serial output

The sketch reports USB connection status, throttle percentages, arming state,
and IR commands. For example:

```text
Train A armed at idle
Train D armed at idle
Train A | RC5: 16 | target: 1 | estimated speed: 1
```

`RC5: 16` is a speed-up command; `RC5: 17` is speed-down.
