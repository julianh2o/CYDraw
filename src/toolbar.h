#pragma once
// Toolbar layout and drawing. Templated on the display type so the same code
// can render to TFT_eSPI on the device and to a pixel buffer in host previews.

#include <stdint.h>
#include <math.h>

namespace toolbar {

constexpr int SCREEN_WIDTH = 320;
constexpr int SCREEN_HEIGHT = 240;
constexpr int HEIGHT = 28;
constexpr int TOP = SCREEN_HEIGHT - HEIGHT;

// RGB565, same values as TFT_eSPI's TFT_* constants.
constexpr uint16_t BLACK = 0x0000;
constexpr uint16_t WHITE = 0xFFFF;
constexpr uint16_t RED = 0xF800;
constexpr uint16_t ORANGE = 0xFDA0;
constexpr uint16_t YELLOW = 0xFFE0;
constexpr uint16_t GREEN = 0x07E0;
constexpr uint16_t CYAN = 0x07FF;
constexpr uint16_t BLUE = 0x001F;
constexpr uint16_t MAGENTA = 0xF81F;
constexpr uint16_t DARKGREY = 0x7BEF;

constexpr uint8_t BRUSH_SIZES[] = {1, 3, 8};
constexpr int BRUSH_SIZE_COUNT = 3;
// Black on the black canvas works as an eraser.
constexpr uint16_t COLORS[] = {WHITE, BLACK, RED, ORANGE, YELLOW, GREEN, CYAN, BLUE, MAGENTA};
constexpr int COLOR_COUNT = 9;

enum Button : int {
    FIRST_SIZE = 0,
    FIRST_COLOR = BRUSH_SIZE_COUNT,
    UNDO = BRUSH_SIZE_COUNT + COLOR_COUNT,
    REDO,
    CLEAR,
    BUTTON_COUNT
};

// 21px buttons; the last (clear) one takes the leftover pixels.
constexpr int BUTTON_WIDTH = SCREEN_WIDTH / BUTTON_COUNT;

inline int buttonX(int index) { return index * BUTTON_WIDTH; }
inline int buttonWidth(int index) {
    return index == BUTTON_COUNT - 1 ? SCREEN_WIDTH - buttonX(index) : BUTTON_WIDTH;
}
inline int buttonAt(int x) {
    int index = x / BUTTON_WIDTH;
    return index >= BUTTON_COUNT ? BUTTON_COUNT - 1 : index;
}

// Curved arrow: an arc over the top with the head on the left (undo) or
// mirrored with the head on the right (redo).
template <class G>
void drawCurvedArrow(G& g, int x, int y, int w, int h, bool redo, uint16_t color) {
    const int cx = x + w / 2;
    const int cy = y + h / 2 + 3;
    const int r = 6;
    const float pi = 3.14159265f;
    for (int t = 0; t < 2; t++) {
        int rr = r - t;
        int px = 0, py = 0;
        for (int step = 0; step <= 16; step++) {
            float a = pi + pi * step / 16.0f;  // left, over the top, to the right
            int ax = cx + (int)lroundf(rr * cosf(a));
            int ay = cy + (int)lroundf(rr * sinf(a));
            if (redo) ax = 2 * cx - ax;
            if (step) g.drawLine(px, py, ax, ay, color);
            px = ax;
            py = ay;
        }
    }
    // Arrow head at the starting end of the arc, pointing down.
    int hx = redo ? cx + r : cx - r;
    g.fillTriangle(hx - 4, cy - 1, hx + 3, cy - 1, hx - (redo ? 0 : 1), cy + 4, color);
}

// Trash can: lid with a handle, tapered body with two ribs.
template <class G>
void drawTrashCan(G& g, int x, int y, int w, int h, uint16_t color) {
    const int cx = x + w / 2;
    const int top = y + 5;
    // Handle
    g.drawRect(cx - 3, top, 7, 3, color);
    // Lid
    g.fillRect(cx - 8, top + 3, 17, 2, color);
    // Body
    const int bodyTop = top + 6;
    const int bodyBottom = y + h - 5;
    g.drawLine(cx - 6, bodyTop, cx - 5, bodyBottom, color);
    g.drawLine(cx + 6, bodyTop, cx + 5, bodyBottom, color);
    g.drawLine(cx - 5, bodyBottom, cx + 5, bodyBottom, color);
    // Ribs
    g.drawLine(cx - 2, bodyTop + 2, cx - 2, bodyBottom - 2, color);
    g.drawLine(cx + 2, bodyTop + 2, cx + 2, bodyBottom - 2, color);
}

template <class G>
void drawButton(G& g, int index, uint8_t brushSize, uint16_t brushColor, bool pressed = false) {
    const int x = buttonX(index), y = TOP, w = buttonWidth(index), h = HEIGHT;
    if (index < FIRST_COLOR) {
        uint8_t size = BRUSH_SIZES[index];
        g.fillRect(x, y, w, h, pressed ? WHITE : (size == brushSize ? DARKGREY : BLACK));
        g.drawRect(x, y, w, h, WHITE);
        g.fillCircle(x + w / 2, y + h / 2, size, pressed ? BLACK : WHITE);
    } else if (index < UNDO) {
        uint16_t color = COLORS[index - FIRST_COLOR];
        g.fillRect(x, y, w, h, color);
        // Black would vanish into the toolbar, so give it a visible edge.
        if (color == BLACK) g.drawRect(x, y, w, h, DARKGREY);
        if (color == brushColor) {
            g.drawRect(x + 2, y + 2, w - 4, h - 4, color == BLACK ? WHITE : BLACK);
            g.drawRect(x + 3, y + 3, w - 6, h - 6, color == BLACK ? DARKGREY : WHITE);
        }
    } else if (index == UNDO || index == REDO) {
        uint16_t bg = pressed ? WHITE : BLACK;
        uint16_t fg = pressed ? BLACK : WHITE;
        g.fillRect(x, y, w, h, bg);
        g.drawRect(x, y, w, h, WHITE);
        drawCurvedArrow(g, x, y, w, h, index == REDO, fg);
    } else {
        g.fillRect(x, y, w, h, pressed ? RED : BLACK);
        g.drawRect(x, y, w, h, RED);
        drawTrashCan(g, x, y, w, h, pressed ? BLACK : RED);
    }
}

template <class G>
void draw(G& g, uint8_t brushSize, uint16_t brushColor) {
    for (int i = 0; i < BUTTON_COUNT; i++) drawButton(g, i, brushSize, brushColor);
}

}  // namespace toolbar
