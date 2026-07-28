#include <Arduino.h>
#include <BLEDevice.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#include <driver/rtc_io.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <string>
#include <vector>

constexpr int ENTER_BUTTON = 0;   // physical left
constexpr int NEXT_BUTTON = 14;   // physical right
constexpr int PERIPHERAL_POWER = 15; // required to power LCD/peripherals from battery
constexpr int SINGLE_LEFT = 6;
constexpr uint8_t MAX_CAMERAS = 4;
constexpr uint32_t STOP_HOLD_MS = 700;
constexpr uint32_t BRIGHTNESS_HOLD_MS = 500;
constexpr uint32_t POWER_COUNTDOWN_START_MS = 1500;
constexpr uint32_t POWER_OFF_HOLD_MS = 3500;
constexpr uint32_t WAKE_CONFIRM_HOLD_MS = 2000;
// The T-Display-S3's backlight driver is not PWM: it changes between its
// sixteen hardware levels by counting rising edges on GPIO38. This mirrors
// LilyGO's factory firmware. An ordinary PWM signal occasionally lands on a
// plausible-but-wrong level, which is not a feature.
constexpr uint8_t BACKLIGHT_LEVELS[] = {16, 8, 1}; // max, half, hardware minimum
constexpr const char* BRIGHTNESS_LABELS[] = {"100%", "50%", "MIN"};

const BLEUUID SONY_SERVICE("8000FF00-FF00-FFFF-FFFF-FFFFFFFFFFFF");
const BLEUUID FF01((uint16_t)0xFF01), FF02((uint16_t)0xFF02);

enum class ControlMode { REC, AF_ON, PHOTO, C1 };
enum class PhotoStep { IDLE, FULL_DOWN, HALF_UP, FULL_UP };
enum class UiState { SELECT_CAMERA_COUNT, SELECT_CAMERAS, DASHBOARD };
enum class ScreenView { NONE, CAMERA_COUNT, CAMERA_LIST, SINGLE_DASHBOARD, MULTI_DASHBOARD };

struct Device {
  String name;
  String address;
  bool sony;
  bool pairingReady;
  Device(const String& deviceName, const String& deviceAddress, bool isSony, bool isPairingReady)
      : name(deviceName), address(deviceAddress), sony(isSony), pairingReady(isPairingReady) {}
};

// Everything that can differ between C1, C2, C3 and C4 lives here. The user
// chooses how many of these slots to activate at every boot.
struct Camera {
  String name;
  String address;
  BLEClient* client = nullptr;
  BLERemoteCharacteristic* command = nullptr;
  BLERemoteCharacteristic* notify = nullptr;
  bool desired = false;
  bool transportConnected = false;
  bool securityComplete = false;
  bool securityOK = false;
  bool serviceDiscoveryStarted = false;
  bool ready = false;
  bool pairingFailed = false;
  bool recording = false;
  bool focusKnown = false;
  bool focusLocked = false;
  bool shutterActive = false;
  uint32_t recStarted = 0;
  uint32_t takeCount = 0;
  uint32_t lastTakeSeconds = 0;
  uint32_t sessionSeconds = 0;
  bool buttonReleasePending = false;
  uint8_t pendingReleaseCode = 0;
  String pendingReleaseLabel;
  uint32_t buttonReleaseAt = 0;
  PhotoStep photoStep = PhotoStep::IDLE;
  uint32_t photoStepAt = 0;
};

TFT_eSPI tft;
Preferences preferences;
std::vector<Device> devices;
Camera cameras[MAX_CAMERAS];
volatile bool scanInProgress = false;
bool dirty = true;
ScreenView renderedView = ScreenView::NONE;
int selected = 0;
int connectingSlot = -1; // Pair one new camera at a time. Sony security is a one-conversation professional.
uint32_t lastScan = 0, lastTimer = 0;
String status = "SCANNING...";
ControlMode controlMode = ControlMode::REC;
UiState uiState = UiState::SELECT_CAMERA_COUNT;
uint8_t targetCameras = 1;
bool enterHeld = false, enterLongHandled = false;
uint32_t enterPressedAt = 0;
bool nextHeld = false, nextLongHandled = false;
uint32_t nextPressedAt = 0;
bool powerOffCountdownActive = false;
uint8_t powerOffSecondsShown = 0;
bool inputsArmed = false;
uint32_t inputsReleasedAt = 0;
uint8_t brightnessIndex = 0;
uint32_t brightnessToastUntil = 0;

struct Key { int pin; bool raw, stable; uint32_t changed; };
Key enter{ENTER_BUTTON, true, true, 0}, next{NEXT_BUTTON, true, true, 0};

void drawBrightnessToast();

void formatTime(uint32_t totalSeconds, char* output, size_t outputSize) {
  snprintf(output, outputSize, "%02lu:%02lu", totalSeconds / 60, totalSeconds % 60);
}

uint8_t configuredCameraCount() {
  uint8_t result = 0;
  for (uint8_t i = 0; i < targetCameras; ++i) if (cameras[i].desired) ++result;
  return result;
}

uint8_t linkedCameraCount() {
  uint8_t result = 0;
  for (uint8_t i = 0; i < targetCameras; ++i) if (cameras[i].ready) ++result;
  return result;
}

bool allCamerasLinked() {
  return configuredCameraCount() == targetCameras && linkedCameraCount() == targetCameras;
}

bool anyRecording() {
  for (uint8_t i = 0; i < targetCameras; ++i) if (cameras[i].ready && cameras[i].recording) return true;
  return false;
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
  if (controlMode == ControlMode::REC) return anyRecording() ? "HOLD STOP" : targetCameras == 1 ? "REC" : "REC ALL";
  if (controlMode == ControlMode::C1) return "C1";
  return controlModeName();
}

