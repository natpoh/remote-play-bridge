// SPDX-License-Identifier: AGPL-3.0-only
//
// The console's sound on the PC's default output: 16-bit PCM from the Opus
// decoder, into WASAPI shared mode with a short buffer. Late sound is dropped
// rather than queued, so it never drifts behind the picture.
#pragma once

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

class AudioOut {
public:
    ~AudioOut();
    // Opens the default output for this format. False (with a reason) leaves
    // the session running silent.
    bool Open(uint32_t channels, uint32_t rate, std::string *error);
    void Write(const int16_t *samples, size_t frames);
    void Close();

private:
    Microsoft::WRL::ComPtr<IAudioClient> m_client;
    Microsoft::WRL::ComPtr<IAudioRenderClient> m_render;
    UINT32 m_bufferFrames = 0;
    UINT32 m_maxQueued = 0;   // above this many frames waiting, new sound is dropped
    uint32_t m_channels = 0;
};
