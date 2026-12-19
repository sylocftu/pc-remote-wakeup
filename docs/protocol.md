# Companion Agent Wire Protocol & Rules

The Linux companion service (`pc-remote-wakeup-agent`, in [`agent/linux/`](../agent/linux/)) enables authenticated health checks (`/status`) and remote shutdown (`/shutdown`) over the direct W5500 Ethernet cable. For installation and trust-model setup, see [`agent/linux/README.md`](../agent/linux/README.md).

## Wire Protocol Contract

The protocol is shared in lockstep between [`src/main.cpp`](../src/main.cpp) (client) and [`agent/linux/agent.py`](../agent/linux/agent.py) (server).

### Transport & Framing

- **Transport**: TCP over the point-to-point W5500 cable (`192.168.250.1` → `192.168.250.2`, default port `7777` via `PC_REMOTE_WAKEUP_AGENT_PORT` and `TARGET.agentPort`).
- **Request**: single UTF-8/ASCII newline-terminated line (`\n`), up to 512 bytes on the server:
  ```text
  <CMD>|<unix_ts>|<nonce>|<hex_hmac>\n
  ```
- **Commands**: `STATUS` or `SHUTDOWN` (anything else is ignored).

### Authentication & Replay Protection

- **HMAC**: `HMAC-SHA256(shared_secret, "<CMD>|<unix_ts>|<nonce>")`, lowercase hex.
  - The server strips leading/trailing whitespace from `/etc/pc-remote-wakeup-agent/secret` (`load_secret()`); `AGENT_SHARED_SECRET` in `include/secrets.h` must match with no extra whitespace.
  - Server uses constant-time `hmac.compare_digest()`.
- **Timestamp**: UTC epoch seconds (`time(nullptr)` on the ESP32 via NTP).
  - Server enforces `|now - ts| <= CLOCK_SKEW_S` (`30` s).
  - Firmware checks `clockSynced()` (`time(nullptr) >= 1700000000`) before sending agent commands so pre-NTP requests report an unsynced clock rather than "unreachable".
- **Nonce**: 32 lowercase hex characters (128 bits) from `esp_random()` on the ESP32.
  - Server stores seen nonces under a threading lock (`_nonce_lock`) for `NONCE_TTL_S` (`CLOCK_SKEW_S * 2` = `60` s) to block replay attacks.
- **Auth failures**: server logs `rejected <CMD> from <ip>` and closes the socket **with no reply**. The firmware sees an empty response and reports the host as unreachable, preventing unauthenticated probing.

### Responses & Timeouts

- **`STATUS`** → one JSON line (`build_status()`), read by `formatHealthMessage()` in `src/main.cpp`:
  - `online` (`bool`)
  - `hostname` (`string`)
  - `uptime_s` (`int | null`)
  - `load1` (`float | null`)
  - `mem_pct` (`float | null`)
  - `disk_pct` (`float | null`)
  - `temp_c` (`float | null`)
  - `users` (`list[string]`)
  - `idle_min` (`float | null`)
  - Adding new keys is backwards-compatible; renaming or removing keys read by `formatHealthMessage()` breaks the bot. Firmware treats missing or `null` values gracefully.
- **`SHUTDOWN`** → one literal line (`do_shutdown()`), distinguished by `handleShutdownConfirm()` in `src/main.cpp`:
  - `OK`: `sudo -n /usr/sbin/shutdown -h now` exited `0`.
  - `FAIL`: failed to start or exited non-zero (e.g., broken sudoers rule).
  - `PENDING`: command still running after `SHUTDOWN_REPLY_WITHIN_S` (`4` s) — left running in the background so a slow shutdown isn't aborted.
  - *(empty / connection closed)*: host unreachable, auth failure, or systemd terminated the agent before the reply flushed.
- **Timing budget**: `SHUTDOWN_REPLY_WITHIN_S` (`4` s) and `who` timeout (`3` s in `read_session_activity()`) must stay strictly below the firmware's `AGENT_QUERY_TIMEOUT_MS` (`6000` ms in [`include/config.h`](../include/config.h)).

## Host Agent Implementation Rules

- **Python stdlib only**: `agent/linux/agent.py` runs from `/opt/pc-remote-wakeup-agent/` using system `python3` and must not introduce third-party dependencies.
- **systemd hardening restrictions**: do **not** add directives to [`agent/linux/pc-remote-wakeup-agent.service`](../agent/linux/pc-remote-wakeup-agent.service) that implicitly enable `NoNewPrivileges=yes` (`SystemCallFilter=`, `RestrictAddressFamilies=`, etc.) or drop capabilities (`CapabilityBoundingSet=`). Those break the `sudo -n /usr/sbin/shutdown -h now` privilege escalation silently. Filesystem isolation (`ProtectSystem=strict`, `ProtectHome=yes`, `PrivateTmp=yes`) is safe and remains enabled.
- **Network & firewall**: the agent binds `192.168.250.2:7777` by default (`PC_REMOTE_WAKEUP_AGENT_HOST` / `PC_REMOTE_WAKEUP_AGENT_PORT`, using `IP_FREEBIND` so boot succeeds before link-up) so it is not exposed on WiFi or LAN interfaces; host firewall rules (e.g., `ufw`) add defense-in-depth on the wired interface for `192.168.250.1`.
- **Not containerized by design**: the agent shuts down the host, reads host login/tty activity (`/dev/*` mtimes), and uses a narrow `sudoers` grant — keep it as a host systemd service.

## Protocol Sync Verification Checklist

Whenever modifying either `src/main.cpp` or `agent/linux/agent.py`, verify every item below across both sides:

| Item | Firmware Client (`src/main.cpp`, `include/config.h`) | Linux Agent (`agent/linux/agent.py`) |
|---|---|---|
| Framing | `sendAgentCommand()` sends `CMD\|ts\|nonce\|hmac\n` | `Handler.handle()` reads 1 line (≤ 512 B), splits on `\|` into 4 parts |
| Command names | `"STATUS"`, `"SHUTDOWN"` | `cmd in ("STATUS", "SHUTDOWN")` |
| HMAC | `hmacSha256Hex()` SHA-256 over `signedPart`, lowercase hex | `verify()` HMAC-SHA256 over `f"{cmd}\|{ts_raw}\|{nonce}"`, `compare_digest()` |
| Timestamp | `time(nullptr)` (UTC integer epoch), guarded by `clockSynced()` | `int(ts_raw)`, checked against `CLOCK_SKEW_S` (30 s) |
| Nonce | 32 hex chars (128 bits) via `esp_random()` | Replay cache protected by `_nonce_lock`, `NONCE_TTL_S = CLOCK_SKEW_S * 2` |
| `SHUTDOWN` replies | `handleShutdownConfirm()` handles `"OK"`, `"PENDING"`, `""`, else failure | `do_shutdown()` returns `OK`, `FAIL`, or `PENDING`; auth fail closes silently |
| `STATUS` JSON keys | `formatHealthMessage()` reads `uptime_s`, `load1`, `mem_pct`, `disk_pct`, `temp_c`, `users`, `idle_min` (null-safe) | `build_status()` emits JSON line with matching keys and types |
| Timeouts | `AGENT_QUERY_TIMEOUT_MS` (`6000` ms) | `SHUTDOWN_REPLY_WITHIN_S` (`4` s), `who` timeout (`3` s), `CONN_TIMEOUT_S` (`5` s) |
| Default port | `TARGET.agentPort` (`7777` in `secrets.h.example`) | `PC_REMOTE_WAKEUP_AGENT_PORT` (`7777`) |