String cameraName(const Camera& camera) {
  if (camera.name.isEmpty()) return "SONY CAMERA";
  return camera.name.length() > 14 ? camera.name.substring(0, 14) : camera.name;
}

String compactName(const String& name, size_t maxLength = 20) {
  if (name.length() <= maxLength) return name;
  return name.substring(0, maxLength - 1) + "~";
}

void drawCountOptions() {
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  for (uint8_t count = 1; count <= MAX_CAMERAS; ++count) {
    bool selectedCount = count == targetCameras;
    tft.setTextColor(selectedCount ? TFT_GREEN : TFT_LIGHTGREY, TFT_BLACK);
    tft.drawString(String(selectedCount ? "> " : "  ") + count + (count == 1 ? " CAMERA" : " CAMERAS"),
                   12, 110 + (count - 1) * 34, 4);
  }
}

void drawCountSelectionScreen() {
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("ALPHABOOP", 8, 12, 4);
  tft.setTextColor(TFT_ORANGE, TFT_BLACK);
  tft.drawString("by @iffun", 8, 42, 2);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString("CAM COUNT", 8, 73, 2);
  drawCountOptions();
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.drawString("RESTART TO CHANGE", 8, 256, 2);
  tft.setTextColor(TFT_ORANGE, TFT_BLACK);
  tft.setTextDatum(BL_DATUM);
  tft.drawString("SELECT", 5, 313, 2);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextDatum(BR_DATUM);
  tft.drawString("NEXT", 165, 313, 2);
  tft.setTextDatum(TL_DATUM);
}

void drawSelectionBody() {
  // Slot information is compact, leaving enough height for four discovered
  // camera names below it.
  for (uint8_t i = 0; i < targetCameras; ++i) {
    const Camera& camera = cameras[i];
    uint16_t slotColor = camera.recording ? TFT_RED : camera.ready ? TFT_WHITE : TFT_DARKGREY;
    tft.setTextColor(slotColor, TFT_BLACK);
    tft.drawString(String("C") + (i + 1) + ": " + (camera.ready ? compactName(camera.name, 15) : "EMPTY"),
                   4, 21 + i * 14, 2);
  }
  const int listTop = 30 + targetCameras * 14;
  if (devices.empty()) {
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.drawString("SCANNING...", 4, listTop + 12, 4);
  } else {
    int first = max(0, selected - 1);
    int row = 0;
    for (int i = first; i < (int)devices.size() && row < 4; ++i, ++row) {
      tft.setTextColor(i == selected ? TFT_GREEN : TFT_LIGHTGREY, TFT_BLACK);
      String text = (i == selected ? "> " : "  ") + compactName(devices[i].name, 20);
      tft.drawString(text, 4, listTop + 4 + row * 26, 2);
    }
  }
  tft.setTextColor(TFT_ORANGE, TFT_BLACK);
  tft.drawString(compactName(status, 25), 4, 245, 2);
}

void drawSelectionScreen() {
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString(String("ALPHABOOP ") + configuredCameraCount() + "/" + targetCameras, 4, 5, 2);
  drawSelectionBody();
  tft.setTextColor(TFT_ORANGE, TFT_BLACK);
  tft.setTextDatum(BL_DATUM);
  tft.drawString("SELECT", 5, 313, 2);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextDatum(BR_DATUM);
  tft.drawString("NEXT", 165, 313, 2);
  tft.setTextDatum(TL_DATUM);
}

void multiRowLayout(uint8_t index, int& y, int& height, uint8_t& timerFont) {
  // Each camera count has its own layout. The timer always gets the visual
  // priority, rather than forcing four small rows onto every dashboard.
  if (targetCameras == 2) {
    y = index == 0 ? 35 : 143;
    height = 101;
    timerFont = 6;
  } else if (targetCameras == 3) {
    y = 34 + index * 74;
    height = 68;
    timerFont = 4;
  } else {
    y = 31 + index * 55;
    height = 51;
    timerFont = 4;
  }
}

void drawCameraRow(uint8_t index) {
  const Camera& camera = cameras[index];
  int y, height;
  uint8_t timerFont;
  multiRowLayout(index, y, height, timerFont);
  char timer[10];
  uint32_t seconds = camera.recording ? (millis() - camera.recStarted) / 1000 : camera.lastTakeSeconds;
  formatTime(seconds, timer, sizeof(timer));
  // Colour is the whole state vocabulary here: red = recording, white =
  // ready/standby, grey = the camera has not linked. No redundant STBY text.
  uint16_t color = camera.recording ? TFT_RED : camera.ready ? TFT_WHITE : TFT_DARKGREY;
  tft.drawRoundRect(3, y, 164, height, 6, camera.recording ? TFT_RED : TFT_DARKGREY);
  tft.setTextColor(color, TFT_BLACK);
  tft.drawString(String("C") + (index + 1), 10, y + 7, 2);
  tft.setTextColor(color, TFT_BLACK);
  tft.setTextDatum(TR_DATUM);
  tft.drawString(compactName(cameraName(camera), targetCameras == 2 ? 19 : 16), 159, y + 7, 2);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(timer, 85, y + (height / 2) + 8, timerFont);
  tft.setTextDatum(TL_DATUM);
}

void drawSingleTimer(const Camera& camera) {
  // This rectangle is the only large dynamic element in single-camera mode.
  // Clearing it locally prevents the full-screen blink that was visible every
  // second while REC was active.
  tft.fillRect(0, 94, 170, 64, TFT_BLACK);
  char timer[10];
  uint32_t seconds = camera.recording ? (millis() - camera.recStarted) / 1000 : camera.lastTakeSeconds;
  formatTime(seconds, timer, sizeof(timer));
  tft.setTextColor(camera.recording ? TFT_RED : TFT_WHITE, TFT_BLACK);
  tft.drawString(timer, SINGLE_LEFT, 96, 7);
}

