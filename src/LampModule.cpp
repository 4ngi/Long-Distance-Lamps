#include "LampModule.h"
#include "WifiModule.h"
#include "WizClient.h"

namespace {
constexpr uint32_t KEEP_ALIVE_MS = 30000;
constexpr uint32_t OFF_KEEP_ALIVE_MS = 5000; // Tentativo piu' frequente da spenta; non disabilita il power saving WiZ.
constexpr uint32_t RECOVERY_MS = 5000;
constexpr uint32_t DISCOVERY_PAUSE_MS = 15000;
constexpr uint32_t CLAIM_TIMEOUT_MS = 20000;
constexpr uint32_t PULSE_GAP_MS = 1500;
constexpr uint32_t PULSE_SETTLE_MS = 1500;
constexpr uint8_t MAX_ATTEMPTS = 4;
constexpr uint8_t MAX_LAMPS = 10;

enum class Job { None, Read, Write, KeepAlive, Discover };
WizClient wiz;
LampState confirmed, desired;
bool stateKnown = false, reachable = false, hasTarget = false, fixedIp = false;
bool hadWifi = false, dirty = false, verifying = false;
bool keepAliveRequested = false, readRequested = false;
bool inputPending = false, inputFailed = false, pulseReportFailure = false;
uint32_t confirmationVersion = 0, confirmedAt = 0;
int manualTemperature = 3000;
String assignedMac;
Job activeJob = Job::None, nextJob = Job::None;
uint32_t scheduledAt = 0, waitMs = 0;
uint8_t readAttempts = 0, writeAttempts = 0, keepAttempts = 0, failedProbes = 0;
uint32_t lastKeepAlive = 0, lastScan = 0, scanDelay = 0;
WizClient::Reply reply;
bool replyReady = false;
WizClient::Device candidates[MAX_LAMPS];
uint8_t candidateCount = 0, candidateIndex = 0;
struct Claim { String mac; uint32_t lastSeen = 0; };
Claim claims[MAX_LAMPS];
uint8_t claimCount = 0;
bool pulseActive = false, firstPulse = false;
uint8_t pulsesLeft = 0;
uint32_t lastPulse = 0;
int pulseDelta = 40;
enum class ConnectionPhase { None, Pending, Waking, Pulsing, RestoringProfile, Restoring };
ConnectionPhase connectionPhase = ConnectionPhase::None;
LampState connectionProfile;
bool connectionEffectEnabled = true, connectionAnnounced = false;

void prepareInput() {
    if (connectionPhase != ConnectionPhase::None && connectionPhase != ConnectionPhase::Pending)
        desired = connectionProfile;
    connectionPhase = ConnectionPhase::None;
}

bool logicalDesiredOn() {
    return connectionPhase != ConnectionPhase::None && connectionPhase != ConnectionPhase::Pending
        ? connectionProfile.on : desired.on;
}

void schedule(Job job, uint32_t delayMs = 0) {
    nextJob = job;
    scheduledAt = millis();
    waitMs = delayMs;
}

void onReply(const WizClient::Reply& result) {
    if (result.status == WizClient::Status::Cancelled) return;
    if (result.method == WizClient::Method::Pulse) {
        if (result.status != WizClient::Status::Success) {
            if (pulseReportFailure) inputFailed = true;
            Serial.println("[Lamp] Pulse: esito incerto/errore, nessun retry.");
        }
        return;
    }
    reply = result;
    replyReady = true;
}

String normalizedMac(String mac) {
    mac.replace(":", "");
    mac.replace("-", "");
    mac.toLowerCase();
    return mac;
}

bool isClaimed(const char* mac) {
    for (uint8_t i = 0; i < claimCount; ++i)
        if (claims[i].mac == mac) return true;
    return false;
}

bool selectCandidate() {
    while (candidateIndex < candidateCount) {
        const WizClient::Device& device = candidates[candidateIndex++];
        if (isClaimed(device.mac)) continue;
        if (!assignedMac.isEmpty() && assignedMac != device.mac) continue;
        wiz.begin(device.ip, onReply, device.mac);
        hasTarget = true;
        readAttempts = 0;
        schedule(Job::Read);
        return true;
    }
    return false;
}

void adoptConfirmed() {
    desired = confirmed;
    if (desired.brightness < 10) desired.brightness = 20;
    if (desired.temperature < 2700 || desired.temperature > 6500)
        desired.temperature = manualTemperature;
    // Gestiamo solo bianco manuale e Dim-to-Warm. Gli ID interni/proprietari
    // restituiti da alcune modalita' WiZ non vanno reinviati come scene.
    if (desired.sceneId != 40) desired.sceneId = 0;
    if (confirmed.sceneId == 0 && confirmed.temperature >= 2700)
        manualTemperature = confirmed.temperature;
}

bool matchesDesired() {
    if (confirmed.on != desired.on) return false;
    if (!desired.on) return true; // Da spenta inviamo solo state:false.
    if (confirmed.brightness != desired.brightness) return false;
    if (desired.sceneId > 0) return confirmed.sceneId == desired.sceneId;
    return confirmed.sceneId == 0 && confirmed.temperature == desired.temperature;
}

void recover(Job failed) {
    if (connectionPhase == ConnectionPhase::None) connectionAnnounced = false;
    if (connectionPhase != ConnectionPhase::None && connectionPhase != ConnectionPhase::Pending) {
        desired = connectionProfile;
        dirty = true; // Ripristina il profilo originale quando torna raggiungibile.
    }
    connectionPhase = ConnectionPhase::None;
    if (inputPending && dirty) { inputFailed = true; inputPending = false; }
    reachable = false;
    verifying = keepAliveRequested = false;
    keepAttempts = writeAttempts = readAttempts = 0;
    Serial.println("[Lamp] Tentativi esauriti: offline, nuova verifica tra 5 s.");
    if (failed == Job::Read) {
        ++failedProbes;
        if (!fixedIp && assignedMac.isEmpty() && selectCandidate()) return;
        if (!fixedIp && (assignedMac.isEmpty() || failedProbes >= 2)) {
            hasTarget = false;
            lastScan = millis();
            scanDelay = DISCOVERY_PAUSE_MS;
            nextJob = Job::None;
            return;
        }
    }
    schedule(Job::Read, RECOVERY_MS);
}

void handleReply() {
    if (!replyReady) return;
    replyReady = false;
    const Job job = activeJob;
    activeJob = Job::None;
    if (job == Job::Discover) {
        candidateCount = wiz.deviceCount();
        candidateIndex = 0;
        for (uint8_t i = 0; i < candidateCount; ++i) candidates[i] = *wiz.device(i);
        if (reply.status == WizClient::Status::Success && selectCandidate()) return;
        lastScan = millis();
        scanDelay = DISCOVERY_PAUSE_MS;
        Serial.println("[Lamp] Nessuna lampadina libera verificata; discovery in pausa.");
        return;
    }
    if (job == Job::None) return;
    if (reply.status != WizClient::Status::Success) {
        if (reply.status == WizClient::Status::ProtocolError) {
            Serial.printf("[Lamp] Errore protocollo %d: %s. Nessun retry del comando.\n",
                          reply.errorCode, reply.errorMessage);
            if (connectionPhase != ConnectionPhase::None) { recover(job); return; }
            if (job == Job::Write) {
                if (inputPending) inputFailed = true;
                inputPending = false;
                dirty = verifying = false;
                adoptConfirmed();
                readAttempts = 0;
                schedule(Job::Read);
            } else recover(job);
            return;
        }
        const uint8_t attempts = job == Job::Write ? writeAttempts :
                                 job == Job::KeepAlive ? keepAttempts : readAttempts;
        if (attempts >= MAX_ATTEMPTS) { recover(job); return; }
        const uint32_t backoff = 500UL << (attempts - 1);
        Serial.printf("[Lamp] Retry %u/3 tra %lu ms.\n", attempts,
                      static_cast<unsigned long>(backoff));
        if (job == Job::KeepAlive) {
            // Rileggi prima di ritentare: l'app potrebbe aver cambiato lo stato.
            readAttempts = 0;
            schedule(Job::Read, backoff);
        } else schedule(job, backoff);
        return;
    }
    if (job == Job::Write) {
        verifying = true;
        readAttempts = 0;
        schedule(Job::Read);
        return;
    }
    if (job == Job::KeepAlive) {
        keepAliveRequested = false;
        keepAttempts = 0;
        lastKeepAlive = millis();
        Serial.println("[Lamp] Keep-alive confermato (stesso state).");
        return;
    }

    if (!assignedMac.isEmpty() && assignedMac != reply.state.mac) {
        Serial.println("[Lamp] IP occupato da un MAC diverso: non lo assegno.");
        recover(Job::Read);
        return;
    }
    const bool wasReachable = reachable;
    const bool hadState = stateKnown;
    confirmed.on = reply.state.on;
    confirmed.brightness = reply.state.brightness;
    confirmed.temperature = reply.state.temperature;
    confirmed.sceneId = reply.state.sceneId;
    assignedMac = reply.state.mac;
    stateKnown = reachable = true;
    confirmedAt = millis();
    ++confirmationVersion;
    readRequested = false;
    readAttempts = failedProbes = 0;
    if (!wasReachable) Serial.printf("[Lamp] Lampadina online: %s\n", assignedMac.c_str());
    Serial.printf("[Lamp] Confermato ON=%d, luminosita=%d%%, temperatura=%d K, scena=%d\n",
                  confirmed.on, confirmed.brightness, confirmed.temperature, confirmed.sceneId);
    if (dirty) {
        if (matchesDesired()) {
            inputPending = false;
            dirty = verifying = false;
            writeAttempts = 0;
            Serial.println("[Lamp] Modifica verificata con getPilot.");
        } else if (verifying && writeAttempts >= MAX_ATTEMPTS) {
            if (connectionPhase != ConnectionPhase::None) { recover(Job::Write); return; }
            if (inputPending) inputFailed = true;
            inputPending = false;
            dirty = verifying = false;
            adoptConfirmed();
            Serial.println("[Lamp] Obiettivo non raggiunto dopo 4 invii: mantengo lo stato letto.");
        } else {
            const uint32_t backoff = verifying ? 500UL << (writeAttempts - 1) : 0;
            verifying = false;
            schedule(Job::Write, backoff);
            return;
        }
    } else if (connectionPhase == ConnectionPhase::None) {
        const LampState saved = desired;
        adoptConfirmed();
        // Conserva il profilo da ripristinare dopo lo spegnimento.
        if (!confirmed.on && hadState) {
            desired.brightness = saved.brightness;
            desired.temperature = saved.temperature;
            desired.sceneId = saved.sceneId;
        }
    }
    if (connectionEffectEnabled && !connectionAnnounced) {
        connectionAnnounced = true;
        connectionPhase = ConnectionPhase::Pending;
    }
    if (keepAliveRequested) schedule(Job::KeepAlive);
}

bool canControl() { return stateKnown && reachable && Wifi_isConnected(); }

int change() {
    inputPending = true;
    // Un nuovo obiettivo annulla richieste e retry del precedente.
    wiz.cancel();
    replyReady = false;
    activeJob = Job::None;
    pulseActive = false;
    pulsesLeft = 0;
    dirty = true;
    verifying = keepAliveRequested = false;
    writeAttempts = readAttempts = keepAttempts = 0;
    schedule(Job::Write);
    return 0;
}

int startPulse(uint8_t count, int delta, bool reportFailure) {
    if (!canControl() || !desired.on || dirty || pulseActive) return -1;
    if (delta == 0) delta = desired.brightness < 40
        ? 100 - desired.brightness : 10 - desired.brightness;
    if (delta < -100 || delta > 100) return -1;
    wiz.cancel();
    replyReady = false;
    activeJob = nextJob = Job::None;
    keepAliveRequested = false;
    pulseReportFailure = reportFailure;
    pulsesLeft = count;
    pulseDelta = delta;
    firstPulse = pulseActive = true;
    return 0;
}
// Usa gli stessi job verificati e gli stessi retry dei comandi normali.
void advanceConnectionEffect() {
    if (connectionPhase == ConnectionPhase::None || dirty || wiz.busy() ||
        activeJob != Job::None || !reachable) return;
    if (connectionPhase == ConnectionPhase::Pending) {
        connectionProfile = desired;
        Serial.println("[Lamp] Show connection: avvio.");
        if (connectionProfile.on) {
            connectionPhase = ConnectionPhase::Pulsing;
            startPulse(1, 0, false);
        } else {
            connectionPhase = ConnectionPhase::Waking;
            desired.on = true;
            desired.brightness = 10;
            dirty = true;
            verifying = false;
            writeAttempts = 0;
            schedule(Job::Write);
        }
    } else if (connectionPhase == ConnectionPhase::Waking) {
        if (startPulse(1, 70, false) == 0) connectionPhase = ConnectionPhase::Pulsing;
    } else if (connectionPhase == ConnectionPhase::Pulsing && !pulseActive) {
        desired = connectionProfile;
        if (connectionProfile.on) {
            connectionPhase = ConnectionPhase::None;
            Serial.println("[Lamp] Show connection terminato.");
        } else {
            connectionPhase = ConnectionPhase::RestoringProfile;
            desired.on = true; // Ripristina prima luminosita/modalita, poi spegni.
            dirty = true;
            verifying = false;
            writeAttempts = 0;
            schedule(Job::Write);
        }
    } else if (connectionPhase == ConnectionPhase::RestoringProfile) {
        desired.on = false;
        connectionPhase = ConnectionPhase::Restoring;
        dirty = true;
        verifying = false;
        writeAttempts = 0;
        schedule(Job::Write);
    } else if (connectionPhase == ConnectionPhase::Restoring) {
        connectionPhase = ConnectionPhase::None;
        Serial.println("[Lamp] Show connection terminato: ripristinato OFF.");
    }
}
} // namespace

