// SPDX-License-Identifier: AGPL-3.0-only
#include "gamepad.h"

#include <chiaki/controller.h>
#include <chiaki/session.h>

#include <windows.h>
#include <xinput.h>

#include <chrono>
#include <cstring>

#pragma comment(lib, "xinput.lib")

namespace {

int16_t Axis(SHORT v) { return static_cast<int16_t>(v); }
// XInput's Y axes point up; the console's point down.
int16_t AxisFlipped(SHORT v) { return static_cast<int16_t>(v == -32768 ? 32767 : -v); }

void Map(const XINPUT_GAMEPAD &g, ChiakiControllerState *s) {
    chiaki_controller_state_set_idle(s);
    const WORD b = g.wButtons;
    auto on = [&](WORD mask, uint32_t button) {
        if (b & mask)
            s->buttons |= button;
    };
    on(XINPUT_GAMEPAD_A, CHIAKI_CONTROLLER_BUTTON_CROSS);
    on(XINPUT_GAMEPAD_B, CHIAKI_CONTROLLER_BUTTON_MOON);
    on(XINPUT_GAMEPAD_X, CHIAKI_CONTROLLER_BUTTON_BOX);
    on(XINPUT_GAMEPAD_Y, CHIAKI_CONTROLLER_BUTTON_PYRAMID);
    on(XINPUT_GAMEPAD_DPAD_LEFT, CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT);
    on(XINPUT_GAMEPAD_DPAD_RIGHT, CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT);
    on(XINPUT_GAMEPAD_DPAD_UP, CHIAKI_CONTROLLER_BUTTON_DPAD_UP);
    on(XINPUT_GAMEPAD_DPAD_DOWN, CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN);
    on(XINPUT_GAMEPAD_LEFT_SHOULDER, CHIAKI_CONTROLLER_BUTTON_L1);
    on(XINPUT_GAMEPAD_RIGHT_SHOULDER, CHIAKI_CONTROLLER_BUTTON_R1);
    on(XINPUT_GAMEPAD_LEFT_THUMB, CHIAKI_CONTROLLER_BUTTON_L3);
    on(XINPUT_GAMEPAD_RIGHT_THUMB, CHIAKI_CONTROLLER_BUTTON_R3);
    const bool start = (b & XINPUT_GAMEPAD_START) != 0;
    const bool back = (b & XINPUT_GAMEPAD_BACK) != 0;
    if (start && back) {
        // XInput has no PS (Guide) button for us to read; the pair stands in.
        s->buttons |= CHIAKI_CONTROLLER_BUTTON_PS;
    } else {
        if (start) s->buttons |= CHIAKI_CONTROLLER_BUTTON_OPTIONS;
        if (back) s->buttons |= CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
    }
    s->l2_state = g.bLeftTrigger;
    s->r2_state = g.bRightTrigger;
    s->left_x = Axis(g.sThumbLX);
    s->left_y = AxisFlipped(g.sThumbLY);
    s->right_x = Axis(g.sThumbRX);
    s->right_y = AxisFlipped(g.sThumbRY);
}

} // namespace

void GamepadForward::Start(chiaki_session_t *session) {
    Stop();
    m_session = session;
    m_quit = false;
    m_thread = std::thread(&GamepadForward::Run, this);
}

void GamepadForward::Stop() {
    m_quit = true;
    if (m_thread.joinable())
        m_thread.join();
}

void GamepadForward::Run() {
    ChiakiControllerState last;
    chiaki_controller_state_set_idle(&last);
    DWORD lastPacket = static_cast<DWORD>(-1);
    int pad = -1;
    auto nextScan = std::chrono::steady_clock::now();
    while (!m_quit) {
        // Looking for a pad costs a few milliseconds per empty slot in XInput,
        // so the empty slots are tried once a second, not every tick.
        if (pad < 0 && std::chrono::steady_clock::now() >= nextScan) {
            for (DWORD i = 0; i < XUSER_MAX_COUNT && pad < 0; i++) {
                XINPUT_STATE st;
                if (XInputGetState(i, &st) == ERROR_SUCCESS)
                    pad = static_cast<int>(i);
            }
            nextScan = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
        if (pad >= 0) {
            XINPUT_STATE st;
            if (XInputGetState(static_cast<DWORD>(pad), &st) != ERROR_SUCCESS) {
                pad = -1;   // unplugged: let go of everything it held
                ChiakiControllerState idle;
                chiaki_controller_state_set_idle(&idle);
                chiaki_session_set_controller_state(m_session, &idle);
                last = idle;
                lastPacket = static_cast<DWORD>(-1);
            } else {
                m_padSeen = true;
                if (st.dwPacketNumber != lastPacket) {
                    lastPacket = st.dwPacketNumber;
                    ChiakiControllerState s;
                    Map(st.Gamepad, &s);
                    chiaki_session_set_controller_state(m_session, &s);
                    last = s;
                }
            }
        }
        Sleep(4);
    }
}
