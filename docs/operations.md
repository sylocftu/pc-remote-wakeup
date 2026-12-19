# Link & Agent Operations / Troubleshooting

Use this checklist to diagnose `/status` or `/shutdown` failures, verify the ESP32 ↔ PC Ethernet link after flashing, or inspect the Linux companion agent.

All diagnostic commands below are read-only. Expected values come from [`include/config.h`](../include/config.h) (`ETH_LOCAL_IP`, `ETH_MAC`) and `TARGET.ip` in `include/secrets.h` (defaults: ESP32 `192.168.250.1`, MAC `02:e5:50:00:00:01`, PC `192.168.250.2`, wired interface `eno1`, agent port `7777`).

## End-to-End Link Health Checklist

| Check | Command | Expected / Pass Condition |
|---|---|---|
| Wired NIC address | `ip -br addr show eno1` | `UP` and `192.168.250.2/24` |
| Internet stays on WiFi | `ip route` | `default via ... dev wlp...`, **not** `eno1` |
| W5500 reachable | `ping -c 3 -W 1 192.168.250.1` | `0%` packet loss |
| W5500 ARP identity | `ip neigh show dev eno1` | `192.168.250.1 lladdr 02:e5:50:00:00:01` |
| Agent service active | `systemctl is-active pc-remote-wakeup-agent` | `active` |
| Agent socket listening | `ss -ltn` | `192.168.250.2:7777` (or configured `PC_REMOTE_WAKEUP_AGENT_HOST` / `PC_REMOTE_WAKEUP_AGENT_PORT`) |
| Agent logs clean | `journalctl -u pc-remote-wakeup-agent -n 20 --no-pager` | No recent `rejected` lines |

## Common Failure Modes & Fixes

- **`eno1` has no IP (NetworkManager profile reverted or missing)**
  Re-apply the static IP and `never-default` setting so the point-to-point cable never hijacks internet routing:
  ```bash
  sudo nmcli connection modify "Wired connection 1" \
    ipv4.method manual ipv4.addresses 192.168.250.2/24 ipv4.never-default yes \
    ipv6.method disabled 802-3-ethernet.wake-on-lan magic
  sudo nmcli connection up "Wired connection 1"
  ```

- **Link is `UP`, but `ping 192.168.250.1` fails**
  The ESP32 has not initialized the W5500 over SPI (or it lost power/reset). Capture the boot log with [`scripts/serial_capture.py`](../scripts/serial_capture.py) (see [development.md](development.md#serial-monitoring)) and check wiring.

- **`journalctl` shows `rejected STATUS from 192.168.250.1`**
  Either:
  1. `AGENT_SHARED_SECRET` in `include/secrets.h` does not match `/etc/pc-remote-wakeup-agent/secret` on the PC (note: no trailing whitespace in `AGENT_SHARED_SECRET`), or
  2. The ESP32's clock is not synced via NTP within `CLOCK_SKEW_S` (30 s). Check the ESP32 boot log for `Time synced.`.

- **Ping works and there are no `rejected` log lines, but `/status` reports unreachable**
  Check the PC's firewall (`sudo ufw status`). Ensure inbound TCP is allowed from the ESP32 on the wired interface:
  ```bash
  sudo ufw allow in on eno1 from 192.168.250.1 to any port 7777 proto tcp
  ```

- **`/shutdown` reports failure (`FAIL`)**
  Check `journalctl -u pc-remote-wakeup-agent -n 30 --no-pager` and verify the `/etc/sudoers.d/pc-remote-wakeup-agent` grant and that `pc-remote-wakeup-agent.service` does not have systemd directives that imply `NoNewPrivileges=yes` (see [protocol.md](protocol.md#host-agent-implementation-rules)).
