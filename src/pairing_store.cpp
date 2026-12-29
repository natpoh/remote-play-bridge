// SPDX-License-Identifier: AGPL-3.0-only
#include "pairing_store.h"

#include <windows.h>

#include <cstdio>
#include <fstream>
#include <sstream>

namespace {

const wchar_t *kChiakiHostsKey = L"Software\\Chiaki\\Chiaki\\registered_hosts";

// A value as text. Qt stores a string holding a NUL character as REG_BINARY
// (UTF-16 bytes) instead of REG_SZ, because REG_SZ would stop at the NUL - and
// the regist key is padded with NULs, so both kinds turn up for one field.
bool ReadText(HKEY key, const wchar_t *name, std::wstring *out) {
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS)
        return false;
    if (type != REG_SZ && type != REG_BINARY)
        return false;
    std::vector<uint8_t> raw(bytes + sizeof(wchar_t));
    if (RegQueryValueExW(key, name, nullptr, &type, raw.data(), &bytes) != ERROR_SUCCESS)
        return false;
    size_t chars = bytes / sizeof(wchar_t);
    out->assign(reinterpret_cast<const wchar_t *>(raw.data()), chars);
    // REG_SZ counts its terminator; a REG_BINARY string has none to drop.
    if (type == REG_SZ && !out->empty() && out->back() == L'\0')
        out->pop_back();
    return true;
}

bool ReadInt(HKEY key, const wchar_t *name, int *out) {
    DWORD type = 0, value = 0, bytes = sizeof(value);
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE *>(&value), &bytes) != ERROR_SUCCESS)
        return false;
    if (type != REG_DWORD)
        return false;
    *out = static_cast<int>(value);
    return true;
}

bool SameConsole(const StoredPairing &a, const StoredPairing &b) {
    if (!a.id.empty() && !b.id.empty())
        return a.id == b.id;
    return a.nickname == b.nickname;
}

} // namespace

std::wstring Widen(const std::string &utf8) {
    if (utf8.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::string Narrow(const std::wstring &text) {
    if (text.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string ToHex(const std::vector<uint8_t> &bytes) {
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out += kDigits[b >> 4];
        out += kDigits[b & 15];
    }
    return out;
}

std::vector<uint8_t> FromHex(const std::string &text) {
    auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<uint8_t> out;
    if (text.size() % 2)
        return out;
    for (size_t i = 0; i < text.size(); i += 2) {
        int hi = digit(text[i]), lo = digit(text[i + 1]);
        if (hi < 0 || lo < 0)
            return {};
        out.push_back(static_cast<uint8_t>(hi * 16 + lo));
    }
    return out;
}

std::vector<uint8_t> DecodeQtByteArray(const std::wstring &text) {
    static const std::wstring kOpen = L"@ByteArray(";
    size_t begin = 0, end = text.size();
    if (text.size() > kOpen.size() && text.compare(0, kOpen.size(), kOpen) == 0 && text.back() == L')') {
        begin = kOpen.size();
        end = text.size() - 1;
    }
    std::vector<uint8_t> out;
    out.reserve(end - begin);
    for (size_t i = begin; i < end; i++)
        out.push_back(static_cast<uint8_t>(text[i] & 0xFF));
    return out;
}

std::vector<StoredPairing> LoadPairings(const std::wstring &storePath, bool *oldForm) {
    std::vector<StoredPairing> out;
    std::vector<std::string> types;
    if (oldForm)
        *oldForm = false;
    std::ifstream in(storePath, std::ios::binary);
    if (!in)
        return out;
    std::string line;
    StoredPairing *cur = nullptr;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line == "[console]") {
            out.emplace_back();
            types.emplace_back();
            cur = &out.back();
            continue;
        }
        size_t eq = line.find('=');
        if (!cur || eq == std::string::npos)
            continue;
        std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "name") cur->nickname = value;
        else if (key == "id") cur->id = value;
        else if (key == "host") cur->host = value;
        else if (key == "target") cur->target = std::atoi(value.c_str());
        else if (key == "regist_key") cur->registKey = FromHex(value);
        else if (key == "type") types.back() = value;
        else if (key == "rp_key") cur->morning = FromHex(value);
        else if (key == "morning") {   // rp_key's name before it was shared
            cur->morning = FromHex(value);
            if (oldForm)
                *oldForm = true;
        }
    }
    std::vector<StoredPairing> usable;
    for (size_t i = 0; i < out.size(); i++) {
        StoredPairing &p = out[i];
        // The type decides; the target is this bridge's own finer note and is
        // missing when the other bridge wrote the file.
        if (!types[i].empty() && (p.target == 0 || p.IsPs5() != (types[i] == "PS5")))
            p.target = types[i] == "PS5" ? 1000100 : 1000;
        if (p.Usable())
            usable.push_back(std::move(p));
    }
    return usable;
}

