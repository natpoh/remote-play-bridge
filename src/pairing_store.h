// SPDX-License-Identifier: AGPL-3.0-only
//
// Console pairings: the keys a console handed out when it was paired, which
// every later session needs.
//
// The bridge keeps them in a small text file whose path the host passes as
// --store, one [console] block per console. FlatVR's other bridge reads and
// writes the same file, so its words are Sony's own (regist_key, rp_key) and
// the console's type is spelled out. It can also take over a pairing
// the chiaki-ng desktop app made (registry, see ImportChiakiPairings), so a
// console already paired there needs no second PIN.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct StoredPairing {
    std::string nickname;             // "PS4-298", as the console calls itself
    std::string id;                   // the console's MAC as 12 hex digits, or empty
    std::string host;                 // the address it was last seen at
    int target = 0;                   // ChiakiTarget: 1000 = PS4 on system 8+, 1000100 = PS5
    std::vector<uint8_t> registKey;   // 16 bytes, padded with zeros
    std::vector<uint8_t> morning;     // 16 bytes ("rp_key" in chiaki-ng)

    bool Usable() const { return registKey.size() == 16 && morning.size() == 16; }
    bool IsPs5() const { return target >= 1000000; }
};

// `oldForm`, when given, becomes true for a file from before rp_key and type:
// writing it again puts it in the shared words.
std::vector<StoredPairing> LoadPairings(const std::wstring &storePath, bool *oldForm = nullptr);
bool SavePairings(const std::wstring &storePath, const std::vector<StoredPairing> &pairings);
// Adds or replaces the pairing for the same console (same id, or same name
// when either id is missing) and writes the file.
bool StorePairing(const std::wstring &storePath, const StoredPairing &pairing);
bool ForgetPairing(const std::wstring &storePath, const std::string &nickname);

// The pairing by console name; the first one when the name is empty.
const StoredPairing *FindPairing(const std::vector<StoredPairing> &pairings, const std::string &nickname);

// Every usable pairing the chiaki-ng desktop app holds. Empty when there is none.
std::vector<StoredPairing> ImportChiakiPairings();

// Qt writes a byte array as the text "@ByteArray(...)", one character per byte.
// Returns the bytes between the brackets, or the text's own bytes when the
// wrapper is absent. Split out so it can be tested without a registry.
std::vector<uint8_t> DecodeQtByteArray(const std::wstring &text);

std::string ToHex(const std::vector<uint8_t> &bytes);
std::vector<uint8_t> FromHex(const std::string &text);
std::wstring Widen(const std::string &utf8);
std::string Narrow(const std::wstring &text);
