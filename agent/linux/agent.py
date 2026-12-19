#!/usr/bin/env python3
"""Telegram-bot companion agent for the ESP32 WOL firmware.

Listens on a TCP port for two authenticated, single-line commands from the
ESP32 (never anything else, never a general shell):

  STATUS|<unix_ts>|<nonce>|<hex_hmac>    -> reply with a JSON health line
  SHUTDOWN|<unix_ts>|<nonce>|<hex_hmac>  -> shut this machine down; reply
                                            OK, FAIL (sudo/shutdown failed),
                                            or PENDING (still running after
                                            SHUTDOWN_REPLY_WITHIN_S)

hex_hmac = HMAC-SHA256(secret, f"{cmd}|{unix_ts}|{nonce}"), hex-encoded.

Auth failures (bad HMAC, stale timestamp, replayed nonce, garbage input) get
no reply at all -- an attacker probing the port can't distinguish "wrong
secret" from "host is off", and can't fingerprint the machine without the
secret either.

Runs as the unprivileged `pc-remote-wakeup` system user (see agent/linux/README.md
and the systemd unit in this directory). The only privilege it holds is a
narrow, exact-command sudoers grant to run `/usr/sbin/shutdown -h now` --
this script never runs as root itself.
"""

import hashlib
import hmac
import json
import os
import shutil
import socket
import socketserver
import subprocess
import sys
import threading
import time

SECRET_PATH = os.environ.get("PC_REMOTE_WAKEUP_AGENT_SECRET", "/etc/pc-remote-wakeup-agent/secret")
LISTEN_PORT = int(os.environ.get("PC_REMOTE_WAKEUP_AGENT_PORT", "7777"))
LISTEN_HOST = os.environ.get("PC_REMOTE_WAKEUP_AGENT_HOST", "192.168.250.2")

CLOCK_SKEW_S = 30          # max allowed |now - request_ts|
NONCE_TTL_S = CLOCK_SKEW_S * 2  # how long a nonce is remembered to block replay
CONN_TIMEOUT_S = 5
MAX_CONCURRENT_CONNS = 8
IP_FREEBIND = getattr(socket, "IP_FREEBIND", 15)

SHUTDOWN_CMD = ["sudo", "-n", "/usr/sbin/shutdown", "-h", "now"]
# Reply before the ESP32 gives up (its AGENT_QUERY_TIMEOUT_MS is 6 s). If
# sudo/shutdown is slower than this it's left running -- killing it could
# abort a shutdown that was about to succeed -- and the reply is PENDING.
SHUTDOWN_REPLY_WITHIN_S = 4

_recent_nonces: dict[str, float] = {}
# ThreadingTCPServer runs each connection in its own thread; the replay
# check-and-record in verify() must be atomic or two copies of one request
# arriving together could both pass.
_nonce_lock = threading.Lock()


def log(msg: str) -> None:
    # stderr -> journald under systemd (Type=simple + no StandardError= override).
    print(f"[pc-remote-wakeup-agent] {msg}", file=sys.stderr, flush=True)


def load_secret() -> bytes:
    with open(SECRET_PATH, "rb") as f:
        return f.read().strip()


def purge_stale_nonces(now: float) -> None:
    stale = [n for n, seen_at in _recent_nonces.items() if now - seen_at > NONCE_TTL_S]
    for n in stale:
        del _recent_nonces[n]


def verify(secret: bytes, cmd: str, ts_raw: str, nonce: str, hmac_hex: str) -> bool:
    expected = hmac.new(secret, f"{cmd}|{ts_raw}|{nonce}".encode(), hashlib.sha256).hexdigest()
    try:
        if not hmac.compare_digest(expected, hmac_hex.strip().lower()):
            return False
    except TypeError:  # non-ASCII in hmac_hex: garbage, not a valid request
        return False

    try:
        ts = int(ts_raw)
    except ValueError:
        return False

    now = time.time()
    if abs(now - ts) > CLOCK_SKEW_S:
        return False

    with _nonce_lock:
        purge_stale_nonces(now)
        if nonce in _recent_nonces:
            return False  # replay
        _recent_nonces[nonce] = now
    return True


def read_temp_c() -> float | None:
    try:
        with open("/sys/class/thermal/thermal_zone0/temp") as f:
            return int(f.read().strip()) / 1000.0
    except (OSError, ValueError):
        return None


def read_mem_pct() -> float | None:
    fields = {}
    try:
        with open("/proc/meminfo") as f:
            for line in f:
                key, _, rest = line.partition(":")
                fields[key] = int(rest.strip().split()[0])  # kB
    except (OSError, ValueError, IndexError):
        return None
    total = fields.get("MemTotal")
    avail = fields.get("MemAvailable")
    if not total:
        return None
    if avail is None:
        return None
    return round((total - avail) / total * 100, 1)


