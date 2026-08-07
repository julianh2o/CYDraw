#include <Arduino.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <WiFi.h>
#include <HTTPClient.h>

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

// Toolbar
constexpr int TOOLBAR_HEIGHT = 28;
constexpr int CANVAS_HEIGHT = SCREEN_HEIGHT - TOOLBAR_HEIGHT;
constexpr int BUTTON_COUNT = 12;  // 3 sizes + 8 colors + 1 clear
constexpr int BUTTON_WIDTH = SCREEN_WIDTH / BUTTON_COUNT;

// Brush sizes
constexpr uint8_t BRUSH_SIZES[] = {1, 3, 8};
constexpr int BRUSH_SIZE_COUNT = 3;

// Color palette
constexpr uint16_t COLORS[] = {
    TFT_WHITE, TFT_RED, TFT_ORANGE, TFT_YELLOW,
    TFT_GREEN, TFT_CYAN, TFT_BLUE, TFT_MAGENTA
};
constexpr int COLOR_COUNT = 8;

// Current brush settings
uint8_t brushSize = 3;
uint16_t brushColor = TFT_WHITE;

// Stroke buffer
constexpr size_t MAX_POINTS = 500;
struct Point {
    uint16_t x;
    uint16_t y;
};
Point strokeBuffer[MAX_POINTS];
size_t strokeCount = 0;

// Timing
unsigned long lastTouchTime = 0;
unsigned long lastSyncTime = 0;
constexpr unsigned long IDLE_FLUSH_MS = 500;
constexpr unsigned long SYNC_INTERVAL_MS = 3000;
bool needsFlush = false;

// Server sync state
uint32_t serverVersion = 0;

// Touch debounce for toolbar
unsigned long lastToolbarTap = 0;
constexpr unsigned long TOOLBAR_DEBOUNCE_MS = 200;

// Interpolation state
int lastDrawX = -1;
int lastDrawY = -1;
bool hasLastPoint = false;

// Forward declarations
void addPoint(uint16_t x, uint16_t y);
void flushStrokes();

int mapTouchX(int x) {
    return map(x, 200, 3800, 0, SCREEN_WIDTH);
}

int mapTouchY(int y) {
    return map(y, 200, 3800, 0, SCREEN_HEIGHT);
}

// Draw interpolated line between two points
void drawInterpolatedLine(int x0, int y0, int x1, int y1) {
    int dx = abs(x1 - x0);
    int dy = abs(y1 - y0);
    int dist = max(dx, dy);

    if (dist == 0) {
        tft.fillCircle(x0, y0, brushSize, brushColor);
        addPoint(x0, y0);
        return;
    }

    // Step size based on brush - smaller brush needs more points
    int step = max(1, brushSize / 2);

    for (int i = 0; i <= dist; i += step) {
        int x = x0 + (x1 - x0) * i / dist;
        int y = y0 + (y1 - y0) * i / dist;
        tft.fillCircle(x, y, brushSize, brushColor);
        addPoint(x, y);
    }

    // Always draw the end point
    tft.fillCircle(x1, y1, brushSize, brushColor);
    addPoint(x1, y1);
}

