# CrossCrease friends panel

One in-game friends panel for every [CrossCrease](https://github.com/CrossCrease) game: NHL 17,
NHL 20, NHL 27 and every game after them use this same panel, with the same look and features.

Repository: [CrossCrease/CrossCreaseNet](https://github.com/CrossCrease/CrossCreaseNet) (named
`friends-panel` until 2026-12-11; games still check it out at `externals/friends-panel`).

- Friends, with the game each one is running (NHL 17, NHL 20, NHL 27), the name they use there and
  where they are in it: main menu, Be A Pro, or an Online Versus match with the current score.
- Friend requests and player search (by CrossCrease name or by a name used in any game).
- Private chat, and the chat of the current match or party. Players who are not friends can write to each other too,
  unless a player turns that off under Your ID.
- Online Versus challenges between players in the same game and version, friends or not. Players who only want
  invites from friends say so under Your ID; the ID service marks everyone else with `canInvite`.
  The VS button and **Invite to play** submenu use the same list. A host may
  supply a separate `custom_invite` with in-game instructions. Both players
  must advertise support. With `start_custom_search`, the guest sees
  `custom_prompt` before accepting and `custom_guest` after. The panel only
  starts the search after a local acceptance and a matching `reservedCustom`
  ID in the server reply. Team entries are grouped by their `group` label
  in declaration order. Private invite choices stay off public match posts.
- Direct team challenges when the host supplies `team_invites` and both
  players have the server's `teamInvites` capability. The VS button offers
  a choice of modes. Accepted team challenges show the host's instructions
  without invoking Online Versus navigation or changing public posts.
  For a 2v2 challenge, each captain chooses **Invite teammate**. The panel
  shows how many players accepted and displays search instructions at four.
- Dressing room invites. A game server can return an opaque `inviteSession`
  and mark eligible friends with `roomInvite` in the state reply. While
  available, hover a friend for **Invite** or right-click for **Invite to
  dressing room**. The panel sends `room_invite` with `peer` and `session`
  through the host. The game server verifies the player and live room.
  Players who are not friends but can be invited come in `invitePlayers`
  (`id`, `name`, `gameName`) and get the same **Invite**.
  `RoomInvitees` supplies the matching native picker with game names.
  An optional `inviteLabel` identifies the host session in the tooltip and picker.
  Without it the panel retains the dressing room wording.
  Games without this capability keep their normal challenge buttons.
- Looking for a match: tell this game's CrossCreaseNet players you want to play Online Versus now,
  and answer their posts with Play (also between players who are not friends).
- Small notices for new messages, requests and challenges, clickable while the panel is closed.

F3 opens and closes the panel in every game. While it is open, the mouse and keyboard go to the
panel; Esc goes back or closes it.

Friends belong to the player's **CrossCrease ID** (one per player, kept by the CrossCrease
launcher), so one friends list covers every game, even when a player uses a different name in
each game.

## Using it in a game

The panel is plain C++20 on top of Dear ImGui (1.92 or newer), SDL3 and nlohmann/json, which the
game's build provides. Add this repository to the game (for example as a Git submodule under
`externals/friends-panel`), then:

```cmake
set(CROSSCREASE_FRIENDS_PANEL_LIBS imgui SDL3::SDL3 nlohmann_json::nlohmann_json)
add_subdirectory(externals/friends-panel)
target_link_libraries(game PRIVATE crosscrease_friends_panel)
```

A game that lists the sources itself instead needs all of `src/`: `friends_panel.cpp` and `id_account.cpp`
(on Windows it links `winhttp.lib` through a `#pragma comment`).

For sharp text, put the game's ImGui font atlas on FreeType with light hinting before adding fonts
(build `misc/freetype/imgui_freetype.cpp`, linked to FreeType):
`io.Fonts->SetFontLoader(ImGuiFreeType::GetFontLoader()); io.Fonts->FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LightHinting;`.
ImGui (1.92/1.93) cannot give a single font its own FreeType loader. stb_truetype has no hinting
and looks soft at the panel's 11-16 px. Text sizes and positions are whole pixels, and text
follows the display scaling (`DisplayFramebufferScale`).

Then give the panel a `Host` (see [include/crosscrease/friends_panel.h](include/crosscrease/friends_panel.h)):

