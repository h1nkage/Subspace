#!/usr/bin/env python3
"""Accounts and friends: a local end-to-end test of subspace-server.py (standard library only).

It starts the server file it is given on 127.0.0.1 with a NEW, EMPTY data folder under --work and
talks to it as an app would: HTTP and WebSocket only. It never takes a site address, so it cannot
reach a live server. Names, keys and passwords are all invented here.

    python accounts_e2e.py --server <subspace-server.py> --work <folder> [--old-server <old .py>]
                           [--only words] [--quick]

--old-server: a copy of the server from before accounts. With it the test also checks that an old
app gets the same answers from both, builds the migration's old data folder with the real old code,
and checks "going back". Without it those parts use fixed expectations or are skipped (said so).

Every line of the result is PASS, FAIL or NOTE. NOTE = something the contract does not say; what
the server did is written down, it is not counted. Exit code 1 when anything failed.
"""
import argparse
import base64
import datetime
import glob
import hashlib
import http.client
import itertools
import json
import os
import re
import secrets
import shutil
import socket
import sqlite3
import struct
import subprocess
import sys
import threading
import time
import traceback
import urllib.parse

PASSWORD_NOW = "This name has a password now. Update Subspace to sign in, or pick another name."
EXACT_TEXT = "Type the name exactly as on the ladder."
OLD_TAKEN = "Name already registered."
OLD_BAD_QUEUE = "Bad queue request."
START_RATING = 1000
STATES = ("offline", "idle", "room", "match")
NEW_TABLES = {"account", "name_index", "session", "friend", "block", "account_meta"}
DAY = 24 * 60 * 60

# What must never be in a log, a data file or (passwords) an answer. Filled as the test runs.
PASSWORDS, TOKENS, HOST_CODES, ANSWERS = [], [], [], []
ADDRESSES = itertools.count(0x010101)
SERVERS = []


def id_key(name):
    return re.sub(r"[^a-z0-9]", "", name.lower())


def sha(text):
    return hashlib.sha256(text.encode()).hexdigest()


def ranked_key(word):
    """An invented launcher key (64 hex), the same for the same word."""
    return sha("accounts-e2e invented key " + word)


def new_password(length=0):
    word = "pw-" + secrets.token_hex(8)
    if length:
        word = (word + "Aa0" * 60)[:length]
    PASSWORDS.append(word)
    return word


def new_host_code():
    code = "".join(secrets.choice("ABCDEFGHJKLMNPQRSTUVWXYZabcdefghkmnpqrstuvwxyz23456789") for _ in range(8))
    HOST_CODES.append(code)
    return code


class Report:
    def __init__(self):
        self.lines, self.passed, self.failed, self.notes = [], 0, 0, 0
        self.scenario = ""

    def put(self, word, text, detail=""):
        line = f"{word} [{self.scenario}] {text}" + (f" :: {detail}" if detail else "")
        self.lines.append(line)
        print(line, flush=True)

    def check(self, ok, text, detail=""):
        if ok:
            self.passed += 1
            self.put("PASS", text)
        else:
            self.failed += 1
            self.put("FAIL", text, str(detail)[:700])
        return bool(ok)

    def note(self, text, detail=""):
        self.notes += 1
        self.put("NOTE", text, str(detail)[:700])


class Srv:
    """One server process on 127.0.0.1 with its own data folder and log file."""

    def __init__(self, script, data, log_path):
        self.script, self.data, self.log_path = script, data, log_path
        self.process, self.port, self.out = None, None, None
        os.makedirs(data, exist_ok=True)
        SERVERS.append(self)

    def start(self):
        probe = socket.socket()
        probe.bind(("127.0.0.1", 0))
        self.port = probe.getsockname()[1]
        probe.close()
        self.out = open(self.log_path, "ab")
        env = dict(os.environ, PYTHONUNBUFFERED="1", PYTHONIOENCODING="utf-8")
        self.process = subprocess.Popen(
            [sys.executable, "-u", self.script, "--listen", "127.0.0.1", "--port", str(self.port),
             "--data", self.data], stdout=self.out, stderr=subprocess.STDOUT, env=env,
            cwd=os.path.dirname(self.log_path))
        until = time.monotonic() + 40
        while time.monotonic() < until:
            if self.process.poll() is not None:
                break
            try:
                status = ask_raw(("127.0.0.1", self.port), "GET", "/v1/status", timeout=2)[0]
                if status == 200:
                    return self
            except OSError:
                time.sleep(0.2)
        tail = ""
        try:
            with open(self.log_path, "rb") as stream:
                tail = stream.read()[-1500:].decode("utf-8", "replace")
        except OSError:
            pass
        self.stop()
        raise RuntimeError(f"the server did not start ({os.path.basename(self.script)}): {tail}")

    @property
    def site(self):
        return ("127.0.0.1", self.port)

    def stop(self):
        if self.process and self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(10)
        self.process = None
        if self.out:
            self.out.close()
            self.out = None


def ask_raw(site, method, path, body=None, token=None, address=None, timeout=20):
    connection = http.client.HTTPConnection(site[0], site[1], timeout=timeout)
    headers = {}
    data = None
    if address:
        headers["X-Forwarded-For"] = address
    if body is not None:
        data = json.dumps(body).encode()
        headers["Content-Type"] = "application/json"
    elif method == "POST":
        headers["Content-Length"] = "0"
    if token:
        headers["Authorization"] = "Bearer " + token
    try:
        connection.request(method, path, data, headers)
        response = connection.getresponse()
        raw = response.read()
        status = response.status
    finally:
        connection.close()
    try:
        value = json.loads(raw)
    except ValueError:
        value = None
    ANSWERS.append(raw)
    return status, value if isinstance(value, dict) else {}, raw


class WS:
    """A WebSocket client. Messages that arrive are kept until asked for."""

    def __init__(self, site, path, address=None):
        self.inbox, self.cond, self.closed, self.status = [], threading.Condition(), False, 0
        self.sock = socket.create_connection(site, timeout=10)
        lines = [f"GET {path} HTTP/1.1", f"Host: {site[0]}:{site[1]}", "Upgrade: websocket",
                 "Connection: Upgrade", "Sec-WebSocket-Version: 13",
                 "Sec-WebSocket-Key: " + base64.b64encode(secrets.token_bytes(16)).decode()]
        if address:
            lines.append("X-Forwarded-For: " + address)
        self.stream = self.sock.makefile("rb")
        try:
            self.sock.sendall(("\r\n".join(lines) + "\r\n\r\n").encode())
            first = self.stream.readline().split()
            self.status = int(first[1]) if len(first) > 1 else 0
            length = 0
            while True:
                header = self.stream.readline()
                if not header.strip():
                    break
                if header.lower().startswith(b"content-length:"):
                    length = int(header.split(b":")[1])
            if self.status != 101:
                ANSWERS.append(self.stream.read(length) if length else b"")
        except (OSError, ValueError):
            self.status = self.status if self.status != 101 else 0
        if self.status != 101:
            self.closed = True
            self.close()
            return
        self.sock.settimeout(None)
        threading.Thread(target=self._read, daemon=True).start()

    def _frame(self):
        header = self.stream.read(2)
        if len(header) != 2:
            raise EOFError
        opcode, size = header[0] & 15, header[1] & 127
        if size == 126:
            size = struct.unpack("!H", self.stream.read(2))[0]
        elif size == 127:
            size = struct.unpack("!Q", self.stream.read(8))[0]
        mask = self.stream.read(4) if header[1] & 128 else b""
        data = self.stream.read(size)
        if len(data) != size:
            raise EOFError
        if mask:
            data = bytes(byte ^ mask[index % 4] for index, byte in enumerate(data))
        return opcode, data

    def _read(self):
        try:
            while True:
                opcode, data = self._frame()
                if opcode == 8:
                    break
                if opcode != 1:
                    continue
                ANSWERS.append(data)
                try:
                    value = json.loads(data)
                except ValueError:
                    continue
                if isinstance(value, dict):
                    with self.cond:
                        self.inbox.append(value)
                        self.cond.notify_all()
        except (EOFError, OSError, ValueError, struct.error):
            pass
        with self.cond:
            self.closed = True
            self.cond.notify_all()

    def send(self, payload):
        data = payload if isinstance(payload, bytes) else json.dumps(payload).encode()
        mask = secrets.token_bytes(4)
        if len(data) < 126:
            header = bytes([0x81, 0x80 | len(data)])
        elif len(data) < 65536:
            header = bytes([0x81, 0x80 | 126]) + struct.pack("!H", len(data))
        else:
            header = bytes([0x81, 0x80 | 127]) + struct.pack("!Q", len(data))
        try:
            self.sock.sendall(header + mask + bytes(byte ^ mask[index % 4] for index, byte in enumerate(data)))
            return True
        except OSError:
            return False

    def take(self, kind=None, seconds=5.0, where=None):
        """The first kept message of this kind (and for which where() holds), or None in time."""
        until = time.monotonic() + seconds
        with self.cond:
            while True:
                for index, message in enumerate(self.inbox):
                    if (kind is None or message.get("t") == kind) and (where is None or where(message)):
                        return self.inbox.pop(index)
                left = until - time.monotonic()
                if left <= 0 or self.closed:
                    return None
                self.cond.wait(left)

    def none(self, kind, seconds=1.2, where=None):
        """Waits; the messages of this kind that came (an empty list is 'none came')."""
        time.sleep(seconds)
        with self.cond:
            found = [m for m in self.inbox if m.get("t") == kind and (where is None or where(m))]
            self.inbox = [m for m in self.inbox if m not in found]
        return found

    def wait_closed(self, seconds):
        until = time.monotonic() + seconds
        with self.cond:
            while not self.closed:
                left = until - time.monotonic()
                if left <= 0:
                    return False
                self.cond.wait(left)
        return True

    def close(self):
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass


class Acct:
    def __init__(self, name, password, address, token):
        self.name, self.password, self.address, self.token = name, password, address, token


class Stop(Exception):
    """A scenario cannot go on (a step everything after it needs did not work)."""


class World:
    """One running server and the checks' helpers."""

    def __init__(self, server, report):
        self.server, self.report, self.site = server, report, server.site
        self.registered = {}
        self.open = []

    check = property(lambda self: self.report.check)
    note = property(lambda self: self.report.note)

    def addr(self):
        number = next(ADDRESSES)
        return f"10.{(number >> 16) & 255}.{(number >> 8) & 255}.{number & 255}"

    def ask(self, method, path, body=None, token=None, address=None):
        return ask_raw(self.site, method, path, body, token, address or self.addr())

    def ws(self, path, address=None):
        socket_ = WS(self.site, path, address or self.addr())
        self.open.append(socket_)
        return socket_

    def close_all(self):
        for socket_ in self.open:
            socket_.close()
        self.open = []

    # accounts
    def register(self, name, password, address=None):
        return self.ask("POST", "/v1/account/register", {"name": name, "password": password}, address=address)

    def enter(self, name, password=None, address=None):
        body = {"name": name}
        if password is not None:
            body["password"] = password
        status, reply, raw = self.ask("POST", "/v1/account/enter", body, address=address)
        if reply.get("token"):
            TOKENS.append(reply["token"])
        return status, reply, raw

    def account(self, name):
        """A new registered account, from an address of its own."""
        key = id_key(name)
        if key in self.registered:
            raise Stop(f"test bug: {name!r} is the same name as {self.registered[key]!r}")
        if "or" in name.lower() and name not in ("Or", "Forgotten"):
            raise Stop(f"test bug: {name!r} would be found by the search for 'or'")
        password, address = new_password(), self.addr()
        for _ in range(4):
            status, reply, _ = self.register(name, password, address)
            if status != 503:
                break
            time.sleep(1)
        if status != 201 or not reply.get("token"):
            raise Stop(f"could not register {name!r}: {status} {reply}")
        TOKENS.append(reply["token"])
        self.registered[key] = name
        return Acct(reply.get("name", name), password, address, reply["token"])

    def token_status(self, token, address=None):
        return self.ask("GET", "/v1/social/friends", token=token, address=address)[0]

    # friends
    def social(self, who, action, name):
        return self.ask("POST", "/v1/social/" + action, {"name": name}, token=who.token, address=who.address)

    def lists(self, who):
        status, reply, _ = self.ask("GET", "/v1/social/friends", token=who.token, address=who.address)
        friends = {entry.get("name"): entry for entry in reply.get("friends", []) if isinstance(entry, dict)}
        return status, friends, list(reply.get("requests_in", [])), list(reply.get("requests_out", [])), reply

    def befriend(self, first, second):
        one = self.social(first, "add", second.name)[0]
        two = self.social(second, "accept", first.name)[0]
        if (one, two) != (200, 200):
            raise Stop(f"could not make {first.name} and {second.name} friends: add {one}, accept {two}")

    def live(self, who, state="idle"):
        socket_ = self.ws("/v1/social/live", who.address)
        if socket_.status != 101:
            raise Stop(f"the live socket answered HTTP {socket_.status}")
        socket_.send({"t": "auth", "token": who.token})
        if not socket_.take("ok", 5):
            raise Stop(f"the live socket of {who.name} did not answer ok")
        if state:
            socket_.send({"t": "state", "s": state})
            self.barrier(socket_)
        return socket_

    def barrier(self, socket_):
        """Everything sent before this was handled when the pong is here."""
        socket_.send({"t": "ping"})
        return socket_.take("pong", 3) is not None

    # the old app's queue
    def queue_once(self, name, mode="casual", key=None, token=None, version="Subspace-1.2.0", players=2,
                   max_ping=120, address=None, send_name=True):
        socket_ = WS(self.site, "/v1/queue", address or self.addr())
        if socket_.status != 101:
            return {"t": "http", "status": socket_.status}
        message = {"t": "queue", "version": version, "max_ping": max_ping, "mode": mode, "players": players}
        if send_name:
            message["name"] = name
        if key is not None:
            message["key"] = key
        if token is not None:
            message["token"] = token
        socket_.send(message)
        got = socket_.take(None, 8, lambda m: m.get("t") in ("queued", "error"))
        socket_.send({"t": "cancel"})
        socket_.wait_closed(4)
        socket_.close()
        return got or {"t": "nothing"}

    def profile(self, body):
        return self.ask("POST", "/v1/profile", body)

    # rooms
    def room_open(self, body, address=None, token=None):
        return self.ask("POST", "/v1/friends/open", body, token=token, address=address)

    def bridge(self, reply):
        socket_ = self.ws(f"/friends/{reply['room']}?token={urllib.parse.quote(reply['token'])}")
        if socket_.status != 101:
            raise Stop(f"the room's launcher socket answered HTTP {socket_.status}")
        offer = socket_.take("feed", 4) or {}
        socket_.take("tickets", 4)
        return socket_, offer.get("feed") or {}

    def hello(self, socket_, seat=None, watch=None):
        message = {"t": "fs", "hello": 1, "u": secrets.token_hex(4), "feed": "on", "pc": 1}
        if watch:
            message["watch"] = watch
        socket_.send(message if seat is None else {"t": "from", "seat": seat, "m": message})

    def listed(self, names, seconds):
        """The list's row of the room with exactly these players, looked for this long; or None."""
        until = time.monotonic() + seconds
        while True:
            status, reply, _ = self.ask("GET", "/v1/watch")
            for row in reply.get("games", []):
                if row.get("players") == names:
                    return row
            if time.monotonic() >= until:
                return None
            time.sleep(0.6)

    def watch_ticket(self, name, by_id=False):
        status, reply, _ = self.ask("POST", "/api/multiplayer/ticket", {"watch_id" if by_id else "watch": name})
        return status, reply

    def pair_casual(self, first, second):
        """Two casual players matched as the launcher does it: (room, {name: room socket}, {name: offer})."""
        queues, ids = {}, {}
        for name in (first, second):
            queues[name] = self.ws("/v1/queue")
            queues[name].send({"t": "queue", "name": name, "version": "Subspace-9.9.9", "max_ping": 120,
                               "mode": "casual", "players": 2})
            queued = queues[name].take("queued", 6)
            if not queued:
                raise Stop(f"{name} was not queued: {queues[name].take(None, 0.1)}")
            ids[name] = queued["player"]
        probes, udps = {}, {}
        for name in (first, second):
            probes[name] = queues[name].take("probe", 25)
            if not probes[name]:
                raise Stop("the two casual players were not paired (no probe in 25 s)")
        for name in (first, second):
            udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            udp.bind(("127.0.0.1", 0))
            udp.settimeout(0.3)
            udps[name] = udp
            hello = json.dumps({"kind": "hello", "probe": probes[name]["id"], "secret": probes[name]["secret"],
                                "player": ids[name], "seq": 1}).encode()
            for _ in range(12):
                udp.sendto(hello, ("127.0.0.1", probes[name]["udp"]))
                try:
                    if json.loads(udp.recvfrom(2048)[0]).get("kind") == "hello-ack":
                        break
                except (socket.timeout, ValueError, OSError):
                    pass
        matches = {}
        for name in (first, second):
            queues[name].take("peer", 10)
            queues[name].send({"t": "probe-result", "id": probes[name]["id"], "ping": 3, "server": 1})
        for name in (first, second):
            matches[name] = queues[name].take("match", 15)
            if not matches[name]:
                raise Stop("no match message after the probe")
        for udp in udps.values():
            udp.close()
        room, seats, offers = matches[first]["room"], {}, {}
        for name in (first, second):
            status, reply, _ = self.ask("POST", "/api/multiplayer/ticket",
                                        {"dev": "subspace", "room": room, "player_id": matches[name]["player"],
                                         "name": "x"})
            if status != 200:
                raise Stop(f"no room ticket: {status} {reply}")
            seats[name] = self.ws(f"/room/{room}?ticket={urllib.parse.quote(reply['ticket'])}")
            welcome = seats[name].take("welcome", 5) or {}
            offers[name] = welcome.get("feed") or {}
        for queue in queues.values():
            queue.close()
        return room, seats, offers


