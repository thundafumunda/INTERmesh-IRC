# INTERmesh-IRC (fork)

Device firmware is still **INTERmesh** — same name, logo, Metro UI and
"Built by Muse and Collin G." boot credit. Only the transport changed.

## Why this fork
Reticulum/RRC public rooms were mostly quiet or refused joins (stamps,
unregistered rooms, invite-only hubs), so this fork drops Reticulum from
the firmware build and chats over plain internet protocols instead:

- **IRC** — Libera.Chat, TLS 6697 (plain 6667 fallback), nick `KF0TQR`
  default, optional SASL, presets + searchable channel list on SD
  (`/INTERmesh/irc_channels.json`, 89 curated ham/tech/general channels,
  user-editable), tap-to-join, DM sub-chats (tap a nick), mention
  highlight + sound/flash, per-conversation unread badges, SD scrollback.
- **APRS-IS** — `rotate.aprs2.net:14580`, `KF0TQR-7` default, computed
  passcode, ANSRVR groups (HOTG/SOTA/POTA) one-tap, DM to callsign,
  ACK/retry, 67-char counter, **no position beacon by default**
  (opt-in toggle in Setup).

Both connect lazily only when their app is opened (memory-safe), work
over a phone hotspot anywhere, and use the Windows Phone Metro UI:
home tiles (IRC / unread / clock / weather / APRS), app drawer,
four-square home icon, trackball focus everywhere.

## What was removed from the build (not from the repo)
- `src/reticulum_transport.cpp` excluded via `build_src_filter`
- Ratspeak protocol static lib + NimBLE BLE removed from `platformio.ini`
- `src/net_stub.cpp` provides Wi-Fi/scan/portal/NTP/weather behind the
  old transport API
- Reticulum code stays in the repo untouched for reference/merge-back

## Build
PlatformIO env `tdeck-plus`, LilyGO T-Deck Plus, Launcher-compatible
`INTERmesh-TDeckPlus-Launcher.bin` in `dist/`.

## Status
Local branch `INTERmesh-IRC`, ready to push pending approval.
Original: https://github.com/thundafumunda/INTERmesh-TDeck
