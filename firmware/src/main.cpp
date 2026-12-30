#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEHIDDevice.h>
#include <BLESecurity.h>
#include <esp_mac.h>
#include <esp_sleep.h>
#include <driver/rtc_io.h>
// USB keyboard mode only exists when platformio.ini switches the USB port to TinyUSB
// (ARDUINO_USB_MODE=0). With the default USB mode it's left out and only Bluetooth is used.
#define USB_KEYBOARD (ARDUINO_USB_MODE == 0)
#if USB_KEYBOARD
#include <USB.h>
#include <USBHIDKeyboard.h>
#endif

// XIAO ESP32S3 user LED (orange) is on GPIO21 and is active-low
const int LED_PIN = LED_BUILTIN;

// Bike controls, each wired between the pin and GND, pressed = LOW
const int GOOD_PIN = D10;  // GPIO9
const int BAD_PIN = D9;    // GPIO8

// BLE HID: shows up in the phone's Bluetooth settings as a keyboard
const char *BLE_NAME = "XIAO-Anki";

// Custom base MAC (locally administered). Changing it makes phones treat the board as a
// brand-new device, so they don't reuse a cached HID layout from an earlier firmware.
const uint8_t BASE_MAC[6] = {0x02, 0xA5, 0x60, 0x00, 0x00, 0x03};

// Only one input report: with NimBLE, the core's BLEHIDDevice drops a second
// inputReport() (same 0x2A4D UUID), and notifying it crashes.
const uint8_t REPORT_ID_KEYBOARD = 1;

// HID keyboard key codes
const uint8_t HID_SPACE = 0x2C;
const uint8_t HID_1 = 0x1E;
const uint8_t HID_Z = 0x1D;
const uint8_t MOD_NONE = 0x00;
const uint8_t MOD_CMD = 0x08;  // left GUI = Cmd on iPhone/Mac

// Anki: Space = show answer, then Good; 1 = Again; Cmd+Z = undo the last answer
const unsigned long HOLD_MS = 800;  // hold the bad button this long to undo

// Deep sleep after this long with no button presses; pressing D10 or D9 wakes it back up
// (the board restarts and reconnects, and the waking press itself doesn't send a key)
const unsigned long SLEEP_AFTER_MS = 20UL * 60 * 1000;
unsigned long lastActivity = 0;

const uint8_t REPORT_MAP[] = {
  // Keyboard: 1 byte modifiers, 1 reserved byte, 6 key codes
  0x05, 0x01,        // Usage Page (Generic Desktop)
  0x09, 0x06,        // Usage (Keyboard)
  0xA1, 0x01,        // Collection (Application)
  0x85, REPORT_ID_KEYBOARD,
  0x05, 0x07,        //   Usage Page (Key Codes)
  0x19, 0xE0,        //   Usage Minimum (Left Control)
  0x29, 0xE7,        //   Usage Maximum (Right GUI)
  0x15, 0x00,        //   Logical Minimum (0)
  0x25, 0x01,        //   Logical Maximum (1)
  0x75, 0x01,        //   Report Size (1)
  0x95, 0x08,        //   Report Count (8)
  0x81, 0x02,        //   Input (Data, Variable, Absolute) - modifiers
  0x95, 0x01,        //   Report Count (1)
  0x75, 0x08,        //   Report Size (8)
  0x81, 0x01,        //   Input (Constant) - reserved
  0x95, 0x05,        //   Report Count (5)
  0x75, 0x01,        //   Report Size (1)
  0x05, 0x08,        //   Usage Page (LEDs)
  0x19, 0x01,        //   Usage Minimum (Num Lock)
  0x29, 0x05,        //   Usage Maximum (Kana)
  0x91, 0x02,        //   Output (Data, Variable, Absolute) - LEDs
  0x95, 0x01,        //   Report Count (1)
  0x75, 0x03,        //   Report Size (3)
  0x91, 0x01,        //   Output (Constant) - LED padding
  0x95, 0x06,        //   Report Count (6)
  0x75, 0x08,        //   Report Size (8)
  0x15, 0x00,        //   Logical Minimum (0)
  0x25, 0x65,        //   Logical Maximum (101)
  0x05, 0x07,        //   Usage Page (Key Codes)
  0x19, 0x00,        //   Usage Minimum (0)
  0x29, 0x65,        //   Usage Maximum (101)
  0x81, 0x00,        //   Input (Data, Array) - key codes
  0xC0,              // End Collection
};

