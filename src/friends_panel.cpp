// SPDX-FileCopyrightText: 2026 CrossCrease
// SPDX-License-Identifier: GPL-2.0-or-later
//
// First written for NHL 27 in Faceoff (src/libs/crosscreaseSocial.cpp); now shared by every
// CrossCrease game. See include/crosscrease/friends_panel.h.

#include "crosscrease/friends_panel.h"

#include "id_account.h"

#include "imgui.h"
#include "imgui_internal.h" // ClearActiveID: drop ImGui's copy of a typed password

#include <SDL3/SDL.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace CrossCrease::FriendsPanel {
namespace {

using Clock = std::chrono::steady_clock;
using Json  = nlohmann::json;

constexpr auto POLL_OPEN    = std::chrono::milliseconds(1000);
constexpr auto POLL_CLOSED  = std::chrono::milliseconds(2500);
constexpr auto POLL_OFFLINE = std::chrono::milliseconds(6000);
constexpr auto POLL_REFUSED = std::chrono::seconds(60); // 401/404: sign-in problem or an older server
constexpr auto TOAST_SHORT  = std::chrono::seconds(7);
constexpr auto TOAST_LONG   = std::chrono::seconds(15);
constexpr auto SEARCH_DELAY = std::chrono::milliseconds(300);
// The game's player list (Add friends) refreshes this often while it is shown; the count in the
// friends list while the panel is open.
constexpr auto EVERYONE_OPEN  = std::chrono::seconds(10);
constexpr auto EVERYONE_COUNT = std::chrono::seconds(30);
constexpr size_t EVERYONE_PAGE = 50; // the ID service's page (PLAYERS_PAGE)
constexpr size_t MAX_TOASTS   = 3;
// Looking for a match: one notice per player who posts, at most every 30 minutes; the player's own
// post is renewed while the game runs (the ID service ends it after 30 minutes without a renewal).
constexpr auto LOOK_NOTICE_AGAIN = std::chrono::minutes(30);
constexpr int  LOOK_RENEW_BELOW  = 20 * 60; // seconds left
constexpr auto LOOK_RENEW_EVERY  = std::chrono::minutes(2);
constexpr size_t MAX_MESSAGES = 200;
constexpr size_t MAX_TEXT     = 240;
constexpr auto   LINK_RETRY   = std::chrono::seconds(30); // after a failed automatic link
constexpr auto   JOIN_INVITE  = std::chrono::seconds(60); // "Join CrossCreaseNet" notice: after the game's loading

// --- Colours (CrossCrease website tokens) ------------------------------------------------------

constexpr ImU32 Rgba(int r, int g, int b, int a = 255) {
	return IM_COL32(r, g, b, a);
}
const ImU32 COL_PANEL   = Rgba(14, 16, 18); // opaque: the overlay blends in sRGB, so slight see-through looks strong
const ImU32 COL_SURFACE = Rgba(22, 25, 28, 255);
const ImU32 COL_HOVER   = Rgba(30, 34, 38, 255);
const ImU32 COL_LINE    = Rgba(47, 53, 59, 255);
const ImU32 COL_TEXT    = Rgba(233, 236, 239);
const ImU32 COL_MUTED   = Rgba(134, 143, 137);
const ImU32 COL_CREASE  = Rgba(140, 192, 242);
const ImU32 COL_WORKS   = Rgba(76, 201, 127);
const ImU32 COL_AMBER   = Rgba(232, 176, 74);
const ImU32 COL_RED     = Rgba(229, 72, 79);
const ImU32 COL_DARK    = Rgba(10, 12, 14);
const ImU32 COL_MINE    = Rgba(140, 192, 242, 72);

ImVec4 Vec(ImU32 colour) {
	return ImGui::ColorConvertU32ToFloat4(colour);
}

// --- Model (filled by the network thread, read by the overlay) ---------------------------------

struct LastMessage {
	int64_t     id = 0;
	bool        mine = false;
	std::string text;
};

struct Friend {
	std::string id, name, status, mode;
	std::string game, game_name, version; // the game they are running, their name and version there
	std::string where;                    // where they are in it, as text (empty: unknown)
	int         unread = 0;
	LastMessage last;
	std::string relation; // players who are not friends (chats in "others"): none, sent, received
	bool team_invites = false;
	bool custom_invites = false;
	bool room_invite = false;
	bool can_invite   = true; // they take invites to play from this player (always, between friends)
};

struct Player {
	std::string id, name, relation;
};

// A player of this game on CrossCreaseNet (the player list): online ones carry their presence.
struct Listed {
	std::string id, name, relation;
	std::string status, mode, game, game_name, version, where; // empty status: offline
	std::string name_here; // the name in this game (gameName offline; nameIn while elsewhere)
	bool        team_invites = false, custom_invites = false, can_invite = false;
};

struct Challenge {
	std::string id, peer, name, mode, state, peer_status, peer_mode;
	std::string waiting;
	bool can_invite = false, teammate = false;
	bool        incoming = false;
	bool        stranger = false; // the other player is not a friend (the service said so)
	bool        post     = false; // an answer to a "looking for a match" post (also between non-friends)
	int         expires  = 0;
	Clock::time_point seen;
};

// A player who is looking for a match (or the player's own post).
struct LookPost {
	std::string              id, name, game_name, game, version, activity, note, status;
	std::vector<std::string> modes;    // empty: any mode
	std::string              answered; // "pending" / "accepted": this player asked them to play
	bool                     same_version = true, is_friend = false, is_public = true;
	int                      age = 0;
};

struct Message {
	int64_t     id = 0;
	bool        mine = false;
	std::string name, text, nonce;
	bool        pending = false, sent = false, failed = false;
};

enum class ToastKind { Message, Room, Request, Challenge, Look, Info };

struct Toast {
	ToastKind         kind = ToastKind::Info;
	std::string       title, body, peer, challenge;
	Clock::time_point born;
	Clock::duration   life = TOAST_SHORT;
	bool              sticky = false;
	bool              start_search = false;
};

enum class Reach { Starting, Ok, Offline, SignIn, Unsupported };

struct Model {
	Reach                  reach = Reach::Starting;
	std::string            reach_text; // the service's reason when friends are not available
	std::string            self_id, self_name, self_status;
	std::string            invite_session;
	std::string            invite_label;
	// Players who are not friends and can be invited to that session: ID -> name in this game.
	std::map<std::string, std::string> invite_players;
	std::string            self_game, self_version; // the game this ID is running right now
	bool                   self_team_invites = false;
	bool                   self_custom_invites = false;
	std::vector<Friend>    friends;
	// Chats with players who are not friends (the ID service's "others"), newest first.
	std::vector<Friend>    others;
	// Players who are not friends may message this player (has_open_chat: the service sent the setting).
	bool                   has_open_chat = false, open_chat = true;
	bool                   chat_setting_busy = false;
	// The same for invites to play.
	bool                   has_open_invites = false, open_invites = true;
	bool                   invite_setting_busy = false;
	std::vector<Player>    incoming, outgoing;
	std::vector<Listed>    search;
	std::string            search_for; // the query the results belong to
	std::vector<Challenge> challenges;
	// Looking for a match: posts in this game, the player's own post, and whether they can post here.
	std::vector<LookPost>  looking;
	bool                   has_my_post = false;
	LookPost               my_post;
	int                    my_post_expires = 0;
	Clock::time_point      my_post_seen;
	bool                   can_look = false;
	std::vector<std::string> look_modes;
	std::string            conversation; // a player's CrossCrease ID, "room", or empty
	std::string            chat_name;    // the name of a conversation's player who is neither friend nor chat yet
	bool                   peer_can_send = true; // the service allows "send" to the open conversation
	bool                   peer_known    = false; // peer_can_send came from the service
	std::vector<Message>   messages;
	int64_t                cursor = 0;
	std::string            room_id, room_label;
	std::vector<Message>   room_messages;
	int64_t                room_cursor = 0;
	int                    room_unread = 0;
	std::string            notice;
	Clock::time_point      notice_at;
	std::vector<Toast>     toasts;
	// CrossCreaseNet: this game account has no CrossCrease ID yet (the server said notLinked).
	bool                   not_linked = false;
	std::string            link_account;    // this game's account, as the game server named it
	std::string            id_name;         // the ID this PC is signed in to (the shared ID file), if any
	bool                   joining = false; // a create / sign-in request is on its way
	bool                   linking = false; // linking this game to the ID in the ID file
	std::string            join_error;
	// Your ID (View::Account)
	bool                   has_password = true; // false: a one-click ID with no password yet
	std::string            signin_code;          // the last code made for another PC
	Clock::time_point      signin_code_until;
	bool                   account_busy = false;
	std::string            account_error, account_done;
	// Sign in with Discord (in the browser)
	std::string            self_discord;          // the Discord name that signs in to this ID, if any
	bool                   discord_waiting = false; // the browser is open; polling for the result
	bool                   discord_connect = false; // adding Discord to this ID (Your ID), not signing in
	bool                   discord_need_name = false;
	std::string            discord_name, discord_suggested;
	// Every player of this game on CrossCreaseNet (the ID service's "players", with "game").
	std::vector<Listed>    everyone_online, everyone;
	int                    everyone_registered = -1; // -1: not loaded yet
	int                    everyone_online_total = 0, everyone_in_game = 0, everyone_total = 0;
	bool                   everyone_no_id = false;   // this PC has no ID file: the list needs it
	bool                   everyone_busy  = false;
	std::string            everyone_error;
};

std::mutex              g_mutex;
std::condition_variable g_wake;
Model                   g_model;
std::deque<Json>        g_actions;
bool                    g_poll_now = false;
std::atomic<bool>       g_enabled {false};
std::atomic<bool>       g_open {false};
std::atomic<uint64_t>   g_revision {1};
Host                    g_host;

void Touch() {
	g_revision.fetch_add(1, std::memory_order_relaxed);
}

void Notice(Model& model, std::string text) {
	model.notice    = std::move(text);
	model.notice_at = Clock::now();
}

// Both are called by the overlay while it holds g_mutex; Draw wakes the network thread afterwards.
bool g_poke = false;

void Queue(Json action) {
	g_actions.push_back(std::move(action));
	g_poke = true;
}

void PollSoon() {
	g_poll_now = true;
	g_poke     = true;
}

std::string Nonce() {
	static std::mutex       mutex;
	static std::mt19937_64  random {std::random_device {}()};
	std::lock_guard         lock(mutex);
	char                    text[24];
	std::snprintf(text, sizeof(text), "cc%016llx", static_cast<unsigned long long>(random()));
	return text;
}

// --- Requests ----------------------------------------------------------------------------------

Reply Post(const Json& request) {
	Reply reply;
	try {
		reply = g_host.post(request);
	} catch (...) {
		reply = Reply {};
	}
	if (!reply.body.is_object()) reply.body = Json::object();
	return reply;
}

std::string Str(const Json& object, const char* key) {
	const auto found = object.find(key);
	return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
}

int64_t Int(const Json& object, const char* key) {
	const auto found = object.find(key);
	return found != object.end() && found->is_number_integer() ? found->get<int64_t>() : 0;
}

bool Bool(const Json& object, const char* key) {
	const auto found = object.find(key);
	return found != object.end() && found->is_boolean() && found->get<bool>();
}

std::vector<Player> Players(const Json& list) {
	std::vector<Player> result;
	if (!list.is_array()) return result;
	for (const auto& item: list) {
		if (item.is_object()) result.push_back({Str(item, "id"), Str(item, "name"), Str(item, "relation")});
	}
	return result;
}

const TeamInvite* TeamMode(const std::string& mode) {
	if (!mode.empty() && mode == g_host.custom_invite.id) return &g_host.custom_invite;
	for (const auto& item: g_host.team_invites) {
		if (item.id == mode) return &item;
	}
	return nullptr;
}

std::string ModeLabel(const std::string& mode) {
	if (const auto* team = TeamMode(mode)) return team->label;
	for (const auto& [id, label]: g_host.modes) {
		if (id == mode) return label;
	}
	return mode.empty() ? "Online Versus" : mode;
}

// "nhl17" -> "NHL 17".
std::string GameLabel(const std::string& game) {
	if (game.size() > 3 && game.compare(0, 3, "nhl") == 0) return "NHL " + game.substr(3);
	return game;
}

// Where a friend is, from the game's report: "Be A Pro", "Online Versus match · TOR 2-1 MTL · 2nd 12:31".
std::string WhereText(const Json& where) {
	if (!where.is_object()) return {};
	auto        text  = [&](const char* key) { return where.contains(key) && where[key].is_string() ? where[key].get<std::string>() : std::string(); };
	std::string label = text("label");
	if (where.contains("homeScore") && where.contains("awayScore") && where["homeScore"].is_number_integer() &&
	    where["awayScore"].is_number_integer()) {
		const std::string home = text("home"), away = text("away");
		std::string       score = (home.empty() ? "Home" : home) + " " + std::to_string(where["homeScore"].get<int>()) + "-" +
		                    std::to_string(where["awayScore"].get<int>()) + " " + (away.empty() ? "Away" : away);
		label += (label.empty() ? "" : " \xC2\xB7 ") + score;
		const std::string period = text("period"), clock = text("clock");
		if (!period.empty() || !clock.empty()) {
			label += " \xC2\xB7 " + period + (period.empty() || clock.empty() ? "" : " ") + clock;
		}
	}
	return label;
}

void AddToast(Model& model, Toast toast) {
	toast.born = Clock::now();
	// One notice per friend and kind: a newer message replaces the older one.
	std::erase_if(model.toasts, [&](const Toast& old) {
		return old.kind == toast.kind && old.peer == toast.peer && old.challenge == toast.challenge;
	});
	model.toasts.push_back(std::move(toast));
	while (model.toasts.size() > MAX_TOASTS) {
		auto oldest = std::find_if(model.toasts.begin(), model.toasts.end(), [](const Toast& t) { return !t.sticky; });
		model.toasts.erase(oldest == model.toasts.end() ? model.toasts.begin() : oldest);
	}
}

// What the network thread remembers between two state replies, to tell what is new.
// --- Into Online Versus --------------------------------------------------------------------------
// A game that can take the player into Online Versus does so after a challenge is accepted
// (Host::into_online_versus, on its own thread); the others tell the player where to go.

std::atomic<bool> g_nav_busy {false};

void ShowInfo(const std::string& title, const std::string& body) {
	std::lock_guard lock(g_mutex);
	AddToast(g_model, {ToastKind::Info, title, body, {}, {}, {}, TOAST_LONG, false});
	Touch();
}

void IntoOnlineVersus(std::string mode_id, std::string mode) {
	bool arrived = false;
	try {
		arrived = g_host.into_online_versus(mode_id);
	} catch (...) {
		arrived = false;
	}
	if (arrived) {
		ShowInfo("Pick your team", "Then choose " + mode + " and search. You will only meet your friend.");
	} else {
		ShowInfo("Go to Online Versus", "Open Online Versus, pick a team, choose " + mode + " and search.");
	}
	g_nav_busy.store(false);
}

// Called with g_mutex held when a challenge has just been accepted.
bool StartIntoOnlineVersus(Model& model, const Challenge& c) {
	if (!g_host.into_online_versus || model.self_status != "online" || g_nav_busy.exchange(true)) return false;
	g_open.store(false, std::memory_order_release); // show the game
	AddToast(model, {ToastKind::Info, c.incoming ? "Challenge accepted" : c.name + " accepted",
	                 "Taking you to Online Versus. Please wait a few seconds.", c.peer, {}, {}, TOAST_SHORT, false});
	std::thread(IntoOnlineVersus, c.mode, ModeLabel(c.mode)).detach();
	return true;
}

LookPost ReadPost(const Json& item) {
	LookPost p;
	p.id        = Str(item, "id");
	p.name      = Str(item, "name");
	p.game_name = Str(item, "gameName");
	p.game      = Str(item, "game");
	p.version   = Str(item, "version");
	p.activity  = Str(item, "activity");
	p.note      = Str(item, "note");
	p.status    = Str(item, "status");
	p.answered  = Str(item, "answered");
	p.is_friend = Bool(item, "friend");
	p.same_version = !item.contains("sameVersion") || Bool(item, "sameVersion");
	p.is_public = !item.contains("public") || Bool(item, "public");
	p.age       = static_cast<int>(Int(item, "age"));
	for (const auto& mode: item.value("modes", Json::array())) {
		if (mode.is_string()) p.modes.push_back(mode.get<std::string>());
	}
	return p;
}

// The name a post shows: the one the player uses in this game when there is one.
std::string PostName(const LookPost& p) {
	return p.game_name.empty() ? p.name : p.game_name;
}

// "Online Versus · Competitive", "Online Versus · Any mode" (modes of this game).
std::string LookModes(const LookPost& p) {
	if (p.game != g_host.game || g_host.modes.size() <= 1) return "Online Versus";
	if (p.modes.empty() || p.modes.size() >= g_host.modes.size()) return "Online Versus \xC2\xB7 Any mode";
	std::string text;
	for (const auto& mode: p.modes) text += (text.empty() ? "" : " or ") + ModeLabel(mode);
	return "Online Versus \xC2\xB7 " + text;
}

std::string LookLine(const LookPost& p) {
	return LookModes(p) + (p.note.empty() ? std::string() : " \xC2\xB7 " + p.note);
}

// Posts (or renews) the player's own "looking for a match" in this game.
Json LookRequest(const std::vector<std::string>& modes, const std::string& note, bool is_public) {
	return {{"op", "look"}, {"game", g_host.game}, {"activity", "versus"}, {"modes", modes}, {"note", note}, {"public", is_public}};
}

// Team invites need both players out of matchmaking and a game that offers them.
bool TeamInvitesOpen(const Model& model, const std::string& peer_status) {
	return model.self_team_invites && !g_host.team_invites.empty() && peer_status != "searching" && model.self_status != "searching";
}

// Custom Match works the same way.
bool CustomInvitesOpen(const Model& model, const std::string& peer_status) {
	return model.self_custom_invites && !g_host.custom_invite.id.empty() && peer_status != "searching" && model.self_status != "searching";
}

// A player of the player list or the search, as a row with the same actions as a friend's.
Friend AsFriend(const Model& model, const Listed& p) {
	Friend f;
	f.id           = p.id;
	f.name         = p.name;
	f.relation     = p.relation;
	f.status       = p.status.empty() ? "offline" : p.status;
	f.mode         = p.mode;
	f.game         = p.game;
	f.game_name    = p.game_name;
	f.version      = p.version;
	f.where        = p.where;
	f.team_invites = p.team_invites && TeamInvitesOpen(model, p.status);
	f.custom_invites = p.custom_invites && CustomInvitesOpen(model, p.status);
	f.can_invite   = p.can_invite;
	f.room_invite  = model.invite_players.contains(p.id);
	return f;
}

struct Seen {
	bool                               first = true;
	std::set<std::string>              requests;
	std::map<std::string, std::string> challenges; // id -> state
	std::map<std::string, int64_t>     last;       // friend id -> newest message id
	std::set<std::string>              posts;      // players looking for a match in the last reply
	std::map<std::string, Clock::time_point> post_noticed;
	Clock::time_point                  renewed;
	std::string                        room;
	int64_t                            room_cursor = 0;
};

void ApplyState(Model& model, Seen& seen, const Json& body, const std::string& asked_peer, bool open) {
	model.reach     = Reach::Ok;
	model.self_id   = Str(body.value("self", Json::object()), "id");
	model.self_name = Str(body.value("self", Json::object()), "name");
	model.self_status = Str(body.value("self", Json::object()), "status");
	model.invite_session = Str(body, "inviteSession");
	model.invite_label = Str(body, "inviteLabel");
	model.invite_players.clear();
	if (!model.invite_session.empty()) {
		for (const auto& item: body.value("invitePlayers", Json::array())) {
			if (item.is_object()) model.invite_players[Str(item, "id")] = Str(item, "gameName");
		}
	}
	model.self_game    = Str(body.value("self", Json::object()), "game");
	model.self_version = Str(body.value("self", Json::object()), "version");
	{
		const Json self    = body.value("self", Json::object());
		model.has_password = !self.contains("hasPassword") || !self["hasPassword"].is_boolean() || self["hasPassword"].get<bool>();
		model.self_discord = Str(self, "discord");
		model.has_open_chat = self.contains("openChat") && self["openChat"].is_boolean();
		if (model.has_open_chat && !model.chat_setting_busy) model.open_chat = self["openChat"].get<bool>();
		model.has_open_invites = self.contains("openInvites") && self["openInvites"].is_boolean();
		if (model.has_open_invites && !model.invite_setting_busy) model.open_invites = self["openInvites"].get<bool>();
		model.self_team_invites = Bool(self, "teamInvites");
		model.self_custom_invites = Bool(self, "customInvites");
	}

	// Friends and the chats with other players: the same fields, and a toast for each new message.
	auto contacts = [&](const char* key) {
		std::vector<Friend> friends;
		for (const auto& item: body.value(key, Json::array())) {
			if (!item.is_object()) continue;
			Friend f;
			f.relation = Str(item, "relation");
			f.id     = Str(item, "id");
			f.name   = Str(item, "name");
			f.status = Str(item, "status");
			f.mode   = Str(item, "mode");
			f.game      = Str(item, "game");
			f.game_name = Str(item, "gameName");
			f.version   = Str(item, "version");
			f.custom_invites = Bool(item, "customInvites") && CustomInvitesOpen(model, f.status);
			f.room_invite = (Bool(item, "roomInvite") && !model.invite_session.empty()) || model.invite_players.contains(f.id);
			f.team_invites = Bool(item, "teamInvites") && TeamInvitesOpen(model, f.status);
			// An ID service that does not know invites between non-friends sends no canInvite for "others".
			f.can_invite   = std::string_view(key) == "friends" || Bool(item, "canInvite");
			f.where     = WhereText(item.value("where", Json()));
			f.unread = static_cast<int>(Int(item, "unread"));
			if (item.contains("last") && item["last"].is_object()) {
				f.last = {Int(item["last"], "id"), Bool(item["last"], "mine"), Str(item["last"], "text")};
			}
			const bool watching = open && model.conversation == f.id;
			if (!seen.first && !f.last.mine && f.last.id > seen.last[f.id] && !watching) {
				AddToast(model, {ToastKind::Message, f.name, f.last.text, f.id, {}, {}, TOAST_SHORT, false});
			}
			seen.last[f.id] = f.last.id;
			friends.push_back(std::move(f));
		}
		return friends;
	};
	model.friends = contacts("friends");
	model.others  = contacts("others");

	model.incoming = Players(body.value("incoming", Json::array()));
	model.outgoing = Players(body.value("outgoing", Json::array()));
	std::set<std::string> requests;
	for (const auto& p: model.incoming) {
		if (!seen.first && !seen.requests.contains(p.id)) {
			AddToast(model, {ToastKind::Request, "Friend request", p.name + " wants to be your friend", p.id, {}, {},
			                 TOAST_LONG, false});
		}
		requests.insert(p.id);
	}
	seen.requests = std::move(requests);

	std::vector<Challenge> challenges;
	std::map<std::string, std::string> states;
	for (const auto& item: body.value("challenges", Json::array())) {
		if (!item.is_object()) continue;
		Challenge c;
		c.id          = Str(item, "id");
		c.peer        = Str(item, "peer");
		c.name        = Str(item, "name");
		c.mode        = Str(item, "mode");
		c.state       = Str(item, "state");
		c.peer_status = Str(item, "peerStatus");
		c.peer_mode   = Str(item, "peerMode");
		c.incoming    = Bool(item, "incoming");
		c.can_invite  = Bool(item, "canInvite");
		c.teammate    = Bool(item, "teammate");
		c.stranger    = item.contains("peerFriend") && !Bool(item, "peerFriend");
		const int ready = static_cast<int>(Int(item, "readyCount"));
		if (ready > 0 && ready < 4)
			c.waiting = std::to_string(ready) + "/4 ready. " +
			            (c.can_invite ? "Invite a teammate in F3." : "Waiting for teammates.");
		const bool custom_guest = c.incoming && !c.mode.empty() && c.mode == g_host.custom_invite.id;
		if (custom_guest && c.state == "accepted") c.waiting = g_host.custom_guest;
		c.post        = Bool(item, "post");
		c.expires     = static_cast<int>(Int(item, "expires"));
		c.seen        = Clock::now();
		const auto previous = seen.challenges.find(c.id);
		const std::string before = previous == seen.challenges.end() ? std::string() : previous->second;
		if (c.state != before) {
			const std::string mode = ModeLabel(c.mode);
			const auto* team = TeamMode(c.mode);
			if (c.incoming && c.state == "pending") {
				AddToast(model, {ToastKind::Challenge, c.teammate ? "Team up with " + c.name : c.post ? c.name + " wants to play" : c.name + " challenges you",
				                 custom_guest && g_host.start_custom_search ? (c.stranger ? "Not a friend. " : "") + g_host.custom_prompt : team ? mode + (c.stranger ? " \xC2\xB7 not a friend" : "") : "Online Versus \xC2\xB7 " + mode + (c.post ? " \xC2\xB7 answered your post" : c.stranger ? " \xC2\xB7 not a friend" : ""), c.peer, c.id,
				                 {}, TOAST_SHORT, true, custom_guest && bool(g_host.start_custom_search)});
			} else if (!seen.first && c.state == "accepted" && before == "pending") {
				if (team || !StartIntoOnlineVersus(model, c)) {
					AddToast(model, {ToastKind::Info, c.incoming ? "Challenge accepted" : c.name + " accepted",
					                 !c.waiting.empty() ? c.waiting : team ? team->instructions : "Open Online Versus, pick a team, choose " + mode + " and search.", c.peer, {}, {},
					                 TOAST_LONG, false});
				}
			} else if (!seen.first && !c.incoming && c.state == "declined") {
				AddToast(model, {ToastKind::Info, c.name + " declined", c.post ? "They cannot play right now." : "Your challenge was declined.",
				                 c.peer, {}, {}, TOAST_SHORT, false});
			} else if (!seen.first && !c.incoming && c.state == "taken") {
				AddToast(model, {ToastKind::Info, c.name + " found a match", "They are playing someone else.", c.peer, {}, {},
				                 TOAST_SHORT, false});
			} else if (team && (before == "accepted" || before == "pending") &&
			           (c.state == "cancelled" || c.state == "expired")) {
				AddToast(model, {ToastKind::Info, c.state == "expired" ? "Invite expired" : "Invite cancelled",
				                 "Send a new invite to play together.", c.peer, {}, {}, TOAST_SHORT, false});
			} else if (!seen.first && c.state == "matched") {
				AddToast(model, {ToastKind::Info, "Match found", c.teammate ? "Playing alongside " + c.name : "You play " + c.name + ". Have fun!", c.peer, {}, {},
				                 TOAST_SHORT, false});
			}
		}
		states[c.id] = c.state;
		challenges.push_back(std::move(c));
	}
	seen.challenges = std::move(states);
	model.challenges = std::move(challenges);
	// A challenge notice stays only while the challenge waits for an answer.
	std::erase_if(model.toasts, [&](const Toast& t) {
		if (t.kind != ToastKind::Challenge) return false;
		const auto c = std::find_if(model.challenges.begin(), model.challenges.end(),
		                            [&](const Challenge& x) { return x.id == t.challenge; });
		return c == model.challenges.end() || c->state != "pending";
	});

	// Looking for a match: the posts of this game's players (the only ones this panel can answer).
	model.looking.clear();
	std::set<std::string> posts;
	for (const auto& item: body.value("looking", Json::array())) {
		if (!item.is_object()) continue;
		LookPost p = ReadPost(item);
		if (p.game != g_host.game || p.id.empty()) continue;
		if (!seen.first && !seen.posts.contains(p.id) && p.same_version && p.answered.empty() && model.self_status != "match") {
			auto& noticed = seen.post_noticed[p.id];
			if (noticed == Clock::time_point {} || Clock::now() - noticed > LOOK_NOTICE_AGAIN) {
				noticed = Clock::now();
				AddToast(model, {ToastKind::Look, PostName(p) + " is looking for a match", LookLine(p), p.id, {}, {}, TOAST_LONG, false});
			}
		}
		posts.insert(p.id);
		model.looking.push_back(std::move(p));
	}
	seen.posts = std::move(posts);
	std::erase_if(model.toasts, [&](const Toast& t) {
		if (t.kind != ToastKind::Look) return false;
		const auto p = std::find_if(model.looking.begin(), model.looking.end(), [&](const LookPost& x) { return x.id == t.peer; });
		return p == model.looking.end() || !p->answered.empty();
	});
	{
		const Json& mine = body.contains("myPost") ? body["myPost"] : Json();
		model.has_my_post = mine.is_object();
		if (model.has_my_post) {
			model.my_post         = ReadPost(mine);
			model.my_post_expires = static_cast<int>(Int(mine, "expires"));
			model.my_post_seen    = Clock::now();
			// Keep the post up while the player is here; only this game's own post can be renewed here.
			if (model.my_post.game == g_host.game && model.my_post_expires < LOOK_RENEW_BELOW &&
			    Clock::now() - seen.renewed > LOOK_RENEW_EVERY) {
				seen.renewed = Clock::now();
				Queue(LookRequest(model.my_post.modes, model.my_post.note, model.my_post.is_public));
			}
		}
	}
	model.can_look = false;
	model.look_modes.clear();
	for (const auto& item: body.value("lookGames", Json::array())) {
		if (!item.is_object() || Str(item, "game") != g_host.game) continue;
		for (const auto& activity: item.value("activities", Json::array())) {
			if (activity == "versus") model.can_look = true;
		}
		for (const auto& mode: item.value("modes", Json::array())) {
			if (mode.is_string()) model.look_modes.push_back(mode.get<std::string>());
		}
	}

	// The open conversation (only if it is still the one this reply was asked for).
	if (!asked_peer.empty() && asked_peer == model.conversation && Str(body, "peer") == asked_peer) {
		std::erase_if(model.messages, [](const Message& m) { return m.pending && m.sent; });
		for (const auto& item: body.value("messages", Json::array())) {
			if (!item.is_object()) continue;
			const int64_t id = Int(item, "id");
			if (id <= model.cursor) continue;
			model.messages.push_back({id, Bool(item, "mine"), {}, Str(item, "text"), {}, false, false, false});
		}
		model.cursor = std::max(model.cursor, Int(body, "cursor"));
		// An older service sends no peerCanSend and only allows friends.
		model.peer_known    = true;
		model.peer_can_send = body.contains("peerCanSend") && body["peerCanSend"].is_boolean()
		                          ? body["peerCanSend"].get<bool>()
		                          : std::any_of(model.friends.begin(), model.friends.end(),
		                                        [&](const Friend& f) { return f.id == asked_peer; });
		if (model.messages.size() > MAX_MESSAGES) {
			model.messages.erase(model.messages.begin(), model.messages.end() - MAX_MESSAGES);
		}
	}

	// Match or CHEL party chat.
	const auto& room = body.contains("room") ? body["room"] : Json();
	if (!room.is_object() || !room.contains("channel") || !room["channel"].is_object()) {
		if (!model.room_id.empty()) {
			model.room_id.clear();
			model.room_messages.clear();
			model.room_cursor = 0;
			model.room_unread = 0;
			if (model.conversation == "room") model.conversation.clear();
		}
	} else {
		const std::string id = Str(room["channel"], "id");
		if (id != model.room_id) {
			model.room_id = id;
			model.room_messages.clear();
			model.room_cursor = 0;
			model.room_unread = 0;
		}
		model.room_label = Str(room["channel"], "label");
		std::erase_if(model.room_messages, [](const Message& m) { return m.pending && m.sent; });
		const bool watching = open && model.conversation == "room";
		const bool quiet    = seen.room != id; // the first messages of a room are history, not news
		for (const auto& item: room.value("messages", Json::array())) {
			if (!item.is_object()) continue;
			const int64_t id_value = Int(item, "id");
			if (id_value <= model.room_cursor) continue;
			Message m {id_value, Str(item, "from") == model.self_id, Str(item, "name"), Str(item, "text"), {}, false, false,
			           false};
			if (!m.mine && !quiet && !watching) {
				model.room_unread++;
				AddToast(model, {ToastKind::Room, model.room_label + " \xC2\xB7 " + m.name, m.text, "room", {}, {}, TOAST_SHORT,
				                 false});
			}
			model.room_messages.push_back(std::move(m));
		}
		model.room_cursor = std::max(model.room_cursor, Int(room, "cursor"));
		if (model.room_messages.size() > MAX_MESSAGES) {
			model.room_messages.erase(model.room_messages.begin(), model.room_messages.end() - MAX_MESSAGES);
		}
		seen.room = id;
	}
	seen.first = false;
}

// --- CrossCreaseNet: create an ID, sign in, link this game's account -----------------------------

Clock::time_point g_link_tried {};
Clock::time_point g_started {};

void Log(const std::string& line) {
	if (g_host.log) g_host.log(line);
}

bool CanReachIdService() {
#if defined(_WIN32)
	return true;
#else
	return static_cast<bool>(g_host.https_post);
#endif
}

Reply IdService(const std::string& body) {
	Reply reply;
	try {
		if (g_host.https_post) {
			reply = g_host.https_post(IdAccount::ServiceUrl(), body);
		} else {
			auto [status, text] = IdAccount::HttpsPost(IdAccount::ServiceUrl(), body);
			reply.status        = status;
			reply.body          = Json::parse(text, nullptr, false);
		}
	} catch (...) {
		reply = Reply {};
	}
	if (!reply.body.is_object()) reply.body = Json::object();
	return reply;
}

// Links this game's account to the ID in the shared ID file: a ticket from the ID service (signed
// with this PC's secret), handed to the game server. now: the player just signed in (no waiting).
// Called on the panel's thread without g_mutex. True when linked.
bool LinkFromIdFile(bool now) {
	if (!now && Clock::now() - g_link_tried < LINK_RETRY) return false;
	g_link_tried = Clock::now();
	const auto account = IdAccount::Load();
	{
		std::lock_guard lock(g_mutex);
		g_model.id_name = account ? account->name : std::string();
		g_model.linking = account && CanReachIdService();
		Touch();
	}
	std::string game_account;
	{
		std::lock_guard lock(g_mutex);
		game_account = g_model.link_account;
	}
	if (!account || !CanReachIdService() || game_account.empty()) return false;
	struct Done {
		~Done() {
			std::lock_guard lock(g_mutex);
			g_model.linking = false;
			Touch();
		}
	} done;
	// The ticket links only this game account, once: copied off the (unencrypted) game connection it
	// is of no use to anyone else.
	const Reply ticket = IdService(IdAccount::SignedRequest(*account, {{"op", "ticket"}, {"game", g_host.game},
	                                                                  {"account", game_account}}));
	if (ticket.status == 401 && ticket.body.contains("clock")) {
		std::lock_guard lock(g_mutex);
		g_model.join_error = Str(ticket.body, "error");
		Touch();
		return false;
	}
	if (ticket.status == 401 && Bool(ticket.body, "signedOut")) {
		// This PC was signed out (password changed, signed out elsewhere, or too many PCs).
		IdAccount::Remove();
		std::lock_guard lock(g_mutex);
		g_model.id_name.clear();
		g_model.join_error = "You were signed out of CrossCreaseNet on this PC. Sign in again.";
		Touch();
		return false;
	}
	if (ticket.status != 200 || Str(ticket.body, "ticket").empty()) {
		Log("CrossCrease friends: CrossCrease ID service not reachable (" + std::to_string(ticket.status) + ")");
		return false;
	}
	const Reply linked = Post({{"op", "link"}, {"ticket", Str(ticket.body, "ticket")}});
	Log("CrossCrease friends: link to CrossCrease ID " + account->name + ": " +
	    (linked.status == 200 ? std::string("linked") : std::to_string(linked.status)));
	if (linked.status != 200) return false;
	std::lock_guard lock(g_mutex);
	g_model.not_linked = false;
	g_poll_now         = true;
	return true;
}

// "Join CrossCreaseNet": a new ID (id_register) or signing this PC in (id_signin), straight to the
// ID service over HTTPS; then the shared ID file is written and this game's account linked.
void Wipe(std::string& text) {
	volatile char* p = text.data();
	for (size_t i = 0; i < text.size(); i++) p[i] = '\0';
	text.clear();
}

void JoinOrSignIn(Json& action) {
	const std::string op     = action.value("op", "");
	const bool        create = op == "id_register";
	// Join: a name only (this PC holds the ID). Sign in: a code from a signed-in PC, or name and password.
	std::string body = create                    ? Json {{"op", "register"}, {"name", action.value("name", "")}}.dump()
	                   : op == "id_signin_code" ? Json {{"op", "signin_code"}, {"code", action.value("code", "")}}.dump()
	                                            : Json {{"op", "signin"},
	                                                    {"name", action.value("name", "")},
	                                                    {"password", action.value("password", "")}}
	                                                  .dump();
	if (action.contains("password") && action["password"].is_string()) Wipe(action["password"].get_ref<std::string&>());
	const Reply reply = IdService(body);
	Wipe(body);
	std::string error;
	if (reply.status == 200) {
		const IdAccount::Account account {Str(reply.body, "id"), Str(reply.body, "name"), Str(reply.body, "secret")};
		if (!IdAccount::Save(account)) {
			error = "Your CrossCrease ID could not be saved on this PC.";
		} else {
			Log(std::string("CrossCrease friends: ") + (create ? "created" : "signed in to") + " CrossCrease ID " +
			    account.name);
			if (!LinkFromIdFile(true)) error = "Signed in, but this game could not be linked yet. It tries again shortly.";
		}
	} else {
		error = reply.status == 0 ? "CrossCreaseNet cannot be reached. Check your internet connection."
		                          : Str(reply.body, "error");
		if (error.empty()) error = "That did not work (" + std::to_string(reply.status) + ").";
	}
	std::lock_guard lock(g_mutex);
	g_model.joining    = false;
	g_model.join_error = error;
	if (error.empty()) Notice(g_model, "Welcome to CrossCreaseNet.");
	Touch();
}

// Your ID: a sign-in code for another PC (id_make_code), or adding / changing the password
// (id_password). Both are signed with this PC's secret from the ID file, straight to the ID service.
void AccountAction(Json& action) {
	const std::string op      = action.value("op", "");
	const bool        first   = action.value("old", "").empty(); // adding a password to a one-click ID
	const auto        account = IdAccount::Load();
	Reply             reply;
	if (account) {
		Json data = op == "id_make_code" ? Json {{"op", "make_code"}}
		                                 : Json {{"op", "password"}, {"old", action.value("old", "")}, {"new", action.value("new", "")}};
		std::string body = IdAccount::SignedRequest(*account, data);
		for (const char* field: {"old", "new"}) {
			if (data.contains(field)) Wipe(data[field].get_ref<std::string&>());
			if (action.contains(field) && action[field].is_string()) Wipe(action[field].get_ref<std::string&>());
		}
		reply = IdService(body);
		Wipe(body);
	}
	std::string error, done;
	if (!account) {
		error = "This PC is not signed in to your CrossCrease ID. Sign in here with a code from a PC that is.";
	} else if (reply.status == 200 && op == "id_make_code") {
		std::lock_guard lock(g_mutex);
		g_model.signin_code       = Str(reply.body, "code");
		g_model.signin_code_until = Clock::now() + std::chrono::minutes(10);
	} else if (reply.status == 200) {
		IdAccount::Account updated = *account;
		updated.secret             = Str(reply.body, "secret"); // the other PCs were signed out
		if (!IdAccount::Save(updated)) error = "The password is saved, but this PC could not keep its sign-in.";
		done = first ? "Password saved. You can now also sign in with your name and password."
		             : "Password changed. Your other PCs were signed out.";
		std::lock_guard lock(g_mutex);
		g_model.has_password = true;
	} else if (reply.status == 401 && Bool(reply.body, "signedOut")) {
		IdAccount::Remove();
		error = "This PC was signed out of your CrossCrease ID. Sign in again.";
	} else {
		error = reply.status == 0 ? "CrossCreaseNet cannot be reached. Check your internet connection." : Str(reply.body, "error");
		if (error.empty()) error = "That did not work (" + std::to_string(reply.status) + ").";
	}
	std::lock_guard lock(g_mutex);
	g_model.account_busy  = false;
	g_model.account_error = error;
	g_model.account_done  = done;
	Touch();
}

// --- Sign in with Discord ------------------------------------------------------------------
// The browser does the Discord part; this PC proves it started the sign-in with a random secret
// whose hash went to the ID service first. One sign-in at a time; a new one or Cancel ends the old.

struct DiscordLogin {
	std::string state, secret;
	bool        connect = false;
	uint64_t    generation = 0;
};
DiscordLogin          g_discord;      // guarded by g_mutex
std::atomic<uint64_t> g_discord_generation {0};

std::string FailText(const Reply& reply) {
	if (reply.status == 0) return "CrossCreaseNet cannot be reached. Check your internet connection.";
	const std::string error = Str(reply.body, "error");
	return error.empty() ? "That did not work (" + std::to_string(reply.status) + ")." : error;
}

// Shows a Discord result: an ID for this PC, a name to choose, Discord connected, or a problem.
void DiscordResult(const Reply& reply, bool connect) {
	std::string error;
	bool        signed_in = false;
	if (reply.status == 200 && Bool(reply.body, "needName")) {
		std::lock_guard lock(g_mutex);
		g_model.discord_waiting   = false;
		g_model.discord_need_name = true;
		g_model.discord_name      = Str(reply.body, "discordName");
		g_model.discord_suggested = Str(reply.body, "suggested");
		g_model.joining           = false;
		Touch();
		return;
	}
	if (reply.status == 200 && reply.body.contains("connected")) {
		std::lock_guard lock(g_mutex);
		g_model.discord_waiting = false;
		g_model.self_discord    = Str(reply.body, "connected");
		g_model.account_done    = "Discord connected: Sign in with Discord now works on any PC.";
		g_model.account_error.clear();
		g_discord = {};
		Touch();
		return;
	}
	if (reply.status == 200 && !Str(reply.body, "secret").empty()) {
		const IdAccount::Account account {Str(reply.body, "id"), Str(reply.body, "name"), Str(reply.body, "secret")};
		if (!IdAccount::Save(account)) {
			error = "Your CrossCrease ID could not be saved on this PC.";
		} else {
			Log("CrossCrease friends: signed in with Discord to CrossCrease ID " + account.name);
			signed_in = true;
			if (!LinkFromIdFile(true)) error = "Signed in, but this game could not be linked yet. It tries again shortly.";
		}
	} else {
		error = FailText(reply);
	}
	std::lock_guard lock(g_mutex);
	g_model.discord_waiting   = false;
	g_model.discord_need_name = false;
	g_model.joining           = false;
	g_discord                 = {};
	if (connect) {
		g_model.account_error = error;
	} else {
		g_model.join_error = error;
		if (signed_in && error.empty()) Notice(g_model, "Welcome to CrossCreaseNet.");
	}
	Touch();
}

void PollDiscord(uint64_t generation) {
	const auto until = Clock::now() + std::chrono::minutes(10);
	while (Clock::now() < until) {
		std::this_thread::sleep_for(std::chrono::seconds(2));
		DiscordLogin login;
		{
			std::lock_guard lock(g_mutex);
			if (g_discord.generation != generation || g_discord.state.empty()) return; // cancelled or replaced
			login = g_discord;
		}
		const Reply reply = IdService(Json {{"op", "discord_poll"}, {"state", login.state}, {"poll", login.secret}}.dump());
		if (reply.status == 200 && Bool(reply.body, "pending")) continue;
		if (reply.status == 0) continue; // a short network hiccup: keep waiting
		{
			std::lock_guard lock(g_mutex);
			if (g_discord.generation != generation) return;
		}
		DiscordResult(reply, login.connect);
		return;
	}
	std::lock_guard lock(g_mutex);
	if (g_discord.generation == generation) {
		g_discord               = {};
		g_model.discord_waiting = false;
		(g_model.discord_connect ? g_model.account_error : g_model.join_error) = "Discord sign-in took too long. Try again.";
		Touch();
	}
}

void StartDiscord(bool connect) {
	const std::string secret = IdAccount::RandomHex(32);
	Reply             reply;
	if (secret.empty()) {
		reply.status = -1;
	} else if (connect) {
		const auto account = IdAccount::Load();
		if (account) {
			reply = IdService(IdAccount::SignedRequest(*account, {{"op", "discord_connect"}, {"poll", IdAccount::Sha256Hex(secret)}}));
		} else {
			reply.status = -2;
		}
	} else {
		reply = IdService(Json {{"op", "discord_start"}, {"poll", IdAccount::Sha256Hex(secret)}}.dump());
	}
	if (reply.status != 200 || Str(reply.body, "url").empty() ||
	    !IdAccount::OpenInBrowser(Str(reply.body, "url"))) {
		const std::string error = reply.status == -2 ? "This PC is not signed in to your CrossCrease ID."
		                          : reply.status == 200 ? "Your web browser could not be opened."
		                          : reply.status < 0  ? "Sign in with Discord did not start. Try again."
		                                              : FailText(reply);
		std::lock_guard lock(g_mutex);
		g_model.discord_waiting = false;
		(connect ? g_model.account_error : g_model.join_error) = error;
		Touch();
		return;
	}
	const uint64_t generation = ++g_discord_generation;
	{
		std::lock_guard lock(g_mutex);
		g_discord = {Str(reply.body, "state"), secret, connect, generation};
	}
	std::thread(PollDiscord, generation).detach();
}

Listed ListedFrom(const Json& item) {
	Listed p;
	p.id       = Str(item, "id");
	p.name     = Str(item, "name");
	p.relation = Str(item, "relation");
	p.status   = Str(item, "status");
	p.mode     = Str(item, "mode");
	p.game     = Str(item, "game");
	p.game_name = Str(item, "gameName");
	p.version  = Str(item, "version");
	p.where    = WhereText(item.value("where", Json()));
	p.team_invites = Bool(item, "teamInvites");
	p.custom_invites = Bool(item, "customInvites");
	p.can_invite   = p.relation == "friend" || Bool(item, "canInvite");
	if (p.status == "offline") p.status.clear();
	p.name_here = p.status.empty() ? p.game_name : Str(item, "nameIn");
	if (!p.status.empty() && p.name_here.empty() && p.game == g_host.game) p.name_here = p.game_name;
	return p;
}

// The game's player list straight from the ID service, signed with this PC's ID file (no game
// server needs to know the op). more: the next page of offline players.
void FetchEveryone(bool more) {
	const auto account = IdAccount::Load();
	size_t     offset  = 0;
	{
		std::lock_guard lock(g_mutex);
		g_model.everyone_no_id = !account.has_value();
		if (!account || !CanReachIdService()) {
			g_model.everyone_busy = false;
			if (account) g_model.everyone_error = "CrossCreaseNet cannot be reached from this game.";
			Touch();
			return;
		}
		if (more) offset = g_model.everyone.size();
	}
	Json data = {{"op", "players"}, {"offset", static_cast<int>(offset)}};
	if (!g_host.game.empty()) data["game"] = g_host.game;
	const Reply reply = IdService(IdAccount::SignedRequest(*account, data));
	std::lock_guard lock(g_mutex);
	g_model.everyone_busy = false;
	if (reply.status != 200 || !reply.body.is_object()) {
		// An ID service without the game filter answers 400: say so plainly.
		g_model.everyone_error = reply.status == 400 ? "The player list is not available yet." : FailText(reply);
		Touch();
		return;
	}
	g_model.everyone_error.clear();
	std::vector<Listed> online, page;
	for (const auto& item: reply.body.value("online", Json::array()))
		if (item.is_object()) online.push_back(ListedFrom(item));
	for (const auto& item: reply.body.value("players", Json::array()))
		if (item.is_object()) page.push_back(ListedFrom(item));
	g_model.everyone_online = std::move(online);
	if (more) {
		for (auto& p: page) {
			const bool known = std::any_of(g_model.everyone.begin(), g_model.everyone.end(),
			                               [&](const Listed& q) { return q.id == p.id; });
			if (!known) g_model.everyone.push_back(std::move(p));
		}
	} else {
		// A refresh replaces the first page and keeps the pages loaded after it.
		std::vector<Listed> merged = std::move(page);
		for (size_t i = EVERYONE_PAGE; i < g_model.everyone.size(); ++i) {
			const auto& q = g_model.everyone[i];
			const bool known = std::any_of(merged.begin(), merged.end(), [&](const Listed& m) { return m.id == q.id; });
			if (!known) merged.push_back(q);
		}
		g_model.everyone = std::move(merged);
	}
	g_model.everyone_registered   = static_cast<int>(Int(reply.body, "registered"));
	g_model.everyone_online_total = static_cast<int>(Int(reply.body, "onlineTotal"));
	g_model.everyone_in_game      = static_cast<int>(Int(reply.body, "inGame"));
	g_model.everyone_total        = static_cast<int>(Int(reply.body, "total"));
	Touch();
}

void Worker() {
	Seen seen;
	auto wait = std::chrono::milliseconds(0);
	for (;;) {
		Json        action;
		std::string asked_peer;
		int64_t     cursor = 0, room_cursor = 0;
		{
			std::unique_lock lock(g_mutex);
			g_wake.wait_for(lock, wait, [] { return !g_actions.empty() || g_poll_now; });
			g_poll_now = false;
			if (!g_actions.empty()) {
				action = std::move(g_actions.front());
				g_actions.pop_front();
			}
		}
		const std::string local_op = action.is_null() ? std::string() : action.value("op", "");
		if (local_op == "id_register" || local_op == "id_signin" || local_op == "id_signin_code") {
			JoinOrSignIn(action);
			action = Json(); // drop the password copy
			continue;
		}
		if (local_op == "id_make_code" || local_op == "id_password") {
			AccountAction(action);
			action = Json();
			continue;
		}
		if (local_op == "id_chat_settings" || local_op == "id_invite_settings") {
			// Straight to the ID service with this PC's ID (NHL 27's server passes only the friends ops it
			// knows); without the ID file, through the game server like every other request.
			const bool invites = local_op == "id_invite_settings";
			const bool open    = action.value("open", true);
			const Json data    = {{"op", invites ? "invite_settings" : "chat_settings"}, {"open", open}};
			const auto account = IdAccount::Load();
			const Reply reply  = account && CanReachIdService() ? IdService(IdAccount::SignedRequest(*account, data)) : Post(data);
			std::lock_guard lock(g_mutex);
			(invites ? g_model.invite_setting_busy : g_model.chat_setting_busy) = false;
			if (reply.status == 200) {
				(invites ? g_model.open_invites : g_model.open_chat) = open;
				g_model.account_done = std::string(open ? "Players who are not your friends can " : "Only your friends can ") +
				                       (invites ? "invite you to play" : "message you") + (open ? "." : " now.");
				g_model.account_error.clear();
			} else {
				g_model.account_error = FailText(reply);
			}
			PollSoon();
			Touch();
			continue;
		}
		if (local_op == "everyone") {
			FetchEveryone(action.value("more", false));
			continue;
		}
		if (local_op == "id_discord") {
			StartDiscord(action.value("connect", false));
			continue;
		}
		if (local_op == "id_discord_name") {
			DiscordLogin login;
			{
				std::lock_guard lock(g_mutex);
				login = g_discord;
			}
			Reply reply;
			reply.status = 404;
			reply.body   = Json {{"error", "This Discord sign-in has ended. Start again."}};
			if (!login.state.empty()) {
				reply = IdService(Json {{"op", "discord_poll"}, {"state", login.state}, {"poll", login.secret},
				                        {"name", action.value("name", "")}}
				                      .dump());
			}
			if (reply.status == 409 || reply.status == 400) { // name taken or not valid: ask again
				std::lock_guard lock(g_mutex);
				g_model.joining    = false;
				g_model.join_error = FailText(reply);
				Touch();
				continue;
			}
			DiscordResult(reply, false);
			continue;
		}
		if (local_op == "id_discord_disconnect") {
			const auto account = IdAccount::Load();
			const Reply reply  = account ? IdService(IdAccount::SignedRequest(*account, {{"op", "discord_disconnect"}})) : Reply {};
			std::lock_guard lock(g_mutex);
			g_model.account_busy = false;
			if (reply.status == 200) {
				g_model.self_discord.clear();
				g_model.account_done = "Discord no longer signs in to this ID.";
			} else {
				g_model.account_error = account ? FailText(reply) : "This PC is not signed in to your CrossCrease ID.";
			}
			Touch();
			continue;
		}
		if (!action.is_null()) {
			const bool search = action.erase("_startSearch") != 0;
			const Reply reply = Post(action);
			if (search && reply.status == 200 && g_host.start_custom_search &&
			    Str(reply.body, "reservedCustom") == Str(action, "id")) {
				g_open.store(false, std::memory_order_release);
				g_host.start_custom_search();
			}
			const std::string op = action.value("op", "");
			std::lock_guard lock(g_mutex);
			if (op == "search") {
				if (reply.status == 200) {
					g_model.search.clear();
					for (const auto& item: reply.body.value("players", Json::array()))
						if (item.is_object()) g_model.search.push_back(ListedFrom(item));
					g_model.search_for = action.value("query", "");
				}
			} else if (op == "send" || op == "room_send") {
				auto& list = op == "send" ? g_model.messages : g_model.room_messages;
				for (auto& m: list) {
					if (m.nonce == action.value("nonce", "")) {
						m.sent   = reply.status == 200;
						m.failed = reply.status != 200;
					}
				}
			}
			if (reply.status != 200 && op != "search") {
				Notice(g_model, reply.status == 0 ? "The server cannot be reached." : Str(reply.body, "error"));
			} else if (op == "room_invite" && reply.status == 200) {
				Notice(g_model, "Invitation sent.");
			} else if (op == "request" && reply.status == 200) {
				Notice(g_model, Bool(reply.body, "friends") ? "You are now friends." : "Friend request sent.");
			} else if (op == "answer" && reply.status == 200) {
				Notice(g_model, "Asked to play. Waiting for an answer.");
			} else if (op == "look_stop" && reply.status == 200) {
				Notice(g_model, "You are no longer looking for a match.");
			}
			Touch();
		}
		{
			std::lock_guard lock(g_mutex);
			asked_peer  = g_model.conversation == "room" ? std::string() : g_model.conversation;
			cursor      = g_model.cursor;
			room_cursor = g_model.room_cursor;
			if (!g_actions.empty()) {
				wait = std::chrono::milliseconds(0);
				continue; // answer actions first, then refresh once
			}
		}
		Json request = {{"op", "state"}, {"after", asked_peer.empty() ? 0 : cursor}, {"room", room_cursor}};
		if (!g_host.custom_invite.id.empty()) request["customInvites"] = true;
		if (!g_host.team_invites.empty()) request["teamInvites"] = true;
		if (!asked_peer.empty()) request["peer"] = asked_peer;
		if (g_host.where) {
			try {
				const Json where = g_host.where();
				if (where.is_object() && where.contains("place")) request["where"] = where;
			} catch (...) {
			}
		}
		Reply reply = Post(request);
		if (reply.status == 400 && request.erase("customInvites")) reply = Post(request);
		if (reply.status == 400 && request.erase("teamInvites")) reply = Post(request);
		{
			std::lock_guard lock(g_mutex);
			const bool open = g_open.load(std::memory_order_acquire);
			if (reply.status == 200 || (reply.status == 404 && Bool(reply.body, "notLinked"))) {
				// notLinked: no CrossCrease ID for this account yet. NHL 27 still answers with its own
				// friends (200); NHL 17 and NHL 20 have none (404).
				g_model.not_linked = Bool(reply.body, "notLinked");
				if (g_model.not_linked) g_model.link_account = Str(reply.body, "account");
				if (reply.status == 200) {
					ApplyState(g_model, seen, reply.body, asked_peer, open);
				} else {
					g_model.reach = Reach::Ok;
					g_model.friends.clear();
					g_model.incoming.clear();
					g_model.outgoing.clear();
				}
				wait = std::chrono::duration_cast<std::chrono::milliseconds>(open ? POLL_OPEN : POLL_CLOSED);
			} else if (reply.status == 0) {
				g_model.reach = Reach::Offline;
				wait = std::chrono::duration_cast<std::chrono::milliseconds>(POLL_OFFLINE);
			} else {
				g_model.reach      = reply.status == 401 ? Reach::SignIn : Reach::Unsupported;
				g_model.reach_text = Str(reply.body, "error");
				// 503: briefly unavailable (for example the ID service restarting): ask again soon.
				wait = std::chrono::duration_cast<std::chrono::milliseconds>(reply.status == 503 ? POLL_OFFLINE : POLL_REFUSED);
			}
			// Stale challenge counters keep counting down between replies.
		}
		bool not_linked = false;
		{
			std::lock_guard lock(g_mutex);
			not_linked = g_model.not_linked;
		}
		if (not_linked && !LinkFromIdFile(false)) {
			static bool invited = false; // once per game start, once the menus are likely up
			std::lock_guard lock(g_mutex);
			if (!invited && g_model.id_name.empty() && Clock::now() - g_started > JOIN_INVITE) {
				invited = true;
				AddToast(g_model, {ToastKind::Info, "Join CrossCreaseNet",
				                   "Press F3: chat with friends across every CrossCrease NHL game.", {}, {}, {}, TOAST_LONG, false});
			}
		}
		Touch();
	}
}

// --- Input (event thread -> overlay) -----------------------------------------------------------

enum class InputKind { MousePos, MouseButton, Wheel, Key, Text, Focus };

struct Input {
	InputKind   kind = InputKind::MousePos;
	float       x = 0, y = 0;
	int         value = 0;
	bool        down = false;
	std::string text;
};

std::mutex          g_input_mutex;
std::vector<Input>  g_input;
std::vector<ImVec4> g_hit_rects; // clickable notices while the panel is closed (x0, y0, x1, y1)
bool                g_mouse_down_in_notice = false;
bool                g_capture_applied = false; // event thread only
bool                g_text_started    = false;

void Push(Input input) {
	std::lock_guard lock(g_input_mutex);
	if (g_input.size() < 512) g_input.push_back(std::move(input));
	Touch();
}

bool OverNotice(float x, float y) {
	std::lock_guard lock(g_input_mutex);
	return std::any_of(g_hit_rects.begin(), g_hit_rects.end(),
	                   [&](const ImVec4& r) { return x >= r.x && x <= r.z && y >= r.y && y <= r.w; });
}

ImGuiKey KeyFor(SDL_Keycode key) {
	switch (key) {
		case SDLK_RETURN:
		case SDLK_RETURN2: return ImGuiKey_Enter;
		case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
		case SDLK_ESCAPE: return ImGuiKey_Escape;
		case SDLK_BACKSPACE: return ImGuiKey_Backspace;
		case SDLK_DELETE: return ImGuiKey_Delete;
		case SDLK_TAB: return ImGuiKey_Tab;
		case SDLK_LEFT: return ImGuiKey_LeftArrow;
		case SDLK_RIGHT: return ImGuiKey_RightArrow;
		case SDLK_UP: return ImGuiKey_UpArrow;
		case SDLK_DOWN: return ImGuiKey_DownArrow;
		case SDLK_HOME: return ImGuiKey_Home;
		case SDLK_END: return ImGuiKey_End;
		case SDLK_PAGEUP: return ImGuiKey_PageUp;
		case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
		case SDLK_SPACE: return ImGuiKey_Space;
		case SDLK_A: return ImGuiKey_A;
		case SDLK_C: return ImGuiKey_C;
		case SDLK_V: return ImGuiKey_V;
		case SDLK_X: return ImGuiKey_X;
		case SDLK_Y: return ImGuiKey_Y;
		case SDLK_Z: return ImGuiKey_Z;
		case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
		case SDLK_RCTRL: return ImGuiKey_RightCtrl;
		case SDLK_LSHIFT: return ImGuiKey_LeftShift;
		case SDLK_RSHIFT: return ImGuiKey_RightShift;
		case SDLK_LALT: return ImGuiKey_LeftAlt;
		case SDLK_RALT: return ImGuiKey_RightAlt;
		default: return ImGuiKey_None;
	}
}

void ApplyCapture(SDL_Window* window) {
	const bool open = g_open.load(std::memory_order_acquire);
	if (open == g_capture_applied || window == nullptr) return;
	g_capture_applied = open;
	if (open) {
		// The game must not keep keys or buttons that were held when the panel opened.
		if (g_host.capture_changed) g_host.capture_changed(true);
		SDL_ShowCursor();
		if (!SDL_TextInputActive(window)) {
			g_text_started = SDL_StartTextInput(window);
		}
		Push({InputKind::Focus, 0, 0, 0, true, {}});
	} else {
		if (g_text_started && SDL_TextInputActive(window)) SDL_StopTextInput(window);
		g_text_started = false;
		if (g_host.capture_changed) g_host.capture_changed(false);
		Push({InputKind::Focus, 0, 0, 0, false, {}});
	}
	Touch();
}

// --- Overlay (render thread) -------------------------------------------------------------------

enum class View { List, Chat, Add, Join, Account };
enum class JoinMode { Create, Code, Password };

struct Ui {
	View              view = View::List;
	char              input[MAX_TEXT * 4 + 1] {};
	char              query[48] {};
	std::string       query_sent;
	Clock::time_point query_changed;
	bool              focus_input = false;
	bool              scroll_end  = false;
	size_t            shown_messages = 0;
	bool              opened_frame = false;
	bool              was_open     = false;
	std::string       menu_peer;
	std::string       chat_peer; // reopened with the panel
	float             scale = 1.0f;
	ImVec2            mode_anchor;
	// Join CrossCreaseNet
	JoinMode          join_mode = JoinMode::Create;
	char              id_name[24] {};
	char              code[16] {};
	char              old_password[129 * 4] {};
	char              password[129 * 4] {}; // 128 characters of any script (UTF-8)
	char              password2[129 * 4] {};
	bool              id_file = false; // this PC has the ID file (read when Your ID opens)
	Clock::time_point everyone_asked;  // the player list was last asked for
};

Ui g_ui;
ImFont* g_font        = nullptr; // nullptr: the overlay's default font
ImFont* g_font_strong = nullptr;

float S(float value) {
	return value * g_ui.scale;
}

// Text sizes in whole pixels: glyphs then land on the pixel grid and stay sharp at every scale.
float Px(float size) {
	return std::max(1.0f, std::round(size));
}

void Text(ImDrawList* draw, float size, ImVec2 position, ImU32 colour, const std::string& text, float wrap = 0.0f) {
	draw->AddText(nullptr, Px(size), {std::floor(position.x + 0.5f), std::floor(position.y + 0.5f)}, colour,
	              text.c_str(), text.c_str() + text.size(), wrap);
}

ImVec2 Measure(float size, const std::string& text, float wrap = -1.0f) {
	return ImGui::GetFont()->CalcTextSizeA(Px(size), FLT_MAX, wrap, text.c_str(), text.c_str() + text.size());
}

std::string Fit(float size, const std::string& text, float width) {
	if (Measure(size, text).x <= width) return text;
	std::string result = text;
	while (!result.empty() && Measure(size, result + "...").x > width) {
		result.pop_back();
		while (!result.empty() && (static_cast<unsigned char>(result.back()) & 0xC0) == 0x80) result.pop_back();
	}
	return result + "...";
}

ImU32 StatusColour(const std::string& status) {
	if (status == "match") return COL_AMBER;
	if (status == "searching" || status == "versus") return COL_CREASE;
	if (status == "offline" || status.empty()) return COL_LINE;
	return COL_WORKS;
}

bool Online(const Friend& f) {
	return !f.status.empty() && f.status != "offline";
}

std::string ActivityText(const Friend& f) {
	if (f.status == "match" && TeamMode(f.mode)) return "Playing " + ModeLabel(f.mode);
	if (f.status == "match") return "In a match";
	if (f.status == "searching" && TeamMode(f.mode)) return "Searching " + ModeLabel(f.mode);
	if (f.status == "searching") return "Searching Online Versus" + (f.mode.empty() ? std::string() : " \xC2\xB7 " + ModeLabel(f.mode));
	if (f.status == "versus") return "In Online Versus";
	if (f.status == "chel") return f.game == "nhl27" ? "In World of CHEL" : "In EASHL";
	if (f.status == "launcher") return "In the launcher";
	if (f.status == "offline" || f.status.empty()) return "Offline";
	return "Online";
}

// "NHL 17 as IceQueen · Be A Pro": the game, the friend's name there (when it differs) and where
// they are in it; the server's status until the game reports a place.
std::string StatusText(const Friend& f) {
	if (f.status == "offline" || f.status.empty()) return "Offline";
	std::string text = GameLabel(f.game);
	if (!f.game_name.empty() && f.game_name != f.name) text += (text.empty() ? "As " : " as ") + f.game_name;
	const std::string place = f.where.empty() ? ActivityText(f) : f.where;
	return text.empty() ? place : text + " \xC2\xB7 " + place;
}

// A challenge needs both players in the same game and version, the other one not in a match, and,
// when they are not a friend, taking invites from everyone.
bool CanPlay(const Model& model, const Friend& f) {
	return f.can_invite && Online(f) && f.status != "match" && !f.game.empty() && f.game == model.self_game &&
	       f.version == model.self_version && !g_host.modes.empty();
}

// A flat button in the panel's style. accent: filled crease blue; quiet: text only.
bool Button(const char* label, bool accent = false, bool quiet = false, float width = 0.0f) {
	ImGui::PushStyleColor(ImGuiCol_Button, accent ? Vec(COL_CREASE) : quiet ? ImVec4(0, 0, 0, 0) : Vec(COL_SURFACE));
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, accent ? Vec(Rgba(170, 210, 248)) : Vec(COL_HOVER));
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, accent ? Vec(Rgba(120, 175, 230)) : Vec(COL_LINE));
	ImGui::PushStyleColor(ImGuiCol_Text, accent ? Vec(COL_DARK) : quiet ? Vec(COL_MUTED) : Vec(COL_TEXT));
	const bool pressed = ImGui::Button(label, {width, 0.0f});
	ImGui::PopStyleColor(4);
	return pressed;
}