void drawToolbar() {
    int x = 0;
    int y = CANVAS_HEIGHT;

    // Draw brush size buttons
    for (int i = 0; i < BRUSH_SIZE_COUNT; i++) {
        uint16_t bg = (BRUSH_SIZES[i] == brushSize) ? TFT_DARKGREY : TFT_BLACK;
        tft.fillRect(x, y, BUTTON_WIDTH, TOOLBAR_HEIGHT, bg);
        tft.drawRect(x, y, BUTTON_WIDTH, TOOLBAR_HEIGHT, TFT_WHITE);
        // Draw size indicator circle
        tft.fillCircle(x + BUTTON_WIDTH / 2, y + TOOLBAR_HEIGHT / 2, BRUSH_SIZES[i], TFT_WHITE);
        x += BUTTON_WIDTH;
    }

    // Draw color buttons
    for (int i = 0; i < COLOR_COUNT; i++) {
        tft.fillRect(x, y, BUTTON_WIDTH, TOOLBAR_HEIGHT, COLORS[i]);
        if (COLORS[i] == brushColor) {
            tft.drawRect(x + 2, y + 2, BUTTON_WIDTH - 4, TOOLBAR_HEIGHT - 4, TFT_BLACK);
            tft.drawRect(x + 3, y + 3, BUTTON_WIDTH - 6, TOOLBAR_HEIGHT - 6, TFT_WHITE);
        }
        x += BUTTON_WIDTH;
    }

    // Draw clear button with X
    tft.fillRect(x, y, BUTTON_WIDTH, TOOLBAR_HEIGHT, TFT_DARKGREY);
    tft.drawRect(x, y, BUTTON_WIDTH, TOOLBAR_HEIGHT, TFT_RED);
    int pad = 4;
    tft.drawLine(x + pad, y + pad, x + BUTTON_WIDTH - pad, y + TOOLBAR_HEIGHT - pad, TFT_RED);
    tft.drawLine(x + BUTTON_WIDTH - pad, y + pad, x + pad, y + TOOLBAR_HEIGHT - pad, TFT_RED);
}

void clearCanvas() {
    // Clear local canvas
    tft.fillRect(0, 0, SCREEN_WIDTH, CANVAS_HEIGHT, TFT_BLACK);

    // Send DELETE to server
    String url = String(SERVER_HOST) + "/strokes";
    HTTPClient http;
    http.begin(url);
    http.sendRequest("DELETE");
    http.end();

    // Reset local state
    strokeCount = 0;
    needsFlush = false;
    serverVersion++;

    Serial.println("Canvas cleared");
}

