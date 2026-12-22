// pclping.1: the frame a latency ping is answered on (scene_feed/latency_ping.h).
#include "scene_feed/latency_ping.h"
#include <cstdint>
#include <cstdio>

using scene_feed::latency_ping::Tracker;

namespace
{
int failures = 0;
void Check(bool condition, const char* what)
{
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what);
    if (!condition) ++failures;
}

constexpr uint32_t kPresenting = 100, kGame = 200;

void OneThread()
{
    Tracker ping;
    ping.FrameBegan(7, kPresenting);
    Check(!ping.Take(7), "no message, no marker");
    ping.Seen(kPresenting);
    Check(ping.Take(7), "a message on the presenting thread belongs to the frame being made");
    Check(!ping.Take(7), "one message is answered once");
    ping.FrameClosed();
    ping.Seen(kPresenting);
    Check(!ping.Take(7), "a message during the present is not the presented frame's");
    ping.FrameBegan(8, kPresenting);
    Check(ping.Take(8), "it is the next frame's");
}

void TwoThreads()
{
    Tracker ping;
    ping.FrameBegan(7, kPresenting);
    ping.Seen(kGame);
    Check(!ping.Take(7), "a game thread's message is not the frame being presented");
    ping.FrameClosed();
    ping.FrameBegan(8, kPresenting);
    Check(ping.Take(8), "it is the frame after it");
    ping.FrameClosed();
    ping.Seen(kGame);
    ping.FrameBegan(9, kPresenting);
    Check(!ping.Take(9), "a game thread's message during a present skips the next frame");
    ping.FrameClosed();
    ping.FrameBegan(10, kPresenting);
    Check(ping.Take(10), "and belongs to the one after that");
}

// A game thread one frame ahead, as in Unity and Unreal: it reads frame K + 1's input while frame K is rendered.
void GameThreadAhead()
{
    Tracker ping;
    bool right = true;
    ping.FrameBegan(1, kPresenting);
    for (uint32_t frame = 1; frame < 200; ++frame)
    {
        const bool message = frame % 7 == 0;
        if (message) ping.Seen(kGame);
        if (ping.Take(frame)) right = false;
        ping.FrameClosed();
        ping.FrameBegan(frame + 1, kPresenting);
        if (ping.Take(frame + 1) != message) right = false;
    }
    Check(right, "a game thread one frame ahead gets every message on the frame it reads input for");
}

void Edges()
{
    Tracker first;
    first.Seen(kGame);
    first.FrameBegan(1, kPresenting);
    Check(first.Take(1), "a message before the first frame belongs to the first frame");

    Tracker late;
    late.FrameBegan(7, kPresenting);
    late.Seen(kPresenting);
    Check(!late.Take(9), "a message whose frame went by is dropped");
    Check(!late.Take(10), "and stays dropped");
    late.FrameBegan(10, kPresenting);
    late.Seen(kPresenting);
    Check(late.Take(10), "the next message is answered");

    Tracker newer;
    newer.FrameBegan(7, kPresenting);
    newer.Seen(kGame);
    newer.FrameClosed();
    newer.Seen(kGame);
    newer.FrameBegan(8, kPresenting);
    Check(!newer.Take(8), "a newer message replaces one not answered yet");
    newer.FrameBegan(9, kPresenting);
    Check(newer.Take(9), "and is answered on its own frame");

    Tracker given;
    given.FrameBegan(7, kPresenting);
    given.FrameClosed();
    given.FrameClosed();
    given.Seen(kPresenting);
    given.FrameBegan(8, kPresenting);
    Check(given.Take(8), "a frame given up after its present counts once");

    Tracker wrap;
    wrap.FrameBegan(UINT32_MAX, kPresenting);
    wrap.Seen(kGame);
    Check(!wrap.Take(UINT32_MAX), "the last index does not take the next frame's message");
    wrap.FrameBegan(0, kPresenting);
    Check(wrap.Take(0), "the index wraps to 0");
}
}

int main()
{
    OneThread();
    TwoThreads();
    GameThreadAhead();
    Edges();
    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
