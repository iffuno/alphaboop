#include <Arduino.h>
#include <BLEDevice.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#include <driver/rtc_io.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <string>
#include <vector>

constexpr int SELECT_BUTTON = 0;  // physical left: next/mode, hold for dim/power
constexpr int ACTION_BUTTON = 14; // physical right: select/run, hold to stop REC
constexpr int PERIPHERAL_POWER = 15; // required to power LCD/peripherals from battery
constexpr int SINGLE_LEFT = 6;
constexpr uint8_t MAX_CAMERAS = 4;
constexpr uint32_t STOP_HOLD_MS = 700;
constexpr uint32_t BRIGHTNESS_HOLD_MS = 500;
constexpr uint32_t POWER_COUNTDOWN_START_MS = 1500;
constexpr uint32_t POWER_OFF_HOLD_MS = 3500;
constexpr uint32_t WAKE_CONFIRM_HOLD_MS = 2000;
constexpr uint32_t RECONNECT_COOLDOWN_MS = 5000;
constexpr uint32_t STATUS_READ_INTERVAL_MS = 5000;
// The T-Display-S3's backlight driver is not PWM: it changes between its
// sixteen hardware levels by counting rising edges on GPIO38. This mirrors
// LilyGO's factory firmware. An ordinary PWM signal occasionally lands on a
// plausible-but-wrong level, which is not a feature.
constexpr uint8_t BACKLIGHT_LEVELS[] = {16, 8, 1}; // max, half, hardware minimum
constexpr const char* BRIGHTNESS_LABELS[] = {"100%", "50%", "MIN"};

const BLEUUID SONY_SERVICE("8000FF00-FF00-FFFF-FFFF-FFFFFFFFFFFF");
const BLEUUID FF01((uint16_t)0xFF01), FF02((uint16_t)0xFF02);

enum class ControlMode { REC, TARGETS, AF_ON, PHOTO, C1 };
enum class PhotoStep { IDLE, FULL_DOWN, HALF_UP, FULL_UP };
enum class UiState { SELECT_CAMERA_COUNT, SELECT_CAMERAS, TARGET_EDITOR, DASHBOARD };
enum class ScreenView { NONE, CAMERA_COUNT, CAMERA_LIST, TARGET_EDITOR, SINGLE_DASHBOARD, MULTI_DASHBOARD };

struct Device {
  String name;
  String address;
  bool sony;
  bool pairingReady;
  uint32_t lastSeen;
  Device(const String& deviceName, const String& deviceAddress, bool isSony, bool isPairingReady)
      : name(deviceName), address(deviceAddress), sony(isSony), pairingReady(isPairingReady), lastSeen(millis()) {}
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
  bool armed = true;
  bool transportConnected = false;
  bool securityComplete = false;
  bool securityOK = false;
  bool serviceDiscoveryStarted = false;
  bool ready = false;
  bool pairingFailed = false;
  bool recording = false;
  bool recordingKnown = false;
  bool recTimerApproximate = false;
  bool notifyReadable = false;
  bool focusKnown = false;
  bool focusLocked = false;
  bool shutterActive = false;
  uint32_t recStarted = 0;
  uint32_t takeCount = 0;
  uint32_t lastTakeSeconds = 0;
  uint32_t sessionSeconds = 0;
  uint32_t lastReconnectAttempt = 0;
  uint32_t lastStatusRead = 0;
  uint32_t lastRecordCommandAt = 0;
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
bool actionHeld = false, actionLongHandled = false;
uint32_t actionPressedAt = 0;
bool selectHeld = false, selectLongHandled = false;
uint32_t selectPressedAt = 0;
bool powerOffCountdownActive = false;
uint8_t powerOffSecondsShown = 0;
bool inputsArmed = false;
uint32_t inputsReleasedAt = 0;
uint8_t brightnessIndex = 0;
uint32_t brightnessToastUntil = 0;
uint8_t targetEditorCursor = 0;
uint8_t statusReadCursor = 0;

struct Key { int pin; bool raw, stable; uint32_t changed; };
Key selectKey{SELECT_BUTTON, true, true, 0}, actionKey{ACTION_BUTTON, true, true, 0};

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
  for (uint8_t i = 0; i < targetCameras; ++i) {
    if (cameras[i].ready && cameras[i].recordingKnown && cameras[i].recording) return true;
  }
  return false;
}