| Host part | What the game supplies |
| --- | --- |
| `game`, `modes` | its id (`nhl20`) and its Online Versus challenge modes |
| `post` | how one request reaches the CrossCrease ID service (usually through the game's own CrossCrease server, which knows the signed-in player) |
| `where` | where the player is in the game right now, read from the game (optional) |
| `into_online_versus` | takes the player into Online Versus after a challenge is accepted (optional; without it the panel tells the player where to go) |
| `capture_changed` | the panel opened or closed: drop held game input (optional) |
| `https_post` | HTTPS to the ID service, for Join CrossCreaseNet (optional on Windows, where the panel uses WinHTTP) |

The game calls `ProcessInput` and `Tick` from its event loop, and `AddFonts`, `FeedInput` and
`Draw` from its ImGui frame. The request protocol is the CrossCrease ID service's player protocol
(`state`, `send`, `search`, `request`, `respond`, `cancel_request`, `remove`, `block`,
`challenge`, `challenge_respond`, `challenge_cancel`, `look`, `look_stop`, `answer`).

The game server must also accept `link` (`ticket`), answering a state request for a game account
with no CrossCrease ID with `"notLinked": true` and `"account"` (that game account, which the ticket is
made for) (404 when it has no friends of its own, or 200 with
them, as NHL 27 does).

## Looking for a match

Under **Looking for a match** in the friends list a player posts that they want to play Online
Versus now (**Look for a match**; with more than one mode: any mode or one mode only) and sees the
posts of this game's other CrossCreaseNet players. A post also made in the CrossCrease launcher
shows here too. **Play** on a post asks that player to play (`answer`); the poster gets the answer
like a challenge ("wants to play", with Accept and Decline), also from players who are not friends.
After Accept it is an ordinary accepted challenge: the game server pairs the two in Online Versus.
Posts from another version of the game show "Other version" without Play. A new post shows a notice
("is looking for a match", with **I'll play** and **Not now**), at most once per player every 30
minutes, and not during a match. The panel renews the player's own post while the game runs; the
ID service ends a post after a match starts, after **Stop**, or when its player has been offline
for two minutes. Only posts of the panel's own game are shown, because only they can be answered
from it. The game server passes `look`, `look_stop` and `answer` to the ID service like the other
requests (NHL 27's server answers 409 for an account without a CrossCrease ID).

## Join CrossCreaseNet

A player whose game account has no CrossCrease ID sees "Join CrossCreaseNet" at the top of the
panel (and once per game start a notice: "Press F3"). **Join** takes one click: a CrossCrease
name (the game name is suggested), no password; this PC then holds the ID. **Sign in** takes a
one-time **sign-in code** made on a PC that is signed in (works once, for 10 minutes), or name and
password for an ID that has one.

**Join with Discord / Sign in with Discord** (on both tabs) opens Discord in the web browser.
The panel keeps a random secret and sends only its SHA-256 to the ID service (`discord_start`),
then asks every 2 seconds (`discord_poll` with the secret) until Discord answered in the
browser: a Discord account already connected to an ID signs this PC in to it; a new one
chooses a CrossCrease name (the Discord name is suggested). Cancel ends the wait. The ID
service only reads the Discord user id and name (scope `identify`).

**Your ID** (the person icon in the header, with an amber dot while the ID has neither a
password nor Discord) makes sign-in codes for other PCs, connects or disconnects Discord
(`discord_connect`, `discord_disconnect`, signed) and adds or changes the password. It says
so while the ID has neither: the ID then lives only on the PCs signed in to it.

Names, passwords and codes go **only to the ID service, over HTTPS** (`register`, `signin`,
`signin_code`; `make_code` and `password` signed with the PC's secret), never
through the game server, whose connection may not be encrypted. The answer (the ID and this PC's
secret) goes into the ID file; the panel then gets a ticket from the ID service (signed with the
secret) and sends `link` with it to the game server, which links the signed-in game account. When
the ID file already holds an ID (created in the launcher or another game), the panel links on its
own, without asking anything.

## Players of the game

On top of the friends list, **NHL 27 players** (the game's name from `Host::game`) shows how many
of that game's CrossCreaseNet players are online now, how many are in the game, and how many there
are; it opens the player list under **Add friends** (with an empty search). The list shows who is
online now (in this game, another CrossCrease game or the CrossCrease launcher, with their name and
where they are), then every other player of the game by name, 50 at a time (**Show more**), each
with **VS** while they can be challenged, and **Add** (or **Accept** / **Cancel** for a request either way). Friends and blocked players are
left out. The panel asks the ID service directly (`players` with `game`, signed with the ID file;
every 10 seconds while the list is open, every 30 seconds for the count while the panel is open),
so game servers need nothing new; Add still goes through the game server (`request`). Without an
ID file on this PC the list asks the player to sign in under Your ID.

### The ID file

One file per user, shared by the CrossCrease launcher and every game:
`%APPDATA%\CrossCrease\crosscrease-id.json` on Windows, `$XDG_CONFIG_HOME/CrossCrease/crosscrease-id.json`
(or `~/.config/CrossCrease/...`) elsewhere:

```json
{"schema": 1, "id": "<32 hex>", "name": "<CrossCrease name>", "secret": "<64 hex, this PC only>"}
```

The secret signs this PC's requests; it is not the password and is never sent. Changing the
password signs every other PC out (adding a first one does not) (the ID service then answers 401, and the panel removes the file and
asks to sign in again). The ID service address is `https://net.crosscrease.com/v1`;
`CROSSCREASE_ID_URL` (only `http://127.0.0.1`, `http://localhost` or `http://[::1]`, for a local test service) and
`CROSSCREASE_ID_FILE` override address and file for tests.

**Never fork the panel per game.** A feature added here reaches every game; game-specific code
stays in the game's `Host`.

## License and attribution

GPL-2.0-or-later ([LICENSE](LICENSE)). First written for NHL 27 in
[Faceoff](https://github.com/MatusRiedl/nhl27-pc-faceoff) as part of CrossCrease's online play.
