#include <Arduino.h>
#include <BLEDevice.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#include <esp_log.h>
#include <string>
#include <vector>

constexpr int ENTER_BUTTON = 0;   // physical left
constexpr int NEXT_BUTTON = 14;   // physical right
constexpr int PERIPHERAL_POWER = 15; // required to power LCD/peripherals from battery
const BLEUUID SONY_SERVICE("8000FF00-FF00-FFFF-FFFF-FFFFFFFFFFFF");
const BLEUUID FF01((uint16_t)0xFF01), FF02((uint16_t)0xFF02);

struct Device {
  String name;
  String address;
  bool sony;
  bool pairingReady;
  Device(const String& deviceName, const String& deviceAddress, bool isSony, bool isPairingReady)
      : name(deviceName), address(deviceAddress), sony(isSony), pairingReady(isPairingReady) {}
};
std::vector<Device> devices;
TFT_eSPI tft;
BLEClient* client = nullptr;
Preferences preferences;
BLERemoteCharacteristic* command = nullptr;
bool connected = false, recording = false, dirty = true;
bool focusKnown = false, focusLocked = false, shutterActive = false;
bool pairingFailed = false;
bool transportConnected = false, securityComplete = false, securityOK = false;
bool serviceDiscoveryStarted = false;
String pairedCameraAddress;
uint32_t lastConnectAttempt = 0;
constexpr uint32_t AUTO_CONNECT_RETRY_MS = 9000;
bool saveNewBond = false;
enum class AutoTestState { WAIT_FOR_LINK, WAIT_TO_STOP, DONE };
// The one-off diagnostic test has passed. Normal boots only auto-connect.
AutoTestState autoTestState = AutoTestState::DONE;
uint32_t autoTestDeadline = 0;
enum class ControlMode { REC, AF_ON, PHOTO, C1 };
ControlMode controlMode = ControlMode::REC;
bool buttonReleasePending = false;
uint8_t pendingReleaseCode = 0;
String pendingReleaseLabel;
uint32_t buttonReleaseAt = 0;
enum class PhotoStep { IDLE, FULL_DOWN, HALF_UP, FULL_UP };
PhotoStep photoStep = PhotoStep::IDLE;
uint32_t photoStepAt = 0;
bool enterHeld = false, enterLongHandled = false;
uint32_t enterPressedAt = 0;
constexpr uint32_t STOP_HOLD_MS = 700;
int selected = 0;
String status = "SCANNING...";
uint32_t recStarted = 0, lastScan = 0, lastTimer = 0;
uint32_t takeCount = 0, lastTakeSeconds = 0, sessionSeconds = 0;
volatile bool scanInProgress = false;

struct Key { int pin; bool raw, stable; uint32_t changed; };
Key enter{ENTER_BUTTON, true, true, 0}, next{NEXT_BUTTON, true, true, 0};

void formatTime(uint32_t totalSeconds, char* output, size_t outputSize) {
  snprintf(output, outputSize, "%02lu:%02lu", totalSeconds / 60, totalSeconds % 60);
}

