// SPDX-FileCopyrightText: 2026 CrossCrease
// SPDX-License-Identifier: GPL-2.0-or-later

// CrossCrease friends panel: one in-game friends panel for every CrossCrease game.
//
// A slim panel drawn over the game: friends with the game they are running, their name there and
// where they are in it (main menu, Be A Pro, an Online Versus match with the score), friend
// requests and player search, private chat, the current match or party chat, and Online Versus
// challenges. First written for NHL 27 (Faceoff); every CrossCrease game uses this same panel.
//
// F3 opens and closes the panel; while it is open the mouse and keyboard go to the panel, never to
// the game, and Esc goes back or closes it. New messages, friend requests and challenges show as
// small notices in the top right corner; their buttons can be clicked while the panel is closed.
//
// The panel needs Dear ImGui (1.92 or newer), SDL3 and nlohmann/json. Each game supplies a Host:
// how a request reaches the CrossCrease service, and the few game-specific things below.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

union SDL_Event;
struct SDL_Window;
struct ImGuiIO;

namespace CrossCrease::FriendsPanel {

struct Reply {
    int status = 0;      // HTTP-like status; 0: the service could not be reached
    nlohmann::json body; // always an object
};

struct TeamInvite {
    std::string id, label, instructions;
    std::string group = "Team play";
};

struct Host {
    // The game, as the CrossCrease ID service names it: "nhl17", "nhl20", "nhl27".
    std::string game;
    // Online Versus challenge modes the game offers: {id, label}, for example
    // {{"casual", "Casual"}, {"competitive", "Competitive"}}. One mode: no mode menu.
    std::vector<std::pair<std::string, std::string>> modes;
    // Sends one request ({"op": ...}) and waits for its reply. Called on the panel's own thread.
    std::function<Reply(const nlohmann::json& request)> post;
    // Optional: where the player is in the game right now, sent with every state poll, for
    // example {"place": "online_versus_match", "label": "Online Versus", "home": "TOR",
    // "away": "MTL", "homeScore": 2, "awayScore": 1, "period": "2nd", "clock": "12:31"}.
    // Return null when unknown. Called on the panel's own thread.
    std::function<nlohmann::json()> where;
    // Optional: after a challenge was accepted, takes the player into Online Versus (on its own
    // thread; may press buttons for the player). True when the player is now in Online Versus.
    std::function<bool(const std::string& mode)> into_online_versus;
    // Optional: the panel opened (true) or closed (false). Event thread. The game must drop keys
    // and buttons held when the panel opened, and pause mouse-to-stick style input meanwhile.
    std::function<void(bool open)> capture_changed;
    // Optional: a line for the game's log.
    std::function<void(const std::string& line)> log;
    // Sends a JSON body (POST, Content-Type: application/json) to the CrossCrease ID service at
    // `url` over HTTPS and waits for the reply (status 0 when it cannot be reached). Called on the
    // panel's own thread. Creating an ID and signing in ("Join CrossCreaseNet") go only this way,
    // never through the game server, because they carry the player's password. Optional on
    // Windows (the panel uses WinHTTP); elsewhere, without it the panel tells the player to sign in
    // with the CrossCrease launcher.
    std::function<Reply(const std::string& url, const std::string& body)> https_post;
    // Direct challenges only. These modes never appear in public posts.
    std::vector<TeamInvite> team_invites;
    // Private Versus search with rules selected in the game. Empty when unsupported.
    TeamInvite custom_invite;
    // The guest explicitly starts a search from the selected game tile. Only run
    // after the game server confirms it reserved this invite for the two players.
    std::string custom_prompt, custom_guest;
    std::function<void()> start_custom_search;
};

// Starts the panel (once). Without host.post the panel stays off.
void Start(Host host);

// The player's own status as the service last reported it ("online", "versus", "searching",
// "match", ...); for Host::into_online_versus, which can wait for "versus".
std::string SelfStatus();
// Eligible game names for the current host's native invitation picker.
bool RoomInvitees(const std::string& session, std::vector<std::string>& names, std::string* label = nullptr);
// Asks for a state refresh now.
void PollNow();

// Event thread. True when the event was used by the panel (the game must not see it).
bool ProcessInput(SDL_Window* window, const SDL_Event& event);
// Event thread, once per loop: applies mouse and text-input capture changes made while drawing.
void Tick(SDL_Window* window);
// True while the panel has the mouse and keyboard.
bool Capturing();

// Render thread.
// While the font atlas is being set up: adds the panel's own font (Segoe UI or a close system
// font); the panel uses ImGui's default font when none is installed.
void AddFonts(ImGuiIO& io);
// True while anything of the panel is on screen (the panel, notices, the challenge pill).
bool Visible();
// Changes whenever the panel needs a redraw.
uint64_t Revision();
// Before ImGui::NewFrame: hands queued mouse and keyboard input to ImGui.
void FeedInput();
// Between ImGui::NewFrame and ImGui::Render, in pixels; top: where free screen space starts
// (below other overlays).
void Draw(float width, float height, float top);

} // namespace CrossCrease::FriendsPanel