void drawSingleSummary(const Camera& camera) {
  tft.fillRect(0, 170, 170, 50, TFT_BLACK);
  char session[10];
  uint32_t total = camera.sessionSeconds + (camera.recording ? (millis() - camera.recStarted) / 1000 : 0);
  formatTime(total, session, sizeof(session));
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString(String("TAKE ") + camera.takeCount + "  S " + session, SINGLE_LEFT, 173, 2);
  String focus = !camera.focusKnown ? "FOCUS: --" : camera.focusLocked ? "FOCUS: LOCK" : "FOCUS: NO LOCK";
  tft.setTextColor(camera.focusLocked ? TFT_GREEN : TFT_WHITE, TFT_BLACK);
  tft.drawString(focus, SINGLE_LEFT, 195, 2);
}

void drawSingleRecordState(const Camera& camera) {
  tft.fillRect(0, 55, 170, 34, TFT_BLACK);
  if (!camera.recording) return;
  tft.setTextDatum(ML_DATUM);
  tft.fillCircle(14, 68, 9, TFT_RED);
  tft.setTextColor(TFT_RED, TFT_BLACK);
  tft.drawString("REC", 30, 68, 4);
  tft.setTextDatum(TL_DATUM);
}

void drawSingleControls() {
  tft.fillRect(0, 230, 170, 33, TFT_BLACK);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString(String("MODE: ") + controlModeName(), SINGLE_LEFT, 240, 2);
}

void drawDashboardFooter() {
  tft.fillRect(0, 300, 170, 20, TFT_BLACK);
  tft.setTextColor(TFT_ORANGE, TFT_BLACK);
  tft.setTextDatum(BL_DATUM);
  tft.drawString(leftButtonLabel(), 5, 313, 2);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextDatum(BR_DATUM);
  tft.drawString("MODE", 165, 313, 2);
  tft.setTextDatum(TL_DATUM);
}

void drawSingleDashboard() {
  const Camera& camera = cameras[0];
  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.drawString("ALPHABOOP", 8, 8, 2);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString(compactName(camera.name, 20), 8, 30, 2);
  drawSingleRecordState(camera);
  drawSingleTimer(camera);
  drawSingleSummary(camera);
  drawSingleControls();
  drawDashboardFooter();
}

void drawMultiDashboard() {
  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.drawString("ALPHABOOP", 8, 8, 2);
  tft.setTextDatum(TR_DATUM);
  tft.drawString(String(linkedCameraCount()) + "/" + targetCameras + " CAM", 164, 8, 2);
  tft.setTextDatum(TL_DATUM);
  for (uint8_t i = 0; i < targetCameras; ++i) drawCameraRow(i);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString(String("MODE: ") + controlModeName() + "  ALL LINKED", 8, 265, 2);
  drawDashboardFooter();
}

void refreshRecordingDisplay() {
  // Called once a second only while at least one camera records. Do not call
  // redraw(): that clears the entire TFT and produces a visible flash.
  if (!allCamerasLinked()) return;
  if (targetCameras == 1) {
    drawSingleTimer(cameras[0]);
    drawSingleSummary(cameras[0]);
    return;
  }
  for (uint8_t i = 0; i < targetCameras; ++i) {
    if (!cameras[i].recording) continue;
    int y, height;
    uint8_t timerFont;
    multiRowLayout(i, y, height, timerFont);
    tft.fillRect(0, y, 170, height, TFT_BLACK);
    drawCameraRow(i);
  }
}

ScreenView currentScreenView() {
  if (uiState == UiState::SELECT_CAMERA_COUNT) return ScreenView::CAMERA_COUNT;
  if (!allCamerasLinked()) return ScreenView::CAMERA_LIST;
  return targetCameras == 1 ? ScreenView::SINGLE_DASHBOARD : ScreenView::MULTI_DASHBOARD;
}

void drawBrightnessToast() {
  if (brightnessToastUntil <= millis()) return;
  tft.fillRoundRect(49, 283, 72, 19, 4, TFT_DARKGREY);
  tft.setTextColor(TFT_BLACK, TFT_DARKGREY);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(String("DIM ") + BRIGHTNESS_LABELS[brightnessIndex], 85, 293, 2);
  tft.setTextDatum(TL_DATUM);
}

void redraw() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  renderedView = currentScreenView();
  if (renderedView == ScreenView::CAMERA_COUNT) drawCountSelectionScreen();
  else if (renderedView == ScreenView::CAMERA_LIST) drawSelectionScreen();
  else if (renderedView == ScreenView::SINGLE_DASHBOARD) drawSingleDashboard();
  else if (renderedView == ScreenView::MULTI_DASHBOARD) drawMultiDashboard();
  drawBrightnessToast();
}

