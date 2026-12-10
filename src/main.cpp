#include <Arduino.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <WiFi.h>
#include <WebSocketsClient.h>

#include "config.h"

// Display
TFT_eSPI tft = TFT_eSPI();

// Touch
#define TOUCH_CS 33
#define TOUCH_IRQ 36
SPIClass touchSPI(VSPI);
XPT2046_Touchscreen touch(TOUCH_CS, TOUCH_IRQ);

// Screen dimensions
constexpr int SCREEN_WIDTH = 320;
constexpr int SCREEN_HEIGHT = 240;
constexpr int TOOLBAR_HEIGHT = 28;
constexpr int CANVAS_HEIGHT = SCREEN_HEIGHT - TOOLBAR_HEIGHT;
constexpr int BUTTON_COUNT = 12;
constexpr int BUTTON_WIDTH = SCREEN_WIDTH / BUTTON_COUNT;

// Brush sizes and colors
constexpr uint8_t BRUSH_SIZES[] = {1, 3, 8};
constexpr int BRUSH_SIZE_COUNT = 3;
constexpr uint16_t COLORS[] = {
    TFT_WHITE, TFT_RED, TFT_ORANGE, TFT_YELLOW,
    TFT_GREEN, TFT_CYAN, TFT_BLUE, TFT_MAGENTA
};
constexpr int COLOR_COUNT = 8;

uint8_t brushSize = 3;
uint16_t brushColor = TFT_WHITE;

// Message types
constexpr uint8_t MSG_STROKE = 0x01;
constexpr uint8_t MSG_CLEAR = 0x02;
constexpr uint8_t MSG_SYNC = 0x03;

// Stroke buffer
constexpr size_t MAX_POINTS = 300;
struct Point { uint16_t x, y; };
Point strokePoints[MAX_POINTS];
uint16_t strokePointCount = 0;
uint16_t strokeColor = TFT_WHITE;
uint8_t strokeBrushSize = 3;
bool strokeInProgress = false;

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
    String url = SERVER_HOST;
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
        strokePoints[0] = seed;
        strokePointCount = 1;
    }

    strokePoints[strokePointCount++] = {x, y};
}

void sendStroke() {
    if (strokePointCount == 0) return;

    uint8_t buffer[MAX_MSG_SIZE];
    size_t dataSize = 6 + (size_t)strokePointCount * 4;  // msg_type + header + points

    buffer[0] = MSG_STROKE;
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
    int x = 0, y = CANVAS_HEIGHT;
    for (int i = 0; i < BRUSH_SIZE_COUNT; i++) {
        uint16_t bg = (BRUSH_SIZES[i] == brushSize) ? TFT_DARKGREY : TFT_BLACK;
        tft.fillRect(x, y, BUTTON_WIDTH, TOOLBAR_HEIGHT, bg);
        tft.drawRect(x, y, BUTTON_WIDTH, TOOLBAR_HEIGHT, TFT_WHITE);
        tft.fillCircle(x + BUTTON_WIDTH/2, y + TOOLBAR_HEIGHT/2, BRUSH_SIZES[i], TFT_WHITE);
        x += BUTTON_WIDTH;
    }
    for (int i = 0; i < COLOR_COUNT; i++) {
        tft.fillRect(x, y, BUTTON_WIDTH, TOOLBAR_HEIGHT, COLORS[i]);
        if (COLORS[i] == brushColor) {
            tft.drawRect(x+2, y+2, BUTTON_WIDTH-4, TOOLBAR_HEIGHT-4, TFT_BLACK);
            tft.drawRect(x+3, y+3, BUTTON_WIDTH-6, TOOLBAR_HEIGHT-6, TFT_WHITE);
        }
        x += BUTTON_WIDTH;
    }
    tft.fillRect(x, y, BUTTON_WIDTH, TOOLBAR_HEIGHT, TFT_DARKGREY);
    tft.drawRect(x, y, BUTTON_WIDTH, TOOLBAR_HEIGHT, TFT_RED);
    int pad = 4;
    tft.drawLine(x+pad, y+pad, x+BUTTON_WIDTH-pad, y+TOOLBAR_HEIGHT-pad, TFT_RED);
    tft.drawLine(x+BUTTON_WIDTH-pad, y+pad, x+pad, y+TOOLBAR_HEIGHT-pad, TFT_RED);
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

    int buttonIndex = x / BUTTON_WIDTH;

    if (buttonIndex < BRUSH_SIZE_COUNT) {
        endStroke();
        brushSize = BRUSH_SIZES[buttonIndex];
        drawToolbar();
    } else if (buttonIndex < BRUSH_SIZE_COUNT + COLOR_COUNT) {
        endStroke();
        brushColor = COLORS[buttonIndex - BRUSH_SIZE_COUNT];
        drawToolbar();
    } else {
        clearCanvas();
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
                    renderStrokes(payload + 1, length - 1);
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

void connectWiFi() {
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.setCursor(10, 10);
    tft.print("Connecting to WiFi...");

    WiFi.begin(WIFI_SSID, WIFI_PASS);
    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
    }

    tft.fillScreen(TFT_BLACK);
    tft.setCursor(10, 10);
    tft.print("IP: ");
    tft.print(WiFi.localIP());
    delay(1000);
    tft.fillScreen(TFT_BLACK);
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

    Serial.println("CYDraw ready");
}

void loop() {
    webSocket.loop();

    // Release the queued-stroke hold once the sync landed (or after a
    // timeout, e.g. when the server canvas was empty and sent nothing).
    if (awaitSync && (gotMessageSinceConnect || millis() - connectedAt > SYNC_WAIT_MS)) {
        awaitSync = false;
    }
    if (!awaitSync) {
        flushQueue();
    }

    if (touch.touched()) {
        TS_Point p = touch.getPoint();
        int x = constrain(mapTouchX(p.x), 0, SCREEN_WIDTH - 1);
        int y = constrain(mapTouchY(p.y), 0, SCREEN_HEIGHT - 1);

        if (!handleToolbarTouch(x, y)) {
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
        if (hasLastPoint) {
            endStroke();
            hasLastPoint = false;
        }
    }

    delay(5);
}
