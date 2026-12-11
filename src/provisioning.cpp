#include "provisioning.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <WiFi.h>
#include <freertos/queue.h>
#include <initializer_list>

namespace {
constexpr uint8_t AUTHORIZED = 2, PROVISIONING = 3, PROVISIONED = 4;
constexpr uint8_t WIFI_SETTINGS = 1, GET_STATE = 2, GET_INFO = 3, GET_NETWORKS = 4;
constexpr uint8_t STATE = 1, ERROR = 2, RPC = 3, RESULT = 4;
constexpr uint8_t INVALID_RPC = 1, UNKNOWN_RPC = 2, UNABLE_TO_CONNECT = 3;
constexpr unsigned long CONNECT_TIMEOUT = 20000;
constexpr char SERVICE[] = "00467768-6228-2272-4663-277478268000";
constexpr char HEADER[] = "IMPROV";

enum class Transport { Serial, Ble };
struct Credentials {
    char ssid[33];
    char password[65];
};

struct Packet {
    size_t size;
    uint8_t bytes[256];
};

Preferences prefs;
QueueHandle_t blePackets;
NimBLECharacteristic *bleState, *bleError, *bleResult;
bool bleRunning = false;
bool attempting = false;
bool setupNeeded = false;
bool wasConnected = false;
bool scanPending = false;
unsigned long startedAt;
Transport pendingTransport;
String ssid, password;
String pendingSsid, pendingPassword;
const char* installUrl;
uint8_t state = AUTHORIZED;

uint8_t checksum(const uint8_t* bytes, size_t size) {
    uint8_t sum = 0;
    for (size_t i = 0; i < size; ++i) sum += bytes[i];
    return sum;
}

void serialFrame(uint8_t type, const uint8_t* data, size_t size) {
    uint8_t frame[266];
    memcpy(frame, HEADER, 6);
    frame[6] = 1;
    frame[7] = type;
    frame[8] = size;
    memcpy(frame + 9, data, size);
    frame[9 + size] = checksum(frame, 9 + size);
    frame[10 + size] = '\n';
    Serial.write(frame, 11 + size);
}

void publish(NimBLECharacteristic* characteristic, uint8_t value) {
    characteristic->setValue(&value, 1);
    characteristic->notify();
}

void setState(uint8_t value) {
    state = value;
    serialFrame(STATE, &state, 1);
    if (bleRunning) publish(bleState, state);
}

void error(Transport transport, uint8_t code) {
    if (transport == Transport::Serial) serialFrame(ERROR, &code, 1);
    else if (bleRunning) publish(bleError, code);
}

void result(Transport transport, uint8_t command, std::initializer_list<String> fields) {
    uint8_t data[255] = {command, 0};
    size_t size = 2;
    for (const String& field : fields) {
        if (size + 1 + field.length() >= sizeof(data)) return;
        data[size++] = field.length();
        memcpy(data + size, field.c_str(), field.length());
        size += field.length();
    }
    data[1] = size - 2;
    if (transport == Transport::Serial) {
        serialFrame(RESULT, data, size);
    } else if (bleRunning) {
        data[size] = checksum(data, size);
        bleResult->setValue(data, size + 1);
        bleResult->notify();
    }
}

class RpcCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* characteristic, NimBLEConnInfo&) override {
        const auto& value = characteristic->getValue();
        Packet packet{};
        if (value.size() > sizeof(packet.bytes)) return;
        packet.size = value.size();
        memcpy(packet.bytes, value.data(), packet.size);
        xQueueSend(blePackets, &packet, 0);
    }
};

RpcCallbacks rpcCallbacks;

