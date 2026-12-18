#pragma once
#include "toolbar.h"

namespace clear_prompt {
constexpr int CLEAR_X = 158, CANCEL_X = 236;
enum Action { Pass, Consume, Cancel, Confirm };

class Prompt {
    bool visible = false;
    bool held = false;
public:
    bool active() const { return visible; }
    void open() { visible = held = true; }
    void release() { held = false; }
    Action press(int x, int y) {
        if (held) return Consume;
        if (!visible) return Pass;
        held = true; // No dragging into a choice or through to the canvas.
        if (y < toolbar::TOP || x < CLEAR_X) return Consume;
        visible = false;
        return x < CANCEL_X ? Confirm : Cancel;
    }
};

template<class G>
void draw(G& g) {
    const int y = toolbar::TOP;
    g.fillRect(0, y, CLEAR_X, toolbar::HEIGHT, toolbar::BLACK);
    g.setTextColor(toolbar::WHITE, toolbar::BLACK);
    g.drawString("Clear for everyone?", 3, y + 6, 2);
    g.fillRect(CLEAR_X, y, CANCEL_X - CLEAR_X, toolbar::HEIGHT, toolbar::RED);
    g.setTextColor(toolbar::WHITE, toolbar::RED);
    g.drawString("Clear", CLEAR_X + 16, y + 6, 2);
    g.fillRect(CANCEL_X, y, toolbar::SCREEN_WIDTH - CANCEL_X, toolbar::HEIGHT, toolbar::DARKGREY);
    g.setTextColor(toolbar::WHITE, toolbar::DARKGREY);
    g.drawString("Cancel", CANCEL_X + 14, y + 6, 2);
    g.setTextColor(toolbar::WHITE, toolbar::BLACK);
}
}