void Lamp_Begin(IPAddress ip, bool showConnection) {
    wiz.cancel();
    wiz.setRetries(0); // Nessun doppio livello di retry.
    wiz.begin(ip, onReply);
    connectionEffectEnabled = showConnection;
    connectionAnnounced = false;
    connectionPhase = ConnectionPhase::None;
    confirmed = LampState{};
    desired = LampState{};
    stateKnown = reachable = hadWifi = dirty = verifying = false;
    pulseActive = keepAliveRequested = readRequested = replyReady = false;
    pulsesLeft = claimCount = candidateCount = candidateIndex = 0;
    readAttempts = writeAttempts = keepAttempts = failedProbes = 0;
    manualTemperature = 3000;
    inputPending = inputFailed = pulseReportFailure = false;
    confirmationVersion = confirmedAt = 0;
    assignedMac = "";
    hasTarget = fixedIp = ip != IPAddress();
    activeJob = nextJob = Job::None;
    lastKeepAlive = lastScan = millis();
    scanDelay = 0;
}
void Lamp_Begin() { Lamp_Begin(IPAddress()); }

void Lamp_Update(bool canDiscover) {
    uint32_t now = millis();
    for (uint8_t i = 0; i < claimCount;) {
        if (static_cast<uint32_t>(now - claims[i].lastSeen) >= CLAIM_TIMEOUT_MS)
            claims[i] = claims[--claimCount];
        else ++i;
    }
    wiz.update();
    handleReply();
    // I callback possono aggiornare lastKeepAlive: confrontalo con un tempo
    // successivo, altrimenti la sottrazione unsigned va in underflow.
    now = millis();
    if (!Wifi_isConnected()) {
        if (connectionPhase != ConnectionPhase::None && connectionPhase != ConnectionPhase::Pending) {
            desired = connectionProfile;
            dirty = true;
        }
        connectionPhase = ConnectionPhase::None;
        connectionAnnounced = false;
        hadWifi = reachable = pulseActive = false;
        pulsesLeft = 0;
        return;
    }
    if (!hadWifi) {
        hadWifi = true;
        wiz.cancel();
        replyReady = false;
        activeJob = Job::None;
        readAttempts = writeAttempts = 0;
        verifying = false;
        if (hasTarget) schedule(Job::Read);
    }
    advanceConnectionEffect();
    if (pulseActive) {
        if (pulsesLeft && (firstPulse || static_cast<uint32_t>(now - lastPulse) >= PULSE_GAP_MS)) {
            if (wiz.pulse(pulseDelta, 700)) {
                lastPulse = millis();
                firstPulse = false;
                --pulsesLeft;
                Serial.printf("[Lamp] Pulse inviato a %lu ms.\n", static_cast<unsigned long>(lastPulse));
            }
        }
        if (!pulsesLeft && !wiz.busy() && static_cast<uint32_t>(millis() - lastPulse) >= PULSE_SETTLE_MS) {
            pulseActive = false;
            readAttempts = 0;
            schedule(Job::Read);
        }
        return;
    }
    if (wiz.busy() || activeJob != Job::None) return;
    if (!hasTarget) {
        if (canDiscover && static_cast<uint32_t>(now - lastScan) >= scanDelay) {
            activeJob = Job::Discover;
            if (!wiz.discover()) activeJob = Job::None;
        }
        return;
    }
    if (nextJob == Job::None) {
        if (dirty) schedule(Job::Write);
        else if (readRequested) { readAttempts = 0; schedule(Job::Read); }
        else if (static_cast<uint32_t>(now - lastKeepAlive) >= (confirmed.on ? KEEP_ALIVE_MS : OFF_KEEP_ALIVE_MS)) {
            keepAliveRequested = true;
            keepAttempts = readAttempts = 0;
            schedule(Job::Read);
        }
    }
    if (nextJob == Job::None || static_cast<uint32_t>(now - scheduledAt) < waitMs) return;
    const Job job = nextJob;
    activeJob = job; // Il callback puo' arrivare anche durante la chiamata.
    bool accepted = false;
    if (job == Job::Read) accepted = wiz.readState();
    else if (job == Job::KeepAlive) accepted = confirmed.on ? wiz.turnOn() : wiz.turnOff();
    else if (job == Job::Write) {
        WizClient::Settings settings;
        settings.power = desired.on ? 1 : 0;
        if (desired.on) {
            settings.brightness = desired.brightness;
            if (desired.sceneId == 40) settings.sceneId = 40;
            else settings.temperature = desired.temperature;
        }
        accepted = wiz.setPilot(settings);
    }
    if (accepted) {
        nextJob = Job::None;
        if (job == Job::Write) ++writeAttempts;
        else if (job == Job::Read) ++readAttempts;
        else ++keepAttempts;
    } else activeJob = Job::None;
}

