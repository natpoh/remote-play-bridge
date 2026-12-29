# remote-play-bridge

A windowless Remote Play client for PlayStation 4 and PlayStation 5. It finds
consoles on the local network, pairs with them, wakes them, and streams one -
the picture decoded on the video card and shared with a host program as
Direct3D 11 textures, the sound played on the PC, the PC's gamepad sent to the
console. It draws nothing itself: a host program (FlatVR) starts it, reads its
answers and shows the picture.

Built on the protocol library of [chiaki-ng](https://github.com/chiaki-ng/chiaki-ng)
(submodule `third-party/chiaki-ng`), patched only to build with MSVC
(`patches/`).

Status: builds on Windows; not yet verified against every console model.

## Commands

Every answer is one JSON object per line on stdout; the library's log goes to
stderr.

```
remote-play-bridge discover  [--host <addr>] [--seconds S]
remote-play-bridge login-url
remote-play-bridge account   [--redirect <url>]
remote-play-bridge pair      --store <file> --host <addr> --pin <8 digits> --account <base64>
remote-play-bridge import    --store <file>
remote-play-bridge list      --store <file>
remote-play-bridge forget    --store <file> --name <console>
remote-play-bridge wake      --store <file> --name <console> [--host <addr>]
remote-play-bridge stream    --store <file> [--name <console>] [--host <addr>] [--wake]
                             [--share <name>] [--adapter <luid hex>] [--height 720] [--fps 60]
                             [--bitrate <kbps>] [--no-audio] [--no-pad] [--dump <file.h264>]
                             [--seconds N] [--verbose]
```

- `login-url` / `account`: pairing a PS4 (firmware 7+) or a PS5 needs the
  PlayStation Network account id. The user signs in on Sony's page in their own
  browser and passes the address the page ends on; no password passes through
  this program.
- `import`: takes over pairings made in the chiaki-ng desktop app.
- `stream`: stdin takes `quit`, `rest` (console to rest mode) and `pin <digits>`
  (the console user's passcode). Closing stdin ends the session.

## Picture hand-over

`include/rpb_frame_share.h` (MIT, so a host of any licence may copy it)
describes the shared header and the three keyed-mutex textures the host opens
by name on its own device.

## Download

[Releases](https://github.com/natpoh/remote-play-bridge/releases) has the built
program with the licences of the libraries in it. FlatVR downloads it from there
by a button on its PlayStation page, checks its SHA-256 and keeps it in
`%LOCALAPPDATA%\FlatVR\remote-play-bridge`. A build of your own works with FlatVR
as well: put it beside FlatVR.exe, in a folder named `remote-play-bridge`.

## Building

Windows, Visual Studio 2022 or later with the C++ workload, and its bundled
vcpkg:

```
git clone --recursive https://github.com/natpoh/remote-play-bridge
cd remote-play-bridge
"<VS>\VC\vcpkg\vcpkg.exe" install --triplet x64-windows-static
build.bat
```

The result is `build\remote-play-bridge.exe`, one self-contained executable.

## What this project is not

- It does not bundle or redistribute any console firmware, keys or game content.
- It is not affiliated with or endorsed by Sony Interactive Entertainment.
  PlayStation, PS4 and PS5 are trademarks of Sony Interactive Entertainment Inc.

## License

GNU Affero General Public License v3.0 (see [LICENSE](LICENSE)), like the
chiaki-ng library it is built on. `include/rpb_frame_share.h` alone is MIT.
Host programs run it as a separate process and link none of its code.
