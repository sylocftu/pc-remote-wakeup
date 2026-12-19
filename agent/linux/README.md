# pc-remote-wakeup-agent (Linux companion agent)

Runs on the target PC (a Linux machine — this repo's own host is one such
target). Pairs with `/shutdown` and the rich `/status` health check in the
ESP32 firmware: the firmware can only ever *wake* a machine on its own (a WOL
magic packet needs no OS cooperation), but shutting one down or reading its
health requires something running on that machine to act on an authenticated
request. See the top-level [README](../../README.md) for the WOL side, and
[docs/protocol.md](../../docs/protocol.md) for the wire protocol contract.

## Trust model

- Runs as the unprivileged `pc-remote-wakeup` system user — never as root.
- The only privilege it has is a sudoers grant for the *exact* command
  `/usr/sbin/shutdown -h now`, nothing else, no wildcards.
- Every request (`STATUS` or `SHUTDOWN`) must carry a valid
  HMAC-SHA256(shared secret) plus a timestamp within a small clock-skew
  window and a nonce not seen before — this is a much bigger trust surface
  than WOL (a forged WOL packet just causes a spurious wake; a forged
  shutdown command disrupts a machine actively in use), so unlike the WOL
  magic packet, this channel is authenticated. Failed auth gets silence, not
  an error reply, so a prober can't tell "wrong secret" from "host is off".
- The shared secret lives in a root-owned, group-readable-only file
  (`/etc/pc-remote-wakeup-agent/secret`, mode 640, group `pc-remote-wakeup`) — the
  agent process can read it, nothing else can.

## One-time setup (all steps need root)

Already done for this machine — kept here for reference / for setting up
another target:

```bash
# 1. Unprivileged service account, no login, no home.
sudo useradd --system --no-create-home --shell /usr/sbin/nologin \
  --comment "PC remote wakeup shutdown/health-check agent" pc-remote-wakeup

# 2. Narrow sudo grant, exact command only.
echo 'pc-remote-wakeup ALL=(root) NOPASSWD: /usr/sbin/shutdown -h now' | \
  sudo EDITOR='tee' visudo -f /etc/sudoers.d/pc-remote-wakeup-agent
sudo chmod 440 /etc/sudoers.d/pc-remote-wakeup-agent
sudo visudo -c

# 3. Shared secret, readable only by root and the service account.
sudo install -d -m 750 -o root -g pc-remote-wakeup /etc/pc-remote-wakeup-agent
sudo bash -c 'umask 077 && openssl rand -hex 32 > /etc/pc-remote-wakeup-agent/secret'
sudo chown root:pc-remote-wakeup /etc/pc-remote-wakeup-agent/secret
sudo chmod 640 /etc/pc-remote-wakeup-agent/secret
```

Copy the value of `/etc/pc-remote-wakeup-agent/secret` into the ESP32's
`include/secrets.h` as `AGENT_SHARED_SECRET` for this target — it has to
match exactly on both ends.

## Installing the agent itself

```bash
sudo install -d -m 755 -o root -g root /opt/pc-remote-wakeup-agent
sudo install -m 755 -o root -g root agent/linux/agent.py /opt/pc-remote-wakeup-agent/agent.py
sudo install -m 644 -o root -g root agent/linux/pc-remote-wakeup-agent.service \
  /etc/systemd/system/pc-remote-wakeup-agent.service
sudo systemctl daemon-reload
sudo systemctl enable --now pc-remote-wakeup-agent.service
sudo systemctl status pc-remote-wakeup-agent.service
```

The script and unit are owned by `root`, not `pc-remote-wakeup` — the service
account can execute the script but not modify it, even if the process were
compromised.

## Firewall

Restrict the port (default `7777`, see `PC_REMOTE_WAKEUP_AGENT_PORT` below) to the
ESP32. It reaches the agent over the direct W5500 cable from `192.168.250.1`
(see the top-level README), e.g.:

```bash
sudo ufw allow in on eno1 from 192.168.250.1 to any port 7777 proto tcp
```

(replace `eno1` with the PC's wired interface).

## Configuration (environment overrides)

The systemd unit runs the script with defaults; override via a drop-in
(`sudo systemctl edit pc-remote-wakeup-agent.service`) if needed:

| Variable | Default | Meaning |
|---|---|---|
| `PC_REMOTE_WAKEUP_AGENT_SECRET` | `/etc/pc-remote-wakeup-agent/secret` | path to the shared secret file |
| `PC_REMOTE_WAKEUP_AGENT_PORT` | `7777` | TCP listen port |
| `PC_REMOTE_WAKEUP_AGENT_HOST` | `192.168.250.2` | listen address (binds to the wired link IP via `IP_FREEBIND` so other interfaces aren't exposed even if the firewall is off) |

## Manual test (no ESP32 needed)

```python
import hmac, hashlib, socket, time

secret = open("/etc/pc-remote-wakeup-agent/secret", "rb").read().strip()  # run as root/pc-remote-wakeup
ts, nonce = str(int(time.time())), "test-nonce-1"
sig = hmac.new(secret, f"STATUS|{ts}|{nonce}".encode(), hashlib.sha256).hexdigest()

s = socket.create_connection(("192.168.250.2", 7777), timeout=5)
s.sendall(f"STATUS|{ts}|{nonce}|{sig}\n".encode())
print(s.recv(4096))
```

Reuse the same `nonce` a second time and confirm it gets no reply (replay
rejected); change one character of `sig` and confirm the same.