bool Lamp_isOn() {
    if (connectionPhase != ConnectionPhase::None && connectionPhase != ConnectionPhase::Pending)
        return stateKnown && connectionProfile.on;
    return stateKnown && confirmed.on;
}
bool Lamp_isConnected() { return reachable && Wifi_isConnected(); }
bool Lamp_IsDimToWarm() { return stateKnown && confirmed.sceneId == 40; }
bool Lamp_GetState(LampState& state) { state = confirmed; return stateKnown; }
bool Lamp_HasPendingChanges() { return dirty || connectionPhase != ConnectionPhase::None; }
bool Lamp_CanPublishState() {
    return canControl() && !dirty && !pulseActive && connectionPhase == ConnectionPhase::None &&
        static_cast<uint32_t>(millis() - confirmedAt) < 10000;
}
uint32_t Lamp_ConfirmationVersion() { return confirmationVersion; }
bool Lamp_TakeInputFailure() {
    const bool failed = inputFailed;
    inputFailed = false;
    return failed;
}
int Lamp_TurnOn() { if (!stateKnown || !Wifi_isConnected()) return -1; prepareInput(); desired.on = true; return change(); }
int Lamp_TurnOff() { if (!stateKnown || !Wifi_isConnected()) return -1; prepareInput(); desired.on = false; return change(); }
int Lamp_Toggle() { if (!stateKnown || !Wifi_isConnected()) return -1; prepareInput(); desired.on = !desired.on; return change(); }
int Lamp_SetBrightness(int percent) {
    if (!canControl() || !logicalDesiredOn() || percent < 10 || percent > 75) return -1;
    prepareInput();
    if (desired.brightness == percent) return 0;
    desired.brightness = percent;
    return change();
}
int Lamp_AdjustBrightness(int direction) {
    if (direction != 1 && direction != -1) return -1;
    return Lamp_SetBrightness(constrain(desired.brightness + direction, 10, 75));
}
int Lamp_SetTemperature(int kelvin) {
    if (!canControl() || !logicalDesiredOn() || kelvin < 2700 || kelvin > 6500) return -1;
    prepareInput();
    if (desired.sceneId == 0 && desired.temperature == kelvin) return 0;
    manualTemperature = kelvin;
    desired.temperature = kelvin;
    desired.sceneId = 0;
    return change();
}
int Lamp_AdjustTemperature(int direction) {
    if ((direction != 1 && direction != -1) || desired.sceneId == 40) return -1;
    return Lamp_SetTemperature(constrain(desired.temperature + direction * 38, 2700, 6500));
}
int Lamp_SetDimToWarm(bool enabled) {
    if (!canControl() || !logicalDesiredOn()) return -1;
    prepareInput();
    if (enabled && desired.sceneId != 40) manualTemperature = desired.temperature;
    desired.sceneId = enabled ? 40 : 0;
    if (!enabled) desired.temperature = manualTemperature;
    return change();
}
int Lamp_ToggleDimToWarm() { return Lamp_SetDimToWarm(desired.sceneId != 40); }
int Lamp_Pulse(int delta, bool reportFailure) {
    if (!logicalDesiredOn()) return -1;
    if (connectionPhase != ConnectionPhase::None) return -1;
    return startPulse(2, delta, reportFailure);
}
int Lamp_PulseSingle(int delta) { return startPulse(1, delta, true); }
void Lamp_ShowChangeOfState() { if (connectionPhase == ConnectionPhase::None) startPulse(1, 0, false); }
int Lamp_ReadState() {
    if (!hasTarget || !Wifi_isConnected()) return -1;
    readRequested = true;
    return 0;
}
void Lamp_CancelPending() {
    const bool restoreConnection = connectionPhase != ConnectionPhase::None &&
                                   connectionPhase != ConnectionPhase::Pending;
    prepareInput();
    inputPending = false;
    wiz.cancel();
    replyReady = dirty = verifying = pulseActive = keepAliveRequested = false;
    pulsesLeft = 0;
    activeJob = Job::None;
    readAttempts = writeAttempts = keepAttempts = 0;
    if (restoreConnection) {
        connectionProfile = desired;
        connectionPhase = desired.on ? ConnectionPhase::Restoring : ConnectionPhase::RestoringProfile;
        desired.on = true;
        dirty = true;
        schedule(Job::Write);
    } else {
        if (stateKnown) adoptConfirmed();
        if (hasTarget) schedule(Job::Read);
    }
}
void Lamp_AddClaim(const String& mac, uint32_t now) {
    const String normalized = normalizedMac(mac);
    if (normalized.length() != 12) return;
    for (uint8_t i = 0; i < claimCount; ++i) {
        if (claims[i].mac == normalized) { claims[i].lastSeen = now; return; }
    }
    if (claimCount < MAX_LAMPS) claims[claimCount++] = {normalized, now};
}
String Lamp_GetAssignedMac() { return assignedMac; }
