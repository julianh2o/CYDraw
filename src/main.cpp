#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>
#include <freertos/queue.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <WiFi.h>
#include <WebSocketsClient.h>

#include "provisioning.h"
#include "clear_prompt.h"

#ifndef SERVER_URL
#define SERVER_URL "https://cydraw.bawdyshop.space"
#endif

String serverUrl = SERVER_URL;
String installUrl;

// Display
TFT_eSPI tft = TFT_eSPI();

// Touch
#define TOUCH_CS 33
#define TOUCH_IRQ 36
SPIClass touchSPI(VSPI);
XPT2046_Touchscreen touch(TOUCH_CS, TOUCH_IRQ);

// Screen dimensions
constexpr int SCREEN_WIDTH = toolbar::SCREEN_WIDTH;
constexpr int SCREEN_HEIGHT = toolbar::SCREEN_HEIGHT;
constexpr int CANVAS_HEIGHT = toolbar::TOP;

uint8_t brushSize = 3;
uint16_t brushColor = TFT_WHITE;

// Message types
constexpr uint8_t MSG_STROKE = 0x01;
constexpr uint8_t MSG_CLEAR = 0x02;
constexpr uint8_t MSG_SYNC = 0x03;
constexpr uint8_t MSG_UNDO = 0x04;
constexpr uint8_t MSG_REDO = 0x05;
constexpr uint8_t MSG_STROKE_CONT = 0x06;  // later chunk of the same finger stroke

// Stroke buffer
constexpr size_t MAX_POINTS = 300;
struct Point { uint16_t x, y; };
Point strokePoints[MAX_POINTS];
uint16_t strokePointCount = 0;
uint16_t strokeColor = TFT_WHITE;
uint8_t strokeBrushSize = 3;
bool strokeInProgress = false;
bool strokeContinues = false;  // next chunk belongs to an already-sent stroke

// Outgoing message queue: strokes drawn while disconnected are kept here and
// flushed on reconnect. Bounded ring; oldest is dropped when full.
constexpr size_t QUEUE_SLOTS = 16;
constexpr size_t MAX_MSG_SIZE = 6 + MAX_POINTS * 4;  // header + points
struct QueuedMessage { uint16_t len; uint8_t data[MAX_MSG_SIZE]; };
QueuedMessage msgQueue[QUEUE_SLOTS];
size_t queueHead = 0;
size_t queueCount = 0;

// WebSocket
WebSocketsClient webSocket;
bool wsConnected = false;

// After (re)connect, wait for the server sync before flushing queued strokes
// so they land on top of the synced canvas.
bool awaitSync = false;
unsigned long connectedAt = 0;
bool gotMessageSinceConnect = false;
constexpr unsigned long SYNC_WAIT_MS = 3000;

// Server parsing
String serverHost = "";
int serverPort = 80;
String serverPath = "/ws";
bool useSSL = false;

// Touch state
clear_prompt::Prompt clearPrompt;
unsigned long lastToolbarTap = 0;
constexpr unsigned long TOOLBAR_DEBOUNCE_MS = 200;
int lastDrawX = -1, lastDrawY = -1;
bool hasLastPoint = false;

// Forward declarations
void sendStroke();
void renderStrokes(uint8_t* data, size_t len);
bool queueMessage(const uint8_t* data, size_t len);
void flushQueue();

void parseServerHost() {
    String url = serverUrl;
    if (url.startsWith("https://")) {
        url = url.substring(8);
        serverPort = 443;
        useSSL = true;
    } else if (url.startsWith("http://")) {
        url = url.substring(7);
        serverPort = 80;
        useSSL = false;
    }
    int slashPos = url.indexOf('/');
    if (slashPos > 0) {
        serverHost = url.substring(0, slashPos);
        serverPath = url.substring(slashPos) + "/ws";
    } else {
        serverHost = url;
        serverPath = "/ws";
    }
    // Stable per-device id so the server keeps each device's undo history
    // across reconnects.
    String mac = WiFi.macAddress();
    mac.replace(":", "");
    mac.toLowerCase();
    serverPath += "?v=" + String(FW_VERSION) + "&id=" + mac;
    int colonPos = serverHost.indexOf(':');
    if (colonPos > 0) {
        serverPort = serverHost.substring(colonPos + 1).toInt();
        serverHost = serverHost.substring(0, colonPos);
    }
    Serial.printf("WebSocket: %s:%d%s (SSL: %d)\n", serverHost.c_str(), serverPort, serverPath.c_str(), useSSL);
}