void startBle() {
    if (bleRunning || !blePackets) return;
    NimBLEDevice::init("CYDraw");
    NimBLEServer* server = NimBLEDevice::createServer();
    server->advertiseOnDisconnect(true);
    NimBLEService* service = server->createService(SERVICE);
    bleState = service->createCharacteristic("00467768-6228-2272-4663-277478268001",
                                            NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
    bleError = service->createCharacteristic("00467768-6228-2272-4663-277478268002",
                                            NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
    auto* rpc = service->createCharacteristic("00467768-6228-2272-4663-277478268003",
                                               NIMBLE_PROPERTY::WRITE);
    bleResult = service->createCharacteristic("00467768-6228-2272-4663-277478268004",
                                              NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
    auto* capabilities = service->createCharacteristic(
        "00467768-6228-2272-4663-277478268005", NIMBLE_PROPERTY::READ);
    uint8_t zero = 0;
    bleState->setValue(&state, 1);
    bleError->setValue(&zero, 1);
    capabilities->setValue(&zero, 1);
    rpc->setCallbacks(&rpcCallbacks);
    service->start();
    auto* advertising = NimBLEDevice::getAdvertising();
    advertising->addServiceUUID(SERVICE);
    advertising->enableScanResponse(true);
    advertising->setName("CYDraw");
    advertising->start();
    bleRunning = true;
}

void recoverWiFi() {
    if (ssid.length()) WiFi.begin(ssid.c_str(), password.c_str());
    else WiFi.disconnect();
}

void handleRpc(Transport transport, const uint8_t* data, size_t size) {
    if (transport == Transport::Ble) {
        if (size < 3 || checksum(data, size - 1) != data[size - 1]) {
            error(transport, INVALID_RPC);
            return;
        }
        --size;
    }
    if (size < 2 || data[1] != size - 2 || (data[0] != WIFI_SETTINGS && size != 2)) {
        error(transport, INVALID_RPC);
        return;
    }

    switch (data[0]) {
        case WIFI_SETTINGS: {
            if (size < 4 || !data[2] || data[2] > 32 || 3u + data[2] >= size) {
                error(transport, INVALID_RPC);
                return;
            }
            size_t passOffset = 3 + data[2];
            if (data[passOffset] > 64 || passOffset + 1 + data[passOffset] != size ||
                memchr(data + 3, 0, data[2]) ||
                memchr(data + passOffset + 1, 0, data[passOffset])) {
                error(transport, INVALID_RPC);
                return;
            }
            pendingSsid = String(reinterpret_cast<const char*>(data + 3), data[2]);
            pendingPassword = String(reinterpret_cast<const char*>(data + passOffset + 1),
                                     data[passOffset]);
            pendingTransport = transport;
            attempting = true;
            startedAt = millis();
            error(transport, 0);
            setState(PROVISIONING);
            WiFi.disconnect();
            WiFi.begin(pendingSsid.c_str(), pendingPassword.c_str());
            break;
        }
        case GET_STATE:
            if (transport == Transport::Serial) serialFrame(STATE, &state, 1);
            else error(transport, UNKNOWN_RPC);
            break;
        case GET_INFO:
            if (transport == Transport::Serial) {
                result(transport, GET_INFO, {"CYDraw", String(FW_VERSION), "ESP32", "CYDraw"});
            } else error(transport, UNKNOWN_RPC);
            break;
        case GET_NETWORKS:
            if (transport != Transport::Serial) error(transport, UNKNOWN_RPC);
            else if (!scanPending) {
                scanPending = WiFi.scanNetworks(true) != WIFI_SCAN_FAILED;
                if (!scanPending) result(transport, GET_NETWORKS, {});
            }
            break;
        default:
            error(transport, UNKNOWN_RPC);
    }
}

void readSerial() {
    static uint8_t frame[266];
    static size_t size = 0;
    static unsigned long lastByte = 0;
    for (int remaining = Serial.available(); remaining > 0; --remaining) {
        if (millis() - lastByte > 100) size = 0;
        lastByte = millis();
        uint8_t byte = Serial.read();
        if (size < 6 && byte != HEADER[size]) size = 0;
        if (size == 0 && byte != HEADER[0]) continue;
        frame[size++] = byte;
        if (size == 7 && frame[6] != 1) size = 0;
        if (size >= 10 && size == 10u + frame[8]) {
            if (frame[7] == RPC) {
                if (checksum(frame, size - 1) == frame[size - 1]) {
                    handleRpc(Transport::Serial, frame + 9, frame[8]);
                } else error(Transport::Serial, INVALID_RPC);
            }
            size = 0;
        }
    }
}
}  // namespace

void beginProvisioning(const char* setupUrl) {
    installUrl = setupUrl;
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    prefs.begin("cydraw", false);
    // Store both fields in one NVS entry so a power loss cannot mix credentials.
    Credentials saved{};
    if (prefs.getBytesLength("wifi") == sizeof(saved) &&
        prefs.getBytes("wifi", &saved, sizeof(saved)) == sizeof(saved)) {
        saved.ssid[sizeof(saved.ssid) - 1] = 0;
        saved.password[sizeof(saved.password) - 1] = 0;
        ssid = saved.ssid;
        password = saved.password;
    }
    blePackets = xQueueCreate(4, sizeof(Packet));
    setupNeeded = ssid.isEmpty();
    startedAt = millis();
    recoverWiFi();
}

void pollProvisioning() {
    readSerial();
    Packet packet;
    if (bleRunning && xQueueReceive(blePackets, &packet, 0) == pdTRUE) {
        handleRpc(Transport::Ble, packet.bytes, packet.size);
    }

    if (scanPending) {
        int count = WiFi.scanComplete();
        if (count != WIFI_SCAN_RUNNING) {
            for (int i = 0; i < count; ++i) {
                result(Transport::Serial, GET_NETWORKS, {WiFi.SSID(i), String(WiFi.RSSI(i)),
                    WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "NO" : "YES"});
            }
            result(Transport::Serial, GET_NETWORKS, {});
            WiFi.scanDelete();
            scanPending = false;
        }
    }

    bool connected = WiFi.status() == WL_CONNECTED;
    if (attempting && connected && WiFi.SSID() == pendingSsid) {
        attempting = false;
        Credentials saved{};
        pendingSsid.toCharArray(saved.ssid, sizeof(saved.ssid));
        pendingPassword.toCharArray(saved.password, sizeof(saved.password));
        if (prefs.putBytes("wifi", &saved, sizeof(saved)) != sizeof(saved)) {
            error(pendingTransport, UNABLE_TO_CONNECT);
            recoverWiFi();
            connected = false;
        } else {
            ssid = pendingSsid;
            password = pendingPassword;
            setState(PROVISIONED);
            result(pendingTransport, WIFI_SETTINGS, {installUrl});
            // Give a BLE client time to receive the result before disconnecting.
            if (bleRunning) delay(200);
        }
    } else if (attempting && millis() - startedAt >= CONNECT_TIMEOUT) {
        attempting = false;
        error(pendingTransport, UNABLE_TO_CONNECT);
        recoverWiFi();
        connected = false;
    }

    if (connected && !attempting) {
        setupNeeded = false;
        if (state != PROVISIONED) setState(PROVISIONED);
        if (bleRunning) {
            NimBLEDevice::deinit(true);
            xQueueReset(blePackets);
            bleRunning = false;
        }
    } else if (!attempting) {
        if (wasConnected) startedAt = millis();
        if (state != AUTHORIZED) setState(AUTHORIZED);
        if (ssid.isEmpty() || millis() - startedAt >= CONNECT_TIMEOUT) setupNeeded = true;
        if (setupNeeded) startBle();
    }
    wasConnected = connected && !attempting;
}

bool wifiSetupNeeded() {
    return setupNeeded;
}
