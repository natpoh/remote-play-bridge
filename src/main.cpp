// SPDX-License-Identifier: AGPL-3.0-only
//
// remote-play-bridge: a windowless Remote Play client.
//
// Everything that speaks Sony's protocol lives here: finding consoles, pairing
// one with its PIN, the PlayStation Network sign-in that pairing needs, waking
// a console from rest mode, and the session itself. A host program (FlatVR)
// runs it, reads one JSON object per line from its stdout, and reads the
// pictures from shared textures (include/rpb_frame_share.h). It draws nothing.
//
// Commands (one per run):
//   discover  [--host <addr>] [--seconds S]
//   login-url
//   account   [--redirect <url>]          (or the address as one line on stdin)
//   pair      --store <file> --host <addr> --pin <8 digits> --account <base64>
//   import    --store <file>               (pairings made in the chiaki-ng app)
//   list      --store <file>
//   forget    --store <file> --name <console>
//   wake      --store <file> --name <console> --host <addr>
//   stream    --store <file> [--name <console>] --host <addr> [--wake]
//             [--share <name>] [--adapter <luid hex>] [--height 360|540|720|1080]
//             [--fps 30|60] [--bitrate <kbps>] [--no-audio] [--no-pad]
//             [--seconds N] [--verbose]
// While streaming, stdin takes lines: "quit", "rest" (console to rest mode),
// "pin <digits>" (the console's login passcode). Closing stdin ends the
// session too, so the session never outlives the host.

// Before anything that pulls in windows.h, which would bring the old winsock.h.
#include <winsock2.h>

#include "audio_out.h"
#include "discover.h"
#include "gamepad.h"
#include "json_out.h"
#include "pairing_store.h"
#include "psn_login.h"
#include "video_out.h"

#include <chiaki/common.h>
#include <chiaki/discovery.h>
#include <chiaki/log.h>
#include <chiaki/opusdecoder.h>
#include <chiaki/regist.h>
#include <chiaki/session.h>

#include <windows.h>
#include <objbase.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace {

using Args = std::map<std::string, std::string>;

bool g_verbose = false;

// The library's own log goes to stderr: stdout is the JSON channel.
void LogToStderr(ChiakiLogLevel level, const char *msg, void *) {
    char tag = 'I';
    switch (level) {
    case CHIAKI_LOG_DEBUG: tag = 'D'; break;
    case CHIAKI_LOG_VERBOSE: tag = 'V'; break;
    case CHIAKI_LOG_WARNING: tag = 'W'; break;
    case CHIAKI_LOG_ERROR: tag = 'E'; break;
    default: break;
    }
    std::fprintf(stderr, "[%c] %s\n", tag, msg);
}

void InitLog(ChiakiLog *log) {
    uint32_t mask = CHIAKI_LOG_ALL & ~static_cast<uint32_t>(CHIAKI_LOG_VERBOSE);
    if (!g_verbose)
        mask &= ~static_cast<uint32_t>(CHIAKI_LOG_DEBUG);
    chiaki_log_init(log, mask, LogToStderr, nullptr);
}

int64_t Qpc() {
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

double SecondsSince(int64_t then) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return static_cast<double>(Qpc() - then) / static_cast<double>(f.QuadPart);
}

std::string Arg(const Args &a, const char *key, const char *fallback = "") {
    auto it = a.find(key);
    return it == a.end() ? std::string(fallback) : it->second;
}
bool Has(const Args &a, const char *key) { return a.count(key) != 0; }

// The store path arrives as UTF-8 from the command line (main converts).
std::wstring StorePath(const Args &a) { return Widen(Arg(a, "store")); }

void SendConsole(const char *event, const StoredPairing &p) {
    JsonLine(event)
        .Add("name", p.nickname)
        .Add("id", p.id)
        .Add("host", p.host)
        .Add("type", p.IsPs5() ? "PS5" : "PS4")
        .Send();
}

// ---------------------------------------------------------------- discover

int CmdDiscover(const Args &a) {
    const double seconds = Has(a, "seconds") ? std::atof(Arg(a, "seconds").c_str()) : 2.0;
    for (const FoundConsole &c : DiscoverConsoles(seconds, Arg(a, "host"))) {
        JsonLine("console")
            .Add("name", c.name)
            .Add("type", c.type)
            .Add("host", c.address)
            .Add("id", c.id)
            .Add("system_version", c.systemVersion)
            .Add("ready", c.ready)
            .Add("app", c.runningApp)
            .Send();
    }
    JsonLine("done").Send();
    return 0;
}