void refreshCurrentScreen() {
  // Full redraws are reserved for a genuine screen change. Everything else
  // gets a small, deliberate patch. The display has enough drama already.
  const ScreenView view = currentScreenView();
  if (view != renderedView) {
    redraw();
    return;
  }

  if (view == ScreenView::CAMERA_COUNT) {
    tft.fillRect(0, 104, 170, 140, TFT_BLACK);
    drawCountOptions();
  } else if (view == ScreenView::CAMERA_LIST) {
    tft.fillRect(0, 20, 170, 250, TFT_BLACK);
    drawSelectionBody();
  } else if (view == ScreenView::SINGLE_DASHBOARD) {
    const Camera& camera = cameras[0];
    drawSingleRecordState(camera);
    drawSingleTimer(camera);
    drawSingleSummary(camera);
    drawSingleControls();
    drawDashboardFooter();
  } else if (view == ScreenView::MULTI_DASHBOARD) {
    tft.fillRect(0, 28, 170, 228, TFT_BLACK);
    for (uint8_t i = 0; i < targetCameras; ++i) drawCameraRow(i);
    tft.fillRect(0, 260, 170, 24, TFT_BLACK);
    tft.setTextColor(TFT_CYAN, TFT_BLACK);
    tft.drawString(String("MODE: ") + controlModeName() + "  ALL LINKED", 8, 265, 2);
    drawDashboardFooter();
  }
  drawBrightnessToast();
}

void clearBrightnessToast() {
  // The toast lives in deliberately empty space above the button labels, so
  // restoring this small patch is enough.  A full dashboard redraw here makes
  // the display visibly twitch just because a message has politely left.
  tft.fillRoundRect(49, 283, 72, 19, 4, TFT_BLACK);
}

void drawPowerOffCountdown(uint8_t seconds) {
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.setTextDatum(MC_DATUM);
  tft.drawString("POWER OFF", 85, 85, 4);
  tft.drawString(String(seconds), 85, 180, 8);
  tft.setTextDatum(TL_DATUM);
}

void restoreAfterPowerCountdown() {
  // The countdown intentionally owns the whole screen, so restore the actual
  // view in one pass when its hold is cancelled.
  redraw();
  dirty = false;
}

void drawBootAnimation() {
  // A short, deliberately restrained hello. The device has work to do.
  tft.setTextDatum(MC_DATUM);
  for (uint8_t frame = 0; frame < 4; ++frame) {
    tft.fillScreen(TFT_BLACK);
    tft.setTextColor(frame == 3 ? TFT_GREEN : TFT_DARKGREY, TFT_BLACK);
    tft.drawString("ALPHABOOP", 85, 150 - frame * 13, 4);
    delay(110);
  }
  tft.setTextDatum(TL_DATUM);
}

bool playWakeHoldAnimation() {
  // The two-second hold is visible work, not an invisible toll booth. Letters
  // arrive one by one while LEFT remains pressed; releasing it returns to
  // sleep without starting Bluetooth or the dashboard.
  constexpr const char* title = "ALPHABOOP";
  constexpr uint8_t titleLength = 9;
  const uint32_t startedAt = millis();
  uint8_t lettersDrawn = 0;
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.setTextDatum(TL_DATUM);

  while (millis() - startedAt < WAKE_CONFIRM_HOLD_MS) {
    if (digitalRead(ENTER_BUTTON) != LOW) return false;
    uint8_t wanted = 1 + ((millis() - startedAt) * titleLength) / 1650;
    if (wanted > titleLength) wanted = titleLength;
    if (wanted != lettersDrawn) {
      lettersDrawn = wanted;
      tft.drawString(String(title).substring(0, lettersDrawn), 8, 130, 4);
    }
    delay(5);
  }
  return digitalRead(ENTER_BUTTON) == LOW;
}

[[noreturn]] void enterDeepSleep() {
  Serial.println("POWER: entering deep sleep; wake with LEFT button");
  tft.fillScreen(TFT_BLACK);  // This flash is intentional: the device is off.
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, LOW);
  digitalWrite(PERIPHERAL_POWER, LOW);
  delay(30);
  // INPUT_PULLUP belongs to the digital GPIO peripheral and does not remain
  // reliable in deep sleep. GPIO0 then floats and politely wakes us over and
  // over. Keep its RTC pull-up enabled instead; LEFT is active-low.
  rtc_gpio_init(static_cast<gpio_num_t>(ENTER_BUTTON));
  rtc_gpio_set_direction(static_cast<gpio_num_t>(ENTER_BUTTON), RTC_GPIO_MODE_INPUT_ONLY);
  rtc_gpio_pullup_en(static_cast<gpio_num_t>(ENTER_BUTTON));
  rtc_gpio_pulldown_dis(static_cast<gpio_num_t>(ENTER_BUTTON));
  esp_sleep_enable_ext0_wakeup(static_cast<gpio_num_t>(ENTER_BUTTON), 0);
  esp_deep_sleep_start();
  while (true) delay(1000);
}

int cameraIndexForNotify(BLERemoteCharacteristic* characteristic) {
  for (uint8_t i = 0; i < targetCameras; ++i) if (cameras[i].notify == characteristic) return i;
  return -1;
}

void statusNotify(BLERemoteCharacteristic* characteristic, uint8_t* data, size_t length, bool) {
  int index = cameraIndexForNotify(characteristic);
  if (index < 0 || length != 3 || data[0] != 0x02) return;
  Camera& camera = cameras[index];
  Serial.printf("C%d FF02: %02X %02X %02X\n", index + 1, data[0], data[1], data[2]);
  if (data[1] == 0xD5) {
    bool nowRecording = data[2] == 0x20;
    if (nowRecording && !camera.recording) {
      camera.recStarted = millis();
      ++camera.takeCount;
    } else if (!nowRecording && camera.recording) {
      camera.lastTakeSeconds = (millis() - camera.recStarted) / 1000;
      camera.sessionSeconds += camera.lastTakeSeconds;
    }
    camera.recording = nowRecording;
  } else if (data[1] == 0x3F) {
    camera.focusKnown = true;
    camera.focusLocked = data[2] == 0x20;
  } else if (data[1] == 0xA0) {
    camera.shutterActive = data[2] == 0x20;
  }
  dirty = true;
}

