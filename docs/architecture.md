# Architecture and Firmware Design

This project is PlatformIO/Arduino firmware for an **ESP32-S3-N16R8** (16 MB flash / 8 MB octal PSRAM) that bridges Telegram to a single target PC.

It uses two separate network links:

- **WiFi** — Telegram Bot API polling and NTP time sync only.
- **W5500 SPI Ethernet** — cabled directly to the PC's wired NIC (`192.168.250.1` on the ESP32, `192.168.250.2` on the PC). Carries *all* PC traffic: the Wake-on-LAN magic packet, the fallback TCP-probe `/status`, and the authenticated `/status` and `/shutdown` requests to [`pc-remote-wakeup-agent`](../agent/linux/README.md). Nothing depends on the PC's WiFi IP or the local router.

Without `pc-remote-wakeup-agent` (`TARGET.agentPort = 0`), `/status` falls back to a plain TCP `connect()` probe and `/shutdown` is disabled.

## Repository Components

The firmware is a single translation unit plus configuration headers:

- [`include/secrets.h.example`](../include/secrets.h.example) → copy to `include/secrets.h` (gitignored) — WiFi credentials, `BOT_TOKEN`, `ALLOWED_CHAT_IDS` (`int64_t` allowlist), the single `TARGET` (`WolTarget{name, mac, ip, statusPort, agentPort}` where `mac` and `ip` belong to the PC's *wired* NIC inside `ETH_LOCAL_IP`'s subnet and `agentPort` is `0` if unused), and `AGENT_SHARED_SECRET` (must match `/etc/pc-remote-wakeup-agent/secret` on the PC when `agentPort != 0`).
- [`include/config.h`](../include/config.h) — non-secret tunables: Telegram poll interval, WOL UDP port, W5500 SPI and reset pins (`ETH_SPI_*`, `ETH_RST_PIN`), W5500 MAC / static IP / subnet / link-wait timeout (`ETH_LINK_WAIT_MS`) / WOL broadcast IP, connection self-healing timeouts, agent query & shutdown confirmation timeouts, and optional LED pins (`ENABLE_STATUS_LED`, off by default because pin assignment is board-specific).
- [`include/telegram_ca_cert.h`](../include/telegram_ca_cert.h) — Telegram's pinned root CA, loaded via `securedClient.setCACert()` in `setup()` instead of disabling TLS verification. If Telegram rotates CAs and TLS handshakes start failing, re-fetch the chain (`openssl s_client -connect api.telegram.org:443 -servername api.telegram.org -showcerts`) and update the constant.
- [`src/main.cpp`](../src/main.cpp) — all firmware logic in one file (details below).
- [`agent/linux/`](../agent/linux/) — companion Linux systemd service for authenticated `/status` health reports and `/shutdown` (see [protocol.md](protocol.md) and [`agent/linux/README.md`](../agent/linux/README.md)).

## Firmware Flow (`src/main.cpp`)

### Boot (`setup()`)

1. Prints `esp_reset_reason()` to serial so power-on, software, watchdog, panic, and brownout resets can be distinguished.
2. Initializes the 60 s task watchdog (`esp_task_wdt_init(LOOP_WATCHDOG_TIMEOUT_S, true)`).
3. Connects to WiFi (`connectWiFi()`, bounded by `WIFI_CONNECT_ATTEMPTS` × `WIFI_CONNECT_TIMEOUT_MS`, rebooting on failure).
4. Syncs clock via NTP (`syncTime()`). Required for the timestamped agent protocol (`clockSynced()` checks `time(nullptr) >= 1700000000`); WOL and plain TCP-probe `/status` still work if NTP fails.
5. Pins `TELEGRAM_ROOT_CA`, lowers TLS handshake timeout (`TELEGRAM_TLS_HANDSHAKE_TIMEOUT_S = 20` s so it fits comfortably under the 60 s watchdog), and raises `bot.maxMessageLength` to `TELEGRAM_MAX_MESSAGE_LEN` (8192) because callback-query updates embed the entire original message and truncation wedges polling (unparsed updates are never acknowledged).
6. Calls `setupEthernet()` to bring up the W5500 over SPI. A missing W5500 is logged and leaves `ethReady = false` rather than halting the device — the Telegram bot stays online and PC commands report the condition.
7. Calls `bot.setMyCommands()` unconditionally on every boot to register Telegram's `/` command-suggestion menu so server-side state cannot drift from `handleCommand()`.

