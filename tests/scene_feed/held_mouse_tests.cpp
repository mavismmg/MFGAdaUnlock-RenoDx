// SPDX-License-Identifier: MIT
// 32-bit games: when the panel's mouse is read from the device (held_mouse.h).
#include "game32/held_mouse.h"

#include <cstdio>

using namespace scene_feed::game32;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

struct Test {
  HeldMouse mouse;
  std::vector<Input> sent;
  uint64_t now = 1000;
  int32_t x = 30000, y = 30000;  // Windows' cursor
  bool inside = true;
  Test() { mouse.Open(x, y); }
  void Frame(int count = 1) {
    for (int i = 0; i < count; ++i) { now += 16; mouse.Frame(inside, x, y, now, [&](const Input& one) { sent.push_back(one); }); }
  }
  bool Message(uint32_t what) { return mouse.Message({what, 0, uint32_t(now), x, y}); }
  int Count(uint32_t what) const { return int(std::count_if(sent.begin(), sent.end(), [&](const Input& one) { return one.message == what; })); }
};

int main() {
  {  // an ordinary game: every move and click has its message, the device is never used
    Test t;
    for (int i = 0; i < 200; ++i) {
      t.mouse.Moved(50, 0, 5, t.now);
      t.x += 50;
      CHECK(t.Message(kMouseMove));
      if (i % 20 == 5) { t.mouse.Pressed(kLeftDown, 0, t.now); CHECK(t.Message(i % 40 == 5 ? kLeftDown : kLeftTwice)); }
      if (i % 20 == 9) { t.mouse.Pressed(kLeftUp, 0, t.now); CHECK(t.Message(kLeftUp)); }
      t.Frame();
    }
    CHECK(t.sent.empty() && !t.mouse.Held());
  }
  {  // one move, one message, and a click
    Test t;
    t.mouse.Moved(5000, 0, 50, t.now);
    t.x += 5000;
    CHECK(t.Message(kMouseMove));
    t.mouse.Pressed(kLeftDown, 0, t.now);
    CHECK(t.Message(kLeftDown));
    t.Frame(60);
    CHECK(t.sent.empty() && !t.mouse.Held());
  }
  {  // the message is some frames behind the device, and behind Windows' cursor
    Test t;
    t.mouse.Moved(5000, 0, 50, t.now);
    t.x += 5000;
    t.Frame(3);
    CHECK(t.Message(kMouseMove));
    t.mouse.Pressed(kLeftDown, 0, t.now);
    t.Frame();
    CHECK(t.Message(kLeftDown));
    t.Frame(60);
    CHECK(t.sent.empty() && !t.mouse.Held() && t.mouse.X() == t.x);
  }
  {  // slow frames: the message comes 200 ms after the device
    Test t;
    t.mouse.Moved(500, 0, 50, t.now);
    t.Frame(12);
    t.x += 500;
    CHECK(t.Message(kMouseMove));
    t.x += 1;
    CHECK(t.Message(kMouseMove));
    t.Frame(40);
    CHECK(t.sent.empty());
  }
  {  // a game that holds the mouse: no messages, no cursor
    Test t;
    t.mouse.Moved(1000, -2000, 60, t.now);
    t.Frame(30);
    CHECK(t.mouse.Held() && t.Count(kMouseMove) == 1);
    CHECK(t.sent.back().x == 31000 && t.sent.back().y == 28000);
    t.mouse.Moved(100, 0, 3, t.now);
    t.mouse.Pressed(kLeftDown, 0, t.now);
    t.Frame();
    t.mouse.Pressed(kLeftUp, 0, t.now);
    t.mouse.Pressed(kMouseWheel, 0x780000, t.now);
    t.Frame();
    CHECK(t.Count(kLeftDown) == 1 && t.Count(kLeftUp) == 1 && t.Count(kMouseWheel) == 1 && t.sent.back().first == 0x780000 && t.sent.back().x == 31100);
    t.mouse.Moved(-900000, 900000, 3, t.now);  // no further than the window
    t.Frame();
    CHECK(t.sent.back().x == 0 && t.sent.back().y == kInputScale - 1);
    CHECK(!t.Message(kMouseMove));             // of a cursor that stands still
    t.x += 10;
    CHECK(t.Message(kMouseMove) && !t.mouse.Held());  // it moves: the messages are back
  }
  {  // a click without a move
    Test t;
    t.mouse.Pressed(kLeftDown, 0, t.now);
    t.Frame(30);
    CHECK(t.mouse.Held() && t.Count(kLeftDown) == 1);
  }
  {  // the cursor moves, only the messages are missing: the cursor is followed, not the device
    Test t;
    for (int i = 0; i < 40; ++i) { t.mouse.Moved(100, 0, 10, t.now); t.x += 60; t.Frame(); }
    CHECK(t.mouse.Held() && t.sent.back().x == t.x);
  }
  {  // another program's window under the cursor
    Test t;
    t.inside = false;
    t.mouse.Moved(1000, 0, 100, t.now);
    t.mouse.Pressed(kLeftDown, 0, t.now);
    t.Frame(60);
    CHECK(t.sent.empty() && !t.mouse.Held());
  }
  {  // closed: nothing, and nothing kept for the next time
    Test t;
    t.mouse.Moved(1000, 0, 100, t.now);
    t.mouse.Close();
    t.Frame(30);
    CHECK(t.sent.empty());
    t.mouse.Open(5, 6);
    t.Frame(30);
    CHECK(t.sent.empty() && t.mouse.X() == 5 && t.mouse.Y() == 6);
  }
  std::printf(failures ? "held mouse: %d failures\n" : "held mouse: ok\n", failures);
  return failures != 0;
}
