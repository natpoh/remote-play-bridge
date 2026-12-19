// SPDX-License-Identifier: AGPL-3.0-only
//
// Finding consoles on the local network: the search packet every Remote Play
// client sends, to every network the PC is on, and the consoles' answers.
#pragma once

#include <string>
#include <vector>

struct FoundConsole {
    std::string name;          // host-name
    std::string type;          // "PS4" or "PS5"
    std::string address;       // where the answer came from
    std::string id;            // host-id: the MAC, 12 hex digits
    std::string systemVersion; // "14050001"
    std::string runningApp;    // what it is running, when it says
    bool ready = false;        // false = rest mode (standby)
};

// Searches for `seconds`, on every IPv4 network the PC is on, plus `directHost`
// when it is not empty (a console on another subnet answers to its address).
std::vector<FoundConsole> DiscoverConsoles(double seconds, const std::string &directHost);

// ChiakiTarget for a console that answered: what a pairing or a session needs.
int TargetFor(const FoundConsole &console);
