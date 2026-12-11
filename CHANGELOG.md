# Changelog

Changes to the CrossCrease friends panel. Semantic versioning; the version is in `VERSION`.

## Unreleased

- The NHL 27 friends panel (Faceoff, `src/libs/crosscreaseSocial.cpp`) as a shared panel for every
  CrossCrease game: unchanged look and features (friends, requests, search, private chat, match and
  party chat, Online Versus challenges, notices), with the NHL 27 parts moved behind a `Host`
  (how requests reach the service, the game's challenge modes, walking into Online Versus,
  game input while the panel is open).
- Friends show the game they are running, their name there when it differs, and where they are in
  it (for example Be A Pro, or an Online Versus match with the score, period and clock), from the
  game's `Host::where`.
- Challenges only to friends in the same game and version.
