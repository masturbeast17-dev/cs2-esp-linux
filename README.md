# cs2-esp-linux

External ESP overlay for Counter-Strike 2 on Linux: no injection, no game files
patched. A separate process reads the game's memory through `/proc/<pid>/mem`,
projects entity origins with the game's view matrix, and paints boxes into a
click-through X11 overlay window.

## How it works

- `libclient.so` base is resolved from `/proc/<pid>/maps`; globals are read from
  that base with the offsets in `offsets.hpp`.
- The entity list is walked (4 chunks × 512 slots) and pawns with `0 < hp <= 100`
  and team `2`/`3` are kept; the local team comes from `dwLocalPlayerController`
  so it also works while spectating.
- Origins are projected through `dwViewMatrix` (world to screen), and a box plus
  a health bar is drawn for each visible enemy.
- The overlay is a 32-bit ARGB override-redirect window with an empty input
  shape, so it is click-through. It is unmapped while the game window is not
  focused, so it never hangs over another workspace.
- Entity enumeration runs at ~30 Hz; between walks only origins are re-read, so
  the 250 Hz draw loop costs ~20 reads per frame.

## Requirements

- Native Linux CS2 from Steam (tested: Arch/CachyOS, X11, game build 10955).
- X11 session **with a running compositor** (`picom`, KWin, Mutter, …). Without
  one there is no 32-bit ARGB visual and the tool exits with
  `no 32-bit ARGB visual`. Native Wayland is not supported.
- Runs as the same user as the game, with ptrace allowed:
  `sudo sysctl -w kernel.yama.ptrace_scope=0` (this resets on reboot).
- `libx11` and `libxext` development headers.
- CS2 in **borderless windowed** mode. Exclusive fullscreen normally hides any
  overlay.

## Build and run

```sh
make
./cs2esp --selftest   # page-safe reads + world-to-screen math, no game needed
./cs2esp
```

Environment variables:

| Variable     | Meaning                                          |
| ------------ | ------------------------------------------------ |
| `ESP_PROC`   | process name to attach to, default `cs2`         |
| `ESP_MODULE` | module the offsets apply to, default `libclient.so` |
| `ESP_DEBUG`  | if set, prints player/drawn counts twice a second |

## Updating offsets

Offsets change with every game update. With the game running:

```sh
git clone --branch linux https://github.com/a2x/cs2-dumper
cd cs2-dumper && cargo build --release
./target/release/cs2-dumper -o dump     # the main branch has no native Linux connector
```

From `dump/offsets.json` take `libclient.so` → `dwEntityList`,
`dwLocalPlayerController`, `dwViewMatrix`. From `dump/libclient_so.json` take
`C_BaseEntity` → `m_iHealth`, `m_iTeamNum`, `m_pGameSceneNode` and
`CGameSceneNode` → `m_vecAbsOrigin`. Put them into `offsets.hpp`.

The dumper does not emit the entity list layout; it was measured as:

```
list + 0x10          array of chunk pointers (4 chunks used)
chunk + 0x70 * slot  identity block; qword at its start is the C_BaseEntity*
slot                 0..511, chunk = index >> 9
```

Player pawns sit around indices 260–310, so walking only the first chunk finds
nothing. After a game update, check that the walk still yields pawns with
`hp == 100` and `team 2/3`, and that their projected boxes land on players.

## Limitations

- Reading another process's memory is detectable in principle; there is no
  anti-cheat bypass here and nothing is hidden. This is a cheat: use it on an
  account you can afford to lose.
- Linux/X11 only. No Windows offsets, no smoothing or prediction.
- The overlay shows only while the game window is viewable and holds keyboard
  focus.

## License

MIT, see [LICENSE](LICENSE).