BLECharacteristic *keyboardInput = nullptr;
BLECharacteristic *keyboardOutput = nullptr;

// Workaround for the NimBLE BLEService::addCharacteristic() duplicate-UUID check, which silently
// drops every HID report after the first (they all share UUID 0x2A4D). We reach the service's
// private characteristic map through the explicit-instantiation access rule and register the
// extra report ourselves. The map is keyed by pointer, so duplicates are fine there.
struct ServiceCharacteristicMap {
  typedef BLECharacteristicMap BLEService::*type;
  friend type get(ServiceCharacteristicMap);
};
template <typename Tag, typename Tag::type Member> struct MemberAccess {
  friend typename Tag::type get(Tag) {
    return Member;
  }
};
template struct MemberAccess<ServiceCharacteristicMap, &BLEService::m_characteristicMap>;

// Same as BLEHIDDevice::outputReport(), minus the duplicate-UUID drop
BLECharacteristic *addOutputReport(BLEService *hidService, uint8_t reportID) {
  BLECharacteristic *report = new BLECharacteristic(
    BLEUUID((uint16_t)0x2A4D),
    BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  report->setAccessPermissions(ESP_GATT_PERM_READ_ENCRYPTED | ESP_GATT_PERM_WRITE_ENCRYPTED);

  BLEDescriptor *reference = new BLEDescriptor(BLEUUID((uint16_t)0x2908));
  reference->setAccessPermissions(ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE);
  uint8_t value[] = {reportID, 0x02};  // 0x02 = output report
  reference->setValue(value, sizeof(value));
  report->addDescriptor(reference);

  (hidService->*get(ServiceCharacteristicMap())).setByUUID(report, report->getUUID());
  return report;
}
BLEServer *bleServer = nullptr;
bool bleConnected = false;  // true while at least one host is connected (updated in loop)

class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *server) override {
    Serial.println("BLE host connected");
  }
  void onDisconnect(BLEServer *server) override {
    Serial.println("BLE host disconnected");
    BLEDevice::startAdvertising();
  }
};

// Track the real connection count, so one host leaving doesn't hide another that's still connected
void updateConnectionState() {
  static int lastCount = -1;
  int count = bleServer->getConnectedCount();
  if (count != lastCount) {
    lastCount = count;
    Serial.printf("Connected hosts: %d\n", count);
  }
  bleConnected = count > 0;
}

// Reports whether each key notification actually reached the phone
class ReportCallbacks : public BLECharacteristicCallbacks {
  void onStatus(BLECharacteristic *characteristic, Status s, uint32_t code) override {
    static const char *names[] = {"indicate ok", "sent ok", "indicate disabled", "notify disabled", "GATT error",
                                  "no client", "phone not subscribed", "indicate timeout", "indicate failed"};
    Serial.printf("  key report: %s (code %lu)\n", s < 9 ? names[s] : "unknown", (unsigned long)code);
  }
};

class SecurityCallbacks : public BLESecurityCallbacks {
  bool onSecurityRequest() override {
    return true;
  }
#if defined(CONFIG_BLUEDROID_ENABLED)
  void onAuthenticationComplete(esp_ble_auth_cmpl_t auth) override {
    if (auth.success) {
      Serial.println("Pairing successful");
    } else {
      Serial.printf("Pairing failed, reason: 0x%02X\n", auth.fail_reason);
    }
  }
#elif defined(CONFIG_NIMBLE_ENABLED)
  void onAuthenticationComplete(ble_gap_conn_desc *desc) override {
    Serial.println(desc->sec_state.encrypted ? "Pairing successful" : "Pairing failed");
  }
#endif
  // Not used with "just works" pairing
  uint32_t onPassKeyRequest() override {
    return 0;
  }
  void onPassKeyNotify(uint32_t passKey) override {}
  bool onConfirmPIN(uint32_t passKey) override {
    return true;
  }
};