enum class Icon { Close, Back, Plus, Person };

// A small square text-free button with a drawn icon (crisp at every scale, no font glyph needed).
bool IconButton(const char* id, Icon icon) {
	const float  size    = S(24);
	const ImVec2 min     = ImGui::GetCursorScreenPos();
	const bool   pressed = ImGui::InvisibleButton(id, {size, size});
	const bool   hovered = ImGui::IsItemHovered();
	ImDrawList*  draw    = ImGui::GetWindowDrawList();
	if (hovered || ImGui::IsItemFocused()) {
		draw->AddRectFilled(min, {min.x + size, min.y + size}, ImGui::IsItemActive() ? COL_LINE : COL_HOVER, S(5));
	}
	const ImU32  colour = hovered ? COL_TEXT : COL_MUTED;
	const ImVec2 c      = {min.x + size * 0.5f, min.y + size * 0.5f};
	const float  r      = S(4.5f);
	const float  w      = std::max(1.0f, S(1.5f));
	switch (icon) {
	case Icon::Close:
		draw->AddLine({c.x - r, c.y - r}, {c.x + r, c.y + r}, colour, w);
		draw->AddLine({c.x - r, c.y + r}, {c.x + r, c.y - r}, colour, w);
		break;
	case Icon::Back:
		draw->AddPolyline(std::array<ImVec2, 3>{ImVec2{c.x + r * 0.5f, c.y - r}, ImVec2{c.x - r * 0.5f, c.y},
		                                        ImVec2{c.x + r * 0.5f, c.y + r}}.data(),
		                  3, colour, ImDrawFlags_None, w);
		break;
	case Icon::Plus:
		draw->AddLine({c.x - r, c.y}, {c.x + r, c.y}, colour, w);
		draw->AddLine({c.x, c.y - r}, {c.x, c.y + r}, colour, w);
		break;
	case Icon::Person:
		draw->AddCircle({c.x, c.y - r * 0.55f}, r * 0.6f, colour, 16, w);
		draw->PathArcTo({c.x, c.y + r * 1.25f}, r * 1.05f, IM_PI * 1.08f, IM_PI * 1.92f, 16);
		draw->PathStroke(colour, ImDrawFlags_None, w);
		break;
	}
	return pressed;
}