void drawRecordingTimer() {
  tft.fillRect(8, 82, 160, 58, TFT_BLACK);
  uint32_t seconds = recording ? (millis() - recStarted) / 1000 : lastTakeSeconds;
  char timer[10];
  formatTime(seconds, timer, sizeof(timer));
  tft.setTextColor(recording ? TFT_RED : TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString(timer, 10, 82, 7);
}

void drawTakeSummary() {
  tft.fillRect(8, 150, 160, 44, TFT_BLACK);
  char session[10];
  uint32_t total = sessionSeconds + (recording ? (millis() - recStarted) / 1000 : 0);
  formatTime(total, session, sizeof(session));
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString(String("TAKE ") + takeCount + "  S " + session, 8, 150, 2);
  String focus = !focusKnown ? "FOCUS: --" : focusLocked ? "FOCUS: LOCK" : "FOCUS: NO LOCK";
  tft.setTextColor(focusLocked ? TFT_GREEN : TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString(focus, 8, 172, 2);
}

const char* controlModeName() {
  switch (controlMode) {
    case ControlMode::REC: return "REC";
    case ControlMode::AF_ON: return "AF-ON";
    case ControlMode::PHOTO: return "PHOTO";
    case ControlMode::C1: return "C1";
  }
  return "?";
}

const char* leftButtonLabel() {
  if (controlMode == ControlMode::REC) return recording ? "HOLD STOP" : "REC";
  if (controlMode == ControlMode::C1) return "HOLD C1";
  return controlModeName();
}

void redraw() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  if (!connected) {
    tft.setTextColor(TFT_CYAN, TFT_BLACK); tft.drawString("BLE CAMERAS", 8, 8, 2);
    if (devices.empty()) {
      tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK); tft.drawString("SCANNING...", 8, 58, 4);
    } else {
      int first = max(0, selected - 2);
      for (int i = first; i < (int)devices.size() && i < first + 5; ++i) {
        tft.setTextColor(i == selected ? TFT_GREEN : TFT_LIGHTGREY, TFT_BLACK);
        String text = (i == selected ? "> " : "  ") + devices[i].name;
        tft.drawString(text, 8, 48 + i * 35, 4);
      }
    }
    tft.setTextColor(TFT_ORANGE, TFT_BLACK); tft.drawString(status, 8, 240, 2);
    // Keep selection-screen hints directly above their physical buttons too:
    // left selects/connects, right advances through the discovered devices.
    tft.setTextColor(TFT_ORANGE, TFT_BLACK);
    tft.setTextDatum(BL_DATUM);
    tft.drawString("SELECT", 5, 313, 2);
    tft.setTextColor(TFT_CYAN, TFT_BLACK);
    tft.setTextDatum(BR_DATUM);
    tft.drawString("NEXT", 165, 313, 2);
    tft.setTextDatum(TL_DATUM);
    return;
  }
  tft.setTextColor(TFT_GREEN, TFT_BLACK); tft.drawString("SONY LINK", 8, 8, 2);
  if (recording) {
    // Middle datum aligns the visual centre of the red dot and text exactly.
    tft.setTextDatum(ML_DATUM);
    tft.fillCircle(16, 52, 9, TFT_RED);
    tft.setTextColor(TFT_RED, TFT_BLACK);
    tft.drawString("REC", 32, 52, 4);
    tft.setTextDatum(TL_DATUM);
  } else {
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.drawString("STANDBY", 8, 38, 4);
  }
  drawRecordingTimer();
  drawTakeSummary();
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString(String("MODE: ") + controlModeName(), 8, 210, 2);
  // These captions sit directly above the two physical front buttons, near
  // the outer corners where the buttons are mounted.
  tft.setTextColor(TFT_ORANGE, TFT_BLACK);
  tft.setTextDatum(BL_DATUM);
  tft.drawString(leftButtonLabel(), 5, 313, 2);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextDatum(BR_DATUM);
  tft.drawString("MODE", 165, 313, 2);
  tft.setTextDatum(TL_DATUM);
}

void statusNotify(BLERemoteCharacteristic*, uint8_t* data, size_t length, bool) {
  if (length != 3 || data[0] != 0x02) return;
  Serial.printf("FF02: %02X %02X %02X\n", data[0], data[1], data[2]);
  if (data[1] == 0xD5) {
    bool nowRecording = data[2] == 0x20;
    if (nowRecording && !recording) {
      recStarted = millis();
      takeCount++;
    } else if (!nowRecording && recording) {
      lastTakeSeconds = (millis() - recStarted) / 1000;
      sessionSeconds += lastTakeSeconds;
    }
    recording = nowRecording;
    dirty = true;
  } else if (data[1] == 0x3F) {
    focusKnown = true;
    focusLocked = data[2] == 0x20;
    dirty = true;
  } else if (data[1] == 0xA0) {
    shutterActive = data[2] == 0x20;
    dirty = true;
  }
}

