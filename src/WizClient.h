#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFiUdp.h>

// Client UDP per la lampadina WiZ testata. Nessuna dipendenza da LampModule.
class WizClient {
public:
    enum class Method { None, SetPilot, GetPilot, Pulse, Discovery };
    enum class Status { Idle, Success, Timeout, NetworkError, ProtocolError, Cancelled };

    // -1 significa "non modificare". Temperatura e scena sono alternative.
    struct Settings {
        int power = -1;
        int brightness = -1;
        int temperature = -1;
        int sceneId = -1;
    };

    // Dati ricevuti da getPilot, non lo stato desiderato della lampada.
    struct State {
        bool on = false;
        int brightness = -1;
        int temperature = -1;
        int sceneId = -1;
        char mac[13] = {};
    };

    struct Reply {
        Method method = Method::None;
        Status status = Status::Idle;
        State state;
        int errorCode = 0;
        char errorMessage[96] = {};
    };

    struct Device {
        IPAddress ip;
        char mac[13] = {};
    };

    using Callback = void (*)(const Reply&);

    // expectedMac e' opzionale; usalo dopo la discovery per verificare getPilot.
    // Con IP 0.0.0.0 e' disponibile solo discover(). Non avvia scansioni da solo.
    bool begin(IPAddress ip, Callback callback = nullptr, const char* expectedMac = nullptr);
    void update();
    void cancel();
    void setRetries(uint8_t retries) { maxAttempts_ = 1 + (retries > 3 ? 3 : retries); }
    bool busy() const;
    const Reply& lastReply() const { return lastReply_; }

    // true = richiesta accettata; l'esito arriva in update()/callback.
    // false = occupato, limite di invio, Wi-Fi assente o parametri non validi.
    // Nessuna coda: LampModule conserva l'ultimo valore desiderato e riprova.
    bool turnOn();  // Solo state:true: mantiene le impostazioni della lampadina.
    bool turnOff();
    bool setDimToWarm(bool enabled, int restoreTemperature = 2700);
    bool setBrightness(int percent);
    bool adjustBrightness(int currentPercent, int delta);
    bool setTemperature(int kelvin);
    bool adjustTemperature(int currentKelvin, int delta);
    bool setPilot(const Settings& settings);
    bool readState();
    bool pulse(int delta = 40, uint32_t durationMs = 700);

    // Una singola scansione di 2 secondi. La scelta/assegnazione spetta a LampModule.
    bool discover();
    uint8_t deviceCount() const { return deviceCount_; }
    const Device* device(uint8_t index) const;

private:
    static constexpr uint16_t PORT = 38899;
    static constexpr uint32_t SEND_INTERVAL_MS = 100;
    static constexpr uint32_t TIMEOUT_MS = 2000;
    static constexpr uint8_t MAX_DEVICES = 10;

    struct Request {
        WiFiUDP udp;
        Method method = Method::None;
        IPAddress target;
        char payload[192] = {};
        uint32_t sentAt = 0;
        uint32_t retryAt = 0;
        uint32_t backoffMs = 0;
        uint8_t attempts = 0;
        bool waiting = false;
        bool socketOpen = false;
    };

    // Due pulse possono attendere la risposta contemporaneamente: il secondo
    // non dipende dalla risposta al primo. Gli altri comandi sono serializzati.
    Request requests_[2];
    IPAddress ip_;
    IPAddress localIp_;
    char expectedMac_[13] = {};
    bool started_ = false;
    bool hasSent_ = false;
    uint32_t lastSendAt_ = 0;
    Callback callback_ = nullptr;
    Reply lastReply_;
    Device devices_[MAX_DEVICES];
    uint8_t deviceCount_ = 0;
    uint8_t maxAttempts_ = 4;

    bool start(Method method, JsonDocument& command, IPAddress target);
    void send(Request& request);
    void receive(Request& request);
    void retryOrFinish(Request& request, Status failure);
    void finish(Request& request, Status status, const State* state = nullptr,
                int errorCode = 0, const char* errorMessage = "");
    static const char* methodName(Method method);
    static bool normalizeMac(const char* input, char* output);
};