bool SavePairings(const std::wstring &storePath, const std::vector<StoredPairing> &pairings) {
    std::ostringstream text;
    text << "# Console pairings made by remote-play-bridge. The keys open a session\n"
            "# with the console: keep this file private.\n";
    for (const StoredPairing &p : pairings) {
        text << "[console]\n"
             << "name=" << p.nickname << "\n"
             << "id=" << p.id << "\n"
             << "host=" << p.host << "\n"
             << "type=" << (p.IsPs5() ? "PS5" : "PS4") << "\n"
             << "target=" << p.target << "\n"
             << "regist_key=" << ToHex(p.registKey) << "\n"
             << "rp_key=" << ToHex(p.morning) << "\n";
    }
    // Written beside the file and moved over it, so a crash mid-write cannot
    // leave the pairings half there.
    std::wstring temp = storePath + L".new";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out)
            return false;
        const std::string s = text.str();
        out.write(s.data(), static_cast<std::streamsize>(s.size()));
        if (!out)
            return false;
    }
    return MoveFileExW(temp.c_str(), storePath.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

bool StorePairing(const std::wstring &storePath, const StoredPairing &pairing) {
    std::vector<StoredPairing> all = LoadPairings(storePath);
    bool replaced = false;
    for (StoredPairing &p : all)
        if (SameConsole(p, pairing)) {
            p = pairing;
            replaced = true;
        }
    if (!replaced)
        all.push_back(pairing);
    return SavePairings(storePath, all);
}

bool ForgetPairing(const std::wstring &storePath, const std::string &nickname) {
    std::vector<StoredPairing> all = LoadPairings(storePath);
    std::vector<StoredPairing> kept;
    for (StoredPairing &p : all)
        if (p.nickname != nickname)
            kept.push_back(std::move(p));
    return SavePairings(storePath, kept);
}

const StoredPairing *FindPairing(const std::vector<StoredPairing> &pairings, const std::string &nickname) {
    for (const StoredPairing &p : pairings)
        if (nickname.empty() || p.nickname == nickname)
            return &p;
    return nullptr;
}

std::vector<StoredPairing> ImportChiakiPairings() {
    std::vector<StoredPairing> out;
    HKEY hosts = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kChiakiHostsKey, 0, KEY_READ, &hosts) != ERROR_SUCCESS)
        return out;

    for (DWORD index = 0;; index++) {
        wchar_t name[64];
        DWORD nameChars = 64;
        if (RegEnumKeyExW(hosts, index, name, &nameChars, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
            break;
        HKEY entry = nullptr;
        if (RegOpenKeyExW(hosts, name, 0, KEY_READ, &entry) != ERROR_SUCCESS)
            continue;

        StoredPairing pairing;
        std::wstring text;
        if (ReadText(entry, L"server_nickname", &text))
            pairing.nickname = Narrow(text);
        ReadInt(entry, L"target", &pairing.target);
        if (ReadText(entry, L"rp_regist_key", &text))
            pairing.registKey = DecodeQtByteArray(text);
        if (ReadText(entry, L"rp_key", &text))
            pairing.morning = DecodeQtByteArray(text);
        if (ReadText(entry, L"server_mac", &text)) {
            std::vector<uint8_t> mac = DecodeQtByteArray(text);
            if (mac.size() == 6)
                pairing.id = ToHex(mac);
        }
        RegCloseKey(entry);

        // A pairing without both keys cannot open a session; leave it out
        // rather than hand the caller something that fails later with a less
        // clear error.
        if (pairing.Usable())
            out.push_back(std::move(pairing));
    }
    RegCloseKey(hosts);
    return out;
}