### Main Loop & Connection Self-Healing (`loop()`, `checkTelegramHealth()`)

- If WiFi drops, `loop()` waits `WIFI_CONNECT_TIMEOUT_MS` for the WiFi stack's auto-reconnect before calling `connectWiFi()` (which reboots after `WIFI_CONNECT_ATTEMPTS`) and `securedClient.stop()`.
- Polls `bot.getUpdates()` every `TELEGRAM_POLL_INTERVAL_MS`.
- `UniversalTelegramBot` keeps a persistent TLS socket and only reconnects when `connected()` is `false`, which a silently dropped (half-open) socket never reports; meanwhile `getUpdates()` returns `0` for both "no new messages" and "request failed". `checkTelegramHealth()` mitigates this by periodically probing `bot.getMe()` (`TELEGRAM_HEALTH_CHECK_MS` when healthy, `TELEGRAM_RETRY_CHECK_MS` when failing), calling `securedClient.stop()` on failure to force a fresh TLS handshake, and rebooting with `ESP.restart()` if Telegram stays unreachable past `TELEGRAM_MAX_FAIL_MS`.

### W5500 Ethernet & WIZnet Driver (`setupEthernet()`, `ensureEthernet()`)

- Uses **WIZnet's `arduino-libraries/Ethernet`** (`EthernetUDP` / `EthernetClient`), **not** Arduino-ESP32's built-in `ETH.h`. Arduino-ESP32 2.x (the pinned core) has no W5500 support in `ETH.h`, and upgrading to core 3.x would change the platform and `esp_task_wdt_init()` API. More importantly, the WIZnet library drives the W5500's hardware TCP/IP stack over SPI without registering an lwIP `netif`, so WiFi remains the sole default route for `WiFiClientSecure` and NTP while PC traffic explicitly uses `EthernetUDP`/`EthernetClient`.
- Uses static IP configuration only (`ETH_LOCAL_IP`, `ETH_SUBNET`) because there is no DHCP server on the point-to-point cable.
- `setupEthernet()` waits up to `ETH_LINK_WAIT_MS` (4000 ms) after reset for PHY auto-negotiation so commands don't observe a spurious link-down.
- `ensureEthernet()` reads back `Ethernet.localIP()` over SPI before PC actions to catch a W5500 that lost configuration mid-run (e.g., brownout or loose wire) or was absent at boot and later connected, re-initializing when needed.

### Telegram Auth, Commands & Inline Keyboards

- **`handleNewMessages()`**: ignores updates other than `"message"` and `"callback_query"`, parses `chat_id` and `from_id` as `int64_t` (Telegram IDs can exceed 32 bits), and restricts control to direct 1:1 private chats (`chatIdNum > 0 && chatIdNum == fromIdNum && isAuthorized(fromIdNum)`). Unauthorized private messages receive a rate-limited reply (`UNAUTH_REPLY_COOLDOWN_MS`) showing their own chat ID so new users can discover their ID without enabling spam floods. Callback queries are always acknowledged with `bot.answerCallbackQuery()` so the client button doesn't spin indefinitely.
- **`handleCommand()`**: trims input, ignores arguments after the command (single target), strips any `@BotName` suffix from group chats, clears any pending shutdown confirmation for commands other than `/shutdown` and `/shutdown_confirm`, and dispatches `/start`, `/help`, `/whoami`, `/wake`, `/status`, `/shutdown`, and `/shutdown_confirm`.
  - `/shutdown_confirm` is a top-level command with an underscore rather than `/shutdown confirm` or `/shutdown-confirm` because Telegram's `BotCommand.command` requires `^[a-z0-9_]{1,32}$` (no spaces or hyphens) and mobile "smart punctuation" can replace `-` with a Unicode dash that breaks exact matching.
- **`handleCallback()`**: handles inline button taps (`w` wake, `s` status, `d` shutdown prompt, `c` confirm shutdown, `x` cancel shutdown; documented above `addButton()`).