void OpenChat(Model& model, const std::string& peer, const std::string& name = {}) {
	if (model.conversation != peer) {
		model.conversation  = peer;
		model.messages.clear();
		model.cursor        = 0;
		model.peer_known    = false;
		model.peer_can_send = true;
	}
	if (!name.empty()) model.chat_name = name;
	if (peer == "room") model.room_unread = 0;
	g_ui.chat_peer      = peer;
	g_ui.view           = View::Chat;
	g_ui.focus_input    = true;
	g_ui.scroll_end     = true;
	g_ui.shown_messages = 0;
	g_ui.input[0]       = '\0';
	PollSoon();
}

void ClearPasswords() {
	std::fill(std::begin(g_ui.old_password), std::end(g_ui.old_password), '\0');
	std::fill(std::begin(g_ui.password), std::end(g_ui.password), '\0');
	std::fill(std::begin(g_ui.password2), std::end(g_ui.password2), '\0');
	std::fill(std::begin(g_ui.code), std::end(g_ui.code), '\0');
}

void Back(Model& model) {
	if (g_ui.view == View::List) {
		g_open.store(false, std::memory_order_release);
		return;
	}
	if (g_ui.view == View::Join || g_ui.view == View::Account) {
		ClearPasswords();
		ImGui::ClearActiveID();
	}
	g_ui.view = View::List;
	model.conversation.clear();
	model.messages.clear();
	model.cursor = 0;
}

