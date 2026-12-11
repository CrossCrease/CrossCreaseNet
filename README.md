# CrossCrease friends panel

One in-game friends panel for every [CrossCrease](https://github.com/CrossCrease) game: NHL 17,
NHL 20, NHL 27 and every game after them use this same panel, with the same look and features.

Repository: [CrossCrease/CrossCreaseNet](https://github.com/CrossCrease/CrossCreaseNet) (named
`friends-panel` until 2026-12-11; games still check it out at `externals/friends-panel`).

- Friends, with the game each one is running (NHL 17, NHL 20, NHL 27), the name they use there and
  where they are in it: main menu, Be A Pro, or an Online Versus match with the current score.
- Friend requests and player search (by CrossCrease name or by a name used in any game).
- Private chat, and the chat of the current match or party.
- Online Versus challenges between friends in the same game and version.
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

The game calls `ProcessInput` and `Tick` from its event loop, and `AddFonts`, `FeedInput` and
`Draw` from its ImGui frame. The request protocol is the CrossCrease ID service's player protocol
(`state`, `send`, `search`, `request`, `respond`, `cancel_request`, `remove`, `block`,
`challenge`, `challenge_respond`, `challenge_cancel`).

**Never fork the panel per game.** A feature added here reaches every game; game-specific code
stays in the game's `Host`.

## License and attribution

GPL-2.0-or-later ([LICENSE](LICENSE)). First written for NHL 27 in
[Faceoff](https://github.com/MatusRiedl/nhl27-pc-faceoff) as part of CrossCrease's online play.