// ---------------------------------------------------------------- PSN

int CmdLoginUrl() {
    JsonLine("login_url").Add("url", PsnLoginUrl()).Send();
    return 0;
}

int CmdAccount(const Args &a) {
    std::string redirect = Arg(a, "redirect");
    if (redirect.empty())
        std::getline(std::cin, redirect);
    while (!redirect.empty() && (redirect.back() == '\r' || redirect.back() == ' '))
        redirect.pop_back();
    PsnAccount account;
    std::string error;
    if (!PsnAccountFromRedirect(redirect, &account, &error)) {
        SendError(error);
        return 1;
    }
    JsonLine("account").Add("account_id", account.accountIdBase64).Add("online_id", account.onlineId).Send();
    return 0;
}

// ---------------------------------------------------------------- pairing

struct PairWait {
    HANDLE done = nullptr;
    ChiakiRegistEventType type = CHIAKI_REGIST_EVENT_TYPE_FINISHED_FAILED;
    ChiakiRegisteredHost host = {};
};

void OnRegist(ChiakiRegistEvent *event, void *user) {
    auto *w = static_cast<PairWait *>(user);
    w->type = event->type;
    if (event->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS && event->registered_host)
        w->host = *event->registered_host;
    SetEvent(w->done);
}

int CmdPair(const Args &a) {
    const std::string host = Arg(a, "host");
    const std::string pinText = Arg(a, "pin");
    if (host.empty() || pinText.size() != 8 || pinText.find_first_not_of("0123456789") != std::string::npos) {
        SendError("Pairing needs the console's address and the 8-digit code it shows.");
        return 2;
    }
    uint8_t accountId[8];
    if (!DecodeAccountId(Arg(a, "account"), accountId)) {
        SendError("Sign in to PlayStation Network first: pairing needs your account id.");
        return 2;
    }

    // What the console is decides how it is paired: ask it.
    int target = Has(a, "target") ? std::atoi(Arg(a, "target").c_str()) : 0;
    std::string type;
    if (!target) {
        for (const FoundConsole &c : DiscoverConsoles(1.5, host))
            if (c.address == host) {
                target = TargetFor(c);
                type = c.type;
            }
    }
    if (!target) {
        SendError("The console at " + host + " does not answer. Turn it on (not rest mode) and try again.");
        return 3;
    }
    JsonLine("pairing").Add("host", host).Add("type", type).Send();

    ChiakiLog log;
    InitLog(&log);
    ChiakiRegistInfo info = {};
    info.target = static_cast<ChiakiTarget>(target);
    info.host = host.c_str();
    info.broadcast = false;
    info.psn_online_id = nullptr;
    std::memcpy(info.psn_account_id, accountId, sizeof(accountId));
    info.pin = static_cast<uint32_t>(std::strtoul(pinText.c_str(), nullptr, 10));
    info.console_pin = 0;

    PairWait wait;
    wait.done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ChiakiRegist regist;
    ChiakiErrorCode err = chiaki_regist_start(&regist, &log, &info, OnRegist, &wait);
    if (err != CHIAKI_ERR_SUCCESS) {
        SendError(std::string("Pairing could not start: ") + chiaki_error_string(err));
        return 4;
    }
    // The console answers within seconds; the code it shows is valid for
    // about five minutes, so a minute of waiting is plenty.
    if (WaitForSingleObject(wait.done, 60000) != WAIT_OBJECT_0)
        chiaki_regist_stop(&regist);
    chiaki_regist_fini(&regist);

    if (wait.type != CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS) {
        SendError("The console refused the pairing. Check the 8-digit code (it changes each time the screen "
                  "opens) and that the console's user is signed in to the same PlayStation Network account.");
        return 5;
    }
    StoredPairing p;
    p.nickname = wait.host.server_nickname;
    p.id = ToHex(std::vector<uint8_t>(wait.host.server_mac, wait.host.server_mac + 6));
    p.host = host;
    p.target = wait.host.target;
    p.registKey.assign(reinterpret_cast<const uint8_t *>(wait.host.rp_regist_key),
                       reinterpret_cast<const uint8_t *>(wait.host.rp_regist_key) + CHIAKI_SESSION_AUTH_SIZE);
    p.morning.assign(wait.host.rp_key, wait.host.rp_key + 16);
    if (!StorePairing(StorePath(a), p)) {
        SendError("Paired, but the pairing could not be saved.");
        return 6;
    }
    SendConsole("paired", p);
    return 0;
}

