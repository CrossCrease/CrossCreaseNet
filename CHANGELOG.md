# Changelog

Changes to the CrossCrease friends panel. Semantic versioning; the version is in `VERSION`.

## Unreleased

- Show separate host and guest guidance and offer Accept & search for reserved custom matches.

- Group game invites in one menu and show Custom Match when both players support it, friends or not.

- Invite players who are not friends to a dressing room or private game: Invite shows in the player list, the search and
  Messages for the players the game server lists in `invitePlayers`, and the game's own picker lists them after the friends.

- Invite players who are not friends: VS shows on every online player in the same game and version, in the player list,
  the search, Messages and an open chat, with the same modes as for friends (right-click works there too). A 2v2 captain
  can pick a teammate who is not a friend. An invite from a player who is not a friend says so and has Block next to
  Accept and Decline. Your ID has the setting "Players who are not my friends can invite me" (on by default). Search
  results show where each player is. Needs the ID service's `canInvite`, `peerFriend` and `invite_settings`; with an
  older service invites stay between friends.

- Show the session name for game invitations in the panel and native picker.

- Offer Invite on eligible friends in a dressing room and share that list with the game’s invitation picker.

- Add teammate invitations, readiness counts and cancellation notices to four-player challenges in supported games.

- Add optional team invites in the existing challenge menu and show the selected game's search instructions after acceptance.

- Fixed: ticking "Players who are not my friends can message me", "Make a sign-in code" or "Disconnect Discord"
  closed the game. The click marked the button busy halfway through drawing it, so the panel ended a greyed-out
  block it had not begun, and the overlay stopped the game.

## 0.2.0 (2026-12-14)

- Chat with players who are not friends: click a player in the player list to write to them; chats with players who
  are not friends show under Messages in the friends list (unread count, last message, notices like friends'
  messages; right-click: Message, Add friend, Block). Your ID has the setting "Players who are not my friends can
  message me" (on by default; saved straight on the ID service with this PC's ID, otherwise through the game server).
  A player who takes messages from friends only: the chat says so and has no message field. Needs the ID service's
  `chat_settings`, `others` and `peerCanSend`; with an older service chat stays friends only.
- Looking for a match (Online Versus): a section in the friends list with Look for a match (any mode or one mode),
  your own post with Stop, and this game's posts with Play; answers arrive as "wants to play" with Accept and
  Decline; a notice with I'll play / Not now for new posts (not during a match, once per player per 30 minutes);
  your post is renewed while the game runs. Needs the ID service's `look`, `look_stop` and `answer`.
- Player list: "NHL 27 players" on top of the friends list shows how many of the game's CrossCreaseNet players are online
  and opens the list of every player of the game (online now first, with game and place, then everyone by name, 50 at a
  time), each with Add. Straight from the ID service (`players` with `game`). Friends in the CrossCrease launcher now show
  "In the launcher" instead of "Online".
- Your ID: the view's text and buttons no longer run under its scrollbar.
- The Join CrossCreaseNet card and its notice say that joining lets you chat with friends across every CrossCrease NHL game (NHL 17, NHL 20, NHL 27).

- Every signed request to the ID service carries a random `rid`, so the service can refuse a copied (replayed) request.

- CrossCreaseNet: the name hint says a CrossCrease name starts with a letter (the service already required it).

- Sign-in buttons redesigned: Join CrossCreaseNet and Sign in carry the CrossCrease CC mark, the Discord buttons
  Discord's logo on blurple; drawn as vectors (sharp at every scale), all the same height.
- The CrossCrease ID service address is now `https://net.crosscrease.com/v1` (was `id.crosscrease.com`, never live).
- Join with Discord / Sign in with Discord (browser), with a name choice for new players; Connect and Disconnect
  Discord under Your ID. A 503 from the game server (ID service briefly away) is asked again after 6 s, not 60 s.
- One-click Join (a name, no password); Sign in with a one-time code from another PC, or name and password;
  Your ID (person icon) makes sign-in codes and adds or changes the password, with a reminder while there is none.
- Security review fixes: tickets name this game's account (from the server's `notLinked` answer) so a
  copied ticket cannot link anyone else; the ID file is removed only on a real sign-out (`signedOut`), and a
  wrong PC clock shows a message instead; `CROSSCREASE_ID_URL` accepts only a local test address; the ID
  file is written under a unique temporary name (and readable by the user only on Linux); typed passwords
  are wiped from the panel's copies and ImGui's edit buffer after sending.
- "Join CrossCreaseNet": a player without a CrossCrease ID creates one (name and password) or
  signs in right in the panel, in every game. Name and password go only to the ID service over
  HTTPS; the PC keeps its ID in one file shared with the launcher and every game, and each game
  links itself to it without asking again.
- The repository is now `CrossCrease/CrossCreaseNet` (was `friends-panel`); games keep the
  submodule path `externals/friends-panel`.
- The NHL 27 friends panel (Faceoff, `src/libs/crosscreaseSocial.cpp`) as a shared panel for every
  CrossCrease game: unchanged look and features (friends, requests, search, private chat, match and
  party chat, Online Versus challenges, notices), with the NHL 27 parts moved behind a `Host`
  (how requests reach the service, the game's challenge modes, walking into Online Versus,
  game input while the panel is open).
- Friends show the game they are running, their name there when it differs, and where they are in
  it (for example Be A Pro, or an Online Versus match with the score, period and clock), from the
  game's `Host::where`.
- Challenges only to friends in the same game and version.
- Sharp text: text sizes and positions in whole pixels, a little more ink for thin strokes, never
  smaller than the designed sizes (scale at least 1.0); the README tells games to put their ImGui
  font atlas on FreeType with light hinting. Mouse positions follow the game's ImGui space at
  Windows display scaling above 100 %.
- The service's own reason is shown when friends are not available.