void saveCameraSlot(uint8_t index) {
  String key = String("camera") + index;
  preferences.putString(key.c_str(), cameras[index].address);
  preferences.putString((String("name") + index).c_str(), cameras[index].name);
  Serial.printf("BOND: C%d saved %s\n", index + 1, cameras[index].address.c_str());
}

class Security : public BLESecurityCallbacks {
  uint32_t onPassKeyRequest() override { return 123456; }
  void onPassKeyNotify(uint32_t passkey) override { Serial.printf("PAIRING: passkey %06lu\n", passkey); }
  bool onConfirmPIN(uint32_t passkey) override { Serial.printf("PAIRING: confirm %06lu\n", passkey); return true; }
  bool onSecurityRequest() override { Serial.println("PAIRING: security requested"); return true; }
  void onAuthenticationComplete(esp_ble_auth_cmpl_t result) override {
    if (connectingSlot < 0 || connectingSlot >= targetCameras) {
      Serial.printf("PAIRING: completion without a pending slot (%s)\n", result.success ? "OK" : "FAILED");
      return;
    }
    Camera& camera = cameras[connectingSlot];
    camera.pairingFailed = !result.success;
    camera.securityComplete = true;
    camera.securityOK = result.success;
    status = result.success ? String("C") + (connectingSlot + 1) + " PAIRING OK"
                            : "OPEN CAMERA: PAIRING";
    Serial.printf("C%d PAIRING: %s, fail_reason=0x%02X\n", connectingSlot + 1,
                  result.success ? "OK" : "FAILED", result.fail_reason);
    if (result.success) saveCameraSlot(connectingSlot);
    dirty = true;
  }
};

class ClientEvents : public BLEClientCallbacks {
 public:
  explicit ClientEvents(uint8_t slot) : slot_(slot) {}
  void onConnect(BLEClient*) override {
    Camera& camera = cameras[slot_];
    camera.transportConnected = true;
    status = String("C") + (slot_ + 1) + " SECURING...";
    Serial.printf("C%d BLE: transport connected; waiting for security\n", slot_ + 1);
    dirty = true;
  }
  void onDisconnect(BLEClient*) override {
    Camera& camera = cameras[slot_];
    camera.ready = false;
    camera.transportConnected = false;
    camera.securityComplete = false;
    camera.securityOK = false;
    camera.serviceDiscoveryStarted = false;
    camera.command = nullptr;
    camera.notify = nullptr;
    camera.buttonReleasePending = false;
    camera.photoStep = PhotoStep::IDLE;
    if (connectingSlot == slot_) connectingSlot = -1;
    status = camera.pairingFailed ? "OPEN CAMERA: PAIRING" : String("C") + (slot_ + 1) + " DISCONNECTED";
    Serial.printf("C%d BLE: disconnected; pairing_failed=%d\n", slot_ + 1, camera.pairingFailed);
    dirty = true;
  }
 private:
  uint8_t slot_;
};

bool isSonyCameraAdvertisement(const std::string& data) {
  return data.size() >= 3 && (uint8_t)data[0] == 0x2D && (uint8_t)data[1] == 0x01 && (uint8_t)data[2] == 0x03;
}

bool sonyPairingEnabled(const std::string& data) {
  for (size_t i = 0; i + 1 < data.size(); ++i) {
    if ((uint8_t)data[i] == 0x22) return (((uint8_t)data[i + 1] & 0x42) == 0x42);
  }
  return false;
}

class Scanner : public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice advertised) override {
    if (devices.size() >= 32) return;
    String address(advertised.getAddress().toString().c_str());
    String name = advertised.haveName() ? String(advertised.getName().c_str()) : String();
    std::string manufacturer = advertised.haveManufacturerData() ? advertised.getManufacturerData() : std::string();
    bool sonyAdvertisement = isSonyCameraAdvertisement(manufacturer);
    bool isSony = sonyAdvertisement || name.startsWith("ILCE") || name.startsWith("DSC");
    bool pairingReady = sonyAdvertisement && sonyPairingEnabled(manufacturer);
    if (!advertised.haveName() && !sonyAdvertisement) return;
    for (auto& device : devices) {
      if (device.address != address) continue;
      bool changed = device.pairingReady != pairingReady || device.sony != isSony;
      device.name = name.isEmpty() ? device.name : name;
      device.sony = isSony;
      device.pairingReady = pairingReady;
      if (changed) dirty = true;
      return;
    }
    if (name.isEmpty()) name = "SONY CAMERA";
    if (isSony) { devices.insert(devices.begin(), {name, address, true, pairingReady}); selected = 0; }
    else devices.push_back({name, address, false, false});
    Serial.printf("SCAN: %s%s @ %s pairing=%d\n", isSony ? "SONY " : "", name.c_str(), address.c_str(), pairingReady);
    dirty = true;
  }
};

void scanFinished(BLEScanResults) {
  scanInProgress = false;
  lastScan = millis();
  Serial.println("SCAN: complete");
}

void startBackgroundScan() {
  if (scanInProgress || connectingSlot >= 0) return;
  scanInProgress = true;
  if (!BLEDevice::getScan()->start(5, scanFinished, true)) {
    scanInProgress = false;
    status = "SCAN ERROR";
    dirty = true;
  } else Serial.println("SCAN: started (background)");
}