void SendChallenge(const std::string& peer, const char* mode) {
	Queue({{"op", "challenge"}, {"peer", peer}, {"mode", mode}});
}

// Opens the game's mode choice right-aligned under the VS button just drawn, so it stays inside the
// panel at the screen edge. A game with one mode challenges straight away.
void OpenModeMenu(const Friend& f) {
	if (g_host.modes.size() == 1 && !f.team_invites && !f.custom_invites) {
		SendChallenge(f.id, g_host.modes.front().first.c_str());
		return;
	}
	g_ui.mode_anchor = {ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y + S(2)};
	ImGui::OpenPopup("mode");
}

// Keep the friend row and chat menu in the same order. Group labels come from the host.
void InviteChoices(const Friend& f) {
	if (f.custom_invites || f.team_invites) ImGui::SeparatorText("Online Versus");
	for (const auto& [id, label]: g_host.modes) {
		if (ImGui::MenuItem(label.c_str())) SendChallenge(f.id, id.c_str());
	}
	const auto& custom = g_host.custom_invite;
	if (f.custom_invites && ImGui::MenuItem(custom.label.c_str())) SendChallenge(f.id, custom.id.c_str());
	if (!f.team_invites) return;
	std::vector<std::string> groups;
	for (const auto& item: g_host.team_invites) {
		if (std::find(groups.begin(), groups.end(), item.group) == groups.end()) groups.push_back(item.group);
	}
	for (const auto& group: groups) {
		if (!ImGui::BeginMenu(group.c_str())) continue;
		for (const auto& item: g_host.team_invites) {
			if (item.group == group && ImGui::MenuItem(item.label.c_str())) SendChallenge(f.id, item.id.c_str());
		}
		ImGui::EndMenu();
	}
}

void ModeMenu(const Friend& f) {
	ImGui::SetNextWindowPos(g_ui.mode_anchor, ImGuiCond_Appearing, {1.0f, 0.0f});
	if (ImGui::BeginPopup("mode")) {
		ImGui::TextColored(Vec(COL_MUTED), "Invite %s", f.name.c_str());
		InviteChoices(f);
		ImGui::EndPopup();
	}
}

std::string Clock2(int seconds) {
	char text[16];
	std::snprintf(text, sizeof(text), "%d:%02d", std::max(0, seconds) / 60, std::max(0, seconds) % 60);
	return text;
}

int Remaining(const Challenge& c) {
	return c.expires - static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - c.seen).count());
}

void AskEveryone(Model& model, Clock::duration every, bool more = false);

// Friends first, then the other players online in this game who can join a 2v2 as teammate.
void TeammateMenu(Model& model, const Challenge& c) {
	AskEveryone(model, EVERYONE_OPEN); // the player list carries the players who are not friends
	bool any = false;
	const auto item = [&](const Friend& f) {
		if (!f.team_invites || !CanPlay(model, f) || f.id == c.peer) return;
		any = true;
		ImGui::PushID(f.id.c_str());
		if (ImGui::MenuItem(f.name.c_str())) Queue({{"op", "challenge_teammate"}, {"id", c.id}, {"peer", f.id}});
		ImGui::PopID();
	};
	for (const auto& f: model.friends) item(f);
	for (const auto& p: model.everyone_online) item(AsFriend(model, p));
	if (!any) ImGui::TextDisabled("No teammates available");
}

// The active challenge, as a card at the top of the panel. Returns true when one was drawn.
void DrawChallengeCard(Model& model, float width) {
	const auto active = std::find_if(model.challenges.begin(), model.challenges.end(), [](const Challenge& c) {
		return c.state == "pending" || c.state == "accepted";
	});
	if (active == model.challenges.end()) return;
	const Challenge& c = *active;
	const std::string mode = ModeLabel(c.mode);
	std::string title, line;
	if (c.state == "pending") {
		if (c.incoming && g_host.start_custom_search && c.mode == g_host.custom_invite.id) {
			title = c.name + " invited you to " + mode;
			line = g_host.custom_prompt;
		} else if (c.post) {
			title = c.incoming ? c.name + " wants to play" : "You asked " + c.name + " to play";
			line  = (c.incoming ? "Answered your post \xC2\xB7 " : "Online Versus \xC2\xB7 ") + mode + " \xC2\xB7 " + Clock2(Remaining(c));
		} else {
			title = c.teammate ? "Team up with " + c.name : c.incoming ? c.name + " challenges you" : "Challenge sent to " + c.name;
			line  = (TeamMode(c.mode) ? mode : "Online Versus \xC2\xB7 " + mode) + (c.stranger ? " \xC2\xB7 Not a friend" : "") + " \xC2\xB7 " + Clock2(Remaining(c));
		}
	} else {
		title = (c.teammate ? "With " : "You vs ") + c.name + " \xC2\xB7 " + mode;
		if (const auto* team = TeamMode(c.mode)) {
			line = c.can_invite ? "2v2 needs a teammate on each side." : c.waiting.empty() ? team->instructions : c.waiting;
		} else if (c.peer_status == "searching" && c.peer_mode == c.mode) {
			line = c.name + " is searching. Search " + mode + " now.";
		} else if (c.peer_status == "searching") {
			line = c.name + " searches " + ModeLabel(c.peer_mode) + ". Pick the same mode.";
		} else {
			line = "Open Online Versus, pick a team, choose " + mode + " and search. You will only meet " + c.name + ".";
		}
	}
	auto*        draw  = ImGui::GetWindowDrawList();
	const ImVec2 start = ImGui::GetCursorScreenPos();
	const float  pad   = S(9);
	const float  wrap  = width - pad * 2;
	const float  title_size = S(14), line_size = S(12.5f);
	const ImVec2 line_box   = Measure(line_size, line, wrap);
	const float  buttons    = ImGui::GetFrameHeight() + S(8);
	const float  height     = pad + title_size + S(4) + line_box.y + S(8) + buttons;
	draw->AddRectFilled(start, {start.x + width, start.y + height}, Rgba(140, 192, 242, 28), S(9));
	draw->AddRect(start, {start.x + width, start.y + height}, Rgba(140, 192, 242, 90), S(9), 0, S(1));
	Text(draw, title_size, {start.x + pad, start.y + pad}, COL_TEXT, Fit(title_size, title, wrap));
	Text(draw, line_size, {start.x + pad, start.y + pad + title_size + S(4)}, COL_MUTED, line, wrap);
	ImGui::SetCursorScreenPos({start.x + pad, start.y + height - buttons + S(2)});
	ImGui::PushID(c.id.c_str());
	if (c.incoming && c.state == "pending") {
		const bool search = g_host.start_custom_search && c.mode == g_host.custom_invite.id;
		if (Button(search ? "Accept & search" : "Accept", true)) {
			Json response = {{"op", "challenge_respond"}, {"id", c.id}, {"accept", true}};
			if (search) response["_startSearch"] = true;
			Queue(std::move(response));
		}
		ImGui::SameLine();
		if (Button("Decline")) Queue({{"op", "challenge_respond"}, {"id", c.id}, {"accept", false}});
		if (c.stranger) { // someone who may be in no list of this player: the way to stop them is here
			ImGui::SameLine();
			if (Button("Block", false, true)) Queue({{"op", "block"}, {"peer", c.peer}});
			if (ImGui::IsItemHovered()) ImGui::SetTooltip("They can no longer invite or message you");
		}
	} else {
		if (c.can_invite) {
			if (Button("Invite teammate", true)) ImGui::OpenPopup("teammates");
			if (ImGui::BeginPopup("teammates")) {
				TeammateMenu(model, c);
				ImGui::EndPopup();
			}
			ImGui::SameLine();
		}
		if (Button(c.state == "pending" && !c.post ? "Cancel challenge" : "Cancel")) Queue({{"op", "challenge_cancel"}, {"id", c.id}});
	}
	ImGui::PopID();
	ImGui::SetCursorScreenPos({start.x, start.y + height + S(8)});
	ImGui::Dummy({0, 0});
}

void FriendMenu(Model& model, const Friend& f, bool is_friend = true) {
	if (!ImGui::BeginPopup("friend-menu")) return;
	ImGui::TextColored(Vec(COL_MUTED), "%s", f.name.c_str());
	ImGui::Separator();
	if (ImGui::MenuItem("Message")) OpenChat(model, f.id, f.name);
	if (f.room_invite && ImGui::MenuItem(model.invite_label.empty() ? "Invite to dressing room" : "Invite to game")) {
		Queue({{"op", "room_invite"}, {"session", model.invite_session}, {"peer", f.id}});
	}
	const bool can_play = CanPlay(model, f);
	if (ImGui::BeginMenu("Invite to play", can_play)) {
		InviteChoices(f);
		ImGui::EndMenu();
	}
	ImGui::Separator();
	if (!is_friend) {
		if (f.relation == "sent") {
			if (ImGui::MenuItem("Cancel friend request")) Queue({{"op", "cancel_request"}, {"peer", f.id}});
		} else if (ImGui::MenuItem(f.relation == "received" ? "Accept friend request" : "Add friend")) {
			Queue({{"op", "request"}, {"peer", f.id}});
		}
		if (ImGui::MenuItem("Block")) Queue({{"op", "block"}, {"peer", f.id}});
		ImGui::EndPopup();
		return;
	}
	if (ImGui::MenuItem("Remove friend")) Queue({{"op", "remove"}, {"peer", f.id}});
	if (ImGui::MenuItem("Block")) Queue({{"op", "block"}, {"peer", f.id}});
	ImGui::EndPopup();
}

// One friend row: status dot, name, what they are doing, unread count; hover shows Chat and VS.
void FriendRow(Model& model, const Friend& f, float width, bool is_friend = true) {
	ImGui::PushID(f.id.c_str());
	auto*        draw   = ImGui::GetWindowDrawList();
	const ImVec2 start  = ImGui::GetCursorScreenPos();
	const float  height = S(40);
	ImGui::SetNextItemAllowOverlap(); // the Chat and VS buttons sit on top of the row
	const bool   clicked = ImGui::InvisibleButton("row", {width, height});
	const bool   hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) ||
	                             ImGui::IsItemFocused();
	if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
		g_ui.menu_peer = f.id;
		ImGui::OpenPopup("friend-menu");
	}
	if (hovered) draw->AddRectFilled(start, {start.x + width, start.y + height}, COL_HOVER, S(8));
	const ImVec2 dot {start.x + S(14), start.y + height / 2};
	if (Online(f)) {
		draw->AddCircleFilled(dot, S(4.5f), StatusColour(f.status));
	} else {
		draw->AddCircle(dot, S(4), COL_MUTED, 0, S(1.3f));
	}
	const float text_x = start.x + S(28);
	float       right  = start.x + width - S(8);
	// Hover actions.
	bool action_used = false;
	if (hovered) {
		const float button_h = S(22), vs_w = S(30), chat_w = S(38);
		const bool  can_play = CanPlay(model, f);
		if (f.room_invite) {
			const float invite_w = S(56);
			ImGui::SetCursorScreenPos({right - invite_w, start.y + (height - button_h) / 2});
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(4), S(2)});
			if (Button("Invite", true, false, invite_w)) {
				Queue({{"op", "room_invite"}, {"session", model.invite_session}, {"peer", f.id}});
				action_used = true;
			}
			if (ImGui::IsItemHovered()) {
				ImGui::SetTooltip("Invite to %s", model.invite_label.empty() ? "your dressing room" : model.invite_label.c_str());
			}
			ImGui::PopStyleVar();
			right -= invite_w + S(4);
		} else if (can_play) {
			ImGui::SetCursorScreenPos({right - vs_w, start.y + (height - button_h) / 2});
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(4), S(2)});
			if (Button("VS", false, false, vs_w)) {
				OpenModeMenu(f);
				action_used = true;
			}
			if (ImGui::IsItemHovered()) ImGui::SetTooltip((f.team_invites || f.custom_invites) ? "Choose a challenge" : "Challenge to Online Versus");
			ImGui::PopStyleVar();
			right -= vs_w + S(4);
		}
		ImGui::SetCursorScreenPos({right - chat_w, start.y + (height - button_h) / 2});
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(4), S(2)});
		if (Button("Chat", false, false, chat_w)) {
			OpenChat(model, f.id);
			action_used = true;
		}
		ImGui::PopStyleVar();
		right -= chat_w + S(6);
	} else if (f.unread > 0) {
		const std::string count = f.unread > 9 ? "9+" : std::to_string(f.unread);
		const float       size  = S(11.5f);
		const float       w     = std::max(S(18), Measure(size, count).x + S(10));
		const ImVec2      a {right - w, start.y + height / 2 - S(9)};
		draw->AddRectFilled(a, {right, a.y + S(18)}, COL_CREASE, S(9));
		Text(draw, size, {a.x + (w - Measure(size, count).x) / 2, a.y + S(2.5f)}, COL_DARK, count);
		right -= w + S(6);
	}
	const float name_w = right - text_x;
	Text(draw, S(14.5f), {text_x, start.y + S(5)}, Online(f) ? COL_TEXT : COL_MUTED, Fit(S(14.5f), f.name, name_w));
	const std::string sub = f.unread > 0 && !f.last.mine && !f.last.text.empty() ? f.last.text
	                        : !is_friend && !f.last.text.empty()           ? (f.last.mine ? "You: " : "") + f.last.text
	                                                                       : StatusText(f);
	Text(draw, S(12), {text_x, start.y + S(22)}, f.unread > 0 ? COL_TEXT : COL_MUTED, Fit(S(12), sub, name_w));
	ModeMenu(f);
	FriendMenu(model, f, is_friend);
	if (clicked && !action_used) OpenChat(model, f.id);
	ImGui::SetCursorScreenPos({start.x, start.y + height});
	ImGui::Dummy({0, 0});
	ImGui::PopID();
}

void SectionLabel(const char* text) {
	ImGui::Dummy({0, S(2)});
	ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
	ImGui::PushFont(nullptr, Px(S(12)));
	ImGui::TextUnformatted(text);
	ImGui::PopFont();
	ImGui::PopStyleColor();
}

