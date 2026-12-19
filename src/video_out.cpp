// SPDX-License-Identifier: AGPL-3.0-only
#include "video_out.h"

#include <dxgi1_2.h>
#include <mferror.h>
#include <mfidl.h>
#include <codecapi.h>
#include <wmcodecdsp.h>

#include <cstdio>
#include <cstring>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "wmcodecdspuuid.lib")

using Microsoft::WRL::ComPtr;

namespace {

int64_t Qpc() {
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

int64_t QpcFrequency() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}

std::wstring Widen(const std::string &s) {
    return std::wstring(s.begin(), s.end());   // share names are ASCII
}

} // namespace

VideoOut::~VideoOut() { Shutdown(); }

bool VideoOut::Init(uint64_t adapterLuid, const std::string &shareName, std::string *error) {
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
        *error = "Windows Media Foundation is not available (a Windows N edition needs the Media Feature Pack).";
        return false;
    }
    m_mfStarted = true;
    if (!CreateDevice(adapterLuid, error) || !CreateDecoder(error))
        return false;

    m_shareName = shareName;
    if (!m_shareName.empty()) {
        const std::wstring name = L"Local\\" + Widen(m_shareName) + L".Header";
        m_headerMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, RPB_HEADER_BYTES, name.c_str());
        if (!m_headerMap) {
            *error = "Could not create the shared picture block.";
            return false;
        }
        m_header = static_cast<RpbFrameHeader *>(MapViewOfFile(m_headerMap, FILE_MAP_ALL_ACCESS, 0, 0, RPB_HEADER_BYTES));
        if (!m_header) {
            *error = "Could not map the shared picture block.";
            return false;
        }
        std::memset(m_header, 0, sizeof(RpbFrameHeader));
        m_header->version = RPB_VERSION;
        m_header->writerPid = GetCurrentProcessId();
        m_header->state = RPB_STATE_STARTING;
        MemoryBarrier();
        m_header->magic = RPB_MAGIC;
    }
    m_rateSince = Qpc();
    return true;
}

void VideoOut::Shutdown() {
    if (m_header) {
        m_header->state = RPB_STATE_ENDED;
        UnmapViewOfFile(m_header);
        m_header = nullptr;
    }
    if (m_headerMap) {
        CloseHandle(m_headerMap);
        m_headerMap = nullptr;
    }
    for (Slot &s : m_slots) {
        if (s.handle)
            CloseHandle(s.handle);
        s = Slot();
    }
    m_inViews.clear();
    m_vp.Reset();
    m_vpEnum.Reset();
    if (m_decoder) {
        m_decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_decoder.Reset();
    }
    m_manager.Reset();
    m_videoContext.Reset();
    m_videoDevice.Reset();
    m_context.Reset();
    m_device.Reset();
    if (m_mfStarted) {
        MFShutdown();
        m_mfStarted = false;
    }
}

void VideoOut::SetState(RpbState state) {
    if (m_header)
        m_header->state = state;
}

bool VideoOut::CreateDevice(uint64_t adapterLuid, std::string *error) {
    ComPtr<IDXGIAdapter1> adapter;
    if (adapterLuid) {
        // The host's card, so it opens the textures on its own device.
        ComPtr<IDXGIFactory1> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            for (UINT i = 0;; i++) {
                ComPtr<IDXGIAdapter1> a;
                if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND)
                    break;
                DXGI_ADAPTER_DESC1 d;
                a->GetDesc1(&d);
                const uint64_t luid = (static_cast<uint64_t>(static_cast<uint32_t>(d.AdapterLuid.HighPart)) << 32) |
                                      d.AdapterLuid.LowPart;
                if (luid == adapterLuid) {
                    adapter = a;
                    break;
                }
            }
        }
        if (!adapter)
            std::fprintf(stderr, "[bridge] the host's adapter was not found; using the default one\n");
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ComPtr<ID3D11Device> device;
    // VIDEO_SUPPORT: the decoder and the video processor need it.
    HRESULT hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                   ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, nullptr, &m_context);
    if (FAILED(hr) || FAILED(device.As(&m_device))) {
        *error = "Could not create a Direct3D 11.1 device with video support.";
        return false;
    }
    // The decoder runs on its own thread inside Media Foundation and shares
    // this device with us.
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(m_device.As(&mt)))
        mt->SetMultithreadProtected(TRUE);
    if (FAILED(m_device.As(&m_videoDevice)) || FAILED(m_context.As(&m_videoContext))) {
        *error = "The video card offers no video processor through Direct3D 11.";
        return false;
    }
    if (SUCCEEDED(MFCreateDXGIDeviceManager(&m_resetToken, &m_manager)))
        if (FAILED(m_manager->ResetDevice(m_device.Get(), m_resetToken)))
            m_manager.Reset();
    return true;
}

