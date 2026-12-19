# esp32s3-wakepc

Wake a PC from Telegram, using an ESP32-S3-N16R8 (16MB flash / 8MB octal
PSRAM) module as the always-on bridge between Telegram and the PC.

The ESP32 has two network links:

- **WiFi** — Telegram and NTP only.
- **Ethernet** — a W5500 SPI module (HR911105A RJ45 jack) cabled straight
  into the PC's wired port. Everything to and from the PC goes over this
  private link: the Wake-on-LAN "magic packet", `/status` and `/shutdown`.
  Nothing depends on the PC's WiFi address or on your router.

On command from an authorized chat it sends the magic packet down the cable.
Once the PC has booted, `/status` does a quick TCP probe to
guess whether it's on — or, if the PC runs the companion
[`pc-remote-wakeup-agent`](agent/linux/README.md) (Linux), a real authenticated
health check, and `/shutdown` turns it off. The device controls exactly one
PC.

## Requirements

- ESP32-S3 board with 16MB flash / 8MB PSRAM (N16R8), e.g. a generic
  ESP32-S3-DevKitC-1-N16R8 or similar.
- [PlatformIO](https://platformio.org/) (VS Code extension or CLI).
- A W5500 Ethernet module (the common blue board with an HR911105A RJ45
  jack) and an ordinary Ethernet patch cable.
- A Telegram bot token from [@BotFather](https://t.me/BotFather).
- Target PC: see [PC setup](#pc-setup) below.

## Wiring (ESP32-S3 → W5500)

See [docs/wiring.md](docs/wiring.md) for board photos, 2×5 header orientation, an example perfboard build, and SPI troubleshooting.

| W5500 module pin      | ESP32-S3 pin | Notes |
|------------------------|--------------|-------|
| GND                    | GND          | |
| 3.3V                   | 3V3          | Module draws ~130–150 mA. If it has a 5V pin *and* an onboard regulator (a small 3-pin AMS1117), you may feed 5V instead — never both. |
| MISO / MI              | GPIO4        | |
| MOSI / MO              | GPIO5        | |
| SCS / CS / SS          | GPIO6        | |
| SCLK / SCK             | GPIO7        | |
| RST                    | GPIO15       | Optional; set `ETH_RST_PIN -1` in `config.h` if not wired |
| INT                    | —            | Not used |

The pins are set in `include/config.h` (`ETH_SPI_*`, `ETH_RST_PIN`); any
free GPIO works, but on the N16R8 avoid 26–32 (flash), 33–37 (octal PSRAM),
19/20 (USB) and the strapping pins 0/3/45/46. Keep the jumper wires short
(under ~15 cm) — long Dupont leads are the usual cause of "no W5500
detected".

Plug a normal patch cable from the W5500's jack into the PC's wired port.
Virtually every PC NIC does auto-MDIX, so no crossover cable is needed; if
the link LEDs never light, try one anyway. The W5500 uses a static IP
(`192.168.250.1/24` by default, `ETH_LOCAL_IP`); the PC's wired port gets
another static IP on the same subnet (`192.168.250.2`, `TARGET.ip`) — see
PC setup. The magic packet goes to `255.255.255.255:9`, so it reaches the
PC while it's off and has no IP.

## PC setup

- **BIOS/UEFI**: enable Wake-on-LAN / "Power On by PCI-E" for the onboard
  NIC, and disable ErP / "Deep Sleep" — otherwise the NIC loses standby
  power when the PC is off. With the PC off, the jack's link LED should
  stay lit; that's the quickest check before trying `/wake`.
- **Linux**: enable magic-packet wake on the wired interface and make it
  persistent, e.g. with NetworkManager:
  ```
  nmcli connection modify "Wired connection 1" 802-3-ethernet.wake-on-lan magic
  ```
  (or `ethtool -s <iface> wol g` from a udev rule / systemd unit). There's
  no DHCP server on the cable, so give the wired port a static IP on the
  link's subnet, and make sure it never becomes the default route:
  ```
  sudo nmcli connection modify "Wired connection 1" \
      ipv4.method manual ipv4.addresses 192.168.250.2/24 ipv4.never-default yes \
      ipv6.method disabled 802-3-ethernet.wake-on-lan magic
  sudo nmcli connection up "Wired connection 1"
  ```
  The PC keeps using WiFi for its own internet. If `ufw` is on, allow the
  agent port from the ESP32:
  `sudo ufw allow in on <iface> from 192.168.250.1 to any port 7777 proto tcp`.
- **Windows**: Device Manager → wired network adapter → Power Management →
  "Allow this device to wake the computer" + "Only allow a magic packet to
  wake the computer"; on the Advanced tab enable "Wake on Magic Packet".

## Setup

1. Copy the secrets template and fill it in:
   ```
   cp include/secrets.h.example include/secrets.h
   ```
   `include/secrets.h` is gitignored — never commit it on any branch.
   Edit `include/secrets.h`:
   - `WIFI_SSID` / `WIFI_PASSWORD`
   - `BOT_TOKEN` from @BotFather
   - `TARGET`: display name, the MAC of the PC's **wired** NIC (the one
     cabled to the W5500 — not its WiFi adapter), the wired port's static
     IP on the cable (`192.168.250.2`), a
     TCP port that's normally open when the PC is on (3389 for RDP, 445 for
     SMB, 22 for SSH, etc.), and `agentPort` — the `pc-remote-wakeup-agent` port
     (`0` if the PC has no agent; see below).
   - `AGENT_SHARED_SECRET`: only needed if `agentPort` is set — see
     [`agent/linux/README.md`](agent/linux/README.md) for generating it
     and installing the agent on the PC.
   - Leave `ALLOWED_CHAT_IDS` as a placeholder for now — see step 3.

2. Build and flash:
   ```
   pio run -t upload
   pio device monitor
   ```
   Or with the pinned Docker toolchain (no local PlatformIO needed):
   ```
   docker compose build            # once, and after platformio.ini changes
   docker compose run --rm flash
   docker compose run --rm monitor # reset + capture the boot log
   ```
   (If your user ID isn't 1001, build with
   `HOST_UID=$(id -u) HOST_GID=$(id -g) docker compose build`.)
   Confirm in the serial monitor that it connects to WiFi and prints
   `Ethernet: W5500 detected, IP 192.168.250.1, link up` (link is up only
   while the cable is in and the PC's NIC has power).

3. In Telegram, message your bot `/whoami`. It will reply "Not authorized"
   but include your chat ID. Add that number to `ALLOWED_CHAT_IDS` in
   `include/secrets.h`, then reflash (`pio run -t upload`).

4. Message the bot `/help` to confirm it now responds normally.

## Commands

| Command             | Effect                                                        |
|---------------------|----------------------------------------------------------------|
| `/start`, `/help`   | List commands, with Wake / Status / Shutdown buttons            |
| `/wake`             | Send a WOL magic packet over the Ethernet cable                  |
| `/status`           | Health check over the cable: real stats via the agent if `agentPort` is set, otherwise a TCP-probe guess |
| `/shutdown`         | Ask to shut the PC down (only if it has an agent) — replies with Confirm/Cancel buttons |
| `/shutdown_confirm` | Confirm a pending `/shutdown` within 30s to actually send it     |
| `/whoami`           | Show your Telegram chat ID (for authorization setup)             |

Only chat IDs in `ALLOWED_CHAT_IDS` get anything beyond a "not authorized"
reply that reveals their chat ID.

### Shutdown & health-check agent

A WOL magic packet needs no cooperation from the target's OS — it's read by
the NIC while the machine is off. Shutting a machine down or reading real
health stats is the opposite: it requires something running on that machine
to act on an authenticated request (reached over the cable, at `TARGET.ip`).
`agent/linux/` is a small companion
agent (systemd service, runs as an unprivileged user with a narrow sudo
grant to `shutdown -h now`, authenticates every request with HMAC-SHA256 +
timestamp + nonce) that does exactly that. See
[`agent/linux/README.md`](agent/linux/README.md) for the full install and
trust-model writeup. With `agentPort` left at `0` the bot just keeps using
the plain TCP-probe `/status` and has no `/shutdown`.

## Notes and trade-offs

- **TLS validation**: the bot pins Telegram's root CA
  (`include/telegram_ca_cert.h`, loaded via `setCACert()`) instead of
  skipping certificate validation, so a man-in-the-middle on the path to
  `api.telegram.org` (e.g. a rogue AP) gets rejected at the handshake
  rather than silently trusted. If Telegram ever migrates to a
  different CA, the handshake will start failing — re-fetch the chain
  (`openssl s_client -connect api.telegram.org:443 -servername
  api.telegram.org -showcerts`) and swap in the new root.
- **`/status` without an agent is a heuristic**: it's a TCP connect probe to
  a configured port, not an ICMP ping (Arduino-ESP32 doesn't expose raw
  ICMP by default). It only works if that port/service is actually
  listening when the PC is on. With `agentPort` set, `/status` instead gets
  a real report (uptime, load, memory/disk %, temp) from the target.
- **Agent commands need NTP**: `/status` (agent) and `/shutdown` are
  authenticated with a timestamp, so the ESP32 syncs its clock via NTP at
  boot (`syncTime()` in `main.cpp`). If NTP is unreachable, WOL and the
  plain TCP-probe `/status` still work; agent-backed commands will just
  report the target as unreachable.
- **`/wake` errors**: `/wake` replies with the reason if it couldn't
  send — "no W5500 Ethernet module detected" (wiring / power; the bot
  itself stays reachable on Telegram) or "Ethernet link down" (cable unplugged, or the
  PC's NIC has no standby power — check BIOS WOL and ErP). A sent packet
  still can't be confirmed; use `/status` a minute later.
- **Why the WIZnet `Ethernet` library**: Arduino-ESP32 2.x's built-in
  `ETH.h` has no W5500 support. The WIZnet library runs the W5500's own
  hardware TCP/IP stack over SPI, separate from the ESP32's lwIP stack, so
  the cable can never steal the default route from WiFi: Telegram/NTP use
  `WiFiClient*`, PC traffic uses `EthernetClient`/`EthernetUDP`.

## Project layout

```
platformio.ini          PlatformIO env: ESP32-S3, 16MB flash, octal PSRAM
                           (platform + libs pinned to exact versions)
compose.yaml, docker/     Pinned PlatformIO toolchain: build / flash / monitor
scripts/                  Helper scripts (serial_capture.py for USB re-enumeration)
docs/                     Architecture, development, protocol, and operations docs
include/config.h         Non-secret tunables (poll interval, timeouts, W5500
                           pins / static IP, LED)
include/secrets.h.example  Template for WiFi/bot/target config (copy → secrets.h)
src/main.cpp              Firmware: WiFi, Telegram polling, WOL over W5500, status probe,
                           agent client (health check + shutdown)
agent/linux/              Companion agent for Linux targets: systemd service,
                           setup steps, trust model — see its own README
```

## Documentation

- [Hardware wiring (ESP32-S3 ↔ W5500)](docs/wiring.md) — pin mapping, board photos, 2×5 header orientation, perfboard build, and SPI bring-up
- [Architecture & firmware design](docs/architecture.md) — network split, self-healing, command dispatch, and C++11 / watchdog invariants
- [Development workflow](docs/development.md) — building, flashing, `scripts/serial_capture.py` serial capture, release tagging, and secrets/git rules
- [Companion agent wire protocol](docs/protocol.md) — framing, HMAC-SHA256 auth, `STATUS`/`SHUTDOWN` contracts, and sync checklist
- [Link & agent operations](docs/operations.md) — end-to-end health checks and troubleshooting for the W5500 link and `pc-remote-wakeup-agent`