bool anyArmedRecording() {
  for (uint8_t i = 0; i < targetCameras; ++i) {
    if (cameras[i].armed && cameras[i].ready && cameras[i].recordingKnown && cameras[i].recording) return true;
  }
  return false;
}

uint8_t armedCameraCount() {
  uint8_t result = 0;
  for (uint8_t i = 0; i < targetCameras; ++i) if (cameras[i].armed) ++result;
  return result;
}

const char* controlModeName() {
  switch (controlMode) {
    case ControlMode::REC: return "REC";
    case ControlMode::TARGETS: return "TARGETS";
    case ControlMode::AF_ON: return "AF-ON";
    case ControlMode::PHOTO: return "PHOTO";
    case ControlMode::C1: return "C1";
  }
  return "?";
}

const char* actionButtonLabel() {
  if (controlMode == ControlMode::REC) {
    if (!armedCameraCount()) return "NO TARGETS";
    return anyArmedRecording() ? "HOLD STOP" : targetCameras == 1 ? "REC" : "REC ARMED";
  }
  if (controlMode == ControlMode::TARGETS) return "EDIT";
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
  tft.drawString("NEXT", 5, 313, 2);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextDatum(BR_DATUM);
  tft.drawString("SELECT", 165, 313, 2);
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
  tft.drawString("NEXT", 5, 313, 2);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextDatum(BR_DATUM);
  tft.drawString("CONNECT", 165, 313, 2);
  tft.setTextDatum(TL_DATUM);
}