void setupBLE() {
  esp_base_mac_addr_set(BASE_MAC);
  BLEDevice::init(BLE_NAME);

  // "Just works" pairing with bonding, so the phone remembers it.
  // The BLESecurity constructor sets up the key exchange that bonding needs.
  BLESecurity *security = new BLESecurity();
  security->setCapability(ESP_IO_CAP_NONE);
  security->setAuthenticationMode(true, false, true);
  BLEDevice::setSecurityCallbacks(new SecurityCallbacks());

  BLEServer *server = BLEDevice::createServer();
  bleServer = server;
  server->setCallbacks(new ServerCallbacks());

  BLEHIDDevice *hid = new BLEHIDDevice(server);
  keyboardInput = hid->inputReport(REPORT_ID_KEYBOARD);
  keyboardInput->setCallbacks(new ReportCallbacks());
  keyboardOutput = addOutputReport(hid->hidService(), REPORT_ID_KEYBOARD);  // LED report iOS expects
  hid->manufacturer()->setValue("Seeed");  // manufacturer() must create it before it can be set
  hid->pnp(0x02, 0xE502, 0xA112, 0x0210);
  uint8_t reportProtocol = 0x01;
  hid->protocolMode()->setValue(&reportProtocol, 1);
  hid->hidInfo(0x00, 0x01);
  hid->reportMap((uint8_t *)REPORT_MAP, sizeof(REPORT_MAP));
  hid->setBatteryLevel(100);
  hid->startServices();

  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  advertising->setAppearance(0x03C1);  // HID keyboard
  advertising->addServiceUUID(hid->hidService()->getUUID());
  advertising->setScanResponse(true);
  advertising->setMinPreferred(0x06);  // connection interval hints, help iOS stay connected
  advertising->setMaxPreferred(0x12);
  BLEDevice::startAdvertising();
  Serial.printf("BLE keyboard advertising as \"%s\"\n", BLE_NAME);
}

// Wired keyboard over the USB-C port (needs ARDUINO_USB_MODE=0, see platformio.ini).
// USB wins whenever a computer/phone has the board mounted; Bluetooth is used otherwise
// (a charger-only cable doesn't mount it, so Bluetooth keeps working there).
#if USB_KEYBOARD
USBHIDKeyboard usbKeyboard;
#endif

bool usbConnected() {
#if USB_KEYBOARD
  return (bool)USB;
#else
  return false;
#endif
}

bool useUsb() {
  return usbConnected();
}

const char *outputName() {
  if (usbConnected()) return "sent over USB";
  if (bleConnected) return "sent over Bluetooth";
  return "not connected";
}

void sendKey(uint8_t keycode, uint8_t modifiers = MOD_NONE) {
#if USB_KEYBOARD
  if (useUsb()) {
    KeyReport report = {modifiers, 0, {keycode, 0, 0, 0, 0, 0}};
    usbKeyboard.sendReport(&report);
    delay(10);
    usbKeyboard.releaseAll();
    return;
  }
#endif
  if (!bleConnected) return;
  uint8_t report[8] = {modifiers, 0, keycode, 0, 0, 0, 0, 0};
  keyboardInput->setValue(report, sizeof(report));
  keyboardInput->notify();
  delay(10);
  uint8_t release[8] = {0};
  keyboardInput->setValue(release, sizeof(release));
  keyboardInput->notify();
}

void ignoreHeldButtons();

void setup() {
  gpio_hold_dis((gpio_num_t)LED_PIN);  // release the "LED off" hold from deep sleep
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);
  pinMode(GOOD_PIN, INPUT_PULLUP);
  pinMode(BAD_PIN, INPUT_PULLUP);
#if USB_KEYBOARD
  usbKeyboard.begin();
  USB.begin();
#endif
  delay(1000);
  setupBLE();
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1) Serial.println("Woke up from deep sleep (button press)");
  ignoreHeldButtons();
}

// LED signals (single orange LED, so everything is a blink pattern):
//   steady blinking         = on, but nothing connected
//   1 blip every 2 s        = connected over Bluetooth (also shows it still has power)
//   2 blips every 2 s       = connected over USB (keys go here even if Bluetooth is also connected)
//   1 quick flash = good, 2 quick flashes = again, 1 long flash = undo
const unsigned long SIGNAL_GAP_MS = 150;
unsigned long signalStart = 0;
int signalFlashes = 0;
unsigned long signalFlashMs = 0;

