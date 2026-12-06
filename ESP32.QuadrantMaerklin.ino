#include <EspUsbHost.h>
#include <IRremoteESP8266.h>
#include <IRsend.h>

EspUsbHost usbHost;
IRsend irSender(4);

// Verified on VID 044F / PID 0407: report 1, X at bytes 3-4, Y at 5-6.
constexpr uint16_t QUADRANT_VID = 0x044F;
constexpr uint16_t QUADRANT_PID = 0x0407;
constexpr uint32_t THROTTLE_MAX = 65535;
constexpr uint8_t TRAIN_COUNT = 2;
constexpr uint8_t TRAIN_IR_ADDRESSES[TRAIN_COUNT] = {24, 28}; // Channels A and D.
constexpr char TRAIN_CHANNELS[TRAIN_COUNT] = {'A', 'D'};
// PCS uses relative commands and 14 MM2 speed steps, not my-world's three speeds.
// Protocol reference: https://github.com/MBuratto/railuino/blob/master/Railuino/src/Railuino.cpp
constexpr uint8_t MAX_SPEED_LEVEL = 14;
constexpr uint8_t RC5_SPEED_UP = 16;
constexpr uint8_t RC5_SPEED_DOWN = 17;
// The idle detent reads about 26%; the reverse range below it also counts as stop.
constexpr uint32_t THROTTLE_IDLE_MAX = THROTTLE_MAX * 30 / 100;
constexpr uint32_t THROTTLE_DRIVE_SPAN = THROTTLE_MAX - THROTTLE_IDLE_MAX;
constexpr uint32_t SPEED_HYSTERESIS = THROTTLE_DRIVE_SPAN / 50;
uint8_t estimatedSpeed[TRAIN_COUNT] = {};
uint8_t targetSpeed[TRAIN_COUNT] = {};
bool trainArmed[TRAIN_COUNT] = {};
uint8_t syncStepsRemaining[TRAIN_COUNT] = {MAX_SPEED_LEVEL, MAX_SPEED_LEVEL};
bool irToggle = false;
uint8_t nextTrain = 0;
uint32_t throttleSession = 0;
enum class DisplayStatus { NoDevice, OtherDevice, WaitingReport, BadReport, Throttles };
portMUX_TYPE throttleMux = portMUX_INITIALIZER_UNLOCKED;
uint16_t pendingThrottle1 = 0;
uint16_t pendingThrottle2 = 0;
uint8_t throttleAddress = 0;
bool haveThrottleData = false;
bool displayDirty = false;
DisplayStatus pendingStatus = DisplayStatus::NoDevice;
uint16_t connectedVid = 0;
uint16_t connectedPid = 0;
uint8_t connectedAddress = 0;
size_t lastReportLength = 0;
uint8_t lastReportId = 0;
bool hostStarted = false;

constexpr uint8_t throttleSpeed(uint16_t value, uint8_t previous) {
  if (value <= THROTTLE_IDLE_MAX) {
    return 0;
  }
  const uint32_t drive = static_cast<uint32_t>(value) - THROTTLE_IDLE_MAX;
  uint8_t level = previous;
  while (level < MAX_SPEED_LEVEL &&
         drive > THROTTLE_DRIVE_SPAN * (2 * level + 1) / (2 * MAX_SPEED_LEVEL) + SPEED_HYSTERESIS) {
    ++level;
  }
  while (level > 0 &&
         drive < THROTTLE_DRIVE_SPAN * (2 * level - 1) / (2 * MAX_SPEED_LEVEL) - SPEED_HYSTERESIS) {
    --level;
  }
  return level;
}

constexpr uint16_t RC5_HALFBIT_US = 889;
constexpr uint16_t RC5_CARRIER_KHZ = 36;

