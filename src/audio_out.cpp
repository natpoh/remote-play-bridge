// SPDX-License-Identifier: AGPL-3.0-only
#include "audio_out.h"

#include <cstring>

#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

AudioOut::~AudioOut() { Close(); }

bool AudioOut::Open(uint32_t channels, uint32_t rate, std::string *error) {
    Close();
    // COM: main() joins the process to the multithreaded apartment, so the
    // library's own threads, where this is called, are in it too.

    ComPtr<IMMDeviceEnumerator> devices;
    ComPtr<IMMDevice> device;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices))) ||
        FAILED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
        FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(m_client.GetAddressOf())))) {
        *error = "No sound output device.";
        m_client.Reset();
        return false;
    }

    WAVEFORMATEX fmt = {};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = static_cast<WORD>(channels);
    fmt.nSamplesPerSec = rate;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = static_cast<WORD>(channels * 2);
    fmt.nAvgBytesPerSec = rate * fmt.nBlockAlign;
    // 60 ms of buffer; Windows converts the rate and the channels to whatever
    // the output runs at.
    const REFERENCE_TIME buffer = 60 * 10000;
    const DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (FAILED(m_client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, buffer, 0, &fmt, nullptr)) ||
        FAILED(m_client->GetBufferSize(&m_bufferFrames)) ||
        FAILED(m_client->GetService(IID_PPV_ARGS(&m_render)))) {
        *error = "The sound output refused the console's format.";
        m_client.Reset();
        m_render.Reset();
        return false;
    }
    m_channels = channels;
    // Keep at most ~40 ms waiting: enough to ride over a late packet, little
    // enough that the sound stays with the picture.
    m_maxQueued = rate * 40 / 1000;
    if (m_maxQueued > m_bufferFrames)
        m_maxQueued = m_bufferFrames;
    m_client->Start();
    return true;
}

void AudioOut::Write(const int16_t *samples, size_t frames) {
    if (!m_client || !m_render)
        return;
    UINT32 queued = 0;
    if (FAILED(m_client->GetCurrentPadding(&queued)))
        return;
    if (queued >= m_maxQueued)
        return;   // behind: drop this piece rather than fall further behind
    UINT32 room = m_bufferFrames - queued;
    UINT32 n = static_cast<UINT32>(frames);
    if (n > room)
        n = room;
    BYTE *dst = nullptr;
    if (n == 0 || FAILED(m_render->GetBuffer(n, &dst)))
        return;
    std::memcpy(dst, samples, static_cast<size_t>(n) * m_channels * sizeof(int16_t));
    m_render->ReleaseBuffer(n, 0);
}

void AudioOut::Close() {
    if (m_client)
        m_client->Stop();
    m_render.Reset();
    m_client.Reset();
}