int CmdImport(const Args &a) {
    std::vector<StoredPairing> found = ImportChiakiPairings();
    int count = 0;
    for (StoredPairing &p : found) {
        if (StorePairing(StorePath(a), p)) {
            SendConsole("paired", p);
            count++;
        }
    }
    JsonLine("imported").Add("count", count).Send();
    return 0;
}

int CmdList(const Args &a) {
    bool oldForm = false;
    const std::vector<StoredPairing> all = LoadPairings(StorePath(a), &oldForm);
    if (oldForm)
        SavePairings(StorePath(a), all);   // so that FlatVR's other bridge can read it
    for (const StoredPairing &p : all)
        SendConsole("paired", p);
    JsonLine("done").Send();
    return 0;
}

int CmdForget(const Args &a) {
    if (!ForgetPairing(StorePath(a), Arg(a, "name"))) {
        SendError("Could not update the pairing file.");
        return 1;
    }
    JsonLine("forgot").Add("name", Arg(a, "name")).Send();
    return 0;
}

// ---------------------------------------------------------------- wake

// The regist key is hex text ("1a2b3c4d", padded with NULs); as a number it is
// the wake credential.
uint64_t WakeCredential(const StoredPairing &p) {
    std::string text;
    for (uint8_t b : p.registKey) {
        if (!b)
            break;
        text += static_cast<char>(b);
    }
    return std::strtoull(text.c_str(), nullptr, 16);
}

bool SendWake(const StoredPairing &p, const std::string &host) {
    ChiakiLog log;
    InitLog(&log);
    return chiaki_discovery_wakeup(&log, nullptr, host.c_str(), WakeCredential(p), p.IsPs5()) == CHIAKI_ERR_SUCCESS;
}

// Waits until the console answers as on. False after `seconds`.
bool WaitReady(const std::string &host, double seconds, const std::atomic<bool> *quit) {
    const int64_t start = Qpc();
    while (SecondsSince(start) < seconds && !(quit && *quit)) {
        for (const FoundConsole &c : DiscoverConsoles(1.0, host))
            if (c.address == host && c.ready)
                return true;
    }
    return false;
}

int CmdWake(const Args &a) {
    std::vector<StoredPairing> all = LoadPairings(StorePath(a));
    const StoredPairing *p = FindPairing(all, Arg(a, "name"));
    if (!p) {
        SendError("That console is not paired.");
        return 2;
    }
    const std::string host = Arg(a, "host", p->host.c_str());
    if (!SendWake(*p, host)) {
        SendError("Could not send the wake signal to " + host + ".");
        return 3;
    }
    JsonLine("waking").Add("host", host).Send();
    return 0;
}

// ---------------------------------------------------------------- stream

struct Stream {
    ChiakiSession *session = nullptr;
    VideoOut video;
    AudioOut audio;
    ChiakiOpusDecoder opus = {};
    bool audioEnabled = true;
    std::atomic<bool> quit{false};
    std::atomic<bool> connected{false};
    std::atomic<int> quitReason{CHIAKI_QUIT_REASON_NONE};
    std::string quitText;
    std::mutex quitTextLock;
    std::atomic<bool> decodeFailed{false};
    HANDLE wake = nullptr;
    FILE *dump = nullptr;
    int64_t firstFrame = 0;
};

void OnEvent(ChiakiEvent *event, void *user) {
    auto *s = static_cast<Stream *>(user);
    switch (event->type) {
    case CHIAKI_EVENT_CONNECTED:
        s->connected = true;
        s->video.SetState(RPB_STATE_CONNECTING);
        JsonLine("connected").Send();
        break;
    case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
        // The console's user is locked with a passcode; the host asks for it
        // and sends "pin <digits>".
        JsonLine("login_pin_request").Add("incorrect", event->login_pin_request.pin_incorrect).Send();
        break;
    case CHIAKI_EVENT_RUMBLE:
        break;
    case CHIAKI_EVENT_QUIT: {
        s->quitReason = event->quit.reason;
        std::lock_guard<std::mutex> hold(s->quitTextLock);
        s->quitText = event->quit.reason_str ? event->quit.reason_str : "";
        s->quit = true;
        SetEvent(s->wake);
        break;
    }
    default:
        break;
    }
}

