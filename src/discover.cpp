// SPDX-License-Identifier: AGPL-3.0-only
#include "discover.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <chiaki/discovery.h>

#include <chrono>
#include <cstring>
#include <sstream>

#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ws2_32.lib")

namespace {

struct Probe {
    unsigned short port;
    const char *version;
};
// PS4 listens on 987, PS5 on 9302; each wants its own protocol version.
const Probe kProbes[] = {{987, "00020020"}, {9302, "00030010"}};

struct LocalNet {
    in_addr address;
    in_addr broadcast;
};

std::vector<LocalNet> LocalNetworks() {
    std::vector<LocalNet> out;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buf(size);
    auto *list = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buf.data());
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, list, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        list = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buf.data());
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, list, &size);
    }
    if (rc != NO_ERROR)
        return out;
    for (auto *a = list; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            continue;
        for (auto *u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET)
                continue;
            const in_addr ip = reinterpret_cast<sockaddr_in *>(u->Address.lpSockaddr)->sin_addr;
            const uint32_t host = ntohl(ip.s_addr);
            if ((host >> 16) == 0xA9FE)   // 169.254.x.x: no network behind it
                continue;
            const unsigned prefix = u->OnLinkPrefixLength;
            const uint32_t mask = prefix == 0 ? 0 : (prefix >= 32 ? 0xFFFFFFFFu : ~((1u << (32 - prefix)) - 1));
            LocalNet net;
            net.address = ip;
            net.broadcast.s_addr = htonl((host & mask) | ~mask);
            out.push_back(net);
        }
    }
    return out;
}

std::string Field(const std::string &text, const char *key) {
    std::istringstream in(text);
    std::string line;
    const size_t n = std::strlen(key);
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() > n && line.compare(0, n, key) == 0 && line[n] == ':')
            return line.substr(n + 1);
    }
    return {};
}

void SendSearch(SOCKET s, in_addr to) {
    for (const Probe &p : kProbes) {
        char msg[128];
        int len = std::snprintf(msg, sizeof(msg), "SRCH * HTTP/1.1\ndevice-discovery-protocol-version:%s\n", p.version);
        sockaddr_in dst = {};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(p.port);
        dst.sin_addr = to;
        sendto(s, msg, len, 0, reinterpret_cast<sockaddr *>(&dst), sizeof(dst));
    }
}

} // namespace

int TargetFor(const FoundConsole &console) {
    if (console.type == "PS5")
        return CHIAKI_TARGET_PS5_1;
    // PS4: the library's own rule. The target names a protocol version, not the
    // system's: 10 came with system 8.00, 9 with system 7.00.
    ChiakiDiscoveryHost host = {};
    host.system_version = console.systemVersion.c_str();
    host.device_discovery_protocol_version = CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS4;
    const ChiakiTarget target = chiaki_discovery_host_system_version_target(&host);
    // An answer without a readable version: take it for a current system.
    return target == CHIAKI_TARGET_PS4_UNKNOWN ? CHIAKI_TARGET_PS4_10 : target;
}

std::vector<FoundConsole> DiscoverConsoles(double seconds, const std::string &directHost) {
    std::vector<FoundConsole> found;
    std::vector<SOCKET> sockets;
    std::vector<std::pair<SOCKET, in_addr>> broadcastBy;   // a bound socket and its network's broadcast

    std::vector<LocalNet> nets = LocalNetworks();
    // One socket per network, bound to its address, so the broadcast leaves by
    // that network and not only by whichever one the routing table prefers.
    for (const LocalNet &net : nets) {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET)
            continue;
        BOOL yes = TRUE;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char *>(&yes), sizeof(yes));
        sockaddr_in local = {};
        local.sin_family = AF_INET;
        local.sin_addr = net.address;
        if (bind(s, reinterpret_cast<sockaddr *>(&local), sizeof(local)) != 0) {
            closesocket(s);
            continue;
        }
        sockets.push_back(s);
        broadcastBy.emplace_back(s, net.broadcast);
    }
    // And one unbound socket for the console asked for by address.
    SOCKET direct = INVALID_SOCKET;
    in_addr directAddr = {};
    if (!directHost.empty() && inet_pton(AF_INET, directHost.c_str(), &directAddr) == 1) {
        direct = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (direct != INVALID_SOCKET)
            sockets.push_back(direct);
    }

    const auto start = std::chrono::steady_clock::now();
    auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
    double nextSend = 0.0;
    while (elapsed() < seconds && !sockets.empty()) {
        // A console in rest mode can miss one packet; ask three times.
        if (elapsed() >= nextSend) {
            for (const auto &[s, broadcast] : broadcastBy) {
                SendSearch(s, broadcast);
                in_addr all;
                all.s_addr = INADDR_BROADCAST;
                SendSearch(s, all);
            }
            if (direct != INVALID_SOCKET)
                SendSearch(direct, directAddr);
            nextSend += seconds / 3.0;
        }

        fd_set set;
        FD_ZERO(&set);
        for (SOCKET s : sockets)
            FD_SET(s, &set);
        timeval tv = {0, 100 * 1000};
        if (select(0, &set, nullptr, nullptr, &tv) <= 0)
            continue;
        for (SOCKET s : sockets) {
            if (!FD_ISSET(s, &set))
                continue;
            char buf[2048];
            sockaddr_in from = {};
            int fromLen = sizeof(from);
            int n = recvfrom(s, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr *>(&from), &fromLen);
            if (n <= 0)
                continue;
            buf[n] = 0;
            std::string text(buf, n);
            if (text.compare(0, 9, "HTTP/1.1 ") != 0)
                continue;

            FoundConsole c;
            char addr[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &from.sin_addr, addr, sizeof(addr));
            c.address = addr;
            // "200 Ok" while on, "620 Server Standby" in rest mode.
            c.ready = text.compare(9, 3, "200") == 0;
            c.name = Field(text, "host-name");
            c.type = Field(text, "host-type");
            // Lower case, as the pairing file keeps it (the console sends it
            // upper case).
            c.id = Field(text, "host-id");
            for (char &ch : c.id)
                ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            c.systemVersion = Field(text, "system-version");
            c.runningApp = Field(text, "running-app-name");

            bool seen = false;
            for (FoundConsole &f : found)
                if ((!c.id.empty() && f.id == c.id) || f.address == c.address) {
                    f = c;
                    seen = true;
                }
            if (!seen)
                found.push_back(c);
        }
    }
    for (SOCKET s : sockets)
        closesocket(s);
    return found;
}