class Security : public BLESecurityCallbacks {
  uint32_t onPassKeyRequest() override { return 123456; }
  void onPassKeyNotify(uint32_t passkey) override { Serial.printf("PAIRING: passkey %06lu\n", passkey); }
  bool onConfirmPIN(uint32_t passkey) override { Serial.printf("PAIRING: confirm %06lu\n", passkey); return true; }
  bool onSecurityRequest() override { Serial.println("PAIRING: security requested"); return true; }
  void onAuthenticationComplete(esp_ble_auth_cmpl_t result) override {
    Serial.printf("PAIRING: %s, fail_reason=0x%02X, addr_type=%d\n",
                  result.success ? "OK" : "FAILED", result.fail_reason, result.addr_type);
    pairingFailed = !result.success;
    securityComplete = true;
    securityOK = result.success;
    saveNewBond = result.success;
    status = result.success ? "PAIRING OK" : "OPEN CAMERA: PAIRING";
    dirty = true;
  }
};

class ClientEvents : public BLEClientCallbacks {
  void onConnect(BLEClient*) override {
    transportConnected = true;
    status = "SECURING...";
    dirty = true;
    Serial.println("BLE: transport connected; waiting for security");
  }
  void onDisconnect(BLEClient*) override {
    connected = false;
    transportConnected = false;
    securityComplete = false;
    securityOK = false;
    serviceDiscoveryStarted = false;
    command = nullptr;
    status = pairingFailed ? "OPEN CAMERA: PAIRING" : "DISCONNECTED";
    Serial.printf("BLE: disconnected; pairing_failed=%d\n", pairingFailed);
    dirty = true;
  }
};

bool isSonyCameraAdvertisement(const std::string& data) {
  return data.size() >= 3 &&
         (uint8_t)data[0] == 0x2D &&
         (uint8_t)data[1] == 0x01 &&
         (uint8_t)data[2] == 0x03;
}

bool sonyPairingEnabled(const std::string& data) {
  for (size_t i = 0; i + 1 < data.size(); ++i) {
    if ((uint8_t)data[i] == 0x22) {
      uint8_t flags = (uint8_t)data[i + 1];
      return (flags & 0x42) == 0x42; // pairing + remote-control enabled
    }
  }
  return false;
}

void logAdvertisement(const String& name, const String& address, const std::string& data) {
  Serial.printf("ADV: name='%s' addr=%s mfg[%u]=", name.c_str(), address.c_str(), (unsigned)data.size());
  for (uint8_t byte : data) Serial.printf("%02X ", byte);
  Serial.println();
}

class Scanner : public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice advertised) override {
    if (connected || devices.size() >= 32) return;
    String address(advertised.getAddress().toString().c_str());
    String name = advertised.haveName() ? String(advertised.getName().c_str()) : String();
    std::string manufacturer = advertised.haveManufacturerData() ? advertised.getManufacturerData() : std::string();
    bool sonyAdvertisement = isSonyCameraAdvertisement(manufacturer);
    bool isSony = sonyAdvertisement || name.startsWith("ILCE") || name.startsWith("DSC");
    bool pairingReady = sonyAdvertisement && sonyPairingEnabled(manufacturer);
    if (!advertised.haveName() && !sonyAdvertisement) return;
    if (isSony) {
      logAdvertisement(name, address, manufacturer);
      Serial.printf("SONY ADV: pairing=%s\n", pairingReady ? "OPEN (22 EF)" : "CLOSED (22 AF)");
    }
    for (auto& device : devices) {
      if (device.address != address) continue;
      bool changed = device.pairingReady != pairingReady || device.sony != isSony;
      device.sony = isSony;
      device.pairingReady = pairingReady;
      if (changed) {
        Serial.printf("SCAN UPDATE: %s pairing=%d\n", device.name.c_str(), pairingReady);
        dirty = true;
      }
      return;
    }
    if (name.isEmpty()) name = "SONY CAMERA";
    if (isSony) {
      devices.insert(devices.begin(), {name, address, true, pairingReady});
      selected = 0;
    } else {
      devices.push_back({name, address, false, false});
    }
    Serial.printf("SCAN: %s%s pairing=%d\n", isSony ? "SONY " : "", name.c_str(), pairingReady);
    dirty = true;
  }
};

void scanFinished(BLEScanResults) {
  scanInProgress = false;
  lastScan = millis();
  Serial.println("SCAN: complete");
}

void startBackgroundScan() {
  scanInProgress = true;
  if (!BLEDevice::getScan()->start(5, scanFinished, true)) {
    scanInProgress = false;
    status = "SCAN ERROR";
    dirty = true;
    Serial.println("SCAN: failed to start");
  } else {
    Serial.println("SCAN: started (background)");
  }
}