# ---------------------------------------------------------------------------------------------
# The scenarios. Each gets a World; a Stop or any other error ends that scenario as one FAIL.

def s_status(w):
    status, reply, _ = w.ask("GET", "/v1/status")
    w.check(status == 200 and reply.get("accounts") == 1 and isinstance(reply.get("waiting"), int),
            'GET /v1/status keeps "waiting" and adds "accounts":1', f"{status} {reply}")


def s_guest(w):
    status, reply, _ = w.enter("Plain Guest")
    w.check(status == 200 and reply.get("name") == "Plain Guest" and reply.get("registered") is False
            and not reply.get("token"), "a name with no password enters as a guest: 200, registered false, no token",
            f"{status} {reply}")
    # The owner, 2026-12-25: a new guest name has 20 characters at most (it was 24).
    odd = ("Zo\u00eb \u2605 \u00c7a\u011f-" + "w" * 24)[:20]
    status, reply, _ = w.enter(odd)
    w.check(status == 200 and reply.get("registered") is False and reply.get("name") == odd,
            "a new guest name follows the rule (20 characters, not ASCII): accepted", f"{status} {reply}")
    # An app of before (1.2.0) never enters: it queues under its kept name, and 21 to 24 must go on playing.
    for count in (21, 24):
        got = w.queue_once("k" * count, "casual")
        w.check(got.get("t") == "queued",
                f"an app of before with a kept guest name of {count} characters still enters the casual queue", got)
    for bad, why in (("", "empty"), ("x" * 21, "21 characters, new since 2026-12-25"), ("x" * 24, "24 characters"),
                     ("x" * 25, "25 characters"), ("tab\there", "a control character")):
        status, reply, _ = w.enter(bad)
        w.check(status == 400 and reply.get("code") == "bad-name" and reply.get("error"),
                f"enter with a bad name ({why}): 400 bad-name with a text", f"{status} {reply}")
    status, reply, _ = w.ask("POST", "/v1/account/enter", None)
    w.check(status == 400, "enter with no body: 400", f"{status} {reply}")
    for path, method in (("/v1/social/friends", "GET"),):
        status, reply, _ = w.ask(method, path)
        w.check(status == 401 and reply.get("code") == "signin",
                "a guest (no token) has no friends list: 401 signin", f"{status} {reply}")
    for action in ("add", "accept", "decline", "remove", "block", "unblock", "search"):
        body = {"q": "plain"} if action == "search" else {"name": "Plain Guest"}
        status, reply, _ = w.ask("POST", "/v1/social/" + action, body)
        w.check(status == 401 and reply.get("code") == "signin", f"a guest cannot call /v1/social/{action}: 401 signin",
                f"{status} {reply}")
    status, reply, _ = w.enter("Plain Guest", new_password())
    w.note("enter with a password for a name nobody registered", f"{status} {reply}")
    w.check(not reply.get("token"), "a password typed for an unregistered name gives no token", f"{status} {reply}")


def s_register_rules(w):
    good = ("Ab", "Kd" + "w" * 17 + "7", "Kip_Vance-2.go", "9 Lives")
    for name in good:
        status, reply, raw = w.register(name, new_password())
        w.check(status == 201 and reply.get("name") == name and isinstance(reply.get("token"), str)
                and len(reply.get("token", "")) >= 40, f"register a good name ({len(name)} characters): 201, name, token",
                f"{status} {reply.get('name')!r} {reply.get('error')!r}")
        if reply.get("token"):
            TOKENS.append(reply["token"])
        w.registered[id_key(name)] = name
    bad = (("Q", "1 character"), ("Hx" + "v" * 19, "21 characters"), ("_Lead", "starts with _"),
           ("Trail-", "ends with -"), ("Trail.", "ends with ."), ("Zo\u00eb Vant", "not ASCII"),
           ("Semi;colon", "a character outside the set"), ("tab\tname", "a control character"), ("-.", "no letter or digit"))
    for name, why in bad:
        status, reply, _ = w.register(name, new_password())
        w.check(status == 400 and reply.get("code") == "bad-name" and not reply.get("token"),
                f"register a name that cannot be registered ({why}): 400 bad-name", f"{status} {reply}")
    for name in ("admin", "Admin", "MODERATOR", "guest", "Player", "Subspace", "system", "server", "mod"):
        status, reply, _ = w.register(name, new_password())
        w.check(status in (400, 409) and not reply.get("token"), f"the reserved name {name!r} cannot be registered",
                f"{status} {reply}")
    status, reply, _ = w.register("Ad-min", new_password())
    w.note("register 'Ad-min' (a reserved word with a mark in it)", f"{status} {reply.get('code')}")
    for password, why in ((new_password(4), "4 characters"), (new_password(129), "129 characters"), ("", "empty")):
        status, reply, _ = w.register("Pass Checkk", password)
        w.check(status == 400 and not reply.get("token"), f"register with a bad password ({why}): 400",
                f"{status} {reply.get('code')}")
    status, reply, _ = w.ask("POST", "/v1/account/register", {"name": "Pass Checkk"})
    w.check(status == 400, "register with no password: 400", f"{status} {reply}")
    status, reply, _ = w.ask("POST", "/v1/account/register", {"name": "Pass Checkk", "password": 12345678})
    w.check(status == 400, "register with a password that is a number, not text: 400", f"{status} {reply}")
    for name, length in (("Pass Fivee", 5), ("Pass Eightt", 8), ("Pass Hundd", 128)):
        password = new_password(length)
        status, reply, _ = w.register(name, password)
        ok = w.check(status == 201, f"register with a password of {length} characters: 201", f"{status} {reply.get('error')}")
        if ok:
            TOKENS.append(reply["token"])
            status, reply, _ = w.enter(name, password)
            w.check(status == 200 and reply.get("registered") is True, f"... and that password of {length} signs in",
                    f"{status} {reply.get('error')}")


def s_taken(w):
    first = w.account("Brindle Vox")
    second = w.account("Tamsin Burn")
    for name, why in (("Brindle Vox", "the same name"), ("brindle vox", "other case"), ("BRINDLE-VOX", "other marks"),
                      ("Brindlevox", "no space")):
        status, reply, _ = w.register(name, new_password())
        w.check(status == 409 and reply.get("code") == "taken" and not reply.get("token"),
                f"name taken ({why}): 409 taken", f"{status} {reply}")
    for name, why in (("Br1ndle Vox", "1 for i"), ("Brindle V0x", "0 for o"), ("Brlndle Vox", "l for i"),
                      ("Tam5in Burn", "5 for s"), ("Tamsin Bum", "m for rn")):
        status, reply, _ = w.register(name, new_password())
        w.check(status == 201 and reply.get("name") == name and bool(reply.get("token")),
                f"a look-alike of a registered name ({why}) is allowed (the owner, 2026-12-24 night): 201, a name of its own",
                f"{status} {reply.get('code')} {reply.get('error')}")
        if reply.get("token"):
            TOKENS.append(reply["token"])
            w.registered[id_key(name)] = name
    status, reply, _ = w.register("Brindle Vex", new_password())
    w.check(status == 201, "a name that only resembles it by one other letter is free: 201", f"{status} {reply.get('error')}")
    if status == 201:
        TOKENS.append(reply["token"])
    status, reply, _ = w.enter(first.name, first.password)
    w.check(status == 200, "the first account still signs in after the refused tries", f"{status} {reply.get('error')}")
    del second


def s_signin(w):
    who = w.account("Dalen Quay")
    status, reply, raw = w.enter(who.name, who.password)
    token = reply.get("token", "")
    w.check(status == 200 and reply.get("registered") is True and reply.get("name") == who.name and len(token) >= 40
            and token != who.token, "sign in: 200, registered true, the name, a new token", f"{status} {reply.get('error')}")
    w.check(who.password.encode() not in raw, "the sign-in answer does not hold the password")
    status, reply, _ = w.enter(who.name)
    w.check(status == 401 and reply.get("code") == "password" and not reply.get("token"),
            "a registered name without a password: 401 password", f"{status} {reply}")
    status, reply, _ = w.enter("dalen-quay")
    w.check(status == 401 and reply.get("code") == "password",
            "the same name typed with other case and marks, no password: 401 password (not a guest)", f"{status} {reply}")
    status, reply, _ = w.enter(who.name, new_password())
    w.check(status == 401 and reply.get("code") == "password" and not reply.get("token"),
            "a wrong password: 401 password", f"{status} {reply}")
    status, reply, _ = w.enter("DALEN QUAY", who.password)
    w.check(status == 200 and reply.get("name") == who.name and reply.get("token"),
            "the name in other case with the right password signs in and answers the account's own spelling",
            f"{status} {reply.get('name')!r} {reply.get('error')!r}")
    statuses = [w.token_status(token, who.address) for _ in range(3)]
    w.check(statuses == [200, 200, 200], "the token works again and again (3 calls)", statuses)
    w.check(w.token_status(who.token, who.address) == 200, "the token from Register works too")
    status, reply, _ = w.ask("GET", "/v1/social/friends", token="not-a-token-" + secrets.token_urlsafe(24))
    w.check(status == 401 and reply.get("code") == "signin", "a made-up token: 401 signin", f"{status} {reply}")
    status, reply, _ = ask_raw(w.site, "GET", "/v1/social/friends?token=" + urllib.parse.quote(token), address=w.addr())
    w.check(status == 401, "a token in the URL is not taken: 401", f"{status} {reply}")
    status, reply, _ = w.ask("GET", "/v1/social/friends", token=token[:-2])
    w.check(status == 401, "a token cut short: 401", f"{status} {reply}")
    status, reply, _ = w.profile({"name": who.name})
    w.check(status == 200 and reply.get("rating") == START_RATING and reply.get("wins") == 0 and reply.get("losses") == 0,
            "POST /v1/profile by name (no token): the start rating of a new account", f"{status} {reply}")


