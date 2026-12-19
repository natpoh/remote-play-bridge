// SPDX-License-Identifier: AGPL-3.0-only
#include "psn_login.h"

#include "pairing_store.h"

#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>

#include <cstring>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "crypt32.lib")

namespace {

// The identity of Sony's own Remote Play client for Windows: the sign-in page
// only redirects with a code for a client it knows. The same values every open
// Remote Play client uses (chiaki-ng: scripts/psn-account-id.py).
const char *kClientId = "ba495a24-818c-472b-b12d-ff231c1b5745";
const char *kClientSecret = "mvaiZkRsAsI1IBkY";
const char *kRedirect = "https://remoteplay.dl.playstation.net/remoteplay/redirect";
const wchar_t *kAuthHost = L"auth.api.sonyentertainmentnetwork.com";
const wchar_t *kTokenPath = L"/2.0/oauth/token";

std::string Base64(const uint8_t *data, size_t size) {
    DWORD chars = 0;
    CryptBinaryToStringA(data, static_cast<DWORD>(size), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &chars);
    std::string out(chars, '\0');
    CryptBinaryToStringA(data, static_cast<DWORD>(size), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &chars);
    out.resize(chars);
    return out;
}

std::string UrlEncode(const std::string &s) {
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

std::string UrlDecode(const std::string &s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            out += static_cast<char>(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

// The value of `name` in the query of `url`, or empty.
std::string QueryValue(const std::string &url, const std::string &name) {
    size_t q = url.find('?');
    if (q == std::string::npos)
        return {};
    std::string query = url.substr(q + 1);
    size_t hash = query.find('#');
    if (hash != std::string::npos)
        query = query.substr(0, hash);
    size_t pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == name)
            return UrlDecode(pair.substr(eq + 1));
        if (amp == std::string::npos)
            break;
        pos = amp + 1;
    }
    return {};
}

// A plain string field of a flat JSON object - enough for Sony's two answers.
std::string JsonField(const std::string &json, const std::string &key) {
    const std::string needle = "\"" + key + "\"";
    size_t k = json.find(needle);
    if (k == std::string::npos)
        return {};
    size_t colon = json.find(':', k + needle.size());
    if (colon == std::string::npos)
        return {};
    size_t v = json.find_first_not_of(" \t\r\n", colon + 1);
    if (v == std::string::npos)
        return {};
    if (json[v] == '"') {
        size_t end = json.find('"', v + 1);
        return end == std::string::npos ? std::string() : json.substr(v + 1, end - v - 1);
    }
    size_t end = json.find_first_of(",}", v);
    return json.substr(v, end == std::string::npos ? std::string::npos : end - v);
}

// One HTTPS request to Sony's sign-in server with the client's basic auth.
bool Request(const wchar_t *method, const std::wstring &path, const std::string &body, int *status,
             std::string *response, std::string *error) {
    HINTERNET session = WinHttpOpen(L"remote-play-bridge/0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        *error = "WinHTTP is not available.";
        return false;
    }
    HINTERNET connect = WinHttpConnect(session, kAuthHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, method, path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                      WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                : nullptr;
    bool ok = false;
    if (request) {
        const std::string credentials = std::string(kClientId) + ":" + kClientSecret;
        std::wstring headers = L"Authorization: Basic " +
                               Widen(Base64(reinterpret_cast<const uint8_t *>(credentials.data()), credentials.size())) +
                               L"\r\n";
        if (!body.empty())
            headers += L"Content-Type: application/x-www-form-urlencoded\r\n";
        ok = WinHttpSendRequest(request, headers.c_str(), static_cast<DWORD>(-1L),
                                body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char *>(body.data()),
                                static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) &&
             WinHttpReceiveResponse(request, nullptr);
        if (ok) {
            DWORD code = 0, size = sizeof(code);
            WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &code, &size, WINHTTP_NO_HEADER_INDEX);
            *status = static_cast<int>(code);
            response->clear();
            for (;;) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(request, &avail) || avail == 0)
                    break;
                std::vector<char> chunk(avail);
                DWORD read = 0;
                if (!WinHttpReadData(request, chunk.data(), avail, &read) || read == 0)
                    break;
                response->append(chunk.data(), read);
            }
        } else {
            *error = "Could not reach Sony's sign-in server (error " + std::to_string(GetLastError()) + ").";
        }
    } else {
        *error = "Could not open a connection to Sony's sign-in server.";
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}

} // namespace

std::string PsnLoginUrl() {
    return std::string("https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize"
                       "?service_entity=urn:service-entity:psn&response_type=code&client_id=") +
           kClientId + "&redirect_uri=" + kRedirect +
           "&scope=psn:clientapp&request_locale=en_US&ui=pr&service_logo=ps&layout_type=popup"
           "&smcid=remoteplay&prompt=always&PlatformPrivacyWs1=minimal&";
}

bool PsnAccountFromRedirect(const std::string &redirectUrl, PsnAccount *account, std::string *error) {
    const std::string code = QueryValue(redirectUrl, "code");
    if (code.empty()) {
        *error = "That address has no sign-in code in it. Copy the whole address of the page you land on "
                 "after signing in (it starts with https://remoteplay.dl.playstation.net/).";
        return false;
    }

    int status = 0;
    std::string response;
    const std::string body = "grant_type=authorization_code&code=" + UrlEncode(code) + "&redirect_uri=" + kRedirect + "&";
    if (!Request(L"POST", kTokenPath, body, &status, &response, error))
        return false;
    if (status != 200) {
        *error = "Sony refused the sign-in code (HTTP " + std::to_string(status) +
                 "). The code works once and for a few minutes: sign in again and paste the new address.";
        return false;
    }
    const std::string token = JsonField(response, "access_token");
    if (token.empty()) {
        *error = "Sony's answer had no access token.";
        return false;
    }

    if (!Request(L"GET", std::wstring(kTokenPath) + L"/" + Widen(UrlEncode(token)), std::string(), &status, &response, error))
        return false;
    if (status != 200) {
        *error = "Sony would not say which account signed in (HTTP " + std::to_string(status) + ").";
        return false;
    }
    const std::string userId = JsonField(response, "user_id");
    if (userId.empty()) {
        *error = "Sony's answer had no account id.";
        return false;
    }
    const unsigned long long id = std::strtoull(userId.c_str(), nullptr, 10);
    uint8_t bytes[8];
    for (int i = 0; i < 8; i++)
        bytes[i] = static_cast<uint8_t>(id >> (8 * i));
    account->accountIdBase64 = Base64(bytes, 8);
    account->onlineId = JsonField(response, "online_id");
    return true;
}

bool DecodeAccountId(const std::string &base64, uint8_t out[8]) {
    DWORD size = 0;
    if (!CryptStringToBinaryA(base64.c_str(), 0, CRYPT_STRING_BASE64, nullptr, &size, nullptr, nullptr) || size != 8)
        return false;
    return CryptStringToBinaryA(base64.c_str(), 0, CRYPT_STRING_BASE64, out, &size, nullptr, nullptr) && size == 8;
}