def read_session_activity() -> tuple[list[str], float | None]:
    """(logged-in usernames, minutes since the most recent session
    activity), via `who` for the session list and each session's tty
    device mtime for last-activity time -- the kernel bumps a tty's mtime
    on every keypress, so this works uniformly for a console login and an
    SSH session alike, with no privilege needed and no text-format
    guessing. (Deliberately not systemd-logind's IdleHint: that's only
    ever set by a desktop session's screen locker, so it's blind to plain
    SSH sessions and would misreport those as permanently idle -- or,
    depending on the default, permanently active.)

    A small idle time is a much stronger "someone is at the machine right
    now" signal than a login session alone, which just means someone is
    logged in, possibly away from it. Best-effort: (users, None) if idle
    time couldn't be determined; ([], None) if `who` itself failed.
    """
    try:
        out = subprocess.run(["who"], capture_output=True, text=True, timeout=3, check=False)
    except (OSError, subprocess.SubprocessError):
        return [], None

    users: list[str] = []
    idle_seconds: list[float] = []
    now = time.time()
    for line in out.stdout.splitlines():
        parts = line.split()
        if len(parts) < 2:
            continue
        user, tty = parts[0], parts[1]
        if user not in users:
            users.append(user)
        if tty.startswith("/") or ".." in tty.split("/"):
            continue
        try:
            idle_seconds.append(max(0.0, now - os.stat(f"/dev/{tty}").st_mtime))
        except OSError:
            pass  # tty gone, or not a real device path -- skip this session

    idle_min = round(min(idle_seconds) / 60, 1) if idle_seconds else None
    return users, idle_min


def build_status() -> dict:
    uptime_s = None
    try:
        with open("/proc/uptime") as f:
            uptime_s = int(float(f.read().split()[0]))
    except (OSError, ValueError, IndexError):
        pass

    try:
        load1 = os.getloadavg()[0]
    except OSError:
        load1 = None

    disk_pct = None
    try:
        du = shutil.disk_usage("/")
        disk_pct = round(du.used / du.total * 100, 1)
    except OSError:
        pass

    users, idle_min = read_session_activity()

    return {
        "online": True,
        "hostname": socket.gethostname(),
        "uptime_s": uptime_s,
        "load1": load1,
        "mem_pct": read_mem_pct(),
        "disk_pct": disk_pct,
        "temp_c": read_temp_c(),
        "users": users,
        "idle_min": idle_min,
    }


def do_shutdown() -> bytes:
    """Returns the reply line: OK, FAIL, or PENDING (see SHUTDOWN_REPLY_WITHIN_S)."""
    log("authenticated SHUTDOWN received, invoking shutdown -h now")
    try:
        proc = subprocess.Popen(SHUTDOWN_CMD, stdout=subprocess.DEVNULL,
                                stderr=subprocess.PIPE, text=True)
    except OSError as e:
        log(f"shutdown command could not start: {e}")
        return b"FAIL"
    try:
        _, err = proc.communicate(timeout=SHUTDOWN_REPLY_WITHIN_S)
    except subprocess.TimeoutExpired:
        log(f"shutdown command still running after {SHUTDOWN_REPLY_WITHIN_S}s; left running")
        return b"PENDING"
    if proc.returncode != 0:
        log(f"shutdown command failed (exit {proc.returncode}): {(err or '').strip()}")
        return b"FAIL"
    return b"OK"


class Handler(socketserver.StreamRequestHandler):
    timeout = CONN_TIMEOUT_S

    def handle(self) -> None:
        try:
            line = self.rfile.readline(512).decode("utf-8", "strict").strip()
        except (UnicodeDecodeError, OSError):
            return

        parts = line.split("|")
        if len(parts) != 4:
            return
        cmd, ts_raw, nonce, hmac_hex = parts
        if cmd not in ("STATUS", "SHUTDOWN"):
            return

        secret = self.server.secret  # type: ignore[attr-defined]
        if not verify(secret, cmd, ts_raw, nonce, hmac_hex):
            log(f"rejected {cmd} from {self.client_address[0]}")
            return

        if cmd == "STATUS":
            reply = json.dumps(build_status())
            self.wfile.write((reply + "\n").encode())
        elif cmd == "SHUTDOWN":
            # Check the result before replying -- otherwise a failed sudo
            # escalation (e.g. a broken sudoers rule) gets reported to the
            # chat as "Shutdown sent" even though nothing happened. shutdown
            # -h now returns almost immediately (it just signals systemd),
            # well before the machine actually goes down, so there's no
            # race with getting this reply out first.
            self.wfile.write(do_shutdown() + b"\n")


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, *args, secret: bytes, **kwargs):
        self.secret = secret
        self._conn_sem = threading.BoundedSemaphore(MAX_CONCURRENT_CONNS)
        super().__init__(*args, **kwargs)

    def server_bind(self) -> None:
        host = self.server_address[0]
        if host and host not in ("0.0.0.0", "::"):
            try:
                self.socket.setsockopt(socket.IPPROTO_IP, IP_FREEBIND, 1)
            except OSError as e:
                log(f"warning: could not set IP_FREEBIND for {host}: {e}")
        super().server_bind()

    def process_request(self, request, client_address) -> None:
        if not self._conn_sem.acquire(blocking=False):
            log(f"too many concurrent connections; dropping {client_address[0]}")
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, client_address)
        except Exception:
            self._conn_sem.release()
            raise

    def process_request_thread(self, request, client_address) -> None:
        try:
            super().process_request_thread(request, client_address)
        finally:
            self._conn_sem.release()


def main() -> None:
    secret = load_secret()
    if len(secret) < 16:
        log("refusing to start: secret is suspiciously short")
        sys.exit(1)
    if len(secret) < 32:
        log("warning: secret is shorter than 32 bytes; prefer openssl rand -hex 32")

    server = Server((LISTEN_HOST, LISTEN_PORT), Handler, secret=secret)
    log(f"listening on {LISTEN_HOST}:{LISTEN_PORT}")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