def s_signout_sessions(w):
    who = w.account("Hale Dunmuir")
    status, reply, _ = w.enter(who.name, who.password)
    other = reply.get("token", "")
    status, reply, _ = w.ask("POST", "/v1/account/signout", {}, token=other, address=who.address)
    w.check(status == 200, "sign out (body {}): 200", f"{status} {reply}")
    w.check(w.token_status(other, who.address) == 401, "the signed-out token is dead: 401")
    w.check(w.token_status(who.token, who.address) == 200, "the account's other token still works")
    status, reply, _ = w.ask("POST", "/v1/account/signout", {}, address=who.address)
    w.note("sign out without a token (the contract does not say)", f"{status} {reply}")
    status, reply, _ = w.ask("POST", "/v1/account/signout", {}, token=other, address=who.address)
    w.note("sign out with a token that is already dead", f"{status} {reply}")
    status, reply, _ = w.enter(who.name, who.password)
    third = reply.get("token", "")
    status, reply, _ = w.ask("POST", "/v1/account/signout", None, token=third, address=who.address)
    after = w.token_status(third, who.address)
    w.note("sign out with NO body at all (the contract names no body field; the app must send what the server takes)",
           f"{status} {reply}; the token afterwards: {'dead' if after == 401 else 'STILL ALIVE'}")
    # eight sign-ins at the same moment: each is answered, or told to try again (503)
    statuses = []

    def one():
        statuses.append(w.enter(who.name, who.password)[0])

    threads = [threading.Thread(target=one) for _ in range(8)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join(30)
    w.check(len(statuses) == 8 and set(statuses) <= {200, 503} and statuses.count(200) >= 2,
            "8 sign-ins at the same moment: each answers 200 or 503 (2 hashes at a time), at least 2 get in", sorted(statuses))
    many = w.account("Juna Whitlaw")
    tokens = [many.token]
    for _ in range(8):
        status, reply, _ = w.enter(many.name, many.password, w.addr())
        if status != 200:
            raise Stop(f"sign-in number {len(tokens)} failed: {status} {reply}")
        tokens.append(reply["token"])
    alive = [w.token_status(token, many.address) == 200 for token in tokens]
    w.check(sum(alive) == 8 and alive[-1], "9 sign-ins of one account: 8 tokens live, the newest among them", alive)
    w.note("which of the 9 tokens was ended (True = alive, oldest first)", alive)


def s_password_change(w):
    who = w.account("Pell Avendish")
    status, reply, _ = w.enter(who.name, who.password)
    second = reply.get("token", "")
    fresh = new_password()
    status, reply, _ = w.ask("POST", "/v1/account/password", {"old": who.password, "new": fresh}, address=who.address)
    w.check(status == 401 and reply.get("code") == "signin", "change password without a token: 401 signin", f"{status} {reply}")
    status, reply, _ = w.ask("POST", "/v1/account/password", {"old": new_password(), "new": fresh}, token=who.token,
                             address=who.address)
    w.check(status == 401 and reply.get("code") == "password", "change password with a wrong old one: 401 password",
            f"{status} {reply}")
    status, reply, _ = w.ask("POST", "/v1/account/password", {"old": who.password, "new": new_password(4)},
                             token=who.token, address=who.address)
    w.check(status == 400, "change password to one of 4 characters: 400", f"{status} {reply}")
    w.check(w.token_status(second, who.address) == 200, "the refused changes ended no token")
    status, reply, raw = w.ask("POST", "/v1/account/password", {"old": who.password, "new": fresh}, token=who.token,
                               address=who.address)
    new_token = reply.get("token", "")
    w.check(status == 200 and len(new_token) >= 40 and new_token not in (who.token, second),
            "change password: 200 and one new token", f"{status} {reply.get('error')}")
    if new_token:
        TOKENS.append(new_token)
    w.check(fresh.encode() not in raw and who.password.encode() not in raw, "the answer holds neither password")
    w.check([w.token_status(t, who.address) for t in (who.token, second)] == [401, 401],
            "every token from before the change is dead")
    w.check(w.token_status(new_token, who.address) == 200, "the new token works")
    status, reply, _ = w.enter(who.name, who.password, w.addr())
    w.check(status == 401, "the old password no longer signs in: 401", f"{status} {reply}")
    status, reply, _ = w.enter(who.name, fresh, w.addr())
    w.check(status == 200 and reply.get("token"), "the new password signs in", f"{status} {reply.get('error')}")


def s_limits_signin(w):
    # 5 fails per name and address
    who = w.account("Vesna Albrand")
    bad_place, other_place = w.addr(), w.addr()
    statuses = [w.enter(who.name, new_password(), bad_place)[0] for _ in range(6)]
    w.check(statuses == [401] * 5 + [429], "5 wrong passwords for one name from one address: 401 each, the 6th try 429",
            statuses)
    status, reply, _ = w.enter(who.name, who.password, bad_place)
    w.check(status == 429 and not reply.get("token"), "... then the right password from that address is refused too: 429",
            f"{status} {reply}")
    status, reply, _ = w.enter(who.name, who.password, other_place)
    w.check(status == 200 and reply.get("token"),
            "... but the owner signs in from another address (nobody can lock a name)", f"{status} {reply.get('error')}")
    w.check(w.token_status(who.token, who.address) == 200, "... and the owner's token kept working")
    # 20 fails per address
    five = [w.account(name) for name in ("Bexley Tutt", "Cadwyn Hale", "Dabney Wex", "Edda Plutt", "Fenwyck Gad")]
    place = w.addr()
    statuses = [w.enter(account.name, new_password(), place)[0] for account in five for _ in range(4)]
    w.check(statuses == [401] * 20, "20 wrong passwords from one address, 4 for each of 5 names: 401 each", statuses)
    extra = w.account("Gytha Penn")
    status, reply, _ = w.enter(extra.name, extra.password, place)
    w.check(status == 429, "... the 21st try from that address is 429, even with a right password for a new name",
            f"{status} {reply}")
    status, reply, _ = w.enter(extra.name, extra.password, w.addr())
    w.check(status == 200, "... and that account signs in from another address", f"{status} {reply.get('error')}")
    # 50 per name in an hour
    target = w.account("Hadwyn Tulk")
    statuses = []
    for _ in range(13):
        place = w.addr()
        statuses += [w.enter(target.name, new_password(), place)[0] for _ in range(4)]
    w.check(statuses[:50] == [401] * 50 and statuses[50:] == [429, 429],
            "50 wrong passwords for one name from 13 addresses: 401 each, the 51st and 52nd 429",
            f"401 x {statuses.count(401)}, 429 x {statuses.count(429)}, first 429 at try {statuses.index(429) + 1 if 429 in statuses else 0}")
    w.check(w.token_status(target.token, target.address) == 200, "... the owner's token still works")
    status, reply, _ = w.enter(target.name, target.password, w.addr())
    w.note("after 50 fails for a name, the right password from a new address", f"{status} {reply.get('code')}")
    # 3 registrations per address in an hour
    place = w.addr()
    statuses = []
    for name in ("Uwe Addeck", "Uwe Baddeck", "Uwe Caddeck", "Uwe Daddeck"):
        status, reply, _ = w.register(name, new_password(), place)
        statuses.append(status)
        if reply.get("token"):
            TOKENS.append(reply["token"])
    w.check(statuses == [201, 201, 201, 429], "4 registrations from one address: 201, 201, 201, 429", statuses)
    status, reply, _ = w.register("Uwe Daddeck", new_password(), w.addr())
    w.check(status == 201, "... the refused name registers from another address", f"{status} {reply.get('error')}")
    # a limit answer has the error shape
    status, reply, _ = w.enter(who.name, who.password, bad_place)
    w.check(status == 429 and reply.get("error"), "a 429 answer has an error text", f"{status} {reply}")


def s_queue(w):
    who = w.account("Wyck Tanager")
    for mode, key in (("casual", None), ("ranked", ranked_key("wyck old"))):
        got = w.queue_once(who.name, mode, key)
        w.check(got.get("t") == "error" and got.get("error") == PASSWORD_NOW,
                f"an old app typing a registered name in the {mode} queue is told the name has a password now", got)
    got = w.queue_once("WYCK-TANAGER", "casual")
    w.check(got.get("t") == "error" and got.get("error") == PASSWORD_NOW,
            "the same name in other case and marks is refused in the queue too", got)
    got = w.queue_once(who.name, "casual", token=who.token)
    w.check(got.get("t") == "queued" and got.get("mode") == "casual", "casual queue with the token: queued", got)
    got = w.queue_once(who.name, "ranked", token=who.token)
    w.check(got.get("t") == "queued" and got.get("rating") == START_RATING and got.get("wins") == 0,
            "ranked queue with the token and no key: queued at the start rating", got)
    got = w.queue_once("Somebody Else", "casual", token=who.token)
    w.check(got.get("t") == "queued", "a token with another typed name: queued (the account's name is used)", got)
    got = w.queue_once("", "casual", token=who.token, send_name=False)
    w.note("a token with no name field in the queue message", got)
    got = w.queue_once(who.name, "casual", token="made-up-" + secrets.token_urlsafe(24))
    w.check(got.get("t") == "error", "a registered name with a made-up token: not queued", got)
    got = w.queue_once("Ranked Guest", "ranked")
    w.check(got.get("t") == "queued" and got.get("rating") == START_RATING,
            "a guest in the ranked queue without a key: queued, the row found by name", got)
    again = w.queue_once("Ranked Guest", "ranked")
    w.check(again.get("t") == "queued", "... and anyone typing that guest name again plays on the same row", again)
    status, reply, _ = w.profile({"name": "Ranked Guest"})
    w.check(status == 200 and reply.get("rating") == START_RATING, "POST /v1/profile by a guest's name answers", f"{status} {reply}")
    got = w.queue_once("Old Style", "ranked", ranked_key("old style"))
    w.check(got.get("t") == "queued" and got.get("rating") == START_RATING,
            "an old app with a key and a free name: queued as today", got)
    got = w.queue_once("Old Style", "ranked", ranked_key("old style other"))
    w.check(got.get("t") == "error" and got.get("error") == OLD_TAKEN,
            'another key typing that name: "Name already registered." as today', got)
    status, reply, _ = w.register("Old Style", new_password())
    w.check(status == 201, "the old ranked name can be registered by whoever comes first (names are freed)",
            f"{status} {reply.get('error')}")
    if status == 201:
        TOKENS.append(reply["token"])
        got = w.queue_once("Old Style", "ranked", ranked_key("old style"))
        w.check(got.get("error") == PASSWORD_NOW, "... and its old key is then told the name has a password now", got)
        got = w.queue_once("Old Style Two", "ranked", ranked_key("old style"))
        w.check(got.get("t") == "queued" and got.get("rating") == START_RATING,
                "... under another name that key is queued at the start rating", got)
        status, reply, _ = w.profile({"name": "Old Style"})
        w.check(status == 200 and reply.get("rating") == START_RATING, "... and the registered row was not renamed by the key",
                f"{status} {reply}")


def s_friends(w):
    a, b, c, d = (w.account(name) for name in ("Anselm Vey", "Bethan Kyle", "Caddock Hume", "Delwyn Tap"))
    e, f = w.account("Ebba Quist"), w.account("Fenwick Lyle")
    w.enter("Guest Wanders")
    w.queue_once("Guest Wanders", "ranked")
    status, friends, r_in, r_out, raw = w.lists(a)
    w.check(status == 200 and raw.get("friends") == [] and r_in == [] and r_out == [] and "requests_in" in raw
            and "requests_out" in raw, "a new account's lists: friends, requests_in, requests_out, all empty", raw)
    status, reply, _ = w.social(a, "add", "Nobody Has This")
    w.check(status == 404 and reply.get("code") == "no-account", "add a name nobody has: 404 no-account", f"{status} {reply}")
    status, reply, _ = w.social(a, "add", "Guest Wanders")
    w.check(status == 404 and reply.get("code") == "no-account", "add a guest's name: 404 no-account (guests have no friends)",
            f"{status} {reply}")
    status, reply, _ = w.social(a, "add", a.name)
    w.check(status != 200, "add yourself: refused", f"{status} {reply}")
    status, reply, _ = w.ask("POST", "/v1/social/add", {"name": b.name})
    w.check(status == 401 and reply.get("code") == "signin", "add without a token: 401 signin", f"{status} {reply}")
    status, reply, _ = w.social(a, "add", b.name)
    w.check(status == 200 and reply == {}, "add a registered name: 200 {}", f"{status} {reply}")
    _, fa, ia, oa, _ = w.lists(a)
    _, fb, ib, ob, _ = w.lists(b)
    w.check(not fa and not fb and oa == [b.name] and ib == [a.name] and not ia and not ob,
            "a request, not a friendship: it is in the sender's requests_out and the other's requests_in",
            f"a: {list(fa)} {ia} {oa}; b: {list(fb)} {ib} {ob}")
    status, reply, _ = w.social(b, "decline", a.name)
    _, fa, ia, oa, _ = w.lists(a)
    _, fb, ib, ob, _ = w.lists(b)
    w.check(status == 200 and not (fa or fb or ia or oa or ib or ob), "decline: 200, the request is gone on both sides",
            f"{status} a: {list(fa)} {ia} {oa}; b: {list(fb)} {ib} {ob}")
    # review SEC-4: who was declined cannot ask the same player again at once (10 days); the answer does not say so
    status, reply, _ = w.social(a, "add", b.name)
    _, fa, ia, oa, _ = w.lists(a)
    _, fb, ib, ob, _ = w.lists(b)
    w.check(status == 200 and reply == {} and not (fa or fb or ia or oa or ib or ob),
            "asking again after a decline: answered 200 {} like any add, and no request reaches the one who declined",
            f"{status} {reply} a: {list(fa)} {ia} {oa}; b: {list(fb)} {ib} {ob}")
    status, reply, _ = w.social(b, "add", a.name)
    _, fa, ia, oa, _ = w.lists(a)
    _, fb, ib, ob, _ = w.lists(b)
    w.check(status == 200 and ia == [b.name] and ob == [a.name] and not (fa or fb),
            "the one who declined can still ask the other", f"{status} a: {list(fa)} {ia} {oa}; b: {list(fb)} {ib} {ob}")
    status, reply, _ = w.social(a, "accept", b.name)
    _, fa, ia, oa, _ = w.lists(a)
    _, fb, ib, ob, _ = w.lists(b)
    w.check(status == 200 and list(fa) == [b.name] and list(fb) == [a.name] and not (ia or oa or ib or ob),
            "accept: both have the other as a friend, no request is left",
            f"{status} a: {list(fa)} {ia} {oa}; b: {list(fb)} {ib} {ob}")
    w.check(fa.get(b.name, {}).get("state") == "offline" and "watch_id" not in fa.get(b.name, {}),
            'a friend with no app connected has state "offline" and no watch_id', fa)
    w.social(e, "add", f.name)
    status, reply, _ = w.social(f, "accept", e.name)
    w.social(f, "remove", e.name)
    status2, reply2, _ = w.social(e, "add", f.name)
    _, _, in_f, _, _ = w.lists(f)
    _, _, _, out_e, _ = w.lists(e)
    w.check(status == 200 and status2 == 200 and reply2 == {} and not in_f and not out_e,
            "a removed friend cannot ask the remover again at once (10 days); the answer is 200 {}", f"{status2} {reply2} {in_f} {out_e}")
    status, reply, _ = w.social(f, "add", e.name)
    _, _, in_e, _, _ = w.lists(e)
    w.check(status == 200 and in_e == [f.name], "... and the remover can ask them", f"{status} {in_e}")
    w.social(c, "add", d.name)
    status, reply, _ = w.social(d, "add", c.name)
    _, fc, ic, oc, _ = w.lists(c)
    _, fd, id_, od, _ = w.lists(d)
    w.check(status == 200 and list(fc) == [d.name] and list(fd) == [c.name] and not (ic or oc or id_ or od),
            "two requests that cross make a friendship without an accept", f"{status} c: {list(fc)} {ic} {oc}; d: {list(fd)} {id_} {od}")
    status, reply, _ = w.social(a, "remove", b.name)
    _, fa, _, _, _ = w.lists(a)
    _, fb, _, _, _ = w.lists(b)
    w.check(status == 200 and not fa and not fb, "Remove takes each off the other's list", f"{status} a: {list(fa)} b: {list(fb)}")
    w.social(a, "add", c.name)
    status, reply, _ = w.social(a, "remove", c.name)
    _, _, ia, oa, _ = w.lists(a)
    _, fc, ic, _, _ = w.lists(c)
    w.check(status == 200 and not oa and a.name not in ic, "Remove on a request you sent cancels it", f"{status} {oa} {ic}")
    status, reply, _ = w.social(b, "accept", d.name)
    _, fb, _, _, _ = w.lists(b)
    w.check(d.name not in fb, "accept with no request behind it makes no friendship", f"{status} {reply} {list(fb)}")
    w.note("accept with no request behind it answers", f"{status} {reply}")
    status, reply, _ = w.social(b, "add", "ANSELM-VEY")
    _, _, ia, _, _ = w.lists(a)
    w.note("add by the name in other case and marks", f"{status} {reply}; the other's requests_in: {ia}")


def s_avatar(w):
    """The avatar: the number of a picture of the game's own friend list, kept with the account."""
    a, b, c, d = (w.account(name) for name in ("Avril Stenn", "Brace Halden", "Cilla Munt", "Dag Ulven"))

    def put(who, value, token=None):
        status, reply, _ = w.ask("POST", "/v1/account/avatar", {"avatar": value},
                                 token=who.token if token is None else token, address=who.address)
        return status, reply

    status, reply, _ = w.enter(a.name, a.password, a.address)
    w.check(status == 200 and reply.get("avatar") == 0 and reply.get("registered") is True,
            "the registered sign-in reply carries the avatar; a new account has 0", f"{status} {sorted(reply)}")
    status, reply, _ = w.enter("Guest Avatarless")
    w.check(status == 200 and reply == {"name": "Guest Avatarless", "registered": False},
            "a guest's enter reply is as before: no avatar in it", f"{status} {reply}")
    got = [put(a, value) for value in (78, 999, 0, 22)]
    w.check(got == [(200, {"avatar": value}) for value in (78, 999, 0, 22)],
            "POST /v1/account/avatar: 0 to 78 and 999 are kept, and answered back", got)
    got = [(status, reply.get("code")) for status, reply in (put(a, value) for value in (-1, 79, 998, 1000, "22", 22.5, True, None))]
    w.check(got == [(400, "bad-avatar")] * 8, "... any other number, a text, a fraction or true: 400 bad-avatar", got)
    status, reply = put(a, 5, token="")
    w.check(status == 401 and reply.get("code") == "signin", "... without a token: 401 signin", f"{status} {reply}")
    status, reply, _ = w.enter(a.name, a.password, a.address)
    w.check(status == 200 and reply.get("avatar") == 22, "... a refused number changed nothing: the sign-in reply still says 22",
            f"{status} {reply.get('avatar')}")
    w.befriend(a, b)
    w.social(c, "add", a.name)
    w.social(a, "add", d.name)
    sets = [put(b, 30)[0], put(c, 41)[0], put(d, 999)[0]]
    status, friends, r_in, r_out, raw = w.lists(a)
    w.check(sets == [200] * 3 and status == 200 and friends.get(b.name, {}).get("avatar") == 30 and raw.get("avatar") == 22
            and r_in == [c.name] and r_out == [d.name] and raw.get("request_avatars") == {c.name: 41, d.name: 999},
            "the friends list: each friend's avatar, the caller's own at the top, and request_avatars for those who "
            "asked or were asked; the request lists stay plain names", raw)
    status, friends, _, _, raw = w.lists(b)
    w.check(status == 200 and friends.get(a.name, {}).get("avatar") == 22 and raw.get("avatar") == 30,
            "... and the friend sees the first one's", raw)


def s_chat(w):
    """Chat from friend to friend over the live socket: passed on, answered, limited, kept nowhere."""
    a, b, c, s = (w.account(name) for name in ("Alder Finch", "Birch Olsen", "Cedar Pyle", "Strange Quill"))
    w.befriend(a, b)
    w.befriend(a, c)

    def live(who, chat=True, state=None):
        sock = w.ws("/v1/social/live", who.address)
        sock.send({"t": "auth", "token": who.token, **({"chat": 1} if chat else {})})
        ok = sock.take("ok", 5)
        if not ok:
            raise Stop(f"the live socket of {who.name} did not answer ok")
        if state:
            sock.send({"t": "state", **state})
        w.barrier(sock)
        return sock, ok

    count = [0]

    def say(sock, to, text):
        count[0] += 1
        sock.send(json.dumps({"t": "chat", "n": count[0], "to": to, "text": text}, ensure_ascii=False).encode())
        reply = sock.take("chat-result", 3, lambda message: message.get("n") == count[0])
        return reply and reply.get("r")

    one, ok = live(a)
    w.check(ok.get("chat") == 1, "the ok of the live socket says that the server has chat", ok)
    w.check(say(one, b.name, "chat-e2e-offline") == "offline", "chat to a friend who is not online: offline")
    two, _ = live(b)
    result, got = say(one, b.name.upper(), "chat-e2e-hello 👋 <i>x</i>"), two.take("chat", 3)
    w.check(result == "sent" and got == {"t": "chat", "from": a.name, "text": "chat-e2e-hello 👋 <i>x</i>"},
            "a line reaches the friend as typed, with the sender's name; the sender is told sent", f"{result} {got}")
    result, got = say(two, a.name, "chat-e2e-back"), one.take("chat", 3)
    w.check(result == "sent" and (got or {}).get("text") == "chat-e2e-back", "... and the other way", f"{result} {got}")
    two.send({"t": "state", "s": "idle", "game": True})
    w.barrier(two)
    result, got = say(one, b.name, "chat-e2e-in-game"), two.take("chat", 3)
    _, friends, _, _, _ = w.lists(a)
    w.check(result == "in-game" and got and friends.get(b.name, {}).get("state") == "idle",
            "a friend whose app says that a game program runs (a replay): the line is passed on, the sender is told "
            "in-game; the friends list does not call it a match", f"{result} {got} {friends.get(b.name)}")
    two.send({"t": "state", "s": "idle"})
    w.barrier(two)
    stranger, _ = live(s)
    w.check(say(stranger, a.name, "chat-e2e-stranger") == "offline" and say(one, s.name, "chat-e2e-to-stranger") == "offline"
            and not one.none("chat", 0.5) and not stranger.none("chat", 0.1),
            "somebody who is no friend is answered offline and nothing arrives, either way")
    old, _ = live(c, chat=False)
    w.check(say(one, c.name, "chat-e2e-old") == "old-app" and not old.none("chat", 0.5),
            "a friend whose app does not know chat: old-app, and it is sent nothing")
    w.check([say(one, b.name, text) for text in ("x" * 201, "", 7)] == ["bad"] * 3 and not two.none("chat", 0.3),
            "201 characters, no text and a number: bad, nothing arrives")
    time.sleep(10.5)
    results = [say(one, b.name, f"chat-e2e-fast {turn}") for turn in range(14)]
    arrived = len(two.none("chat", 0.6))
    w.check(results == ["sent"] * 12 + ["limit"] * 2 and arrived == 12 and w.barrier(one),
            "12 lines in 10 seconds go through, the next are answered limit; the connection stays",
            f"{results} {arrived}")
    w.social(b, "remove", a.name)
    time.sleep(10.5)
    w.check(say(one, b.name, "chat-e2e-removed") == "offline" and not two.none("chat", 0.5),
            "after a remove: offline, nothing arrives")
    found = []
    for base, _, names in os.walk(w.server.data):
        for name in names:
            with open(os.path.join(base, name), "rb") as stream:
                if b"chat-e2e-" in stream.read():
                    found.append(name)
    with open(w.server.log_path, "rb") as stream:
        log_text = stream.read()
    w.check(not found and b"chat-e2e-" not in log_text and b'"social_chat"' in log_text,
            "no chat line is in any file of the server or in its log; the log has the outcomes", str(found))


def s_block(w):
    e, f, g = (w.account(name) for name in ("Elspeth Wynn", "Fabben Yule", "Gwylla Pate"))
    w.befriend(e, f)
    live_f = w.live(f)
    live_e = w.live(e)
    _, fe, _, _, _ = w.lists(e)
    w.check(fe.get(f.name, {}).get("state") == "idle", "before the block the friend is seen online (idle)", fe)
    status, reply, _ = w.social(f, "block", e.name)
    w.check(status == 200, "block: 200", f"{status} {reply}")
    _, fe, _, _, _ = w.lists(e)
    seen = fe.get(f.name, {}).get("state", "not in the list")
    w.check(seen in ("offline", "not in the list"), "a blocked account sees the one who blocked it offline", fe)
    w.note("the blocked account's list after the block shows the blocker as", seen)
    live_e.send({"t": "invite", "to": [f.name], "watch": False})
    result = live_e.take("result", 4) or {}
    came = live_f.none("invited", 1.2)
    w.check(not came and result.get("r") not in ("sent", "accepted"),
            "an invitation from a blocked account does not reach the one who blocked it", f"{result} {came}")
    status, reply, _ = w.social(f, "block", g.name)
    status, reply, _ = w.social(g, "add", f.name)
    _, _, in_f, _, _ = w.lists(f)
    w.check(g.name not in in_f, "a blocked account's request does not show in the blocker's Requests", in_f)
    w.note("add by a blocked account answers", f"{status} {reply}")
    status, reply, _ = w.social(f, "block", "Nobody Has This")
    w.check(status == 404 and reply.get("code") == "no-account", "block a name nobody has: 404 no-account", f"{status} {reply}")
    status, reply, _ = w.social(f, "unblock", e.name)
    w.check(status == 200, "unblock: 200", f"{status} {reply}")
    _, fe, _, _, _ = w.lists(e)
    w.note("after unblock the once blocked account's list shows", {name: entry.get("state") for name, entry in fe.items()})


def s_search(w):
    me = w.account("Quenby Vasht")
    safe = "abcdefghjkptuvwxyz"
    pool = [w.account(f"Zekbat {safe[index // 18]}{safe[index % 18]}") for index in range(22)]
    exact, starts = w.account("Ekba"), w.account("Ekbat Prime")
    w.account("Or"), w.account("Forgotten")
    w.enter("Forlund Guest")
    w.queue_once("Forlund Guest", "ranked")

    def search(q, token=me.token):
        status, reply, _ = w.ask("POST", "/v1/social/search", {"q": q}, token=token, address=me.address)
        return status, reply.get("names"), reply.get("more"), reply

    status, names, more, raw = search("or")
    w.check(status == 200 and names and names[0] == "Or" and "Forgotten" in names and not more,
            'the owner\'s example: "or" finds "Or" (first, the exact one) and "Forgotten"', f"{status} {raw}")
    status, names, more, raw = search("ekba")
    w.check(status == 200 and isinstance(names, list) and len(names) == 20 and more is True,
            "24 names hold the text: 20 come back and more is true", f"{status} {len(names or [])} {more}")
    w.check(bool(names) and names[0] == exact.name and names[1] == starts.name,
            "the exact name is first, then the one that starts with the text", (names or [])[:3])
    w.check(bool(names) and all(isinstance(name, str) and "ekba" in name.lower() for name in names),
            "every result is a name that holds the text", names)
    status, upper, _, _ = search("EKBA")
    w.check(status == 200 and upper == names, "case is ignored: the same answer for EKBA", upper)
    status, names, more, raw = search("forl")
    w.check(status == 200 and names == [] and not more, "a guest's name is not found", f"{status} {raw}")
    status, names, more, raw = search("qqzzqq")
    w.check(status == 200 and names == [] and more is False, "nothing holds the text: an empty list, more false", f"{status} {raw}")
    for q, why in (("e", "1 character"), ("e" * 21, "21 characters"), ("", "empty")):
        status, names, more, raw = search(q)
        w.check(status == 400, f"a search text of {why}: 400", f"{status} {raw}")
    status, reply, _ = w.ask("POST", "/v1/social/search", {"q": "ekba"})
    w.check(status == 401 and reply.get("code") == "signin", "search without a token: 401 signin (no name listing for anyone)",
            f"{status} {reply}")
    status, names, more, raw = search("quenby")
    w.note("whether a search finds your own name", names)
    return pool


def s_social_limits(w, pool=None):
    pool = pool or [w.account(f"Wubbat {letter}{letter}") for letter in "abcdefghjkptuvwxyzabc"[:21]]
    adder = w.account("Hjalte Beck")
    statuses = [w.social(adder, "add", target.name)[0] for target in pool[:21]]
    w.check(statuses[:20] == [200] * 20 and statuses[20] in (409, 429),
            "20 requests go out, the 21st is refused (20 open requests / 20 adds an hour)", statuses)
    _, _, _, out, _ = w.lists(adder)
    w.check(len(out) == 20, "... and 20 are in requests_out", len(out))
    asker = w.account("Jytte Dahl")
    statuses = [w.token_status(asker.token, asker.address) for _ in range(13)]
    w.check(statuses == [200] * 12 + [429], "GET /v1/social/friends 13 times in a minute: 12 answer, the 13th is 429", statuses)
    seeker = w.account("Kaj Uhde")
    statuses = [w.ask("POST", "/v1/social/search", {"q": "zekb"}, token=seeker.token, address=seeker.address)[0]
                for _ in range(31)]
    w.check(statuses == [200] * 30 + [429], "31 searches in a minute: 30 answer, the 31st is 429",
            f"200 x {statuses.count(200)}, 429 x {statuses.count(429)}")


def s_live_presence(w):
    a, b, c = (w.account(name) for name in ("Lavan Hythe", "Maddec Pugh", "Nye Tavett"))
    w.befriend(a, b)
    bad = w.ws("/v1/social/live")
    if bad.status != 101:
        raise Stop(f"the live socket answered HTTP {bad.status}")
    bad.send({"t": "auth", "token": "made-up-" + secrets.token_urlsafe(24)})
    w.check(bad.take("ok", 2) is None and bad.wait_closed(4), "a live socket with a made-up token gets no ok and is closed")
    first = w.ws("/v1/social/live")
    first.send({"t": "ping"})
    w.check(first.take("ok", 1) is None and first.wait_closed(7),
            "a live socket whose first message is not auth is closed", list(first.inbox))
    live_a = w.live(a)
    _, fb, _, _, _ = w.lists(b)
    w.check(fb.get(a.name, {}).get("state") == "idle", "a friend whose app is connected and idle shows as idle", fb)
    for state in ("match", "room"):
        live_a.send({"t": "state", "s": state})
        w.barrier(live_a)
        _, fb, _, _, _ = w.lists(b)
        w.check(fb.get(a.name, {}).get("state") == state and "watch_id" not in fb.get(a.name, {}),
                f'the state the friend\'s app reports ("{state}") is what the list shows; no watch_id without a listed game', fb)
    live_a.send({"t": "state", "s": "flying"})
    w.check(w.barrier(live_a), "an unknown state word does not end the socket")
    _, fb, _, _, _ = w.lists(b)
    w.check(fb.get(a.name, {}).get("state") in STATES, "... and the list still shows one of offline, idle, room, match", fb)
    live_a.send({"t": "ping"})
    w.check(live_a.take("pong", 3) is not None, "ping is answered with pong")
    live_c = w.live(c)
    w.social(c, "add", a.name)
    pushed = live_a.take("request", 4)
    w.check(bool(pushed) and pushed.get("from") == c.name, "a request arrives on the live socket: request{from}", pushed)
    w.social(a, "accept", c.name)
    w.check(live_c.take("changed", 4) is not None, 'the sender is told "changed" when the request is accepted')
    w.social(a, "remove", c.name)
    w.note('"changed" to the other side after Remove', live_c.take("changed", 3))
    second = w.live(a, state=None)
    w.check(live_a.wait_closed(4), "a new socket with the same token takes the old one's place (the old one is closed)")
    w.check(w.barrier(second), "... and the new one works")
    second.close()
    seen = None
    for _ in range(4):
        time.sleep(0.7)
        _, fb, _, _, _ = w.lists(b)
        seen = fb.get(a.name, {}).get("state")
        if seen == "offline":
            break
    w.check(seen == "offline", "the friend shows as offline soon after the app's socket closed", seen)


def results_of(socket_, name, seconds=4.0):
    return socket_.take("result", seconds, lambda m: m.get("to") == name) or {}


def s_live_invite(w):
    a, b, c, d, e = (w.account(name) for name in ("Odwin Pryce", "Pavel Strutt", "Quill Abney", "Radek Thule", "Sunniva Gant"))
    for friend in (b, c, d, e):
        w.befriend(a, friend)
    la, lb, lc, ld, le = (w.live(account) for account in (a, b, c, d, e))
    # one friend, accept, the code
    la.send({"t": "invite", "to": [b.name], "watch": False})
    invited = lb.take("invited", 4) or {}
    sent = results_of(la, b.name)
    w.check(invited.get("from") == a.name and invited.get("watch") is False and "id" in invited and
            invited.get("seconds") == 60, "the invited friend gets invited{id, from, watch, seconds}: 60 s", invited)
    w.check(sent.get("r") == "sent" and "id" in sent, "the inviter is told at once: result sent", sent)
    lb.send({"t": "answer", "id": invited.get("id"), "accept": True})
    accepted = results_of(la, b.name)
    w.check(accepted.get("r") == "accepted", "on Accept the inviter gets result accepted", accepted)
    code = new_host_code()
    la.send({"t": "host-code", "id": sent.get("id"), "code": code})
    join = lb.take("join", 4) or {}
    w.check(join.get("code") == code and join.get("watch") is False,
            "the inviter's host code reaches the friend who accepted: join{id, code, watch}",
            {key: ("<the code>" if value == code else value) for key, value in join.items()})
    # three friends: two accept, one declines; only the inviter's code counts
    la.send({"t": "invite", "to": [c.name, d.name, e.name], "watch": False})
    asked = {account.name: (socket_.take("invited", 4) or {}) for account, socket_ in ((c, lc), (d, ld), (e, le))}
    sents = {name: results_of(la, name) for name in asked}
    w.check(all(entry.get("from") == a.name for entry in asked.values()) and
            all(entry.get("r") == "sent" for entry in sents.values()),
            "Host with 3 friends selected: all three are invited, three results sent", f"{asked} {sents}")
    lc.send({"t": "answer", "id": asked[c.name].get("id"), "accept": True})
    ld.send({"t": "answer", "id": asked[d.name].get("id"), "accept": True})
    le.send({"t": "answer", "id": asked[e.name].get("id"), "accept": False})
    answers = {name: results_of(la, name).get("r") for name in asked}
    w.check(answers == {c.name: "accepted", d.name: "accepted", e.name: "declined"},
            "the inviter gets accepted, accepted, declined", answers)
    evil = new_host_code()
    lc.send({"t": "host-code", "id": asked[c.name].get("id"), "code": evil})
    w.barrier(lc)
    w.check(not ld.none("join", 1.2), "a host code sent by an invited friend (not the inviter) reaches nobody")
    invitation = sents[c.name].get("id")
    for wrong, why in (("ab!", "a bad character"), ("abc", "3 characters"), ("A" * 17, "17 characters")):
        la.send({"t": "host-code", "id": invitation, "code": wrong})
    w.barrier(la)
    w.check(not ld.none("join", 1.2) and not lc.none("join", 0.1), "a host code of the wrong shape is not passed on")
    code = new_host_code()
    la.send({"t": "host-code", "id": invitation, "code": code})
    joins = [(socket_.take("join", 4) or {}).get("code") for socket_ in (lc, ld)]
    w.check(joins == [code, code], "the inviter's code reaches both friends who accepted", [j == code for j in joins])
    w.check(not le.none("join", 1.2), "the friend who declined gets no code")
    # a friend who accepts after the code was sent gets the kept code
    la.send({"t": "invite", "to": [c.name, d.name], "watch": False})
    asked = {account.name: (socket_.take("invited", 4) or {}) for account, socket_ in ((c, lc), (d, ld))}
    sent = results_of(la, c.name)
    results_of(la, d.name)
    lc.send({"t": "answer", "id": asked[c.name].get("id"), "accept": True})
    results_of(la, c.name)
    code = new_host_code()
    la.send({"t": "host-code", "id": sent.get("id"), "code": code})
    first = (lc.take("join", 4) or {}).get("code")
    w.check(not ld.none("join", 1.0), "a friend who has not answered yet gets no code")
    ld.send({"t": "answer", "id": asked[d.name].get("id"), "accept": True})
    late = (ld.take("join", 4) or {}).get("code")
    w.check(first == code and late == code, "a friend who accepts after the code was sent gets the kept code", [first == code, late == code])
    # an answer nobody asked for
    lb.send({"t": "answer", "id": "no-such-invitation", "accept": True})
    lb.send({"t": "host-code", "id": "no-such-invitation", "code": new_host_code()})
    w.check(w.barrier(lb), "an answer or a code for an invitation that does not exist is ignored; the socket lives")

    # a second inviter: watch, in a match, offline, not a friend, busy
    h, m, f, g, k, x = (w.account(name) for name in ("Tancred Hupp", "Ulva Deck", "Vaughn Petty", "Wyatt Kebb",
                                                     "Xanthe Yapp", "Yvaine Budd"))
    for friend in (m, f, k):
        w.befriend(h, friend)
    w.befriend(x, k)
    lh, lm, lg, lk, lx = w.live(h), w.live(m), w.live(g), w.live(k), w.live(x)
    lh.send({"t": "invite", "to": [m.name], "watch": True})
    invited = lm.take("invited", 4) or {}
    sent = results_of(lh, m.name)
    lm.send({"t": "answer", "id": invited.get("id"), "accept": True})
    results_of(lh, m.name)
    code = new_host_code()
    lh.send({"t": "host-code", "id": sent.get("id"), "code": code})
    join = lm.take("join", 4) or {}
    w.check(invited.get("watch") is True and join.get("watch") is True and join.get("code") == code,
            "an invitation to watch (a 5th friend): watch is true in invited and in join", f"{invited} {join.get('watch')}")
    lm.send({"t": "state", "s": "match"})
    w.barrier(lm)
    lh.send({"t": "invite", "to": [m.name], "watch": False})
    result = results_of(lh, m.name)
    w.check(result.get("r") == "in-match" and not lm.none("invited", 1.2),
            'a friend who is in a match: result in-match at once ("<player> is already in a match."), no popup for them',
            result)
    lh.send({"t": "invite", "to": [f.name], "watch": False})
    result = results_of(lh, f.name)
    w.check(result.get("r") == "offline", "a friend whose app is not connected: result offline", result)
    lh.send({"t": "invite", "to": [g.name], "watch": False})
    result = lh.take("result", 2) or {}
    w.check(not lg.none("invited", 1.2) and result.get("r") not in ("sent", "accepted"),
            "somebody who is not a friend cannot be invited", result)
    w.note("the result word for inviting somebody who is not a friend", result)
    lh.send({"t": "invite", "to": [k.name], "watch": False})
    open_popup = lk.take("invited", 4) or {}
    results_of(lh, k.name)
    lx.send({"t": "invite", "to": [k.name], "watch": False})
    result = results_of(lx, k.name)
    w.check(result.get("r") == "busy" and not lk.none("invited", 1.2),
            "a friend with an invitation popup open: the second inviter gets result busy, no second popup", result)
    lk.send({"t": "answer", "id": open_popup.get("id"), "accept": False})
    w.check(results_of(lh, k.name).get("r") == "declined", "Decline: the inviter gets result declined")
    lx.send({"t": "invite", "to": [k.name], "watch": False})
    w.check((lk.take("invited", 4) or {}).get("from") == x.name, "after the popup closed the friend can be invited again")
    # four names in one invitation
    four = [w.account(name) for name in ("Zebedy Vance", "Abner Tuck", "Bette Hagg", "Cuthwin Peck")]
    host = w.account("Dagny Kepp")
    lives = []
    for friend in four:
        w.befriend(host, friend)
        lives.append(w.live(friend))
    lhost = w.live(host)
    lhost.send({"t": "invite", "to": [friend.name for friend in four], "watch": False})
    time.sleep(1.5)
    got = sum(1 for socket_ in lives if socket_.none("invited", 0))
    w.check(got <= 3, "an invitation naming 4 friends reaches at most 3 of them", got)
    w.note("an invitation naming 4 friends: how many were invited, and what the inviter got",
           f"{got}; {[(m.get('t'), m.get('r')) for m in lhost.inbox]}")
    w.check(w.barrier(lhost), "... and the inviter's socket lives")


def s_live_limits(w):
    place = w.addr()
    started = time.monotonic()
    four = [w.ws("/v1/social/live", place) for _ in range(4)]
    fifth = w.ws("/v1/social/live", place)
    refused = fifth.status != 101 or fifth.wait_closed(1.0)
    w.check(all(socket_.status == 101 and not socket_.closed for socket_ in four) and refused,
            "4 sockets without auth from one address are let in, the 5th is refused",
            f"{[s.status for s in four]} fifth {fifth.status} closed {fifth.closed}")
    closed = four[0].wait_closed(10)
    took = time.monotonic() - started
    w.check(closed and 3.5 <= took <= 8, "a socket that sends no auth is closed after about 5 s", f"{closed} after {took:.1f} s")
    a, b = w.account("Ebba Hutch"), w.account("Falk Jeppe")
    w.befriend(a, b)
    la, lb = w.live(a), w.live(b)
    la.send({"t": "state", "s": "idle", "room": "x" * 3000})
    alive = w.barrier(la)
    w.note("a 3 KiB message (the limit is 2 KiB): the socket afterwards", "still open" if alive else "closed")
    if not alive:
        la = w.live(a)
    w.check(w.barrier(la), "after the message that was too large the account can be connected")
    for _ in range(25):
        la.send({"t": "ping"})
    time.sleep(1.5)
    pongs = len(la.none("pong", 0))
    w.check(pongs <= 20 or la.closed, "25 messages at once: at most 20 are answered (20 in 10 s)", f"{pongs} pongs, closed {la.closed}")
    w.note("after 25 messages at once the socket is", "closed" if la.closed else f"open, {pongs} pongs")
    # 3 invitations per pair in 5 minutes
    c, d = w.account("Gudrun Ackt"), w.account("Hakon Wipp")
    w.befriend(c, d)
    lc, ld = w.live(c), w.live(d)
    words = []
    for _ in range(3):
        lc.send({"t": "invite", "to": [d.name], "watch": False})
        invited = ld.take("invited", 4) or {}
        words.append(results_of(lc, d.name).get("r"))
        ld.send({"t": "answer", "id": invited.get("id"), "accept": False})
        words.append(results_of(lc, d.name).get("r"))
    lc.send({"t": "invite", "to": [d.name], "watch": False})
    fourth = lc.take("result", 2) or {}
    w.check(words == ["sent", "declined"] * 3 and not ld.none("invited", 1.2) and fourth.get("r") != "sent",
            "3 invitations to one friend go through, the 4th inside 5 minutes does not reach them", f"{words} {fourth}")
    w.note("the inviter's answer to the 4th invitation of a pair", fourth)
    # 6 invitations a minute
    host = w.account("Ingmar Tesch")
    friends = [w.account(name) for name in ("Jannik Aab", "Jannik Bub", "Jannik Cab", "Jannik Dub", "Jannik Ebb",
                                            "Jannik Fub", "Jannik Gab")]
    sockets = []
    for friend in friends:
        w.befriend(host, friend)
        sockets.append(w.live(friend))
    lhost = w.live(host)
    for friend in friends:
        lhost.send({"t": "invite", "to": [friend.name], "watch": False})
    time.sleep(2)
    got = sum(1 for socket_ in sockets if socket_.none("invited", 0))
    w.check(got == 6, "7 invitations in a minute from one account: 6 reach a friend, the 7th does not", got)


def s_live_slow(w):
    a, b, c = (w.account(name) for name in ("Kelda Vipp", "Ludvig Hagg", "Maren Tjus"))
    w.befriend(a, b)
    w.befriend(a, c)
    la, lb, lc = w.live(a), w.live(b), w.live(c)
    la.send({"t": "invite", "to": [b.name], "watch": False})
    started = time.monotonic()
    invited_b = lb.take("invited", 4) or {}
    results_of(la, b.name)
    la.send({"t": "invite", "to": [c.name], "watch": False})
    invited_c = lc.take("invited", 4) or {}
    results_of(la, c.name)
    lc.send({"t": "answer", "id": invited_c.get("id"), "accept": True})
    results_of(la, c.name)
    code_started = time.monotonic()
    timeout = la.take("result", 75, lambda m: m.get("to") == b.name)
    took = time.monotonic() - started
    w.check(bool(timeout) and timeout.get("r") == "timeout" and 54 <= took <= 70,
            "an invitation nobody answers: result timeout after about 60 s", f"{timeout} after {took:.0f} s")
    lb.send({"t": "answer", "id": invited_b.get("id"), "accept": True})
    w.check(not la.none("result", 1.5, lambda m: m.get("to") == b.name and m.get("r") == "accepted"),
            "an Accept after the 60 s does not count")
    time.sleep(max(0, 24 - (time.monotonic() - code_started)))
    w.note("accepted, but the inviter sent no code for 20 s: what the inviter and the friend got",
           f"inviter {[dict(m) for m in la.inbox]}; friend {[dict(m) for m in lc.inbox]}")
    late = new_host_code()
    la.send({"t": "host-code", "id": invited_c.get("id"), "code": late})
    w.check(not lc.none("join", 1.5), "a host code sent more than 20 s after the Accept is not passed on")


def s_rooms(w):
    a, b = w.account("Nils Aveck"), w.account("Oda Kjell")
    w.befriend(a, b)
    la = w.live(a)

    def room(names, token=None, **more):
        body = {"players": [{"seat": seat, "name": name} for seat, name in enumerate(names)], "tournament": 0,
                "pc": 1, "host_port": 0, **more}
        status, reply, _ = w.room_open(body, token=token)
        if status != 200 or "room" not in reply:
            raise Stop(f"friends/open answered {status} {reply}")
        socket_, offer = w.bridge(reply)
        return reply, socket_, offer

    # a room with the box off
    plain, bridge, offer = room([a.name, "Seat Two A"], token=a.token, private=False)
    w.check(set(plain) == {"room", "token"}, "friends/open without unlisted answers room and token only, as today", sorted(plain))
    w.check(offer.get("unlisted") == 1 and offer.get("accept") is True, 'the feed offer says "unlisted":1 and accepts the feed', offer)
    w.hello(bridge, 0), w.hello(bridge, 1)
    row = w.listed([a.name, "Seat Two A"], 8)
    w.check(bool(row) and row.get("mode") == "friends", "a With Friends room with the box off is in the Spectate list", row)
    la.send({"t": "state", "s": "match", "room": plain["room"]})
    w.barrier(la)
    _, fb, _, _, _ = w.lists(b)
    w.check(bool(row) and fb.get(a.name, {}).get("watch_id") == row.get("id") and fb.get(a.name, {}).get("state") == "match",
            "a friend in a listed game: the friends list gives that game's watch_id (the Friends filter)", fb)
    # the box on
    hidden, bridge2, offer2 = room([a.name, "Seat Two B"], token=a.token, unlisted=True)
    w.check(hidden.get("unlisted") is True, 'friends/open with unlisted answers "unlisted":true', sorted(hidden))
    w.check(offer2.get("accept") is True, "a Disallow Spectators room is still fed (the offer accepts)", offer2)
    w.hello(bridge2, 0), w.hello(bridge2, 1)
    w.check(w.listed([a.name, "Seat Two B"], 4) is None, "a Disallow Spectators room is never in the Spectate list")
    status, reply = w.watch_ticket(hidden["room"])
    w.check(status == 200 and reply.get("ticket"), "... but it can be watched by its code (only hidden from the list)", f"{status} {reply.get('error')}")
    if status == 200:
        watcher = w.ws(f"/watch/{hidden['room']}?ticket={urllib.parse.quote(reply['ticket'])}")
        w.check(watcher.status == 101, "... and a watcher with that ticket is let in", watcher.status)
    la.send({"t": "state", "s": "match", "room": hidden["room"]})
    w.barrier(la)
    _, fb, _, _, _ = w.lists(b)
    w.check("watch_id" not in fb.get(a.name, {}) and fb.get(a.name, {}).get("state") == "match",
            "a friend in a Disallow Spectators game: state match, no watch_id", fb)
    both, bridge3, offer3 = room(["Seat One C", "Seat Two C"], unlisted=True, private=True)
    status, reply = w.watch_ticket(both["room"])
    w.check(both.get("unlisted") is True and offer3.get("accept") is True and status == 200,
            "unlisted wins over private when both are sent (what the new app sends)", f"{sorted(both)} {offer3} {status}")
    old, bridge4, offer4 = room(["Seat One D", "Seat Two D"], private=True)
    w.hello(bridge4, 0), w.hello(bridge4, 1)
    status, reply = w.watch_ticket(old["room"])
    w.check("unlisted" not in old and offer4.get("accept") is False and status == 403 and
            w.listed(["Seat One D", "Seat Two D"], 2) is None,
            "an old app's private room is as today: not fed, not listed, not watchable", f"{sorted(old)} {offer4} {status}")
    # review SEC-2: the host's launcher types every name of a With Friends room. A registered name is shown as
    # typed only for the account that opened the room, and for that account's friends; else with "~" in front.
    stranger = w.account("Pia Ulvend")
    fake, bridge6, _ = room([a.name, "Seat Two F"])
    w.hello(bridge6, 0), w.hello(bridge6, 1)
    w.check(bool(w.listed(["~" + a.name, "Seat Two F"], 8)) and w.listed([a.name, "Seat Two F"], 1) is None,
            'a room opened without a sign-in (an app of before, or a guest) that types a registered name: listed as "~<name>"')
    mine, bridge7, _ = room([a.name, b.name, stranger.name, "Seat Four G"], token=a.token)
    for seat in range(4):
        w.hello(bridge7, seat)
    w.check(bool(w.listed([a.name, b.name, "~" + stranger.name, "Seat Four G"], 8)),
            'a signed-in host: the own name and a friend\'s name as typed, another registered name as "~<name>", a guest\'s as typed')
    like, bridge8, _ = room(["Nils Avcck", "N1ls Aveck"], token=b.token)
    w.hello(bridge8, 0), w.hello(bridge8, 1)
    w.check(bool(w.listed(["Nils Avcck", "N1ls Aveck"], 8)) and w.listed(["Nils Avcck", "~N1ls Aveck"], 1) is None,
            'a name that only looks like a registered one (1 for i) is NOT marked (look-alikes are allowed); nor is one that is merely near')
    tour, bridge5, offer5 = room(["Seat One E", "Seat Two E"], unlisted=True, tournament=3)
    w.hello(bridge5, 0), w.hello(bridge5, 1)
    row = w.listed(["Seat One E", "Seat Two E"], 8)
    w.check(bool(row) and row.get("tournament") is True and not tour.get("unlisted"),
            "a tournament room ignores the box: it is listed", f"{sorted(tour)} {row}")
    status, reply, _ = w.room_open({"players": [{"seat": 0, "name": "Seat One F"}], "unlisted": "yes"})
    w.check(status == 400, "unlisted that is not true or false: 400", f"{status} {reply}")

    # With Anyone: the hello of a casual room
    room_code, seats, offers = w.pair_casual("Casual Uno A", "Casual Duo A")
    w.check(all(offer.get("unlisted") == 1 for offer in offers.values()), 'a casual room\'s feed offer says "unlisted":1', offers)
    w.hello(seats["Casual Uno A"]), w.hello(seats["Casual Duo A"])
    row = w.listed(["Casual Uno A", "Casual Duo A"], 10)
    w.check(bool(row) and row.get("mode") == "casual", "a casual room whose players say nothing is listed", row)
    room_code, seats, offers = w.pair_casual("Casual Uno B", "Casual Duo B")
    w.hello(seats["Casual Uno B"], watch="unlisted"), w.hello(seats["Casual Duo B"])
    w.check(w.listed(["Casual Uno B", "Casual Duo B"], 7) is None, 'a casual room where one player says "watch":"unlisted" is not listed')
    status, reply = w.watch_ticket(room_code)
    w.check(status == 200 and reply.get("ticket"), "... but it can be watched by its code", f"{status} {reply.get('error')}")
    room_code, seats, offers = w.pair_casual("Casual Uno C", "Casual Duo C")
    w.hello(seats["Casual Uno C"], watch="unlisted"), w.hello(seats["Casual Duo C"], watch="off")
    time.sleep(0.5)
    status, reply = w.watch_ticket(room_code)
    w.check(status == 403 and w.listed(["Casual Uno C", "Casual Duo C"], 5) is None,
            'any player\'s "off" still wins: not listed and not watchable by code', f"{status} {reply}")


def old_app_probe(w):
    """What an old app (no token, no account call) asks, and what it is answered; the random
    parts are taken out so that two servers can be compared."""
    out = {}
    k1, k2 = ranked_key("probe one"), ranked_key("probe two")

    def plain(message, drop=("player",)):
        return {key: value for key, value in message.items() if key not in drop}

    def http(method, path, body=None):
        status, reply, _ = w.ask(method, path, body)
        return [status, reply]

    out["status"] = http("GET", "/v1/status")
    out["status"][1].pop("accounts", None)
    out["profile, bad key"] = http("POST", "/v1/profile", {"key": "zz"})
    out["profile, unknown key"] = http("POST", "/v1/profile", {"key": ranked_key("never used")})
    out["casual queue"] = plain(w.queue_once("Probe Casual", "casual"))
    out["casual queue, 4 players"] = plain(w.queue_once("Probe Four", "casual", players=4))
    out["casual queue, no mode"] = plain(w.queue_once("Probe Plain", None))
    out["ranked queue, first time"] = plain(w.queue_once("Name One", "ranked", k1))
    out["ranked queue, the name with another key"] = plain(w.queue_once("name one", "ranked", k2))
    out["ranked queue, the key renames itself"] = plain(w.queue_once("Name Uno", "ranked", k1))
    out["ranked queue, the freed name with another key"] = plain(w.queue_once("Name One", "ranked", k2))
    out["ranked queue, bad key"] = plain(w.queue_once("Name Bad", "ranked", "abc"))
    out["queue, name of 25"] = plain(w.queue_once("x" * 25, "casual"))
    out["queue, bad version"] = plain(w.queue_once("Probe Okay", "casual", version="bad version!"))
    out["queue, bad max_ping"] = plain(w.queue_once("Probe Okay", "casual", max_ping=5))
    socket_ = w.ws("/v1/queue")
    socket_.send({"t": "ping", "at": 7})
    out["queue ping"] = socket_.take("pong", 3)
    socket_.close()
    out["profile, the first key"] = http("POST", "/v1/profile", {"key": k1})
    out["ladder"] = http("GET", "/v1/ladder")
    out["watch list, empty"] = http("GET", "/v1/watch")
    out["unknown path"] = http("GET", "/v1/nope")
    out["ticket, unknown room"] = http("POST", "/api/multiplayer/ticket", {"room": "nope", "player_id": "x"})
    out["friends/open, bad"] = http("POST", "/v1/friends/open", {"players": "no"})
    for word, private in (("public", False), ("private", True)):
        names = [f"Probe {word} A", f"Probe {word} B"]
        status, reply, _ = w.room_open({"players": [{"seat": 0, "name": names[0]}, {"seat": 1, "name": names[1]}],
                                        "private": private, "tournament": 0, "pc": 1})
        out[f"friends/open, {word}"] = [status, sorted(reply)]
        if status != 200:
            continue
        socket_, offer = w.bridge(reply)
        offer.pop("unlisted", None)
        out[f"{word} room, feed offer"] = offer
        w.hello(socket_, 0), w.hello(socket_, 1)
        row = w.listed(names, 6 if not private else 2)
        out[f"{word} room, list row"] = row and {key: value for key, value in row.items() if key not in ("id", "seconds")}
        out[f"{word} room, ticket by code"] = w.watch_ticket(reply["room"])[0]
    return out


def covers(new, old):
    """Whether an app that reads `old` reads the same from `new` (more fields in an object are fine)."""
    if isinstance(old, dict):
        return isinstance(new, dict) and all(key in new and covers(new[key], value) for key, value in old.items())
    if isinstance(old, list):
        return isinstance(new, list) and len(new) == len(old) and all(covers(n, o) for n, o in zip(new, old))
    return new == old and type(new) is type(old)


OLD_APP_EXPECTED = {
    "profile, bad key": [400, {"error": "bad request"}],
    "profile, unknown key": [200, {"rating": 1000, "wins": 0, "losses": 0}],
    "casual queue": {"t": "queued", "mode": "casual", "players": 2},
    "casual queue, 4 players": {"t": "queued", "mode": "casual", "players": 4},
    "ranked queue, first time": {"t": "queued", "mode": "ranked", "players": 2, "rating": 1000, "wins": 0, "losses": 0},
    "ranked queue, the name with another key": {"t": "error", "error": OLD_TAKEN},
    "ranked queue, the key renames itself": {"t": "queued", "mode": "ranked", "players": 2, "rating": 1000, "wins": 0, "losses": 0},
    "ranked queue, the freed name with another key": {"t": "queued", "mode": "ranked", "players": 2, "rating": 1000, "wins": 0, "losses": 0},
    "ranked queue, bad key": {"t": "error", "error": OLD_BAD_QUEUE},
    "queue, name of 25": {"t": "error", "error": OLD_BAD_QUEUE},
    "queue, bad version": {"t": "error", "error": OLD_BAD_QUEUE},
    "queue, bad max_ping": {"t": "error", "error": OLD_BAD_QUEUE},
    "queue ping": {"t": "pong", "at": 7},
    "profile, the first key": [200, {"rating": 1000, "wins": 0, "losses": 0}],
    "friends/open, public": [200, ["room", "token"]],
    "friends/open, private": [200, ["room", "token"]],
    "private room, list row": None,
    "private room, ticket by code": 403,
    "public room, ticket by code": 200,
}


def s_old_app(new_world, old_world):
    new = old_app_probe(new_world)
    for key, expected in OLD_APP_EXPECTED.items():
        new_world.check(key in new and covers(new[key], expected), f"an old app, {key}: answered as before", new.get(key))
    if old_world is None:
        new_world.note("no old server was given: the old app's answers were compared with fixed expectations only")
        return
    old = old_app_probe(old_world)
    for key, expected in OLD_APP_EXPECTED.items():
        if not (key in old and covers(old[key], expected)):
            new_world.check(False, f"TEST FAULT: the old server itself does not answer the expectation for {key}", old.get(key))
    for key in old:
        same = key in new and covers(new[key], old[key])
        new_world.check(same, f"an old app, {key}: the new server's answer holds everything the old server's does",
                        f"old {json.dumps(old[key])[:300]} new {json.dumps(new.get(key))[:300]}")
        if same and new[key] != old[key]:
            new_world.note(f"an old app, {key}: the new answer has more in it", json.dumps(new[key])[:300])
    # the new app on the old server
    status, reply, _ = old_world.ask("GET", "/v1/status")
    new_world.check(status == 200 and "accounts" not in reply,
                    'the new app on the old server: status has no "accounts" (it then says "not available on this server")', reply)
    status, reply, _ = old_world.ask("POST", "/v1/account/enter", {"name": "Probe Casual"})
    new_world.check(status == 404, "the new app on the old server: an account call would answer 404", f"{status} {reply}")
    status, reply, _ = old_world.room_open({"players": [{"seat": 0, "name": "Probe Box A"}, {"seat": 1, "name": "Probe Box B"}],
                                            "private": True, "unlisted": True, "tournament": 0, "pc": 1})
    ticket = old_world.watch_ticket(reply.get("room", "x"))[0]
    new_world.check(status == 200 and "unlisted" not in reply and ticket == 403,
                    "the new app's box on the old server (private + unlisted): a private room as today, stricter, never looser",
                    f"{status} {sorted(reply)} ticket {ticket}")


def read_db(path, query, args=()):
    db = sqlite3.connect("file:" + urllib.parse.quote(path.replace("\\", "/")) + "?mode=ro", uri=True, timeout=10)
    try:
        return db.execute(query, args).fetchall()
    finally:
        db.close()


def s_migration(report, new_script, old_script, work, make_world):
    """An old-format data folder, made up here, is given to the new server."""
    folder = os.path.join(work, "data-migration")
    os.makedirs(folder)
    rows = (("Vexa", "vexa", 1234), ("Dot.Dash", "dot.dash", 1150), ("DotDash", "dotdash", 1175),
            ("Quillon", "quillon", 1111), ("Zo\u00eb Ray", "zoe ray", 1090), ("Lone Wulf", "lone wulf", 1000))
    keys = {name: ranked_key(word) for name, word, _ in rows}
    accounts_db = os.path.join(folder, "subspace-accounts.db")
    if old_script:
        old = Srv(old_script, folder, os.path.join(work, "log-migration-old.txt")).start()
        old_world = make_world(old)
        for name, _, _ in rows:
            got = old_world.queue_once(name, "ranked", keys[name])
            if got.get("t") != "queued":
                raise Stop(f"the old server did not make the row of {name!r}: {got}")
        old.stop()
        ladder = glob.glob(os.path.join(folder, "subspace-ladder-*.db"))
        db = sqlite3.connect(ladder[0])
        for name, _, rating in rows:
            db.execute("UPDATE ratings SET rating = ?, wins = 7, losses = 3 WHERE name = ?", (rating, name))
        db.commit()
        db.close()
        rated = True
    else:
        db = sqlite3.connect(accounts_db)
        db.executescript("CREATE TABLE players (id INTEGER PRIMARY KEY, key_hash TEXT UNIQUE NOT NULL, name TEXT NOT NULL, "
                         "name_key TEXT UNIQUE NOT NULL, created TEXT NOT NULL);")
        for name, _, _ in rows:
            db.execute("INSERT INTO players (key_hash, name, name_key, created) VALUES (?, ?, ?, ?)",
                       (sha(keys[name]), name, name.casefold(), "2026-11-02 10:00:00"))
        db.commit()
        db.close()
        rated = False
        report.note("no old server was given: the old folder's players table was written by hand, ratings are not checked")
    rating_of = {name: (rating if rated else START_RATING) for name, _, rating in rows}
    before = read_db(accounts_db, "SELECT id, key_hash, name, name_key, created FROM players ORDER BY id")
    ids = {row[2]: row[0] for row in before}
    shutil.copytree(folder, os.path.join(work, "data-migration-as-it-was"))

    server = Srv(new_script, folder, os.path.join(work, "log-migration-new.txt")).start()
    w = make_world(server)
    copies = glob.glob(accounts_db + ".before-accounts-*")
    w.check(len(copies) == 1, "the first start makes one copy named subspace-accounts.db.before-accounts-<utc>",
            [os.path.basename(path) for path in copies])
    if copies:
        kept = read_db(copies[0], "SELECT id, key_hash, name, name_key, created FROM players ORDER BY id")
        w.check(kept == before, "the copy holds the players table as it was")
    tables = {row[0] for row in read_db(accounts_db, "SELECT name FROM sqlite_master WHERE type = 'table'")}
    w.check(NEW_TABLES <= tables, "the new tables are there (account, name_index, session, friend, block, account_meta)",
            sorted(NEW_TABLES - tables))
    after = read_db(accounts_db, "SELECT id, key_hash, name, name_key, created FROM players ORDER BY id")
    w.check(after == before, "the migration changed no players row")
    if "name_index" in tables:
        index = read_db(accounts_db, "SELECT player, id_key FROM name_index ORDER BY player")
        columns = [row[1] for row in read_db(accounts_db, "PRAGMA table_info(name_index)")] + \
                  [row[1] for row in read_db(accounts_db, "PRAGMA table_info(account)")]
        w.check([row[0] for row in index] == [row[0] for row in before] and "skeleton" not in columns and "legacy" not in columns,
                "name_index has every old row; no table has a look-alike column (skeleton, legacy)", f"{index} {columns}")
        want = {ids[name]: id_key(name) for name, _, _ in rows if name.isascii()}
        w.check(all(row[1] == want[row[0]] for row in index if row[0] in want),
                "name_index holds each ASCII name's id_key (letters and digits, lower case)", index)
    # as today, before anybody registers
    got = w.queue_once("Vexa", "ranked", keys["Vexa"])
    w.check(got.get("t") == "queued" and got.get("rating") == rating_of["Vexa"],
            "an old app with its key and its name is queued with its rating, as before", got)
    status, reply, _ = w.profile({"key": keys["Vexa"]})
    w.check(status == 200 and reply.get("rating") == rating_of["Vexa"], "POST /v1/profile with the old key: the old rating", reply)
    got = w.queue_once("Vexa", "ranked", keys["Quillon"])
    w.check(got.get("error") == OLD_TAKEN, 'another old key typing that name: "Name already registered." as before', got)
    status, reply, _ = w.enter("Vexa")
    w.check(status == 200 and reply.get("registered") is False, "an old ranked name is a guest name now: anyone may enter it", f"{status} {reply}")
    got = w.queue_once("Vexa", "ranked")
    w.check(got.get("t") == "queued" and got.get("rating") == rating_of["Vexa"],
            "the new app, as a guest, plays ranked on that row (found by name), with its rating", got)
    # look-alike of an old name that nobody registered yet
    status, reply, _ = w.register("Qu1llon", new_password())
    w.check(status == 201 and bool(reply.get("token")), "a new name that looks like an old ranked name (Qu1llon / Quillon) is allowed: 201, a row of its own",
            f"{status} {reply.get('code')} {reply.get('error')}")
    if reply.get("token"):
        TOKENS.append(reply["token"])
    got = w.queue_once("Quillon", "ranked", keys["Quillon"])
    w.check(got.get("t") == "queued" and got.get("rating") == rating_of["Quillon"],
            "... and the old player keeps the name, the row and the rating with the old key (nobody is moved to a new name)", got)
    status, reply, _ = w.register("Quillon", new_password())
    w.check(status == 201, "... the old name itself can be registered", f"{status} {reply.get('error')}")
    if status == 201:
        TOKENS.append(reply["token"])
        status, reply, _ = w.profile({"name": "Quillon"})
        w.check(reply.get("rating") == rating_of["Quillon"], "... and keeps its rating", reply)
    # two old rows with one id_key
    status, reply, _ = w.register("Dot Dash", new_password())
    w.check(status == 409 and reply.get("code") == "exact" and reply.get("error") == EXACT_TEXT,
            'two old rows share an id_key and the typed name is neither: 409 exact, "Type the name exactly as on the ladder."',
            f"{status} {reply}")
    status, reply, _ = w.register("dot.dash", new_password())
    w.check(status == 201, "typed as on the ladder (case aside) it registers", f"{status} {reply}")
    if status == 201:
        TOKENS.append(reply["token"])
        dot_token = reply["token"]
        got = w.queue_once("Dot.Dash", "ranked", token=dot_token)
        w.check(got.get("rating") == rating_of["Dot.Dash"], "... on the row of exactly that name (its rating)", got)
        got = w.queue_once("DotDash", "ranked", keys["DotDash"])
        w.check(got.get("error") == PASSWORD_NOW, "... the other row with that id_key is locked: its old key is told the name has a password now", got)
        names = [row[0] for row in read_db(accounts_db, "SELECT name FROM players ORDER BY id")]
        w.check("DotDash" in names and len(names) >= len(before), "... and that row was not deleted", names)
        got = w.queue_once("Dash Elsewhere", "ranked", keys["DotDash"])
        w.note("the locked row's old key under another name", got)
    # a name outside the new rule
    status, reply, _ = w.register("Zo\u00eb Ray", new_password())
    w.check(status == 400, "an old name that is not ASCII cannot be registered: 400", f"{status} {reply}")
    got = w.queue_once("Zo\u00eb Ray", "ranked", keys["Zo\u00eb Ray"])
    w.check(got.get("t") == "queued" and got.get("rating") == rating_of["Zo\u00eb Ray"], "... but it is not lost: its key plays on as before", got)
    status, reply, _ = w.enter("Zo\u00eb Ray")
    w.check(status == 200 and reply.get("registered") is False, "... and it is a guest name in the new app", f"{status} {reply}")
    # register the main one
    password = new_password()
    status, reply, _ = w.register("Vexa", password)
    if not w.check(status == 201 and reply.get("token"), "the first to register an old ranked name takes it: 201", f"{status} {reply}"):
        raise Stop("Vexa could not be registered")
    token = reply["token"]
    TOKENS.append(token)
    row = read_db(accounts_db, "SELECT id, key_hash, name FROM players WHERE name_key = 'vexa'")
    w.check(len(row) == 1 and row[0][0] == ids["Vexa"] and str(row[0][1]).startswith("acct:") and row[0][2] == "Vexa",
            'the row keeps its id; its key_hash is now "acct:..."', [(r[0], str(r[1])[:5], r[2]) for r in row])
    kept = read_db(accounts_db, "SELECT old_key_hash FROM account WHERE player = ?", (ids["Vexa"],))
    w.check(kept == [(sha(keys["Vexa"]),)], "the old key's hash is kept in account.old_key_hash")
    status, reply, _ = w.profile({"name": "Vexa"})
    w.check(reply.get("rating") == rating_of["Vexa"], "the rating stays with the registered name", reply)
    got = w.queue_once("Vexa", "ranked", token=token)
    w.check(got.get("t") == "queued" and got.get("rating") == rating_of["Vexa"], "ranked with the token: the old rating", got)
    got = w.queue_once("Vexa", "ranked", keys["Vexa"])
    w.check(got.get("error") == PASSWORD_NOW, "the old key typing the name is told it has a password now", got)
    got = w.queue_once("Vexa", "casual")
    w.check(got.get("error") == PASSWORD_NOW, "... in the casual queue too", got)
    got = w.queue_once("Vexa Elsewhere", "ranked", keys["Vexa"])
    w.check(got.get("t") == "queued" and got.get("rating") == START_RATING, "under another name the old key starts at the start rating", got)
    row = read_db(accounts_db, "SELECT name FROM players WHERE id = ?", (ids["Vexa"],))
    w.check(row == [("Vexa",)], "... and the old key did not rename the registered row", row)
    status, reply, _ = w.profile({"key": keys["Vexa"]})
    w.note("POST /v1/profile with the old key after the name was registered and the key moved", reply)
    # a second start
    server.stop()
    server.start()
    w = make_world(server)
    w.check(len(glob.glob(accounts_db + ".before-accounts-*")) == 1, "a second start makes no second copy")
    w.check(w.token_status(token) == 200, "a token lives through a restart of the server")
    status, reply, _ = w.enter("Vexa", password)
    w.check(status == 200, "the password signs in after the restart", f"{status} {reply.get('error')}")
    server.stop()
    if not old_script:
        report.note("no old server was given: going back to the old server was not tried")
        return
    # going back
    old = Srv(old_script, folder, os.path.join(work, "log-migration-back.txt")).start()
    old_world = make_world(old)
    got = old_world.queue_once("Vexa", "ranked", keys["Vexa"])
    w.check(got.get("error") == OLD_TAKEN, 'going back: the old server runs on the same file; a registered name answers "Name already registered."', got)
    got = old_world.queue_once("Lone Wulf", "ranked", keys["Lone Wulf"])
    w.check(got.get("t") == "queued" and got.get("rating") == rating_of["Lone Wulf"], "going back: a name nobody touched plays as before", got)
    old.stop()
    server.start()
    w = make_world(server)
    w.check(w.token_status(token) == 200 and len(glob.glob(accounts_db + ".before-accounts-*")) == 1,
            "forward again: the new server starts on that file, the token still works, no new copy")
    server.stop()


def shifted(value, seconds):
    """A stored time moved back by this many seconds, in the form it was stored in; None: not understood."""
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        moved = value - seconds * (1000 if value > 1e11 else 1)
        return type(value)(moved)
    if isinstance(value, str):
        for form in ("%Y-%m-%d %H:%M:%S", "%Y-%m-%dT%H:%M:%S", "%Y-%m-%dT%H:%M:%SZ", "%Y-%m-%d %H:%M:%S.%f",
                     "%Y-%m-%dT%H:%M:%S.%f", "%Y-%m-%dT%H:%M:%S.%fZ", "%Y-%m-%dT%H:%M:%S%z", "%Y-%m-%dT%H:%M:%S.%f%z"):
            try:
                return (datetime.datetime.strptime(value, form) - datetime.timedelta(seconds=seconds)).strftime(form)
            except ValueError:
                pass
        try:
            return str(type(json.loads(value))(json.loads(value) - seconds))
        except (ValueError, TypeError):
            pass
    return None


def s_expiry(report, new_script, work, make_world):
    folder = os.path.join(work, "data-expiry")
    server = Srv(new_script, folder, os.path.join(work, "log-expiry.txt")).start()
    w = make_world(server)
    who = w.account("Runa Hedvig")
    tokens = {"31 days": who.token}
    for word in ("29 days", "fresh"):
        status, reply, _ = w.enter(who.name, who.password, w.addr())
        tokens[word] = reply.get("token", "")
    server.stop()
    path = os.path.join(folder, "subspace-accounts.db")
    db = sqlite3.connect(path)
    stored = db.execute("SELECT token_hash, created, used FROM session").fetchall()
    forms = {}
    for word, token in tokens.items():
        digest = hashlib.sha256(token.encode()).digest()
        forms[word] = next((row for row in stored if row[0] in (digest.hex(), digest, base64.b64encode(digest).decode(),
                                                                 base64.urlsafe_b64encode(digest).decode().rstrip("="))), None)
    plain = [row for row in stored if any(str(row[0]) == token for token in tokens.values())]
    w.check(all(forms.values()) and not plain, "the session table holds each token's SHA-256, not the token", f"{len(stored)} rows")
    if not all(forms.values()):
        db.close()
        raise Stop("the session rows were not found by SHA-256; the expiry cannot be tested from outside")
    moved = {}
    for word, days in (("31 days", 31), ("29 days", 29)):
        row = forms[word]
        used, created = shifted(row[2], days * DAY), shifted(row[1], 100 * DAY)
        if used is None or created is None:
            db.close()
            raise Stop(f"the stored times are in a form this test does not know: created {row[1]!r}, used {row[2]!r}")
        db.execute("UPDATE session SET created = ?, used = ? WHERE token_hash = ?", (created, used, row[0]))
        moved[word] = used
    db.commit()
    db.close()
    server.start()
    w = make_world(server)
    w.check(w.token_status(tokens["31 days"]) == 401, "a token last used 31 days ago is dead: 401")
    w.check(w.token_status(tokens["29 days"]) == 200, "a token made 100 days ago and last used 29 days ago still works (30 days from the last use)")
    w.check(w.token_status(tokens["fresh"]) == 200, "a fresh token works")
    time.sleep(0.3)
    row = read_db(path, "SELECT used FROM session WHERE token_hash = ?", (forms["29 days"][0],))
    w.check(bool(row) and row[0][0] != moved["29 days"], "using a token renews its 30 days (the stored time of last use moved)",
            f"{moved['29 days']!r} -> {row}")
    status, reply, _ = w.enter(who.name, who.password, w.addr())
    w.check(status == 200, "after a token ran out the password still signs in", f"{status} {reply.get('error')}")
    server.stop()


def s_review(w):
    """What the review's fixes changed, seen from outside (SEC-1, SEC-5, SEC-7, C1, C5)."""
    real = w.account("Tamsin Hale")
    fakes = ("Tams1n Hale", "TAMSIN-HALE", "Tam5in Ha1e", "T\u0430msin Hale", "Tamsin\u200b Hale")
    entered = [w.enter(name)[:2] for name in fakes]
    w.check([(status, reply.get("code"), reply.get("registered")) for status, reply in entered] ==
            [(200, None, False), (401, "password", None), (200, None, False), (200, None, False), (401, "password", None)],
            "look-alikes are allowed (the owner, 2026-12-24 night): a guest name that only looks like a registered one (1 for i, "
            "5 for s, a Cyrillic letter) enters as a guest: 200; the exact name in other case and marks, or with an unseen "
            "mark, needs the password: 401 password",
            [(status, reply.get("code")) for status, reply in entered])
    queued = [w.queue_once(name, mode) for name in fakes[:3] for mode in ("casual", "ranked")]
    w.check([(answer.get("t"), answer.get("code")) for answer in queued] ==
            [("queued", None)] * 2 + [("error", "guarded")] * 2 + [("queued", None)] * 2,
            "... and so in the queue, casual and ranked: the look-alikes are queued, the exact name in other case is error guarded",
            [(answer.get("t"), answer.get("code")) for answer in queued])
    status, reply, _ = w.enter("Tamsin Vale")
    w.check(status == 200 and reply.get("registered") is False, "SEC-1: a name that is merely near (one other letter) is free", f"{status} {reply}")
    status, reply, _ = w.enter(real.name, real.password)
    w.check(status == 200 and reply.get("token"), "SEC-1: the account itself signs in as before", status)
    simple = (("Wendel Crag", "password1"), ("Wendel Crbg", "aaaaa"), ("Wendel Crcg", "12121"), ("Wendel Crdg", "wendelcrdg"),
              ("Wendel Creg", "xx-Wendel Creg-9"))
    answers = [w.register(name, word)[:2] for name, word in simple]
    TOKENS.extend(reply["token"] for _, reply in answers if reply.get("token"))
    w.check(all(status == 201 and reply.get("token") for status, reply in answers),
            "passwords (the owner, 2026-12-24 night): 5 or more characters is the only rule: a common one, one of a single "
            "character, the name itself and one holding the name all register: 201",
            [(status, reply.get("code")) for status, reply in answers])
    signed = [w.enter(name, word)[0] for name, word in simple]
    w.check(signed == [200] * len(simple), "... and each of those passwords signs in", signed)
    status, reply, _ = w.register("Wendel Crfg", "abcd")
    w.check(status == 400 and reply.get("code") == "bad-password" and not reply.get("token"),
            "... a password of 4 characters is refused: 400 bad-password", f"{status} {reply.get('code')}")
    lone = "Kit\ud800"
    odd = [w.ask("POST", "/v1/account/enter", {"name": lone})[0],
           w.ask("POST", "/v1/account/register", {"name": "Kit Marlow", "password": lone + "abcdefgh"})[0],
           w.ask("POST", "/v1/social/search", {"q": lone}, token=real.token, address=real.address)[0],
           w.ask("POST", "/v1/profile", {"name": lone})[0]]
    w.check(odd[:3] == [400, 400, 400] and odd[3] in (400, 404) and w.ask("GET", "/v1/status")[0] == 200,
            "SEC-7: text that is not Unicode (half a surrogate pair) is answered 400, never a dropped connection or a 500; "
            "the server answers on", odd)
    w.account("Al Brun")
    status, reply, _ = w.enter("\u00d1al Brun")
    got = w.queue_once("\u00d1al Brun", "casual")
    w.check(status == 200 and reply.get("registered") is False and got.get("t") == "queued",
            "C1: a name with a letter that is not ASCII is not taken for the ASCII letters it also holds: it stays free "
            "beside a registered name made of those letters", f"{status} {reply} {got}")
    status, reply, _ = w.register("\u00d1al Brun", new_password())
    w.check(status == 400 and reply.get("code") == "bad-name", "C1: ... and it cannot be registered (ASCII only)", f"{status} {reply}")
    first = w.queue_once("Guest Yarrow", "ranked")
    key = secrets.token_hex(32)
    second = w.queue_once("Guest Yarrow", "ranked", key=key)
    third = w.queue_once("Guest Yarrow", "ranked")
    w.check(first.get("t") == "queued" and second.get("t") == "queued" and third.get("t") == "queued",
            "C5: a name first played ranked without a key (a new app's guest) is still playable by an app of before that "
            "sends its key, and by the guest after it", f"{first} {second} {third}")


def s_leaks(report):
    """Run last: nothing secret is in a log, a data file or (passwords) an answer."""
    passwords = [word.encode() for word in set(PASSWORDS) if len(word) >= 7]
    tokens = [word.encode() for word in set(TOKENS) if len(word) >= 20]
    codes = [word.encode() for word in set(HOST_CODES)]
    answered = b"\n".join(ANSWERS)
    found = [word for word in passwords if word in answered]
    report.check(not found, f"no answer or socket message held a password ({len(passwords)} passwords, {len(ANSWERS)} answers looked at)",
                 f"{len(found)} found")
    logs, data = [], []
    for server in SERVERS:
        if "old" in os.path.basename(server.log_path) or "back" in os.path.basename(server.log_path):
            continue
        logs.append(server.log_path)
        for root, _, files in os.walk(server.data):
            data += [os.path.join(root, name) for name in files]
    for what, paths, words in (("password", logs, passwords), ("token", logs, tokens), ("host code", logs, codes),
                               ("password", data, passwords), ("token", data, tokens), ("host code", data, codes)):
        hits = []
        for path in sorted(set(paths)):
            try:
                with open(path, "rb") as stream:
                    content = stream.read()
            except OSError:
                continue
            count = sum(1 for word in words if word in content)
            if count:
                hits.append(f"{os.path.basename(path)}: {count}")
        where = "server log" if paths is logs else "data file"
        report.check(not hits, f"no {what} is in any {where} ({len(words)} looked for in {len(set(paths))} files)", hits)
    faults = []
    for path in logs:
        with open(path, "rb") as stream:
            for line in stream.read().decode("utf-8", "replace").splitlines():
                if "Traceback" in line or '"ev": "feed_fault"' in line or "Error" in line and '"ev"' not in line:
                    faults.append(os.path.basename(path) + ": " + line[:200])
    report.check(not faults, "no traceback or fault line is in the new server's logs", faults[:5])


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--server", required=True, help="the subspace-server.py to test (a staged copy)")
    parser.add_argument("--old-server", default="", help="a copy of the server from before accounts")
    parser.add_argument("--work", required=True, help="a folder for this run's data folders and logs")
    parser.add_argument("--only", default="", help="only the scenarios whose name holds one of these words (commas)")
    parser.add_argument("--quick", action="store_true", help="leave out the slow scenario (the 60 s and 20 s waits)")
    args = parser.parse_args()
    new_script, old_script = os.path.abspath(args.server), os.path.abspath(args.old_server) if args.old_server else ""
    for path in filter(None, (new_script, old_script)):
        if not os.path.isfile(path):
            parser.error(f"not a file: {path}")
    work = os.path.join(os.path.abspath(args.work), time.strftime("run-%Y%m%d-%H%M%S"))
    os.makedirs(work)
    report = Report()
    only = [word.strip() for word in args.only.split(",") if word.strip()]

    def wanted(name):
        return not only or any(word in name for word in only)

    def make_world(server):
        return World(server, report)

    def run(name, function, *arguments):
        if not wanted(name):
            return None
        report.scenario = name
        try:
            return function(*arguments)
        except Stop as stop:
            report.check(False, "SCENARIO STOPPED, the checks after this point were not run", stop)
        except Exception as error:
            report.check(False, "SCENARIO STOPPED by an error of the test or the server, the checks after this point were not run",
                         f"{error!r} at {traceback.format_exc().strip().splitlines()[-3:-1]}")
        return None

    started = time.monotonic()
    main_scenarios = (("status", s_status), ("guest", s_guest), ("register-rules", s_register_rules), ("name-taken", s_taken),
                      ("sign-in", s_signin), ("sign-out-sessions", s_signout_sessions), ("password-change", s_password_change),
                      ("sign-in-limits", s_limits_signin), ("queue", s_queue), ("friends", s_friends), ("avatar", s_avatar),
                      ("chat", s_chat),
                      ("block", s_block),
                      ("search", s_search), ("social-limits", s_social_limits), ("live-presence", s_live_presence),
                      ("live-invite", s_live_invite), ("live-limits", s_live_limits), ("live-slow", s_live_slow),
                      ("rooms", s_rooms), ("review-fixes", s_review))
    try:
        if any(wanted(name) for name, _ in main_scenarios):
            server = Srv(new_script, os.path.join(work, "data-main"), os.path.join(work, "log-main.txt")).start()
            world, pool = make_world(server), None
            for name, function in main_scenarios:
                if name == "live-slow" and args.quick:
                    report.scenario = name
                    report.note("left out (--quick): the 60 s invitation timeout and the 20 s host-code limit")
                    continue
                if name == "social-limits":
                    run(name, function, world, pool)
                else:
                    result = run(name, function, world)
                    pool = result if name == "search" else pool
                world.close_all()
            server.stop()
        if wanted("old-app"):
            report.scenario = "old-app"
            fresh = Srv(new_script, os.path.join(work, "data-parity-new"), os.path.join(work, "log-parity-new.txt")).start()
            old = Srv(old_script, os.path.join(work, "data-parity-old"), os.path.join(work, "log-parity-old.txt")).start() \
                if old_script else None
            worlds = make_world(fresh), make_world(old) if old else None
            run("old-app", s_old_app, *worlds)
            for world in filter(None, worlds):
                world.close_all()
            fresh.stop()
            if old:
                old.stop()
        run("migration", s_migration, report, new_script, old_script, work, make_world)
        run("token-expiry", s_expiry, report, new_script, work, make_world)
    finally:
        for server in SERVERS:
            server.stop()
    run("leaks", s_leaks, report)
    seconds = time.monotonic() - started
    summary = (f"SUMMARY: {report.passed} passed, {report.failed} failed, {report.notes} notes, {seconds:.0f} s; "
               f"server {new_script}; old server {old_script or 'none'}; run folder {work}")
    print(summary, flush=True)
    with open(os.path.join(work, "results.txt"), "w", encoding="utf-8") as stream:
        stream.write("\n".join(report.lines + [summary]) + "\n")
    return 1 if report.failed else 0


if __name__ == "__main__":
    sys.exit(main())
