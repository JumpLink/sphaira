# Bench channel

A remote command channel for this fork of Sphaira. A host PC on the LAN can drive Sphaira without touching the console: list titles, start an NSP export over USB, toggle MTP, open the USB install screen, reboot to the payload.

It is a fork feature and not meant for upstream as is.

## Enable

1. Build with the `Bench` preset: `./tools/bench/build.sh Bench` (sets `ENABLE_BENCH=ON`). Without it the binary behaves like upstream.
2. Put a key in `/config/sphaira/bench.key` on the SD card: exactly 64 hex chars (32 bytes), one trailing newline allowed.

Without a valid key file nothing listens and one line is logged. Delete the file to disable the channel (takes effect on the next Sphaira start).

## Protocol

TCP port 6100, all interfaces, one client at a time (a second connection gets `ERR {"error":"busy"}\n` and is closed). ASCII lines ending in `\n`; a line longer than 4096 bytes closes the connection. Idle timeout 300 s.

- On connect the server sends `SPHAIRA-BENCH 1 <nonce>\n`, nonce = 32 lowercase hex chars from 16 random bytes.
- Client sends `AUTH <mac>\n`, mac = lowercase hex HMAC-SHA256, key = the 32 key bytes, message = the 32 ASCII chars of the nonce. Wrong: `ERR {"error":"auth"}\n`, 1 s sleep, close. Right: `OK {}\n`. Any command before AUTH gives the auth error and closes.
- After auth: request `<CMD> [args]\n` (command case-insensitive, args separated by single spaces), response exactly one line: `OK <json object>\n` or `ERR <json object with "error": string and, if a libnx Result is involved, "result": number>\n`.

Commands:

| Command | Response |
|---|---|
| `PING` | `OK {"bench":1,"version":"<version>"}` |
| `STATUS` | `OK {"bench":1,"version":…,"application_mode":bool,"mtp":bool,"busy":bool}` |
| `TITLES` | `OK {"titles":[{"id":"<id16>","name":"…"}, …]}` |
| `EXPORT <id16> <what>` | `what` = `all\|application\|patch\|addon\|datapatch`; NSP to the USB location without the picker. `OK {"started":true,"files":N}`; errors `not_application_mode`, `busy`, `unknown_title`, `nothing_to_export` |
| `INSTALL usb` | opens the USB install screen. `OK {"started":true}`; error `busy` |
| `MTP on\|off` | `OK {"mtp":bool}` |
| `REBOOT payload` | `OK {}`, then the console reboots into `atmosphere/reboot_payload.bin` |
| `QUIT` | `OK {}` and close |

Unknown command: `ERR {"error":"unknown_command"}`. Wrong args: `ERR {"error":"bad_args"}`. Work that touches the UI runs on the main thread; if it does not answer within 10 s the reply is `ERR {"error":"timeout"}`.

## Security

- LAN only, no TLS. Traffic, including titles and results, is readable on the network.
- The key is the only gate. The nonce is fresh per connection, so a captured AUTH cannot be replayed, but anyone with the key controls the console (including reboot).
- Delete `/config/sphaira/bench.key` to disable.