// Mirrors maerklin292xxir.cpp: sendRaw keeps the 50% carrier duty; sendRC5 would use 25%.
void sendRc5Raw(uint8_t address, uint8_t command, bool toggle) {
  uint8_t bits[14];
  bits[0] = 1;
  bits[1] = (command & 0x40) ? 0 : 1;
  bits[2] = toggle ? 1 : 0;
  for (uint8_t i = 0; i < 5; ++i) {
    bits[3 + i] = (address >> (4 - i)) & 1;
  }
  for (uint8_t i = 0; i < 6; ++i) {
    bits[8 + i] = (command >> (5 - i)) & 1;
  }
  // Manchester: logical 1 = space then mark, logical 0 = mark then space.
  uint8_t levels[28];
  for (uint8_t i = 0; i < 14; ++i) {
    levels[i * 2] = bits[i] ? 0 : 1;
    levels[i * 2 + 1] = bits[i] ? 1 : 0;
  }
  uint16_t durations[28];
  uint16_t length = 0;
  uint8_t i = 0;
  while (i < 28 && levels[i] == 0) {
    ++i;
  }
  while (i < 28) {
    const uint8_t level = levels[i];
    uint16_t duration = 0;
    while (i < 28 && levels[i] == level) {
      duration += RC5_HALFBIT_US;
      ++i;
    }
    durations[length++] = duration;
  }
  if ((length & 1) == 0) {
    --length;
  }
  irSender.sendRaw(durations, length, RC5_CARRIER_KHZ);
}

void sendTrainCommand(uint8_t train, uint8_t command) {
  irToggle = !irToggle;
  sendRc5Raw(TRAIN_IR_ADDRESSES[train], command, irToggle);
  delay(100); // Same command spacing as the reference speed steps.
  Serial.printf("Train %c | RC5: %u | target: %u | estimated speed: %u\n",
                TRAIN_CHANNELS[train], command, targetSpeed[train], estimatedSpeed[train]);
}

unsigned throttlePercent(uint16_t value);

void updateTrains(bool available, uint16_t throttle1, uint16_t throttle2, uint32_t session) {
  static uint32_t lastSession = 0;
  static uint16_t lastUnarmedThrottle[TRAIN_COUNT] = {};
  if (session != lastSession) {
    lastSession = session;
    for (uint8_t train = 0; train < TRAIN_COUNT; ++train) {
      estimatedSpeed[train] = 0;
      targetSpeed[train] = 0;
      trainArmed[train] = false;
      syncStepsRemaining[train] = MAX_SPEED_LEVEL;
    }
    Serial.println("Resetting both speeds with 14 speed-down commands; move each throttle to idle");
  }

  const uint16_t throttles[TRAIN_COUNT] = {throttle1, throttle2};
  for (uint8_t train = 0; train < TRAIN_COUNT; ++train) {
    if (!available) {
      targetSpeed[train] = 0;
      trainArmed[train] = false;
    } else if (!trainArmed[train]) {
      if (throttles[train] <= THROTTLE_IDLE_MAX) {
        trainArmed[train] = true;
        Serial.printf("Train %c armed at idle\n", TRAIN_CHANNELS[train]);
      } else if (throttles[train] != lastUnarmedThrottle[train]) {
        lastUnarmedThrottle[train] = throttles[train];
        Serial.printf("Train %c not armed: move THR %u to <= %u%% (now %u%%)\n", TRAIN_CHANNELS[train],
                      train + 1, throttlePercent(THROTTLE_IDLE_MAX), throttlePercent(throttles[train]));
      }
    } else {
      targetSpeed[train] = throttleSpeed(throttles[train], targetSpeed[train]);
    }
  }

  // RC5 command 12 is track power-off, not an independent stop for one locomotive.
  // Saturating speed-down commands establish zero without toggling direction or track power.
  for (uint8_t offset = 0; offset < TRAIN_COUNT; ++offset) {
    const uint8_t train = (nextTrain + offset) % TRAIN_COUNT;
    if (syncStepsRemaining[train] != 0) {
      --syncStepsRemaining[train];
      sendTrainCommand(train, RC5_SPEED_DOWN);
      nextTrain = (train + 1) % TRAIN_COUNT;
      if (syncStepsRemaining[0] == 0 && syncStepsRemaining[1] == 0) {
        Serial.println("Speed reset sent; IR delivery cannot be acknowledged");
      }
      return;
    }
  }
  // Send one frame per loop; never queue stale lever positions.
  for (uint8_t offset = 0; offset < TRAIN_COUNT; ++offset) {
    const uint8_t train = (nextTrain + offset) % TRAIN_COUNT;
    if (estimatedSpeed[train] == targetSpeed[train]) {
      continue;
    }
    const bool accelerate = estimatedSpeed[train] < targetSpeed[train];
    if (accelerate) {
      ++estimatedSpeed[train];
    } else {
      --estimatedSpeed[train];
    }
    sendTrainCommand(train, accelerate ? RC5_SPEED_UP : RC5_SPEED_DOWN);
    nextTrain = (train + 1) % TRAIN_COUNT;
    return;
  }
}

