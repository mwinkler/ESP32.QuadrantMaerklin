#include <EspUsbHost.h>

EspUsbHost usbHost;

// Verified on VID 044F / PID 0407: report 1, X at bytes 3-4, Y at 5-6.
constexpr uint16_t QUADRANT_VID = 0x044F;
constexpr uint16_t QUADRANT_PID = 0x0407;
constexpr uint32_t THROTTLE_MAX = 65535;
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
    delay(20);
    return;
  }
  static const char *lastErrorName = nullptr;
  portENTER_CRITICAL(&throttleMux);
  const uint16_t throttle1 = pendingThrottle1;
  const uint16_t throttle2 = pendingThrottle2;
  const bool available = haveThrottleData;
  const bool redraw = displayDirty;
  const DisplayStatus status = pendingStatus;
  const uint16_t vid = connectedVid;
  const uint16_t pid = connectedPid;
  const size_t reportLength = lastReportLength;
  const uint8_t reportId = lastReportId;
  displayDirty = false;
  portEXIT_CRITICAL(&throttleMux);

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