int mapTouchX(int x) { return map(x, 200, 3800, 0, SCREEN_WIDTH); }
int mapTouchY(int y) { return map(y, 200, 3800, 0, SCREEN_HEIGHT); }

void beginStroke() {
    strokeInProgress = true;
    strokeColor = brushColor;
    strokeBrushSize = brushSize;
    strokePointCount = 0;
    strokeContinues = false;
}

void endStroke() {
    if (strokeInProgress && strokePointCount > 0) {
        sendStroke();
    }
    strokeInProgress = false;
    strokePointCount = 0;
}

bool queueMessage(const uint8_t* data, size_t len) {
    if (len == 0 || len > MAX_MSG_SIZE) return false;
    if (queueCount == QUEUE_SLOTS) {
        Serial.println("Send queue full: dropping oldest message");
        queueHead = (queueHead + 1) % QUEUE_SLOTS;
        queueCount--;
    }
    size_t slot = (queueHead + queueCount) % QUEUE_SLOTS;
    memcpy(msgQueue[slot].data, data, len);
    msgQueue[slot].len = len;
    queueCount++;
    return true;
}

void flushQueue() {
    while (wsConnected && queueCount > 0) {
        QueuedMessage& m = msgQueue[queueHead];
        if (!webSocket.sendBIN(m.data, m.len)) break;  // socket full, retry next loop
        Serial.printf("Sent queued message: %d bytes\n", m.len);
        queueHead = (queueHead + 1) % QUEUE_SLOTS;
        queueCount--;
    }
}

void addPoint(uint16_t x, uint16_t y) {
    if (!strokeInProgress) return;

    // Thin: drop points closer than half a brush width to the last kept one.
    // The device still draws every point locally; only what we send is thinned.
    if (strokePointCount > 0) {
        Point* last = &strokePoints[strokePointCount - 1];
        int minDist = max(1, (int)strokeBrushSize / 2);
        int dx = (int)x - (int)last->x;
        int dy = (int)y - (int)last->y;
        if (dx * dx + dy * dy < minDist * minDist) return;
    }

    // Long strokes: when the buffer fills, send it as a chunk and seed the
    // next chunk with the last point so the chunks join without a gap.
    if (strokePointCount >= MAX_POINTS) {
        Point seed = strokePoints[strokePointCount - 1];
        sendStroke();
        strokeContinues = true;
        strokePoints[0] = seed;
        strokePointCount = 1;
    }

    strokePoints[strokePointCount++] = {x, y};
}

void sendStroke() {
    if (strokePointCount == 0) return;

    uint8_t buffer[MAX_MSG_SIZE];
    size_t dataSize = 6 + (size_t)strokePointCount * 4;  // msg_type + header + points

    buffer[0] = strokeContinues ? MSG_STROKE_CONT : MSG_STROKE;
    buffer[1] = strokeColor & 0xFF;
    buffer[2] = (strokeColor >> 8) & 0xFF;
    buffer[3] = strokeBrushSize;
    buffer[4] = strokePointCount & 0xFF;
    buffer[5] = (strokePointCount >> 8) & 0xFF;

    size_t off = 6;
    for (size_t i = 0; i < strokePointCount; i++) {
        buffer[off++] = strokePoints[i].x & 0xFF;
        buffer[off++] = (strokePoints[i].x >> 8) & 0xFF;
        buffer[off++] = strokePoints[i].y & 0xFF;
        buffer[off++] = (strokePoints[i].y >> 8) & 0xFF;
    }

    queueMessage(buffer, dataSize);
    Serial.printf("Queued stroke: %d points (%d pending)\n", strokePointCount, queueCount);
    strokePointCount = 0;
}

void sendClear() {
    uint8_t msg = MSG_CLEAR;
    queueMessage(&msg, 1);
    Serial.println("Queued clear");
}

// Undo/redo are applied by the server, which then resyncs every screen.
void sendHistory(uint8_t msg) {
    queueMessage(&msg, 1);
    Serial.println(msg == MSG_UNDO ? "Queued undo" : "Queued redo");
}

