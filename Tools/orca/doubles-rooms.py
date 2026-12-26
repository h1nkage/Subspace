#!/usr/bin/env python3
"""Friends-room and opt-in public queue fixture; dev tickets, isolated users, no app credentials.

  dropin-rooms.py --doubles --self-test
  dropin-rooms.py --doubles --serve --listen 127.0.0.1 --port 8765
  dropin-rooms.py --doubles --run --binary <nogui> --disc <disc> --site http://127.0.0.1:8765

For the lead's two-machine run, serve on an isolated LAN and run --roles 0,1 on
Mac and --roles 2,3 on PC, with the same --site and --room. --input is optional;
without it steer each isolated headless instance with stdin pad commands.

--queue casual|ranked uses normal host/join commands from private home rooms and
opts in with room.recovery:true; --no-recovery omits that field. A log-triggered
--events entry {"action":"drop","role":1,"pattern":"-> scMelee","seconds":16}
drops only the room socket, retaining the direct link and the same room seat.

--role-binary ROLE=PATH overrides --binary for one process. --version-refusals
checks the lobby and Subspace version at the WebSocket upgrade, as the rooms
Worker does. --role-version ROLE=X.Y.Z supplies the page's ticket ob (the dev
binary requests a ticket without the desktop page). --owner-relaunch also lets
the owner reopen its empty room on another lobby, logging orca_room_started_over.

Replay library (/api/replays and the /replay/<id> pages, the same code as
Tools/subspace-server/subspace-server.py, loaded from there on the first such request): files and
the search database go in one folder, --replay-dir or ORCA_TEST_REPLAY_DIR, else a new temporary
folder. The upload ticket is the player id. Every room's game is stored: a --queue room's under
its mode (casual or ranked), any other room's as "private" (With Friends), or as "casual" with
--replay-any-room or ORCA_TEST_REPLAY_ANY_ROOM=1. Nothing is saved by the server, ranked games
included: anyone with the id saves (POST /api/replays/<id>/save, no credential), and what nobody
saved goes after 15 minutes (--replay-unsaved-seconds or ORCA_TEST_REPLAY_UNSAVED_SECONDS shortens
that). A room holds the id of its next game from its first player's welcome: the roster carries
"replay":{"id","link"} (http://127.0.0.1:<port>/replay/<id> on a loopback listener, else the
address the request was sent to), the upload is stored under that id, and the room's players and
watchers then get {"t":"replay","id","link"} for the next game; the id is released when the last
member leaves and the upload grace has ended unused: a player who left a room, and the players of
a room whose last member left, may still upload that room's replays (an unfinished game's, mostly)
for --replay-grace-seconds (600, or ORCA_TEST_REPLAY_GRACE_SECONDS; 0: no grace, released at once). --replay-link-only-room ROOM (or ORCA_TEST_REPLAY_LINK_ONLY_ROOMS=room,room) makes
a room's replays link-only: left out of the search, reachable by id.
The search (GET /api/replays) lists saved replays only: an unsaved one answers by its id alone
(its page, its download, its save), whatever is asked. One game is saved once: the first save
saves it, every later one answers 200 with the same body, writes nothing and counts toward no
limit (--replay-saves-per-minute counts saves of replays not saved yet). The database is opened
WAL with synchronous FULL, and a 200 or 201 is written after its commit. --replay-search-ms sets
the time budget of a search.
"""
import argparse
import base64
import collections
import faulthandler
import hashlib
import importlib.util
import ipaddress
import json
import os
import queue
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


HOST_OLDER = ("Your friend is on an older Subspace. Ask them to press Play to update it "
              "and send you a new invite.")
HOST_NEWER = "Your friend is on a newer Subspace. Press Play to update yours."
LOBBY_MISMATCH = "This room uses a different lobby protocol or configuration"


def clean_version(value):
    return value if isinstance(value, str) and re.fullmatch(r"[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}", value) else None


def lobby_mismatch(key_differs, host_version, your_version):
    """rooms/src/room-rules.ts lobbyMismatch: versions explain a different key only."""
    host, yours = clean_version(host_version), clean_version(your_version)
    body = {"error": LOBBY_MISMATCH, "code": "lobby_mismatch"}
    if host:
        body["host_version"] = host
    if yours:
        body["your_version"] = yours
    if key_differs and host and yours:
        left, right = tuple(map(int, host.split("."))), tuple(map(int, yours.split(".")))
        if left < right:
            body.update(error=HOST_OLDER, code="host_older")
        elif left > right:
            body.update(error=HOST_NEWER, code="host_newer")
    return body


def role_values(values):
    result = {}
    for value in values:
        role, separator, setting = value.partition("=")
        if not separator or role not in {"0", "1", "2", "3"} or not setting or role in result:
            raise ValueError("role overrides must be distinct ROLE=VALUE entries for roles 0..3")
        result[role] = setting
    return result


def local_counts(values):
    counts = role_values(value for value in values if value != "server")
    if any(count != "2" for count in counts.values()):
        raise ValueError("--local needs ROLE=2 (at most two local players)")
    return {int(role): 2 for role in counts}


def role_caps(role, local, queue_mode):
    return ("caps join leave stats" + (" coseats" if role in local else "") +
            (" host results locks" if queue_mode else "") + "\n")


def room_assignment(text, room, named):
    return re.search(rf"in room {re.escape(room)} on seat (\d+)" if named else r"on seat (\d+)", text)


class FixturePage:
    """The local page's bridge: tickets and an explicit one-time Add request."""
    def __init__(self, site, role, add):
        self.site, self.role, self.add = site, role, add
        self.requested = False

    def receive(self, line):
        if not line.startswith("br "):
            return []
        request = json.loads(line[3:])
        kind = request.get("type")
        if kind not in {"hello", "mpTicket", "mpRoom"} or "id" not in request:
            return []
        result = {}
        if kind == "mpTicket":
            body = {key: value for key, value in request.items() if key not in {"id", "type"}}
            body.update(dev="orca-doubles-test", player_id=f"Doubles{self.role}",
                        name=f"Doubles{self.role}")
            result = post_fixture(self.site, "/api/multiplayer/ticket", body)
        messages = ["br " + json.dumps({"re": request["id"], "ok": True, "result": result}) + "\n"]
        mine = [p for p in request.get("participants", []) if p.get("connectionId") == request.get("me")]
        if (kind == "mpRoom" and self.add and not self.requested and len(mine) == 1 and
                request.get("lobby", {}).get("maxLocalPlayers") == 2):
            self.requested = True
            messages.append("br " + json.dumps({"push": {"slug": "doubles-fixture", "cmd": "local-add"}}) + "\n")
        return messages


def file_argument(value):
    # Preserve PATH executable names; pin real relative files before the isolated child chdir.
    return str(Path(value).resolve()) if Path(value).is_file() else value


def isolated_host(host):
    if host == "localhost":
        return True
    try:
        address = ipaddress.ip_address(host)
        return address.is_loopback or (address.is_private and not address.is_unspecified)
    except ValueError:
        return False


def text_frame(data, masked=False):
    """One WebSocket text frame around already-encoded text; 7, 16 or 64-bit length."""
    flag = 0x80 if masked else 0
    if len(data) < 126:
        header = bytes([0x81, flag | len(data)])
    elif len(data) < 65536:
        header = bytes([0x81, flag | 126]) + struct.pack("!H", len(data))
    else:
        header = bytes([0x81, flag | 127]) + struct.pack("!Q", len(data))
    if masked:
        mask = b"test"
        return header + mask + bytes(byte ^ mask[index % 4] for index, byte in enumerate(data))
    return header + data


def frame(payload, masked=False):
    return text_frame(json.dumps(payload).encode(), masked)


# The live replay feed: every seat's game sends {"t":"fd","b":<base64 of one feed block>} and, on
# protocol v2, "fs" notes; the room uses one seat's blocks, moves to another seat when that one
# goes quiet or leaves, and hands the open game to watchers on /watch/<room>. The rules are the
# production server's own code (FeedRooms in Tools/subspace-server/subspace-server.py, loaded by
# server_code below); --feed-set shortens its times, --feed-off-room makes a room unfed.
FEED_CAP = 8 * 1024 * 1024       # stored text per room
FEED_TEXT_MAX = 60000            # characters of one block's base64
WATCH_PENDING_MAX = 2 * FEED_CAP  # unsent bytes before a watcher counts as too slow
WATCH_SEND_SECONDS = 5
WATCH_IDLE_SECONDS = 90          # nothing heard from a watcher (it pings every 15 s): removed
FD_RESET = text_frame(b'{"t":"fd-reset"}')
FD_END = text_frame(b'{"t":"fd-end"}')
PRINT_LIMIT = (30, 10.0)         # lines of one event that anyone can cause, per this many seconds
PRINT_LIMITED = {}
PRINT_GUARD = threading.Lock()


def limited_print(event, fields):
    """One event line, unless too many of its kind came lately; the next one says how many were skipped."""
    now = time.monotonic()
    with PRINT_GUARD:
        state = PRINT_LIMITED.setdefault(event, [now, 0, 0])  # window start, written, skipped
        if now - state[0] > PRINT_LIMIT[1]:
            state[0], state[1] = now, 0
        if state[1] >= PRINT_LIMIT[0]:
            state[2] += 1
            return
        state[1] += 1
        skipped, state[2] = state[2], 0
    print(json.dumps({"ev": event, **fields, **({"skipped_before": skipped} if skipped else {})}),
          flush=True)


def receive(stream):
    header = stream.read(2)
    if len(header) != 2:
        raise EOFError
    opcode, size = header[0] & 15, header[1] & 127
    if size == 126:
        size = struct.unpack("!H", stream.read(2))[0]
    elif size == 127:
        size = struct.unpack("!Q", stream.read(8))[0]
    if size > 65536:
        raise ValueError("fixture message exceeds limit")
    mask = stream.read(4) if header[1] & 128 else b""
    data = stream.read(size)
    if mask:
        data = bytes(byte ^ mask[index % 4] for index, byte in enumerate(data))
    if opcode == 8:
        raise EOFError
    return json.loads(data) if opcode == 1 else {}


SERVER_CODE = []


def server_code():
    """Tools/subspace-server/subspace-server.py as a module, loaded once: the feed's code
    (FeedRooms) and the replay library are the production server's own."""
    if not SERVER_CODE:
        source = Path(__file__).resolve().parent.parent / "subspace-server" / "subspace-server.py"
        spec = importlib.util.spec_from_file_location("subspace_server_replays", source)
        code = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(code)
        SERVER_CODE.append(code)
    return SERVER_CODE[0]


Watcher = server_code().Watcher     # one feed watcher's socket, with its own sending thread