### PC Actions & Shutdown Confirmation

- **`sendMagicPacket()` / `doWake()`**: sends a 102-byte WOL magic packet over `EthernetUDP` to `ETH_WOL_BROADCAST_IP:WOL_UDP_PORT` (255.255.255.255:9). Returns specific failure strings if the W5500 isn't ready, link is down (`ERR_LINK_DOWN`), or UDP send fails.
- **`checkOnline()`**: fallback `/status` when `TARGET.agentPort == 0`. Performs a TCP `connect()` to `target.ip:target.statusPort` via `EthernetClient` (Arduino-ESP32 has no raw ICMP ping by default, so this is a heuristic).
- **`sendAgentCommand()` / `queryHealth()` / `sendShutdownCommand()`**: builds `"<CMD>|<unix_ts>|<nonce>|<hex_hmac>\n"` signed via `mbedtls` (`hmacSha256Hex()`), sends over `EthernetClient` to `target.ip:target.agentPort`, and parses either JSON health data (`formatHealthMessage()`) or `OK` / `FAIL` / `PENDING` shutdown responses.
- **`PendingShutdown`**: fixed 8-slot per-chat confirmation state (`setPendingShutdown()`, `findPendingShutdown()`, `clearPendingShutdown()`) armed by `/shutdown` for `SHUTDOWN_CONFIRM_TIMEOUT_MS` (30 s).

---

## Firmware Invariants & Review Checklist

Keep these constraints intact whenever modifying `src/`, `include/`, or `platformio.ini`:

1. **C++11 only (`-std=gnu++11`)**: fixed by the ESP32 Arduino core 2.0.17 toolchain and not overridable per project.
   - A struct with in-class default member initializers is *not* a C++11 aggregate — never use multi-argument brace-init (`Foo{a, b, c}`) on it; assign fields instead (see `PendingShutdown`).
   - Avoid C++14+ features (`auto` return deduction, generic lambdas, `std::make_unique`, digit separators, `if constexpr`, structured bindings).
2. **60 s task watchdog (`LOOP_WATCHDOG_TIMEOUT_S`)**: every blocking or waiting loop must be bounded and call `esp_task_wdt_reset()`, and single network timeouts must stay ≤ 20 s.
3. **Command synchronization in 3 places**: any added, renamed, or removed command must be updated in:
   - the `bot.setMyCommands()` JSON string in `setup()` (must be valid JSON after unescaping; command names must match `^[a-z0-9_]{1,32}$`),
   - the `handleCommand()` dispatch, and
   - the `/help` text.
4. **Inline buttons**: keep `callback_data` ≤ 64 bytes; keep keyboard builders (`actionKeyboard()`, `shutdownConfirmKeyboard()`), `handleCallback()`, and the format comment above `addButton()` in sync.
5. **Network traffic split**:
   - Telegram and NTP use WiFi only (`WiFiClientSecure`, `configTime()`).
   - PC communication uses W5500 only (`EthernetUDP` / `EthernetClient`, checking `ensureEthernet()` / `ethReady`).
   - Do not switch to `ETH.h` or aim `WiFiClient`/`WiFiUDP` at `TARGET`.
6. **Wraparound-safe `millis()` math**: always use unsigned subtraction (`millis() - start < X`) or signed difference (`(long)(millis() - deadline) > 0`), never `millis() > deadline` (safe across the ~49.7-day rollover).
7. **Authorization & shutdown confirmation**: every PC-affecting path (commands and callbacks) must pass `isAuthorized()`. `/shutdown` only arms confirmation; only a non-expired `/shutdown_confirm` or Confirm button triggers `sendShutdownCommand()`, and any other command clears pending confirmation.
8. **Pinned toolchain**: `platformio.ini` pins exact versions (no `^` or `~`). If you bump the platform or libraries, rebuild both locally and the Docker image (`docker compose build`).
9. **Secrets hygiene**: never print `BOT_TOKEN`, `WIFI_PASSWORD`, or `AGENT_SHARED_SECRET` to `Serial`, send them to Telegram, or commit `include/secrets.h` on `master`.
