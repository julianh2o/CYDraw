#include "../src/clear_prompt.h"
#include <cassert>

int main() {
    using namespace clear_prompt;
    Prompt prompt;
    const int y = toolbar::TOP;
    assert(prompt.press(10, 10) == Pass);
    prompt.open();
    assert(prompt.press(CLEAR_X, y) == Consume); // opening touch slides left
    prompt.release();
    assert(prompt.press(20, 20) == Consume); // canvas tap while modal
    assert(prompt.press(CLEAR_X, y) == Consume); // drag into Clear
    assert(prompt.active());
    prompt.release();
    assert(prompt.press(CANCEL_X, y) == Cancel);
    assert(!prompt.active());
    assert(prompt.press(20, 20) == Consume); // no stray dot
    prompt.release();
    assert(prompt.press(20, 20) == Pass);
    prompt.open();
    prompt.release();
    assert(prompt.press(CANCEL_X - 1, y) == Confirm);
    assert(!prompt.active());
    assert(prompt.press(CANCEL_X - 1, y) == Consume); // no duplicate action
    prompt.release();
    assert(prompt.press(20, 20) == Pass);
}
