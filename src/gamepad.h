// SPDX-License-Identifier: AGPL-3.0-only
//
// The PC's gamepad to the console: the first XInput pad (Xbox pads, and a
// DualShock or DualSense through Steam Input or DS4Windows), read 250 times a
// second and sent as the console's controller.
//
// Buttons by position: A = Cross, B = Circle, X = Square, Y = Triangle,
// Start = Options, Back = touchpad click, Back + Start together = PS button.
#pragma once

#include <atomic>
#include <thread>

struct chiaki_session_t;

class GamepadForward {
public:
    ~GamepadForward() { Stop(); }
    void Start(chiaki_session_t *session);
    void Stop();
    bool PadSeen() const { return m_padSeen.load(); }

private:
    void Run();
    chiaki_session_t *m_session = nullptr;
    std::thread m_thread;
    std::atomic<bool> m_quit{false};
    std::atomic<bool> m_padSeen{false};
};