unsigned throttlePercent(uint16_t value) {
  return (static_cast<uint32_t>(value) * 100 + THROTTLE_MAX / 2) / THROTTLE_MAX;
}

void printThrottles(uint16_t throttle1, uint16_t throttle2) {
  Serial.printf("TCA Quadrant | THR 1: %3u%% | THR 2: %3u%%\n",
                throttlePercent(throttle1), throttlePercent(throttle2));
}

void printUsbStatus(DisplayStatus status, uint16_t vid, uint16_t pid,
                    size_t reportLength, uint8_t reportId) {
  switch (status) {
    case DisplayStatus::NoDevice:
      Serial.print("No USB device (check OTG / 5V)");
      break;
    case DisplayStatus::OtherDevice:
      Serial.printf("Wrong USB device %04X:%04X", vid, pid);
      break;
    case DisplayStatus::WaitingReport:
      Serial.printf("TCA connected %04X:%04X, waiting for report", vid, pid);
      break;
    case DisplayStatus::BadReport:
      Serial.printf("TCA connected %04X:%04X, bad HID report (len: %u, id: %u)",
                    vid, pid, static_cast<unsigned>(reportLength), reportId);
      break;
    case DisplayStatus::Throttles:
      Serial.print("Waiting for HID");
      break;
  }
  Serial.printf(" | USB: %s\n", usbHost.lastErrorName());
}