bool discoverSonyService(uint8_t index) {
  Camera& camera = cameras[index];
  if (!camera.client || !camera.transportConnected || !camera.securityOK) return false;
  Serial.printf("C%d GATT: discovering Sony FF00 service\n", index + 1);
  auto service = camera.client->getService(SONY_SERVICE);
  if (!service) {
    status = "SONY SERVICE MISSING";
    dirty = true;
    camera.client->disconnect();
    return false;
  }
  camera.command = service->getCharacteristic(FF01);
  camera.notify = service->getCharacteristic(FF02);
  if (!camera.command || !camera.notify) {
    status = "FF01/FF02 MISSING";
    dirty = true;
    camera.client->disconnect();
    return false;
  }
  camera.notify->registerForNotify(statusNotify);
  camera.ready = true;
  if (connectingSlot == index) connectingSlot = -1;
  status = String("C") + (index + 1) + " ALPHABOOP LINK";
  Serial.printf("C%d SONY: FF01/FF02 ready\n", index + 1);
  dirty = true;
  return true;
}

bool sendSonyCommand(Camera& camera, const char* label, uint8_t code) {
  if (!camera.ready || !camera.command) return false;
  uint8_t payload[] = {0x01, code};
  camera.command->writeValue(payload, sizeof(payload), true);
  Serial.printf("C%s COMMAND: %s => 01 %02X\n", camera.name.c_str(), label, code);
  return true;
}

void sendMomentaryButtonAll(const char* label, uint8_t downCode, uint8_t upCode) {
  for (uint8_t i = 0; i < targetCameras; ++i) {
    Camera& camera = cameras[i];
    if (!sendSonyCommand(camera, label, downCode)) continue;
    camera.pendingReleaseCode = upCode;
    camera.pendingReleaseLabel = label;
    camera.buttonReleasePending = true;
    camera.buttonReleaseAt = millis() + 80;
  }
}

void sendRecordClickAll(const char* label) {
  Serial.printf("REC ALL: %s\n", label);
  sendMomentaryButtonAll("REC BUTTON DOWN", 0x0F, 0x0E);
}

void startPhotoSequenceAll() {
  for (uint8_t i = 0; i < targetCameras; ++i) {
    Camera& camera = cameras[i];
    if (!sendSonyCommand(camera, "PHOTO HALF DOWN", 0x07)) continue;
    camera.photoStep = PhotoStep::FULL_DOWN;
    camera.photoStepAt = millis() + 250;
  }
}

void runSelectedAction() {
  switch (controlMode) {
    case ControlMode::REC: sendRecordClickAll(anyRecording() ? "STOP" : "START"); break;
    case ControlMode::AF_ON: sendMomentaryButtonAll("AF-ON", 0x15, 0x14); break;
    case ControlMode::PHOTO: startPhotoSequenceAll(); break;
    case ControlMode::C1: sendMomentaryButtonAll("C1", 0x21, 0x20); break;
  }
}

void nextControlMode() {
  controlMode = controlMode == ControlMode::REC ? ControlMode::AF_ON :
                controlMode == ControlMode::AF_ON ? ControlMode::PHOTO :
                controlMode == ControlMode::PHOTO ? ControlMode::C1 : ControlMode::REC;
  Serial.printf("MODE: %d\n", (int)controlMode);
  dirty = true;
}

int firstFreeSlot() {
  for (uint8_t i = 0; i < targetCameras; ++i) if (!cameras[i].desired) return i;
  return -1;
}

int slotForAddress(const String& address) {
  for (uint8_t i = 0; i < targetCameras; ++i) if (cameras[i].desired && cameras[i].address == address) return i;
  return -1;
}

int deviceIndexForAddress(const String& address) {
  for (int i = 0; i < (int)devices.size(); ++i) if (devices[i].address == address) return i;
  return -1;
}

void beginManualSelection() {
  // Saved addresses remain in Preferences (and BLE bonds remain in the ESP32),
  // but a fresh boot must never silently choose the first camera. It had its turn.
  for (uint8_t i = 0; i < targetCameras; ++i) {
    Camera& camera = cameras[i];
    camera.desired = false;
    camera.transportConnected = false;
    camera.securityComplete = false;
    camera.securityOK = false;
    camera.serviceDiscoveryStarted = false;
    camera.ready = false;
    camera.pairingFailed = false;
    camera.recording = false;
    camera.focusKnown = false;
    camera.focusLocked = false;
    camera.address = "";
    camera.name = String("CAMERA ") + (i + 1);
  }
  selected = 0;
}

bool connectDeviceToSlot(uint8_t slot, int deviceIndex) {
  if (connectingSlot >= 0 || deviceIndex < 0 || deviceIndex >= (int)devices.size()) return false;
  const Device& device = devices[deviceIndex];
  if (!device.sony) { status = "SELECT SONY CAMERA"; dirty = true; return false; }
  Camera& camera = cameras[slot];
  camera.name = device.name;
  camera.address = device.address;
  camera.desired = true;
  camera.pairingFailed = false;
  camera.securityComplete = false;
  camera.securityOK = false;
  camera.serviceDiscoveryStarted = false;
  status = String("C") + (slot + 1) + " CONNECTING...";
  dirty = true;
  connectingSlot = slot;
  BLEDevice::getScan()->stop();
  scanInProgress = false;
  if (!camera.client) {
    camera.client = BLEDevice::createClient();
    camera.client->setClientCallbacks(new ClientEvents(slot));
  }
  Serial.printf("C%d CONNECT: %s @ %s pairing=%d\n", slot + 1, device.name.c_str(), device.address.c_str(), device.pairingReady);
  BLEAddress address(device.address.c_str());
  if (!camera.client->connect(address)) {
    connectingSlot = -1;
    status = "LINK FAILED";
    dirty = true;
    return false;
  }
  return true;
}

