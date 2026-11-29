#include "WizClient.h"

#include <WiFi.h>
#include <cstring>
#include <cctype>

const char* WizClient::methodName(Method method) {
    switch (method) {
        case Method::SetPilot: return "setPilot";
        case Method::GetPilot: return "getPilot";
        case Method::Pulse: return "pulse";
        case Method::Discovery: return "registration";
        default: return "";
    }
}

bool WizClient::normalizeMac(const char* input, char* output) {
    if (!input) return false;
    unsigned count = 0;
    for (; *input; ++input) {
        const unsigned char ch = static_cast<unsigned char>(*input);
        if (ch == ':' || ch == '-') continue;
        if (!std::isxdigit(ch) || count >= 12) return false;
        output[count++] = static_cast<char>(std::tolower(ch));
    }
    output[count] = '\0';
    return count == 12;
}

bool WizClient::begin(IPAddress ip, Callback callback, const char* expectedMac) {
    char mac[13] = {};
    if (expectedMac && !normalizeMac(expectedMac, mac)) return false;
    cancel();
    ip_ = ip;
    std::memcpy(expectedMac_, mac, sizeof(mac));
    callback_ = callback;
    lastReply_ = Reply{};
    deviceCount_ = 0;
    started_ = true;
    return true;
}

bool WizClient::busy() const {
    return requests_[0].method != Method::None || requests_[1].method != Method::None;
}

const WizClient::Device* WizClient::device(uint8_t index) const {
    return index < deviceCount_ ? &devices_[index] : nullptr;
}

void WizClient::cancel() {
    for (Request& request : requests_) {
        if (request.method != Method::None) finish(request, Status::Cancelled);
    }
}

bool WizClient::start(Method method, JsonDocument& command, IPAddress target) {
    if (!started_ || WiFi.status() != WL_CONNECTED || target == IPAddress()) return false;
    if (busy() && WiFi.localIP() != localIp_) return false;
    if (hasSent_ && static_cast<uint32_t>(millis() - lastSendAt_) < SEND_INTERVAL_MS) return false;

    Request* free = nullptr;
    for (Request& request : requests_) {
        if (request.method == Method::None) free = &request;
        else if (method != Method::Pulse || request.method != Method::Pulse) return false;
    }
    if (!free || measureJson(command) >= sizeof(free->payload)) return false;

    localIp_ = WiFi.localIP();
    serializeJson(command, free->payload, sizeof(free->payload));
    free->target = target;
    free->method = method;
    free->attempts = 0;
    free->waiting = false;
    free->socketOpen = false;
    free->backoffMs = 0;
    if (method == Method::Discovery) deviceCount_ = 0;
    send(*free);
    return true;
}

void WizClient::send(Request& request) {
    request.sentAt = millis();
    lastSendAt_ = request.sentAt;
    hasSent_ = true;
    ++request.attempts;

    // Porta nuova per ciascuna richiesta: le risposte tardive di una vecchia
    // richiesta non possono confermarne una successiva. I retry usano la stessa.
    if (!request.socketOpen) {
        if (!request.udp.begin(request.method == Method::Discovery ? PORT : 0)) {
            retryOrFinish(request, Status::NetworkError);
            return;
        }
        request.socketOpen = true;
    }

    const size_t length = std::strlen(request.payload);
    if (request.udp.beginPacket(request.target, PORT) != 1 ||
        request.udp.write(reinterpret_cast<const uint8_t*>(request.payload), length) != length ||
        request.udp.endPacket() != 1) {
        retryOrFinish(request, Status::NetworkError);
        return;
    }

    request.waiting = true;
    Serial.printf("[WiZ] %s invio %u: %s\n", methodName(request.method),
                  request.attempts, request.payload);
}

void WizClient::retryOrFinish(Request& request, Status failure) {
    // Ripetere pulse potrebbe produrre un altro effetto: non farlo mai.
    // Anche la discovery e' un singolo broadcast con una finestra di ascolto.
    if (request.method == Method::Pulse || request.method == Method::Discovery ||
        request.attempts >= maxAttempts_) {
        finish(request, failure);
        return;
    }
    request.waiting = false;
    if (failure == Status::NetworkError) {
        request.udp.stop();
        request.socketOpen = false;
    }
    request.retryAt = millis();
    request.backoffMs = 500UL << (request.attempts - 1); // 500, 1000, 2000 ms.
    Serial.printf("[WiZ] %s: errore %u, retry tra %lu ms\n",
                  methodName(request.method), static_cast<unsigned>(failure),
                  static_cast<unsigned long>(request.backoffMs));
}