bool discoverSonyService() {
  if (!client || !transportConnected || !securityOK) return false;
  Serial.println("GATT: security OK; discovering Sony FF00 service");
  auto service = client->getService(SONY_SERVICE);
  if (!service) {
    Serial.println("GATT ERROR: Sony FF00 service not present after security");
    status = "SONY SERVICE MISSING";
    dirty = true;
    client->disconnect();
    return false;
  }
  auto characteristics = service->getCharacteristics();
  Serial.printf("GATT: FF00 has %u characteristics\n", characteristics ? (unsigned)characteristics->size() : 0);
  if (characteristics) {
    for (const auto& entry : *characteristics) Serial.printf("GATT CHAR: %s\n", entry.first.c_str());
  }
  command = service->getCharacteristic(FF01);
  auto notify = service->getCharacteristic(FF02);
  if (!command || !notify) {
    Serial.printf("GATT ERROR: FF01=%p FF02=%p\n", command, notify);
    client->disconnect();
    status = "FF01/FF02 MISSING";
    dirty = true;
    return false;
  }
  notify->registerForNotify(statusNotify);
  Serial.println("GATT: FF02 notify registered");
  connected = true; status = "SONY LINK"; dirty = true;
  autoTestDeadline = millis() + 1500;
  Serial.println("SONY: FF01/FF02 ready");
  return true;
}

bool sendSonyCommand(const char* label, uint8_t code) {
  if (!connected || !command) {
    Serial.printf("COMMAND ERROR: %s requested while link is not ready\n", label);
    return false;
  }
  uint8_t payload[] = {0x01, code};
  command->writeValue(payload, sizeof(payload), true);
  Serial.printf("COMMAND: %s => 01 %02X, write sent\n", label, code);
  return true; // This ESP32 BLE API reports transport errors only through its diagnostic log.
}

void sendMomentaryButton(const char* label, uint8_t downCode, uint8_t upCode);

void sendRecordClick(const char* label) {
  Serial.printf("REC CLICK: %s\n", label);
  sendMomentaryButton("REC BUTTON DOWN", 0x0F, 0x0E);
}

void sendMomentaryButton(const char* label, uint8_t downCode, uint8_t upCode) {
  Serial.printf("BUTTON: %s\n", label);
  sendSonyCommand(label, downCode);
  pendingReleaseCode = upCode;
  pendingReleaseLabel = label;
  buttonReleasePending = true;
  buttonReleaseAt = millis() + 80;
}

void startPhotoSequence() {
  if (!connected) return;
  Serial.println("PHOTO: half down");
  sendSonyCommand("PHOTO HALF DOWN", 0x07);
  photoStep = PhotoStep::FULL_DOWN;
  photoStepAt = millis() + 250;
}

void runSelectedAction() {
  switch (controlMode) {
    case ControlMode::REC: sendRecordClick(recording ? "STOP" : "START"); break;
    case ControlMode::AF_ON: sendMomentaryButton("AF-ON", 0x15, 0x14); break;
    case ControlMode::PHOTO: startPhotoSequence(); break;
    case ControlMode::C1: sendMomentaryButton("C1", 0x21, 0x20); break;
  }
}

void nextControlMode() {
  controlMode = controlMode == ControlMode::REC ? ControlMode::AF_ON :
                controlMode == ControlMode::AF_ON ? ControlMode::PHOTO :
                controlMode == ControlMode::PHOTO ? ControlMode::C1 : ControlMode::REC;
  Serial.printf("MODE: %d\n", (int)controlMode);
  dirty = true;
}

void handleSerialCommand() {
  if (!Serial.available()) return;
  String input = Serial.readStringUntil('\n');
  input.trim();
  input.toUpperCase();
  if (input.isEmpty()) return;
  Serial.printf("SERIAL COMMAND: %s\n", input.c_str());
  if (input == "REC") sendRecordClick("SERIAL");
  else if (input == "AF") sendMomentaryButton("AF-ON", 0x15, 0x14);
  else if (input == "PHOTO") startPhotoSequence();
  else if (input == "C1") sendMomentaryButton("C1", 0x21, 0x20);
  else if (input == "MODE") nextControlMode();
  else Serial.println("SERIAL COMMAND: unknown (REC, AF, PHOTO, C1, MODE)");
}

