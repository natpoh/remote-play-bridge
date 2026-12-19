// SPDX-License-Identifier: AGPL-3.0-only
//
// The console's H.264 stream, decoded on the video card and handed to the host
// program as shared textures (include/rpb_frame_share.h).
//
// Windows' own H.264 decoder (Media Foundation) does the decoding, on the card
// through D3D11 when it can, on the processor when it cannot. The card's video
// processor turns its NV12 into the BGRA the host takes. Nothing of it is
// patent-encumbered code of ours: the decoder is the one Windows ships.
#pragma once

#include "rpb_frame_share.h"

#include <windows.h>
#include <d3d11_1.h>
#include <mfapi.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <cstdint>
#include <map>
#include <string>
#include <utility>

class VideoOut {
public:
    VideoOut() = default;
    ~VideoOut();
    VideoOut(const VideoOut &) = delete;
    VideoOut &operator=(const VideoOut &) = delete;

    // `adapterLuid` 0 = the default adapter. `shareName` empty = decode and
    // count only, nothing shared (the --dump test run).
    bool Init(uint64_t adapterLuid, const std::string &shareName, std::string *error);
    void Shutdown();

    // One access unit as the console sent it. False when the decoder rejected
    // it, so the session asks the console for a fresh key frame.
    bool Push(const uint8_t *data, size_t size, int32_t framesLost);

    void SetState(RpbState state);

    uint64_t Published() const { return m_published; }
    uint32_t Width() const { return m_width; }
    uint32_t Height() const { return m_height; }
    bool OnCard() const { return m_onCard; }

private:
    bool CreateDevice(uint64_t adapterLuid, std::string *error);
    bool CreateDecoder(std::string *error);
    bool SelectOutputType();
    bool Drain();
    bool Present(IMFSample *sample);
    bool EnsureProcessor(uint32_t width, uint32_t height);
    bool EnsureSlots(uint32_t width, uint32_t height);
    void Publish(uint32_t slot);

    Microsoft::WRL::ComPtr<ID3D11Device1> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    Microsoft::WRL::ComPtr<ID3D11VideoDevice> m_videoDevice;
    Microsoft::WRL::ComPtr<ID3D11VideoContext> m_videoContext;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> m_manager;
    UINT m_resetToken = 0;
    Microsoft::WRL::ComPtr<IMFTransform> m_decoder;
    bool m_onCard = false;            // decoder writes D3D11 textures
    bool m_decoderProvidesSamples = false;
    LONGLONG m_sampleTime = 0;

    uint32_t m_width = 0, m_height = 0;      // display size
    uint32_t m_codedWidth = 0, m_codedHeight = 0;

    // NV12 -> BGRA on the card.
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> m_vpEnum;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> m_vp;
    uint32_t m_vpWidth = 0, m_vpHeight = 0, m_vpInWidth = 0, m_vpInHeight = 0;
    std::map<std::pair<ID3D11Texture2D *, UINT>, Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView>> m_inViews;
    // Processor-decoded frames arrive in memory; they are uploaded here first.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_upload;

    // What the host reads.
    std::string m_shareName;
    HANDLE m_headerMap = nullptr;
    RpbFrameHeader *m_header = nullptr;
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> mutex;
        Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> view;
        HANDLE handle = nullptr;
    };
    Slot m_slots[RPB_SLOTS];
    uint32_t m_slotWidth = 0, m_slotHeight = 0;
    uint32_t m_generation = 0;
    uint32_t m_nextSlot = 0;
    uint64_t m_published = 0;
    uint64_t m_lost = 0;

    // Rate over the last second, for the host's page.
    int64_t m_rateSince = 0;
    uint64_t m_rateFrames = 0, m_rateBytes = 0;
    bool m_mfStarted = false;
};