bool handleToolbarTouch(int x, int y) {
    if (y < CANVAS_HEIGHT) return false;

    unsigned long now = millis();
    if (now - lastToolbarTap < TOOLBAR_DEBOUNCE_MS) return true;
    lastToolbarTap = now;

    int buttonIndex = x / BUTTON_WIDTH;

    if (buttonIndex < BRUSH_SIZE_COUNT) {
        // Brush size button - flush pending strokes first
        flushStrokes();
        brushSize = BRUSH_SIZES[buttonIndex];
        drawToolbar();
    } else if (buttonIndex < BRUSH_SIZE_COUNT + COLOR_COUNT) {
        // Color button - flush pending strokes first
        flushStrokes();
        brushColor = COLORS[buttonIndex - BRUSH_SIZE_COUNT];
        drawToolbar();
    } else {
        // Clear button
        clearCanvas();
    }

    return true;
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

void renderStrokes(uint8_t* data, size_t len) {
    size_t offset = 0;
    while (offset + 5 <= len) {
        uint16_t color = data[offset] | (data[offset + 1] << 8);
        uint8_t size = data[offset + 2];
        uint16_t pointCount = data[offset + 3] | (data[offset + 4] << 8);
        offset += 5;

        for (uint16_t i = 0; i < pointCount && offset + 4 <= len; i++) {
            uint16_t x = data[offset] | (data[offset + 1] << 8);
            uint16_t y = data[offset + 2] | (data[offset + 3] << 8);
            offset += 4;
            tft.fillCircle(x, y, size, color);
        }
    }
}

void syncStrokes() {
    String url = String(SERVER_HOST) + "/strokes?since=" + String(serverVersion);

    HTTPClient http;
    http.begin(url);
    int httpCode = http.GET();

    if (httpCode != 200) {
        http.end();
        return;
    }

    int len = http.getSize();
    if (len < 4) {
        http.end();
        return;
    }

    uint8_t* data = (uint8_t*)malloc(len);
    if (!data) {
        http.end();
        return;
    }

    WiFiClient* stream = http.getStreamPtr();
    size_t bytesRead = 0;
    while (bytesRead < len && http.connected()) {
        size_t available = stream->available();
        if (available) {
            size_t toRead = min(available, (size_t)(len - bytesRead));
            stream->readBytes(data + bytesRead, toRead);
            bytesRead += toRead;
        }
        delay(1);
    }
    http.end();

    if (bytesRead < 4) {
        free(data);
        return;
    }

    uint32_t newVersion = data[0] | (data[1] << 8) | (data[2] << 16) | (data[3] << 24);

    // Check if server was cleared (version jumped but no stroke data)
    if (newVersion > serverVersion && bytesRead == 4) {
        // Server was cleared, clear local canvas
        tft.fillRect(0, 0, SCREEN_WIDTH, CANVAS_HEIGHT, TFT_BLACK);
        Serial.println("Server cleared, syncing");
    } else if (bytesRead > 4) {
        renderStrokes(data + 4, bytesRead - 4);
        Serial.printf("Synced %d bytes, v%d -> v%d\n", bytesRead - 4, serverVersion, newVersion);
    }

    serverVersion = newVersion;
    free(data);
}

void flushStrokes() {
    if (strokeCount == 0) return;

    size_t payloadSize = 5 + (strokeCount * 4);
    uint8_t* payload = (uint8_t*)malloc(payloadSize);
    if (!payload) {
        strokeCount = 0;
        return;
    }

    payload[0] = brushColor & 0xFF;
    payload[1] = (brushColor >> 8) & 0xFF;
    payload[2] = brushSize;
    payload[3] = strokeCount & 0xFF;
    payload[4] = (strokeCount >> 8) & 0xFF;

    size_t offset = 5;
    for (size_t i = 0; i < strokeCount; i++) {
        payload[offset++] = strokeBuffer[i].x & 0xFF;
        payload[offset++] = (strokeBuffer[i].x >> 8) & 0xFF;
        payload[offset++] = strokeBuffer[i].y & 0xFF;
        payload[offset++] = (strokeBuffer[i].y >> 8) & 0xFF;
    }

    String url = String(SERVER_HOST) + "/strokes";
    HTTPClient http;
    http.begin(url);
    http.addHeader("Content-Type", "application/octet-stream");
    int httpCode = http.POST(payload, payloadSize);
    http.end();

    Serial.printf("Flushed %d points, HTTP %d\n", strokeCount, httpCode);

    free(payload);
    strokeCount = 0;
    needsFlush = false;
    serverVersion++;
}

void addPoint(uint16_t x, uint16_t y) {
    if (strokeCount < MAX_POINTS) {
        strokeBuffer[strokeCount].x = x;
        strokeBuffer[strokeCount].y = y;
        strokeCount++;
        needsFlush = true;
    } else {
        flushStrokes();
        addPoint(x, y);
    }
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
    drawToolbar();
    syncStrokes();

    Serial.println("CYDraw ready");
}

void loop() {
    unsigned long now = millis();

    if (touch.touched()) {
        TS_Point p = touch.getPoint();

        int x = mapTouchX(p.x);
        int y = mapTouchY(p.y);

        x = constrain(x, 0, SCREEN_WIDTH - 1);
        y = constrain(y, 0, SCREEN_HEIGHT - 1);

        if (!handleToolbarTouch(x, y)) {
            // Drawing on canvas
            if (y < CANVAS_HEIGHT) {
                if (hasLastPoint) {
                    // Interpolate from last point
                    drawInterpolatedLine(lastDrawX, lastDrawY, x, y);
                } else {
                    // First point of stroke
                    tft.fillCircle(x, y, brushSize, brushColor);
                    addPoint(x, y);
                }
                lastDrawX = x;
                lastDrawY = y;
                hasLastPoint = true;
                lastTouchTime = now;
            }
        }
    } else {
        // Touch released - reset interpolation state
        hasLastPoint = false;

        if (needsFlush && (now - lastTouchTime > IDLE_FLUSH_MS)) {
            flushStrokes();
        }
    }

    if (now - lastSyncTime > SYNC_INTERVAL_MS) {
        syncStrokes();
        lastSyncTime = now;
    }

    delay(10);
}
