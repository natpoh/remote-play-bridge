// SPDX-License-Identifier: AGPL-3.0-only
//
// The PlayStation Network account id that pairing a PS4 (firmware 7+) or a PS5
// asks for. It comes from Sony's sign-in page: the person signs in in their own
// browser, the page ends on an address that carries a one-time code, and that
// code is traded for the account's id here. No password passes through us.
#pragma once

#include <cstdint>
#include <string>

// The sign-in page to open in a browser.
std::string PsnLoginUrl();

struct PsnAccount {
    std::string accountIdBase64;   // 8 bytes, little-endian user id, base64
    std::string onlineId;          // the account's public name, when Sony gives it
};

// `redirectUrl` is the address the sign-in page ended on (it holds "code=").
// Returns false with `error` set when the code is missing, used or refused.
bool PsnAccountFromRedirect(const std::string &redirectUrl, PsnAccount *account, std::string *error);

// 8 bytes from the base64 form, for the pairing request. False when malformed.
bool DecodeAccountId(const std::string &base64, uint8_t out[8]);
