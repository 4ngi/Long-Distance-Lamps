#pragma once
#include <Arduino.h>
#include <IPAddress.h>

struct LampState {
    bool on = false;
    int brightness = -1;
    int temperature = -1;
    int sceneId = -1;
};

void Lamp_Begin();                    // Discovery e claim, come prima.
void Lamp_Begin(IPAddress ip, bool showConnection = true);        // IP noto per il test.
void Lamp_Update(bool canDiscover = true);
bool Lamp_isOn();                    // Ultimo stato confermato, anche se offline.
bool Lamp_isConnected();
bool Lamp_IsDimToWarm();
bool Lamp_GetState(LampState& state);
bool Lamp_HasPendingChanges();
bool Lamp_CanPublishState();
uint32_t Lamp_ConfirmationVersion();
bool Lamp_TakeInputFailure();

// 0 = accettato, -1 = non disponibile/parametri non validi. Esito asincrono su Serial.
int Lamp_TurnOn();
int Lamp_TurnOff();
int Lamp_Toggle();
int Lamp_SetDimToWarm(bool enabled);
int Lamp_ToggleDimToWarm();
int Lamp_SetBrightness(int percent);      // Limite originale 10-75%.
int Lamp_AdjustBrightness(int direction); // Passi di 1%.
int Lamp_SetTemperature(int kelvin);
int Lamp_AdjustTemperature(int direction);// Passi di 38 K.
int Lamp_Pulse(int delta = 0, bool reportFailure = true);            // Due pulse; 0 raggiunge il 100%/10%.
int Lamp_PulseSingle(int delta);
void Lamp_ShowChangeOfState();            // Un pulse automatico.
int Lamp_ReadState();
void Lamp_CancelPending();
void Lamp_AddClaim(const String& mac, uint32_t now);
String Lamp_GetAssignedMac();