bool VideoOut::CreateDecoder(std::string *error) {
    HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_decoder));
    if (FAILED(hr)) {
        *error = "Windows' H.264 decoder is missing (a Windows N edition needs the Media Feature Pack).";
        return false;
    }
    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(m_decoder->GetAttributes(&attrs))) {
        // Every picture out the moment it is decoded, none held back for
        // reordering: the console sends no B-frames, and a held picture is
        // pure delay.
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        UINT32 aware = 0;
        if (m_manager && SUCCEEDED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &aware)) && aware) {
            if (SUCCEEDED(m_decoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                    reinterpret_cast<ULONG_PTR>(m_manager.Get()))))
                m_onCard = true;
        }
    }
    ComPtr<ICodecAPI> codec;
    if (SUCCEEDED(m_decoder.As(&codec))) {
        VARIANT v;
        v.vt = VT_UI4;
        v.ulVal = 1;
        codec->SetValue(&CODECAPI_AVLowLatencyMode, &v);
    }

    ComPtr<IMFMediaType> in;
    MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(m_decoder->SetInputType(0, in.Get(), 0))) {
        *error = "Windows' H.264 decoder refused the stream type.";
        return false;
    }
    if (!SelectOutputType()) {
        *error = "Windows' H.264 decoder offers no NV12 output.";
        return false;
    }
    MFT_OUTPUT_STREAM_INFO info = {};
    m_decoder->GetOutputStreamInfo(0, &info);
    m_decoderProvidesSamples = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    m_decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    m_decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return true;
}

bool VideoOut::SelectOutputType() {
    for (DWORD i = 0;; i++) {
        ComPtr<IMFMediaType> t;
        if (FAILED(m_decoder->GetOutputAvailableType(0, i, &t)))
            return false;
        GUID sub = {};
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub != MFVideoFormat_NV12)
            continue;
        if (FAILED(m_decoder->SetOutputType(0, t.Get(), 0)))
            return false;
        UINT32 w = 0, h = 0;
        if (SUCCEEDED(MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h))) {
            m_codedWidth = w;
            m_codedHeight = h;
            m_width = w;
            m_height = h;
        }
        // The picture the console means, inside the coded size (1080 is coded
        // as 1088: whole macroblocks).
        MFVideoArea area = {};
        if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8 *>(&area), sizeof(area), nullptr)) &&
            area.Area.cx > 0 && area.Area.cy > 0) {
            m_width = static_cast<uint32_t>(area.Area.cx);
            m_height = static_cast<uint32_t>(area.Area.cy);
        }
        return true;
    }
}

bool VideoOut::Push(const uint8_t *data, size_t size, int32_t framesLost) {
    if (framesLost > 0)
        m_lost += static_cast<uint64_t>(framesLost);
    m_rateBytes += size;

    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(size), &buffer)))
        return false;
    BYTE *dst = nullptr;
    buffer->Lock(&dst, nullptr, nullptr);
    std::memcpy(dst, data, size);
    buffer->Unlock();
    buffer->SetCurrentLength(static_cast<DWORD>(size));
    ComPtr<IMFSample> sample;
    MFCreateSample(&sample);
    sample->AddBuffer(buffer.Get());
    // Made-up times one frame apart: the decoder wants them, the host goes by
    // arrival.
    sample->SetSampleTime(m_sampleTime);
    sample->SetSampleDuration(166666);
    m_sampleTime += 166666;

    HRESULT hr = m_decoder->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        // Output waiting first; take it, then the input goes in.
        if (!Drain())
            return false;
        hr = m_decoder->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(hr))
        return false;
    return Drain();
}

