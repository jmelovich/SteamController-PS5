# Raw controller feed (private fork)

The payload streams the Steam Controller's decoded reports to one cooperating title over IPv4 loopback, so the
title can do its own Steam Input-style mapping. Playden's Wine titles (`FAKE78*`) use it, through prospero-win's
`native/pw_sc_feed.c`. Code: `payload/sc2_feed.c`, test: `tests/test_sc2_feed.c`.

## Who owns the controller

The title **owns** the controller while all of these hold:

- a client is connected and sent `HELLO`
- its last `FOCUS` was `1`
- it sent a line within the last second (`PING` every 250 ms)
- the PS5's running big app is the title it named (first 9 characters, any case)
- PS has not been pressed since its last `FOCUS 1`

While the title owns it, the virtual DualSense is **neutral**: Create, the touchpad and everything else stay away from
the system. The payload's own binding engine, menu and 5-second `...` pause are skipped, and its game hooks stay off
for `FAKE78*` titles.

**PS always reaches the system.** Pressing it releases the controller at once, and that same report takes the normal
path, so the PS5's menu opens. The title reports `FOCUS 0` while a system menu covers it and `FOCUS 1` when the menu
closes. That `FOCUS 1` gives it the controller back. If the client closes, crashes or goes silent, the controller is
released within a second.

## Wire format

TCP `127.0.0.1:8091`. Peers outside 127/8 are refused, and a newer client replaces an older one.

Client to payload, ASCII lines ending in `\n`:

| Line | Meaning |
| --- | --- |
| `HELLO 1 <TITLEID>` | must come first; protocol version 1; title id `[A-Za-z0-9_]{1,16}` |
| `FOCUS 0` / `FOCUS 1` | the title lost or gained focus; `FOCUS 1` also clears the PS release |
| `PING` | keep-alive |

Anything else closes the connection.

Payload to client: `OK 1 64\n` after `HELLO`, then one 64-byte little-endian frame per controller report (roughly
250 to 1000 per second). A frame that cannot be sent without blocking is dropped. If a frame is cut short, the
client skips bytes until it finds the magic again.

| Offset | Type | Field |
| --- | --- | --- |
| 0 | u32 | magic `"SCF1"` (0x31464353) |
| 4 | u32 | sequence |
| 8 | u32 | payload monotonic time, ms |
| 12 | u32 | controls, bit = `enum steam_control` (A B X Y LB RB LT RT L3 R3 Up Down Left Right View Menu Steam QAM L4 L5 R4 R5 LPadClick RPadClick) |
| 16 | i16 ×2 | left, right trigger (raw) |
| 20 | i16 ×4 | left x, y, right x, y |
| 28 | i16 ×4 | left pad x, y, right pad x, y |
| 36 | u16 ×2 | left, right pad pressure |
| 40 | u8 | flags: 1 = title owns the controller, 2 = link up, 4 = IMU present |
| 41 | u8 | touch: 1 left pad, 2 right pad, 4 left stick, 8 right stick, 16 left grip, 32 right grip |
| 42 | u16 | reserved |
| 44 | u32 | IMU timestamp |
| 48 | i16 ×3 | accelerometer |
| 54 | i16 ×3 | gyro |
| 60 | u32 | reserved |