void OpenJoin(Model& model, JoinMode mode) {
	g_ui.view          = View::Join;
	g_ui.join_mode     = mode;
	g_ui.focus_input   = true;
	model.join_error.clear();
	if (g_ui.id_name[0] == '\0' && mode == JoinMode::Create && !model.self_name.empty()) {
		// Suggest the name the player uses in this game.
		std::snprintf(g_ui.id_name, sizeof(g_ui.id_name), "%s", model.self_name.substr(0, 16).c_str());
	}
}

// The invitation on top of the list while this game account has no CrossCrease ID.
void DrawJoinCard(Model& model, float width) {
	auto*        draw  = ImGui::GetWindowDrawList();
	const ImVec2 start = ImGui::GetCursorScreenPos();
	const float  pad   = S(12);
	const bool   linking = model.linking;
	const std::string body = linking ? "Linking this game to your CrossCrease ID " + model.id_name + "..."
	                                 : "Chat with your friends across every CrossCrease NHL game: NHL 17, NHL 20 "
	                                   "and NHL 27. One friends list everywhere: see where they play and challenge them.";
	const float  text_w = width - pad * 2;
	const float  body_h = Measure(S(13), body, text_w).y;
	const float  height = pad + S(18) + S(6) + body_h + (linking ? 0.0f : S(10) + ImGui::GetFrameHeight()) + pad;
	draw->AddRectFilled(start, {start.x + width, start.y + height}, COL_SURFACE, S(10));
	draw->AddRect(start, {start.x + width, start.y + height}, COL_CREASE, S(10), 0, std::max(1.0f, S(1)));
	ImGui::PushFont(g_font_strong, Px(S(15)));
	Text(draw, S(15), {start.x + pad, start.y + pad}, COL_TEXT, "Join CrossCreaseNet");
	ImGui::PopFont();
	Text(draw, S(13), {start.x + pad, start.y + pad + S(24)}, COL_MUTED, body, text_w);
	if (!linking) {
		ImGui::SetCursorScreenPos({start.x + pad, start.y + pad + S(24) + body_h + S(10)});
		const float half = (text_w - S(6)) / 2;
		if (Button("Join", true, false, half)) OpenJoin(model, JoinMode::Create);
		ImGui::SameLine();
		if (Button("Sign in", false, false, half)) OpenJoin(model, JoinMode::Code);
	}
	ImGui::SetCursorScreenPos({start.x, start.y + height});
	ImGui::Dummy({width, S(8)});
}

// Asks for the player list when it is older than `every` (or never loaded).
void AskEveryone(Model& model, Clock::duration every, bool more) {
	if (model.everyone_busy) return;
	if (!more && Clock::now() - g_ui.everyone_asked < every) return;
	g_ui.everyone_asked  = Clock::now();
	model.everyone_busy  = true;
	Queue({{"op", "everyone"}, {"more", more}});
}

// "5 online · 2 in NHL 27 · 40 players": the game's players on CrossCreaseNet.
std::string EveryoneSummary(const Model& model) {
	std::string text = std::to_string(model.everyone_online_total) + " online";
	if (!g_host.game.empty()) text += " \xC2\xB7 " + std::to_string(model.everyone_in_game) + " in " + GameLabel(g_host.game);
	text += " \xC2\xB7 " + std::to_string(model.everyone_registered) + (model.everyone_registered == 1 ? " player" : " players");
	return text;
}

// "NHL 27 players · 5 online · 40 players": opens the player list (Add friends).
void PlayersRow(Model& model, float width) {
	AskEveryone(model, EVERYONE_COUNT);
	ImGui::PushID("everyone-row");
	auto*        draw   = ImGui::GetWindowDrawList();
	const ImVec2 start  = ImGui::GetCursorScreenPos();
	const float  height = S(40);
	if (ImGui::InvisibleButton("row", {width, height})) {
		g_ui.view        = View::Add;
		g_ui.query[0]    = '\0';
		g_ui.focus_input = false;
		g_ui.everyone_asked = {};
	}
	const bool hovered = ImGui::IsItemHovered() || ImGui::IsItemFocused();
	draw->AddRectFilled(start, {start.x + width, start.y + height}, hovered ? COL_HOVER : COL_SURFACE, S(8));
	const std::string title = (g_host.game.empty() ? std::string("CrossCreaseNet") : GameLabel(g_host.game)) + " players";
	const float       text_w = width - S(36);
	Text(draw, S(14.5f), {start.x + S(12), start.y + S(5)}, COL_TEXT, Fit(S(14.5f), title, text_w));
	const std::string sub = model.everyone_registered >= 0 ? EveryoneSummary(model) : "Find players to play and add as friends";
	Text(draw, S(12), {start.x + S(12), start.y + S(22)}, COL_MUTED, Fit(S(12), sub, text_w));
	// A chevron, drawn (no font glyph needed).
	const float cx = start.x + width - S(16), cy = start.y + height / 2;
	draw->AddLine({cx - S(3), cy - S(5)}, {cx + S(2), cy}, COL_MUTED, S(1.5f));
	draw->AddLine({cx + S(2), cy}, {cx - S(3), cy + S(5)}, COL_MUTED, S(1.5f));
	ImGui::PopID();
	ImGui::Dummy({0, S(6)});
}

// "I'll play" on a post: straight away when only one mode fits, else the mode choice under the button.
void AnswerPost(const LookPost& p) {
	std::vector<std::string> modes = p.modes;
	if (modes.empty()) {
		for (const auto& [id, label]: g_host.modes) modes.push_back(id);
	}
	if (modes.size() <= 1) {
		Json request = {{"op", "answer"}, {"peer", p.id}};
		if (!modes.empty()) request["mode"] = modes.front();
		Queue(std::move(request));
		return;
	}
	g_ui.mode_anchor = {ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y + S(2)};
	ImGui::OpenPopup("answer-mode");
}

void AnswerModeMenu(const LookPost& p) {
	ImGui::SetNextWindowPos(g_ui.mode_anchor, ImGuiCond_Appearing, {1.0f, 0.0f});
	if (!ImGui::BeginPopup("answer-mode")) return;
	ImGui::TextColored(Vec(COL_MUTED), "Play %s", PostName(p).c_str());
	for (const auto& [id, label]: g_host.modes) {
		if (!p.modes.empty() && std::find(p.modes.begin(), p.modes.end(), id) == p.modes.end()) continue;
		if (ImGui::MenuItem(label.c_str())) Queue({{"op", "answer"}, {"peer", p.id}, {"mode", id}});
	}
	ImGui::EndPopup();
}

// One row of the looking section: a dot, a title and a line, and something on the right.
// Returns the right edge left for the text.
float LookRowFrame(ImVec2 start, float width, float height, bool mine) {
	auto* draw = ImGui::GetWindowDrawList();
	draw->AddRectFilled(start, {start.x + width, start.y + height}, mine ? Rgba(140, 192, 242, 28) : COL_SURFACE, S(8));
	draw->AddCircleFilled({start.x + S(14), start.y + height / 2}, S(4.5f), COL_CREASE);
	return start.x + width - S(8);
}

void PostRow(Model& model, const LookPost& p, float width) {
	ImGui::PushID(("post-" + p.id).c_str());
	auto*        draw   = ImGui::GetWindowDrawList();
	const ImVec2 start  = ImGui::GetCursorScreenPos();
	const float  height = S(40);
	float        right  = LookRowFrame(start, width, height, false);
	const float  button_h = S(22);
	std::string  state;
	ImU32        state_colour = COL_MUTED;
	if (p.answered == "pending") {
		state = "Asked";
	} else if (p.answered == "accepted") {
		state        = "Match on";
		state_colour = COL_CREASE;
	} else if (!p.same_version) {
		state = "Other version";
	} else if (model.self_status != "match") {
		const float play_w = S(46);
		ImGui::SetCursorScreenPos({right - play_w, start.y + (height - button_h) / 2});
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(4), S(2)});
		if (Button("Play", true, false, play_w)) AnswerPost(p);
		ImGui::PopStyleVar();
		if (ImGui::IsItemHovered()) ImGui::SetTooltip("Ask %s to play", PostName(p).c_str());
		right -= play_w + S(6);
	}
	if (!state.empty()) {
		const float w = Measure(S(12), state).x;
		Text(draw, S(12), {right - w, start.y + (height - S(12)) / 2 - S(1)}, state_colour, state);
		right -= w + S(8);
	}
	const float  text_x = start.x + S(28);
	const float  text_w = right - text_x;
	const int    minutes = std::max(0, p.age) / 60;
	const std::string name = PostName(p) + (p.is_friend ? " \xC2\xB7 friend" : "");
	const std::string sub  = LookLine(p) + " \xC2\xB7 " + (minutes < 1 ? std::string("now") : std::to_string(minutes) + " min");
	Text(draw, S(14.5f), {text_x, start.y + S(5)}, p.same_version ? COL_TEXT : COL_MUTED, Fit(S(14.5f), name, text_w));
	Text(draw, S(12), {text_x, start.y + S(22)}, COL_MUTED, Fit(S(12), sub, text_w));
	AnswerModeMenu(p);
	ImGui::SetCursorScreenPos({start.x, start.y + height + S(4)});
	ImGui::Dummy({0, 0});
	ImGui::PopID();
}

// Looking for a match: the player's own post (or the button to post one) and the posts of this
// game's players, each with Play ("I'll play"). Online Versus only for now.
void DrawLooking(Model& model, float width) {
	if (model.not_linked || (!model.can_look && model.looking.empty() && !model.has_my_post)) return;
	const std::string label = model.looking.empty() ? std::string("Looking for a match")
	                                                : "Looking for a match \xC2\xB7 " + std::to_string(model.looking.size());
	SectionLabel(label.c_str());
	if (model.has_my_post) {
		ImGui::PushID("my-post");
		const LookPost& p      = model.my_post;
		auto*           draw   = ImGui::GetWindowDrawList();
		const ImVec2    start  = ImGui::GetCursorScreenPos();
		const float     height = S(40);
		float           right  = LookRowFrame(start, width, height, true);
		const float     stop_w = S(46), button_h = S(22);
		ImGui::SetCursorScreenPos({right - stop_w, start.y + (height - button_h) / 2});
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(4), S(2)});
		if (Button("Stop", false, false, stop_w)) Queue({{"op", "look_stop"}});
		ImGui::PopStyleVar();
		if (ImGui::IsItemHovered()) ImGui::SetTooltip("Stop looking for a match");
		right -= stop_w + S(6);
		const int elapsed = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - model.my_post_seen).count());
		const int left    = std::max(0, model.my_post_expires - elapsed);
		const std::string where = p.game == g_host.game ? std::string() : GameLabel(p.game) + " \xC2\xB7 ";
		const std::string sub   = where + LookModes(p) + " \xC2\xB7 " + std::to_string(std::max(1, (left + 59) / 60)) + " min left";
		const float text_x = start.x + S(28), text_w = right - text_x;
		Text(draw, S(14.5f), {text_x, start.y + S(5)}, COL_TEXT, Fit(S(14.5f), "You are looking for a match", text_w));
		Text(draw, S(12), {text_x, start.y + S(22)}, COL_MUTED, Fit(S(12), sub, text_w));
		ImGui::SetCursorScreenPos({start.x, start.y + height + S(4)});
		ImGui::Dummy({0, 0});
		ImGui::PopID();
	} else if (model.can_look) {
		if (Button("Look for a match", false, false, width)) {
			if (model.look_modes.size() > 1) {
				g_ui.mode_anchor = {ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y + S(2)};
				ImGui::OpenPopup("look-mode");
			} else {
				Queue(LookRequest(model.look_modes, "", true));
			}
		}
		if (ImGui::IsItemHovered()) {
			ImGui::SetTooltip("Tell %s players on CrossCreaseNet that you want to play Online Versus now", GameLabel(g_host.game).c_str());
		}
		ImGui::SetNextWindowPos(g_ui.mode_anchor, ImGuiCond_Appearing, {1.0f, 0.0f});
		if (ImGui::BeginPopup("look-mode")) {
			ImGui::TextColored(Vec(COL_MUTED), "Look for a match");
			if (ImGui::MenuItem("Any mode")) Queue(LookRequest({}, "", true));
			for (const auto& mode: model.look_modes) {
				const std::string item = ModeLabel(mode) + " only";
				if (ImGui::MenuItem(item.c_str())) Queue(LookRequest({mode}, "", true));
			}
			ImGui::EndPopup();
		}
	}
	for (const auto& p: model.looking) PostRow(model, p, width);
	if (model.looking.empty()) {
		ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
		ImGui::PushFont(nullptr, Px(S(12)));
		ImGui::TextUnformatted("Nobody else is looking right now.");
		ImGui::PopFont();
		ImGui::PopStyleColor();
	}
	ImGui::Dummy({0, S(4)});
}

void DrawList(Model& model, float width) {
	if (model.not_linked) DrawJoinCard(model, width);
	if (!model.not_linked) PlayersRow(model, width);
	DrawChallengeCard(model, width);
	DrawLooking(model, width);
	if (!model.room_id.empty()) {
		ImGui::PushID("room");
		auto*        draw   = ImGui::GetWindowDrawList();
		const ImVec2 start  = ImGui::GetCursorScreenPos();
		const float  height = S(34);
		if (ImGui::InvisibleButton("row", {width, height})) OpenChat(model, "room");
		const bool hovered = ImGui::IsItemHovered() || ImGui::IsItemFocused();
		draw->AddRectFilled(start, {start.x + width, start.y + height}, hovered ? COL_HOVER : COL_SURFACE, S(8));
		Text(draw, S(14), {start.x + S(12), start.y + S(8)}, COL_TEXT, model.room_label + " chat");
		if (model.room_unread > 0) {
			const std::string count = std::to_string(std::min(model.room_unread, 99));
			const float       w     = Measure(S(11.5f), count).x + S(10);
			const ImVec2      a {start.x + width - S(8) - w, start.y + height / 2 - S(9)};
			draw->AddRectFilled(a, {a.x + w, a.y + S(18)}, COL_CREASE, S(9));
			Text(draw, S(11.5f), {a.x + S(5), a.y + S(2.5f)}, COL_DARK, count);
		}
		ImGui::PopID();
		ImGui::Dummy({0, S(4)});
	}
	if (!model.incoming.empty()) {
		SectionLabel("Friend requests");
		for (const auto& p: model.incoming) {
			ImGui::PushID(p.id.c_str());
			ImGui::AlignTextToFramePadding();
			const float buttons = S(92);
			ImGui::TextUnformatted(Fit(ImGui::GetFontSize(), p.name, width - buttons - S(8)).c_str());
			ImGui::SameLine(width - buttons);
			if (Button("Accept", true)) Queue({{"op", "respond"}, {"peer", p.id}, {"accept", true}});
			ImGui::SameLine();
			if (IconButton("decline", Icon::Close)) Queue({{"op", "respond"}, {"peer", p.id}, {"accept", false}});
			if (ImGui::IsItemHovered()) ImGui::SetTooltip("Decline");
			ImGui::PopID();
		}
	}
	if (!model.others.empty()) {
		// Chats with players who are not friends (a friend's chat is on their own row).
		SectionLabel(("Messages \xC2\xB7 " + std::to_string(model.others.size())).c_str());
		ImGui::PushID("others");
		for (const auto& f: model.others) FriendRow(model, f, width, false);
		ImGui::PopID();
	}
	std::vector<const Friend*> online, offline;
	for (const auto& f: model.friends) (Online(f) ? online : offline).push_back(&f);
	if (model.friends.empty() && model.not_linked) return;
	if (model.friends.empty()) {
		ImGui::Dummy({0, S(10)});
		ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
		ImGui::TextUnformatted("No friends yet. Open the player list above, or use + to search by name.");
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
		return;
	}
	if (!online.empty()) {
		SectionLabel(("Online \xC2\xB7 " + std::to_string(online.size())).c_str());
		for (const Friend* f: online) FriendRow(model, *f, width);
	}
	if (!offline.empty()) {
		SectionLabel(("Offline \xC2\xB7 " + std::to_string(offline.size())).c_str());
		for (const Friend* f: offline) FriendRow(model, *f, width);
	}
}

// Messages grouped by sender: each run starts with the sender's name ("You" on the right, the
// other player on the left), own bubbles are accent-filled on the right, theirs outlined on the left.
void DrawBubbles(const std::vector<Message>& messages, float width, const std::string& other) {
	auto*       draw = ImGui::GetWindowDrawList();
	const float size = S(13.5f), pad_x = S(9), pad_y = S(6), max_w = width * 0.8f, label = S(11.5f);
	std::string previous;
	bool        first = true;
	for (const auto& m: messages) {
		const std::string sender = m.mine ? std::string("") : m.name.empty() ? other : m.name;
		if (sender != previous) {
			ImGui::Dummy({0, first ? S(2) : S(8)});
			const ImVec2      p    = ImGui::GetCursorScreenPos();
			const std::string name = m.mine ? std::string("You") : Fit(label, sender, max_w);
			const float       x    = m.mine ? p.x + width - Measure(label, name).x - S(4) : p.x + S(4);
			Text(draw, label, {x, p.y}, m.mine ? COL_CREASE : COL_MUTED, name);
			ImGui::Dummy({0, S(15)});
		}
		previous = sender;
		first    = false;
		const ImVec2 box  = Measure(size, m.text, max_w - pad_x * 2);
		const float  w    = box.x + pad_x * 2;
		const float  h    = box.y + pad_y * 2;
		const ImVec2 p    = ImGui::GetCursorScreenPos();
		const float  left = m.mine ? p.x + width - w : p.x;
		const ImU32  fill = m.failed ? Rgba(229, 72, 79, 60) : m.mine ? COL_MINE : COL_SURFACE;
		draw->AddRectFilled({left, p.y}, {left + w, p.y + h}, fill, S(10));
		if (!m.mine && !m.failed) draw->AddRect({left, p.y}, {left + w, p.y + h}, COL_LINE, S(10), 0, S(1));
		Text(draw, size, {left + pad_x, p.y + pad_y}, m.pending && !m.sent ? COL_MUTED : COL_TEXT, m.text, max_w - pad_x * 2);
		ImGui::Dummy({width, h + S(3)});
		if (m.failed) {
			const ImVec2 q = ImGui::GetCursorScreenPos();
			Text(draw, S(11), {q.x + width - Measure(S(11), "Not sent").x, q.y - S(3)}, COL_RED, "Not sent");
			ImGui::Dummy({0, S(10)});
		}
	}
}