void drawInterpolatedLine(int x0, int y0, int x1, int y1) {
    int dx = abs(x1 - x0), dy = abs(y1 - y0);
    int dist = max(dx, dy);
    if (dist == 0) {
        tft.fillCircle(x0, y0, brushSize, brushColor);
        addPoint(x0, y0);
        return;
    }
    int step = max(1, brushSize / 2);
    for (int i = 0; i <= dist; i += step) {
        int x = x0 + (x1 - x0) * i / dist;
        int y = y0 + (y1 - y0) * i / dist;
        tft.fillCircle(x, y, brushSize, brushColor);
        addPoint(x, y);
    }
    tft.fillCircle(x1, y1, brushSize, brushColor);
    addPoint(x1, y1);
}

void drawToolbar() {
    if (clearPrompt.active()) clear_prompt::draw(tft);
    else toolbar::draw(tft, brushSize, brushColor);
}

// Brief inverted flash so momentary buttons (undo/redo/clear) feel like they took.
void flashButton(int index) {
    toolbar::drawButton(tft, index, brushSize, brushColor, true);
    delay(80);
    toolbar::drawButton(tft, index, brushSize, brushColor);
}

void renderStrokes(uint8_t* data, size_t len) {
    size_t offset = 0;
    while (offset + 5 <= len) {
        uint16_t color = data[offset] | (data[offset+1] << 8);
        uint8_t size = data[offset+2];
        uint16_t pointCount = data[offset+3] | (data[offset+4] << 8);
        offset += 5;
        for (uint16_t i = 0; i < pointCount && offset + 4 <= len; i++) {
            uint16_t x = data[offset] | (data[offset+1] << 8);
            uint16_t y = data[offset+2] | (data[offset+3] << 8);
            offset += 4;
            tft.fillCircle(x, y, size, color);
        }
    }
}

void clearCanvas() {
    endStroke();
    tft.fillRect(0, 0, SCREEN_WIDTH, CANVAS_HEIGHT, TFT_BLACK);
    sendClear();
}

bool handleToolbarTouch(int x, int y) {
    if (y < CANVAS_HEIGHT) return false;

    unsigned long now = millis();
    if (now - lastToolbarTap < TOOLBAR_DEBOUNCE_MS) return true;
    lastToolbarTap = now;

    int buttonIndex = toolbar::buttonAt(x);

    if (buttonIndex < toolbar::FIRST_COLOR) {
        endStroke();
        brushSize = toolbar::BRUSH_SIZES[buttonIndex];
        drawToolbar();
    } else if (buttonIndex < toolbar::UNDO) {
        endStroke();
        brushColor = toolbar::COLORS[buttonIndex - toolbar::FIRST_COLOR];
        drawToolbar();
    } else if (buttonIndex == toolbar::UNDO || buttonIndex == toolbar::REDO) {
        endStroke();
        sendHistory(buttonIndex == toolbar::UNDO ? MSG_UNDO : MSG_REDO);
        flashButton(buttonIndex);
    } else {
        endStroke();
        hasLastPoint = false;
        clearPrompt.open();
        drawToolbar();
    }
    return true;
}

void webSocketEvent(WStype_t type, uint8_t* payload, size_t length) {
    switch (type) {
        case WStype_DISCONNECTED:
            Serial.println("WebSocket disconnected");
            wsConnected = false;
            break;

        case WStype_CONNECTED:
            Serial.printf("WebSocket connected to %s\n", (char*)payload);
            wsConnected = true;
            // Hold queued strokes until the sync has arrived.
            awaitSync = true;
            gotMessageSinceConnect = false;
            connectedAt = millis();
            break;

        case WStype_BIN:
            if (length < 1) break;
            gotMessageSinceConnect = true;
            {
                uint8_t msgType = payload[0];
                if (msgType == MSG_STROKE && length > 1) {
                    tft.setViewport(0, 0, SCREEN_WIDTH, CANVAS_HEIGHT);
                    renderStrokes(payload + 1, length - 1);
                    tft.resetViewport();
                    Serial.printf("Received stroke: %d bytes\n", length - 1);
                } else if (msgType == MSG_CLEAR) {
                    tft.fillRect(0, 0, SCREEN_WIDTH, CANVAS_HEIGHT, TFT_BLACK);
                    drawToolbar();
                    Serial.println("Received clear");
                } else if (msgType == MSG_SYNC && length > 1) {
                    tft.fillRect(0, 0, SCREEN_WIDTH, CANVAS_HEIGHT, TFT_BLACK);
                    renderStrokes(payload + 1, length - 1);
                    drawToolbar();
                    Serial.printf("Received sync: %d bytes\n", length - 1);
                }
            }
            break;

        case WStype_ERROR:
            Serial.println("WebSocket error");
            break;

        default:
            break;
    }
}