bool OnVideo(uint8_t *buf, size_t size, int32_t framesLost, bool /*recovered*/, void *user) {
    auto *s = static_cast<Stream *>(user);
    if (!s->firstFrame)
        s->firstFrame = Qpc();
    if (s->dump)
        std::fwrite(buf, 1, size, s->dump);
    const bool ok = s->video.Push(buf, size, framesLost);
    if (!ok && !s->decodeFailed.exchange(true))
        std::fprintf(stderr, "[bridge] a picture failed to decode; asking for a key frame\n");
    if (ok)
        s->decodeFailed = false;
    // false = the library asks the console for a fresh key frame.
    return ok;
}

void OnPcmSettings(uint32_t channels, uint32_t rate, void *user) {
    auto *s = static_cast<Stream *>(user);
    std::string error;
    if (!s->audio.Open(channels, rate, &error))
        JsonLine("audio").Add("ok", false).Add("message", error).Send();
    else
        JsonLine("audio").Add("ok", true).Add("channels", channels).Add("rate", rate).Send();
}

void OnPcmFrame(int16_t *buf, size_t samples, void *user) {
    static_cast<Stream *>(user)->audio.Write(buf, samples);
}

ChiakiVideoResolutionPreset ResolutionFor(int height) {
    if (height >= 1080) return CHIAKI_VIDEO_RESOLUTION_PRESET_1080p;
    if (height >= 720) return CHIAKI_VIDEO_RESOLUTION_PRESET_720p;
    if (height >= 540) return CHIAKI_VIDEO_RESOLUTION_PRESET_540p;
    return CHIAKI_VIDEO_RESOLUTION_PRESET_360p;
}

const char *QuitHint(int reason) {
    switch (reason) {
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_UNKNOWN:
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_CONNECTION_REFUSED:
        return "The console did not answer. Is it on, and on the same network?";
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE:
        return "Another device is using Remote Play on the console.";
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_CRASH:
        return "Remote Play crashed on the console. Restart the console.";
    case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_VERSION_MISMATCH:
        return "The console's software is too old or too new for this version.";
    case CHIAKI_QUIT_REASON_CTRL_UNKNOWN:
    case CHIAKI_QUIT_REASON_CTRL_CONNECTION_REFUSED:
    case CHIAKI_QUIT_REASON_CTRL_CONNECT_FAILED:
        return "The console dropped the connection.";
    case CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_DISCONNECTED:
        return "The console ended the session.";
    default:
        return "";
    }
}

// stdin while streaming: commands from the host, and its death (EOF).
void ReadCommands(Stream *s) {
    std::string line;
    while (std::getline(std::cin, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line == "quit") {
            break;
        } else if (!s->session) {
            continue;   // still waking: nothing to send it to
        } else if (line == "rest" && s->connected) {
            chiaki_session_goto_bed(s->session);
            JsonLine("resting").Send();
        } else if (line.rfind("pin ", 0) == 0) {
            const std::string pin = line.substr(4);
            chiaki_session_set_login_pin(s->session, reinterpret_cast<const uint8_t *>(pin.data()), pin.size());
        }
    }
    s->quit = true;
    SetEvent(s->wake);
}

