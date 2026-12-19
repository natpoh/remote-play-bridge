// SPDX-License-Identifier: AGPL-3.0-only
//
// One JSON object per line on stdout: how the bridge talks to the program that
// started it. Small and self-contained so the protocol needs no library.
#pragma once

#include <cstdio>
#include <mutex>
#include <string>

class JsonLine {
public:
    explicit JsonLine(const char *event) { Add("event", event); }

    JsonLine &Add(const char *key, const std::string &value) {
        Key(key);
        m_text += '"';
        for (unsigned char c : value) {
            switch (c) {
            case '"': m_text += "\\\""; break;
            case '\\': m_text += "\\\\"; break;
            case '\n': m_text += "\\n"; break;
            case '\r': m_text += "\\r"; break;
            case '\t': m_text += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    m_text += buf;
                } else {
                    m_text += static_cast<char>(c);
                }
            }
        }
        m_text += '"';
        return *this;
    }
    JsonLine &Add(const char *key, const char *value) { return Add(key, std::string(value ? value : "")); }
    JsonLine &Add(const char *key, long long value) {
        Key(key);
        m_text += std::to_string(value);
        return *this;
    }
    JsonLine &Add(const char *key, int value) { return Add(key, static_cast<long long>(value)); }
    JsonLine &Add(const char *key, unsigned value) { return Add(key, static_cast<long long>(value)); }
    JsonLine &Add(const char *key, unsigned long long value) { return Add(key, static_cast<long long>(value)); }
    JsonLine &Add(const char *key, double value) {
        Key(key);
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.3f", value);
        m_text += buf;
        return *this;
    }
    JsonLine &Add(const char *key, bool value) {
        Key(key);
        m_text += value ? "true" : "false";
        return *this;
    }

    void Send() {
        static std::mutex lock;
        std::lock_guard<std::mutex> hold(lock);
        std::fputs(m_text.c_str(), stdout);
        std::fputs("}\n", stdout);
        std::fflush(stdout);
    }

private:
    void Key(const char *key) {
        m_text += m_text.empty() ? "{" : ",";
        m_text += '"';
        m_text += key;
        m_text += "\":";
    }
    std::string m_text;
};

// The usual failure line: {"event":"error","message":...}.
inline void SendError(const std::string &message) { JsonLine("error").Add("message", message).Send(); }
