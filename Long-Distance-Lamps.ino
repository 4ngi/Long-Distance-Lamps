#include <Arduino.h>
#include <string.h>
#include "src/TouchModule.h"
#include "src/WifiModule.h"
#include "src/MqttModule.h"
#include "src/LampModule.h"

constexpr uint8_t LOCAL_LED_PIN = 2;
constexpr uint8_t REMOTE_LED_PIN = 19;
constexpr uint32_t HEARTBEAT_MS = 10000;
constexpr uint32_t REMOTE_TIMEOUT_MS = 30000;
constexpr uint32_t CLAIM_INTERVAL_MS = 5000;
constexpr uint32_t DISCOVERY_WAIT_MS = 6000;
TouchModule touchPower, touchBrightness, touchTemperature;
bool remoteOn = false;
uint32_t lastRemoteOnMs = 0, lastClaimMs = 0, lastHeartbeatMs = 0;
String lastClaimMac;
bool statePublished = false, publishedOn = false, heartbeatReadPending = false;
uint32_t processedConfirmation = 0;
uint8_t ledBlinkSteps = 0;
uint32_t lastLedStep = 0;

bool sendMessage(const char* message) {
  return Wifi_isConnected() && Mqtt_SendMessage(message);
}

void updateLed() {
  if (ledBlinkSteps && static_cast<uint32_t>(millis() - lastLedStep) >= 150) {
    --ledBlinkSteps;
    lastLedStep = millis();
  }
  digitalWrite(REMOTE_LED_PIN, (ledBlinkSteps % 2) ? !remoteOn : remoteOn);

  // Mantieni acceso il LED tra gli heartbeat, fino alla scadenza dell'ultimo ON.
  const bool localOnPublished = statePublished && publishedOn &&
    Wifi_isConnected() && Mqtt_isConnected() &&
    static_cast<uint32_t>(millis() - lastHeartbeatMs) < REMOTE_TIMEOUT_MS;
  digitalWrite(LOCAL_LED_PIN, localOnPublished ? HIGH : LOW);
}

void onRemoteMessage(const char* text) {
  if (!text) return;
  if (strncmp(text, "CLAIM:", 6) == 0) {
    Lamp_AddClaim(String(text + 6), millis());
  } else if (strcmp(text, "ON") == 0) {
    if (!remoteOn) Lamp_ShowChangeOfState();
    remoteOn = true;
    lastRemoteOnMs = millis();
  } else if (strcmp(text, "OFF") == 0) {
    if (remoteOn) Lamp_ShowChangeOfState();
    remoteOn = false;
  } else if (strcmp(text, "PULSE") == 0) {
    Lamp_Pulse(0, false); // Il LED segnala solo errori degli input locali.
  }
}

void updateClaim() {
  if (!Mqtt_isConnected()) { lastClaimMac = ""; return; }
  const String mac = Lamp_GetAssignedMac();
  if (mac.isEmpty()) return;
  if (mac != lastClaimMac || static_cast<uint32_t>(millis() - lastClaimMs) >= CLAIM_INTERVAL_MS) {
    const String message = String("CLAIM:") + mac;
    if (Mqtt_SendMessage(message.c_str())) {
      lastClaimMac = mac;
      lastClaimMs = millis();
    }
  }
}

void updateMqttState() {
  if (!Mqtt_isConnected()) {
    statePublished = false;
    heartbeatReadPending = false;
    return;
  }
  // Un ON nasce solo da una NUOVA lettura riuscita, mai da un ACK o dal desiderato.
  const uint32_t version = Lamp_ConfirmationVersion();
  if (version != processedConfirmation && Lamp_CanPublishState()) {
    const bool on = Lamp_isOn();
    if (!statePublished || on != publishedOn ||
        (on && static_cast<uint32_t>(millis() - lastHeartbeatMs) >= HEARTBEAT_MS)) {
      if (!sendMessage(on ? "ON" : "OFF")) return;
      publishedOn = on;
      statePublished = true;
      lastHeartbeatMs = millis();
    }
    processedConfirmation = version;
    heartbeatReadPending = false;
  }
  // Prima dell'heartbeat verifica di nuovo la lampadina con getPilot.
  if (Lamp_isConnected() && !Lamp_HasPendingChanges() && !heartbeatReadPending &&
      (!statePublished || (publishedOn &&
       static_cast<uint32_t>(millis() - lastHeartbeatMs) >= HEARTBEAT_MS))) {
    if (Lamp_ReadState() == 0) heartbeatReadPending = true;
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(LOCAL_LED_PIN, OUTPUT);
  digitalWrite(LOCAL_LED_PIN, LOW);
  pinMode(REMOTE_LED_PIN, OUTPUT);
  digitalWrite(REMOTE_LED_PIN, LOW);
  touchPower.Begin(32, GradientType::NONE);
  touchBrightness.Begin(27, GradientType::BRIGHTNESS);
  touchTemperature.Begin(18, GradientType::TEMPERATURE);
  Wifi_Begin();
  Mqtt_Begin(onRemoteMessage);
  Lamp_Begin(); // Discovery automatica, rispettando i claim dell'altra lampada.
}

void loop() {
  Wifi_Update();
  Mqtt_Update();
  Lamp_Update(Mqtt_HasBeen(DISCOVERY_WAIT_MS));
  updateClaim();

  const uint32_t now = millis();
  const bool on = Lamp_isConnected() && Lamp_isOn();
  const TouchEvent power = touchPower.Update(now, on);
  const TouchEvent brightness = touchBrightness.Update(now, on);
  const TouchEvent temperature = touchTemperature.Update(now, on && !Lamp_IsDimToWarm());
  if (power == TouchEvent::SINGLE_TAP) Lamp_Toggle();
  if (power == TouchEvent::DOUBLE_TAP && on && Lamp_Pulse() == 0) sendMessage("PULSE");
  if (brightness == TouchEvent::DOUBLE_TAP) Lamp_ToggleDimToWarm();
  if (brightness == TouchEvent::STEP_UP || brightness == TouchEvent::STEP_DOWN)
    Lamp_AdjustBrightness(brightness == TouchEvent::STEP_UP ? 1 : -1);
  if (temperature == TouchEvent::STEP_UP || temperature == TouchEvent::STEP_DOWN)
    Lamp_AdjustTemperature(temperature == TouchEvent::STEP_UP ? 1 : -1);

  if (Lamp_TakeInputFailure()) {
    ledBlinkSteps = 4;
    lastLedStep = millis();
  }
  
  if (remoteOn && static_cast<uint32_t>(millis() - lastRemoteOnMs) >= REMOTE_TIMEOUT_MS)
    remoteOn = false;
  updateMqttState();
  updateLed();
  delay(1);
}