void WizClient::finish(Request& request, Status status, const State* state,
                       int errorCode, const char* errorMessage) {
    Reply reply;
    reply.method = request.method;
    reply.status = status;
    reply.errorCode = errorCode;
    snprintf(reply.errorMessage, sizeof(reply.errorMessage), "%s", errorMessage);
    if (state) reply.state = *state;

    request.udp.stop();
    request.method = Method::None;
    request.waiting = false;
    request.socketOpen = false;
    lastReply_ = reply;
    Serial.printf("[WiZ] %s: esito %u, codice %d %s\n", methodName(reply.method),
                  static_cast<unsigned>(status), errorCode, reply.errorMessage);
    if (callback_) callback_(reply);
}

void WizClient::receive(Request& request) {
    const int size = request.udp.parsePacket();
    if (size <= 0) return;
    const IPAddress sender = request.udp.remoteIP();
    char buffer[768];
    const int length = request.udp.read(buffer, sizeof(buffer) - 1);
    request.udp.clear();
    if (request.method != Method::Discovery && sender != request.target) return;
    if (size >= static_cast<int>(sizeof(buffer)) || length <= 0 || length != size) {
        Serial.println("[WiZ] Pacchetto vuoto o troppo grande: ignorato");
        return;
    }
    buffer[length] = '\0';

    JsonDocument response;
    const DeserializationError error = deserializeJson(response, buffer);
    if (error) {
        Serial.printf("[WiZ] JSON non valido: %s\n", error.c_str());
        return;
    }
    if (std::strcmp(response["method"] | "", methodName(request.method)) != 0) {
        Serial.println("[WiZ] Risposta a un altro metodo: ignorata");
        return;
    }
    if (!response["error"].isNull()) {
        const int code = response["error"]["code"] | -1;
        const char* message = response["error"]["message"] | "Errore di protocollo";
        if (request.method == Method::Discovery) {
            Serial.printf("[WiZ] Errore discovery %d: %s\n", code, message);
        } else {
            finish(request, Status::ProtocolError, nullptr, code, message);
        }
        return;
    }
    const JsonObjectConst result = response["result"].as<JsonObjectConst>();
    if (result.isNull()) {
        Serial.println("[WiZ] Risposta senza result: ignorata");
        return;
    }

    if (request.method == Method::Discovery) {
        char mac[13] = {};
        if (!normalizeMac(result["mac"] | "", mac)) {
            Serial.println("[WiZ] Discovery senza MAC valido: ignorata");
            return;
        }
        for (uint8_t i = 0; i < deviceCount_; ++i) {
            if (std::strcmp(devices_[i].mac, mac) == 0) {
                devices_[i].ip = sender;
                return;
            }
        }
        if (deviceCount_ < MAX_DEVICES) {
            Device& device = devices_[deviceCount_++];
            device.ip = sender;
            std::memcpy(device.mac, mac, sizeof(mac));
        }
        return;
    }

    if (request.method == Method::GetPilot) {
        State state;
        if (!result["state"].is<bool>() ||
            !normalizeMac(result["mac"] | "", state.mac)) {
            Serial.println("[WiZ] getPilot senza stato/MAC valido: ignorato");
            return;
        }
        if (expectedMac_[0] && std::strcmp(state.mac, expectedMac_) != 0) {
            Serial.println("[WiZ] MAC diverso dalla lampadina assegnata: ignorato");
            return;
        }
        state.on = result["state"].as<bool>();
        if ((!result["dimming"].isNull() && !result["dimming"].is<int>()) ||
            (!result["temp"].isNull() && !result["temp"].is<int>()) ||
            (!result["sceneId"].isNull() && !result["sceneId"].is<int>())) {
            Serial.println("[WiZ] getPilot con tipi non validi: ignorato");
            return;
        }
        state.brightness = result["dimming"] | -1;
        state.temperature = result["temp"] | -1;
        state.sceneId = result["sceneId"] | -1;
        if ((state.brightness != -1 && (state.brightness < 10 || state.brightness > 100)) ||
            state.sceneId < -1 ||
            (state.temperature != -1 && state.temperature != 0 &&
             (state.temperature < 2700 || state.temperature > 6500))) {
            Serial.println("[WiZ] getPilot con valori fuori intervallo: ignorato");
            return;
        }
        finish(request, Status::Success, &state);
        return;
    }

    if (!result["success"].is<bool>()) {
        Serial.println("[WiZ] Risposta senza success booleano: ignorata");
        return;
    }
    finish(request, result["success"].as<bool>() ? Status::Success : Status::ProtocolError,
           nullptr, 0, result["success"].as<bool>() ? "" : "success=false");
}