int CmdStream(const Args &a) {
    std::vector<StoredPairing> all = LoadPairings(StorePath(a));
    const StoredPairing *pairing = FindPairing(all, Arg(a, "name"));
    if (!pairing) {
        SendError("That console is not paired yet.");
        return 3;
    }
    const std::string host = Arg(a, "host", pairing->host.c_str());
    if (host.empty()) {
        SendError("No address for the console.");
        return 2;
    }

    Stream s;
    s.wake = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s.audioEnabled = !Has(a, "no-audio");

    std::string error;
    const uint64_t luid = std::strtoull(Arg(a, "adapter", "0").c_str(), nullptr, 16);
    if (!s.video.Init(luid, Arg(a, "share"), &error)) {
        SendError(error);
        return 4;
    }
    if (Has(a, "dump")) {
        s.dump = _wfopen(Widen(Arg(a, "dump")).c_str(), L"wb");
        if (!s.dump) {
            SendError("Cannot write " + Arg(a, "dump"));
            return 5;
        }
    }

    // stdin from the start, so "quit" works while waking too.
    std::thread commands(ReadCommands, &s);
    commands.detach();

    if (Has(a, "wake")) {
        bool ready = false;
        for (const FoundConsole &c : DiscoverConsoles(1.0, host))
            if (c.address == host && c.ready)
                ready = true;
        if (!ready) {
            JsonLine("waking").Add("host", host).Send();
            SendWake(*pairing, host);
            // A PS4 takes about 20 seconds out of rest mode.
            if (!WaitReady(host, 45.0, &s.quit) && !s.quit) {
                SendError("The console did not wake up. Turn it on by hand.");
                s.video.SetState(RPB_STATE_ENDED);
                return 6;
            }
        }
    }
    if (s.quit)
        return 0;

    ChiakiLog log;
    InitLog(&log);
    ChiakiConnectInfo info = {};
    info.ps5 = pairing->IsPs5();
    info.host = host.c_str();
    std::memcpy(info.regist_key, pairing->registKey.data(), sizeof(info.regist_key));
    std::memcpy(info.morning, pairing->morning.data(), sizeof(info.morning));
    const int height = Has(a, "height") ? std::atoi(Arg(a, "height").c_str()) : 720;
    const int fps = Has(a, "fps") ? std::atoi(Arg(a, "fps").c_str()) : 60;
    chiaki_connect_video_profile_preset(&info.video_profile, ResolutionFor(height),
                                        fps >= 60 ? CHIAKI_VIDEO_FPS_PRESET_60 : CHIAKI_VIDEO_FPS_PRESET_30);
    if (Has(a, "bitrate"))
        info.video_profile.bitrate = static_cast<unsigned int>(std::atoi(Arg(a, "bitrate").c_str()));
    // H.264 on both consoles: Windows decodes it everywhere, on the card.
    info.video_profile.codec = CHIAKI_CODEC_H264;
    info.video_profile_auto_downgrade = true;
    info.enable_keyboard = false;
    info.enable_dualsense = false;
    info.packet_loss_max = 0.05;
    info.enable_idr_on_fec_failure = true;

    JsonLine("connecting")
        .Add("name", pairing->nickname)
        .Add("host", host)
        .Add("width", info.video_profile.width)
        .Add("height", info.video_profile.height)
        .Add("fps", info.video_profile.max_fps)
        .Add("decoder", s.video.OnCard() ? "card" : "processor")
        .Send();

    s.session = static_cast<ChiakiSession *>(std::calloc(1, sizeof(ChiakiSession)));
    ChiakiErrorCode err = chiaki_session_init(s.session, &info, &log);
    if (err != CHIAKI_ERR_SUCCESS) {
        SendError(std::string("Session could not start: ") + chiaki_error_string(err));
        std::free(s.session);
        return 7;
    }
    chiaki_session_set_event_cb(s.session, OnEvent, &s);
    chiaki_session_set_video_sample_cb(s.session, OnVideo, &s);
    if (s.audioEnabled) {
        chiaki_opus_decoder_init(&s.opus, &log);
        chiaki_opus_decoder_set_cb(&s.opus, OnPcmSettings, OnPcmFrame, &s);
        ChiakiAudioSink sink;
        chiaki_opus_decoder_get_sink(&s.opus, &sink);
        chiaki_session_set_audio_sink(s.session, &sink);
    }

    const int64_t started = Qpc();
    err = chiaki_session_start(s.session);
    if (err != CHIAKI_ERR_SUCCESS) {
        SendError(std::string("Session could not start: ") + chiaki_error_string(err));
        chiaki_session_fini(s.session);
        std::free(s.session);
        return 7;
    }
    GamepadForward pad;
    if (!Has(a, "no-pad"))
        pad.Start(s.session);

    const int seconds = Has(a, "seconds") ? std::atoi(Arg(a, "seconds").c_str()) : 0;
    bool announced = false;
    bool padAnnounced = false;
    int64_t lastStats = Qpc();
    uint64_t lastPublished = 0;
    while (!s.quit) {
        WaitForSingleObject(s.wake, 250);
        if (!s.firstFrame) {
            if (SecondsSince(started) > 30.0) {
                SendError("No picture from the console within 30 seconds.");
                break;
            }
            continue;
        }
        if (!announced && s.video.Published() > 0) {
            announced = true;
            JsonLine("streaming")
                .Add("width", s.video.Width())
                .Add("height", s.video.Height())
                .Add("first_picture_s", SecondsSince(started) - SecondsSince(s.firstFrame))
                .Send();
        }
        if (!padAnnounced && pad.PadSeen()) {
            padAnnounced = true;
            JsonLine("gamepad").Add("connected", true).Send();
        }
        if (SecondsSince(lastStats) >= 1.0) {
            const double span = SecondsSince(lastStats);
            const uint64_t published = s.video.Published();
            JsonLine("stats").Add("fps", static_cast<double>(published - lastPublished) / span).Send();
            lastPublished = published;
            lastStats = Qpc();
        }
        if (seconds > 0 && SecondsSince(s.firstFrame) >= seconds)
            break;
    }

    pad.Stop();
    chiaki_session_stop(s.session);
    chiaki_session_join(s.session);
    chiaki_session_fini(s.session);
    std::free(s.session);
    if (s.audioEnabled)
        chiaki_opus_decoder_fini(&s.opus);
    s.audio.Close();
    if (s.dump)
        std::fclose(s.dump);
    s.video.Shutdown();

    std::string text;
    {
        std::lock_guard<std::mutex> hold(s.quitTextLock);
        text = s.quitText;
    }
    const int reason = s.quitReason.load();
    JsonLine("ended")
        .Add("reason", chiaki_quit_reason_string(static_cast<ChiakiQuitReason>(reason)))
        .Add("detail", text)
        .Add("hint", QuitHint(reason))
        .Add("pictures", static_cast<unsigned long long>(s.video.Published()))
        .Send();
    return s.video.Published() > 0 ? 0 : 1;
}