bool connectSelected() {
  if (devices.empty()) return false;
  const Device& device = devices[selected];
  if (!device.sony) {
    status = "SELECT SONY CAMERA"; dirty = true; return false;
  }
  pairingFailed = false;
  securityComplete = false;
  securityOK = false;
  serviceDiscoveryStarted = false;
  status = "CONNECTING..."; dirty = true; redraw(); dirty = false;
  Serial.printf("CONNECT: %s @ %s, adv_pairing=%d\n",
                device.name.c_str(), device.address.c_str(), device.pairingReady);
  BLEDevice::getScan()->stop();
  scanInProgress = false;
  if (!client) { client = BLEDevice::createClient(); client->setClientCallbacks(new ClientEvents()); }
  BLEAddress address(device.address.c_str());
  if (!client->connect(address)) { status = "LINK FAILED"; dirty = true; Serial.println("CONNECT ERROR: BLE link failed"); return false; }
  return true;
}

bool pressed(Key& key) {
  bool now = digitalRead(key.pin);
  if (now != key.raw) { key.raw = now; key.changed = millis(); }
  if (now != key.stable && millis() - key.changed > 35) {
    key.stable = now;
    return !now;
  }
  return false;
}

int findAutoConnectCamera() {
  for (int i = 0; i < (int)devices.size(); ++i) {
    const Device& device = devices[i];
    if (!device.sony) continue;
    if (device.pairingReady || device.address == pairedCameraAddress) return i;
  }
  return -1;
}

void setup() {
  Serial.begin(115200);
  Serial.setDebugOutput(true);
  esp_log_level_set("*", ESP_LOG_DEBUG);
  Serial.println("\n=== SONY TALLY DIAGNOSTIC BOOT ===");
  preferences.begin("sony-tally", false);
  pairedCameraAddress = preferences.getString("camera", "");
  Serial.printf("BOND: saved camera=%s\n",
                pairedCameraAddress.isEmpty() ? "<none>" : pairedCameraAddress.c_str());
  pinMode(ENTER_BUTTON, INPUT_PULLUP); pinMode(NEXT_BUTTON, INPUT_PULLUP);
  pinMode(PERIPHERAL_POWER, OUTPUT); digitalWrite(PERIPHERAL_POWER, HIGH);
  pinMode(TFT_BL, OUTPUT); digitalWrite(TFT_BL, HIGH);
  tft.init(); tft.setRotation(0); redraw(); dirty = false;
  BLEDevice::init("Sony Tally Remote");
  BLEDevice::setEncryptionLevel(ESP_BLE_SEC_ENCRYPT);
  BLEDevice::setSecurityCallbacks(new Security());
  auto security = new BLESecurity();
  security->setAuthenticationMode(ESP_LE_AUTH_REQ_SC_BOND);
  security->setCapability(ESP_IO_CAP_NONE);
  security->setInitEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
  security->setRespEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
  BLEDevice::getScan()->setAdvertisedDeviceCallbacks(new Scanner());
  BLEDevice::getScan()->setActiveScan(true);
}