void DrawChat(Model& model, float width, float height) {
	const bool room = model.conversation == "room";
	// The player: a friend, a chat with a player who is not a friend, or a player opened from the
	// player list (any player on CrossCreaseNet who is not blocked).
	const auto by_id     = [&](const Friend& x) { return x.id == model.conversation; };
	const auto friend_it = std::find_if(model.friends.begin(), model.friends.end(), by_id);
	const bool is_friend = friend_it != model.friends.end();
	Friend     peer;
	if (is_friend) {
		peer = *friend_it;
	} else if (const auto other = std::find_if(model.others.begin(), model.others.end(), by_id); other != model.others.end()) {
		peer = *other;
	} else if (const auto listed = std::find_if(model.everyone_online.begin(), model.everyone_online.end(),
	                                            [&](const Listed& x) { return x.id == model.conversation; });
	           listed != model.everyone_online.end()) {
		peer = AsFriend(model, *listed);
		AskEveryone(model, EVERYONE_OPEN); // keeps their status current while the chat is open
	} else {
		peer.id   = model.conversation;
		peer.name = model.chat_name;
	}
	if (!room && (peer.id.empty() || peer.name.empty())) {
		Back(model);
		return;
	}
	const Friend* f = &peer;
	// Header: back, name and status, challenge.
	auto*        draw  = ImGui::GetWindowDrawList();
	const ImVec2 line  = ImGui::GetCursorScreenPos();
	const float  row_h = S(32);
	ImGui::SetCursorScreenPos({line.x, line.y + (row_h - ImGui::GetFrameHeight()) / 2});
	if (IconButton("back", Icon::Back)) {
		Back(model);
		return;
	}
	if (ImGui::IsItemHovered()) ImGui::SetTooltip("Back (Esc)");
	const std::string title = room ? model.room_label + " chat" : f->name;
	const std::string sub   = room ? "Everyone in this " + std::string(model.room_label == "Match" ? "match" : "party")
	                               : StatusText(*f);
	const bool  can_play = !room && CanPlay(model, *f);
	const float text_x   = line.x + S(30);
	const float title_w  = width - S(30) - (can_play ? S(42) : 0.0f);
	Text(draw, S(14.5f), {text_x, line.y + S(1)}, COL_TEXT, Fit(S(14.5f), title, title_w));
	Text(draw, S(11.5f), {text_x, line.y + S(18)}, COL_MUTED, Fit(S(11.5f), sub, title_w));
	if (can_play) {
		ImGui::SetCursorScreenPos({line.x + width - S(36), line.y + (row_h - ImGui::GetFrameHeight()) / 2});
		if (Button("VS", false, false, S(36))) OpenModeMenu(*f);
		if (ImGui::IsItemHovered()) ImGui::SetTooltip((f->team_invites || f->custom_invites) ? "Choose a challenge" : "Challenge to Online Versus");
		ModeMenu(*f);
	}
	ImGui::SetCursorScreenPos({line.x, line.y + row_h});
	ImGui::Dummy({0, S(4)});
	if (!room) DrawChallengeCard(model, width);

	const auto& messages = room ? model.room_messages : model.messages;
	const float input_h  = ImGui::GetFrameHeight() + S(8);
	const float list_h   = std::max(S(80), height - (ImGui::GetCursorScreenPos().y - ImGui::GetWindowPos().y) - input_h -
	                                              ImGui::GetStyle().WindowPadding.y - S(26));
	ImGui::BeginChild("messages", {width, list_h}, ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
	if (messages.empty()) {
		ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
		ImGui::TextUnformatted(room ? "Say hi to everyone here." : "No messages yet.");
		ImGui::PopStyleColor();
	}
	DrawBubbles(messages, width - S(2), room ? std::string() : f->name);
	if (g_ui.scroll_end || messages.size() != g_ui.shown_messages) {
		const bool at_end = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - S(40);
		if (g_ui.scroll_end || at_end || (!messages.empty() && messages.back().mine)) ImGui::SetScrollHereY(1.0f);
		g_ui.scroll_end     = false;
		g_ui.shown_messages = messages.size();
	}
	ImGui::EndChild();

	// Input (locked when the player takes messages from friends only).
	ImGui::Dummy({0, S(2)});
	if (!room && model.peer_known && !model.peer_can_send) {
		ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
		ImGui::TextUnformatted((f->name + " only takes messages from friends. Add them as a friend to write.").c_str());
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
		return;
	}
	ImGui::SetNextItemWidth(width);
	if (g_ui.focus_input) {
		ImGui::SetKeyboardFocusHere();
		g_ui.focus_input = false;
	}
	ImGui::PushStyleColor(ImGuiCol_FrameBg, Vec(COL_SURFACE));
	const bool enter = ImGui::InputTextWithHint("##message", room ? "Message everyone" : "Message", g_ui.input,
	                                            sizeof(g_ui.input), ImGuiInputTextFlags_EnterReturnsTrue);
	ImGui::PopStyleColor();
	if (enter) {
		std::string text = g_ui.input;
		text.erase(0, text.find_first_not_of(' '));
		while (!text.empty() && text.back() == ' ') text.pop_back();
		// Count characters, not bytes, like the server.
		size_t chars = 0;
		for (unsigned char c: text) chars += (c & 0xC0) != 0x80;
		if (!text.empty() && chars <= MAX_TEXT) {
			const std::string nonce = Nonce();
			Message pending {0, true, model.self_name, text, nonce, true, false, false};
			if (room) {
				model.room_messages.push_back(pending);
				Queue({{"op", "room_send"}, {"channel", model.room_id}, {"text", text}, {"nonce", nonce}});
			} else {
				model.messages.push_back(pending);
				Queue({{"op", "send"}, {"peer", f->id}, {"text", text}, {"nonce", nonce}});
			}
			g_ui.input[0]   = '\0';
			g_ui.scroll_end = true;
		} else if (chars > MAX_TEXT) {
			Notice(model, "Messages can be up to 240 characters.");
		}
		g_ui.focus_input = true;
	}
}

// Add / Accept / Cancel for a player who is not a friend yet; true when a request went out.
bool RelationButton(const std::string& id, const std::string& relation, float button_w) {
	if (relation == "sent") {
		if (Button("Cancel", false, false, button_w)) {
			Queue({{"op", "cancel_request"}, {"peer", id}});
			return true;
		}
	} else if (Button(relation == "received" ? "Accept" : "Add", true, false, button_w)) {
		Queue({{"op", "request"}, {"peer", id}});
		return true;
	}
	return false;
}

// One player in the player list or the search: status dot, name, where they are (or their name in this
// game), VS while they can be challenged, and Add. True when a friend request went out or was answered.
bool ListedRow(Model& model, const Listed& p, float width) {
	ImGui::PushID(p.id.c_str());
	auto*        draw     = ImGui::GetWindowDrawList();
	const ImVec2 start    = ImGui::GetCursorScreenPos();
	const float  height   = S(40);
	const Friend f        = AsFriend(model, p);
	const bool   can_play = CanPlay(model, f);
	// A click opens the chat with them (they may take messages from friends only: the chat says so).
	ImGui::SetNextItemAllowOverlap(); // VS and Add sit on top of the row
	const bool clicked = ImGui::InvisibleButton("row", {width, height});
	if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) ImGui::OpenPopup("friend-menu");
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem)) {
		draw->AddRectFilled(start, {start.x + width, start.y + height}, COL_HOVER, S(8));
	}
	ImGui::SetCursorScreenPos(start);
	const float  button_w = S(70), button_h = ImGui::GetFrameHeight(), vs_w = S(f.room_invite ? 56 : 36);
	const bool   online   = !p.status.empty();
	const ImVec2 dot {start.x + S(14), start.y + height / 2};
	if (online) {
		draw->AddCircleFilled(dot, S(4.5f), StatusColour(p.status));
	} else {
		draw->AddCircle(dot, S(4), COL_MUTED, 0, S(1.3f));
	}
	const float text_x = start.x + S(28);
	const float name_w = width - S(28) - button_w - S(10) - (f.room_invite || can_play ? vs_w + S(4) : 0.0f);
	Text(draw, S(14.5f), {text_x, start.y + S(5)}, online ? COL_TEXT : COL_MUTED, Fit(S(14.5f), p.name, name_w));
	std::string sub;
	if (online) {
		sub = StatusText(f);
	} else if (!p.name_here.empty() && p.name_here != p.name) {
		sub = GameLabel(g_host.game) + " as " + p.name_here;
	} else {
		sub = "Offline";
	}
	Text(draw, S(12), {text_x, start.y + S(22)}, COL_MUTED, Fit(S(12), sub, name_w));
	const float button_y = start.y + (height - button_h) / 2;
	const float button_x = start.x + width - button_w - S(4);
	if (f.room_invite) {
		ImGui::SetCursorScreenPos({button_x - vs_w - S(4), button_y});
		if (Button("Invite", false, false, vs_w)) {
			Queue({{"op", "room_invite"}, {"session", model.invite_session}, {"peer", f.id}});
		}
		if (ImGui::IsItemHovered()) {
			ImGui::SetTooltip("Invite to %s", model.invite_label.empty() ? "your dressing room" : model.invite_label.c_str());
		}
	} else if (can_play) {
		ImGui::SetCursorScreenPos({button_x - vs_w - S(4), button_y});
		if (Button("VS", false, false, vs_w)) OpenModeMenu(f);
		if (ImGui::IsItemHovered()) ImGui::SetTooltip((f.team_invites || f.custom_invites) ? "Choose a challenge" : "Challenge to Online Versus");
	}
	ImGui::SetCursorScreenPos({button_x, button_y});
	bool changed = false;
	if (p.relation == "friend") {
		ImGui::BeginDisabled();
		Button("Friend", false, true, button_w);
		ImGui::EndDisabled();
	} else {
		changed = RelationButton(p.id, p.relation, button_w);
	}
	ModeMenu(f);
	FriendMenu(model, f, p.relation == "friend");
	if (clicked) OpenChat(model, p.id, p.name);
	ImGui::SetCursorScreenPos({start.x, start.y + height});
	ImGui::Dummy({width, 0});
	ImGui::PopID();
	return changed;
}

// Every player of this game on CrossCreaseNet: who is online now, then everyone else by name.
void DrawEveryone(Model& model, float width) {
	AskEveryone(model, EVERYONE_OPEN);
	auto muted = [&](const char* text) {
		ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
		ImGui::TextUnformatted(text);
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	};
	const std::string title = (g_host.game.empty() ? std::string("CrossCreaseNet") : GameLabel(g_host.game)) + " players";
	SectionLabel(title.c_str());
	if (model.everyone_no_id) {
		muted("Sign in to your CrossCrease ID on this PC (the person button in the friends list) to see every player.");
		return;
	}
	if (model.everyone_registered < 0) {
		muted(model.everyone_error.empty() ? "Loading players..." : model.everyone_error.c_str());
		return;
	}
	ImGui::TextUnformatted(EveryoneSummary(model).c_str());
	if (!model.everyone_error.empty()) muted(model.everyone_error.c_str());
	ImGui::Dummy({0, S(4)});
	ImGui::BeginChild("everyone", {width, ImGui::GetContentRegionAvail().y}, ImGuiChildFlags_None, ImGuiWindowFlags_None);
	const float inner = ImGui::GetContentRegionAvail().x;
	if (!model.everyone_online.empty()) {
		SectionLabel(("Online now \xC2\xB7 " + std::to_string(model.everyone_online.size())).c_str());
		for (const auto& p: model.everyone_online) {
			if (ListedRow(model, p, inner)) AskEveryone(model, {});
		}
	}
	if (!model.everyone.empty()) {
		ImGui::Dummy({0, S(4)});
		SectionLabel("All players");
		for (const auto& p: model.everyone) {
			if (ListedRow(model, p, inner)) AskEveryone(model, {});
		}
		if (model.everyone.size() < static_cast<size_t>(model.everyone_total)) {
			ImGui::Dummy({0, S(4)});
			if (Button(model.everyone_busy ? "Loading..." : "Show more", false, false, inner) && !model.everyone_busy) {
				AskEveryone(model, {}, true);
			}
		}
	}
	if (model.everyone_online.empty() && model.everyone.empty()) {
		muted("Everyone here is already your friend. Ask your mates to join CrossCreaseNet (F3 in the game).");
	}
	ImGui::Dummy({0, S(6)});
	ImGui::EndChild();
}

void DrawAdd(Model& model, float width) {
	if (IconButton("back", Icon::Back)) {
		Back(model);
		return;
	}
	ImGui::SameLine();
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted("Find players");
	ImGui::Dummy({0, S(2)});
	ImGui::SetNextItemWidth(width);
	if (g_ui.focus_input) {
		ImGui::SetKeyboardFocusHere();
		g_ui.focus_input = false;
	}
	ImGui::PushStyleColor(ImGuiCol_FrameBg, Vec(COL_SURFACE));
	if (ImGui::InputTextWithHint("##query", "Search by CrossCrease or game name", g_ui.query, sizeof(g_ui.query))) {
		g_ui.query_changed = Clock::now();
	}
	ImGui::PopStyleColor();
	std::string query = g_ui.query;
	query.erase(0, query.find_first_not_of(' '));
	while (!query.empty() && query.back() == ' ') query.pop_back();
	if (!query.empty() && query != g_ui.query_sent && Clock::now() - g_ui.query_changed > SEARCH_DELAY) {
		g_ui.query_sent = query;
		Queue({{"op", "search"}, {"query", query}});
	}
	ImGui::Dummy({0, S(4)});
	// The search result and the sent-request list can show the same player: separate ID scopes.
	if (!query.empty() && model.search_for == query) {
		ImGui::PushID("search");
		if (model.search.empty()) {
			ImGui::TextColored(Vec(COL_MUTED), "No player with that name.");
		}
		for (const auto& p: model.search) {
			if (ListedRow(model, p, width)) g_ui.query_sent.clear(); // search again: the result shows the new relation
		}
		ImGui::PopID();
	}
	if (query.empty()) {
		// No search: every player of this game, with the sent requests above them.
		if (!model.outgoing.empty()) {
			SectionLabel("Sent requests");
			ImGui::PushID("sent");
			for (const auto& p: model.outgoing) {
				ImGui::PushID(p.id.c_str());
				ImGui::AlignTextToFramePadding();
				const float button_w = S(70);
				ImGui::TextColored(Vec(COL_MUTED), "%s", Fit(ImGui::GetFontSize(), p.name, width - button_w - S(8)).c_str());
				ImGui::SameLine(width - button_w);
				if (Button("Cancel", false, false, button_w)) Queue({{"op", "cancel_request"}, {"peer", p.id}});
				ImGui::PopID();
			}
			ImGui::PopID();
			ImGui::Dummy({0, S(6)});
		}
		DrawEveryone(model, width);
		return;
	}
	if (!model.outgoing.empty()) {
		ImGui::Dummy({0, S(6)});
		SectionLabel("Sent requests");
		ImGui::PushID("sent");
		for (const auto& p: model.outgoing) {
			ImGui::PushID(p.id.c_str());
			ImGui::AlignTextToFramePadding();
			const float button_w = S(70);
			ImGui::TextColored(Vec(COL_MUTED), "%s", Fit(ImGui::GetFontSize(), p.name, width - button_w - S(8)).c_str());
			ImGui::SameLine(width - button_w);
			if (Button("Cancel", false, false, button_w)) Queue({{"op", "cancel_request"}, {"peer", p.id}});
			ImGui::PopID();
		}
		ImGui::PopID();
	}
}

bool Field(const char* id, const char* label, char* buffer, size_t size, float width, bool secret, bool last) {
	ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
	ImGui::TextUnformatted(label);
	ImGui::PopStyleColor();
	ImGui::SetNextItemWidth(width);
	ImGui::PushStyleColor(ImGuiCol_FrameBg, Vec(COL_SURFACE));
	ImGuiInputTextFlags flags = secret ? ImGuiInputTextFlags_Password : ImGuiInputTextFlags_CharsNoBlank;
	if (last) flags |= ImGuiInputTextFlags_EnterReturnsTrue;
	const bool entered = ImGui::InputText(id, buffer, size, flags);
	ImGui::PopStyleColor();
	ImGui::Dummy({0, S(2)});
	return last && entered;
}

void Muted(const std::string& text, float width, float size = 12.5f) {
	ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
	ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
	ImGui::PushFont(nullptr, Px(S(size)));
	ImGui::TextUnformatted(text.c_str());
	ImGui::PopFont();
	ImGui::PopStyleColor();
	ImGui::PopTextWrapPos();
}

void Warning(const std::string& text, float width) {
	if (text.empty()) return;
	ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
	ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_AMBER));
	ImGui::TextUnformatted(text.c_str());
	ImGui::PopStyleColor();
	ImGui::PopTextWrapPos();
	ImGui::Dummy({0, S(2)});
}

constexpr ImU32 COL_DISCORD = IM_COL32(88, 101, 242, 255); // Discord's blurple

// Sign-in button marks, drawn as vectors so they stay sharp at every scale. The Discord mark is Discord's
// own logo (unchanged, from its brand kit); the CC mark is traced from the CrossCrease logo
// (launcher assets/crosscrease-cc-logo.png): white letters with a dark outline.
// Discord mark, viewBox 0 0 127.14 96.36
constexpr ImVec2 DISCORD_BODY[] = {{111.44f, 13.88f}, {114.82f, 19.82f}, {117.81f, 25.90f}, {120.40f, 32.14f}, {122.60f, 38.52f}, {124.37f, 45.06f}, {125.72f, 51.75f}, {126.63f, 58.61f}, {127.08f, 65.64f}, {127.08f, 72.84f}, {126.60f, 80.22f}, {116.51f, 86.82f}, {105.73f, 92.22f}, {94.41f, 96.36f}, {90.73f, 90.96f}, {87.52f, 85.26f}, {93.07f, 82.90f}, {98.39f, 80.07f}, {97.49f, 79.44f}, {96.61f, 78.77f}, {95.73f, 78.07f}, {83.27f, 82.64f}, {70.21f, 84.96f}, {56.93f, 84.96f}, {43.87f, 82.64f}, {31.41f, 78.07f}, {30.54f, 78.74f}, {29.65f, 79.40f}, {28.75f, 80.07f}, {34.06f, 82.90f}, {39.60f, 85.25f}, {36.39f, 90.95f}, {32.71f, 96.36f}, {21.39f, 92.21f}, {10.62f, 86.81f}, {0.54f, 80.21f}, {0.10f, 73.76f}, {0.01f, 67.30f}, {0.31f, 60.81f}, {1.02f, 54.31f}, {2.16f, 47.78f}, {3.75f, 41.23f}, {5.82f, 34.65f}, {8.40f, 28.05f}, {11.50f, 21.43f}, {15.16f, 14.77f}, {19.39f, 8.09f}, {32.25f, 3.19f}, {45.64f, 0.00f}, {47.41f, 3.37f}, {49.00f, 6.83f}, {63.56f, 5.74f}, {78.11f, 6.83f}, {79.70f, 3.37f}, {81.47f, 0.00f}, {94.85f, 3.18f}, {107.70f, 8.07f}};
constexpr ImVec2 DISCORD_EYE_L[] = {{45.51f, 65.24f}, {48.23f, 63.96f}, {50.52f, 61.97f}, {52.30f, 59.40f}, {53.45f, 56.37f}, {53.89f, 53.00f}, {53.53f, 49.63f}, {52.40f, 46.59f}, {50.61f, 44.00f}, {48.28f, 42.01f}, {45.52f, 40.72f}, {42.43f, 40.26f}, {39.35f, 40.72f}, {36.61f, 42.01f}, {34.30f, 44.00f}, {32.53f, 46.59f}, {31.40f, 49.63f}, {31.00f, 53.00f}, {31.41f, 56.37f}, {32.58f, 59.40f}, {34.37f, 61.97f}, {36.69f, 63.96f}, {39.42f, 65.24f}, {42.45f, 65.69f}};
constexpr ImVec2 DISCORD_EYE_R[] = {{87.75f, 65.24f}, {90.47f, 63.96f}, {92.76f, 61.97f}, {94.53f, 59.40f}, {95.68f, 56.37f}, {96.12f, 53.00f}, {95.76f, 49.63f}, {94.64f, 46.59f}, {92.86f, 44.00f}, {90.54f, 42.01f}, {87.78f, 40.72f}, {84.69f, 40.26f}, {81.61f, 40.72f}, {78.86f, 42.01f}, {76.56f, 44.00f}, {74.78f, 46.59f}, {73.65f, 49.63f}, {73.25f, 53.00f}, {73.66f, 56.37f}, {74.82f, 59.40f}, {76.61f, 61.97f}, {78.93f, 63.96f}, {81.66f, 65.24f}, {84.69f, 65.69f}};
// CC mark 514.88 x 282.00
constexpr ImVec2 CC_OUTLINE_1[] = {{106.20f, 0.00f}, {336.81f, 0.00f}, {262.20f, 88.00f}, {146.37f, 88.00f}, {119.20f, 152.00f}, {261.28f, 152.00f}, {191.28f, 250.00f}, {39.63f, 250.00f}, {0.00f, 194.22f}, {51.43f, 51.12f}};
constexpr ImVec2 CC_LETTER_1[] = {{114.47f, 21.00f}, {291.47f, 21.00f}, {252.47f, 67.00f}, {132.47f, 67.00f}, {87.47f, 173.00f}, {220.47f, 173.00f}, {180.47f, 229.00f}, {50.47f, 229.00f}, {23.47f, 191.00f}, {69.47f, 63.00f}};
constexpr ImVec2 CC_OUTLINE_2[] = {{287.91f, 40.00f}, {514.88f, 40.00f}, {443.63f, 130.00f}, {327.64f, 130.00f}, {302.60f, 192.00f}, {472.31f, 192.00f}, {397.31f, 282.00f}, {220.15f, 282.00f}, {183.05f, 225.61f}, {232.46f, 94.25f}};
constexpr ImVec2 CC_LETTER_2[] = {{296.47f, 61.00f}, {471.47f, 61.00f}, {433.47f, 109.00f}, {313.47f, 109.00f}, {271.47f, 213.00f}, {427.47f, 213.00f}, {387.47f, 261.00f}, {231.47f, 261.00f}, {206.47f, 223.00f}, {250.47f, 106.00f}};
constexpr float DISCORD_W = 127.14f, DISCORD_H = 96.36f;
constexpr float CC_W = 514.88f, CC_H = 282.0f;

template <size_t N>
void FillShape(ImDrawList* draw, const ImVec2 (&shape)[N], ImVec2 origin, float scale, ImU32 colour) {
	std::array<ImVec2, N> points;
	for (size_t i = 0; i < N; ++i) points[i] = {origin.x + shape[i].x * scale, origin.y + shape[i].y * scale};
	draw->AddConcavePolyFilled(points.data(), static_cast<int>(N), colour);
}

enum class Brand { CrossCrease, Discord };

