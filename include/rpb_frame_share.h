// SPDX-License-Identifier: MIT
//
// How remote-play-bridge hands decoded pictures to a host program.
//
// This header is MIT on purpose, unlike the rest of the project: it describes
// a shared-memory layout, and a host program of any licence copies it to read
// the pictures. Nothing here links the host to the bridge's code.
//
// The host picks a name and passes it as --share <name>. The bridge creates:
//   - a block of shared memory  "Local\<name>.Header", RPB_HEADER_BYTES long,
//     holding RpbFrameHeader;
//   - RPB_SLOTS textures, B8G8R8A8_UNORM, shared by NT handle under the names
//     "Local\<name>.G<generation>.S<slot>" (ID3D11Device1::
//     OpenSharedResourceByName), each with a keyed mutex: acquire key 0,
//     release key 0, on both sides.
// The textures are made on the adapter the host names with --adapter <LUID>,
// so the host opens them on its own device without a copy across cards.
//
// Reading: when `published` changes, open the slot `latest` (reopen all slots
// when `generation` changed: the size changed), acquire its mutex with a short
// timeout, copy, release. The bridge writes the next slot, never the one it
// last published, so a reader holding the latest slot does not block it.
#pragma once

#include <stdint.h>

#define RPB_MAGIC 0x46425052u   // "RPBF"
#define RPB_VERSION 1u
#define RPB_SLOTS 3u
#define RPB_HEADER_BYTES 4096u

enum RpbState {
    RPB_STATE_STARTING = 0,
    RPB_STATE_CONNECTING = 1,
    RPB_STATE_STREAMING = 2,
    RPB_STATE_ENDED = 3,
};

#pragma pack(push, 8)
typedef struct RpbFrameHeader {
    uint32_t magic;          // RPB_MAGIC once filled in
    uint32_t version;        // RPB_VERSION
    uint32_t writerPid;
    uint32_t state;          // RpbState
    uint32_t generation;     // bumps whenever the slot textures are remade
    uint32_t width;
    uint32_t height;
    uint32_t latest;         // the slot published last, < RPB_SLOTS
    uint64_t published;      // pictures published so far; changes = new picture
    uint64_t lost;           // pictures the console sent that never decoded
    int64_t latestQpc;       // QueryPerformanceCounter when `latest` was written
    double fps;              // pictures per second over the last second
    double kbps;             // stream bit rate over the last second
} RpbFrameHeader;
#pragma pack(pop)