bool VideoOut::Drain() {
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER out = {};
        ComPtr<IMFSample> own;
        if (!m_decoderProvidesSamples) {
            // The processor decoder writes into memory we give it.
            MFT_OUTPUT_STREAM_INFO info = {};
            m_decoder->GetOutputStreamInfo(0, &info);
            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(MFCreateMemoryBuffer(info.cbSize ? info.cbSize : m_codedWidth * m_codedHeight * 3 / 2, &buf)))
                return false;
            MFCreateSample(&own);
            own->AddBuffer(buf.Get());
            out.pSample = own.Get();
        }
        DWORD status = 0;
        HRESULT hr = m_decoder->ProcessOutput(0, 1, &out, &status);
        if (out.pEvents)
            out.pEvents->Release();
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT)
            return true;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            // The size is known now (or changed): pick the output again.
            if (!SelectOutputType())
                return false;
            MFT_OUTPUT_STREAM_INFO info = {};
            m_decoder->GetOutputStreamInfo(0, &info);
            m_decoderProvidesSamples =
                (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
            continue;
        }
        if (FAILED(hr)) {
            if (out.pSample && m_decoderProvidesSamples)
                out.pSample->Release();
            return false;
        }
        IMFSample *picture = out.pSample;
        const bool ok = Present(picture);
        if (m_decoderProvidesSamples && picture)
            picture->Release();
        if (!ok)
            return false;
    }
}

bool VideoOut::EnsureProcessor(uint32_t inWidth, uint32_t inHeight) {
    if (m_vp && m_vpInWidth == inWidth && m_vpInHeight == inHeight && m_vpWidth == m_width && m_vpHeight == m_height)
        return true;
    m_inViews.clear();
    m_vp.Reset();
    m_vpEnum.Reset();
    for (Slot &s : m_slots)
        s.view.Reset();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc = {};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = inWidth;
    desc.InputHeight = inHeight;
    desc.OutputWidth = m_width;
    desc.OutputHeight = m_height;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(m_videoDevice->CreateVideoProcessorEnumerator(&desc, &m_vpEnum)) ||
        FAILED(m_videoDevice->CreateVideoProcessor(m_vpEnum.Get(), 0, &m_vp)))
        return false;
    m_vpInWidth = inWidth;
    m_vpInHeight = inHeight;
    m_vpWidth = m_width;
    m_vpHeight = m_height;

    // Remote Play video is BT.709, studio range; the host wants full-range RGB.
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in = {};
    in.YCbCr_Matrix = 1;
    in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    m_videoContext->VideoProcessorSetStreamColorSpace(m_vp.Get(), 0, &in);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs = {};
    outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    m_videoContext->VideoProcessorSetOutputColorSpace(m_vp.Get(), &outCs);
    // Only the meant picture: the coded size has a few rows of padding.
    RECT src = {0, 0, static_cast<LONG>(m_width), static_cast<LONG>(m_height)};
    m_videoContext->VideoProcessorSetStreamSourceRect(m_vp.Get(), 0, TRUE, &src);
    m_videoContext->VideoProcessorSetStreamFrameFormat(m_vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    m_videoContext->VideoProcessorSetStreamAutoProcessingMode(m_vp.Get(), 0, FALSE);
    return true;
}

bool VideoOut::EnsureSlots(uint32_t width, uint32_t height) {
    if (m_shareName.empty())
        return true;
    if (m_slots[0].texture && m_slotWidth == width && m_slotHeight == height)
        return true;
    m_generation++;
    for (uint32_t i = 0; i < RPB_SLOTS; i++) {
        Slot &s = m_slots[i];
        if (s.handle)
            CloseHandle(s.handle);
        s = Slot();
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = width;
        d.Height = height;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        if (FAILED(m_device->CreateTexture2D(&d, nullptr, &s.texture)))
            return false;
        ComPtr<IDXGIResource1> res;
        if (FAILED(s.texture.As(&res)) || FAILED(s.texture.As(&s.mutex)))
            return false;
        wchar_t name[160];
        swprintf(name, 160, L"Local\\%ls.G%u.S%u", Widen(m_shareName).c_str(), m_generation, i);
        if (FAILED(res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name, &s.handle)))
            return false;
    }
    m_slotWidth = width;
    m_slotHeight = height;
    m_nextSlot = 0;
    if (m_header) {
        m_header->width = width;
        m_header->height = height;
        MemoryBarrier();
        m_header->generation = m_generation;
    }
    return true;
}