void loop() {
  // Callback form is non-blocking: buttons remain responsive while BLE scans.
  handleSerialCommand();
  bool nextPressed = pressed(next);
  bool enterPressed = pressed(enter);
  if (saveNewBond && selected >= 0 && selected < (int)devices.size()) {
    pairedCameraAddress = devices[selected].address;
    preferences.putString("camera", pairedCameraAddress);
    saveNewBond = false;
    Serial.printf("BOND: saved %s\n", pairedCameraAddress.c_str());
  }
  if (transportConnected && securityComplete && securityOK && !connected && !serviceDiscoveryStarted) {
    serviceDiscoveryStarted = true;
    discoverSonyService();
  }
  if (!connected && !transportConnected && !scanInProgress && millis() - lastScan > 1500) startBackgroundScan();
  if (!connected && !transportConnected && millis() - lastConnectAttempt >= AUTO_CONNECT_RETRY_MS) {
    int candidate = findAutoConnectCamera();
    if (candidate >= 0) {
      selected = candidate;
      lastConnectAttempt = millis();
      Serial.printf("AUTO CONNECT: %s pairing=%d remembered=%d\n",
                    devices[candidate].name.c_str(), devices[candidate].pairingReady,
                    devices[candidate].address == pairedCameraAddress);
      connectSelected();
    }
  }
  if (!connected && nextPressed && !devices.empty()) { selected = (selected + 1) % devices.size(); dirty = true; Serial.printf("SELECT: %d\n", selected); }
  if (!connected && enterPressed) { Serial.println("ENTER"); connectSelected(); }
  if (connected && nextPressed) nextControlMode();
  if (connected && enterPressed) {
    if (controlMode == ControlMode::REC || controlMode == ControlMode::C1) {
      enterHeld = true;
      enterLongHandled = false;
      enterPressedAt = millis();
    } else {
      Serial.printf("BUTTON: left -> %s\n", controlModeName());
      runSelectedAction();
    }
  }
  if (connected && controlMode == ControlMode::REC && enterHeld && !enter.stable && !enterLongHandled &&
      millis() - enterPressedAt >= STOP_HOLD_MS) {
    if (recording) {
      Serial.println("BUTTON: long press -> REC STOP");
      sendRecordClick("STOP");
    } else {
      Serial.println("BUTTON: long press ignored while not recording");
    }
    enterLongHandled = true;
  }
  if (connected && controlMode == ControlMode::C1 && enterHeld && !enter.stable && !enterLongHandled &&
      millis() - enterPressedAt >= STOP_HOLD_MS) {
    Serial.println("BUTTON: long press -> C1");
    runSelectedAction();
    enterLongHandled = true;
  }
  if (connected && controlMode == ControlMode::REC && enterHeld && enter.stable) {
    if (!enterLongHandled && !recording) {
      Serial.println("BUTTON: short press -> REC START");
      sendRecordClick("START");
    } else if (!enterLongHandled) {
      Serial.println("BUTTON: short press ignored while recording");
    }
    enterHeld = false;
  }
  if (connected && controlMode == ControlMode::C1 && enterHeld && enter.stable) {
    if (!enterLongHandled) Serial.println("BUTTON: short press ignored; hold for C1");
    enterHeld = false;
  }
  if (connected && recording && millis() - lastTimer > 1000) {
    lastTimer = millis();
    drawRecordingTimer();
    drawTakeSummary();
  }
  if (connected && buttonReleasePending && millis() >= buttonReleaseAt) {
    String releaseLabel = pendingReleaseLabel + " UP";
    sendSonyCommand(releaseLabel.c_str(), pendingReleaseCode);
    buttonReleasePending = false;
  }
  if (connected && photoStep != PhotoStep::IDLE && millis() >= photoStepAt) {
    if (photoStep == PhotoStep::FULL_DOWN) {
      sendSonyCommand("PHOTO FULL DOWN", 0x09);
      photoStep = PhotoStep::HALF_UP;
      photoStepAt = millis() + 120;
    } else if (photoStep == PhotoStep::HALF_UP) {
      sendSonyCommand("PHOTO HALF UP", 0x08);
      photoStep = PhotoStep::FULL_UP;
      photoStepAt = millis() + 80;
    } else {
      sendSonyCommand("PHOTO FULL UP", 0x06);
      photoStep = PhotoStep::IDLE;
    }
  }
  if (connected && autoTestState == AutoTestState::WAIT_FOR_LINK && millis() >= autoTestDeadline) {
    Serial.println("AUTO TEST: issuing REC START click");
    sendRecordClick("START");
    autoTestState = AutoTestState::WAIT_TO_STOP;
    autoTestDeadline = millis() + 3000;
  } else if (connected && autoTestState == AutoTestState::WAIT_TO_STOP && millis() >= autoTestDeadline) {
    Serial.println("AUTO TEST: issuing REC STOP click");
    sendRecordClick("STOP");
    autoTestState = AutoTestState::DONE;
    Serial.println("AUTO TEST: complete; waiting for FF02 confirmations");
  }
  if (dirty) { redraw(); dirty = false; }
  delay(5);
}