void setup() {
  Serial.begin(115200);
  delay(1000);
  irSender.begin();
  Serial.println("IR transmitter: GPIO4, THR 1 -> channel A (RC5 24), THR 2 -> channel D (RC5 28), speed levels 0-14");
  Serial.println("Power the track on and set both trains forward before starting");
  Serial.println("Move each throttle to idle to arm; do not use another remote while driving");
  Serial.println("Resetting both speeds with 14 speed-down commands per train");
  Serial.println("Initializing USB Host...");
  //rgbLedWrite(RGB_BUILTIN, 255, 0, 0);

  // Register device connection callback to check if hardware is seen
  usbHost.onDeviceConnected([](const EspUsbHostDeviceInfo &device) {
    //rgbLedWrite(RGB_BUILTIN, 0, 255, 0);

    Serial.println("--- Device Connected! ---");
    Serial.printf("VID: 0x%04X | PID: 0x%04X\n", device.vid, device.pid);
    portENTER_CRITICAL(&throttleMux);
    if (throttleAddress == 0) {
      connectedVid = device.vid;
      connectedPid = device.pid;
      connectedAddress = device.address;
      if (device.vid == QUADRANT_VID && device.pid == QUADRANT_PID) {
        throttleAddress = device.address;
        ++throttleSession;
        pendingStatus = DisplayStatus::WaitingReport;
      } else {
        pendingStatus = DisplayStatus::OtherDevice;
      }
      displayDirty = true;
    }
    portEXIT_CRITICAL(&throttleMux);
  });

  // Register raw HID input callback
  usbHost.onHIDInput([](const EspUsbHostHIDInput &input) {
    if (input.vid != QUADRANT_VID || input.pid != QUADRANT_PID) {
      return;
    }
    if (input.data == nullptr || input.length < 7 || input.data[0] != 1) {
      portENTER_CRITICAL(&throttleMux);
      lastReportLength = input.length;
      lastReportId = input.data != nullptr && input.length > 0 ? input.data[0] : 0;
      // Other report IDs must not hide valid throttle data.
      if (!haveThrottleData) {
        pendingStatus = DisplayStatus::BadReport;
        displayDirty = true;
      }
      portEXIT_CRITICAL(&throttleMux);
      return;
    }
    // The axes decrease towards forward thrust; reverse the display scale.
    const uint16_t throttle1 = THROTTLE_MAX - (input.data[3] | (input.data[4] << 8));
    const uint16_t throttle2 = THROTTLE_MAX - (input.data[5] | (input.data[6] << 8));
    portENTER_CRITICAL(&throttleMux);
    if (!haveThrottleData || pendingThrottle1 != throttle1 || pendingThrottle2 != throttle2) {
      displayDirty = true;
    }
    pendingThrottle1 = throttle1;
    pendingThrottle2 = throttle2;
    throttleAddress = input.address;
    haveThrottleData = true;
    pendingStatus = DisplayStatus::Throttles;
    portEXIT_CRITICAL(&throttleMux);
  });

  usbHost.onDeviceDisconnected([](const EspUsbHostDeviceInfo &device) {
    Serial.printf("Device disconnected: VID: 0x%04X | PID: 0x%04X\n", device.vid, device.pid);
    portENTER_CRITICAL(&throttleMux);
    if (device.address == connectedAddress) {
      if (throttleAddress != 0) {
        ++throttleSession;
      }
      throttleAddress = 0;
      connectedAddress = 0;
      haveThrottleData = false;
      pendingStatus = DisplayStatus::NoDevice;
      displayDirty = true;
    }
    portEXIT_CRITICAL(&throttleMux);
  });

  if (!usbHost.begin()) {
    Serial.printf("USB Host initialization failed: %s\n", usbHost.lastErrorName());
    return;
  }
  hostStarted = true;
  portENTER_CRITICAL(&throttleMux);
  displayDirty = true;
  portEXIT_CRITICAL(&throttleMux);
  //rgbLedWrite(RGB_BUILTIN, 0, 255, 0);
  Serial.println("USB Host initialized");
}

void loop() {
  if (!hostStarted) {
    updateTrains(false, 0, 0, throttleSession);
    delay(20);
    return;
  }
  static const char *lastErrorName = nullptr;
  portENTER_CRITICAL(&throttleMux);
  const uint16_t throttle1 = pendingThrottle1;
  const uint16_t throttle2 = pendingThrottle2;
  const bool available = haveThrottleData;
  const uint32_t session = throttleSession;
  const bool redraw = displayDirty;
  const DisplayStatus status = pendingStatus;
  const uint16_t vid = connectedVid;
  const uint16_t pid = connectedPid;
  const size_t reportLength = lastReportLength;
  const uint8_t reportId = lastReportId;
  displayDirty = false;
  portEXIT_CRITICAL(&throttleMux);

  updateTrains(available, throttle1, throttle2, session);

  if (available && redraw) {
    printThrottles(throttle1, throttle2);
  } else if (!available) {
    const char *errorName = usbHost.lastErrorName();
    if (redraw || lastErrorName == nullptr || strcmp(errorName, lastErrorName) != 0) {
      printUsbStatus(status, vid, pid, reportLength, reportId);
      lastErrorName = errorName;
    }
  }
  delay(20);
}