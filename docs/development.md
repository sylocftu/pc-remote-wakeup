# Development Workflow: Build, Flash, Monitor, and Releases

This is embedded ESP32-S3 firmware — there is no unit test suite or hosted run target. Iteration follows a **build → flash → serial monitor → Telegram/link test** loop.

## Prerequisites

1. **Create `include/secrets.h`** (gitignored on `master`; required for compilation):
   ```bash
   cp include/secrets.h.example include/secrets.h
   ```
   Fill in WiFi credentials, `BOT_TOKEN`, `TARGET`, `AGENT_SHARED_SECRET`, and `ALLOWED_CHAT_IDS`.
2. **Choose a toolchain**:
   - **Host PlatformIO**: if `pio` is not on your `PATH`, invoke `~/.platformio/penv/bin/pio`.
   - **Pinned Docker toolchain** (defined in [`compose.yaml`](../compose.yaml) and [`docker/Dockerfile`](../docker/Dockerfile)): matches the exact PlatformIO and library pins in [`platformio.ini`](../platformio.ini).
     ```bash
     docker compose build   # run once, and after platformio.ini changes
     ```
     *(If your UID/GID is not `1001`, run `HOST_UID=$(id -u) HOST_GID=$(id -g) docker compose build`.)*

## Building

- **Host PlatformIO** (fast, incremental):
  ```bash
  ~/.platformio/penv/bin/pio run
  ```
- **Docker**:
  ```bash
  docker compose run --rm build
  ```

Note: `-Wdeprecated-declarations` warnings from `UniversalTelegramBot` / `ArduinoJson` are upstream and harmless. Check the `RAM:` and `Flash:` summary lines on success.

## Flashing

Before uploading to the ESP32-S3 over USB:

1. Check `git status --short src include platformio.ini` if you want to confirm you aren't flashing unintended uncommitted edits.
2. Verify the USB serial device exists (typically `/dev/ttyACM0`):
   ```bash
   ls /dev/ttyACM*
   ```
3. If `ENABLE_STATUS_LED` is enabled in [`include/config.h`](../include/config.h), verify `STATUS_LED_PIN` and `ACTIVITY_LED_PIN` do not collide with the W5500 SPI/reset pins (`ETH_SPI_*`, `ETH_RST_PIN`: GPIOs 4, 5, 6, 7, 15 by default).
4. Upload (ensure no other serial monitor is holding `/dev/ttyACM0`):
   ```bash
   ~/.platformio/penv/bin/pio run -t upload
   # or with Docker:
   docker compose run --rm flash
   ```
5. Verify after boot (~5 s after upload completes):
   - Capture the boot log (see [Serial Monitoring](#serial-monitoring)).
   - Ping the W5500 (`ping -c 3 -W 1 192.168.250.1`). A reply confirms the ESP32 initialized the W5500 over SPI.
   - Test commands in Telegram (`/status`, `/wake`, etc.).

## Serial Monitoring

The ESP32-S3's native USB port re-enumerates on every reset, so a single port open (or `pio device monitor` across a reset) misses app boot output after the ROM banner. Use [`scripts/serial_capture.py`](../scripts/serial_capture.py), which resets the board over RTS and reopens the port until `Bot ready` appears or the window expires.

```bash
# Using PlatformIO's venv (includes pyserial):
~/.platformio/penv/bin/python scripts/serial_capture.py --seconds 40

# Options: --port /dev/ttyACM0, --seconds N, --no-reset
# Docker equivalent:
docker compose run --rm monitor
```

For an interactive session without auto-reset handling, run `~/.platformio/penv/bin/pio device monitor` (115200 baud) in your terminal.

### Interpreting Boot Output

Expected boot sequence (in order):

1. `Reset reason: N`
2. WiFi connection progress + `Connected, IP: ...`
3. `Syncing time...` → `Time synced.`
4. `Ethernet: W5500 detected, IP 192.168.250.1, link up`
5. `Command menu registered.`
6. `Bot ready.`

Common diagnostics:

- **Only ROM bootloader lines** (`ESP-ROM...`, `entry 0x...`): the board is connected via its native USB port while `Serial` outputs to UART0. Either use the board's UART USB port or add `-DARDUINO_USB_CDC_ON_BOOT=1` to `build_flags` in `platformio.ini` (only do this intentionally, as it switches which port `Serial` uses).
- **`Ethernet: no W5500 detected`**: check W5500 SPI wiring, jumper length (< ~15 cm), and 3.3 V / 5 V power (pins in `include/config.h`).
- **`link down`**: check the Ethernet cable or confirm the PC's NIC retains standby power (BIOS WOL enabled, ErP/Deep Sleep disabled).
- **`Time sync failed`**: `/wake` and fallback TCP `/status` still work, but agent-backed `/status` and `/shutdown` wait for NTP sync because the agent enforces timestamp freshness.
- **Reset reason codes (`esp_reset_reason()`)**:
  - `1`: power-on
  - `3`: software reset (including `ESP.restart()` from connection self-healing)
  - `4` / `5` / `6`: panic / interrupt WDT / task WDT
  - `9`: brownout (check power supply / W5500 draw)

## Tagging Stable Releases

Known-good commits use annotated tags named `stable-YYMMDD` based on the **commit's** date (e.g., `stable-260912`), documenting what hardware, network path, and features were verified so it serves as a reliable rollback point:

```bash
COMMIT=HEAD
git log -1 --format='%h %ad %s' --date=short "$COMMIT"
TAG="stable-$(git log -1 --format=%ad --date=format:%y%m%d "$COMMIT")"
git tag -a "$TAG" "$COMMIT"
# Message format:
#   First line: Stable: <what works>
#   Body: hardware/network setup verified, features tested, rollback notes
git show --no-patch "$TAG"
```

Push explicitly only when ready: `git push origin "$TAG"`.

## Git & Secrets Safety

- **`include/secrets.h` must never be committed**. It is listed in `.gitignore`. Never force-add (`git add -f include/secrets.h`) or stage it on any branch you plan to push.
- **Shared history**: avoid force-pushing `master` / `main`.