void drawWiFiStatus(bool setupNeeded) {
    tft.fillScreen(TFT_BLACK);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.setCursor(10, 10);
    tft.printf("CYDraw v%d\n\n", FW_VERSION);
    if (setupNeeded) {
        tft.println("Set up WiFi: plug into USB and open");
        tft.println(installUrl);
        tft.println("or use Bluetooth.");
    } else {
        tft.println("Connecting to WiFi...");
    }
}

void connectWiFi() {
    beginProvisioning(installUrl.c_str());
    bool showSetup = wifiSetupNeeded();
    drawWiFiStatus(showSetup);
    while (WiFi.status() != WL_CONNECTED) {
        pollProvisioning();
        if (wifiSetupNeeded() != showSetup) {
            showSetup = wifiSetupNeeded();
            drawWiFiStatus(showSetup);
        }
        delay(5);
    }
    // Finish provisioning and release BLE before opening any TLS sockets.
    pollProvisioning();
    tft.fillScreen(TFT_BLACK);
}

constexpr unsigned long UPDATE_INTERVAL = 60000;
constexpr unsigned long UPDATE_IDLE = 30000;
unsigned long lastUpdateCheck;
unsigned long lastTouch;
unsigned long updateFailedAt;
bool updateFailed = false;
bool checkingVersion = false;
QueueHandle_t versionResults;
struct FirmwareRelease {
    int version;
    size_t size;
    char md5[33];
};
FirmwareRelease availableRelease{};

FirmwareRelease fetchVersion() {
    FirmwareRelease release{};
    HTTPClient http;
    WiFiClient plain;
    WiFiClientSecure secure;
    secure.setInsecure();
    secure.setHandshakeTimeout(3);
    http.setConnectTimeout(3000);
    http.setTimeout(3000);
    WiFiClient& client = useSSL ? static_cast<WiFiClient&>(secure) : plain;
    if (http.begin(client, serverUrl + "/version") && http.GET() == HTTP_CODE_OK &&
        http.getSize() > 0 && http.getSize() <= 256) {
        JsonDocument metadata;
        if (!deserializeJson(metadata, http.getString())) {
            int version = metadata["version"] | 0;
            size_t size = metadata["size"] | 0u;
            const char* md5 = metadata["md5"] | "";
            if (version > FW_VERSION && size > 0 && strlen(md5) == 32 &&
                strspn(md5, "0123456789abcdef") == 32) {
                release.version = version;
                release.size = size;
                memcpy(release.md5, md5, sizeof(release.md5));
            }
        }
    }
    http.end();
    return release;
}

void versionTask(void*) {
    FirmwareRelease release = fetchVersion();
    xQueueSend(versionResults, &release, 0);
    vTaskDelete(nullptr);
}

void checkForUpdate() {
    if (checkingVersion && xQueueReceive(versionResults, &availableRelease, 0) == pdTRUE) {
        checkingVersion = false;
    }
    if (WiFi.status() != WL_CONNECTED) return;

    unsigned long now = millis();
    if (!checkingVersion && now - lastUpdateCheck >= UPDATE_INTERVAL && versionResults) {
        lastUpdateCheck = now;
        checkingVersion = xTaskCreate(versionTask, "firmware-version", 8192,
                                      nullptr, 1, nullptr) == pdPASS;
    }

    if (checkingVersion || !availableRelease.version || strokeInProgress ||
        now - lastTouch < UPDATE_IDLE || awaitSync) return;
    flushQueue();
    if (queueCount) return;

    webSocket.disconnect();
    String url = serverUrl + "/firmware.bin?v=" + String(availableRelease.version) +
                 "&md5=" + availableRelease.md5 + "&size=" + String(availableRelease.size);
    tft.fillScreen(TFT_BLACK);
    tft.setCursor(10, 10);
    tft.printf("Updating to v%d", availableRelease.version);
    tft.drawRect(10, 35, 300, 16, TFT_WHITE);
    Serial.printf("OTA v%d, free heap: %u\n", availableRelease.version, ESP.getFreeHeap());
    httpUpdate.onProgress([](int done, int total) {
        if (total > 0) tft.fillRect(11, 36, int(298LL * done / total), 14, TFT_GREEN);
    });

    WiFiClient plain;
    WiFiClientSecure secure;
    secure.setInsecure();
    WiFiClient& client = useSSL ? static_cast<WiFiClient&>(secure) : plain;
    if (httpUpdate.update(client, url) == HTTP_UPDATE_OK) ESP.restart();

    String error = httpUpdate.getLastErrorString();
    Serial.printf("OTA failed: %.70s\n", error.c_str());
    tft.fillScreen(TFT_BLACK);
    tft.setCursor(10, 10);
    tft.println("Update failed");
    tft.println(error);
    updateFailedAt = millis();
    updateFailed = true;
    availableRelease = {};
    lastUpdateCheck = updateFailedAt;
}

