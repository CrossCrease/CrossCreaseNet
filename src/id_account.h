// SPDX-FileCopyrightText: 2026 CrossCrease
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The player's CrossCrease ID on this PC: one file shared by the CrossCrease launcher and every
// CrossCrease game, and the requests signed with it. Format and path: README.md, "The ID file".

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace CrossCrease::FriendsPanel::IdAccount {

struct Account {
    std::string id;     // 32 hex characters
    std::string name;   // the CrossCrease name
    std::string secret; // this PC's secret from register or signin (64 hex characters)
};

// %APPDATA%\CrossCrease\crosscrease-id.json on Windows; $XDG_CONFIG_HOME/CrossCrease (or
// ~/.config/CrossCrease) elsewhere. CROSSCREASE_ID_FILE overrides it (tests).
std::filesystem::path FilePath();
std::optional<Account> Load();
// Atomic (written next to the file, then renamed). False when it cannot be written.
bool Save(const Account& account);
void Remove();

// https://net.crosscrease.com/v1; CROSSCREASE_ID_URL overrides it (http:// only for this PC).
std::string ServiceUrl();

// POSTs a JSON body to the ID service and returns the status (0: not reached) and the body. Windows:
// WinHTTP with the system's certificate checks; elsewhere 0 (the game supplies Host::https_post).
std::pair<int, std::string> HttpsPost(const std::string& url, const std::string& body);

std::string HmacSha256Hex(const std::string& key, const std::string& text);
std::string Sha256Hex(const std::string& text);
// Random bytes from the system's cryptographic generator, as hex (empty if it failed).
std::string RandomHex(size_t bytes);
// Opens an https:// address in the player's web browser (Sign in with Discord). False if it could not.
bool OpenInBrowser(const std::string& url);
// {"id", "time", "payload", "signature"} for a player request, as the ID service expects.
std::string SignedRequest(const Account& account, const nlohmann::json& data);

} // namespace CrossCrease::FriendsPanel::IdAccount