void ledSignal(int flashes, unsigned long flashMs) {
  signalStart = millis();
  signalFlashes = flashes;
  signalFlashMs = flashMs;
}

// true during the "on" part of `count` flashes, each preceded by an off gap
bool flashPattern(unsigned long elapsed, int count, unsigned long flashMs) {
  unsigned long step = SIGNAL_GAP_MS + flashMs;
  return elapsed < count * step && elapsed % step >= SIGNAL_GAP_MS;
}

void updateLed() {
  unsigned long elapsed = millis() - signalStart;
  bool on;
  if (elapsed < signalFlashes * (SIGNAL_GAP_MS + signalFlashMs)) {
    on = flashPattern(elapsed, signalFlashes, signalFlashMs);
  } else if (usbConnected()) {
    on = flashPattern(millis() % 2000, 2, 60);
  } else if (bleConnected) {
    on = flashPattern(millis() % 2000, 1, 60);
  } else {
    on = (millis() / 500) % 2;
  }
  digitalWrite(LED_PIN, on ? LOW : HIGH);  // active-low
}

// Debounced button with click (sent on release) and hold (sent once HOLD_MS is reached,
// no need to let go). A button without a hold action just sends its click on release.
struct Button {
  int pin;
  const char *name;
  const char *clickName;
  uint8_t clickKey;
  int clickFlashes;
  const char *holdName;  // nullptr = no hold action
  uint8_t holdKey;
  uint8_t holdModifiers;
  bool pressed;
  unsigned long lastChange;
  unsigned long pressStart;
  bool holdSent;
};

Button buttons[] = {
  {GOOD_PIN, "D10 good", "Good (Space)", HID_SPACE, 1, nullptr, 0, MOD_NONE},
  {BAD_PIN, "D9 bad", "Again (1)", HID_1, 2, "Undo (Cmd+Z)", HID_Z, MOD_CMD},
};

// A button already held at startup (e.g. the press that woke the board) is ignored until released
void ignoreHeldButtons() {
  for (Button &b : buttons) {
    b.pressed = digitalRead(b.pin) == LOW;
    b.holdSent = b.pressed;
  }
}

void handleButton(Button &b) {
  bool pressed = digitalRead(b.pin) == LOW;
  if (pressed != b.pressed && millis() - b.lastChange > 30) {  // debounce
    b.lastChange = millis();
    b.pressed = pressed;
    if (pressed) {
      b.pressStart = millis();
      lastActivity = millis();
      b.holdSent = false;
    } else if (!b.holdSent) {
      Serial.printf("%s: click -> %s (%s)\n", b.name, b.clickName, outputName());
      sendKey(b.clickKey);
      ledSignal(b.clickFlashes, 120);
    }
  }

  if (b.holdName && b.pressed && !b.holdSent && millis() - b.pressStart >= HOLD_MS) {
    b.holdSent = true;
    Serial.printf("%s: hold -> %s (%s)\n", b.name, b.holdName, outputName());
    sendKey(b.holdKey, b.holdModifiers);
    ledSignal(1, 600);
  }
}

void goToSleep() {
  Serial.printf("No presses for %lu min, going to deep sleep. Press D10 or D9 to wake.\n", SLEEP_AFTER_MS / 60000);
  Serial.flush();

  // Keep the LED off while asleep (it's active-low, so hold the pin HIGH)
  digitalWrite(LED_PIN, HIGH);
  gpio_hold_en((gpio_num_t)LED_PIN);
  gpio_deep_sleep_hold_en();

  // Wake when either button pulls its pin LOW; keep their pull-ups on during sleep
  uint64_t wakeMask = 0;
  for (Button &b : buttons) {
    gpio_num_t pin = (gpio_num_t)digitalPinToGPIONumber(b.pin);
    rtc_gpio_pullup_en(pin);
    rtc_gpio_pulldown_dis(pin);
    wakeMask |= 1ULL << pin;
  }
  esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
  esp_sleep_enable_ext1_wakeup(wakeMask, ESP_EXT1_WAKEUP_ANY_LOW);
  esp_deep_sleep_start();
}

void loop() {
  updateConnectionState();
  updateLed();

  for (Button &b : buttons) handleButton(b);
  if (millis() - lastActivity >= SLEEP_AFTER_MS) goToSleep();
  delay(5);
}