class Rooms(server_code().FeedRooms):
    def __init__(self, doubles=True, version_refusals=False, owner_relaunch=False,
                 queue_mode=None, recovery=True, queue_room=None):
        self.lock = threading.RLock()
        self.feed_setup()   # feeds, watchers and the feed's settings (FeedRooms)
        self.feed_any_room = os.environ.get("ORCA_TEST_FEED_ANY_ROOM", "1") != "0"
        self.feed_off_rooms = set()
        self.replay_dispute = None  # called with (replay id, disputed): the Server's library marks it
        self.queue_mode = queue_mode
        self.queue_room = queue_room
        self.recovery = recovery
        self.doubles = doubles and not queue_mode
        self.matches = {}
        self.match_numbers = {}
        self.game_reports = {}
        self.receipts = {}
        self.drop_receipts = 0
        self.lost_receipts = []
        self.lose_ranked_game_receipt = False
        self.missing_ranked_game = None
        self.final_delivered = set()
        self.commands = []
        self.drops = []
        self.verdicts = []
        self.connections = []
        self.timers = []
        self.version_refusals = version_refusals or owner_relaunch
        self.owner_relaunch = owner_relaunch
        self.lobbies = {}
        self.version_events = []
        self.members = {}
        self.locals = {}  # (room, connection) -> {participant id: slot}; no extra socket.
        self.sockets = {}
        self.joined = set()
        self.offers = []
        self.captures = {}
        self.hashes = {}
        self.activity = {}
        self.frames = {}
        self.reports = {}
        self.expired = set()
        self.blocked = set()
        self.away = set()
        self.hold_ms = None
        self.hold_until = {}
        self.verdict_delay = 0
        self.peer_away_after_rejoin = None
        self.replay_notes = {}      # room -> {"id", "link"} of its next game's replay (set by the Server)
        self.replay_release = None  # called with a room when its last member has left
        self.replay_left = None     # called with (room, player) just before a member is removed

    def member_leaves(self, room, player):
        """Under the lock, before a member's seat is removed: the Server remembers the seat for
        the replay upload grace (a player who left may still upload that room's replays)."""
        try:
            if self.replay_left and (room, player) in self.members:
                self.replay_left(room, player)
        except Exception as error:
            print(json.dumps({"ev": "replay_grace_fault", "room": room, "error": repr(error)}), flush=True)

    def replay_frame(self, room):
        note = self.replay_notes.get(room)
        return frame({"t": "replay", **note}) if note else None

    def mode(self, room):
        return self.queue_mode if self.queue_room in (None, room) else None

    # What FeedRooms (the production server's feed code, the same class) asks of this class.

    def feed_seat(self, room, player):
        return self.members.get((room, player))

    def feed_conn(self, room, player):
        return self.sockets.get((room, player))

    def feed_tell(self, connection, payload):
        try:
            self.send(connection, payload)
            return True
        except OSError:
            return False

    def feed_members(self, room):
        return {player: seat for (code, player), seat in self.members.items() if code == room}

    def feed_alive_rooms(self):
        return {code for code, _ in self.members} | {code for code, _ in self.sockets}

    def feed_mode(self, room):
        return self.mode(room) or "private"

    def feed_fed(self, room):
        """The production server feeds casual and ranked rooms only. This fixture also feeds its
        other rooms (the harness plays in an ordinary room) unless feed_any_room is off
        (ORCA_TEST_FEED_ANY_ROOM=0) or the room is named with --feed-off-room."""
        if room in self.feed_off_rooms:
            return False
        return self.mode(room) in ("casual", "ranked") or self.feed_any_room

    def feed_off_counts(self, room):
        """A player's "watch":"off" hides a casual room. This fixture's ordinary rooms stand for casual ones."""
        return self.mode(room) != "ranked"

    def feed_dispute_replay(self, replay_id):
        if self.replay_dispute:
            self.replay_dispute(replay_id, True)

    def feed_dispute_moved(self, old, new, keep_old):
        self.feed_log("replay_dispute_moved", old=old, id=new, old_stays=keep_old)
        if self.replay_dispute:
            if not keep_old:
                self.replay_dispute(old, False)
            self.replay_dispute(new, True)

    def feed_players(self, room):
        return [player for _, player in sorted((seat, player) for player, seat in self.feed_members(room).items())]

    def feed_ports(self, room):
        """ORCA_TEST_HOST_PORT (0 to 3): as a With Friends host on that port; a queue's host is on port 1."""
        asked = os.environ.get("ORCA_TEST_HOST_PORT", "")
        host = int(asked) if asked in ("0", "1", "2", "3") else 0 if self.mode(room) else None
        if host is None:
            return None
        return [host if seat == 0 else 0 if seat == host else seat for seat in sorted(self.feed_members(room).values())]

    # feed_awaited is not given: a room here has no list of players who are still to come.

    def feed_replay_note(self, room):
        return self.replay_notes.get(room)

    def feed_room_known(self, room):
        return True

    def feed_log(self, event, **fields):
        print(json.dumps({"ev": event, **fields}), flush=True)

    def remove_watcher(self, room, watcher, reason, drain=False):
        try:
            with self.lock:
                group = self.watchers.get(room, [])
                if watcher in group:
                    group.remove(watcher)
                    if not group:
                        self.watchers.pop(room, None)
                    self.watch_counted(watcher)
                    print(json.dumps({"ev": "watcher_removed", "room": room, "reason": reason,
                                      "sent": watcher.sent, "sent_bytes": watcher.sent_bytes,
                                      "unsent": watcher.pending_bytes, "watchers": len(group),
                                      "total": self.watch_total(), "sends": watcher.sends}),
                          flush=True)
            watcher.close(drain)
        except Exception as error:
            print(json.dumps({"ev": "feed_fault", "room": room, "error": repr(error)}), flush=True)

    def drop_feed_if_empty(self, room):
        """The room's last member left: its reserved replay id is released. Its watchers are let
        go by the feed's tick when nobody has come back for a while (FeedRooms, T6)."""
        try:
            with self.lock:
                if any(code == room for code, _ in self.members):
                    return
                if self.replay_release:
                    self.replay_release(room)
        except Exception as error:
            print(json.dumps({"ev": "feed_fault", "room": room, "error": repr(error)}), flush=True)
    def admit(self, room, ticket):
        """Called under lock at the upgrade; refused tickets never acquire a seat."""
        player = ticket["p"]
        meta = self.lobbies.get(room)
        if meta and self.version_refusals:
            key_differs = meta.get("l") != ticket.get("l")
            differs = key_differs or meta.get("m") != ticket.get("m") or meta.get("k") != ticket.get("k")
            others = [name for code, name in self.members if code == room and
                      not (name == player and (room, name) in self.away)]
            if (differs and self.owner_relaunch and meta["p"] == player and not others
                    and ticket.get("l")):
                event = {"ev": "orca_room_started_over", "why": "owner_relaunch", "room": room}
                self.version_events.append(event)
                print(json.dumps(event), flush=True)
                # A retained owner seat and its old socket belong to the old lobby.
                old = self.sockets.pop((room, player), None)
                if old:
                    old[0].shutdown(socket.SHUT_RDWR)
                self.member_leaves(room, player)
                self.members.pop((room, player), None)
                self.locals.pop((room, player), None)
                self.joined.discard((room, player))
                self.away.discard((room, player))
                self.lobbies.pop(room)
                meta = None
            elif differs:
                opener_here = meta["p"] != player and (room, meta["p"]) in self.members
                body = lobby_mismatch(key_differs, meta.get("ob") if opener_here else None, ticket.get("ob"))
                self.version_events.append({"ev": "fixture_version_refusal", "room": room,
                                            "player": player, **body})
                return body, 403
        if not meta:
            self.lobbies[room] = ticket.copy()
        key = (room, player)
        if key not in self.members:
            used = self.used_slots(room)
            if len(used) == (2 if self.mode(room) else 4):
                return {}, 409
            self.members[key] = min(set(range(2 if self.mode(room) else 4)) - used)
        return None

    def used_slots(self, room):
        return ({seat for (code, _), seat in self.members.items() if code == room} |
                {seat for (code, _), seats in self.locals.items() if code == room
                 for seat in seats.values()})

    def local_command(self, room, player, message):
        if self.mode(room):
            return "queue"
        if not self.doubles:
            return "not-doubles"
        seats = self.locals.setdefault((room, player), {})
        if message["t"] == "local-remove":
            if message.get("id") not in seats:
                return "in-match"
            del seats[message["id"]]
        else:
            free = set(range(4)) - self.used_slots(room)
            if seats or not free:
                return "in-match"
            seats[f"local:{player}:1"] = min(free)
        return None

    def blackout(self, room, player):
        with self.lock:
            self.blocked.add((room, player))
            connection = self.sockets.get((room, player))
            if connection:
                connection[0].shutdown(socket.SHUT_RDWR)
            expiry = threading.Timer(90, self.expire, (room, player))
            expiry.daemon = True
            expiry.start()

    def expire(self, room, player):
        with self.lock:
            self.expired.add((room, player))
            self.member_leaves(room, player)
            self.members.pop((room, player), None)
            self.locals.pop((room, player), None)
            connection = self.sockets.pop((room, player), None)
            if connection:
                connection[0].shutdown(socket.SHUT_RDWR)
            self.drop_feed_if_empty(room)
            for (code, name), other in list(self.sockets.items()):
                if code == room:
                    self.send(other, self.roster(room, name, "leave", player))

    def drop(self, room, player, seconds):
        """Drop only the room socket; the real direct link remains available to the peers."""
        with self.lock:
            self.blocked.add((room, player))
            hold = (self.hold_ms / 1000) if self.hold_ms is not None else 90
            self.hold_until[(room, player)] = time.monotonic() + hold
            self.drops.append({"room": room, "player": player, "seconds": seconds,
                               "at": time.monotonic()})
            connection = self.sockets.get((room, player))
            if connection:
                if self.mode(room) and self.recovery and self.hold_ms is not None:
                    remaining = max(0, int((self.hold_until[(room, player)] - time.monotonic()) * 1000))
                    self.send(connection, {"t": "recovering", "hold_ms": remaining})
                connection[0].shutdown(socket.SHUT_RDWR)
            def back():
                with self.lock:
                    self.blocked.discard((room, player))
            timer = threading.Timer(seconds, back)
            timer.daemon = True
            self.timers.append(timer)
            timer.start()
            if self.mode(room) == "ranked" and seconds >= hold:
                # The server owns this verdict, including for a socket which cannot come back.
                timer = threading.Timer(hold + self.verdict_delay, self.forfeit, (room, player))
                timer.daemon = True
                self.timers.append(timer)
                timer.start()

    def notify_away(self, room, player):
        with self.lock:
            if (room, player) not in self.away:
                return
            for (code, name), other in list(self.sockets.items()):
                if code == room and name != player:
                    try:
                        self.send(other, self.roster(room, name, "away", player, True))
                    except OSError:
                        pass

    def set_by_games(self, room):
        """Under the lock, when a player left or was lost: a ranked set whose settled games have a winner
        ends by its games, whoever left, as on the real server (games reported at "GAME!" stand).
        True when it did."""
        match = self.matches.get(room)
        if not match or self.mode(room) != "ranked":
            return False
        rankings = [verdict["ranking"] for (match_id, game), verdict in self.receipts.items()
                    if match_id == match and game != "$final" and len(verdict.get("ranking", ())) == 2]
        wins = collections.Counter(ranking[0] for ranking in rankings)
        winner = max(wins, key=wins.get, default=None)
        if wins[winner] < server_code().SET_WINS:
            return False
        loser = next(ranking[1] for ranking in rankings if ranking[0] == winner)
        self.final_result(room, {"t": "result", "matchId": match, "ranking": [winner, loser], "disposition": "games"})
        print(json.dumps({"ev": "set_final", "room": room, "match": match, "disposition": "games", "winner": winner,
                          "score": f"{wins[winner]}-{wins[loser]}"}), flush=True)
        return True

    def forfeit(self, room, player):
        with self.lock:
            match = self.matches.get(room)
            if not match or self.set_by_games(room):
                return
            winner = next(name for code, name in self.members if code == room and name != player)
            self.final_result(room, {"t": "result", "matchId": match,
                                    "ranking": [winner, player], "disposition": "forfeit",
                                    "reason": "The other player lost the connection. You win this set."})

    def final_result(self, room, verdict):
        self.verdicts.append(verdict)
        self.matches.pop(room, None)
        for (code, _), connection in list(self.sockets.items()):
            if code == room:
                try:
                    self.send(connection, verdict)
                    if self.mode(room) == "ranked":
                        self.send(connection, {"t": "set-over", "ms": 300000})
                except OSError:
                    pass

    def match_command(self, room, player, message):
        """Minimal agreement/result protocol, with stable game ids recorded as evidence."""
        self.commands.append({"player": player, **message})
        kind = message["t"]
        if kind == "begin":
            if room in self.matches:
                return
            self.match_numbers[room] = self.match_numbers.get(room, 0) + 1
            self.matches[room] = f"fixture-{room}-{self.match_numbers[room]}"
            for (code, name), connection in list(self.sockets.items()):
                if code == room:
                    self.send(connection, self.roster(room, name, "start"))
            return
        key = (message.get("matchId"), message.get("id", "$final"))
        if kind in {"game-report", "finish"} and key in self.receipts:
            self.deliver_receipt(room, self.receipts[key])
            return
        match = self.matches.get(room)
        if not match or message.get("matchId") != match or kind == "game-start":
            return
        key = (match, message.get("id", "$final"))
        reports = self.game_reports.setdefault(key, {})
        reports[player] = message
        if len(reports) < 2:
            return
        outcomes = [(r.get("winner"), r.get("draw", False), r.get("void", False))
                    for r in reports.values()]
        verdict = {"t": "game-result" if kind == "game-report" else "result", "matchId": match}
        if kind == "game-report":
            verdict["id"] = message["id"]
        if len(set(outcomes)) != 1 or outcomes[0][2]:
            verdict["void"] = True
        elif outcomes[0][1]:
            verdict["draw"] = True
        else:
            winner = outcomes[0][0]
            verdict["ranking"] = [winner] + [name for code, name in self.members
                                                       if code == room and name != winner]
        if "detail" in message:
            verdict["detail"] = message["detail"]
        self.receipts[key] = verdict
        if kind == "finish":
            self.matches.pop(room, None)
        self.deliver_receipt(room, verdict)

    def deliver_receipt(self, room, verdict):
        if self.lose_ranked_game_receipt and verdict["t"] == "game-result":
            key = (verdict["matchId"], verdict["id"])
            if self.missing_ranked_game is None:
                self.missing_ranked_game = key
            if key == self.missing_ranked_game and verdict["matchId"] not in self.final_delivered:
                if verdict not in self.lost_receipts:
                    self.lost_receipts.append(verdict)
                return
        if self.drop_receipts:
            self.drop_receipts -= 1
            self.lost_receipts.append(verdict)
            return
        self.verdicts.append(verdict)
        if verdict["t"] == "result":
            self.final_delivered.add(verdict["matchId"])
        for (code, _), connection in list(self.sockets.items()):
            if code == room:
                self.send(connection, verdict)

    def diagnostics(self, room):
        active = [name for code, name in self.members if code == room]
        reports = {name: value for (code, name), value in self.reports.items() if code == room}
        hashes = {name: value for (code, name), value in self.hashes.items() if code == room}
        feed = self.feeds.get(room, {})
        return {"active": active, "reports": reports,
                "feed": {"games": feed.get("game", 0), "blocks": feed.get("blocks", 0),
                         "bytes": feed.get("bytes", 0), "open": feed.get("state") == "live",
                         "state": feed.get("state", "idle"), "next": feed.get("next", 0),
                         "takeovers": feed.get("takeovers", 0), "bad": feed.get("bad", 0),
                         "last": feed.get("last"), "id": feed.get("id", ""),
                         "watchers": len(self.watchers.get(room, ()))},
                "local_seats": {name: list(seats.values()) for (code, name), seats in self.locals.items()
                                if code == room},
                "input_activity": {name: sorted(seats) for (code, name), seats in self.activity.items()
                                   if code == room},
                "offers": list(self.offers), "version_events": list(self.version_events),
                "commands": list(self.commands), "drops": list(self.drops),
                "lost_receipts": list(self.lost_receipts),
                "verdicts": list(self.verdicts), "connections": list(self.connections),
                "frames": {name: frame_number for (code, name), frame_number in self.frames.items() if code == room}, "hashes": {name: dict(value) for name, value in hashes.items()}}

    def record(self, room, player, data):
        packets = [entry[1] for entry in data.get("p", [])] if data.get("k") == "bp" else [data]
        for packet in packets:
            if packet.get("k") == "p":
                key = (room, player)
                self.frames[key] = max(self.frames.get(key, 0), packet.get("c", 0))
                inputs = [(packet.get("s", -1), packet.get("p", "")), *packet.get("co", [])]
                for slot, pads in inputs:
                    if not isinstance(slot, int) or slot < 0 or slot >= 4:
                        continue
                    samples = [bytes.fromhex(pads[index:index + 16])
                               for index in range(0, len(pads), 16)]
                    if any(len(pad) == 8 and not pad[0] & 0x80 and any(pad) for pad in samples):
                        self.activity.setdefault(key, set()).add(slot)
            if packet.get("k") == "p" and "x" in packet and "h" in packet:
                self.hashes.setdefault((room, player), {})[str(packet["x"])] = packet["h"]

    def roster(self, room, local, kind="welcome", changed=None, away=False):
        members = sorted(((seat, name) for (code, name), seat in self.members.items() if code == room))
        result = {"t": kind, "me": local, "host": members[0][1] if members else local, "lifecycle": "game", "revision": 1,
                "room": {"code": room, "queue": self.mode(room) or "private", "size": 2 if self.mode(room) else 4, "doubles": self.doubles},
                "player": {"id": changed or local},
                "players": [{"id": name, "name": name,
                             **({"away": True} if (room, name) in self.away or (away and name == changed) else {})}
                            for _, name in members],
                "participants": [{"id": name, "connectionId": name, "slot": seat, "name": name}
                                 for seat, name in members]}
        for _, name in members:
            for participant, slot in self.locals.get((room, name), {}).items():
                result["participants"].append({"id": participant, "connectionId": name,
                    "localIndex": 1, "slot": slot, "name": name + " · Player 2"})
        result["participants"].sort(key=lambda participant: participant["slot"])
        if self.mode(room) and self.recovery and kind == "welcome":
            result["room"]["recovery"] = True
        if self.mode(room) and self.recovery and self.hold_ms is not None:
            held = self.hold_until.get((room, changed if kind == "away" else local))
            if held is not None and kind in {"away", "welcome", "recovering"}:
                result["hold_ms"] = max(0, int((held - time.monotonic()) * 1000))
        if room in self.matches:
            result["matchId"] = self.matches[room]
        # The replay id and link of the room's next game (additive: an older client ignores it).
        if room in self.replay_notes:
            result["replay"] = dict(self.replay_notes[room])
        # Whether this room's games are fed to watchers (additive too), as the production server says it.
        try:
            result["feed"] = self.feed_offer(room)
        except Exception as error:
            print(json.dumps({"ev": "feed_fault", "room": room, "error": repr(error)}), flush=True)
        return result

    def send(self, connection, data):
        sock, guard = connection
        with guard:
            try:
                # A blackout can stop a peer reading. Bound writes without timing out idle
                # reads, so this socket cannot hold the room lock throughout the blackout.
                timeout = 1000 if os.name == "nt" else struct.pack("ll", 1, 0)
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDTIMEO, timeout)
                sock.sendall(frame(data))
            except OSError:
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                raise

    def broadcast(self, room, local, message):
        for (code, name), connection in list(self.sockets.items()):
            if code == room and name != local:
                try:
                    self.send(connection, message)
                except OSError:
                    pass