// A sign-in button: the brand's mark left of the label, centred together as a group. CrossCrease: crease
// blue with the CC mark; Discord: blurple with the white Discord mark (clear space kept around it).
// Every sign-in button has the same height, so Join CrossCreaseNet and Join with Discord match.
bool BrandButton(const char* label, Brand brand, float width) {
	const bool   discord = brand == Brand::Discord;
	const ImU32  fill    = discord ? COL_DISCORD : COL_CREASE;
	const ImU32  hover   = discord ? IM_COL32(110, 122, 246, 255) : Rgba(170, 210, 248);
	const ImU32  active  = discord ? IM_COL32(71, 82, 196, 255) : Rgba(120, 175, 230);
	const ImU32  text    = discord ? IM_COL32(255, 255, 255, 255) : COL_DARK;
	const float  height  = std::round(ImGui::GetFrameHeight() + S(6));
	ImGui::PushStyleColor(ImGuiCol_Button, Vec(fill));
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Vec(hover));
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, Vec(active));
	const ImVec2 min     = ImGui::GetCursorScreenPos();
	const bool   pressed = ImGui::Button((std::string("##") + label).c_str(), {width, height});
	ImGui::PopStyleColor(3);
	const ImVec2 max = ImGui::GetItemRectMax();
	const ImU32  bg  = ImGui::IsItemActive() ? active : ImGui::IsItemHovered() ? hover : fill;

	ImDrawList*  draw      = ImGui::GetWindowDrawList();
	const float  font_size = ImGui::GetFontSize();
	const ImVec2 label_size = ImGui::CalcTextSize(label);
	// Whole-pixel mark height, a little over the text height.
	const float  icon_h = std::round(font_size * (discord ? 1.2f : 1.1f));
	const float  scale  = icon_h / (discord ? DISCORD_H : CC_H);
	const float  icon_w = std::round((discord ? DISCORD_W : CC_W) * scale);
	const float  gap    = std::round(S(discord ? 9 : 8));
	const float  group  = icon_w + gap + label_size.x;
	const float  x      = std::floor(min.x + (max.x - min.x - group) * 0.5f + 0.5f);
	const float  cy     = (min.y + max.y) * 0.5f;
	const ImVec2 icon   = {x, std::floor(cy - icon_h * 0.5f + 0.5f)};
	if (discord) {
		FillShape(draw, DISCORD_BODY, icon, scale, ImGui::GetColorU32(IM_COL32(255, 255, 255, 255)));
		FillShape(draw, DISCORD_EYE_L, icon, scale, ImGui::GetColorU32(bg));
		FillShape(draw, DISCORD_EYE_R, icon, scale, ImGui::GetColorU32(bg));
	} else {
		FillShape(draw, CC_OUTLINE_1, icon, scale, ImGui::GetColorU32(COL_DARK));
		FillShape(draw, CC_LETTER_1, icon, scale, ImGui::GetColorU32(IM_COL32(255, 255, 255, 255)));
		FillShape(draw, CC_OUTLINE_2, icon, scale, ImGui::GetColorU32(COL_DARK));
		FillShape(draw, CC_LETTER_2, icon, scale, ImGui::GetColorU32(IM_COL32(255, 255, 255, 255)));
	}
	draw->AddText(ImGui::GetFont(), font_size, {x + icon_w + gap, std::floor(cy - label_size.y * 0.5f + 0.5f)},
	              ImGui::GetColorU32(text), label);
	return pressed;
}

bool DiscordButton(const char* label, float width) {
	return BrandButton(label, Brand::Discord, width);
}

void CancelDiscord(Model& model) {
	g_discord               = {};   // the poll thread sees it and stops (g_mutex is held by the UI)
	model.discord_waiting   = false;
	model.discord_need_name = false;
}

// While the browser is open: what to do there, and Cancel.
bool DrawDiscordWaiting(Model& model, float width) {
	if (!model.discord_waiting) return false;
	Muted("Finish in your web browser: log in to Discord if asked and choose Authorize. This panel "
	      "continues on its own.", width, 13);
	ImGui::Dummy({0, S(4)});
	if (Button("Cancel", false, false, width)) CancelDiscord(model);
	return true;
}

void Heading(const char* text) {
	ImGui::PushFont(g_font_strong, Px(S(14)));
	ImGui::TextUnformatted(text);
	ImGui::PopFont();
}

// "Join CrossCreaseNet". Join: a name, one click, no password (this PC holds the ID). Sign in: a
// one-time code made on a PC that is signed in, or name and password once the ID has one.
void DrawJoin(Model& model, float width) {
	if (IconButton("back", Icon::Back)) {
		Back(model);
		return;
	}
	ImGui::SameLine();
	ImGui::AlignTextToFramePadding();
	ImGui::PushFont(g_font_strong, Px(S(16)));
	ImGui::TextUnformatted("Join CrossCreaseNet");
	ImGui::PopFont();
	ImGui::Dummy({0, S(4)});
	if (!CanReachIdService()) {
		Muted("Join or sign in with the CrossCrease launcher, then start the game again.", width, 14);
		return;
	}
	if (DrawDiscordWaiting(model, width)) return;
	if (model.discord_need_name) {
		// A new player from Discord: the CrossCrease name (the Discord name is suggested).
		if (g_ui.focus_input) {
			std::snprintf(g_ui.id_name, sizeof(g_ui.id_name), "%s", model.discord_suggested.c_str());
			ImGui::SetKeyboardFocusHere();
			g_ui.focus_input = false;
		}
		Muted("Signed in with Discord as " + model.discord_name + ". Choose your CrossCrease name; Discord signs in "
		      "to it from now on, on any PC.", width, 13);
		ImGui::Dummy({0, S(4)});
		bool submit = Field("##idname", "CrossCrease name", g_ui.id_name, sizeof(g_ui.id_name), width, false, true);
		ImGui::Dummy({0, S(4)});
		if (model.joining) ImGui::BeginDisabled();
		submit |= BrandButton(model.joining ? "Joining..." : "Join CrossCreaseNet", Brand::CrossCrease, width);
		if (model.joining) ImGui::EndDisabled();
		if (submit && !model.joining) {
			if (g_ui.id_name[0] == '\0') {
				model.join_error = "Choose your CrossCrease name.";
			} else {
				model.joining = true;
				model.join_error.clear();
				Queue({{"op", "id_discord_name"}, {"name", std::string(g_ui.id_name)}});
			}
		}
		ImGui::Dummy({0, S(4)});
		Warning(model.join_error, width);
		if (Button("Cancel", false, true, width)) CancelDiscord(model);
		return;
	}
	const bool create = g_ui.join_mode == JoinMode::Create;
	const float half  = (width - S(6)) / 2;
	if (Button("Join", create, !create, half) && !create) {
		g_ui.join_mode   = JoinMode::Create;
		g_ui.focus_input = true;
		model.join_error.clear();
	}
	ImGui::SameLine();
	if (Button("Sign in", !create, create, half) && create) {
		g_ui.join_mode   = JoinMode::Code;
		g_ui.focus_input = true;
		model.join_error.clear();
	}
	ImGui::Dummy({0, S(6)});
	if (g_ui.focus_input) {
		ImGui::SetKeyboardFocusHere();
		g_ui.focus_input = false;
	}
	bool        submit = false;
	const char* action = "";
	if (create) {
		submit = Field("##idname", "CrossCrease name", g_ui.id_name, sizeof(g_ui.id_name), width, false, true);
		action = model.joining ? "Joining..." : "Join CrossCreaseNet";
	} else if (g_ui.join_mode == JoinMode::Code) {
		submit = Field("##code", "Sign-in code", g_ui.code, sizeof(g_ui.code), width, false, true);
		action = model.joining ? "Signing in..." : "Sign in";
	} else {
		submit = Field("##idname", "CrossCrease name", g_ui.id_name, sizeof(g_ui.id_name), width, false, false);
		submit |= Field("##password", "Password", g_ui.password, sizeof(g_ui.password), width, true, true);
		action = model.joining ? "Signing in..." : "Sign in";
	}
	ImGui::Dummy({0, S(4)});
	if (model.joining) ImGui::BeginDisabled();
	submit |= BrandButton(action, Brand::CrossCrease, width);
	if (model.joining) ImGui::EndDisabled();
	if (submit && !model.joining) {
		const std::string name = g_ui.id_name;
		const std::string code = g_ui.code;
		std::string       password = g_ui.password;
		Json              request;
		if (create) {
			if (name.empty()) model.join_error = "Choose your CrossCrease name.";
			else request = {{"op", "id_register"}, {"name", name}};
		} else if (g_ui.join_mode == JoinMode::Code) {
			if (code.empty()) model.join_error = "Enter the sign-in code from your other PC.";
			else request = {{"op", "id_signin_code"}, {"code", code}};
		} else if (name.empty() || password.empty()) {
			model.join_error = "Enter your CrossCrease name and password.";
		} else {
			request = {{"op", "id_signin"}, {"name", name}, {"password", password}};
		}
		if (!request.is_null()) {
			model.joining = true;
			model.join_error.clear();
			Queue(std::move(request));
			ClearPasswords();
			ImGui::ClearActiveID(); // ImGui keeps its own copy of the text being edited
		}
		Wipe(password);
	}
	ImGui::Dummy({0, S(4)});
	if (DiscordButton(create ? "Join with Discord" : "Sign in with Discord", width) && !model.joining) {
		model.join_error.clear();
		model.discord_waiting   = true;
		model.discord_connect   = false;
		g_ui.focus_input        = true; // for the name, if Discord brings a new player
		Queue({{"op", "id_discord"}, {"connect", false}});
	}
	ImGui::Dummy({0, S(4)});
	Warning(model.join_error, width);
	if (create) {
		Muted("3 to 16 letters, numbers, - or _, starting with a letter. No password needed: this PC keeps your ID, and every "
		      "CrossCrease game and the launcher on it use it. To play on another PC, make a sign-in code "
		      "under Your ID (the person icon at the top), or add a password there.", width);
	} else if (g_ui.join_mode == JoinMode::Code) {
		Muted("On a PC that is signed in, open Your ID (the person icon at the top of the friends panel, "
		      "in any CrossCrease game) or the CrossCrease launcher and make a sign-in code. It works once, "
		      "for 10 minutes.", width);
		ImGui::Dummy({0, S(2)});
		if (Button("Use name and password instead", false, true, width)) {
			g_ui.join_mode   = JoinMode::Password;
			g_ui.focus_input = true;
			model.join_error.clear();
		}
	} else {
		Muted("For an ID that has a password.", width);
		ImGui::Dummy({0, S(2)});
		if (Button("Use a sign-in code instead", false, true, width)) {
			g_ui.join_mode   = JoinMode::Code;
			g_ui.focus_input = true;
			model.join_error.clear();
		}
	}
	// Done: back to the list, which now shows CrossCreaseNet friends.
	if (!model.joining && !model.not_linked && model.join_error.empty()) {
		g_ui.view = View::List;
		ClearPasswords();
	}
}

// Your ID: a sign-in code for another PC, and the password (add one to a one-click ID, or change it).
void DrawAccount(Model& model, float width) {
	if (IconButton("back", Icon::Back)) {
		Back(model);
		return;
	}
	ImGui::SameLine();
	ImGui::AlignTextToFramePadding();
	ImGui::PushFont(g_font_strong, Px(S(16)));
	ImGui::TextUnformatted("Your CrossCrease ID");
	ImGui::PopFont();
	ImGui::Dummy({0, S(2)});
	ImGui::PushFont(g_font_strong, Px(S(20)));
	ImGui::TextUnformatted(model.self_name.c_str());
	ImGui::PopFont();
	ImGui::Dummy({0, S(4)});
	if (model.has_open_chat) {
		// Messages from players who are not friends (on by default); saved on the ID service at once.
		Heading("Messages");
		bool open = model.open_chat;
		// Decided once: the click below sets chat_setting_busy, and EndDisabled must match BeginDisabled.
		const bool setting_busy = model.chat_setting_busy;
		if (setting_busy) ImGui::BeginDisabled();
		ImGui::PushStyleColor(ImGuiCol_FrameBg, Vec(COL_SURFACE));
		ImGui::PushStyleColor(ImGuiCol_CheckMark, Vec(COL_CREASE));
		if (ImGui::Checkbox("Players who are not my friends can message me", &open)) {
			model.chat_setting_busy = true;
			model.open_chat         = open;
			model.account_error.clear();
			model.account_done.clear();
			Queue({{"op", "id_chat_settings"}, {"open", open}});
		}
		ImGui::PopStyleColor(2);
		if (setting_busy) ImGui::EndDisabled();
		Muted(open ? "Friends can always write to you." : "Only friends, and players you wrote to first, can write to you.", width);
		ImGui::Dummy({0, S(10)});
	}
	if (model.has_open_invites) {
		// Invites to play from players who are not friends (on by default), saved the same way.
		Heading("Invites to play");
		bool open = model.open_invites;
		const bool setting_busy = model.invite_setting_busy;
		if (setting_busy) ImGui::BeginDisabled();
		ImGui::PushStyleColor(ImGuiCol_FrameBg, Vec(COL_SURFACE));
		ImGui::PushStyleColor(ImGuiCol_CheckMark, Vec(COL_CREASE));
		if (ImGui::Checkbox("Players who are not my friends can invite me", &open)) {
			model.invite_setting_busy = true;
			model.open_invites        = open;
			model.account_error.clear();
			model.account_done.clear();
			Queue({{"op", "id_invite_settings"}, {"open", open}});
		}
		ImGui::PopStyleColor(2);
		if (setting_busy) ImGui::EndDisabled();
		Muted(open ? "You can decline any invite, and block a player." : "Only friends can invite you to play.", width);
		ImGui::Dummy({0, S(10)});
	}
	if (!CanReachIdService()) {
		Muted("Open the CrossCrease launcher to make a sign-in code or set a password.", width, 14);
		return;
	}
	if (!g_ui.id_file) {
		Muted("This game is linked to your ID, but this PC is not signed in to it. Sign in with a code "
		      "from a PC that is, to make codes or set a password here.", width, 13);
		ImGui::Dummy({0, S(4)});
		if (BrandButton("Sign in on this PC", Brand::CrossCrease, width)) OpenJoin(model, JoinMode::Code);
		return;
	}
	if (!model.has_password && model.self_discord.empty()) {
		Warning("No password or Discord yet. Your ID lives on this PC: connect Discord, add a password or sign in "
		        "on another PC, so you keep it if this PC is lost.", width);
		ImGui::Dummy({0, S(4)});
	}
	// Discord
	Heading("Discord");
	if (!model.self_discord.empty()) {
		Muted("Sign in with Discord as " + model.self_discord + " opens this ID on any PC.", width);
		ImGui::Dummy({0, S(2)});
		const bool busy = model.account_busy; // the click sets account_busy: end what was begun
		if (busy) ImGui::BeginDisabled();
		if (Button("Disconnect Discord", false, true, width)) {
			model.account_busy = true;
			model.account_error.clear();
			model.account_done.clear();
			Queue({{"op", "id_discord_disconnect"}});
		}
		if (busy) ImGui::EndDisabled();
	} else if (!(model.discord_waiting && model.discord_connect && DrawDiscordWaiting(model, width))) {
		Muted("Then Sign in with Discord opens this ID on any PC, no code or password needed.", width);
		ImGui::Dummy({0, S(2)});
		if (DiscordButton("Connect Discord", width) && !model.discord_waiting) {
			model.account_error.clear();
			model.account_done.clear();
			model.discord_waiting = true;
			model.discord_connect = true;
			Queue({{"op", "id_discord"}, {"connect", true}});
		}
	}
	ImGui::Dummy({0, S(10)});
	// Sign in on another PC
	Heading("Sign in on another PC");
	Muted("Make a code here, then choose Sign in on the other PC (in any CrossCrease game or the launcher). "
	      "It works once, for 10 minutes.", width);
	ImGui::Dummy({0, S(4)});
	const bool code_live = !model.signin_code.empty() && Clock::now() < model.signin_code_until;
	if (code_live) {
		ImGui::PushFont(g_font_strong, Px(S(26)));
		ImGui::TextUnformatted(model.signin_code.c_str());
		ImGui::PopFont();
		const auto left = std::chrono::duration_cast<std::chrono::seconds>(model.signin_code_until - Clock::now()).count();
		Muted("Valid for " + std::to_string((left + 59) / 60) + (left > 60 ? " more minutes." : " more minute."), width);
		ImGui::Dummy({0, S(2)});
	}
	const bool code_busy = model.account_busy; // the click sets account_busy: end what was begun
	if (code_busy) ImGui::BeginDisabled();
	if (Button(code_live ? "Make a new code" : "Make a sign-in code", !code_live, false, width)) {
		model.account_busy = true;
		model.account_error.clear();
		model.account_done.clear();
		Queue({{"op", "id_make_code"}});
	}
	if (code_busy) ImGui::EndDisabled();
	ImGui::Dummy({0, S(10)});
	// Password
	Heading(model.has_password ? "Change password" : "Add a password");
	Muted(model.has_password ? "Changing it signs out your other PCs."
	                         : "Then you can also sign in with your name and password.", width);
	ImGui::Dummy({0, S(4)});
	bool submit = false;
	if (model.has_password) submit |= Field("##old", "Current password", g_ui.old_password, sizeof(g_ui.old_password), width, true, false);
	submit |= Field("##new", "New password", g_ui.password, sizeof(g_ui.password), width, true, false);
	submit |= Field("##new2", "Repeat new password", g_ui.password2, sizeof(g_ui.password2), width, true, true);
	ImGui::Dummy({0, S(2)});
	if (model.account_busy) ImGui::BeginDisabled();
	submit |= Button(model.has_password ? "Change password" : "Add password", false, false, width);
	if (model.account_busy) ImGui::EndDisabled();
	if (submit && !model.account_busy) {
		std::string old_password = g_ui.old_password, password = g_ui.password;
		model.account_done.clear();
		if (password != g_ui.password2) {
			model.account_error = "The two passwords are different.";
		} else if (password.size() < 8) {
			model.account_error = "A password has at least 8 characters.";
		} else if (model.has_password && old_password.empty()) {
			model.account_error = "Enter your current password.";
		} else {
			model.account_busy = true;
			model.account_error.clear();
			Queue({{"op", "id_password"}, {"old", model.has_password ? old_password : std::string()}, {"new", password}});
			ClearPasswords();
			ImGui::ClearActiveID();
		}
		Wipe(old_password);
		Wipe(password);
	}
	ImGui::Dummy({0, S(4)});
	Warning(model.account_error, width);
	if (!model.account_done.empty()) Muted(model.account_done, width, 13);
}