void Usage() {
    std::fprintf(stderr,
                 "usage: remote-play-bridge <command> [options]\n"
                 "  discover  [--host <addr>] [--seconds S]\n"
                 "  login-url\n"
                 "  account   [--redirect <url>]\n"
                 "  pair      --store <file> --host <addr> --pin <8 digits> --account <base64>\n"
                 "  import    --store <file>\n"
                 "  list      --store <file>\n"
                 "  forget    --store <file> --name <console>\n"
                 "  wake      --store <file> --name <console> [--host <addr>]\n"
                 "  stream    --store <file> [--name <console>] [--host <addr>] [--wake] [--share <name>]\n"
                 "            [--adapter <luid hex>] [--height 720] [--fps 60] [--bitrate <kbps>]\n"
                 "            [--no-audio] [--no-pad] [--dump <file.h264>] [--seconds N] [--verbose]\n");
}

} // namespace

int wmain(int argc, wchar_t **wargv) {
    if (argc < 2) {
        Usage();
        return 2;
    }
    const std::string command = Narrow(wargv[1]);
    Args args;
    for (int i = 2; i < argc; i++) {
        std::string key = Narrow(wargv[i]);
        if (key.rfind("--", 0) != 0) {
            std::fprintf(stderr, "unexpected argument: %s\n", key.c_str());
            Usage();
            return 2;
        }
        key = key.substr(2);
        // A flag is followed by a value unless the next word is another flag.
        if (i + 1 < argc && std::wcsncmp(wargv[i + 1], L"--", 2) != 0)
            args[key] = Narrow(wargv[++i]);
        else
            args[key] = "";
    }
    g_verbose = Has(args, "verbose");

    // Media Foundation, WASAPI and the library's threads share one apartment.
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    if (chiaki_lib_init() != CHIAKI_ERR_SUCCESS) {
        SendError("The Remote Play library failed to start.");
        return 4;
    }

    const bool needsStore = command == "pair" || command == "import" || command == "list" || command == "forget" ||
                            command == "wake" || command == "stream";
    if (needsStore && Arg(args, "store").empty()) {
        SendError("--store <file> is required.");
        return 2;
    }

    if (command == "discover") return CmdDiscover(args);
    if (command == "login-url") return CmdLoginUrl();
    if (command == "account") return CmdAccount(args);
    if (command == "pair") return CmdPair(args);
    if (command == "import") return CmdImport(args);
    if (command == "list") return CmdList(args);
    if (command == "forget") return CmdForget(args);
    if (command == "wake") return CmdWake(args);
    if (command == "stream") return CmdStream(args);
    Usage();
    return 2;
}