class Server(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, address, turn_binary=None, doubles=True, version_refusals=False,
                 owner_relaunch=False, role_versions=None, queue_mode=None, recovery=True, queue_room=None):
        self.rooms = Rooms(doubles, version_refusals, owner_relaunch, queue_mode, recovery, queue_room)
        self.role_versions = role_versions or {}
        self.turn = None
        self.ice = []
        if turn_binary:
            self.turn = subprocess.Popen([turn_binary, address[0]], stdout=subprocess.PIPE,
                                         stderr=subprocess.DEVNULL, text=True)
            port = int(self.turn.stdout.readline())
            self.ice = [{"urls": f"turn:{address[0]}:{port}", "username": "orca-fixture",
                         "credential": "orca-fixture-only"}]
        self.replay_dir = os.environ.get("ORCA_TEST_REPLAY_DIR") or None
        self.replay_any_room = os.environ.get("ORCA_TEST_REPLAY_ANY_ROOM") == "1"
        try:
            self.replay_unsaved_seconds = int(os.environ.get("ORCA_TEST_REPLAY_UNSAVED_SECONDS", "900"))
        except ValueError:
            self.replay_unsaved_seconds = 900
        self.replay_saves_per_hour = 2000
        self.replay_saves_per_minute = 600      # one test machine makes every room's saves
        self.replay_search_seconds = None       # None: the library's own time budget for a search
        self.replay_code = None    # subspace-server.py as a module, once loaded
        self.replays = None         # its ReplayLibrary over this fixture's one folder
        self.replay_guard = threading.Lock()
        self.replay_closed = False
        # Room names repeat from run to run and a replay folder may be kept: this keeps one run's
        # "already stored" answers apart from the next run's.
        self.replay_boot = os.urandom(4).hex()
        self.replay_link_only_rooms = {room for room in
                                       os.environ.get("ORCA_TEST_REPLAY_LINK_ONLY_ROOMS", "").split(",") if room}
        self.replay_site = ""       # the start of a replay's link when the library has no origin of its own
        self.rooms.replay_release = self.replay_release
        # The upload grace, as on the real server: a player who left a room, and every player of
        # a room that closed, may still upload that room's replays for this long (the game that
        # was cut short, mostly). For replay PUTs only. In memory: a restart loses it.
        try:
            self.replay_grace_seconds = float(os.environ.get("ORCA_TEST_REPLAY_GRACE_SECONDS", "600"))
        except ValueError:
            self.replay_grace_seconds = 600
        self.replay_grace = {}          # (room, player) -> {"until", "left", "owner"}; under rooms.lock
        self.replay_grace_rooms = {}    # a closed room -> when the replay id it still holds is released
        self.replay_rooms_closed = set()    # codes whose last member left while grace records of them live
        self.rooms.replay_left = self.replay_left
        self.rooms.replay_dispute = self.replay_dispute
        super().__init__(address, Handler)
        threading.Thread(target=self.rooms.feed_tick_loop, daemon=True).start()

    def replay_library(self):
        """The library, made at the first /api/replays or /replay/ request. None when it cannot be made."""
        with self.replay_guard:
            if self.replays or self.replay_closed:
                return self.replays
            source = Path(__file__).resolve().parent.parent / "subspace-server" / "subspace-server.py"
            try:
                code = server_code()
                folder = self.replay_dir or tempfile.mkdtemp(prefix="orca-replays-")
                os.makedirs(folder, exist_ok=True)
                # One test machine sends every room's uploads and searches from one address, far
                # more a minute than a player does: the per-room and per-address limits are wide.
                # A replay's link: this fixture's own loopback address; on another listener (two PCs)
                # the address each request was sent to.
                loopback = self.server_address[0] in ("127.0.0.1", "localhost")
                origin = f"http://127.0.0.1:{self.server_port}" if loopback else None
                # The rules are the library's own, the same code as the production server's: the
                # search lists saved replays only, one game is saved once (a later save is answered
                # the same and changes nothing), the database is opened WAL with synchronous FULL.
                options = {}
                if self.replay_search_seconds is not None:
                    options["search_seconds"] = self.replay_search_seconds
                self.replays = code.ReplayLibrary(folder, os.path.join(folder, "files"),
                                                  unsaved_seconds=self.replay_unsaved_seconds, reserve=0,
                                                  room_attempts=600, gets_per_minute=6000,
                                                  saves_per_minute=self.replay_saves_per_minute,
                                                  saves_per_hour=self.replay_saves_per_hour, origin=origin,
                                                  **options)
                self.replay_code = code
            except Exception as error:
                print(json.dumps({"ev": "replay_library_failed", "source": str(source),
                                  "folder": self.replay_dir, "error": repr(error)}), flush=True)
                return None
            print(json.dumps({"ev": "replay_library_ready", "folder": folder, "boot": self.replay_boot,
                              "any_room": self.replay_any_room, "origin": origin or "the request's Host",
                              "link_only_rooms": sorted(self.replay_link_only_rooms),
                              "unsaved_seconds": self.replay_unsaved_seconds,
                              "journal": self.replays.journal, "synchronous": self.replays.synchronous,
                              "saves_per_minute": self.replay_saves_per_minute,
                              "search_ms": round(self.replays.search_seconds * 1000)}), flush=True)
            threading.Thread(target=self.replay_sweep, daemon=True).start()
            return self.replays

    def replay_dispute(self, replay_id, disputed):
        with self.replay_guard:
            library = self.replays
        if library:
            library.dispute(replay_id, disputed)

    def replay_sweep(self):
        # First the look at every file a start needs (missing files, strays, .part files), here
        # and not in the request that made the library.
        try:
            with self.replay_guard:
                library = self.replays
            if library:
                library.reconcile()
        except Exception as error:
            print(json.dumps({"ev": "replay_reconcile_failed", "error": repr(error)}), flush=True)
        while not self.replay_closed:
            time.sleep(max(0.5, min(5, self.replay_unsaved_seconds / 4, self.replay_grace_seconds or 5)))
            self.replay_grace_sweep()
            try:
                with self.replay_guard:
                    library = self.replays
                if library:
                    library.sweep()
            except Exception as error:
                print(json.dumps({"ev": "replay_sweep_failed", "error": repr(error)}), flush=True)

    def replay_hold(self, room, host=None, why="a player was welcomed", welcome=False):
        """The room holds the id of its next game's replay from its first welcome: reserved in
        the library (made here when it is not yet) and kept for the rosters. Never raises: a
        room runs whatever the library does.
        welcome: a player's room socket was opened. When the code's last member had left before
        that, this is a NEW room with the code: the upload grace of the players of the room
        before it ends here, as on the real server (add_match), so none of them uploads into the
        new room; the id the code still held is the new room's."""
        try:
            if welcome:
                with self.rooms.lock:
                    if room in self.replay_rooms_closed:
                        self.replay_rooms_closed.discard(room)
                        ended = [key for key in self.replay_grace if key[0] == room]
                        for key in ended:
                            del self.replay_grace[key]
                        self.replay_grace_rooms.pop(room, None)
                        print(json.dumps({"ev": "replay_grace_closed", "room": room, "players": [key[1] for key in ended],
                                          "why": "a new room has the code"}), flush=True)
            library = self.replay_library()
            if not library:
                return
            if not library.origin and host and self.replay_code.REPLAY_HOST_PATTERN.fullmatch(host):
                self.replay_site = "http://" + host
            replay_id = library.reserve_id(f"{room}@{self.replay_boot}", why)
            with self.rooms.lock:
                if not replay_id:
                    self.rooms.replay_notes.pop(room, None)
                elif any(code == room for code, _ in self.rooms.members):
                    self.rooms.replay_notes[room] = {
                        "id": replay_id, "link": (library.origin or self.replay_site) + "/replay/" + replay_id}
                else:
                    self.replay_release(room, at_once=True)
        except Exception as error:
            print(json.dumps({"ev": "replay_reserve_fault", "room": room, "error": repr(error)}), flush=True)

    def replay_release(self, room, at_once=False):
        """The room's last member left with no upload under its reserved id: the id is free again,
        at once when nobody of the room may still upload, else when the upload grace of its
        players has ended unused (replay_grace_sweep): until then a late upload of the game that
        was cut short is stored under the id the players were told."""
        try:
            self.rooms.replay_notes.pop(room, None)
            with self.rooms.lock:
                now = time.monotonic()
                until = max((record["until"] for (code, _), record in self.replay_grace.items() if code == room),
                            default=0)
                if not at_once and until > now:
                    self.replay_rooms_closed.add(room)
                    self.replay_grace_rooms[room] = until
                    return
                self.replay_grace_rooms.pop(room, None)
            with self.replay_guard:
                library = self.replays
            if library:
                library.release_id(f"{room}@{self.replay_boot}", "the room's last member left")
        except Exception as error:
            print(json.dumps({"ev": "replay_reserve_fault", "room": room, "error": repr(error)}), flush=True)

    def replay_seat(self, room, player):
        """Under rooms.lock: what replay_owner answers for a player seated in the room."""
        rooms = self.rooms
        mode = rooms.mode(room)
        members = sorted((seat, name) for (code, name), seat in rooms.members.items() if code == room)
        # The key a replay is kept under is the room's, as on the real server: a ranked room's
        # match id (the running one or the last one), else the room itself. The path's match
        # id is only compared, and only for ranked ("match" None: the upload answers 403).
        stored_room = f"{room}@{self.replay_boot}"
        last = rooms.match_numbers.get(room)
        sets = ([value for value in (rooms.matches.get(room), f"fixture-{room}-{last}" if last else None) if value]
                if mode == "ranked" else [])
        # Every room's game is stored: a room that is no queue match is a With Friends room ("private").
        return {"room": stored_room, "code": room, "player": player, "name": player,
                "mode": mode or ("casual" if self.replay_any_room else "private"),
                "link_only": room in self.replay_link_only_rooms, "sets": sets,
                "members": [{"slot": seat, "id": name, "name": name, "account": None} for seat, name in members]}

    def replay_left(self, room, player):
        """Under rooms.lock, just before the member's seat goes: the seat is remembered for the
        upload grace, with the room as it is now (its members, this player among them)."""
        if self.replay_grace_seconds <= 0:
            return
        now = time.monotonic()
        self.replay_grace.pop((room, player), None)
        while len(self.replay_grace) >= 256:
            self.replay_grace.pop(next(iter(self.replay_grace)))
        # "replay": the id the room holds now, for the game in progress (or its next one): the
        # one game this player may still upload (replay_owner).
        self.replay_grace[(room, player)] = {"until": now + self.replay_grace_seconds, "left": now,
                                             "owner": self.replay_seat(room, player),
                                             "replay": (self.rooms.replay_notes.get(room) or {}).get("id")}
        print(json.dumps({"ev": "replay_grace_open", "room": room, "player": player,
                          "seconds": self.replay_grace_seconds, "remembered": len(self.replay_grace)}), flush=True)

    def replay_grace_sweep(self):
        """Ends the grace records whose time is over and releases the replay ids closed rooms held
        for a game that was never uploaded."""
        try:
            now = time.monotonic()
            with self.rooms.lock:
                for key in [key for key, record in self.replay_grace.items() if now >= record["until"]]:
                    del self.replay_grace[key]
                self.replay_rooms_closed &= {code for code, _ in self.replay_grace}
                due = [room for room, until in self.replay_grace_rooms.items() if now >= until]
                for room in due:
                    del self.replay_grace_rooms[room]
                due = [room for room in due if not any(code == room for code, _ in self.rooms.members)]
            for room in due:
                self.replay_release(room, at_once=True)
        except Exception as error:
            print(json.dumps({"ev": "replay_grace_fault", "error": repr(error)}), flush=True)

    def replay_announce(self, owner, origin):
        """After a game's replay was stored under the room's id: the room holds its next game's
        id, and its players and watchers are told it ({"t":"replay","id","link"})."""
        room = owner["code"]
        self.replay_hold(room, why="the room's game before was stored")
        with self.rooms.lock:
            note = self.rooms.replay_notes.get(room)
            if not note:
                print(json.dumps({"ev": "replay_id_not_announced", "room": room,
                                  "why": "the room has no reserved id for its next game"}), flush=True)
                return
            message = {"t": "replay", **note}
            self.rooms.broadcast(room, None, message)
            self.rooms.to_watchers(room, frame(message))
            self.rooms.feed_replay_stored(room, owner.get("stored"), owner.get("early"))
            print(json.dumps({"ev": "replay_id_announced", "room": room, **note,
                              "players": sum(1 for code, _ in self.rooms.sockets if code == room),
                              "watchers": len(self.rooms.watchers.get(room, ()))}), flush=True)

    def replay_owner(self, ticket, match_id=None, said=None, game_id=None):
        """The fixture's upload ticket is the player id (or the fixture. ticket of the version
        checks). The room is the one the upload names (`said`, its X-Replay-Room header), else
        the ticket's, else the one the match id names, else the player's one. `game_id`: the
        game of the upload's path, which narrows what a player who left may still upload."""
        player, named = ticket, None
        if ticket.startswith("fixture."):
            try:
                payload = json.loads(base64.urlsafe_b64decode(ticket.removeprefix("fixture.")))
                player, named = payload["p"], payload.get("c")
            except (ValueError, KeyError, TypeError):
                player = None
        if not isinstance(said, str) or not 0 < len(said) <= 64:
            said = None
        rooms = self.rooms
        record = None
        with rooms.lock:
            seated = [room for room, name in rooms.members if name == player]
            hinted = re.fullmatch(r"fixture-(.+)-[0-9]+", match_id or "")
            # The upload grace: a room this player left (or that closed) less than
            # replay_grace_seconds ago.
            now = time.monotonic()
            graced = {code: record for (code, name), record in self.replay_grace.items()
                      if name == player and now < record["until"]}
            why = ("not a fixture player seated in one room that fits, and no room it left inside the upload "
                   "grace")
            if said is not None:
                # The upload names its game's room (X-Replay-Room). The fixture's ticket is only
                # the player id and names no room (the real server's ticket is one room's), so
                # this is what tells the late part of a game of the room the player LEFT from a
                # game of the room the player is in NOW. That room and no other: seated in it, or
                # left inside the grace; never a guess.
                room = said if said in seated else None
                late = said if room is None and said in graced else None
                why = ("the upload names a room (X-Replay-Room) this player is not seated in and did not leave "
                       "inside the upload grace")
            else:
                # No room named: the ticket's or the match id's room, else the one room the player
                # is seated in; a room the player left only when the ticket or the match id names
                # it, or when the player is seated in no room that fits (then the one left last).
                # Seated in several rooms (a seat is kept when a game's process ends with no
                # "leave"): the one whose room socket is open. Seated somewhere and still not
                # told which room: refused, never filed under a room the player left.
                live = [code for code in seated if (code, player) in rooms.sockets and (code, player) not in rooms.away]
                one = seated if len(seated) == 1 else live
                room = (named if named in seated else hinted[1] if hinted and hinted[1] in seated else
                        one[0] if len(one) == 1 else None)
                wanted = named or (hinted[1] if hinted else None)
                late = (wanted if wanted in graced and wanted not in seated else
                        max(graced, key=lambda code: graced[code]["left"])
                        if room is None and graced and not seated else None)
                if room is None and late is None and seated:
                    why = ("the upload names no room (no X-Replay-Room) and this player is seated in several: "
                           "none, or more than one, with its room socket open")
                if graced and (late is None or len(graced) > 1):
                    limited_print("replay_room_assumed", {
                        "player": player, "room": late if late is not None else room, "seated": seated,
                        "graced": sorted(graced),
                        "why": "the upload names no room (no X-Replay-Room) and this player also left a room "
                               "inside the upload grace"})
            if player not in {f"Doubles{seat}" for seat in range(4)} or (room is None and late is None):
                print(json.dumps({"ev": "replay_ticket_refused", "player": str(player)[:32], "seated": seated,
                                  "match": str(match_id)[:80], "graced": sorted(graced), "said": said,
                                  "why": why}), flush=True)
                return None
            if late is not None:
                record = graced[late]
                owner = dict(record["owner"])
                owner["grace"] = f"the player left the room {round(now - record['left'], 1)} s ago"
            else:
                owner = self.replay_seat(room, player)
            owner["match"] = ((match_id if match_id in owner["sets"] else None) if owner["mode"] == "ranked"
                              else owner["room"])
        if record is not None:
            # A player who left uploads the game that was in progress then, and no other: the
            # game stored under the id the room held when the player left, or the first one to be
            # stored under it while the room still holds it. Looked up outside the rooms' lock.
            held, refused = record.get("replay"), None
            with self.replay_guard:
                library = self.replays
            try:
                if held and game_id and library and library.reservation(owner["room"]) != held:
                    described = library.describe(held)
                    if not described or described.get("game") != game_id:
                        refused = (f"the room went on: the id it held when the player left ({held}) is "
                                   f"{'the replay of ' + described['game'] if described else 'no longer its'}, "
                                   f"not {game_id}'s")
            except Exception as error:
                refused = "the library could not be asked: " + repr(error)
            print(json.dumps({"ev": "replay_late_ticket", "room": late, "player": player, "accepted": not refused,
                              "left_seconds_ago": round(now - record["left"], 1), "game": game_id, "held": held,
                              "grace": self.replay_grace_seconds, **({"why": refused} if refused else {})}),
                  flush=True)
            if refused:
                return None
        return owner

    def server_close(self):
        self.rooms.feed_stop.set()
        for timer in self.rooms.timers:
            timer.cancel()
        with self.replay_guard:
            self.replay_closed = True
            if self.replays:
                self.replays.close()
                self.replays = None
        super().server_close()
        if self.turn:
            self.turn.terminate()
            self.turn.wait(timeout=5)
            self.turn.stdout.close()

    def handle_error(self, request, address):
        pass  # Expected fixture disconnects never print packet contents.


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, body, status=200):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def replay(self, method):
        """The replay library's requests. True when the path was one of them."""
        if (self.path.split("?", 1)[0].rstrip("/") != "/api/replays" and not self.path.startswith("/api/replays/")
                and not (method == "GET" and self.path.startswith("/replay/"))):
            return False
        library = self.server.replay_library()
        if not library:
            self.close_connection = True
            self.reply({"error": "This fixture could not open its replay library"}, 503)
            return True
        # The upload's own room (X-Replay-Room) and game (the path's last part) go with the ticket:
        # this fixture's ticket names no room (replay_owner).
        said = self.headers.get("X-Replay-Room")
        game_id = self.path.split("?", 1)[0].rstrip("/").rsplit("/", 1)[-1] if method == "PUT" else None

        def owner(ticket, match_id=None):
            return self.server.replay_owner(ticket, match_id, said, game_id)

        return self.server.replay_code.replay_request(self, method, library, owner, self.server.replay_announce)

    def do_POST(self):
        if self.replay("POST"):
            return
        if self.path.startswith(("/report/", "/expire/", "/blackout/", "/away/", "/back/", "/drop/")):
            count = int(self.headers.get("Content-Length", 0))
            if count > 4096:
                return self.reply({}, 413)
            body = json.loads(self.rfile.read(count))
            room = self.path.rsplit("/", 1)[-1]
            player = body.get("player")
            if player not in {f"Doubles{seat}" for seat in range(4)}:
                return self.reply({}, 400)
            rooms = self.server.rooms
            with rooms.lock:
                if self.path.startswith("/drop/"):
                    seconds = body.get("seconds", 15)
                    if not isinstance(seconds, (int, float)) or not 1 <= seconds <= 300:
                        return self.reply({}, 400)
                    rooms.drop(room, player, seconds)
                elif self.path.startswith("/blackout/"):
                    rooms.blackout(room, player)
                elif self.path.startswith("/away/"):
                    rooms.blocked.add((room, player))
                    connection = rooms.sockets.get((room, player))
                    if connection:
                        connection[0].shutdown(socket.SHUT_RDWR)
                elif self.path.startswith("/back/"):
                    rooms.blocked.discard((room, player))
                elif self.path.startswith("/expire/"):
                    rooms.expire(room, player)
                else:
                    rooms.reports[(room, player)] = body
            return self.reply({})
        if self.path != "/api/multiplayer/ticket":
            return self.reply({}, 404)
        count = int(self.headers.get("Content-Length", 0))
        if count > 4096:
            return self.reply({}, 413)
        body = json.loads(self.rfile.read(count))
        if isinstance(body, dict) and ("watch" in body or "watch_id" in body):
            # A watcher's ticket: nobody is seated. The fixture's watch ticket is the literal "watch" for
            # a room's name and "watch-id" for an id of the list (GET /v1/watch).
            by_id = "watch_id" in body
            name = body["watch_id" if by_id else "watch"]
            if not isinstance(name, str) or not 0 < len(name) <= 64 or "/" in name or "?" in name:
                limited_print("watch_ticket", {"room": str(name)[:64], "by_id": by_id, "given": False,
                                               "why": "not a room name"})
                return self.reply({}, 400)
            rooms = self.server.rooms
            with rooms.lock:
                room = rooms.watch_room(name) if by_id else name
                given = room is not None and rooms.watch_allowed(room)
                full = rooms.watch_full(server_code().watch_address(self)) if given else None
            limited_print("watch_ticket", {"room": name, "by_id": by_id, "given": given and not full, "full": full})
            if full:
                return self.watch_refuse(full)
            if not given:
                # Not fed, hidden by a player, or every player left it (until one is back).
                return self.reply({"error": server_code().WATCH_OVER}, 403)
            return self.reply({"url": "http://" + self.headers["Host"], "ticket": "watch-id" if by_id else "watch",
                               "watch": "/watch/" + name})
        room, player = body["room"], body["player_id"]
        if body.get("dev") != "orca-doubles-test" or player not in {f"Doubles{seat}" for seat in range(5)}:
            return self.reply({}, 403)
        with self.server.rooms.lock:
            members = self.server.rooms.members
            key = (room, player)
            if key in self.server.rooms.blocked:
                return self.reply({"error": "Service Unavailable"}, 503) if self.server.rooms.mode(room) else self.reply({"error": "room-recovering"}, 409)
            if key in self.server.rooms.expired:
                return self.reply({"error": "room-hold-expired"}, 409)
            if key not in members and not self.server.rooms.version_refusals:
                used = self.server.rooms.used_slots(room)
                size = 2 if self.server.rooms.mode(room) else 4
                if len(used) == size:
                    return self.reply({}, 409)
                members[key] = min(set(range(size)) - used)
        # This literal is a throwaway local fixture value, never a production ticket.
        host = self.headers["Host"]
        ticket = player
        if self.server.rooms.version_refusals:
            payload = {"p": player, "c": room, "l": body.get("lobby"), "m": body.get("mode"),
                       "k": body.get("players", 4),
                       "ob": self.server.role_versions.get(player[-1], body.get("ob"))}
            ticket = "fixture." + base64.urlsafe_b64encode(json.dumps(payload).encode()).decode()
        self.reply({"url": "http://" + host, "ticket": ticket, "direct": True, "ice": self.server.ice})

    def watch_refuse(self, full):
        self.reply({"error": server_code().WATCH_FULL, "full": True,
                    **({"address": True} if full == "address" else {})}, 503)

    def do_GET(self):
        if self.replay("GET"):
            return
        if self.path.split("?", 1)[0] == "/v1/watch":
            code, rooms, now = server_code(), self.server.rooms, time.monotonic()
            with rooms.lock:
                asked = rooms.watch_asked(code.replay_address_key(code.replay_address(self)), now)
                listed = rooms.watch_list(now) if asked else None
            return (self.reply(listed) if listed else
                    self.reply({"error": "Too many requests, try again in a minute"}, 429))
        if self.path.startswith("/diagnostics/"):
            with self.server.rooms.lock:
                return self.reply(self.server.rooms.diagnostics(self.path.rsplit("/", 1)[-1]))
        if self.path.startswith("/api/orca/keyframes/"):
            return self.keyframe("get")
        parsed = urllib.parse.urlsplit(self.path)
        room = parsed.path.rsplit("/", 1)[-1]
        raw_ticket = urllib.parse.parse_qs(parsed.query).get("ticket", [""])[0]
        if parsed.path.startswith("/watch/"):
            return self.watch(parsed.path[len("/watch/"):], raw_ticket)
        rooms = self.server.rooms
        ticket = None
        player = raw_ticket
        if rooms.version_refusals:
            try:
                ticket = json.loads(base64.urlsafe_b64decode(raw_ticket.removeprefix("fixture.")))
                player = ticket["p"]
                if ticket.get("c") != room or player not in {f"Doubles{seat}" for seat in range(4)}:
                    return self.reply({}, 403)
            except (ValueError, KeyError, TypeError):
                return self.reply({}, 403)
        with rooms.lock:
            if (room, player) in rooms.blocked:
                return self.reply({"error": "Service Unavailable"}, 503) if self.server.rooms.mode(room) else self.reply({"error": "room-recovering"}, 409)
            if ticket:
                refusal = rooms.admit(room, ticket)
                if refusal:
                    return self.reply(*refusal)
            elif (room, player) not in rooms.members:
                return self.reply({}, 403)
        self.send_response(101)
        self.send_header("Connection", "Upgrade")
        self.send_header("Upgrade", "websocket")
        accept = hashlib.sha1((self.headers["Sec-WebSocket-Key"] +
                               "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
        self.send_header("Sec-WebSocket-Accept", base64.b64encode(accept).decode())
        self.end_headers()
        connection = (self.connection, threading.Lock())
        self.server.replay_hold(room, self.headers.get("Host"), welcome=True)
        with rooms.lock:
            returning = (room, player) in rooms.joined
            rooms.away.discard((room, player))
            rooms.joined.add((room, player))
            rooms.sockets[(room, player)] = connection
            rooms.feed_room_changed(room, player)
            welcome = rooms.roster(room, player)
            rooms.connections.append({"room": room, "player": player, "returning": returning,
                                      "slot": rooms.members[(room, player)], "at": time.monotonic(),
                                      "hold_ms": welcome.get("hold_ms"),
                                      "away": [p["id"] for p in welcome["players"] if p.get("away")]})
            rooms.send(connection, welcome)
            if returning and rooms.peer_away_after_rejoin is not None:
                for peer in welcome["players"]:
                    if peer.get("away") and peer["id"] != player:
                        timer = threading.Timer(rooms.peer_away_after_rejoin, rooms.notify_away,
                                                (room, peer["id"]))
                        timer.daemon = True
                        rooms.timers.append(timer)
                        timer.start()
            for (code, name), other in list(rooms.sockets.items()):
                if code == room and name != player:
                    rooms.send(other, rooms.roster(room, name, "back" if returning else "join", player))
        departed = False
        try:
            while True:
                message = receive(self.rfile)
                with rooms.lock:
                    if message.get("t") == "ping":
                        rooms.send(connection, {"t": "pong", "at": message["at"]})
                    elif message.get("t") == "msg":
                        rooms.record(room, player, message["d"])
                        outgoing = {"t": "msg", "from": player, "d": message["d"]}
                        if message["d"].get("k") == "kf":
                            rooms.offers.append((message.get("to"), message["d"].get("id"), message["d"].get("f")))
                        target = message.get("to")
                        if target:
                            other = rooms.sockets.get((room, target))
                            if other:
                                rooms.send(other, outgoing)
                        else:
                            rooms.broadcast(room, player, outgoing)
                    elif message.get("t") == "fd":
                        rooms.feed_block(room, player, message)
                    elif message.get("t") == "fs":
                        rooms.feed_status(room, player, message)
                    elif rooms.mode(room) and message.get("t") in {"begin", "game-start", "game-report", "finish"}:
                        rooms.match_command(room, player, message)
                    elif message.get("t") in {"local-add", "local-remove"}:
                        error = rooms.local_command(room, player, message)
                        if error:
                            rooms.send(connection, {"t": "command-error", "action": message["t"], "error": error})
                        else:
                            for (code, name), other in list(rooms.sockets.items()):
                                if code == room:
                                    rooms.send(other, rooms.roster(room, name, "lobby", player))
                    elif message.get("t") == "leave":
                        rooms.member_leaves(room, player)
                        rooms.members.pop((room, player), None)
                        rooms.locals.pop((room, player), None)
                        rooms.drop_feed_if_empty(room)
                        for (code, name), other in list(rooms.sockets.items()):
                            if code == room and name != player:
                                rooms.send(other, rooms.roster(room, name, "leave", player))
                        rooms.set_by_games(room)
                        departed = True
                        break
        except (EOFError, OSError, ValueError):
            pass
        finally:
            with rooms.lock:
                if rooms.sockets.get((room, player)) is connection:
                    rooms.sockets.pop((room, player), None)
                    if not departed and (room, player) in rooms.members:
                        rooms.away.add((room, player))
                        rooms.notify_away(room, player)
                # The feed's sender left or lost its socket: another seat takes over at once (T2).
                rooms.feed_room_changed(room, player)
            self.close_connection = True

    def watch(self, room, ticket):
        """A feed watcher: the stored blocks of the room's game, then the live ones. It is in no
        seat and nothing it sends reaches the room, except ping (answered) and leave."""
        rooms = self.server.rooms
        key = self.headers.get("Sec-WebSocket-Key")
        status = 0
        if ticket == "watch-id":
            with rooms.lock:
                room = rooms.watch_room(room) or ""
        if ticket not in ("watch", "watch-id") or not room:
            status = 403
        elif not key:
            status = 400
        else:
            watcher = Watcher(self.connection, room, rooms.remove_watcher)
            watcher.address = server_code().watch_address(self)
            with rooms.lock:
                if rooms.feed_closed(room):
                    status = 403
                elif not any(code == room for code, _ in rooms.members) and room not in rooms.feeds:
                    status = 404
                elif not rooms.attach_watcher(room, watcher):
                    status = 403 if watcher.refused == "gone" else 503
        if status:
            limited_print("watcher_refused", {"room": room[:64], "status": status,
                                              "why": {403: "bad ticket, or the room has closed or is hidden",
                                                      400: "not a websocket request", 404: "no such room",
                                                      503: "too many watchers"}[status]})
            return self.watch_refuse(watcher.refused) if status == 503 else self.reply({}, status)
        reason = "socket closed"
        try:
            self.send_response(101)
            self.send_header("Connection", "Upgrade")
            self.send_header("Upgrade", "websocket")
            accept = hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
            self.send_header("Sec-WebSocket-Accept", base64.b64encode(accept).decode())
            self.end_headers()
            watcher.start()
            while True:
                message = receive(self.rfile)
                watcher.heard = time.monotonic()
                if not isinstance(message, dict):
                    continue
                if message.get("t") == "ping":
                    if not watcher.pong(message.get("at")):
                        reason = f"too slow: {watcher.pending_bytes} bytes unsent (pongs)"
                        break
                elif message.get("t") == "leave":
                    reason = "left"
                    break
        except (EOFError, OSError, ValueError, struct.error):
            pass
        finally:
            rooms.remove_watcher(room, watcher, reason)
            self.close_connection = True

    def keyframe(self, operation):
        parts = self.path.split("/")
        authorization = self.headers.get("Authorization", "")
        valid = authorization in {f"Ticket Doubles{seat}" for seat in range(4)}
        if self.server.rooms.version_refusals and authorization.startswith("Ticket fixture."):
            try:
                ticket = json.loads(base64.urlsafe_b64decode(authorization[len("Ticket fixture."):]))
                valid = ticket.get("p") in {f"Doubles{seat}" for seat in range(4)} and ticket.get("c") == parts[4]
            except (ValueError, TypeError, IndexError):
                valid = False
        if len(parts) != 6 or not valid:
            return self.reply({}, 403)
        capture = (parts[4], parts[5])
        rooms = self.server.rooms
        with rooms.lock:
            if operation == "put":
                count = int(self.headers.get("Content-Length", 0))
                if count > 128 * 1024 * 1024:
                    return self.reply({}, 413)
                if capture in rooms.captures:
                    return self.reply({"code": "exists"}, 409)
                rooms.captures[capture] = self.rfile.read(count)
                return self.reply({"id": capture[1], "size": count})
            if operation == "delete":
                rooms.captures.pop(capture, None)
                return self.reply({})
            data = rooms.captures.get(capture)
            if data is None:
                return self.reply({"code": "gone"}, 404)
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_PUT(self):
        if self.replay("PUT"):
            return
        self.keyframe("put")

    def do_DELETE(self):
        self.keyframe("delete")


def client(site, player, room, **fields):
    request = urllib.request.Request(site + "/api/multiplayer/ticket", json.dumps(
        {"dev": "orca-doubles-test", "room": room, "player_id": player, **fields}).encode(),
        {"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=3) as response:
        ticket = json.load(response)["ticket"]
    address = urllib.parse.urlsplit(site)
    sock = socket.create_connection((address.hostname, address.port), timeout=3)
    sock.sendall((f"GET /room/{room}?ticket={urllib.parse.quote(ticket)} HTTP/1.1\r\nHost: {address.netloc}\r\n"
                  "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                  "Sec-WebSocket-Key: dGVzdGRvdWJsZXNmaXh0dXJl\r\n\r\n").encode())
    stream = sock.makefile("rb")
    status = int(stream.readline().split()[1])
    headers = {}
    while line := stream.readline().strip():
        key, value = line.decode().split(":", 1)
        headers[key.lower()] = value.strip()
    if status != 101:
        body = stream.read(int(headers.get("content-length", 0)))
        stream.close()
        sock.close()
        raise FixtureRefusal(status, json.loads(body))
    return sock, stream


class FixtureRefusal(Exception):
    def __init__(self, status, body):
        self.status, self.body = status, body
        super().__init__(f"fixture HTTP {status}: {body.get('code', 'refused')}")


def self_test(turn_binary=None):
    server = Server(("127.0.0.1", 0), turn_binary)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    site = f"http://127.0.0.1:{server.server_port}"
    clients = []
    try:
        for seat in range(4):
            clients.append(client(site, f"Doubles{seat}", "dry444"))
            welcome = receive(clients[-1][1])
            assert welcome["room"]["doubles"] and welcome["room"]["queue"] == "private"
            assert welcome["participants"][-1]["slot"] == seat
        for seat, (sock, stream) in enumerate(clients):
            # Drain the expected subsequent roster joins, then check the complete mesh fan-out.
            for _ in range(3 - seat):
                assert receive(stream)["t"] == "join"
            sock.sendall(frame({"t": "msg", "d": {"k": "hello", "doubles": True}}, True))
        try:
            client(site, "Doubles4", "dry444")
            raise AssertionError("fifth client was accepted")
        except urllib.error.HTTPError as error:
            assert error.code == 409
        assert len(server.rooms.members) == 4
        for seat, (_, stream) in enumerate(clients):
            senders = {receive(stream)["from"] for _ in range(3)}
            assert senders == {f"Doubles{other}" for other in range(4) if other != seat}
        for seat in range(1, 4):
            clients[0][0].sendall(frame({"t": "msg", "to": f"Doubles{seat}",
                                       "d": {"k": "kf", "id": "dry-capture", "f": 240}}, True))
            assert receive(clients[seat][1])["d"]["f"] == 240
        assert len({capture for _, capture, _ in server.rooms.offers}) == 1
        # An ungraceful disconnect retains the seat and code; reconnect replaces only that socket.
        clients[3][0].shutdown(socket.SHUT_RDWR)
        clients[3][1].close()
        clients[3][0].close()
        for _, stream in clients[:3]:
            assert receive(stream)["t"] == "away"
        # A newcomer/reconnecting peer must see every retained away seat, not only the latest event.
        assert next(player for player in server.rooms.roster("dry444", "Doubles0")["players"]
                    if player["id"] == "Doubles3")["away"]
        clients[3] = client(site, "Doubles3", "dry444")
        resumed = receive(clients[3][1])
        assert resumed["room"]["code"] == "dry444" and resumed["participants"][-1]["slot"] == 3
        for _, stream in clients[:3]:
            assert receive(stream)["t"] == "back"
        clients[3][0].sendall(frame({"t": "leave"}, True))
        for _, stream in clients[:3]:
            verdict = receive(stream)
            assert verdict["t"] == "leave" and len(verdict["participants"]) == 3
        clients[2][0].shutdown(socket.SHUT_RDWR)
        clients[2][1].close()
        clients[2][0].close()
        for _, stream in clients[:2]:
            assert receive(stream)["t"] == "away"
        server.rooms.expire("dry444", "Doubles2")
        for _, stream in clients[:2]:
            verdict = receive(stream)
            assert verdict["t"] == "leave" and verdict["player"]["id"] == "Doubles2"
        for role in range(3):
            server.rooms.reports[("dry444", f"Doubles{role}")] = {"port": role + 1, "plug": 360 if role else None}
            server.rooms.record("dry444", f"Doubles{role}", {"k": "p", "x": 600, "h": "fixture-hash"})
        verify_diagnostics(server.rooms.diagnostics("dry444"), expected=3)
        bad = server.rooms.diagnostics("dry444")
        bad["reports"]["Doubles2"] = {"port": 3, "plug": 361}
        try:
            verify_diagnostics(bad, expected=3)
            raise AssertionError("different cross-machine plug frames accepted")
        except ValueError:
            pass
        late = server.rooms.diagnostics("dry444")
        late["reports"]["Doubles2"] = {"port": 3, "plug": 480, "capture": "later-capture"}
        verify_diagnostics(late, expected=3)
        bad = server.rooms.diagnostics("dry444")
        bad["hashes"]["Doubles1"] = {"600": "different"}
        try:
            verify_diagnostics(bad, expected=3)
            raise AssertionError("different final hashes accepted")
        except ValueError:
            pass
        print("PASS: four clients, fifth refused, six pairs, shared capture, retained away roster, "
              "recovery, leave, hold expiry, capture-scoped plugs and confirmed hashes")
    finally:
        for sock, stream in clients:
            stream.close()
            sock.close()
        server.shutdown()
        server.server_close()
    version_self_test()
    feed_self_test()
    queue_self_test()
    set_by_games_self_test()
    receipt_self_test()


def feed_protocol_self_test(only=""):
    """The feed's black-box tests (the production server's own, feed_protocol_test) against this fixture."""
    code = server_code()
    server = Server(("127.0.0.1", 0))
    server.replay_grace_seconds = 0
    threading.Thread(target=server.serve_forever, daemon=True).start()
    site = f"http://127.0.0.1:{server.server_port}"
    rooms = server.rooms
    events, made, results = [], [], []
    plain_log = rooms.feed_log

    def keep(event, **fields):
        events.append({"ev": event, **fields})
        plain_log(event, **fields)

    def post(body):
        request = urllib.request.Request(site + "/api/multiplayer/ticket", json.dumps(body).encode(),
                                         {"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(request, timeout=3) as response:
                return 200, json.load(response)
        except urllib.error.HTTPError as error:
            return error.code, {}

    def new_room(mode):
        room = f"feedt{len(made)}"
        made.append(room)
        if mode != "casual":
            rooms.feed_off_rooms.add(room)      # as a With Friends room on the production server
        return room

    def room_path(room, index):
        ticket = post({"dev": "orca-doubles-test", "room": room, "player_id": f"Doubles{index}"})[1]["ticket"]
        return f"/room/{room}?ticket={urllib.parse.quote(ticket)}"

    def watch_path(room):
        status, reply = post({"watch": room})
        return status, f"{reply['watch']}?ticket={reply['ticket']}&v=2" if status == 200 else None

    def check(name, passed, detail=""):
        results.append((name, bool(passed), detail))
        if not passed:
            print(f"FAIL: {name} [{detail}]", flush=True)

    rooms.feed_log = keep
    rooms.feed_settings(code.FEED_TEST_TIMES)
    try:
        code.feed_protocol_test(argparse.Namespace(
            port=server.server_port, new_room=new_room, room_path=room_path, watch=watch_path,
            times=rooms.feed_times, cap=rooms.feed_cap, check=check, events=lambda: list(events),
            tune=rooms.feed_settings, upload=None, only=only))
        failed = [name for name, passed, _ in results if not passed]
        assert not failed, failed
        if only:
            return print(f"PASS: live feed v2 on the fixture, only {only}: {len(results)} black-box checks")
        with rooms.lock:
            assert rooms.feed_total == 0, rooms.feed_total
        print(f"PASS: live feed v2 on the fixture, {len(results)} black-box checks (B1 to B28, P1 to P28), the same tests as "
              "the production server's: one sender and old watchers, the next games followed, standby and "
              "takeover, the splice equal to an undisturbed feed byte for byte, the old sender back, a garbage "
              "second seat, caps and limits, room closed, the sender picked by health, struggles and proven stalls, "
              "hashes and disputes, the public list, hidden rooms, watcher limits")
    finally:
        server.shutdown()
        server.server_close()


def feed_self_test(only=""):
    feed_protocol_self_test(only)
    if only:
        return
    code = server_code()
    server = Server(("127.0.0.1", 0))
    # No upload grace here: this test asks that a room's reserved replay id is free the moment its
    # last member has left (with a grace it is free when the grace ends unused).
    server.replay_grace_seconds = 0
    server.rooms.feed_settings("linger=0.6,tick=0.1")
    threading.Thread(target=server.serve_forever, daemon=True).start()
    site = f"http://127.0.0.1:{server.server_port}"
    rooms, room = server.rooms, "feed444"
    opened = []

    def fd(block):
        return {"t": "fd", "b": base64.b64encode(block).decode()}

    def watch(backlog):
        sock = socket.create_connection(("127.0.0.1", server.server_port), timeout=10)
        stream = sock.makefile("rb")
        opened.append((sock, stream))
        sock.sendall((f"GET /watch/{room}?ticket=watch HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                      "Sec-WebSocket-Key: dGVzdGRvdWJsZXNmaXh0dXJl\r\n\r\n").encode())
        assert int(stream.readline().split()[1]) == 101
        while stream.readline().strip():
            pass
        # First the state, then the open game's id and what is stored of it.
        state = receive(stream)
        assert state["t"] == "fd-state" and state["state"] == "live" and state["game"] == 1, state
        assert receive(stream) == {"t": "fd-game", "game": 1, **rooms.replay_notes[room], "compat": 0}
        assert [receive(stream) for _ in backlog] == backlog
        # After the backlog: the id and link of the room's game, as the players' roster has them.
        assert receive(stream) == {"t": "replay", **rooms.replay_notes[room]}
        with rooms.lock:
            return sock, stream, rooms.watchers[room][-1]

    def closed(stream, wanted=None):
        seen = []
        try:
            while True:
                seen.append(receive(stream).get("t"))
        except (EOFError, OSError, struct.error):
            pass
        assert wanted is None or wanted in seen, seen

    def gone():
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            with rooms.lock:
                if room not in rooms.watchers:
                    return
            time.sleep(0.02)
        raise AssertionError("the watcher was not removed")

    try:
        host = client(site, "Doubles0", room)
        opened.append(host)
        welcome = receive(host[1])
        assert welcome["t"] == "welcome" and welcome["replay"] == rooms.replay_notes[room]
        assert welcome["feed"] == {"v": 2, "accept": True, "quiet": 5, "elect": 1, "hash": 60, "chks": 15}
        assert re.fullmatch("[23456789abcdefghjkmnpqrstuvwxyz]{8}", welcome["replay"]["id"])
        assert welcome["replay"]["link"] == f"{site}/replay/{welcome['replay']['id']}"
        held = welcome["replay"]["id"]
        game = [fd(code.feed_test_head(2)), fd(code.feed_test_recs(0, 20)), fd(code.feed_test_recs(20, 18))]
        for message in game:
            host[0].sendall(frame(message, True))
        host[0].sendall(frame({"t": "ping", "at": 1}, True))
        assert receive(host[1]) == {"t": "pong", "at": 1}
        # A watcher that comes during the game gets what is stored of it.
        sock, stream, watcher = watch(game)
        for at, echoed in ((None, None), ("x" * 5000, None), (7, 7)):
            sock.sendall(frame({"t": "ping", "at": at} if at is not None else {"t": "ping"}, True))
            assert receive(stream) == {"t": "pong", "at": echoed}
        # Pongs count against the unsent limit like feed blocks.
        with watcher.cond:
            watcher.limit = 0
        sock.sendall(frame({"t": "ping", "at": 8}, True))
        closed(stream)
        gone()
        # A watcher that is not heard from is removed.
        sock, stream, watcher = watch(game)
        with watcher.cond:
            watcher.idle = 0.3
            watcher.cond.notify()
        closed(stream)
        gone()
        # The last member leaves: the open game ends (lost), and when nobody is back after the
        # wait the watcher gets the state closed, fd-end, and is closed.
        sock, stream, watcher = watch(game)
        host[0].sendall(frame({"t": "leave"}, True))
        closed(stream, "fd-end")
        gone()
        with rooms.lock:
            assert rooms.feed_closed(room) and rooms.feed_total == 0
        # The room closed with no upload: its reserved replay id is released.
        assert room not in rooms.replay_notes and held not in server.replays.held()
        print("PASS: feed backlog of an open game, the room's replay id in the welcome and to watchers, "
              "small pongs, pong limit, idle watcher removed, watchers let go when the room has emptied and its "
              "replay id released")
    finally:
        for sock, stream in opened:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            stream.close()
            sock.close()
        server.shutdown()
        server.server_close()

def receipt_self_test():
    server = Server(("127.0.0.1", 0), queue_mode="ranked")
    threading.Thread(target=server.serve_forever, daemon=True).start()
    site = f"http://127.0.0.1:{server.server_port}"
    clients = []
    try:
        for role in (0, 1):
            clients.append(client(site, f"Doubles{role}", "receipt355"))
            receive(clients[-1][1])
        receive(clients[0][1])
        clients[0][0].sendall(frame({"t": "begin"}, True))
        starts = [receive(stream) for _, stream in clients]
        match = starts[0]["matchId"]
        for kind in ("game-report", "finish"):
            report = {"t": kind, "matchId": match, "winner": "Doubles0"}
            if kind == "game-report":
                report["id"] = "g120"
            server.rooms.drop_receipts = 1
            for sock, _ in clients:
                sock.sendall(frame(report, True))
            deadline = time.monotonic() + 2
            while not server.rooms.lost_receipts or server.rooms.lost_receipts[-1]["t"] != ("game-result" if kind == "game-report" else "result"):
                assert time.monotonic() < deadline, "receipt was not recorded/dropped"
                time.sleep(0.01)
            # No new gameplay report is generated: resend the exact wire payload after rejoin.
            clients[1][0].shutdown(socket.SHUT_RDWR)
            clients[1][1].close()
            clients[1][0].close()
            assert receive(clients[0][1])["t"] == "away"
            clients[1] = client(site, "Doubles1", "receipt355")
            receive(clients[1][1])
            assert receive(clients[0][1])["t"] == "back"
            clients[1][0].sendall(frame(report, True))
            verdicts = [receive(stream) for _, stream in clients]
            assert verdicts[0] == verdicts[1] == server.rooms.lost_receipts[-1]
            matching = [entry for entry in server.rooms.commands if entry["t"] == kind]
            assert all({key: value for key, value in entry.items() if key != "player"} == report for entry in matching)
        assert len(server.rooms.receipts) == 2
        print("PASS: report fixture loses game/final receipts, rejoins, replays identical reports and returns recorded receipts")
    finally:
        for sock, stream in clients:
            stream.close()
            sock.close()
        server.shutdown()
        server.server_close()


def queue_self_test():
    for mode, recovery in (("casual", True), ("casual", False), ("ranked", True)):
        server = Server(("127.0.0.1", 0), queue_mode=mode, recovery=recovery)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        site = f"http://127.0.0.1:{server.server_port}"
        clients = []
        try:
            for role in (0, 1):
                clients.append(client(site, f"Doubles{role}", "queue354"))
                welcome = receive(clients[-1][1])
                assert welcome["room"]["queue"] == mode
                assert welcome["room"].get("recovery", False) is recovery
                assert welcome["room"]["size"] == 2 and not welcome["room"]["doubles"]
            assert receive(clients[0][1])["t"] == "join"
            clients[0][0].sendall(frame({"t": "begin"}, True))
            starts = [receive(stream) for _, stream in clients]
            assert starts[0]["matchId"] == starts[1]["matchId"]
            match = starts[0]["matchId"]
            for sock, _ in clients:
                sock.sendall(frame({"t": "game-report", "matchId": match,
                                    "id": "g120", "winner": "Doubles0"}, True))
            assert all(receive(stream)["t"] == "game-result" for _, stream in clients)
            # Socket-only outage holds the seat and puts away/back in the other peer's roster.
            server.rooms.drop("queue354", "Doubles1", 0.05)
            # The dropped client closes its end, as a game does when its stream ends: on Windows (seen on
            # 10.0.26300) the server's own shutdown does not wake its thread that waits in recv.
            clients[1][1].close()
            clients[1][0].close()
            assert receive(clients[0][1])["t"] == "away"
            time.sleep(0.06)
            clients[1] = client(site, "Doubles1", "queue354")
            assert receive(clients[1][1])["matchId"] == match
            assert receive(clients[0][1])["t"] == "back"
            if mode == "ranked":
                server.rooms.forfeit("queue354", "Doubles1")
                for _, stream in clients:
                    verdict = receive(stream)
                    assert verdict["disposition"] == "forfeit" and verdict["ranking"][0] == "Doubles0"
                    assert receive(stream)["t"] == "set-over"
        finally:
            for sock, stream in clients:
                stream.close()
                sock.close()
            server.shutdown()
            server.server_close()
    print("PASS: casual/ranked welcome opt-in, legacy omission, stable match, game agreement, socket drop/rejoin, server forfeit")


def set_by_games_self_test():
    """A ranked set decided by its games stays decided when a player leaves, or is lost, after "GAME!"."""
    for games, lost, wanted in ((2, False, ["Doubles1", "Doubles0"]), (2, True, ["Doubles1", "Doubles0"]),
                                (1, True, ["Doubles0", "Doubles1"])):
        server = Server(("127.0.0.1", 0), queue_mode="ranked")
        threading.Thread(target=server.serve_forever, daemon=True).start()
        site = f"http://127.0.0.1:{server.server_port}"
        clients = []
        try:
            for role in (0, 1):
                clients.append(client(site, f"Doubles{role}", "games355"))
                receive(clients[-1][1])
            receive(clients[0][1])
            clients[0][0].sendall(frame({"t": "begin"}, True))
            match = [receive(stream) for _, stream in clients][0]["matchId"]
            for game in range(games):
                for sock, _ in clients:
                    sock.sendall(frame({"t": "game-report", "matchId": match, "id": f"g{game}", "winner": "Doubles1"}, True))
                assert all(receive(stream)["t"] == "game-result" for _, stream in clients)
            if lost:
                server.rooms.forfeit("games355", "Doubles1")
            else:
                clients[1][0].sendall(frame({"t": "leave"}, True))
                assert receive(clients[0][1])["t"] == "leave"
            verdict = receive(clients[0][1])
            assert verdict["t"] == "result" and verdict["ranking"] == wanted, verdict
            assert verdict["disposition"] == ("games" if games == 2 else "forfeit"), verdict
            assert receive(clients[0][1])["t"] == "set-over" and "games355" not in server.rooms.matches
        finally:
            for sock, stream in clients:
                stream.close()
                sock.close()
            server.shutdown()
            server.server_close()
    print("PASS: a ranked set decided by its games stays decided when its winner leaves or is lost; an undecided one is a forfeit")


def version_self_test():
    server = Server(("127.0.0.1", 0), version_refusals=True, owner_relaunch=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    site = f"http://127.0.0.1:{server.server_port}"
    clients = []

    def connect(room, role, version, key, **fields):
        peer = client(site, f"Doubles{role}", room, ob=version, mode="orca-rsbe01", players=4,
                      lobby={"version": 1, "minPlayers": 2, "maxLocalPlayers": 1,
                             "compatibility": key}, **fields)
        clients.append(peer)
        assert receive(peer[1])["room"]["code"] == room
        return peer

    def refuse(room, version, key, expected, role=1):
        before = dict(server.rooms.members)
        try:
            connect(room, role, version, key)
            raise AssertionError("mismatched lobby was accepted")
        except FixtureRefusal as error:
            assert error.status == 403 and error.body == expected, error.body
        assert server.rooms.members == before

    def disconnect(peer, room, role, leave=False):
        if leave:
            peer[0].sendall(frame({"t": "leave"}, True))
        else:
            peer[0].shutdown(socket.SHUT_RDWR)
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with server.rooms.lock:
                ready = ((room, f"Doubles{role}") not in server.rooms.members if leave else
                         (room, f"Doubles{role}") in server.rooms.away)
            if ready:
                return
            time.sleep(0.01)
        raise AssertionError("fixture did not observe disconnect")

    try:
        connect("old444", 0, "0.3.47", "old-key")
        refuse("old444", "0.3.48", "new-key", {"error": HOST_OLDER, "code": "host_older",
                                               "host_version": "0.3.47", "your_version": "0.3.48"})
        connect("new444", 0, "0.3.49", "new-key")
        refuse("new444", "0.3.48", "old-key", {"error": HOST_NEWER, "code": "host_newer",
                                               "host_version": "0.3.49", "your_version": "0.3.48"})
        connect("same444", 0, "0.3.48", "disc-a")
        refuse("same444", "0.3.48", "disc-b", {"error": LOBBY_MISMATCH, "code": "lobby_mismatch",
                                                 "host_version": "0.3.48", "your_version": "0.3.48"})
        refuse("old444", None, "new-key", {"error": LOBBY_MISMATCH, "code": "lobby_mismatch",
                                            "host_version": "0.3.47"})
        assert lobby_mismatch(False, "0.3.47", "0.3.48")["code"] == "lobby_mismatch"
        assert lobby_mismatch(True, "0.3.9", "0.3.10")["code"] == "host_older"
        # A version alone is not a compatibility key; matching lobbies still admit.
        connect("old444", 1, "0.3.48", "old-key")
        refuse("old444", "0.3.49", "another-key", {"error": LOBBY_MISMATCH,
               "code": "lobby_mismatch", "your_version": "0.3.49"}, role=0)
        assert not server.rooms.version_events[-1].get("why")

        # Empty after an explicit leave, and empty except for the owner's held seat.
        for held in (False, True):
            room = "held444" if held else "empty444"
            peer = connect(room, 0, "0.3.47", "old-key")
            disconnect(peer, room, 0, leave=not held)
            before = len(server.rooms.version_events)
            connect(room, 0, "0.3.48", "new-key")
            assert server.rooms.version_events[before:] == [
                {"ev": "orca_room_started_over", "why": "owner_relaunch", "room": room}]
            assert server.rooms.lobbies[room]["ob"] == "0.3.48"
            assert server.rooms.members[(room, "Doubles0")] == 0
        # A friend's held seat prevents an owner reset too.
        owner = connect("busy444", 0, "0.3.47", "old-key")
        friend = connect("busy444", 1, "0.3.47", "old-key")
        disconnect(friend, "busy444", 1)
        disconnect(owner, "busy444", 0)
        refuse("busy444", "0.3.48", "new-key", {"error": LOBBY_MISMATCH,
               "code": "lobby_mismatch", "your_version": "0.3.48"}, role=0)
        print("PASS: upgrade 403 host_older/host_newer/lobby_mismatch bodies, numeric versions, "
              "matching keys, empty/held owner relaunch, occupied-room refusal")
    finally:
        for sock, stream in clients:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            stream.close()
            sock.close()
        server.shutdown()
        server.server_close()


def verify_diagnostics(data, expected=4):
    reports = data["reports"]
    if len(reports) < expected:
        raise ValueError("waiting for reports from both machines")
    batches = {}
    for report in reports.values():
        if report.get("plug") is not None:
            batches.setdefault(report.get("capture", "initial"), set()).add(report["plug"])
    if not batches or any(len(plugs) != 1 for plugs in batches.values()):
        raise ValueError("cross-machine plug frames differ within a capture")
    ports = [report["port"] for report in reports.values() if report.get("port") is not None]
    if len(ports) != len(set(ports)):
        raise ValueError("duplicate ports across machines")
    active = data["active"]
    hashes = [data["hashes"].get(name, {}) for name in active]
    common = set.intersection(*(set(values) for values in hashes)) if hashes else set()
    if not common:
        raise ValueError("no common confirmed frame hash")
    for frame_number in common:
        if len({values[frame_number] for values in hashes}) != 1:
            raise ValueError(f"confirmed frame {frame_number} differs across machines")
    latest = max(map(int, common))
    if latest < min(data["frames"].get(name, 0) for name in active) - 120:
        raise ValueError("common confirmed hashes stopped before the end of the run")
    return latest


def post_fixture(site, path, body):
    request = urllib.request.Request(site + path, json.dumps(body).encode(), {"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=3) as response:
        return json.load(response)


def verify_gameplay(work, masks):
    """Require actual human fighter records and a return to CSS for every requested fight."""
    for index, mask in enumerate(masks, 1):
        expected = {port for port in range(4) if mask & (1 << port)}
        for path in Path(work).glob(f"user-*/probe-fight-{index}.bin"):
            record = path.read_bytes()
            humans = {port for port in range(4) if record[port * 0x5c + 1] == 0}
            if humans != expected:
                raise RuntimeError(f"fight {index}: {path.parent.name} humans {humans}, expected {expected}")
        host_probe = Path(work) / "user-0" / f"probe-fight-{index}.bin"
        if not host_probe.exists():
            raise RuntimeError(f"fight {index}: no host fighter record")
    host_log = (Path(work) / "peer-0.log").read_text()
    scenes = re.findall(r"Scene frame (\d+): .* -> (\w+)", host_log)
    fights = [offset for offset, (_, scene) in enumerate(scenes) if scene == "scMelee"]
    if len(fights) < len(masks):
        raise RuntimeError("not all requested fights began")
    for offset in fights[:len(masks)]:
        if not any(scene == "scSelctCharacter" for _, scene in scenes[offset + 1:]):
            raise RuntimeError("a requested fight did not return to character select")


def verify_queue_run(args, work, diagnostics, errors):
    drops = [drop for drop in diagnostics["drops"] if drop["room"] == args.room]
    if not args.expect_ranked_reconciliation and (not drops or min(drop["seconds"] for drop in drops) < 15):
        raise RuntimeError("queue check needs a scheduled room drop of at least 15 seconds")
    if not any(command["t"] == "begin" for command in diagnostics["commands"]):
        raise RuntimeError("queue match never began")
    logs = [(Path(work) / f"peer-{role}.stdout.log").read_text() for role in (0, 1)]
    if args.expect_ranked_reconciliation:
        if errors or args.queue != "ranked" or len(diagnostics["lost_receipts"]) != 1:
            raise RuntimeError("ranked reconciliation requires one missing game receipt and no error")
        lost = diagnostics["lost_receipts"][0]
        verdicts = diagnostics["verdicts"]
        final_index = next(i for i, v in enumerate(verdicts) if v["t"] == "result")
        earlier_index = next(i for i, v in enumerate(verdicts)
                             if v.get("id") == lost["id"] and v["t"] == "game-result")
        if not 0 < final_index < earlier_index:
            raise RuntimeError("ranked receipts did not cross the final in the required order")
        for role, log in enumerate(logs):
            results = [json.loads(line[len("orca result "):])
                       for line in log.splitlines() if line.startswith("orca result ")]
            games = [r for r in results if r.get("k") == "game"]
            finals = [r for r in results if r.get("k") == "set"]
            if len(games) != 2 or {r["n"] for r in games} != {1, 2} or len(finals) != 1:
                raise RuntimeError("ranked game/final receipts were missing or applied more than once")
            if results[-1] != finals[0] or finals[0]["score"] != ([2, 0] if role == 0 else [0, 2]):
                raise RuntimeError("ranked final published before the full tally was reconciled")
        for player in ("Doubles0", "Doubles1"):
            reports = [c for c in diagnostics["commands"]
                       if c["player"] == player and c["t"] == "game-report" and c["id"] == lost["id"]]
            if len(reports) < 2 or any(report != reports[0] for report in reports):
                raise RuntimeError("missing ranked game did not resend its original identity/payload")
        print("PASS: earlier ranked game receipt follows later game and final; two games once, full final tally", flush=True)
    elif args.expect_queue_ending == "network":
        if not args.no_recovery or not errors:
            raise RuntimeError("legacy queue did not produce its network ending")
        if any("room-away self" in log or "room-back self" in log for log in logs):
            raise RuntimeError("legacy queue entered recovery")
    elif args.expect_queue_ending == "forfeit":
        dropped = int(drops[-1]["player"][-1])
        if not any(command["t"] == "game-start" for command in diagnostics["commands"]):
            raise RuntimeError("ranked fight never reported that its fighters were in")
        if drops[-1]["seconds"] < (args.hold_ms / 1000 if args.hold_ms is not None else 90):
            raise RuntimeError("ranked forfeit check requires an outage exceeding the hold")
        if errors.get(dropped) != ("orca error network Lost the connection to the match. "
                                   "Press Play to look for a new one."):
            raise RuntimeError("absent ranked peer did not end its expired hold as a network loss")
        if args.queue != "ranked" or not any(v.get("disposition") == "forfeit" for v in diagnostics["verdicts"]):
            raise RuntimeError("fixture did not decide a ranked forfeit")
        results = [json.loads(line[len("orca result "):])
                   for line in logs[1 - dropped].splitlines() if line.startswith("orca result ")]
        if not any(result.get("by") == "forfeit" and result.get("out") == "won" for result in results):
            # A forfeit can close before an unmatched game has any game verdict. The
            # authoritative outcome must show while that report remains retryable;
            # its unknown score must not be published as a completed tally.
            winner = 1 - dropped
            ui_log = (Path(work) / f"peer-{winner}.log").read_text()
            if "Set end: the room's verdict: won by forfeit score pending" not in ui_log:
                raise RuntimeError("server's winning forfeit verdict never reached the other player")
            reports = [c for c in diagnostics["commands"] if c["player"] == f"Doubles{winner}" and c["t"] == "game-report"]
            if len(reports) < 2 or any(c != reports[0] for c in reports):
                raise RuntimeError("unsettled game did not retain and resend its original report")
            if any(result.get("k") == "set" for result in results):
                raise RuntimeError("forfeit published an unreconciled score")
            print("PASS: authoritative forfeit shown with score pending; unsettled game report remains retryable", flush=True)
        if any(command["t"] == "finish" and "winner" in command for command in diagnostics["commands"]):
            raise RuntimeError("engine claimed the set during recovery")
    else:
        if errors:
            raise RuntimeError("recovering queue ended with an error")
        if not any(("room-back self" in log and "kept same-seat" in log) or
                   (args.expect_report_replay and "same-seat-fresh-drop-in" in log) for log in logs):
            raise RuntimeError("dropped queue socket did not recover its same seat/session")
        drop = drops[-1]
        backs = [connection for connection in diagnostics["connections"]
                 if connection["player"] == drop["player"] and connection["returning"]]
        if not backs or backs[-1]["at"] - drop["at"] < 15:
            raise RuntimeError("room socket was not absent for 15 seconds")
    if args.expect_crossed_holds:
        returning = [entry for entry in diagnostics["connections"]
                     if entry["player"] == "Doubles0" and entry["returning"] and
                     entry["away"] == ["Doubles1"]]
        if not returning or not 0 <= returning[-1]["hold_ms"] < 10000:
            raise RuntimeError("crossed hold did not return with a small self remainder and away peer")
        peer_drop = next(drop for drop in drops if drop["player"] == "Doubles1")
        if returning[-1]["at"] >= peer_drop["at"] + 90:
            raise RuntimeError("crossed peer was no longer inside its independent hold")
        if 0 in errors:
            raise RuntimeError("returning player departed before the peer's verdict")
        print("PASS: self WELCOME small remainder preserves the still-away peer's independent hold and verdict", flush=True)
    if args.expect_report_replay:
        if not diagnostics["lost_receipts"]:
            raise RuntimeError("report replay run did not lose a receipt")
        dropped = drops[-1]["player"]
        seats = [entry["slot"] for entry in diagnostics["connections"]
                 if entry["room"] == args.room and entry["player"] == dropped]
        if len(seats) < 2 or len(set(seats)) != 1:
            raise RuntimeError("report replay did not retain its original seat")
        reports = [entry for entry in diagnostics["commands"]
                   if entry["player"] == dropped and entry["t"] in {"game-report", "finish"}]
        if len(reports) < 2 or any(entry != reports[0] for entry in reports):
            raise RuntimeError("dropped peer did not replay identical report bytes/identity")
        for log in logs:
            results = [line for line in log.splitlines() if line.startswith("orca result ")]
            if len(results) != 1:
                raise RuntimeError(f"report replay applied {len(results)} local results instead of one")
        print("PASS: engine report replay after lost receipt and rejoin; stable payload, one result per peer", flush=True)
    check = "receipt reconciliation" if args.expect_ranked_reconciliation else args.expect_queue_ending or "same-seat recovery"
    print(f"PASS: {args.queue} queue {check}; "
          f"room drops {[(d['player'], d['seconds']) for d in drops]}", flush=True)


def run(args):
    # Preserve callers of this runner that predate the optional queue/version fields.
    for name, default in {"role_binary": [], "expect_version_refusal": [], "queue": None,
                          "expect_queue_ending": None, "expect_report_replay": False,
                          "expect_ranked_reconciliation": False, "expect_fight": [],
                          "local": [], "scratch": None, "friend_from_queue": None}.items():
        if not hasattr(args, name):
            setattr(args, name, default)
    address = urllib.parse.urlsplit(args.site)
    if address.scheme != "http" or not isolated_host(address.hostname) or address.username or address.password:
        raise ValueError("--site must be a loopback or isolated LAN dev fixture")
    if args.hold_expiry and args.seconds < 120:
        raise ValueError("--hold-expiry needs at least 120 seconds for the 90-second hold")
    roles = [int(role) for role in args.roles.split(",")]
    local = local_counts(args.local if isinstance(args.local, list) else [])
    if args.friend_from_queue is not None and (args.friend_from_queue not in roles or args.queue or local):
        raise ValueError("--friend-from-queue needs a single-seat friends joiner in this run")
    if (args.queue or getattr(args, "ordinary", False)) and local:
        raise ValueError("local players require friends doubles")
    if not set(local) <= set(roles) or sum(local.get(role, 1) for role in roles) > 4:
        raise ValueError("local players must belong to this run and fit its four seats")
    if local and len(roles) > 3:
        raise ValueError("co-seat runs use at most three headless instances")
    ports_by_role = {role: role + 1 + sum(count - 1 for owner, count in local.items() if owner < role)
                     for role in roles}
    if len(set(roles)) != len(roles) or not set(roles) <= set(range(4)):
        raise ValueError("roles must be distinct values from 0..3")
    binaries = role_values(args.role_binary)
    if not args.binary and any(str(role) not in binaries for role in roles):
        raise ValueError("each role needs --binary or --role-binary")
    version_refused = role_values(args.expect_version_refusal)
    if not set(map(int, version_refused)) <= set(roles) - {0}:
        raise ValueError("expected version refusals must name joiners in --roles")
    if any(code not in {"host_older", "host_newer", "lobby_mismatch"} for code in version_refused.values()):
        raise ValueError("expected version refusal must be host_older, host_newer or lobby_mismatch")
    if version_refused and (args.defer_role or args.events):
        raise ValueError("version refusal checks start all roles directly")
    version_refused_seen = set()
    players = []
    role_inputs = dict(value.split("=", 1) for value in args.input_role)
    role_blackouts = dict(value.split("=", 1) for value in args.blackout_role)
    events = json.loads(Path(args.events).read_text()) if args.events else []
    deferred = set(args.defer_role)
    if not deferred <= set(roles) or any(event.get("role", 0) not in roles for event in events):
        raise ValueError("deferred/event roles must belong to --roles")
    refused = set(args.refused_role)
    refused_seen = set()
    queue_errors = {}
    with tempfile.TemporaryDirectory(prefix="orca-doubles-", dir=args.scratch) as work:
        try:
            print(f"Fixture PID: {os.getpid()}", flush=True)
            if getattr(args, "dump_stacks", False):
                faulthandler.register(signal.SIGUSR1, file=sys.stderr, all_threads=True)

            def version_refusal(role, text):
                errors = [line for line in text.splitlines() if line.startswith("orca error ")]
                for line in errors:
                    code = version_refused.get(str(role))
                    sentence = {"host_older": HOST_OLDER, "host_newer": HOST_NEWER,
                                "lobby_mismatch": LOBBY_MISMATCH}.get(code)
                    if sentence and line == f"orca error room_mismatch {sentence}":
                        version_refused_seen.add(str(role))
                        print(f"peer {role}: {line}", flush=True)
                    else:
                        raise RuntimeError(f"peer {role}: {line}")
                return str(role) in version_refused_seen

            def spawn(role):
                user = Path(work) / f"user-{role}"
                user.mkdir()
                environment = {"PATH": os.environ.get("PATH", ""),
                               "ORCA_SESSION": "1", "ORCA_TEST_COMMANDS": "1", "ORCA_TEST_ROOM_DROP": "1",
                               "ORCA_TEST_DEV_GAME": "orca-doubles-test", "ORCA_SITE": args.site,
                               "ORCA_ROOM": args.room, "ORCA_JOIN": "0" if role == 0 else "1",
                               "ORCA_TEST_PLAYER": f"Doubles{role}", "ORCA_NAME": f"Doubles{role}",
                               "ORCA_DIRECT": "1", "ORCA_DIRECT_LOOPBACK": "1", "ORCA_DIRECT_STUN": "0"}
                if role in local:
                    environment["SUBSPACE_STDIO"] = "1"
                    environment["SUBSPACE_GAME"] = "doubles-fixture"
                if args.queue or role == args.friend_from_queue:
                    # Public matchmaking is entered by host/join from the game's own lobby.
                    # ORCA_ROOM's startup shortcut intentionally does not arm the queue header.
                    environment["ORCA_ROOM"] = f"qhome{role}"
                    environment["ORCA_JOIN"] = "0"
                # Headless peers still start the input layer: never let one open a controller or a
                # GameCube adapter that is plugged into this machine (it is somebody's).
                environment.update({"ORCA_NO_LOCAL_INPUT": "1",
                                    "SDL_JOYSTICK_HIDAPI": "0", "SDL_JOYSTICK_HIDAPI_GAMECUBE": "0",
                                    "SDL_HIDAPI_LIBUSB": "0", "SDL_JOYSTICK_IOKIT": "0", "SDL_JOYSTICK_MFI": "0",
                                    "SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT": "0x0000/0x0000"})
                if args.transport == "turn":
                    environment["ORCA_DIRECT_FORCE"] = "turn"
                if os.name == "nt":
                    environment["SystemRoot"] = os.environ.get("SystemRoot", r"C:\Windows")
                environment["ORCA_SCENES"] = "1"
                if role_blackouts:
                    # The knob adds test=true to the compatibility key. Keep every peer in
                    # that test setup, while only the requested role blacks out during the run.
                    environment["ORCA_TEST_BLACKOUT"] = role_blackouts.get(
                        str(role), "1000000-1000001")
                if args.probe:
                    environment["ORCA_UX_PROBE"] = str(Path(args.probe).resolve())
                input_path = role_inputs.get(str(role), args.input)
                if input_path and not local:
                    environment["ORCA_INPUT"] = str(Path(input_path).resolve())
                if args.profile:
                    environment["ORCA_PROFILE"] = args.profile
                if args.mod_dir:
                    environment["ORCA_MOD_DIR"] = str(Path(args.mod_dir).resolve())
                    environment["ORCA_SD_CACHE"] = str(Path(work) / "sd-cache")
                stderr = open(Path(work) / f"peer-{role}.log", "w")
                binary = binaries.get(str(role), args.binary)
                print(f"peer {role} binary: {binary}", flush=True)
                command = [file_argument(binary), "-p", "headless", "-u", str(user), "-v", "Null",
                           "-C", "Dolphin.DSP.Backend=No Audio Output",
                           "-C", "Dolphin.Input.BackgroundInput=True", "-C", "Logger.Logs.ROLLBACK=True",
                           "-C", "Logger.Logs.NETPLAY=True", "-C", "Logger.Options.Verbosity=3"]
                command += ["-e", file_argument(args.disc)]
                process = subprocess.Popen(command, env=environment, cwd=user, stdin=subprocess.PIPE,
                                           stdout=subprocess.PIPE, stderr=stderr, text=True, bufsize=1)
                lines = queue.Queue()
                page = FixturePage(args.site, role, role in local)
                def read_output(proc=process, output=lines, role_number=role, page=page):
                    with open(Path(work) / f"peer-{role_number}.stdout.log", "w") as log:
                        for line in proc.stdout:
                            log.write(line)
                            log.flush()
                            output.put(line.rstrip())
                            if role_number in local:
                                replies = page.receive(line)
                                if replies:
                                    proc.stdin.write("".join(replies))
                                    proc.stdin.flush()
                threading.Thread(target=read_output, daemon=True).start()
                players.append((role, process, stderr, lines))
                caps = role_caps(role, local, args.queue)
                if role == args.friend_from_queue:
                    caps = caps.rstrip() + " host queue2 pick-casual\n"
                process.stdin.write(caps)
                if input_path and local:
                    # One script may contain independent rules for both of this role's ports.
                    process.stdin.write("test-input " + str(Path(input_path).resolve()) + "\n")
                process.stdin.flush()
                # Tickets assign seats in arrival order. Wait for every role, since a slow
                # ticket for role 1 must not let role 2 claim its port and invalidate pad scripts.
                deadline = time.monotonic() + 90
                queue_commanded = False
                while time.monotonic() < deadline:
                    if version_refused:
                        output = Path(work) / f"peer-{role}.stdout.log"
                        if output.exists() and version_refusal(role, output.read_text()):
                            return
                    with open(Path(work) / f"peer-{role}.log") as log:
                        text = log.read()
                    if args.queue and not queue_commanded and re.search(r"Scene frame .* -> scSelctCharacter", text):
                        process.stdin.write(f"{'host' if role == 0 else 'join'} {args.room}\n")
                        process.stdin.flush()
                        queue_commanded = True
                    if (role == args.friend_from_queue and not queue_commanded and
                            "Online menu: exit code 30: orca menu online casual" in text and
                            re.search(r"Scene frame .* -> scSelctCharacter", text)):
                        process.stdin.write(f"join {args.room}\n")
                        process.stdin.flush()
                        queue_commanded = True
                        print(f"peer {role}: joining friend from the casual queue select", flush=True)
                    assignment = room_assignment(text, args.room,
                                                 args.queue or role == args.friend_from_queue)
                    if assignment:
                        if int(assignment[1]) != ports_by_role[role]:
                            raise RuntimeError(f"peer {role} owns unexpected seat {assignment[1]}")
                        if role in local:
                            with urllib.request.urlopen(args.site + "/diagnostics/" + args.room, timeout=3) as response:
                                roster = json.load(response)
                            if len(roster.get("local_seats", {}).get(f"Doubles{role}", [])) != 1:
                                time.sleep(0.1)
                                continue
                        break
                    if process.poll() is not None:
                        raise RuntimeError(f"peer {role} exited before owning its room seat")
                    time.sleep(0.1)
                else:
                    raise RuntimeError(f"peer {role} never owned its room seat")
            for role in roles:
                if role not in deferred:
                    spawn(role)
            if version_refused:
                if version_refused_seen != set(version_refused):
                    raise RuntimeError("expected version refusals were not observed")
                for role, _, _, _ in players:
                    version_refusal(role, (Path(work) / f"peer-{role}.stdout.log").read_text())
                    if str(role) in version_refused:
                        text = (Path(work) / f"peer-{role}.log").read_text()
                        if "plugged into port" in text or re.search(r"on seat (\d+)", text):
                            raise RuntimeError(f"refused peer {role} acquired a seat")
                print("PASS: requested room_mismatch sentences reached the joiners; no refused peer seated")
                return
            print(f"Running roles {args.roles}; isolated logs: {work}", flush=True)
            # Operator commands are scoped to one exact harness child, e.g. `3 test-drop-room`.
            def commands():
                for line in sys.stdin:
                    role_text, separator, command = line.rstrip().partition(" ")
                    if separator and role_text.isdigit():
                        for role, process, _, _ in players:
                            if role == int(role_text) and process.poll() is None:
                                try:
                                    process.stdin.write(command + "\n")
                                    process.stdin.flush()
                                except OSError:
                                    pass
            threading.Thread(target=commands, daemon=True).start()
            deadline = time.monotonic() + args.seconds
            expire_at = time.monotonic() + max(15, (args.seconds - 105) / 2) if args.hold_expiry else None
            expired = False
            while time.monotonic() < deadline:
                for event in events:
                    if event.get("done"):
                        continue
                    if "armed" not in event:
                        source = Path(work) / f"peer-{event.get('source', 0)}.log"
                        text = source.read_text() if source.exists() else ""
                        if len(re.findall(event["pattern"], text)) < event.get("occurrence", 1):
                            continue
                        event["armed"] = time.monotonic()
                    if time.monotonic() < event["armed"] + event.get("delay", 0):
                        continue
                    role = event.get("role", 0)
                    if event["action"] == "spawn":
                        if any(existing == role for existing, _, _, _ in players):
                            raise RuntimeError(f"duplicate scheduled role {role}")
                        spawn(role)
                    elif event["action"] == "command":
                        process = next(proc for number, proc, _, _ in players if number == role)
                        process.stdin.write(event["command"] + "\n")
                        process.stdin.flush()
                    elif event["action"] == "drop":
                        post_fixture(args.site, f"/drop/{args.room}",
                                     {"player": f"Doubles{role}", "seconds": event.get("seconds", 15)})
                    elif event["action"] in ("away", "back"):
                        post_fixture(args.site, f"/{event['action']}/{args.room}", {"player": f"Doubles{role}"})
                    elif event["action"] == "fifth":
                        try:
                            client(args.site, "Doubles4", args.room)
                            raise RuntimeError("fifth arrival was accepted")
                        except urllib.error.HTTPError as error:
                            if error.code != 409:
                                raise
                    else:
                        raise ValueError("unknown fixture event action")
                    event["done"] = True
                    print(f"EVENT: {event}", flush=True)
                if expire_at and not expired and time.monotonic() >= expire_at and 3 in roles:
                    process = next(proc for role, proc, _, _ in players if role == 3)
                    process.stdin.write("test-direct off\n")
                    process.stdin.flush()
                    post_fixture(args.site, "/blackout/" + args.room, {"player": "Doubles3"})
                    expired = True
                for role, process, _, lines in players:
                    if args.hold_expiry and role == 3 and expired:
                        continue
                    if process.poll() is not None:
                        raise RuntimeError(f"peer {role} exited")
                    while not lines.empty():
                        line = lines.get()
                        if line.startswith("orca error"):
                            if role in refused and line.startswith("orca error room_full"):
                                refused_seen.add(role)
                                print(f"peer {role}: {line}", flush=True)
                                continue
                            if args.expect_queue_ending and line.startswith("orca error network "):
                                queue_errors[role] = line
                                print(f"peer {role}: {line}", flush=True)
                                continue
                            raise RuntimeError(f"peer {role}: {line}")
                        if line.startswith("orca stats ") and json.loads(line[11:]).get("ds", 0):
                            raise RuntimeError(f"peer {role} reported a desync")
                        if line.startswith(("orca state", "orca menu")):
                            print(f"peer {role}: {line}", flush=True)
                time.sleep(0.1)
            if any(not event.get("done") for event in events):
                raise RuntimeError("scheduled fixture events did not run")
            if refused_seen != refused:
                raise RuntimeError("expected room_full refusals were not observed")
            # Each capture's joiners must plug in together; later captures have their own frame.
            with urllib.request.urlopen(args.site + "/diagnostics/" + args.room, timeout=3) as response:
                offers = json.load(response)["offers"]
            frames = []
            ports = []
            for role, _, _, _ in players:
                if role in refused:
                    text = (Path(work) / f"peer-{role}.log").read_text()
                    if "plugged into port" in text:
                        raise RuntimeError("refused newcomer was plugged in")
                    continue
                if role:
                    text = (Path(work) / f"peer-{role}.log").read_text()
                    assignment = room_assignment(text, args.room,
                                                 args.queue or role == args.friend_from_queue)
                    match = re.search(r"plugged into port (\d+) at frame (\d+)", text)
                    if (not assignment or not match or int(match[1]) not in (2, 3, 4) or
                            match[1] != assignment[1]):
                        raise RuntimeError(f"peer {role} did not plug into its assigned port")
                    ports.append(int(match[1]))
                    frames.append(int(match[2]))
                    capture = next((capture for target, capture, _ in offers if target == f"Doubles{role}"), "initial")
                    report = {"player": f"Doubles{role}", "port": int(match[1]), "plug": int(match[2]), "capture": capture}
                else:
                    report = {"player": "Doubles0", "port": 1, "plug": None}
                post_fixture(args.site, "/report/" + args.room, report)
            if len(set(ports)) != len(ports):
                raise RuntimeError("joiners were assigned duplicate ports")
            report_deadline = time.monotonic() + 90
            while True:
                with urllib.request.urlopen(args.site + "/diagnostics/" + args.room, timeout=3) as response:
                    diagnostics = json.load(response)
                if len(diagnostics["reports"]) == args.expected:
                    break
                if time.monotonic() > report_deadline:
                    raise RuntimeError("missing cross-machine reports")
                time.sleep(0.2)
            if refused:
                diagnostics["active"] = [name for name in diagnostics["active"]
                                         if name not in {f"Doubles{role}" for role in refused}]
            for role in local:
                if not role_inputs.get(str(role), args.input):
                    continue
                name = f"Doubles{role}"
                expected_ports = {ports_by_role[role] - 1, *diagnostics["local_seats"].get(name, [])}
                if not expected_ports <= set(diagnostics["input_activity"].get(name, [])):
                    raise RuntimeError(f"peer {role} did not drive both scripted local ports")
            if args.queue:
                verify_queue_run(args, work, diagnostics, queue_errors)
            if args.expect_queue_ending or args.expect_report_replay or args.expect_ranked_reconciliation:
                samples = list(diagnostics["hashes"].values())
                common = set.intersection(*(set(sample) for sample in samples)) if len(samples) == args.expected else set()
                if not common:
                    raise RuntimeError("ending fixture has no common confirmed checksum samples")
                for sample in common:
                    if len({values[sample] for values in samples}) != 1:
                        raise RuntimeError(f"pre-ending checksum mismatch at {sample}")
                final_frame = f"{max(map(int, common))} ({len(common)} common pre-ending samples)"
            else:
                final_frame = verify_diagnostics(diagnostics, expected=args.expected)
            verify_gameplay(work, args.expect_fight)
            samples = [diagnostics["hashes"].get(name, {}) for name in diagnostics["active"]]
            common = set.intersection(*(set(sample) for sample in samples)) if samples else set()
            print(f"PASS: all machines agree on plug {frames}, {len(common)} common confirmed hashes through frame {final_frame}; "
                  f"0 desyncs; {len(args.expect_fight)} requested fights returned to CSS")
        finally:
            if args.keep_logs:
                target = Path(args.keep_logs)
                target.mkdir(parents=True, exist_ok=True)
                try:
                    with urllib.request.urlopen(args.site + "/diagnostics/" + args.room, timeout=3) as response:
                        (target / "diagnostics.json").write_bytes(response.read())
                except OSError as error:
                    (target / "diagnostics-error.txt").write_text(type(error).__name__ + "\n")
            for _, process, stderr, _ in players:
                if process.poll() is None:
                    try:
                        process.stdin.write("quit\n")
                        process.stdin.flush()
                        process.wait(timeout=10)
                    except (OSError, subprocess.TimeoutExpired):
                        process.kill()  # Only this harness's exact child PID.
                        process.wait()
                stderr.close()
            if args.keep_logs:
                import shutil
                target = Path(args.keep_logs)
                target.mkdir(parents=True, exist_ok=True)
                for log in Path(work).glob("peer-*.log"):
                    shutil.copyfile(log, target / log.name)
                for role in roles:
                    for probe in (Path(work) / f"user-{role}").rglob("probe-*.bin"):
                        shutil.copyfile(probe, target / f"peer-{role}-{probe.name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--self-test", action="store_true")
    mode.add_argument("--receipt-self-test", action="store_true")
    mode.add_argument("--serve", action="store_true")
    mode.add_argument("--run", action="store_true")
    parser.add_argument("--listen", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--site", default="http://127.0.0.1:8765")
    parser.add_argument("--room", default="doubles444")
    parser.add_argument("--roles", default="0,1,2,3")
    parser.add_argument("--binary")
    parser.add_argument("--role-binary", action="append", default=[], metavar="ROLE=PATH",
                        help="override --binary for one role")
    parser.add_argument("--role-version", action="append", default=[], metavar="ROLE=X.Y.Z",
                        help="page-supplied ticket ob for a role in the local fixture")
    parser.add_argument("--version-refusals", action="store_true",
                        help="refuse incompatible lobbies at the WebSocket upgrade with Worker bodies")
    parser.add_argument("--owner-relaunch", action="store_true",
                        help="start an owner's empty room over on another lobby; enables version checks")
    parser.add_argument("--expect-version-refusal", action="append", default=[], metavar="ROLE=CODE",
                        help="require the exact room_mismatch sentence instead of a gameplay session")
    parser.add_argument("--disc")
    parser.add_argument("--input")
    parser.add_argument("--input-role", action="append", default=[], metavar="ROLE=PATH",
                        help="override --input for one role; an empty script keeps it idle")
    parser.add_argument("--blackout-role", action="append", default=[], metavar="ROLE=FROM-TO",
                        help="set ORCA_TEST_BLACKOUT for one role")
    parser.add_argument("--probe", help="read-only gameplay evidence probe script")
    parser.add_argument("--dump-stacks", action="store_true",
                        help="debug this fixture's threads with SIGUSR1 (POSIX only)")
    parser.add_argument("--expect-fight", action="append", default=[], type=lambda value: int(value, 0),
                        help="human-port bitmask for each fight; requires probe-fight-N.bin and return to CSS")
    parser.add_argument("--events", help="JSON log-triggered events: pattern, source/role, delay; "
                        "action=spawn|command|away|back|drop (seconds, default 15); drop severs only room socket")
    parser.add_argument("--queue", choices=("casual", "ranked"),
                        help="two-player public room; welcome room.queue plus room.recovery:true")
    parser.add_argument("--hold-ms", type=int, help="fake server hold remaining milliseconds; omit for legacy 90 s fallback")
    parser.add_argument("--verdict-delay", type=float, default=0, help="deliver the server verdict this many seconds after its hold")
    parser.add_argument("--expect-crossed-holds", action="store_true", help="verify small self WELCOME remainder while a peer retains its later hold")
    parser.add_argument("--expect-report-replay", action="store_true", help="require lost receipt, stable report replay after rejoin, and one local result per peer")
    parser.add_argument("--expect-ranked-reconciliation", action="store_true", help="lose the first ranked game receipt until after the final; verify both games once and final score")
    parser.add_argument("--drop-report-receipts", type=int, default=0, help="lose this many report receipt broadcasts; retained receipts replay on retry")
    parser.add_argument("--no-recovery", action="store_true", help="omit recovery from the queue welcome (legacy policy)")
    parser.add_argument("--expect-queue-ending", choices=("network", "forfeit"),
                        help="verify legacy network ending or the fixture's ranked forfeit after a 90 s hold")
    parser.add_argument("--scratch", help="directory for isolated temporary users/logs")
    parser.add_argument("--friend-from-queue", type=int, choices=range(1, 4),
                        help="join the friend's room only after this role reaches the casual queue select")
    parser.add_argument("--defer-role", action="append", default=[], type=int, choices=range(4))
    parser.add_argument("--refused-role", action="append", default=[], type=int, choices=range(1, 4),
                        help="require room_full for only this newcomer, which must never plug in")
    parser.add_argument("--expected", type=int, default=4, choices=(2, 3, 4))
    parser.add_argument("--doubles", action="store_true", help="accepted for dropin-rooms compatibility")
    parser.add_argument("--ordinary", action="store_true", help="serve an ordinary friends room")
    parser.add_argument("--local", nargs="?", const="server", action="append", default=[], metavar="ROLE=2",
                        help="own a loopback server; optionally add and script a role's second local seat")
    game = parser.add_mutually_exclusive_group()
    game.add_argument("--profile", help="launcher profile")
    game.add_argument("--mod-dir", help="local prepared mod bundle; no download or install")
    parser.add_argument("--seconds", type=int, default=180)
    parser.add_argument("--keep-logs")
    parser.add_argument("--turn-binary", help="locally built orca-turn-fixture for --serve or --self-test")
    parser.add_argument("--transport", choices=("direct", "turn"), default="direct")
    parser.add_argument("--hold-expiry", action="store_true", help="expire role 3 halfway through the run")
    parser.add_argument("--replay-dir", help="folder for the replay library's files and database "
                        "(default: ORCA_TEST_REPLAY_DIR, else a new temporary folder)")
    parser.add_argument("--replay-any-room", action="store_true",
                        help="take replay uploads from every room as if it were a casual queue match")
    parser.add_argument("--replay-unsaved-seconds", type=int,
                        help="how long an unsaved replay is kept (default 900)")
    parser.add_argument("--replay-link-only-room", action="append", default=[], metavar="ROOM",
                        help="this room's replays are link-only: left out of the search, reachable by id")
    parser.add_argument("--replay-grace-seconds", type=float,
                        help="a player who left a room, and the players of a room that closed, may still upload "
                             "that room's replays for this long (default 600, or ORCA_TEST_REPLAY_GRACE_SECONDS)")
    parser.add_argument("--replay-saves-per-hour", type=int,
                        help="replays that may be newly saved in an hour, all addresses together (default 2000)")
    parser.add_argument("--replay-saves-per-minute", type=int,
                        help="saves of replays not saved yet one address may make in a minute (default 600); a "
                             "save of a replay that is saved already never counts")
    parser.add_argument("--replay-search-ms", type=float,
                        help="a replay search is stopped (503) after this long (default: the library's own)")
    parser.add_argument("--feed-set", default=os.environ.get("ORCA_TEST_FEED_SET", ""), metavar="NAME=VALUE,...",
                        help="the live feed's settings, as the production server's --feed-set: accept=0, its "
                             "times in seconds (pick, pick_most, hello_wait, stall, rest_wait, lone_wait, "
                             "struggle_gap, end_hold, quiet, quiet_legacy, away, standby_fresh, tick, end_wait, "
                             "linger) and cap, total_cap, opens")
    parser.add_argument("--watchers-max", type=int, default=None, metavar="N",
                        help="watchers of the whole server, as the production server's (default 500, 0 = no limit)")
    parser.add_argument("--feed-room-off", action="append", default=[], metavar="PLAYER",
                        help="this player's hello counts as \"watch\":\"off\": its room is hidden, as a casual "
                             "room whose player does not want to be watched")
    parser.add_argument("--feed-off-room", action="append", default=[], metavar="ROOM",
                        help="this room is not fed to watchers (its welcome says accept false), as a With "
                             "Friends room on the production server; every other room of this fixture is fed "
                             "unless ORCA_TEST_FEED_ANY_ROOM=0, which leaves only --queue rooms fed")
    parser.add_argument("--feed-only", action="store_true", help="with --self-test: only the live feed's tests")
    parser.add_argument("--only", default="", metavar="NAMES",
                        help="with --self-test --feed-only: only these scenarios of the feed's tests, e.g. P4,P5")
    args = parser.parse_args()

    def replay_settings(server):
        if args.replay_dir:
            server.replay_dir = args.replay_dir
        if args.replay_any_room:
            server.replay_any_room = True
        if args.replay_unsaved_seconds is not None:
            server.replay_unsaved_seconds = args.replay_unsaved_seconds
        if args.replay_grace_seconds is not None:
            server.replay_grace_seconds = args.replay_grace_seconds
        if args.replay_saves_per_hour is not None:
            server.replay_saves_per_hour = args.replay_saves_per_hour
        if args.replay_saves_per_minute is not None:
            server.replay_saves_per_minute = args.replay_saves_per_minute
        if args.replay_search_ms is not None:
            server.replay_search_seconds = args.replay_search_ms / 1000
        server.replay_link_only_rooms.update(args.replay_link_only_room)
        server.rooms.feed_settings(args.feed_set)
        server.rooms.feed_off_rooms.update(args.feed_off_room)
        server.rooms.feed_off_players.update(args.feed_room_off)
        if args.watchers_max is not None:
            server.rooms.watchers_max = args.watchers_max
        rooms = server.rooms
        print(json.dumps({"ev": "feed_settings", "accept": rooms.feed_accept, "times": rooms.feed_times,
                          "cap": rooms.feed_cap, "total_cap": rooms.feed_total_cap,
                          "opens": rooms.feed_opens_per_minute, "any_room": rooms.feed_any_room,
                          "off_rooms": sorted(rooms.feed_off_rooms), "watchers_max": rooms.watchers_max,
                          "off_players": sorted(rooms.feed_off_players)}), flush=True)

    versions = role_values(args.role_version)
    if any(not clean_version(version) for version in versions.values()):
        parser.error("--role-version needs X.Y.Z versions")
    if args.queue:
        if local_counts(args.local):
            parser.error("--local ROLE=2 requires friends doubles")
        if args.roles not in {"0,1", "0,1,2,3"}:
            parser.error("--queue runs exactly roles 0,1")
        args.roles = "0,1"
        args.expected = 2
    if args.no_recovery and not args.queue:
        parser.error("--no-recovery requires --queue")
    if args.receipt_self_test:
        receipt_self_test()
    elif args.self_test:
        feed_self_test(args.only) if args.feed_only or args.only else self_test(args.turn_binary)
    elif args.serve:
        if not isolated_host(args.listen):
            parser.error("--listen must be loopback or an isolated LAN address")
        server = Server((args.listen, args.port), args.turn_binary, doubles=not args.ordinary,
                        version_refusals=args.version_refusals, owner_relaunch=args.owner_relaunch,
                        role_versions=versions, queue_mode=args.queue, recovery=not args.no_recovery, queue_room=args.room)
        server.rooms.hold_ms = args.hold_ms
        server.rooms.verdict_delay = args.verdict_delay
        server.rooms.peer_away_after_rejoin = 20 if args.expect_crossed_holds else None
        server.rooms.drop_receipts = args.drop_report_receipts
        server.rooms.lose_ranked_game_receipt = args.expect_ranked_reconciliation
        replay_settings(server)
        print(f"Dev friends-room fixture listening on port {server.server_port}", flush=True)
        try:
            server.serve_forever()
        finally:
            server.server_close()
    else:
        if not (args.binary or args.role_binary) or not args.disc:
            parser.error("--run requires --binary/--role-binary and --disc")
        server = None
        try:
            if args.local:
                server = Server(("127.0.0.1", 0), args.turn_binary, doubles=not args.ordinary,
                                version_refusals=args.version_refusals, owner_relaunch=args.owner_relaunch,
                                role_versions=versions, queue_mode=args.queue, recovery=not args.no_recovery, queue_room=args.room)
                server.rooms.hold_ms = args.hold_ms
                server.rooms.verdict_delay = args.verdict_delay
                server.rooms.peer_away_after_rejoin = 20 if args.expect_crossed_holds else None
                server.rooms.drop_receipts = args.drop_report_receipts
                server.rooms.lose_ranked_game_receipt = args.expect_ranked_reconciliation
                replay_settings(server)
                threading.Thread(target=server.serve_forever, daemon=True).start()
                args.site = f"http://127.0.0.1:{server.server_port}"
            run(args)
        finally:
            if server:
                server.shutdown()
                server.server_close()


if __name__ == "__main__":
    main()