void setup() {
    Serial.begin(115200);

    tft.init();
    tft.setRotation(1);
    tft.invertDisplay(true);
    tft.fillScreen(TFT_BLACK);

    pinMode(TFT_BL, OUTPUT);
    digitalWrite(TFT_BL, HIGH);

    touchSPI.begin(25, 39, 32, TOUCH_CS);
    touch.begin(touchSPI);
    touch.setRotation(1);

    while (serverUrl.endsWith("/")) serverUrl.remove(serverUrl.length() - 1);
    installUrl = serverUrl + "/install";
    connectWiFi();
    parseServerHost();
    drawToolbar();

    // Connect WebSocket
    if (useSSL) {
        webSocket.beginSSL(serverHost.c_str(), serverPort, serverPath.c_str());
    } else {
        webSocket.begin(serverHost.c_str(), serverPort, serverPath.c_str());
    }
    webSocket.onEvent(webSocketEvent);
    webSocket.setReconnectInterval(3000);
    webSocket.enableHeartbeat(15000, 3000, 2);

    lastUpdateCheck = millis() - (UPDATE_INTERVAL - 10000);
    lastTouch = millis();
    versionResults = xQueueCreate(1, sizeof(FirmwareRelease));
    Serial.printf("CYDraw ready, v%d\n", FW_VERSION);
}

void loop() {
    pollProvisioning();
    if (updateFailed) {
        if (millis() - updateFailedAt < 2000) {
            delay(5);
            return;
        }
        updateFailed = false;
        tft.fillScreen(TFT_BLACK);
        drawToolbar();
    }
    if (WiFi.status() == WL_CONNECTED) webSocket.loop();
    else if (wsConnected) webSocket.disconnect();

    // Release the queued-stroke hold once the sync landed (or after a
    // timeout, e.g. when the server canvas was empty and sent nothing).
    if (awaitSync && (gotMessageSinceConnect || millis() - connectedAt > SYNC_WAIT_MS)) {
        awaitSync = false;
    }
    if (!awaitSync) {
        flushQueue();
    }

    if (touch.touched()) {
        lastTouch = millis();
        TS_Point p = touch.getPoint();
        int x = constrain(mapTouchX(p.x), 0, SCREEN_WIDTH - 1);
        int y = constrain(mapTouchY(p.y), 0, SCREEN_HEIGHT - 1);

        auto action = clearPrompt.press(x, y);
        if (action == clear_prompt::Confirm || action == clear_prompt::Cancel) {
            if (action == clear_prompt::Confirm) clearCanvas();
            drawToolbar();
        } else if (action == clear_prompt::Pass && !handleToolbarTouch(x, y)) {
            if (y < CANVAS_HEIGHT) {
                if (!strokeInProgress) beginStroke();

                if (hasLastPoint) {
                    drawInterpolatedLine(lastDrawX, lastDrawY, x, y);
                } else {
                    tft.fillCircle(x, y, brushSize, brushColor);
                    addPoint(x, y);
                }
                lastDrawX = x;
                lastDrawY = y;
                hasLastPoint = true;
            }
        }
    } else {
        clearPrompt.release();
        if (hasLastPoint) {
            endStroke();
            hasLastPoint = false;
        }
    }

    checkForUpdate();
    delay(5);
}