void drawTargetEditor() {
  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.drawString("COMMAND TARGETS", 7, 9, 2);
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.drawString("CONNECTED OR NOT", 7, 29, 2);

  for (uint8_t i = 0; i < targetCameras; ++i) {
    const Camera& camera = cameras[i];
    const int y = 59 + i * 42;
    const bool cursor = targetEditorCursor == i;
    const uint16_t stateColor = camera.ready ? TFT_WHITE : TFT_DARKGREY;
    tft.drawRoundRect(4, y, 162, 35, 5, cursor ? TFT_GREEN : TFT_DARKGREY);
    tft.setTextColor(cursor ? TFT_GREEN : TFT_LIGHTGREY, TFT_BLACK);
    tft.drawString(cursor ? ">" : " ", 9, y + 9, 2);
    tft.setTextColor(camera.armed ? TFT_ORANGE : TFT_DARKGREY, TFT_BLACK);
    tft.drawString(camera.armed ? "ON" : "OFF", 24, y + 9, 2);
    tft.setTextColor(stateColor, TFT_BLACK);
    tft.drawString(String("C") + (i + 1), 54, y + 9, 2);
    tft.setTextDatum(TR_DATUM);
    tft.drawString(compactName(camera.name, 12), 158, y + 9, 2);
    tft.setTextDatum(TL_DATUM);
  }

  const int doneY = 59 + targetCameras * 42 + 5;
  const bool doneSelected = targetEditorCursor == targetCameras;
  tft.setTextColor(doneSelected ? TFT_GREEN : TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString(doneSelected ? "> DONE" : "  DONE", 9, doneY, 4);
  tft.setTextColor(TFT_ORANGE, TFT_BLACK);
  tft.setTextDatum(BL_DATUM);
  tft.drawString("NEXT", 5, 313, 2);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextDatum(BR_DATUM);
  tft.drawString(doneSelected ? "DONE" : "TOGGLE", 165, 313, 2);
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
  uint16_t border = camera.recording ? TFT_RED : camera.armed ? TFT_ORANGE : TFT_DARKGREY;
  tft.drawRoundRect(3, y, 164, height, 6, border);
  tft.fillRect(9, y + 8, 5, 5, camera.armed ? TFT_ORANGE : TFT_DARKGREY);
  tft.setTextColor(color, TFT_BLACK);
  tft.drawString(String("C") + (index + 1), 18, y + 7, 2);
  tft.setTextColor(color, TFT_BLACK);
  tft.setTextDatum(TR_DATUM);
  tft.drawString(compactName(cameraName(camera), targetCameras == 2 ? 19 : 16), 159, y + 7, 2);
  tft.setTextDatum(MC_DATUM);
  if (!camera.ready) {
    tft.drawString("DISCONNECTED", 85, y + (height / 2) + 8, 2);
  } else if (!camera.recordingKnown) {
    tft.drawString("REC STATUS ?", 85, y + (height / 2) + 8, 2);
  } else {
    tft.drawString(String(camera.recTimerApproximate && camera.recording ? "~" : "") + timer,
                   85, y + (height / 2) + 8, timerFont);
  }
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
  if (!camera.ready) {
    tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    tft.drawString("OFFLINE", SINGLE_LEFT, 105, 4);
  } else if (!camera.recordingKnown) {
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.drawString("REC ?", SINGLE_LEFT, 105, 4);
  } else tft.drawString(timer, SINGLE_LEFT, 96, 7);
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
  if (camera.recTimerApproximate) {
    tft.setTextColor(TFT_ORANGE, TFT_BLACK);
    tft.setTextDatum(MR_DATUM);
    tft.drawString("FROM LINK", 165, 68, 2);
  }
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
  tft.drawString("MODE", 5, 313, 2);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextDatum(BR_DATUM);
  tft.drawString(actionButtonLabel(), 165, 313, 2);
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
  tft.drawString(String("MODE: ") + controlModeName() + "  " + armedCameraCount() + " ARMED", 8, 265, 2);
  drawDashboardFooter();
}

void refreshRecordingDisplay() {
  // Called once a second only while at least one camera records. Do not call
  // redraw(): that clears the entire TFT and produces a visible flash.
  if (uiState != UiState::DASHBOARD) return;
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
  if (uiState == UiState::SELECT_CAMERAS) return ScreenView::CAMERA_LIST;
  if (uiState == UiState::TARGET_EDITOR) return ScreenView::TARGET_EDITOR;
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
  else if (renderedView == ScreenView::TARGET_EDITOR) drawTargetEditor();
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
  } else if (view == ScreenView::TARGET_EDITOR) {
    tft.fillRect(0, 50, 170, 250, TFT_BLACK);
    drawTargetEditor();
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
    tft.drawString(String("MODE: ") + controlModeName() + "  " + armedCameraCount() + " ARMED", 8, 265, 2);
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

bool playStartupAnimation(bool requireLeftHold) {
  // Cold boot and wake get the same small 8-bit production. Rendering into a
  // sprite keeps the TFT from showing the black clear between frames.
  TFT_eSprite frame(&tft);
  frame.setColorDepth(8);
  if (!frame.createSprite(170, 320)) {
    Serial.println("DISPLAY: startup sprite allocation failed");
    return !requireLeftHold || digitalRead(SELECT_BUTTON) == LOW;
  }

  constexpr uint8_t starX[] = {8, 27, 49, 73, 97, 121, 148, 161, 18, 62, 112, 139};
  constexpr uint8_t starY[] = {18, 61, 107, 34, 82, 15, 119, 52, 151, 137, 174, 202};
  constexpr uint8_t frames = 40;
  constexpr uint16_t frameMs = WAKE_CONFIRM_HOLD_MS / frames;

  for (uint8_t f = 0; f < frames; ++f) {
    if (requireLeftHold && digitalRead(SELECT_BUTTON) != LOW) {
      frame.deleteSprite();
      return false;
    }
    frame.fillSprite(TFT_BLACK);

    // A sparse star field, because even boot screens need somewhere to work.
    for (uint8_t i = 0; i < sizeof(starX); ++i) {
      const int y = (starY[i] + f * (1 + i % 3) * 2) % 250;
      const uint16_t color = (i + f) % 5 == 0 ? TFT_ORANGE :
                             (i + f) % 2 == 0 ? TFT_CYAN : TFT_DARKGREY;
      frame.fillRect(starX[i], y, (i % 4 == 0) ? 3 : 2, (i % 4 == 0) ? 3 : 2, color);
    }

    if (f < 28) {
      const int assembled = min((int)f, 14);
      const int left = 27 + (14 - assembled) * 3;
      const int right = 143 - (14 - assembled) * 3;
      if (left < right) {
        frame.drawRoundRect(left, 112, right - left, 73, 4, TFT_LIGHTGREY);
        frame.fillRect(left + 10, 101, min(43, max(0, assembled * 4)), 12, TFT_LIGHTGREY);
        frame.fillRect(right - 24, 103, min(16, max(0, assembled * 2)), 8, TFT_ORANGE);
      }
      if (f >= 7) {
        const int radius = min(29, 5 + (f - 7) * 2);
        frame.drawCircle(85, 149, radius, TFT_CYAN);
        if (radius > 12) frame.drawCircle(85, 149, radius - 9, TFT_LIGHTGREY);
      }
      if (f >= 18) {
        const int pulse = 7 + abs(22 - f) * 3;
        frame.drawCircle(85, 149, min(pulse, 36), TFT_ORANGE);
        frame.fillCircle(85, 149, 4, TFT_ORANGE);
      }
      frame.setTextDatum(MC_DATUM);
      frame.setTextColor(TFT_DARKGREY, TFT_BLACK);
      frame.drawString("INITIALISING REALITY", 85, 234, 2);
    } else {
      const uint8_t reveal = min((int)9, 1 + (f - 28));
      frame.setTextDatum(MC_DATUM);
      frame.setTextColor(TFT_WHITE, TFT_BLACK);
      frame.drawString(String("ALPHABOOP").substring(0, reveal), 85, 138, 4);
      frame.setTextColor(TFT_ORANGE, TFT_BLACK);
      if (f >= 34) frame.drawString("by @iffun", 85, 172, 2);
      frame.drawFastHLine(35, 199, min(100, (f - 28) * 10), TFT_GREEN);
    }

    frame.pushSprite(0, 0);
    delay(frameMs);
  }
  frame.deleteSprite();
  tft.setTextDatum(TL_DATUM);
  return !requireLeftHold || digitalRead(SELECT_BUTTON) == LOW;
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
  rtc_gpio_init(static_cast<gpio_num_t>(SELECT_BUTTON));
  rtc_gpio_set_direction(static_cast<gpio_num_t>(SELECT_BUTTON), RTC_GPIO_MODE_INPUT_ONLY);
  rtc_gpio_pullup_en(static_cast<gpio_num_t>(SELECT_BUTTON));
  rtc_gpio_pulldown_dis(static_cast<gpio_num_t>(SELECT_BUTTON));
  esp_sleep_enable_ext0_wakeup(static_cast<gpio_num_t>(SELECT_BUTTON), 0);
  esp_deep_sleep_start();
  while (true) delay(1000);
}

int cameraIndexForNotify(BLERemoteCharacteristic* characteristic) {
  for (uint8_t i = 0; i < targetCameras; ++i) if (cameras[i].notify == characteristic) return i;
  return -1;
}

void applyStatusPacket(uint8_t index, const uint8_t* data, size_t length, const char* source) {
  if (index >= targetCameras || length != 3 || data[0] != 0x02) return;
  Camera& camera = cameras[index];
  Serial.printf("C%d FF02 %s: %02X %02X %02X\n", index + 1, source, data[0], data[1], data[2]);
  if (data[1] == 0xD5) {
    const bool nowRecording = data[2] == 0x20;
    const bool wasKnown = camera.recordingKnown;
    const bool wasRecording = camera.recording;
    if (nowRecording && (!wasKnown || !wasRecording)) {
      camera.recStarted = millis();
      camera.recTimerApproximate = !camera.lastRecordCommandAt ||
                                   millis() - camera.lastRecordCommandAt > 3000;
      ++camera.takeCount;
    } else if (!nowRecording && wasKnown && wasRecording) {
      camera.lastTakeSeconds = (millis() - camera.recStarted) / 1000;
      camera.sessionSeconds += camera.lastTakeSeconds;
      camera.recTimerApproximate = false;
    }
    camera.recording = nowRecording;
    camera.recordingKnown = true;
  } else if (data[1] == 0x3F) {
    camera.focusKnown = true;
    camera.focusLocked = data[2] == 0x20;
  } else if (data[1] == 0xA0) {
    camera.shutterActive = data[2] == 0x20;
  }
  dirty = true;
}

void statusNotify(BLERemoteCharacteristic* characteristic, uint8_t* data, size_t length, bool) {
  const int index = cameraIndexForNotify(characteristic);
  if (index < 0) return;
  applyStatusPacket(index, data, length, "NOTIFY");
}

bool readCameraStatus(uint8_t index, const char* source) {
  Camera& camera = cameras[index];
  if (!camera.ready || !camera.notify || !camera.notifyReadable) return false;
  camera.lastStatusRead = millis();
  const std::string value = camera.notify->readValue();
  if (value.size() != 3) {
    Serial.printf("C%d FF02 %s: read returned %u bytes\n", index + 1, source, (unsigned)value.size());
    return false;
  }
  applyStatusPacket(index, reinterpret_cast<const uint8_t*>(value.data()), value.size(), source);
  return true;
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
    camera.notifyReadable = false;
    camera.recording = false;
    camera.recordingKnown = false;
    camera.recTimerApproximate = false;
    camera.lastReconnectAttempt = millis();
    camera.focusKnown = false;
    camera.focusLocked = false;
    camera.shutterActive = false;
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
      device.lastSeen = millis();
      if (changed) dirty = true;
      return;
    }
    if (devices.size() >= 32) return;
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
  camera.recordingKnown = false;
  camera.notifyReadable = camera.notify->canRead();
  camera.ready = true;
  camera.notify->registerForNotify(statusNotify);
  if (connectingSlot == index) connectingSlot = -1;
  status = String("C") + (index + 1) + " ALPHABOOP LINK";
  Serial.printf("C%d SONY: FF01/FF02 ready; FF02 read=%d notify=%d\n", index + 1,
                camera.notifyReadable, camera.notify->canNotify());
  if (camera.notifyReadable) readCameraStatus(index, "INITIAL READ");
  else Serial.printf("C%d FF02: notify-only; waiting for camera truth\n", index + 1);
  if (uiState == UiState::SELECT_CAMERAS && allCamerasLinked()) {
    uiState = UiState::DASHBOARD;
    controlMode = ControlMode::REC;
    Serial.println("UI: initial camera set ready; dashboard locked in");
  }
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

void sendMomentaryButtonArmed(const char* label, uint8_t downCode, uint8_t upCode) {
  for (uint8_t i = 0; i < targetCameras; ++i) {
    Camera& camera = cameras[i];
    if (!camera.armed) continue;
    if (!sendSonyCommand(camera, label, downCode)) continue;
    camera.pendingReleaseCode = upCode;
    camera.pendingReleaseLabel = label;
    camera.buttonReleasePending = true;
    camera.buttonReleaseAt = millis() + 80;
  }
}

void sendRecordClickArmed(bool start, const char* label) {
  uint8_t sent = 0;
  Serial.printf("REC ARMED: %s\n", label);
  for (uint8_t i = 0; i < targetCameras; ++i) {
    Camera& camera = cameras[i];
    if (!camera.armed || !camera.ready) continue;
    const bool eligible = start ? (!camera.recordingKnown || !camera.recording)
                                : (camera.recordingKnown && camera.recording);
    if (!eligible || !sendSonyCommand(camera, "REC BUTTON DOWN", 0x0F)) continue;
    camera.lastRecordCommandAt = millis();
    camera.pendingReleaseCode = 0x0E;
    camera.pendingReleaseLabel = "REC BUTTON";
    camera.buttonReleasePending = true;
    camera.buttonReleaseAt = millis() + 80;
    ++sent;
  }
  if (!sent) {
    status = !armedCameraCount() ? "NO TARGETS" : start ? "NO CAMERA TO START" : "NO CAMERA TO STOP";
    Serial.printf("REC ARMED: nothing sent (%s)\n", status.c_str());
    dirty = true;
  }
}

void startPhotoSequenceArmed() {
  for (uint8_t i = 0; i < targetCameras; ++i) {
    Camera& camera = cameras[i];
    if (!camera.armed) continue;
    if (!sendSonyCommand(camera, "PHOTO HALF DOWN", 0x07)) continue;
    camera.photoStep = PhotoStep::FULL_DOWN;
    camera.photoStepAt = millis() + 250;
  }
}

void runSelectedAction() {
  switch (controlMode) {
    case ControlMode::REC: sendRecordClickArmed(false, "STOP"); break;
    case ControlMode::TARGETS:
      uiState = UiState::TARGET_EDITOR;
      targetEditorCursor = 0;
      dirty = true;
      break;
    case ControlMode::AF_ON: sendMomentaryButtonArmed("AF-ON", 0x15, 0x14); break;
    case ControlMode::PHOTO: startPhotoSequenceArmed(); break;
    case ControlMode::C1: sendMomentaryButtonArmed("C1", 0x21, 0x20); break;
  }
}

void nextControlMode() {
  controlMode = controlMode == ControlMode::REC ? (targetCameras > 1 ? ControlMode::TARGETS : ControlMode::AF_ON) :
                controlMode == ControlMode::TARGETS ? ControlMode::AF_ON :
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
    camera.armed = true;
    camera.transportConnected = false;
    camera.securityComplete = false;
    camera.securityOK = false;
    camera.serviceDiscoveryStarted = false;
    camera.ready = false;
    camera.pairingFailed = false;
    camera.recording = false;
    camera.recordingKnown = false;
    camera.recTimerApproximate = false;
    camera.notifyReadable = false;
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
  camera.lastReconnectAttempt = millis();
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
    camera.transportConnected = false;
    status = "LINK FAILED";
    dirty = true;
    return false;
  }
  return true;
}

bool connectSelected() {
  if (devices.empty()) return false;
  int slot = slotForAddress(devices[selected].address);
  if (slot >= 0 && (cameras[slot].ready || cameras[slot].transportConnected)) {
    status = String("ALREADY C") + (slot + 1);
    Serial.printf("CONNECT: %s already occupies C%d\n", devices[selected].address.c_str(), slot + 1);
    dirty = true;
    return false;
  }
  if (slot < 0) slot = firstFreeSlot();
  if (slot < 0) { status = String(targetCameras) + " CAMERA SLOTS FULL"; dirty = true; return false; }
  return connectDeviceToSlot(slot, selected);
}

void attemptNextReconnect() {
  if ((uiState != UiState::DASHBOARD && uiState != UiState::TARGET_EDITOR) || connectingSlot >= 0) return;
  for (uint8_t i = 0; i < targetCameras; ++i) {
    Camera& camera = cameras[i];
    if (!camera.desired || camera.ready || camera.transportConnected) continue;
    if (millis() - camera.lastReconnectAttempt < RECONNECT_COOLDOWN_MS) continue;
    const int deviceIndex = deviceIndexForAddress(camera.address);
    if (deviceIndex < 0) continue;
    if (millis() - devices[deviceIndex].lastSeen > 3000) continue;
    Serial.printf("C%d RECONNECT: camera advertisement returned\n", i + 1);
    connectDeviceToSlot(i, deviceIndex);
    return;
  }
}

void pollOneReadableStatus() {
  if (uiState != UiState::DASHBOARD && uiState != UiState::TARGET_EDITOR) return;
  for (uint8_t checked = 0; checked < targetCameras; ++checked) {
    const uint8_t index = (statusReadCursor + checked) % targetCameras;
    Camera& camera = cameras[index];
    if (!camera.ready || !camera.notifyReadable ||
        millis() - camera.lastStatusRead < STATUS_READ_INTERVAL_MS) continue;
    statusReadCursor = (index + 1) % targetCameras;
    readCameraStatus(index, "POLL");
    return;
  }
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
  if (input == "REC") sendRecordClickArmed(!anyArmedRecording(), "SERIAL");
  else if (input == "AF") sendMomentaryButtonArmed("AF-ON", 0x15, 0x14);
  else if (input == "PHOTO") startPhotoSequenceArmed();
  else if (input == "C1") sendMomentaryButtonArmed("C1", 0x21, 0x20);
  else if (input == "MODE") nextControlMode();
  else if (input == "STATUS") {
    for (uint8_t i = 0; i < targetCameras; ++i) {
      Serial.printf("C%d desired=%d armed=%d ready=%d rec_known=%d rec=%d addr=%s\n",
                    i + 1, cameras[i].desired, cameras[i].armed, cameras[i].ready,
                    cameras[i].recordingKnown, cameras[i].recording, cameras[i].address.c_str());
    }
  } else Serial.println("SERIAL COMMAND: REC, AF, PHOTO, C1, MODE, STATUS");
}

void setup() {
  Serial.begin(115200);
  Serial.setDebugOutput(true);
  esp_log_level_set("*", ESP_LOG_DEBUG);
  Serial.println("\n=== ALPHABOOP MULTI-CAMERA BOOT (SELECT 1-4) ===");
  const bool wokeFromLeftButton = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0;
  if (wokeFromLeftButton) Serial.println("POWER: left-button wake detected; running two-second confirmation animation");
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
  rtc_gpio_deinit(static_cast<gpio_num_t>(SELECT_BUTTON));
  pinMode(SELECT_BUTTON, INPUT_PULLUP); pinMode(ACTION_BUTTON, INPUT_PULLUP);
  pinMode(PERIPHERAL_POWER, OUTPUT);
  digitalWrite(PERIPHERAL_POWER, HIGH);
  tft.init(); tft.setRotation(0);
  // TFT_eSPI's init writes GPIO38 HIGH.  applyBrightness() synchronizes the
  // pulse-controlled backlight driver immediately afterwards. Startup is not
  // a brightness gesture, so it gets no DIM toast.
  applyBrightness(false);
  if (wokeFromLeftButton) {
    if (!playStartupAnimation(true)) {
      Serial.println("POWER: wake cancelled before two seconds");
      enterDeepSleep();
    }
    Serial.println("POWER: wake confirmed");
  } else {
    playStartupAnimation(false);
  }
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
  const bool selectPressed = pressed(selectKey);
  const bool actionPressed = pressed(actionKey);
  bool selectShortReleased = false;
  bool actionShortReleased = false;

  // The wake button is held low when deep sleep ends. Wait for both buttons
  // to be released before accepting input, otherwise waking could also fire
  // REC. That would be a surprisingly literal power-on self-test.
  if (!inputsArmed) {
    if (digitalRead(SELECT_BUTTON) == HIGH && digitalRead(ACTION_BUTTON) == HIGH) {
      if (!inputsReleasedAt) inputsReleasedAt = millis();
      if (millis() - inputsReleasedAt >= 40) inputsArmed = true;
    } else {
      inputsReleasedAt = 0;
    }
    delay(5);
    return;
  }

  // LEFT owns navigation and the display/power gesture. A short navigation
  // event fires only on release, so a hold cannot also change a selection.
  if (selectPressed) {
    selectHeld = true;
    selectLongHandled = false;
    powerOffCountdownActive = false;
    powerOffSecondsShown = 0;
    selectPressedAt = millis();
  }
  if (selectHeld && !selectKey.stable && !selectLongHandled &&
      millis() - selectPressedAt >= BRIGHTNESS_HOLD_MS) {
    cycleBrightness();
    selectLongHandled = true;
  }
  if (selectHeld && !selectKey.stable && millis() - selectPressedAt >= POWER_COUNTDOWN_START_MS) {
    const uint32_t heldFor = millis() - selectPressedAt;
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
  if (selectHeld && selectKey.stable) {
    if (!selectLongHandled) selectShortReleased = true;
    if (powerOffCountdownActive) restoreAfterPowerCountdown();
    powerOffCountdownActive = false;
    powerOffSecondsShown = 0;
    selectHeld = false;
  }

  // RIGHT owns confirmation and camera actions. REC uses the duration; other
  // actions are deliberately dispatched on release.
  if (actionPressed) {
    actionHeld = true;
    actionLongHandled = false;
    actionPressedAt = millis();
  }
  if (actionHeld && actionKey.stable) {
    if (!actionLongHandled) actionShortReleased = true;
    actionHeld = false;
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
    if (selectShortReleased) {
      targetCameras = targetCameras == MAX_CAMERAS ? 1 : targetCameras + 1;
      dirty = true;
    }
    if (actionShortReleased) {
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
  attemptNextReconnect();
  pollOneReadableStatus();

  if (uiState == UiState::SELECT_CAMERAS) {
    if (selectShortReleased && !devices.empty()) {
      selected = (selected + 1) % devices.size();
      dirty = true;
    }
    if (actionShortReleased) connectSelected();
  } else if (uiState == UiState::TARGET_EDITOR) {
    if (selectShortReleased) {
      targetEditorCursor = (targetEditorCursor + 1) % (targetCameras + 1);
      dirty = true;
    }
    if (actionShortReleased) {
      if (targetEditorCursor < targetCameras) {
        Camera& camera = cameras[targetEditorCursor];
        camera.armed = !camera.armed;
        status = String("C") + (targetEditorCursor + 1) + (camera.armed ? " ARMED" : " MUTED");
        Serial.printf("TARGETS: C%d %s\n", targetEditorCursor + 1, camera.armed ? "ARMED" : "MUTED");
      } else {
        uiState = UiState::DASHBOARD;
        controlMode = ControlMode::REC;
        Serial.printf("TARGETS: done; %u/%u armed\n", armedCameraCount(), targetCameras);
      }
      dirty = true;
    }
  } else if (uiState == UiState::DASHBOARD) {
    if (selectShortReleased) nextControlMode();
    if (controlMode == ControlMode::REC && actionHeld && !actionKey.stable &&
        !actionLongHandled && millis() - actionPressedAt >= STOP_HOLD_MS) {
      sendRecordClickArmed(false, "HOLD STOP");
      actionLongHandled = true;
    }
    if (actionShortReleased) {
      if (controlMode == ControlMode::REC) sendRecordClickArmed(true, "TAP START");
      else runSelectedAction();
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