void DrawPanel(Model& model, float width, float height, float top) {
	const float panel_w = S(296);
	const float margin  = S(14);
	const float panel_h = std::min(height - top - margin * 2, S(560));
	ImGui::SetNextWindowPos({width - panel_w - margin, top + margin});
	ImGui::SetNextWindowSize({panel_w, panel_h});
	if (g_ui.opened_frame) ImGui::SetNextWindowFocus();
	ImGui::PushStyleColor(ImGuiCol_WindowBg, Vec(COL_PANEL));
	ImGui::PushStyleColor(ImGuiCol_Border, Vec(Rgba(255, 255, 255, 20)));
	ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_TEXT));
	ImGui::PushStyleColor(ImGuiCol_PopupBg, Vec(Rgba(22, 25, 28)));
	ImGui::PushStyleColor(ImGuiCol_HeaderHovered, Vec(COL_HOVER));
	ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, Vec(COL_HOVER));
	ImGui::PushStyleColor(ImGuiCol_FrameBgActive, Vec(COL_HOVER));
	ImGui::PushStyleColor(ImGuiCol_NavCursor, Vec(COL_CREASE));
	ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, Vec(Rgba(140, 192, 242, 80)));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(12));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {S(12), S(10)});
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {S(6), S(5)});
	ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(7));
	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(9), S(5)});
	ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, S(8));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, S(1));
	ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, S(1));
	ImGui::PushFont(nullptr, Px(S(14)));
	constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
	                                   ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
	                                   ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
	if (ImGui::Begin("##crosscrease-friends", nullptr, flags)) {
		const float inner = ImGui::GetContentRegionAvail().x;
		if (g_ui.view == View::List) {
			// Header: title, online count, add, close.
			const int online = static_cast<int>(std::count_if(model.friends.begin(), model.friends.end(), Online));
			ImGui::AlignTextToFramePadding();
			ImGui::PushFont(g_font_strong, Px(S(16)));
			ImGui::TextUnformatted("Friends");
			ImGui::PopFont();
			ImGui::SameLine();
			ImGui::TextColored(Vec(COL_MUTED), "%d online", online);
			const bool show_id = model.reach == Reach::Ok && !model.not_linked && !model.self_id.empty();
			ImGui::SameLine(inner - S(show_id ? 80 : 52));
			if (show_id) {
				const ImVec2 at = ImGui::GetCursorScreenPos();
				if (IconButton("id", Icon::Person)) {
					g_ui.view    = View::Account;
					g_ui.id_file = IdAccount::Load().has_value();
					model.account_error.clear();
					model.account_done.clear();
				}
				if (ImGui::IsItemHovered()) ImGui::SetTooltip(model.has_password || !model.self_discord.empty() ? "Your CrossCrease ID"
				                                                                    : "Your CrossCrease ID: no password or Discord yet");
				if (!model.has_password && model.self_discord.empty()) {
					ImGui::GetWindowDrawList()->AddCircleFilled({at.x + S(20), at.y + S(5)}, S(3), COL_AMBER, 12);
				}
				ImGui::SameLine();
			}
			if (IconButton("add", Icon::Plus)) {
				if (model.not_linked) {
					OpenJoin(model, JoinMode::Create);
				} else {
					g_ui.view        = View::Add;
					g_ui.focus_input = true;
				}
			}
			if (ImGui::IsItemHovered()) ImGui::SetTooltip("Add friends");
			ImGui::SameLine();
			if (IconButton("close", Icon::Close)) g_open.store(false, std::memory_order_release);
			if (ImGui::IsItemHovered()) ImGui::SetTooltip("Close (F3)");
			ImGui::Dummy({0, S(2)});
			ImGui::BeginChild("list", {inner, ImGui::GetContentRegionAvail().y - S(18)}, ImGuiChildFlags_None,
			                  ImGuiWindowFlags_NoScrollbar);
			if (model.reach == Reach::Ok) {
				DrawList(model, inner);
			} else {
				ImGui::PushStyleColor(ImGuiCol_Text, Vec(COL_MUTED));
				ImGui::PushTextWrapPos(inner);
				ImGui::TextUnformatted(model.reach == Reach::Starting      ? "Connecting..."
				                       : model.reach == Reach::Offline     ? "The CrossCrease server cannot be reached."
				                       : model.reach == Reach::SignIn      ? "Sign in to CrossCrease again to see your friends."
				                       : !model.reach_text.empty()         ? model.reach_text.c_str()
				                                                           : "This server has no friends list yet.");
				ImGui::PopTextWrapPos();
				ImGui::PopStyleColor();
			}
			ImGui::EndChild();
		} else if (g_ui.view == View::Chat) {
			DrawChat(model, inner, panel_h);
		} else if (g_ui.view == View::Join) {
			ImGui::BeginChild("join", {inner, ImGui::GetContentRegionAvail().y - S(18)}, ImGuiChildFlags_None,
			                  ImGuiWindowFlags_NoScrollbar);
			DrawJoin(model, inner);
			ImGui::EndChild();
		} else if (g_ui.view == View::Account) {
			ImGui::BeginChild("account", {inner, ImGui::GetContentRegionAvail().y - S(18)}, ImGuiChildFlags_None,
			                  ImGuiWindowFlags_None);
			// The view scrolls: lay it out inside the scrollbar, not under it.
			DrawAccount(model, ImGui::GetContentRegionAvail().x);
			ImGui::EndChild();
		} else {
			ImGui::BeginChild("add", {inner, ImGui::GetContentRegionAvail().y - S(18)}, ImGuiChildFlags_None,
			                  ImGuiWindowFlags_NoScrollbar);
			DrawAdd(model, inner);
			ImGui::EndChild();
		}
		// Footer: the last notice, or the keys.
		const bool notice = !model.notice.empty() && Clock::now() - model.notice_at < std::chrono::seconds(5);
		ImGui::SetCursorPosY(ImGui::GetWindowHeight() - ImGui::GetStyle().WindowPadding.y - S(14));
		ImGui::PushFont(nullptr, Px(S(11.5f)));
		ImGui::PushStyleColor(ImGuiCol_Text, Vec(notice ? COL_AMBER : COL_MUTED));
		ImGui::TextUnformatted(notice ? Fit(S(11.5f), model.notice, inner).c_str() : "F3 close   Esc back   Right-click a friend for more");
		ImGui::PopStyleColor();
		ImGui::PopFont();
		if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) Back(model);
	}
	ImGui::End();
	ImGui::PopFont();
	ImGui::PopStyleVar(8);
	ImGui::PopStyleColor(9);
}

// Notices in the top right corner (only while the panel is closed). Returns their clickable areas.
std::vector<ImVec4> DrawToasts(Model& model, float width, float top) {
	std::vector<ImVec4> rects;
	const auto now = Clock::now();
	std::erase_if(model.toasts, [&](const Toast& t) { return !t.sticky && now - t.born > t.life; });
	const float toast_w = S(286), margin = S(14), pad = S(10);
	float       y       = top + margin;
	int         index   = 0;
	for (auto it = model.toasts.rbegin(); it != model.toasts.rend(); ++it, ++index) {
		Toast&       t       = *it;
		const float  age     = std::chrono::duration<float>(now - t.born).count();
		const float  left    = std::chrono::duration<float>(t.life).count() - age;
		const float  alpha   = t.sticky ? std::min(1.0f, age * 5) : std::clamp(std::min(age * 5, left * 2), 0.0f, 1.0f);
		const bool   buttons = t.kind == ToastKind::Request || t.kind == ToastKind::Challenge || t.kind == ToastKind::Look;
		const bool   strong  = t.kind == ToastKind::Challenge || t.kind == ToastKind::Look;
		const float  wrap    = toast_w - pad * 2;
		const float  body_h  = std::min(Measure(S(12.5f), t.body, wrap).y, S(12.5f) * 2.6f);
		const float  height  = pad + S(17) + body_h + (buttons ? S(32) : 0.0f) + pad;
		const ImVec2 a {width - toast_w - margin, y};
		const ImVec2 b {a.x + toast_w, y + height};
		rects.push_back({a.x, a.y, b.x, b.y});
		ImGui::SetNextWindowPos(a);
		ImGui::SetNextWindowSize({toast_w, height});
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {pad, pad});
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(10));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, S(1));
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, S(7));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {S(9), S(4)});
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
		ImGui::PushStyleColor(ImGuiCol_WindowBg, Vec(COL_PANEL));
		ImGui::PushStyleColor(ImGuiCol_Border, Vec(strong ? Rgba(140, 192, 242, 110) : Rgba(255, 255, 255, 20)));
		const std::string name = "##crosscrease-notice" + std::to_string(index);
		ImGui::Begin(name.c_str(), nullptr,
		             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
		                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
		ImGui::PushFont(nullptr, Px(S(13)));
		auto*       draw   = ImGui::GetWindowDrawList();
		const ImU32 accent = strong ? COL_CREASE : t.kind == ToastKind::Request ? COL_WORKS : COL_MUTED;
		draw->AddCircleFilled({a.x + pad + S(3), a.y + pad + S(7.5f)}, S(3.5f), accent);
		Text(draw, S(14), {a.x + pad + S(12), a.y + pad}, COL_TEXT, Fit(S(14), t.title, wrap - S(12)));
		draw->PushClipRect({a.x, a.y}, {b.x, a.y + pad + S(17) + body_h}, true);
		Text(draw, S(12.5f), {a.x + pad, a.y + pad + S(17)}, COL_MUTED, t.body, wrap);
		draw->PopClipRect();
		bool handled = false;
		if (buttons) {
			// The answer buttons first: they take the click over the notice itself.
			ImGui::SetCursorPos({pad, height - pad - ImGui::GetFrameHeight()});
			const auto answer = [&](bool accept) {
				if (t.kind == ToastKind::Request) {
					Queue({{"op", "respond"}, {"peer", t.peer}, {"accept", accept}});
				} else if (t.kind == ToastKind::Look) {
					if (accept) Queue({{"op", "answer"}, {"peer", t.peer}}); // the post's first mode; "Not now" only closes
				} else {
					Json response = {{"op", "challenge_respond"}, {"id", t.challenge}, {"accept", accept}};
					if (accept && t.start_search) response["_startSearch"] = true;
					Queue(std::move(response));
				}
				t.sticky = false;
				t.life   = std::chrono::duration_cast<Clock::duration>(now - t.born);
				handled  = true;
			};
			if (Button(t.kind == ToastKind::Look ? "I'll play" : t.start_search ? "Accept & search" : "Accept", true)) answer(true);
			ImGui::SameLine();
			if (Button(t.kind == ToastKind::Look ? "Not now" : "Decline")) answer(false);
		}
		ImGui::SetCursorPos({0, 0});
		const float open_h = buttons ? height - pad - ImGui::GetFrameHeight() - S(4) : height;
		if (!handled && ImGui::InvisibleButton("open", {toast_w, open_h})) {
			g_open.store(true, std::memory_order_release);
			if (t.kind == ToastKind::Message || t.kind == ToastKind::Room) {
				g_ui.chat_peer = t.peer;
				g_ui.view      = View::Chat;
			}
			t.sticky = false;
			t.life   = std::chrono::duration_cast<Clock::duration>(now - t.born);
		}
		ImGui::PopFont();
		ImGui::End();
		ImGui::PopStyleColor(2);
		ImGui::PopStyleVar(6);
		y = b.y + S(8);
	}
	return rects;
}

const Challenge* OpenOutgoingOrAccepted(const Model& model) {
	const auto c = std::find_if(model.challenges.begin(), model.challenges.end(), [](const Challenge& x) {
		return x.state == "accepted" || (x.state == "pending" && !x.incoming);
	});
	return c == model.challenges.end() ? nullptr : &*c;
}

// While the panel is closed, an open challenge stays visible as one slim line at the top.
float DrawChallengePill(const Model& model, float width, float top) {
	const Challenge* c = OpenOutgoingOrAccepted(model);
	if (c == nullptr) return top;
	const std::string text = c->state == "pending" ? "Waiting for " + c->name + " to accept \xC2\xB7 " + Clock2(Remaining(*c))
	                         : !c->waiting.empty() ? c->waiting
	                         : TeamMode(c->mode) ? TeamMode(c->mode)->instructions
	                         : c->peer_status == "searching" && c->peer_mode == c->mode
	                             ? "You vs " + c->name + " \xC2\xB7 " + c->name + " is searching " + ModeLabel(c->mode)
	                             : "You vs " + c->name + " \xC2\xB7 search Online Versus " + ModeLabel(c->mode);
	auto*        draw = ImGui::GetForegroundDrawList();
	const float  size = S(12.5f);
	const ImVec2 box  = Measure(size, text);
	const float  w = box.x + S(30), h = S(26);
	const ImVec2 a {(width - w) / 2, top + S(10)};
	draw->AddRectFilled(a, {a.x + w, a.y + h}, COL_PANEL, h / 2);
	draw->AddRect(a, {a.x + w, a.y + h}, Rgba(140, 192, 242, 110), h / 2, 0, S(1));
	draw->AddCircleFilled({a.x + S(13), a.y + h / 2}, S(3.5f), c->state == "accepted" ? COL_CREASE : COL_MUTED);
	Text(draw, size, {a.x + S(22), a.y + (h - box.y) / 2}, COL_TEXT, text);
	return top;
}

} // namespace

// --- Public ------------------------------------------------------------------------------------

void Start(Host host) {
	if (g_enabled.load() || !host.post) return;
	g_host    = std::move(host);
	g_started = Clock::now();
	g_enabled.store(true);
	std::thread(Worker).detach();
	if (g_host.log) g_host.log("CrossCrease friends: started (F3 opens the friends panel)");
}

bool RoomInvitees(const std::string& session, std::vector<std::string>& names, std::string* label) {
	std::lock_guard lock(g_mutex);
	if (session.empty() || session != g_model.invite_session) return false;
	if (label) *label = g_model.invite_label;
	for (const auto& f: g_model.friends) {
		if (f.room_invite && !f.game_name.empty()) names.push_back(f.game_name);
	}
	for (const auto& [id, name]: g_model.invite_players) { // after the friends: everyone else who can come
		if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
	}
	return true;
}

std::string SelfStatus() {
	std::lock_guard lock(g_mutex);
	return g_model.self_status;
}

void PollNow() {
	{
		std::lock_guard lock(g_mutex);
		g_poll_now = true;
	}
	g_wake.notify_one();
}

bool Capturing() {
	return g_enabled.load(std::memory_order_acquire) && g_open.load(std::memory_order_acquire);
}

void Tick(SDL_Window* window) {
	if (g_enabled.load(std::memory_order_acquire)) ApplyCapture(window);
}

// How many screen pixels one unit of the game's ImGui space is (ImGuiIO::DisplayFramebufferScale,
// read while drawing): 1 when the game draws its overlay in pixels, the display scaling when it
// draws in window points and lets ImGui scale up (text is then rasterized at full pixel density).
std::atomic<float> g_draw_scale_x {1.0f}, g_draw_scale_y {1.0f};

// SDL reports mouse positions in window coordinates; the panel works in the game's ImGui space.
// The two differ when Windows display scaling is not 100 %.
ImVec2 ToPixels(SDL_Window* window, float x, float y) {
	int w = 0, h = 0, pw = 0, ph = 0;
	if (window != nullptr && SDL_GetWindowSize(window, &w, &h) && SDL_GetWindowSizeInPixels(window, &pw, &ph) &&
	    w > 0 && h > 0) {
		x *= static_cast<float>(pw) / static_cast<float>(w);
		y *= static_cast<float>(ph) / static_cast<float>(h);
	}
	return {x / g_draw_scale_x.load(std::memory_order_relaxed), y / g_draw_scale_y.load(std::memory_order_relaxed)};
}

bool ProcessInput(SDL_Window* window, const SDL_Event& event) {
	if (!g_enabled.load(std::memory_order_acquire)) return false;
	ApplyCapture(window);
	const bool open = g_open.load(std::memory_order_acquire);
	switch (event.type) {
		case SDL_EVENT_KEY_DOWN:
		case SDL_EVENT_KEY_UP: {
			if (event.key.key == SDLK_F3) {
				if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat) {
					g_open.store(!open, std::memory_order_release);
					ApplyCapture(window);
				}
				return true;
			}
			if (!open) return false;
			// Other function keys (fullscreen, performance overlay) keep working.
			if (event.key.key >= SDLK_F1 && event.key.key <= SDLK_F12) return false;
			const ImGuiKey key = KeyFor(event.key.key);
			if (key != ImGuiKey_None) Push({InputKind::Key, 0, 0, static_cast<int>(key), event.type == SDL_EVENT_KEY_DOWN, {}});
			return true;
		}
		case SDL_EVENT_TEXT_INPUT:
			if (!open) return false;
			Push({InputKind::Text, 0, 0, 0, false, event.text.text != nullptr ? event.text.text : ""});
			return true;
		case SDL_EVENT_TEXT_EDITING: return open;
		case SDL_EVENT_MOUSE_MOTION: {
			const ImVec2 at = ToPixels(window, event.motion.x, event.motion.y);
			Push({InputKind::MousePos, at.x, at.y, 0, false, {}});
			return open;
		}
		case SDL_EVENT_MOUSE_BUTTON_DOWN:
		case SDL_EVENT_MOUSE_BUTTON_UP: {
			const bool   down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
			const ImVec2 at   = ToPixels(window, event.button.x, event.button.y);
			bool       mine = open;
			if (!open) {
				if (down && event.button.button == SDL_BUTTON_LEFT && OverNotice(at.x, at.y)) {
					g_mouse_down_in_notice = true;
					mine                   = true;
				} else if (!down && g_mouse_down_in_notice) {
					g_mouse_down_in_notice = false;
					mine                   = true;
				}
			}
			if (!mine) return false;
			const int button = event.button.button == SDL_BUTTON_LEFT ? 0 : event.button.button == SDL_BUTTON_RIGHT ? 1
			                   : event.button.button == SDL_BUTTON_MIDDLE                                          ? 2
			                                                                                                       : -1;
			Push({InputKind::MousePos, at.x, at.y, 0, false, {}});
			if (button >= 0) Push({InputKind::MouseButton, 0, 0, button, down, {}});
			return true;
		}
		case SDL_EVENT_MOUSE_WHEEL:
			if (!open) return false;
			Push({InputKind::Wheel, event.wheel.x, event.wheel.y, 0, false, {}});
			return true;
		default: return false;
	}
}

bool Visible() {
	if (!g_enabled.load(std::memory_order_acquire)) return false;
	if (g_open.load(std::memory_order_acquire)) return true;
	std::lock_guard lock(g_mutex);
	return !g_model.toasts.empty() || OpenOutgoingOrAccepted(g_model) != nullptr;
}

uint64_t Revision() {
	// While anything is shown the overlay redraws every frame: ImGui hands queued input to the
	// widgets over several frames, and hover, focus and countdowns change without a new reply.
	if (Visible()) return g_revision.fetch_add(1, std::memory_order_relaxed) + 1;
	return g_revision.load(std::memory_order_relaxed);
}

void FeedInput() {
	if (!g_enabled.load(std::memory_order_acquire)) return;
	std::vector<Input> input;
	{
		std::lock_guard lock(g_input_mutex);
		input.swap(g_input);
	}
	auto& io = ImGui::GetIO();
	for (const auto& event: input) {
		switch (event.kind) {
			case InputKind::MousePos: io.AddMousePosEvent(event.x, event.y); break;
			case InputKind::MouseButton: io.AddMouseButtonEvent(event.value, event.down); break;
			case InputKind::Wheel: io.AddMouseWheelEvent(event.x, event.y); break;
			case InputKind::Text: io.AddInputCharactersUTF8(event.text.c_str()); break;
			case InputKind::Focus: io.ClearInputKeys(); break;
			case InputKind::Key: {
				const auto key = static_cast<ImGuiKey>(event.value);
				io.AddKeyEvent(key, event.down);
				if (key == ImGuiKey_LeftCtrl || key == ImGuiKey_RightCtrl) io.AddKeyEvent(ImGuiMod_Ctrl, event.down);
				if (key == ImGuiKey_LeftShift || key == ImGuiKey_RightShift) io.AddKeyEvent(ImGuiMod_Shift, event.down);
				if (key == ImGuiKey_LeftAlt || key == ImGuiKey_RightAlt) io.AddKeyEvent(ImGuiMod_Alt, event.down);
				break;
			}
		}
	}
	// Keyboard navigation (arrows, Tab, Enter) only inside the open panel.
	if (Capturing()) {
		io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
	} else {
		io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
	}
}

void AddFonts(ImGuiIO& io) {
	// Segoe UI on Windows; the closest common sans font elsewhere. Each falls back to the overlay's
	// default font for characters it lacks (merged by the overlay for the console language).
	const auto load = [&](std::initializer_list<const char*> paths) -> ImFont* {
		for (const char* path: paths) {
			std::error_code error;
			if (std::filesystem::is_regular_file(path, error)) {
				ImFontConfig config;
				config.Flags = ImFontFlags_NoLoadError;
				// A little more ink for thin strokes on the dark panel. Sharp small text needs the
				// game's font atlas on FreeType with hinting (see README); ImGui cannot give one
				// font its own FreeType loader yet.
				config.RasterizerMultiply = 1.1f;
				if (ImFont* font = io.Fonts->AddFontFromFileTTF(path, 0.0f, &config)) return font;
			}
		}
		return nullptr;
	};
	g_font = load({"C:/Windows/Fonts/segoeui.ttf", "/System/Library/Fonts/SFNS.ttf",
	               "/System/Library/Fonts/Supplemental/Arial.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
	               "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/noto/NotoSans-Regular.ttf"});
	g_font_strong = load({"C:/Windows/Fonts/seguisb.ttf", "C:/Windows/Fonts/segoeuib.ttf",
	                      "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
	                      "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
	                      "/usr/share/fonts/noto/NotoSans-Bold.ttf"});
	if (g_font_strong == nullptr) g_font_strong = g_font;
}

void Draw(float width, float height, float top) {
	if (!g_enabled.load(std::memory_order_acquire)) return;
	g_ui.scale = std::clamp(height / 800.0f, 1.0f, 2.6f); // never below the designed sizes: small text stays readable
	const ImVec2 framebuffer_scale = ImGui::GetIO().DisplayFramebufferScale;
	g_draw_scale_x.store(framebuffer_scale.x > 0.0f ? framebuffer_scale.x : 1.0f, std::memory_order_relaxed);
	g_draw_scale_y.store(framebuffer_scale.y > 0.0f ? framebuffer_scale.y : 1.0f, std::memory_order_relaxed);
	ImGui::PushFont(g_font, 0.0f);
	const bool open   = g_open.load(std::memory_order_acquire);
	g_ui.opened_frame = open && !g_ui.was_open;
	const bool closed = !open && g_ui.was_open;
	g_ui.was_open     = open;
	std::vector<ImVec4> rects;
	bool                poke = false;
	{
		std::lock_guard lock(g_mutex);
		if (g_ui.opened_frame && g_ui.view == View::Chat) OpenChat(g_model, g_ui.chat_peer);
		if (closed) {
			// A closed panel shows nothing of the conversation, so it stops reading it (unread counts work).
			g_model.conversation.clear();
			g_model.messages.clear();
			g_model.cursor = 0;
		}
		if (open) {
			DrawPanel(g_model, width, height, top);
		} else {
			DrawChallengePill(g_model, width, top);
			rects = DrawToasts(g_model, width, top + (OpenOutgoingOrAccepted(g_model) != nullptr ? S(32) : 0.0f));
		}
		poke   = g_poke;
		g_poke = false;
	}
	ImGui::PopFont();
	if (poke) g_wake.notify_one();
	std::lock_guard lock(g_input_mutex);
	g_hit_rects = std::move(rects);
}

} // namespace CrossCrease::FriendsPanel