bool VideoOut::Present(IMFSample *sample) {
    if (!sample)
        return true;
    m_rateFrames++;
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(sample->GetBufferByIndex(0, &buffer)))
        return false;

    ComPtr<ID3D11Texture2D> input;
    UINT inputSlice = 0;
    ComPtr<IMFDXGIBuffer> dxgi;
    if (SUCCEEDED(buffer.As(&dxgi))) {
        if (FAILED(dxgi->GetResource(IID_PPV_ARGS(&input))))
            return false;
        dxgi->GetSubresourceIndex(&inputSlice);
    } else {
        // Decoded on the processor: up to the card first.
        if (!m_upload) {
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = m_codedWidth;
            d.Height = m_codedHeight;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = DXGI_FORMAT_NV12;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DYNAMIC;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(m_device->CreateTexture2D(&d, nullptr, &m_upload)))
                return false;
        }
        BYTE *src = nullptr;
        DWORD len = 0;
        if (FAILED(buffer->Lock(&src, nullptr, &len)))
            return false;
        D3D11_MAPPED_SUBRESOURCE map = {};
        if (SUCCEEDED(m_context->Map(m_upload.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
            // NV12 in memory: the Y plane, then the interleaved UV plane, both
            // at the coded width. Mapped, the UV plane starts after the Y rows
            // at the mapping's own pitch.
            const uint32_t w = m_codedWidth, h = m_codedHeight;
            auto *dst = static_cast<BYTE *>(map.pData);
            if (len >= w * h * 3 / 2) {
                for (uint32_t y = 0; y < h; y++)
                    std::memcpy(dst + y * map.RowPitch, src + y * w, w);
                for (uint32_t y = 0; y < h / 2; y++)
                    std::memcpy(dst + (h + y) * map.RowPitch, src + w * h + y * w, w);
            }
            m_context->Unmap(m_upload.Get(), 0);
        }
        buffer->Unlock();
        input = m_upload;
        inputSlice = 0;
    }

    D3D11_TEXTURE2D_DESC inDesc = {};
    input->GetDesc(&inDesc);
    if (!EnsureProcessor(inDesc.Width, inDesc.Height))
        return false;
    if (m_shareName.empty()) {
        // Test run: decoded is all that is asked.
        m_published++;
        return true;
    }
    if (!EnsureSlots(m_width, m_height))
        return false;

    auto key = std::make_pair(input.Get(), inputSlice);
    auto it = m_inViews.find(key);
    if (it == m_inViews.end()) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC vd = {};
        vd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        vd.Texture2D.ArraySlice = inputSlice;
        ComPtr<ID3D11VideoProcessorInputView> view;
        if (FAILED(m_videoDevice->CreateVideoProcessorInputView(input.Get(), m_vpEnum.Get(), &vd, &view)))
            return false;
        // The decoder keeps a fixed pool of textures; a pool that grew without
        // end would mean views of dead textures piling up.
        if (m_inViews.size() > 64)
            m_inViews.clear();
        it = m_inViews.emplace(key, view).first;
    }

    const uint32_t slotIndex = m_nextSlot;
    Slot &slot = m_slots[slotIndex];
    if (!slot.view) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od = {};
        od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(m_videoDevice->CreateVideoProcessorOutputView(slot.texture.Get(), m_vpEnum.Get(), &od, &slot.view)))
            return false;
    }
    // A host still copying this slot holds it for well under a frame; past
    // that the picture is skipped, never the session stalled.
    if (slot.mutex->AcquireSync(0, 8) != S_OK)
        return true;
    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.pInputSurface = it->second.Get();
    const HRESULT hr = m_videoContext->VideoProcessorBlt(m_vp.Get(), slot.view.Get(), 0, 1, &stream);
    slot.mutex->ReleaseSync(0);
    m_context->Flush();
    if (FAILED(hr))
        return false;
    Publish(slotIndex);
    m_nextSlot = (m_nextSlot + 1) % RPB_SLOTS;
    return true;
}

void VideoOut::Publish(uint32_t slot) {
    m_published++;
    if (!m_header)
        return;
    const int64_t now = Qpc();
    const double span = static_cast<double>(now - m_rateSince) / static_cast<double>(QpcFrequency());
    if (span >= 1.0) {
        m_header->fps = static_cast<double>(m_rateFrames) / span;
        m_header->kbps = static_cast<double>(m_rateBytes) * 8.0 / 1000.0 / span;
        m_rateFrames = 0;
        m_rateBytes = 0;
        m_rateSince = now;
    }
    m_header->lost = m_lost;
    m_header->latest = slot;
    m_header->latestQpc = now;
    m_header->state = RPB_STATE_STREAMING;
    MemoryBarrier();
    m_header->published = m_published;
}