bool connectSelected() {
  if (devices.empty()) return false;
  int slot = slotForAddress(devices[selected].address);
  if (slot < 0) slot = firstFreeSlot();
  if (slot < 0) { status = String(targetCameras) + " CAMERA SLOTS FULL"; dirty = true; return false; }
  return connectDeviceToSlot(slot, selected);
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

void applyBrightness(bool showToast = true) {
  // Exact protocol from LilyGO's factory example.  The driver has 16
  // discrete levels; a low-high transition selects the next one.  When it is
  // off, a high pulse wakes it at level 16 before counting down to the target.
  static uint8_t activeLevel = 0;
  static bool synchronized = false;
  constexpr uint8_t kSteps = 16;
  const uint8_t targetLevel = BACKLIGHT_LEVELS[brightnessIndex];

  pinMode(TFT_BL, OUTPUT);
  // TFT_eSPI starts the display with GPIO38 high.  Explicitly turn the
  // backlight off once so our software level matches the chip's real state.
  if (!synchronized) {
    digitalWrite(TFT_BL, LOW);
    delay(3);
    activeLevel = 0;
    synchronized = true;
  }
  if (activeLevel == 0) {
    digitalWrite(TFT_BL, HIGH);
    activeLevel = kSteps;
    delayMicroseconds(30);
  }

  const uint8_t from = kSteps - activeLevel;
  const uint8_t to = kSteps - targetLevel;
  const uint8_t pulses = (kSteps + to - from) % kSteps;
  for (uint8_t i = 0; i < pulses; ++i) {
    digitalWrite(TFT_BL, LOW);
    digitalWrite(TFT_BL, HIGH);
  }
  activeLevel = targetLevel;

  Serial.printf("DISPLAY: brightness %s (hardware level %u/16)\n",
                BRIGHTNESS_LABELS[brightnessIndex], targetLevel);
  if (showToast) {
    brightnessToastUntil = millis() + 1200;
    if (!powerOffCountdownActive) drawBrightnessToast();
  }
}

void cycleBrightness() {
  brightnessIndex = (brightnessIndex + 1) % (sizeof(BACKLIGHT_LEVELS) / sizeof(BACKLIGHT_LEVELS[0]));
  applyBrightness();
}

void processCameraTimers() {
  for (uint8_t i = 0; i < targetCameras; ++i) {
    Camera& camera = cameras[i];
    if (camera.ready && camera.buttonReleasePending && millis() >= camera.buttonReleaseAt) {
      String label = camera.pendingReleaseLabel + " UP";
      sendSonyCommand(camera, label.c_str(), camera.pendingReleaseCode);
      camera.buttonReleasePending = false;
    }
    if (!camera.ready || camera.photoStep == PhotoStep::IDLE || millis() < camera.photoStepAt) continue;
    if (camera.photoStep == PhotoStep::FULL_DOWN) {
      sendSonyCommand(camera, "PHOTO FULL DOWN", 0x09);
      camera.photoStep = PhotoStep::HALF_UP;
      camera.photoStepAt = millis() + 120;
    } else if (camera.photoStep == PhotoStep::HALF_UP) {
      sendSonyCommand(camera, "PHOTO HALF UP", 0x08);
      camera.photoStep = PhotoStep::FULL_UP;
      camera.photoStepAt = millis() + 80;
    } else {
      sendSonyCommand(camera, "PHOTO FULL UP", 0x06);
      camera.photoStep = PhotoStep::IDLE;
    }
  }
}

void handleSerialCommand() {
  if (!Serial.available()) return;
  String input = Serial.readStringUntil('\n');
  input.trim(); input.toUpperCase();
  if (input == "REC") sendRecordClickAll("SERIAL");
  else if (input == "AF") sendMomentaryButtonAll("AF-ON", 0x15, 0x14);
  else if (input == "PHOTO") startPhotoSequenceAll();
  else if (input == "C1") sendMomentaryButtonAll("C1", 0x21, 0x20);
  else if (input == "MODE") nextControlMode();
  else if (input == "STATUS") {
    for (uint8_t i = 0; i < targetCameras; ++i) Serial.printf("C%d desired=%d ready=%d rec=%d addr=%s\n", i + 1, cameras[i].desired, cameras[i].ready, cameras[i].recording, cameras[i].address.c_str());
  } else Serial.println("SERIAL COMMAND: REC, AF, PHOTO, C1, MODE, STATUS");
}

void setup() {
  Serial.begin(115200);
  Serial.setDebugOutput(true);
  esp_log_level_set("*", ESP_LOG_DEBUG);
  Serial.println("\n=== ALPHABOOP MULTI-CAMERA BOOT (SELECT 1-4) ===");
  const bool wokeFromLeftButton = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0;
  if (wokeFromLeftButton) Serial.println("POWER: left-button wake detected; waiting two seconds before display power");
  // Keep the original namespace so existing camera pairings survive the rename.
  preferences.begin("sony-tally", false);
  // Migrate the first successful single-camera build to C1 automatically.
  for (uint8_t i = 0; i < MAX_CAMERAS; ++i) {
    String key = String("camera") + i;
    cameras[i].address = preferences.getString(key.c_str(), i == 0 ? preferences.getString("camera", "") : "");
    cameras[i].name = preferences.getString((String("name") + i).c_str(), String("CAMERA ") + (i + 1));
    cameras[i].desired = !cameras[i].address.isEmpty();
    if (cameras[i].desired) Serial.printf("BOND: C%d restored %s\n", i + 1, cameras[i].address.c_str());
  }
  // GPIO0 wakes us through the RTC domain. Return it to regular GPIO before
  // the ordinary button debouncer takes over after waking.
  rtc_gpio_deinit(static_cast<gpio_num_t>(ENTER_BUTTON));
  pinMode(ENTER_BUTTON, INPUT_PULLUP); pinMode(NEXT_BUTTON, INPUT_PULLUP);
  pinMode(PERIPHERAL_POWER, OUTPUT);
  digitalWrite(PERIPHERAL_POWER, HIGH);
  tft.init(); tft.setRotation(0);
  // TFT_eSPI's init writes GPIO38 HIGH.  applyBrightness() synchronizes the
  // pulse-controlled backlight driver immediately afterwards. Startup is not
  // a brightness gesture, so it gets no DIM toast.
  applyBrightness(false);
  if (wokeFromLeftButton) {
    if (!playWakeHoldAnimation()) {
      Serial.println("POWER: wake cancelled before two seconds");
      enterDeepSleep();
    }
    Serial.println("POWER: wake confirmed");
  } else drawBootAnimation();
  redraw(); dirty = false;
  BLEDevice::init("Alphaboop");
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
  handleSerialCommand();
  bool nextPressed = pressed(next);
  bool enterPressed = pressed(enter);
  bool nextShortReleased = false;

  // The wake button is held low when deep sleep ends. Wait for both buttons
  // to be released before accepting input, otherwise waking could also fire
  // REC. That would be a surprisingly literal power-on self-test.
  if (!inputsArmed) {
    if (digitalRead(ENTER_BUTTON) == HIGH && digitalRead(NEXT_BUTTON) == HIGH) {
      if (!inputsReleasedAt) inputsReleasedAt = millis();
      if (millis() - inputsReleasedAt >= 40) inputsArmed = true;
    } else {
      inputsReleasedAt = 0;
    }
    delay(5);
    return;
  }

  // RIGHT: tap = NEXT/MODE; 0.7 s = dim; keep holding for the three-second
  // full-screen power countdown. A short action only fires on
  // release, so a hold cannot also change the current mode.
  if (nextPressed) {
    nextHeld = true;
    nextLongHandled = false;
    powerOffCountdownActive = false;
    powerOffSecondsShown = 0;
    nextPressedAt = millis();
  }
  if (nextHeld && !next.stable && !nextLongHandled && millis() - nextPressedAt >= BRIGHTNESS_HOLD_MS) {
    cycleBrightness();
    nextLongHandled = true;
  }
  if (nextHeld && !next.stable && millis() - nextPressedAt >= POWER_COUNTDOWN_START_MS) {
    const uint32_t heldFor = millis() - nextPressedAt;
    if (heldFor >= POWER_OFF_HOLD_MS) enterDeepSleep();
    const uint8_t seconds = 2 - ((heldFor - POWER_COUNTDOWN_START_MS) / 1000);
    if (!powerOffCountdownActive) {
      powerOffCountdownActive = true;
      brightnessToastUntil = 0;
      clearBrightnessToast();
    }
    if (seconds != powerOffSecondsShown) {
      powerOffSecondsShown = seconds;
      drawPowerOffCountdown(seconds);
    }
  }
  if (nextHeld && next.stable) {
    if (!nextLongHandled) nextShortReleased = true;
    if (powerOffCountdownActive) restoreAfterPowerCountdown();
    powerOffCountdownActive = false;
    powerOffSecondsShown = 0;
    nextHeld = false;
  }
  if (powerOffCountdownActive) {
    // Do not let REC-timer refreshes draw over the intentional power screen.
    // The BLE callback continues to receive the truth in the background.
    processCameraTimers();
    delay(5);
    return;
  }
  if (brightnessToastUntil && millis() >= brightnessToastUntil) {
    brightnessToastUntil = 0;
    clearBrightnessToast();
  }

  // Camera count is deliberately chosen on every boot. It lets the same
  // Alphaboop work as a compact one-camera remote or a four-camera master.
  if (uiState == UiState::SELECT_CAMERA_COUNT) {
    if (nextShortReleased) {
      targetCameras = targetCameras == MAX_CAMERAS ? 1 : targetCameras + 1;
      dirty = true;
    }
    if (enterPressed) {
      beginManualSelection();
      uiState = UiState::SELECT_CAMERAS;
      status = String("SELECT CAMERA 1/") + targetCameras;
      dirty = true;
    }
    if (dirty) { refreshCurrentScreen(); dirty = false; }
    delay(5);
    return;
  }

  for (uint8_t i = 0; i < targetCameras; ++i) {
    Camera& camera = cameras[i];
    if (camera.transportConnected && camera.securityComplete && camera.securityOK && !camera.ready && !camera.serviceDiscoveryStarted) {
      camera.serviceDiscoveryStarted = true;
      discoverSonyService(i);
    }
  }
  if (!scanInProgress && connectingSlot < 0 && millis() - lastScan > 1500) startBackgroundScan();

  if (!allCamerasLinked()) {
    if (nextShortReleased && !devices.empty()) { selected = (selected + 1) % devices.size(); dirty = true; }
    if (enterPressed) connectSelected();
  } else {
    if (nextShortReleased) nextControlMode();
    if (enterPressed) {
      if (controlMode == ControlMode::REC) {
        enterHeld = true; enterLongHandled = false; enterPressedAt = millis();
      } else runSelectedAction();
    }
    if (controlMode == ControlMode::REC && enterHeld && !enter.stable && !enterLongHandled && millis() - enterPressedAt >= STOP_HOLD_MS) {
      if (anyRecording()) sendRecordClickAll("STOP");
      enterLongHandled = true;
    }
    if (enterHeld && enter.stable) {
      if (controlMode == ControlMode::REC && !enterLongHandled && !anyRecording()) sendRecordClickAll("START");
      enterHeld = false;
    }
  }
  processCameraTimers();
  if (anyRecording() && millis() - lastTimer > 1000) {
    lastTimer = millis();
    refreshRecordingDisplay();
  }
  if (dirty) { refreshCurrentScreen(); dirty = false; }
  delay(5);
}