void WizClient::update() {
    if (!busy()) return;
    if (WiFi.status() != WL_CONNECTED || WiFi.localIP() != localIp_) {
        for (Request& request : requests_) {
            if (request.method != Method::None) finish(request, Status::NetworkError);
        }
        return;
    }
    for (Request& request : requests_) {
        if (request.method == Method::None) continue;
        if (request.waiting) receive(request); // Un pacchetto per socket, senza attese.
        if (request.method == Method::None) continue;

        const uint32_t now = millis();
        if (request.waiting && static_cast<uint32_t>(now - request.sentAt) >= TIMEOUT_MS) {
            if (request.method == Method::Discovery) finish(request, Status::Success);
            else retryOrFinish(request, Status::Timeout);
        } else if (!request.waiting &&
                   static_cast<uint32_t>(now - request.retryAt) >= request.backoffMs &&
                   static_cast<uint32_t>(now - lastSendAt_) >= SEND_INTERVAL_MS) {
            send(request);
        }
    }
}

bool WizClient::setPilot(const Settings& settings) {
    if (settings.power < -1 || settings.power > 1 ||
        (settings.brightness != -1 && (settings.brightness < 10 || settings.brightness > 100)) ||
        (settings.temperature != -1 && (settings.temperature < 2700 || settings.temperature > 6500)) ||
        settings.sceneId < -1 ||
        (settings.temperature != -1 && settings.sceneId != -1)) return false;

    JsonDocument command;
    command["method"] = "setPilot";
    JsonObject params = command["params"].to<JsonObject>();
    if (settings.power != -1) params["state"] = settings.power == 1;
    if (settings.brightness != -1) params["dimming"] = settings.brightness;
    if (settings.temperature != -1) params["temp"] = settings.temperature;
    if (settings.sceneId != -1) params["sceneId"] = settings.sceneId;
    return params.size() != 0 && start(Method::SetPilot, command, ip_);
}

bool WizClient::turnOn() {
    Settings settings;
    settings.power = 1;
    return setPilot(settings);
}

bool WizClient::turnOff() {
    Settings settings;
    settings.power = 0;
    return setPilot(settings);
}

bool WizClient::setDimToWarm(bool enabled, int restoreTemperature) {
    if (!enabled) return setTemperature(restoreTemperature);
    Settings settings;
    settings.sceneId = 40;
    return setPilot(settings);
}

bool WizClient::setBrightness(int percent) {
    Settings settings;
    settings.brightness = percent;
    return setPilot(settings);
}

bool WizClient::adjustBrightness(int currentPercent, int delta) {
    if (currentPercent < 10 || currentPercent > 100) return false;
    const int64_t target = static_cast<int64_t>(currentPercent) + delta;
    return setBrightness(static_cast<int>(target < 10 ? 10 : target > 100 ? 100 : target));
}

bool WizClient::setTemperature(int kelvin) {
    Settings settings;
    settings.temperature = kelvin;
    return setPilot(settings);
}

bool WizClient::adjustTemperature(int currentKelvin, int delta) {
    if (currentKelvin < 2700 || currentKelvin > 6500) return false;
    const int64_t target = static_cast<int64_t>(currentKelvin) + delta;
    return setTemperature(static_cast<int>(target < 2700 ? 2700 : target > 6500 ? 6500 : target));
}

bool WizClient::readState() {
    JsonDocument command;
    command["method"] = "getPilot";
    command["params"].to<JsonObject>();
    return start(Method::GetPilot, command, ip_);
}

bool WizClient::pulse(int delta, uint32_t durationMs) {
    if (!delta || delta < -100 || delta > 100 || !durationMs || durationMs > 120000) return false;
    JsonDocument command;
    command["method"] = "pulse";
    command["params"]["delta"] = delta;
    command["params"]["duration"] = durationMs;
    return start(Method::Pulse, command, ip_);
}

bool WizClient::discover() {
    if (WiFi.status() != WL_CONNECTED) return false;
    const IPAddress local = WiFi.localIP();
    const IPAddress mask = WiFi.subnetMask();
    IPAddress broadcast;
    for (unsigned i = 0; i < 4; ++i) broadcast[i] = local[i] | static_cast<uint8_t>(~mask[i]);
    JsonDocument command;
    command["method"] = "registration";
    command["params"]["register"] = false;
    command["params"]["phoneMac"] = "AAAAAAAAAAAA";
    command["params"]["phoneIp"] = "1.2.3.4";
    return start(Method::Discovery, command, broadcast);
}
