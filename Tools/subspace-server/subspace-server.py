#!/usr/bin/env python3
import argparse
import base64
import collections
import datetime
import errno
import hashlib
import hmac
import html
import ipaddress
import json
import math
import os
import re
import secrets
import select
import shutil
import socket
import sqlite3
import struct
import tempfile
import threading
import time
import traceback
import urllib.error
import unicodedata
import urllib.parse
import urllib.request
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOM_SIZE = 4
PROBE_SECONDS = 8
AVOID_SECONDS = 90
MATCH_JOIN_SECONDS = 120
ROOM_IDLE_SECONDS = 600
NAME_PATTERN = re.compile(r"[^\x00-\x1f\x7f]{1,24}")
# The owner, 2026-12-25: "make the limit 20 characters for guests and registered names". A NEW guest name has 20
# at most: /v1/account/enter, which only an app with accounts calls, and only when a name is chosen. The queues
# and the rooms keep NAME_PATTERN (24): an app of before (1.2.0) sends its kept name with nothing that tells a
# new name from an old one, and a name of 21 to 24 that exists must go on playing.
GUEST_NAME_NEW_MAX = 20
VERSION_PATTERN = re.compile(r"[A-Za-z0-9._+-]{1,64}")
KEY_PATTERN = re.compile(r"[0-9a-f]{64}")
ICE_SERVERS = [{"urls": "stun:stun.l.google.com:19302"}]
RELEASE_PATTERN = re.compile(r"Subspace-\d+\.\d+\.\d+(-\d+)?")
RANKED_START = 1000.0
RANKED_WINDOW = 100
RANKED_WINDOW_PER_SECOND = 10
RANKED_WINDOW_MAX = 700
PAIR_EVERY = 5
FORFEIT_GRACE = 30
LEAVE_REPORT_WAIT = 10
SET_WINS = 2
FINISH_WAIT = 60
SET_OVER_MS = 300000
DECAY_HOUR_UTC = 9
DECAY_SAFE_SETS = 2
DECAY_ONE_SET = (1300, 100)
DECAY_NO_SETS = (1200, 50)
GLICKO_START = 1500.0
GLICKO_PI2 = 9.8696044
GLICKO_RD_MAX = 130.0
GLICKO_RD_MIN = 25.0
GLICKO_C = math.sqrt((GLICKO_RD_MAX * GLICKO_RD_MAX - GLICKO_RD_MIN * GLICKO_RD_MIN) / 365.0)
GLICKO_Q = 0.00575646273
RATING_PERIOD = 24 * 60 * 60
RATING_PERIOD_OFFSET = 9 * 60 * 60
LADDER_RD_LIMIT = 100
LADDER_RD_FILTER_ELO = 1500
MOST_USED_SHOWN = 3              # fighters of one player in the ladder answer and on the page
USED_GAMES_MAX = 16              # games of one set that are looked at for it (a set has 3, ties aside)
USED_WAIT = datetime.timedelta(days=2)   # a colour waits this long for the end of its set
FIGHTER_SAMUS, FIGHTER_ZERO_SUIT, FIGHTER_ZELDA, FIGHTER_SHEIK = 0x03, 0x04, 0x0E, 0x0F


def text_frame(data):
    if len(data) < 126:
        header = bytes([0x81, len(data)])
    elif len(data) < 65536:
        header = bytes([0x81, 126]) + struct.pack("!H", len(data))
    else:
        header = bytes([0x81, 127]) + struct.pack("!Q", len(data))
    return header + data


def frame(payload):
    return text_frame(json.dumps(payload).encode())


FEED_CAP = 8 * 1024 * 1024
FEED_TEXT_MAX = 60000
WATCHERS_DEFAULT = 500           # watchers of the whole server (--watchers-max; 0 = no limit); no limit per room
WATCHERS_PER_ADDRESS = 32
WATCH_TICKETS_MAX = 1024
WATCH_GATHER_SECONDS = 0.2       # between two sends of the watchers' shared thread (WatcherPump)
WATCH_ID_LENGTH = 10
WATCH_LIST_ROWS = 200
WATCH_LISTS_PER_MINUTE = 60      # GET /v1/watch from one address
WATCH_FULL = "Too many people are watching right now. Try again in a few minutes."
WATCH_OVER = "This match is over or can't be watched"
FRIENDS_OPENS_PER_MINUTE = 6     # With Friends rooms one address may register in a minute
FRIENDS_ROOMS_PER_ADDRESS = 4    # ... and have open at one time
FRIENDS_LOST_SECONDS = 60.0      # a With Friends room whose launcher is away this long is closed
FRIENDS_IDLE_SECONDS = 60        # ... and its socket when nothing came this long (it pings every 15 s)
FRIENDS_MESSAGES_PER_SECOND = 300   # of one launcher's socket; it is closed beyond that
FRIENDS_TICKETS_MAX = 16         # upload tickets one room has, those of players who left included
FRIENDS_PUTS_PER_MINUTE = 30     # replay PUTs of all rooms one address registered, whoever sends them
FRIENDS_TICKET_PUTS_PER_MINUTE = 8  # ... and of one player's ticket, counted before the limits its room shares
FRIENDS_LEFT_SECONDS = 300.0     # the ticket of a player who left still uploads this long
FRIENDS_PENDING_MAX = 256 * 1024    # bytes waiting for a launcher that does not read; it is closed beyond that
FRIENDS_CHANGES = 10             # changes of a room's seats in FRIENDS_CHANGES_SECONDS; closed beyond that
FRIENDS_CHANGES_SECONDS = 10
FRIENDS_NAME_DROPPED = re.compile("[\x00-\x1f\x7f-\x9f\u2028-\u202e\u2066-\u2069\ud800-\udfff]")   # not kept of a name
WATCH_PENDING_MAX = 2 * FEED_CAP
WATCH_SEND_SECONDS = 5
WATCH_IDLE_SECONDS = 90
WATCH_ROOM_PATTERN = re.compile(r"[A-Za-z0-9_-]{1,32}")
LOG_LIMIT_LINES = 30
LOG_LIMIT_SECONDS = 10.0
FD_RESET = text_frame(b'{"t":"fd-reset"}')
FD_END = text_frame(b'{"t":"fd-end"}')
QUEUE_MODES = ("casual", "ranked")
# Every online room's game is uploaded, whatever the room's mode ("private" is a With Friends room).
REPLAY_MODES = ("casual", "ranked", "private")
REPLAY_MODE_NAMES = {"casual": "Casual", "ranked": "Ranked", "private": "With Friends"}
# An unsaved replay (of any room, ranked too) is kept this long after its upload; then its file,
# its row and with them its id go. The server saves nothing by itself.
REPLAY_UNSAVED_SECONDS = 900
REPLAY_SAVES_PER_MINUTE = 30
# All addresses together: replays newly saved in an hour. A brake on mass saving, not a limit per account.
REPLAY_SAVES_PER_HOUR = 2000
REPLAY_SAVE_BODY_MAX = 16384
REPLAY_SCHEMA = "6"
REPLAY_DISPUTES_KEPT = 4096         # disputed games remembered until their replay is uploaded
# An unfinished game (a player quit or dropped): the same .sse with fewer frames, marked in the
# Subspace result trailer by kind 2 (void) AND this bit of its second byte. Kind 2 without the bit
# is Brawl's "no contest", a finished game.
# The same bit on a win or a draw (kind 0 or 1) is a FIRST VERSION: the game was decided at game set
# ("GAME!") and this recording stops there. The game's full file replaces it once ("early" in the
# rows and the log). It is a finished game's replay for everybody else: no reply or page says more.
REPLAY_UNFINISHED_BIT = 0x40
REPLAY_EARLY_SLACK = 900            # a first version replaces an unfinished file that has up to this many more frames
REPLAY_UNFINISHED_MIN_FRAMES = 600  # an unfinished file under 10 seconds of play is not kept
REPLAY_GRACE_SECONDS = 600          # a closed room's (a departed player's) ticket still uploads for this long
REPLAY_GRACE_ROOMS_MAX = 2048       # closed rooms remembered for it at one time
REPLAY_GRACE_TICKETS = 16           # tickets remembered of one closed room: each player's newest ones
REPLAY_REPLACE_TRIES = 100          # a rename over a file that a download holds open is tried again (10 ms apart)
REPLAY_FREED_KEPT = 4096
# Only on rows of an earlier build, which saved every ranked game by itself: they stay saved.
REPLAY_RANKED_SAVER = "ranked set"
REPLAY_LINK_SAVER = "link"
REPLAY_PUT_MAX = 256 * 1024
REPLAY_FILE_MAX = 1024 * 1024
# The largest replay data of 423 real matches is 161 KiB; a file that says more than this is
# refused before any of it is unpacked.
REPLAY_RAW_MAX = 2 * 1024 * 1024
REPLAY_RESERVE = 1024 * 1024 * 1024
REPLAY_UPLOADS_PER_MINUTE = 600
REPLAY_ROOM_MAX = 40
# Every PUT of a room counts (stored, already stored, refused), before its body is read.
REPLAY_ROOM_ATTEMPTS_PER_MINUTE = 24
REPLAY_GETS_PER_MINUTE = 240
REPLAY_SEARCH_SECONDS = 0.25
REPLAY_CLAIM_WAIT_SECONDS = 4.0
REPLAY_RECHECK_ROWS = 500
REPLAY_MARKER = ".subspace-replay-volume"
# A replay's id: 8 characters with no 0, 1, i, l or o. A room holds one reserved id for its next
# game from its creation; the upload is stored under it. Never one that has a row, a file or
# another room's reservation; an unsaved replay's id is free again once the sweep has removed its
# file and its row. The 32 hex digits are the first slice's ids, which keep their rows and links.
REPLAY_ID_ALPHABET = "23456789abcdefghjkmnpqrstuvwxyz"
REPLAY_ID_LENGTH = 8
REPLAY_ID_DRAWS = 64
REPLAY_ID_TEXT = "[" + REPLAY_ID_ALPHABET + "]{" + str(REPLAY_ID_LENGTH) + "}|[0-9a-f]{32}"
REPLAY_PART_PATTERN = re.compile("(?:" + REPLAY_ID_TEXT + r")\.part")
REPLAY_ORIGIN_PATTERN = re.compile(r"https?://(?:[A-Za-z0-9.-]{1,253}|\[[0-9A-Fa-f:.]{2,45}\])(?::[0-9]{1,5})?")
REPLAY_HOST_PATTERN = re.compile(r"(?:[A-Za-z0-9.-]{1,253}|\[[0-9A-Fa-f:.]{2,45}\])(?::[0-9]{1,5})?")
REPLAY_SEARCH_DEFAULT = 20
REPLAY_SEARCH_MAX = 100
REPLAY_TERMS_MAX = 4
REPLAY_WARN_LEVEL = 0.8
REPLAY_WARN_SECONDS = 600
REPLAY_READ_SECONDS = 20
REPLAY_SAVE_WAIT_SECONDS = 5    # a save over its address's limit waits this long for another save of the same replay
REPLAY_LISTED = 20
REPLAY_CONTENT_TYPE = "application/x-subspace-replay"
REPLAY_ID_PATTERN = re.compile(REPLAY_ID_TEXT)
REPLAY_MATCH_PATTERN = re.compile(r"[A-Za-z0-9._-]{1,80}")
REPLAY_GAME_PATTERN = re.compile(r"g[0-9]{1,10}")
REPLAY_FILE_HEADER = 0x20
REPLAY_PAYLOAD_PAD = 0x34
REPLAY_HEADER_SIZE = 0x388
REPLAY_TICKS_PER_SECOND = 60750000
REPLAY_YEAR_2000 = 946684800
REPLAY_CHARACTER_LIMIT = 0x3E
REPLAY_TRAINER_ICONS = (28, 29, 30)
# (icon number, character, alternate) and (stage, picture) as in the game's ReplayInfo.cpp.
REPLAY_STOCKS = (
    (0, 0x00, 0xFF), (1, 0x01, 0xFF), (2, 0x02, 0xFF), (3, 0x03, 0xFF), (4, 0x05, 0xFF),
    (5, 0x06, 0xFF), (6, 0x07, 0xFF), (7, 0x08, 0xFF), (8, 0x09, 0xFF), (9, 0x0A, 0xFF),
    (10, 0x0B, 0xFF), (11, 0x0C, 0x2C), (12, 0x0D, 0xFF), (13, 0x0E, 0xFF), (14, 0x0F, 0xFF),
    (15, 0x10, 0xFF), (16, 0x13, 0xFF), (17, 0x14, 0xFF), (18, 0x15, 0xFF), (19, 0x16, 0xFF),
    (37, 0x17, 0x2D), (21, 0x18, 0xFF), (22, 0x19, 0xFF), (23, 0x04, 0xFF), (24, 0x1A, 0xFF),
    (25, 0x1B, 0xFF), (26, 0x1C, 0xFF), (27, 0xFF, 0xFF), (28, 0x1D, 0x1E), (29, 0x1F, 0x20),
    (30, 0x21, 0x22), (31, 0x23, 0xFF), (32, 0x24, 0xFF), (33, 0x25, 0xFF), (34, 0x26, 0xFF),
    (36, 0x27, 0xFF), (39, 0xFF, 0xFF), (40, 0x28, 0xFF), (41, 0xFF, 0xFF), (43, 0x29, 0xFF),
    (45, 0x2A, 0xFF), (46, 0x2B, 0xFF), (50, 0xFF, 0xFF), (60, 0xFF, 0xFF), (61, 0xFF, 0xFF),
    (99, 0x33, 0xFF), (100, 0x34, 0xFF), (101, 0x35, 0xFF), (102, 0x36, 0xFF), (103, 0x37, 0xFF),
    (104, 0x38, 0xFF), (105, 0x39, 0xFF), (106, 0x3A, 0xFF), (107, 0x3B, 0xFF), (108, 0x3C, 0xFF),
    (109, 0x3D, 0xFF), (62, 0x2E, 0xFF), (64, 0x2F, 0xFF), (63, 0x30, 0xFF), (65, 0x31, 0xFF),
    (98, 0xFF, 0xFF))
REPLAY_STAGES = (
    (0x01, 1), (0x02, 2), (0x03, 3), (0x04, 4), (0x05, 5), (0x06, 6),
    (0x07, 7), (0x08, 8), (0x09, 9), (0x33, 10), (0x0B, 11), (0x0C, 12),
    (0x0D, 13), (0x0E, 14), (0x13, 15), (0x14, 16), (0x15, 17), (0x16, 18),
    (0x17, 19), (0x18, 20), (0x19, 21), (0x1C, 22), (0x1D, 23), (0x1E, 24),
    (0x1F, 25), (0x20, 26), (0x21, 27), (0x22, 28), (0x23, 29), (0x24, 30),
    (0x25, 31), (0x29, 50), (0x2A, 51), (0x2B, 52), (0x2C, 53), (0x2D, 54),
    (0x2F, 55), (0x30, 56), (0x31, 57), (0x32, 58), (0x2E, 59))
REPLAY_STAGE_OVERRIDES = {0x00: 0, 0x0F: 13, 0x10: 13, 0x11: 13, 0x12: 41,
                          0x1B: 20, 0x26: 41, 0x27: 41, 0x28: 41, 0x3A: 41}
# For the replay's page only: the icon number's character (ReplayInfo.cpp CHARACTER_NAMES) and the
# stage's name by the file's stage number.
REPLAY_CHARACTER_NAMES = {
    0: "Mario", 1: "Donkey Kong", 2: "Link", 3: "Samus", 4: "Yoshi", 5: "Kirby", 6: "Fox", 7: "Pikachu",
    8: "Luigi", 9: "Captain Falcon", 10: "Ness", 11: "Bowser", 12: "Peach", 13: "Zelda", 14: "Sheik",
    15: "Ice Climbers", 16: "Marth", 17: "Mr. Game & Watch", 18: "Falco", 19: "Ganondorf", 37: "Wario",
    21: "Meta Knight", 22: "Pit", 23: "Zero Suit Samus", 24: "Olimar", 25: "Lucas", 26: "Diddy Kong",
    28: "Pokemon Trainer", 29: "Pokemon Trainer", 30: "Pokemon Trainer", 31: "King Dedede", 32: "Lucario",
    33: "Ike", 34: "R.O.B.", 36: "Jigglypuff", 40: "Toon Link", 43: "Wolf", 45: "Snake", 46: "Sonic"}
REPLAY_STAGE_NAMES = {
    0x01: "Battlefield", 0x02: "Final Destination", 0x03: "Delfino Plaza", 0x04: "Luigi's Mansion",
    0x05: "Mushroomy Kingdom", 0x06: "Mario Circuit", 0x07: "75m", 0x08: "Rumble Falls", 0x09: "Pirate Ship",
    0x0B: "Norfair", 0x0C: "Frigate Orpheon", 0x0D: "Yoshi's Island", 0x0E: "Halberd", 0x13: "Lylat Cruise",
    0x14: "Pokemon Stadium 2", 0x15: "Spear Pillar", 0x16: "Port Town Aero Dive", 0x17: "Summit",
    0x18: "Flat Zone 2", 0x19: "Castle Siege", 0x1C: "WarioWare, Inc.", 0x1D: "Distant Planet",
    0x1E: "Skyworld", 0x1F: "Mario Bros.", 0x20: "New Pork City", 0x21: "Smashville", 0x22: "Shadow Moses Island",
    0x23: "Green Hill Zone", 0x24: "PictoChat", 0x25: "Hanenbow", 0x29: "Temple", 0x2A: "Yoshi's Island (Melee)",
    0x2B: "Jungle Japes", 0x2C: "Onett", 0x2D: "Green Greens", 0x2E: "Pokemon Stadium", 0x2F: "Rainbow Cruise",
    0x30: "Corneria", 0x31: "Big Blue", 0x32: "Brinstar", 0x33: "Bridge of Eldin"}


def masked_frame(payload, escaped=True):
    data = json.dumps(payload, ensure_ascii=escaped).encode()
    mask = secrets.token_bytes(4)
    if len(data) < 126:
        header = bytes([0x81, 0x80 | len(data)])
    elif len(data) < 65536:
        header = bytes([0x81, 0x80 | 126]) + struct.pack("!H", len(data))
    else:
        header = bytes([0x81, 0x80 | 127]) + struct.pack("!Q", len(data))
    return header + mask + bytes(byte ^ mask[index % 4] for index, byte in enumerate(data))


def read_frame(stream, most=1024 * 1024):
    while True:
        header = stream.read(2)
        if len(header) != 2:
            raise EOFError
        opcode, size = header[0] & 15, header[1] & 127
        if size == 126:
            size = struct.unpack("!H", stream.read(2))[0]
        elif size == 127:
            size = struct.unpack("!Q", stream.read(8))[0]
        if size > most:
            raise ValueError("message too large")
        mask = stream.read(4) if header[1] & 128 else b""
        data = stream.read(size)
        if len(data) != size:
            raise EOFError
        if mask:
            data = bytes(byte ^ mask[index % 4] for index, byte in enumerate(data))
        if opcode == 8:
            raise EOFError
        if opcode == 9:
            continue
        if opcode == 1:
            value = json.loads(data)
            if isinstance(value, dict):
                return value
        if opcode in (1, 2, 10):
            continue


class Connection:
    def __init__(self, sock):
        self.sock = sock
        self.guard = threading.Lock()
        self.open = True

    def send(self, payload):
        with self.guard:
            if not self.open:
                return False
            try:
                self.sock.sendall(frame(payload))
                return True
            except OSError:
                self.close()
                return False

    def close(self):
        self.open = False
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass


class BridgeConnection(Connection):
    """The socket of a With Friends room's launcher. send only queues, so that a launcher that does
    not read never holds the rooms' lock; a thread of its own sends."""

    def __init__(self, sock, room):
        super().__init__(sock)
        self.room = room
        self.some = threading.Condition(self.guard)
        self.pending = collections.deque()
        self.pending_bytes = 0      # what is being sent included
        threading.Thread(target=self.run, daemon=True).start()

    def send(self, payload):
        return self.send_data(frame(payload))

    def send_data(self, data):
        with self.some:
            if not self.open:
                return False
            waiting = self.pending_bytes + len(data)
            if waiting <= FRIENDS_PENDING_MAX:
                self.pending.append(data)
                self.pending_bytes = waiting
                self.some.notify()
                return True
        log_limited("friends_slow", room=self.room, waiting=waiting, why="its launcher does not read; closed")
        self.close()
        return False

    def run(self):
        while True:
            with self.some:
                while self.open and not self.pending:
                    self.some.wait()
                if not self.open:
                    return
                data = b"".join(self.pending)
                self.pending.clear()
            try:
                self.sock.sendall(data)
            except OSError:
                return self.close()
            with self.some:
                self.pending_bytes -= len(data)

    def close(self):
        with self.some:
            self.open = False
            self.pending.clear()
            self.some.notify()
        super().close()


class WatcherPump:
    """One thread for the feed blocks of all watchers. It sends to every watcher that has something
    queued, then waits WATCH_GATHER_SECONDS, so what comes in that time goes out in one send. It never
    waits for a socket: what one does not take at once is left to that watcher's own thread. (A
    wake-up a watcher and send was most of a watcher's cost: 34 % of a core at 400 of them.)"""

    def __init__(self):
        self.guard = threading.Lock()
        self.dirty = {}             # the watchers with something queued, in the order it came
        self.some = threading.Event()
        self.thread = None

    def mark(self, watcher):
        with self.guard:
            self.dirty[watcher] = True
            if not self.thread:
                self.thread = threading.Thread(target=self.run, daemon=True)
                self.thread.start()
        if not self.some.is_set():
            self.some.set()

    def run(self):
        while True:
            self.some.wait()
            self.some.clear()
            with self.guard:
                watchers, self.dirty = list(self.dirty), {}
            for start in range(0, len(watchers), 256):
                part = watchers[start:start + 256]
                try:
                    ready = part if WATCH_DONTWAIT else self.writable(part)
                    for watcher in part:
                        watcher.pump(bool(WATCH_DONTWAIT) or watcher in ready)
                except Exception as error:
                    log_limited("watch_pump_fault", error=repr(error))
            time.sleep(WATCH_GATHER_SECONDS)

    def writable(self, watchers):
        """Windows has no send that does not wait; there a socket that select calls writable takes a
        whole send at once."""
        by_sock = {watcher.sock: watcher for watcher in watchers if watcher.sock.fileno() >= 0}
        try:
            return {by_sock[sock] for sock in select.select([], list(by_sock), [], 0)[1]} if by_sock else set()
        except (OSError, ValueError):
            return set()            # one was closed meanwhile: each one's own thread sends this time


WATCH_DONTWAIT = getattr(socket, "MSG_DONTWAIT", 0)
WATCHER_PUMP = WatcherPump()


class Watcher:
    """One watcher's socket. Its own thread sends the first blocks (the backlog), the last ones
    (closing) and what the socket did not take at once ("slow"); all else is sent by WATCHER_PUMP."""

    def __init__(self, sock, room, failed):
        self.sock, self.room, self.failed = sock, room, failed
        self.address = None         # what the limit per address counts it by; None: not limited
        self.refused = None         # why attach_watcher did not take it: "gone", "full" or "address"
        self.cond = threading.Condition()
        self.pending = collections.deque()
        self.pending_bytes = 0
        self.started = self.closing = self.closed = self.slow = self.sending = False
        self.sent = self.sent_bytes = self.sends = 0
        self.limit = WATCH_PENDING_MAX
        self.idle = WATCH_IDLE_SECONDS
        self.heard = time.monotonic()
        try:
            timeout = (WATCH_SEND_SECONDS * 1000 if os.name == "nt"
                       else struct.pack("ll", WATCH_SEND_SECONDS, 0))
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDTIMEO, timeout)
        except OSError:
            pass

    def push(self, data, clear=False):
        with self.cond:
            if self.closed or self.closing:
                return True
            if clear:
                self.pending.clear()
                self.pending_bytes = 0
            self.pending.append(data)
            self.pending_bytes += len(data)
            own = self.slow or not self.sends
            if own:
                self.cond.notify()
            kept = self.pending_bytes <= self.limit
        if not own:
            WATCHER_PUMP.mark(self)
        return kept

    def take(self):
        """What the next send carries; the caller holds cond and has seen that nobody is sending."""
        batch, size = [], 0
        while self.pending and size < 256 * 1024:
            batch.append(self.pending.popleft())
            size += len(batch[-1])
        self.pending_bytes -= size
        self.sending = True
        return batch, size

    def pump(self, ready):
        """The shared thread's send. What is not taken at once goes back, for this watcher's own thread."""
        with self.cond:
            if self.closed or self.closing or self.sending or self.slow or not self.pending:
                return
            if not ready:
                self.slow = True
                self.cond.notify()
                return
            batch, size = self.take()
        data, done = b"".join(batch), 0
        try:
            done = self.sock.send(data, WATCH_DONTWAIT)
        except OSError:
            pass                    # full, or broken: then the own thread's send says so
        with self.cond:
            self.sending = False
            if done < size:
                self.pending.appendleft(data[done:])
                self.pending_bytes += size - done
                self.slow = True
            else:
                self.sent += len(batch)
            self.sent_bytes += done
            self.sends += 1
            if self.slow or self.closing or self.closed:
                self.cond.notify()

    def pong(self, at):
        small = ((isinstance(at, (int, float)) and -2 ** 63 < at < 2 ** 63) or
                 (isinstance(at, str) and len(at) <= 64))
        return self.push(frame({"t": "pong", "at": at if small else None}))

    def start(self):
        with self.cond:
            self.started = True
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        reason = None
        try:
            while True:
                with self.cond:
                    while not self.closed:
                        quiet = time.monotonic() - self.heard
                        if quiet > self.idle:
                            reason = f"idle: nothing heard for {quiet:.0f} s"
                            break
                        if not self.sending and (self.closing or self.pending and (self.slow or not self.sends)):
                            break
                        self.cond.wait(max(0.05, min(15, self.idle)))
                    if reason or self.closed or not self.pending:
                        break
                    batch, size = self.take()
                self.sock.sendall(b"".join(batch))
                with self.cond:
                    self.sending = False
                    self.sent += len(batch)
                    self.sent_bytes += size
                    self.sends += 1
                    self.slow = bool(self.pending)      # it goes on until nothing is left
        except Exception as error:
            reason = "send failed: " + type(error).__name__
        if reason and not self.closed:
            try:
                self.failed(self.room, self, reason)
            except Exception:
                pass
        self.close()

    def close(self, drain=False):
        with self.cond:
            if drain and self.started and not self.closed:
                self.closing = True
            else:
                self.closed = True
            self.cond.notify()
            closed = self.closed
        if closed:
            try:
                self.sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


def elo(old, score, foe):
    old = math.trunc(old)
    k = 50.0
    if old < 1100:
        if score < 0.5:
            k = 20 + (old - 1000) * 30 / 100
        elif score > 0.5:
            k = 80 - (old - 1000) * 30 / 100
    elif old >= 1300:
        k = 40.0
    expected = 1 / (1 + 10 ** ((foe - old) / 400))
    return max(RANKED_START, float(old + math.trunc(k * (score - expected))))


def glicko_g(rd):
    return 1.0 / math.sqrt(1.0 + 3.0 * GLICKO_Q * GLICKO_Q * rd * rd / GLICKO_PI2)


def glicko_e(r, r_j, rd_j):
    return 1.0 / (1.0 + 10.0 ** (-glicko_g(rd_j) * (r - r_j) / 400.0))


def glicko_add(r, rd, matches):
    if not matches:
        return r, math.sqrt(rd * rd + GLICKO_C * GLICKO_C)
    a = 0.0
    d2 = 0.0
    for match in matches:
        e = glicko_e(r, match["R"], match["RD"])
        g = glicko_g(match["RD"])
        d2 += g * g * e * (1 - e)
        a += g * (match["score"] - e)
    d2 = 1.0 / GLICKO_Q / GLICKO_Q / d2
    new_rd = 1.0 / math.sqrt(1.0 / (rd * rd) + 1.0 / d2)
    new_r = r + GLICKO_Q * new_rd * new_rd * a
    return new_r, min(GLICKO_RD_MAX, max(GLICKO_RD_MIN, new_rd))


def used_fighter(value):
    """A game report's character number (the numbering of a replay's header) when it is a fighter, else None."""
    if type(value) is not int or not 0 <= value < REPLAY_CHARACTER_LIMIT:
        return None
    return value if any(value in entry[1:] and entry[0] in REPLAY_CHARACTER_NAMES for entry in REPLAY_STOCKS) else None


def used_entry(character):
    """What counts as one fighter in "Most Used": the trainer's three Pokemon are one; Zelda and Sheik, Samus and
    Zero Suit Samus are two each."""
    return replay_group(replay_icon(character))


def used_colour_carries(start, end):
    """Whether the costume number a replay names at a game's start (`start`: its character) is also the one of the
    fighter the report names at the end. The game keeps one costume number for a player for the whole game; it is
    not changed by a transformation, and both forms have the same costumes: Samus and Zero Suit Samus 00 to 05,
    Zelda and Sheik 00 to 05, each of the three Pokemon and their trainer 00 to 04 (the disc's Fit<name>NN.pac).
    So it carries over in all three cases, both ways. Any other pair is not this player's game: no colour."""
    pairs = ({FIGHTER_SAMUS, FIGHTER_ZERO_SUIT}, {FIGHTER_ZELDA, FIGHTER_SHEIK})
    return used_entry(start) == used_entry(end) or {start, end} in pairs


def used_reported(reports, seat):
    """(character, colour) of the player on `seat` when the game finished, by the reports of it; colour None: not
    known yet. None: not counted (no usable character, or the reports differ in more than Zelda or Sheik)."""
    said = set()
    for report in reports:
        detail = report.get("detail")
        played = detail.get("c") if isinstance(detail, dict) else None
        said.add(used_fighter(played[seat]) if isinstance(played, list) and len(played) == 2 else None)
    if said == {FIGHTER_ZELDA, FIGHTER_SHEIK}:
        return FIGHTER_ZELDA, 0         # the owner: "just count it as zelda, plain color"
    character = said.pop() if len(said) == 1 else None
    return None if character is None else (character, None)


def used_games(match, current, claimant=None):
    """The games of a set that count for "Most Used": [(game id, {player id: (character, colour, won)})] in the order
    they were played. A game counts when the server settled it as a win or a tie (won None). One it did not settle
    counts only when `claimant`, the player whose word alone decided the set (the other had left), reported it alone."""
    games, wins = [], dict.fromkeys(match["players"], 0)
    for key, reports in current["reports"].items():
        game, settled = key[1], current["receipts"].get(key)
        if not isinstance(game, str) or not REPLAY_GAME_PATTERN.fullmatch(game):
            continue
        if settled.get("void") if settled else claimant is None or set(reports) != {claimant}:
            continue
        reports = list(reports.values())
        ends = [(r.get("winner"), bool(r.get("draw")), bool(r.get("void"))) for r in reports]
        if not ends or any(end != ends[0] for end in ends) or ends[0][2]:
            continue
        winner = None if ends[0][1] else ends[0][0]
        if not ends[0][1] and (not isinstance(winner, str) or winner not in wins):
            continue
        rows = {}
        for player, account in match["ladder"].items():
            played = used_reported(reports, match["slots"][player])
            if played:
                rows[account] = (*played, None if winner is None else int(player == winner))
        games.append((game, rows))
        if winner is not None:
            wins[winner] += 1
        if max(wins.values()) >= SET_WINS or len(games) >= USED_GAMES_MAX:
            break
    return games


def used_top(rows):
    """The ladder answer's "most_used" from one player's (character, colour, games, the last one's row number):
    most games first, a tie to the one played last. The colour is the most used known one of the fighter, a tie to
    the one worn last; none known: 0. "c" of the trainer is the Pokemon that finished most games."""
    entries = {}
    for character, colour, games, last in rows:
        entry = entries.setdefault(used_entry(character), {"all": [0, 0], "c": {}, "colour": {}})
        for count in (entry["all"], entry["c"].setdefault(character, [0, 0]),
                      *([] if colour is None else [entry["colour"].setdefault(colour, [0, 0])])):
            count[0] += games
            count[1] = max(count[1], last)

    def most(counts):
        return max(counts, key=counts.get)

    best = sorted(entries.values(), key=lambda entry: entry["all"], reverse=True)[:MOST_USED_SHOWN]
    return [{"c": most(entry["c"]), "colour": most(entry["colour"]) if entry["colour"] else 0,
             "games": entry["all"][0]} for entry in best]


def gxe(r, rd):
    value = 100 / (1 + 10 ** ((1500 - r) / 400 / math.sqrt(1 + 0.0000100724 * (rd * rd + 130 * 130))))
    return math.floor(value * 10 + 0.5) / 10


def rating_period(timestamp):
    return (int((timestamp - RATING_PERIOD_OFFSET) // RATING_PERIOD) + 1) * RATING_PERIOD + RATING_PERIOD_OFFSET


def next_rating_period(period):
    return (int(period // RATING_PERIOD) + 1) * RATING_PERIOD + RATING_PERIOD_OFFSET


def now_text():
    return time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime())


def season_of(day):
    if day.month in (12, 1, 2):
        return f"winter-{day.year if day.month == 12 else day.year - 1}"
    if day.month <= 5:
        return f"spring-{day.year}"
    if day.month <= 8:
        return f"summer-{day.year}"
    return f"fall-{day.year}"


def utc_now():
    return datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)


class Ladder:
    def __init__(self, folder, clock=utc_now):
        self.folder = folder
        self.clock = clock
        self.lock = threading.RLock()
        self.accounts = sqlite3.connect(os.path.join(folder, "subspace-accounts.db"), check_same_thread=False)
        self.accounts.executescript("""
            CREATE TABLE IF NOT EXISTS players (
                id INTEGER PRIMARY KEY,
                key_hash TEXT UNIQUE NOT NULL,
                name TEXT NOT NULL,
                name_key TEXT UNIQUE NOT NULL,
                created TEXT NOT NULL
            );
        """)
        self.accounts.commit()
        self.named = None           # Accounts.index_name: told (player, name) of every new row and rename
        self.avatar = None          # Accounts.avatar_of: the number of a player's picture
        self.season = None
        self.db = None
        self.current()

    def current(self):
        with self.lock:
            season = season_of(self.clock().date())
            if season != self.season:
                if self.db:
                    self.db.close()
                path = os.path.join(self.folder, f"subspace-ladder-{season}.db")
                self.db = sqlite3.connect(path, check_same_thread=False)
                self.db.executescript("""
                    CREATE TABLE IF NOT EXISTS ratings (
                        player INTEGER PRIMARY KEY,
                        name TEXT NOT NULL,
                        rating REAL NOT NULL,
                        wins INTEGER NOT NULL DEFAULT 0,
                        losses INTEGER NOT NULL DEFAULT 0,
                        last_set TEXT
                    );
                    CREATE TABLE IF NOT EXISTS sets (
                        id INTEGER PRIMARY KEY,
                        at TEXT NOT NULL,
                        room TEXT NOT NULL,
                        winner INTEGER,
                        loser INTEGER,
                        draw INTEGER NOT NULL DEFAULT 0,
                        winner_before REAL,
                        winner_after REAL,
                        loser_before REAL,
                        loser_after REAL,
                        score TEXT,
                        disposition TEXT NOT NULL
                    );
                    CREATE TABLE IF NOT EXISTS decay (
                        id INTEGER PRIMARY KEY,
                        day TEXT NOT NULL,
                        player INTEGER NOT NULL,
                        sets INTEGER NOT NULL,
                        before REAL NOT NULL,
                        after REAL NOT NULL
                    );
                    CREATE TABLE IF NOT EXISTS meta (
                        key TEXT PRIMARY KEY,
                        value TEXT NOT NULL
                    );
                    CREATE TABLE IF NOT EXISTS former_names (
                        id INTEGER PRIMARY KEY,
                        player INTEGER NOT NULL,
                        name TEXT NOT NULL,
                        at TEXT NOT NULL
                    );
                """)
                columns = {row[1] for row in self.db.execute("PRAGMA table_info(ratings)")}
                for column, kind in (("r", f"REAL NOT NULL DEFAULT {GLICKO_START}"),
                                     ("rd", f"REAL NOT NULL DEFAULT {GLICKO_RD_MAX}"),
                                     ("rptime", "INTEGER"),
                                     ("rpdata", "TEXT NOT NULL DEFAULT ''"),
                                     ("rpr", f"REAL NOT NULL DEFAULT {GLICKO_START}"),
                                     ("rprd", f"REAL NOT NULL DEFAULT {GLICKO_RD_MAX}")):
                    if column not in columns:
                        self.db.execute(f"ALTER TABLE ratings ADD COLUMN {column} {kind}")
                self.db.commit()
                self.season = season
                log("season", season=season, path=path)
                try:
                    # "Most Used": one row a player a ranked game that counts (record_used), kept for the whole
                    # season; colour NULL: not known (no replay). used_colours: the colours of replays whose set
                    # is not over yet (note_colours).
                    self.db.executescript("""
                        CREATE TABLE IF NOT EXISTS used_characters (
                            id INTEGER PRIMARY KEY,
                            at TEXT NOT NULL,
                            set_id TEXT NOT NULL,
                            game TEXT NOT NULL,
                            player INTEGER NOT NULL,
                            character INTEGER NOT NULL,
                            colour INTEGER,
                            won INTEGER,
                            UNIQUE (set_id, game, player)
                        );
                        CREATE INDEX IF NOT EXISTS used_characters_player ON used_characters (player, character, colour);
                        CREATE TABLE IF NOT EXISTS used_colours (
                            set_id TEXT NOT NULL,
                            game TEXT NOT NULL,
                            player INTEGER NOT NULL,
                            character INTEGER NOT NULL,
                            colour INTEGER NOT NULL,
                            at TEXT NOT NULL,
                            PRIMARY KEY (set_id, game, player)
                        );
                    """)
                except sqlite3.Error as error:
                    self.used_fault("the tables", error)
            return self.db

    def claim(self, key, name):
        key_hash = hashlib.sha256(key.encode()).hexdigest()
        name_key = name.casefold()
        with self.lock:
            row = self.accounts.execute("SELECT id, name FROM players WHERE key_hash = ?", (key_hash,)).fetchone()
            holder = self.accounts.execute("SELECT id FROM players WHERE name_key = ?", (name_key,)).fetchone()
            if holder and (not row or holder[0] != row[0]):
                return None, "Name already registered."
            if row:
                if row[1] != name:
                    self.accounts.execute("UPDATE players SET name = ?, name_key = ? WHERE id = ?",
                                          (name, name_key, row[0]))
                    if self.named:
                        self.named(row[0], name)
                    self.accounts.commit()
                player_id = row[0]
            else:
                player_id = self.accounts.execute(
                    "INSERT INTO players (key_hash, name, name_key, created) VALUES (?, ?, ?, ?)",
                    (key_hash, name, name_key, now_text())).lastrowid
                if self.named:
                    self.named(player_id, name)
                self.accounts.commit()
                log("ladder_register", player=player_id, name=name)
            db = self.current()
            season_name = db.execute("SELECT name FROM ratings WHERE player = ?", (player_id,)).fetchone()
            if season_name and season_name[0].casefold() != name.casefold():
                db.execute("INSERT INTO former_names (player, name, at) VALUES (?, ?, ?)",
                           (player_id, season_name[0], now_text()))
                log("ladder_rename", player=player_id, before=season_name[0], after=name)
            db.execute("INSERT OR IGNORE INTO ratings (player, name, rating) VALUES (?, ?, ?)",
                       (player_id, name, RANKED_START))
            db.execute("UPDATE ratings SET name = ? WHERE player = ?", (name, player_id))
            db.commit()
            return self.profile(player_id), None

    def account_of(self, key):
        key_hash = hashlib.sha256(key.encode()).hexdigest()
        with self.lock:
            row = self.accounts.execute("SELECT id FROM players WHERE key_hash = ?", (key_hash,)).fetchone()
        return row[0] if row else None

    def record_of(self, key):
        key_hash = hashlib.sha256(key.encode()).hexdigest()
        empty = {"rating": round(RANKED_START), "wins": 0, "losses": 0}
        with self.lock:
            account = self.accounts.execute("SELECT id FROM players WHERE key_hash = ?", (key_hash,)).fetchone()
            if not account:
                return empty
            row = self.current().execute("SELECT rating, wins, losses FROM ratings WHERE player = ?",
                                         (account[0],)).fetchone()
        if not row:
            return empty
        return {"rating": round(row[0]), "wins": row[1], "losses": row[2]}

    def profile(self, player_id):
        with self.lock:
            db = self.current()
            row = db.execute("SELECT player, name, rating, wins, losses FROM ratings WHERE player = ?",
                             (player_id,)).fetchone()
            if not row:
                account = self.accounts.execute("SELECT name FROM players WHERE id = ?", (player_id,)).fetchone()
                if not account:
                    return None
                db.execute("INSERT INTO ratings (player, name, rating) VALUES (?, ?, ?)",
                           (player_id, account[0], RANKED_START))
                db.commit()
                row = (player_id, account[0], RANKED_START, 0, 0)
        return {"id": row[0], "name": row[1], "rating": round(row[2]), "exact": row[2],
                "wins": row[3], "losses": row[4]}

    def glicko(self, db, player, new_match=None):
        r, rd, rptime, rpdata = db.execute("SELECT r, rd, rptime, rpdata FROM ratings WHERE player = ?",
                                           (player,)).fetchone()
        period = rating_period(self.clock().replace(tzinfo=datetime.timezone.utc).timestamp())
        if rptime is None:
            rptime = period
        if period <= rptime and new_match is None:
            return False
        matches = json.loads(rpdata) if rpdata else []
        steps = 0
        while period > rptime:
            steps += 1
            if steps > 1000:
                break
            r, rd = glicko_add(r, rd, matches)
            matches = []
            rptime = next_rating_period(rptime)
        if new_match is not None:
            matches.append(new_match)
        rpr, rprd = glicko_add(r, rd, matches)
        db.execute("UPDATE ratings SET r = ?, rd = ?, rptime = ?, rpdata = ?, rpr = ?, rprd = ? WHERE player = ?",
                   (r, rd, rptime, json.dumps(matches) if matches else "", rpr, rprd, player))
        return True

    def record(self, room, winner, loser, disposition, score, draw=False):
        with self.lock:
            first = self.profile(winner)
            second = self.profile(loser)
            a, b = first["exact"], second["exact"]
            result = 0.5 if draw else 1.0
            a_after, b_after = elo(a, result, b), elo(b, 1 - result, a)
            stamp = now_text()
            db = self.current()
            ra, rda = db.execute("SELECT r, rd FROM ratings WHERE player = ?", (winner,)).fetchone()
            rb, rdb = db.execute("SELECT r, rd FROM ratings WHERE player = ?", (loser,)).fetchone()
            self.glicko(db, winner, {"R": rb, "RD": rdb, "score": result})
            self.glicko(db, loser, {"R": ra, "RD": rda, "score": 1 - result})
            db.execute("UPDATE ratings SET rating = ?, wins = wins + ?, last_set = ? WHERE player = ?",
                       (a_after, 0 if draw else 1, stamp, winner))
            db.execute("UPDATE ratings SET rating = ?, losses = losses + ?, last_set = ? WHERE player = ?",
                       (b_after, 0 if draw else 1, stamp, loser))
            db.execute(
                "INSERT INTO sets (at, room, winner, loser, draw, winner_before, winner_after, loser_before, "
                "loser_after, score, disposition) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                (stamp, room, winner, loser, 1 if draw else 0, a, a_after, b, b_after, score, disposition))
            db.commit()
        log("ladder_set", season=self.season, room=room, winner=first["name"], loser=second["name"],
            draw=draw, before=[round(a), round(b)], after=[round(a_after), round(b_after)],
            disposition=disposition)
        return {winner: (round(a), round(a_after)), loser: (round(b), round(b_after))}

    def void(self, room, players, disposition, score):
        with self.lock:
            db = self.current()
            db.execute("INSERT INTO sets (at, room, winner, loser, score, disposition) VALUES (?, ?, ?, ?, ?, ?)",
                       (now_text(), room, players[0], players[1], score, disposition))
            db.commit()
        log("ladder_void", room=room, disposition=disposition)

    # "Most Used". Nothing here may stop or change a set's result or a rating: each method is called after those
    # are written and committed, keeps every fault to itself, and says it in the log.

    def used_fault(self, what, error):
        try:
            self.db.rollback()
        except sqlite3.Error:
            pass
        log_limited("ladder_used_fault", what=what, error=repr(error),
                    effect="sets, ratings and the ladder go on without it")

    def used_before(self):
        """The file of the season before, during the first day of a season: a set, its games and their replays can
        lie on both sides of the change. None on other days, or without such a file. The caller closes it."""
        now = self.clock()
        season = season_of((now - datetime.timedelta(days=1)).date())
        path = os.path.join(self.folder, f"subspace-ladder-{season}.db")
        if season == season_of(now.date()) or not os.path.exists(path):
            return None
        db = sqlite3.connect(path)
        if db.execute("SELECT COUNT(*) FROM sqlite_master WHERE name IN ('used_characters', 'used_colours')"
                      ).fetchone()[0] == 2:
            return db
        db.close()
        return None

    def record_used(self, set_id, games):
        """The rows of a set that was counted: `games` as used_games gives them. A colour whose replay came first
        waits in used_colours."""
        before = None
        with self.lock:
            try:
                db, now = self.current(), self.clock()
                before = self.used_before()
                rows = 0
                for game, players in games:
                    for player, (character, colour, won) in players.items():
                        for one in (db, before) if colour is None else ():
                            seen = one and one.execute("SELECT character, colour FROM used_colours WHERE set_id = ? AND "
                                                       "game = ? AND player = ?", (set_id, game, player)).fetchone()
                            if seen:
                                colour = seen[1] if used_colour_carries(seen[0], character) else None
                                break
                        rows += db.execute(
                            "INSERT OR IGNORE INTO used_characters (at, set_id, game, player, character, colour, won) "
                            "VALUES (?, ?, ?, ?, ?, ?, ?)", (now.strftime("%Y-%m-%d %H:%M:%S"), set_id, game, player,
                                                              character, colour, won)).rowcount
                db.execute("DELETE FROM used_colours WHERE set_id = ? OR at < ?",
                           (set_id, (now - USED_WAIT).strftime("%Y-%m-%d %H:%M:%S")))
                db.commit()
                log("ladder_used", match=set_id, games=len(games), rows=rows)
            except Exception as error:
                self.used_fault("a set's characters", error)
            finally:
                if before:
                    before.close()

    def note_colours(self, set_id, game, players):
        """The replay of a ranked game was stored: `players` {player id: (character at the start, colour)}. The rows
        of a set that is over get their colour now, unless they have one; else it waits for the set's end."""
        before = None
        with self.lock:
            try:
                db = self.current()
                before = self.used_before()
                over = next((one for one in (db, before) if one and one.execute(
                    "SELECT 1 FROM used_characters WHERE set_id = ?", (set_id,)).fetchone()), None)
                for player, (character, colour) in players.items():
                    if not over:
                        db.execute("INSERT OR REPLACE INTO used_colours (set_id, game, player, character, colour, at) "
                                   "VALUES (?, ?, ?, ?, ?, ?)", (set_id, game, player, character, colour,
                                                                 self.clock().strftime("%Y-%m-%d %H:%M:%S")))
                        continue
                    row = over.execute("SELECT id, character FROM used_characters WHERE set_id = ? AND game = ? AND "
                                       "player = ? AND colour IS NULL", (set_id, game, player)).fetchone()
                    if row and used_colour_carries(character, row[1]):
                        over.execute("UPDATE used_characters SET colour = ? WHERE id = ?", (colour, row[0]))
                (over or db).commit()
            except Exception as error:
                self.used_fault("a replay's colours", error)
            finally:
                if before:
                    before.close()

    def most_used(self, players):
        """{player id: the "most_used" of its row}; a player without counted games is not in it."""
        found = {}
        try:
            for player, *row in self.db.execute(
                    "SELECT player, character, colour, COUNT(*), MAX(id) FROM used_characters WHERE player IN "
                    f"({', '.join('?' * len(players))}) GROUP BY player, character, colour", players):
                found.setdefault(player, []).append(row)
            return {player: used_top(rows) for player, rows in found.items()}
        except Exception as error:
            self.used_fault("the ladder answer", error)
            return {}

    @staticmethod
    def decay_points(rating, sets):
        if sets >= DECAY_SAFE_SETS:
            return 0
        floor, step = DECAY_ONE_SET if sets == 1 else DECAY_NO_SETS
        return max(0, int((rating - floor) // step))

    def decay_day(self, day):
        end = datetime.datetime.combine(day, datetime.time(DECAY_HOUR_UTC))
        start = end - datetime.timedelta(days=1)
        window = (start.strftime("%Y-%m-%d %H:%M:%S"), end.strftime("%Y-%m-%d %H:%M:%S"))
        changed = []
        with self.lock:
            db = self.current()
            counts = {}
            for winner, loser in db.execute(
                    "SELECT winner, loser FROM sets WHERE at >= ? AND at < ? AND disposition IN ('games', 'forfeit')",
                    window):
                for player in (winner, loser):
                    counts[player] = counts.get(player, 0) + 1
            for player, rating in db.execute("SELECT player, rating FROM ratings").fetchall():
                sets = counts.get(player, 0)
                points = self.decay_points(rating, sets)
                if not points:
                    continue
                after = max(RANKED_START, rating - points)
                db.execute("UPDATE ratings SET rating = ? WHERE player = ?", (after, player))
                db.execute("INSERT INTO decay (day, player, sets, before, after) VALUES (?, ?, ?, ?, ?)",
                           (day.isoformat(), player, sets, rating, after))
                changed.append((player, round(rating), round(after)))
            db.execute("INSERT OR REPLACE INTO meta (key, value) VALUES ('decayed', ?)", (day.isoformat(),))
            db.commit()
        log("decay", day=day.isoformat(), players=len(changed))
        return changed

    def decay_due(self, now=None):
        now = now or self.clock()
        latest = now.date() if now.hour >= DECAY_HOUR_UTC else now.date() - datetime.timedelta(days=1)
        with self.lock:
            db = self.current()
            row = db.execute("SELECT value FROM meta WHERE key = 'decayed'").fetchone()
            if not row:
                db.execute("INSERT INTO meta (key, value) VALUES ('decayed', ?)", (latest.isoformat(),))
                db.commit()
                return
            day = datetime.date.fromisoformat(row[0]) + datetime.timedelta(days=1)
        while day <= latest:
            self.decay_day(day)
            day += datetime.timedelta(days=1)

    def top(self, count=50):
        with self.lock:
            db = self.current()
            for (player,) in db.execute("SELECT player FROM ratings WHERE wins + losses > 0").fetchall():
                self.glicko(db, player)
            db.commit()
            highest = db.execute("SELECT MAX(rating) FROM ratings").fetchone()[0] or RANKED_START
            rows = db.execute(
                "SELECT name, rating, wins, losses, rpr, rprd, player FROM ratings WHERE wins + losses > 0 "
                "AND (? <= ? OR rprd <= ?) ORDER BY rating DESC, wins DESC LIMIT ?",
                (highest, LADDER_RD_FILTER_ELO, LADDER_RD_LIMIT, count)).fetchall()
            used = self.most_used([r[6] for r in rows])
        return [{"rank": i + 1, "name": r[0], "rating": round(r[1]), "elo": round(r[1]), "gxe": gxe(r[4], r[5]),
                 "glicko": {"r": round(r[4]), "rd": round(r[5])}, "wins": r[2], "losses": r[3],
                 "avatar": self.avatar(r[6]) if self.avatar else 0, "most_used": used.get(r[6], [])}
                for i, r in enumerate(rows)]


def ladder_row(player):
    used = ", ".join(REPLAY_CHARACTER_NAMES[replay_icon(entry["c"])] for entry in player["most_used"])
    return (f'<tr><td class="rank">{player["rank"]}</td><td class="name">{html.escape(player["name"])}</td>'
            f'<td class="used">{html.escape(used)}</td><td>{player["elo"]}</td><td>{player["gxe"]:.1f}%</td>'
            f'<td>{player["glicko"]["r"]} &plusmn; {player["glicko"]["rd"]}</td></tr>')


def ladder_page(season, players, replays=False):
    rows = "".join(ladder_row(p) for p in players)
    if not rows:
        rows = "<tr><td colspan=\"6\" class=\"empty\">No sets have been played yet for this season--YOU could be the first!</td></tr>"
    title = html.escape(season.replace("-", " ").title())
    return f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Subspace Ladder</title>
<style>
body {{ font-family: Verdana, Helvetica, Arial, sans-serif; font-size: 14px; background: #f4f4f4; color: #222; margin: 0; padding: 24px 12px; }}
main {{ max-width: 760px; margin: 0 auto; }}
h1 {{ font-size: 22px; margin: 0 0 4px; }}
p.season {{ margin: 0 0 16px; color: #555; }}
table {{ width: 100%; border-collapse: collapse; background: #fff; border: 1px solid #aaa; }}
th, td {{ padding: 4px 8px; border-bottom: 1px solid #ddd; text-align: left; }}
th {{ background: #e3e9f1; border-bottom: 1px solid #aaa; }}
td.rank {{ text-align: right; color: #555; width: 2em; }}
td.name {{ font-weight: bold; }}
td:last-child, th:last-child {{ white-space: nowrap; }}
td.empty {{ text-align: center; color: #555; padding: 16px; }}
tr:hover td {{ background: #f0f4fa; }}
p.actions {{ margin: 0 0 16px; }}
a.button {{ display: inline-block; padding: 6px 14px; border: 1px solid #567; background: #e3e9f1; color: #123; text-decoration: none; }}
</style>
</head>
<body>
<main>
<h1>Subspace Ranked Ladder</h1>
<p class="season">{title} Season{f" &middot; top {len(players)}" if players else ""}</p>
<p class="actions"><a class="button" href="/spectate">Spectate</a>{' <a class="button" href="/replays">Replays</a>' if replays else ""}</p>
<table>
<tr><th></th><th>Name</th><th>Most Used</th><th>Elo</th><th>GXE</th><th>Glicko-1</th></tr>
{rows}
</table>
</main>
</body>
</html>
"""


def room_code():
    return "".join(secrets.choice("abcdefghijklmnopqrstuvwxyz0123456789") for _ in range(10))


LOG_HIDDEN = {}                     # replay ids that open a link-only game: never logged as they are
LOG_HIDDEN_KEPT = 200000
LOG_SALT = secrets.token_bytes(16)
LOG_WORD = re.compile(r"[0-9A-Za-z]{8,}")
LOG_NAME_FIELDS = ("link", "names", "by", "uploader", "saved_by", "room_players", "room_names", "file_names", "file_name")


def log_hide(replay_id):
    with LOG_LIMIT_GUARD:
        LOG_HIDDEN[replay_id] = True
        if len(LOG_HIDDEN) > LOG_HIDDEN_KEPT:
            del LOG_HIDDEN[next(iter(LOG_HIDDEN))]


def log_hidden_word(match):
    word = match.group()
    return "x" + hashlib.sha256(LOG_SALT + word.encode()).hexdigest()[:10] if word in LOG_HIDDEN else word


def log(event, **fields):
    """A line about a link-only replay or room has no link and no names, and a short hash for the id
    (the same one until the server restarts): the link is all that keeps such a game private."""
    line = {"at": time.strftime("%H:%M:%S"), "ev": event, **fields}
    text = json.dumps(line)
    hidden = LOG_WORD.sub(log_hidden_word, text) if LOG_HIDDEN else text
    if hidden != text or fields.get("link_only") is True:
        text = LOG_WORD.sub(log_hidden_word, json.dumps({name: value for name, value in line.items()
                                                         if name not in LOG_NAME_FIELDS}))
    print(text, flush=True)


LOG_LIMITED = {}
LOG_LIMIT_GUARD = threading.Lock()


def log_limited(event, **fields):
    now = time.monotonic()
    with LOG_LIMIT_GUARD:
        state = LOG_LIMITED.setdefault(event, [now, 0, 0])
        if now - state[0] > LOG_LIMIT_SECONDS:
            state[0], state[1] = now, 0
        if state[1] >= LOG_LIMIT_LINES:
            state[2] += 1
            return
        state[1] += 1
        skipped, state[2] = state[2], 0
    if skipped:
        fields["skipped_before"] = skipped
    log(event, **fields)


def log_text(value):
    return value[:32] if isinstance(value, str) else type(value).__name__


# The live feed, protocol v2.
# Every seat of a room prepares its game's feed; the server uses one seat's blocks (seat 0's when
# it is there), moves to another seat when the sender goes quiet or leaves, splices by record
# number, and tells watchers the state of the room, each game's replay id and each game's end.
FEED_ACCEPT = True               # the kill switch: False -> every welcome says accept false, every "fd" is dropped
FEED_PROTOCOL = 2
FEED_OVERLAP = 30                # records a new sender sends again, for the watcher to compare
FEED_END_BELOW = 60              # records below `next` another seat's stored end (reason 0 or 4) may be and still
                                 # close the game; an end further below is of no use to this game
FEED_LOG_FIRST = 5               # lines of one kind, of one seat in one game, logged in full; then every 50th
FEED_TOTAL_CAP = 512 * 1024 * 1024  # stored feed text of all rooms; above it no new game is opened
FEED_OPENS_PER_MINUTE = 6        # games one room may open for watchers in a minute
FEED_FS_PER_SECOND = 5           # "fs" messages taken from one socket in a second
FEED_LOST = 103                  # the end reason of a game the server ended itself
FEED_HASH_STEP = 60              # records of one hash step (spectator-slice-plan-2.txt 2.5)
FEED_CHKS_EVERY = 15             # records between two state samples
FEED_CHKS_STEPS = 16             # steps one CHKS block may cover
FEED_PROOFS_KEPT = 32            # hashes of one seat kept for the comparison
FEED_NOTE_LAG = 60               # records a seat's newest note may be behind the seat itself, besides the note's age
FEED_SLOW_RATE = 54              # records a second (a game makes 60) under which a sender is slow (feed_slow)
FEED_BEHIND = 300                # ... and is replaced when another seat's hashes prove the game this far ahead
FEED_SMALL_MAX = 16384           # bytes of a HEAD or an ENDF (they are 924 and 44)
FEED_STRUGGLES_MAX = 8           # takeovers of one game because the sender struggles
FEED_LONE_SECONDS = 30           # fd-note: "nobody else can send"; told at most once in that time
FEED_DAMAGED_MAX = 3             # refused RECS blocks after which a seat is no pick for this game
FEED_EARLY_BEHIND = 600          # records the open feed may lack of a first version's and still be that game's
FEED_KEPT_OPENS = 300            # records a kept HEAD's seat holds before it may end a dead game
FEED_KEPT_TOLD = 600             # ... and at which a game that goes on beside it is logged
FEED_STATES = {"ok": 0, "base": 0, "bad": 1, "rest": 2, "stopped": 3}    # "st" of a note -> the order of picks
FEED_RECORD_SIZES = [1 + 4 * bin(flag & 15).count("1") + 4 * ((flag >> 4) & 7) for flag in range(256)]
FEED_HASH_PATTERN = re.compile(r"[0-9a-f]{16}")
FEED_TIMES_UNUSED = ("elect", "elect_short")    # of build A: still taken by --feed-set, they do nothing
FEED_TIMES = {"quiet": 5.0,          # a sender that does not send up to its own end is replaced after this long
              "quiet_legacy": 30.0,  # a sender that sends no notes (1.2.0) is given up after this much silence
              "pick": 2.0,           # the pick of the sender ends this long after an offering seat has records
              "pick_most": 15.0,     # ... and this long after the first HEAD whatever is missing
              "hello_wait": 5.0,     # a room is fed and listed when all said hello or this long after the last join
              "stall": 5.0,          # no new record for this long AND another seat's proof: takeover
              "rest_wait": 45.0,     # ... when only seats that rest could take over
              "lone_wait": 30.0,     # ... when only stopped seats could; with none the game ends then
              "struggle_gap": 10.0,  # no takeover for a struggle this soon after the last takeover
              "end_hold": 4.0,       # the sender's end waits this long for the standby's
              "away": 15.0,          # the sender's socket closed with no leave and nobody can take over
              "standby_fresh": 3.0,  # a standby heard within this long can take over
              "tick": 0.5,
              "end_wait": 3.0,       # a standby's end closes a game whose sender shows no progress for this long
              "linger": 10.0,        # a room with no member and no socket is closed for watchers after this long
              "gone": 30.0,          # ... and one where only the seats of lost players are left, after this long
              "stale_head": 30.0,    # a 1.2.0 sender's HEAD of the game just closed is not a new game
              "order_again": 1.0}    # a "send from next" order is repeated at most this often
FEED_TAG_PATTERN = re.compile(r"[0-9a-fA-F]{8}")
FEED_KEY_PATTERN = re.compile(r"[0-9a-fA-F]{16}")
FEED_ROLES = ("send", "standby", "off")


def _xxh3_secret():
    text = ("b8fe6c3923a44bbe7c01812cf721ad1cded46de9839097db7240a4a4b7b3671fcb79e64eccc0e578825ad07dccff7221"
            "b8084674f743248ee03590e6813a264c3c2852bb91c300cb88d0658b1b532ea371644897a20df94e3819ef46a9deacd8"
            "a8fa763fe39c343ff9dcbbc7c70b4f1d8a51e04bcdb45931c89f7ec9d9787364eac5ac8334d3ebc3c581a0fffa1363eb"
            "170ddd51b7f0da49d316552629d4689e2b16be587d47a1fc8ff8b8d17ad031ce45cb3a8f95160428afd7fbcabb4b407e")
    secret = bytes.fromhex(text)
    return [int.from_bytes(secret[at:at + 8], "little") for at in range(185)]


XXH3_SECRET = _xxh3_secret()        # the 64-bit word at every byte offset
XXH3_STRIPES = [XXH3_SECRET[8 * index:8 * index + 64:8] for index in range(16)]
XXH3_WORDS = struct.Struct("<8Q")


def xxh3(data):
    """XXH3_64bits, what the game writes behind every feed block (its low 32 bits) and makes a HEAD's key
    of (Rollback/Harness.cpp HashBytes). Python has none of its own."""
    mask, secret, size = 0xFFFFFFFFFFFFFFFF, XXH3_SECRET, len(data)

    def word(at):
        return int.from_bytes(data[at:at + 8], "little")

    def fold(one, two):
        product = one * two
        return (product ^ product >> 64) & mask

    def mix(at, key):
        return fold(word(at) ^ secret[key], word(at + 8) ^ secret[key + 8])

    def finish(value):
        value &= mask
        value = (value ^ value >> 37) * 0x165667919E3779F9 & mask
        return value ^ value >> 32

    def finish_short(value):
        value = (value ^ value >> 33) * 0xC2B2AE3D27D4EB4F & mask
        value = (value ^ value >> 29) * 0x165667B19E3779F9 & mask
        return value ^ value >> 32

    if size == 0:
        return finish_short(secret[56] ^ secret[64])
    if size <= 3:
        joined = data[0] << 16 | data[size >> 1] << 24 | data[-1] | size << 8
        return finish_short(joined ^ (secret[0] ^ secret[4]) & 0xFFFFFFFF)
    if size <= 8:
        value = (int.from_bytes(data[-4:], "little") + (int.from_bytes(data[:4], "little") << 32)) ^ secret[8] ^ secret[16]
        value ^= (value << 49 | value >> 15) & mask ^ (value << 24 | value >> 40) & mask
        value = value * 0x9FB21C651E98DF25 & mask
        value = (value ^ (value >> 35) + size) * 0x9FB21C651E98DF25 & mask
        return value ^ value >> 28
    if size <= 16:
        low, high = word(0) ^ secret[24] ^ secret[32], word(size - 8) ^ secret[40] ^ secret[48]
        return finish(size + int.from_bytes(low.to_bytes(8, "little"), "big") + high + fold(low, high))
    total = size * 0x9E3779B185EBCA87
    if size <= 128:
        for index in range((size - 1) // 32 + 1):
            total += mix(16 * index, 32 * index) + mix(size - 16 * (index + 1), 32 * index + 16)
        return finish(total)
    if size <= 240:
        total = finish(total + sum(mix(16 * index, 16 * index) for index in range(8)))
        return finish(total + mix(size - 16, 119) + sum(mix(16 * index, 16 * index - 125) for index in range(8, size // 16)))
    lanes = [0xC2B2AE3D, 0x9E3779B185EBCA87, 0xC2B2AE3D27D4EB4F, 0x165667B19E3779F9, 0x85EBCA77C2B2AE63, 0x85EBCA77,
             0x27D4EB2F165667C5, 0x9E3779B1]

    def stripe(at, keys):
        words = XXH3_WORDS.unpack_from(data, at)
        for lane in range(8):
            key = words[lane] ^ keys[lane]
            lanes[lane] = (lanes[lane] + words[lane ^ 1] + (key & 0xFFFFFFFF) * (key >> 32)) & mask

    count = (size - 1) // 64
    for index in range(count):
        stripe(64 * index, XXH3_STRIPES[index & 15])
        if index & 15 == 15:
            for lane in range(8):
                value = lanes[lane]
                lanes[lane] = (value ^ value >> 47 ^ secret[128 + 8 * lane]) * 0x9E3779B1 & mask
    stripe(size - 64, secret[121:185:8])
    return finish(total + sum(fold(lanes[2 * index] ^ secret[11 + 16 * index], lanes[2 * index + 1] ^ secret[19 + 16 * index])
                              for index in range(4)))


def feed_head_info(raw):
    """What a HEAD block says of its game, for the public list: {"stage": the header's stage number,
    "ports": {port: its character number, -1 for a number no character has}} of the ports a player
    or a CPU is on (the bytes parse_replay reads of a stored file). None when the block does not hold
    a whole replay header. Never raises: a seat wrote these bytes."""
    try:
        body = bytes(raw[16:-4])
        if body[:4] != b"PR05" or len(body) < REPLAY_HEADER_SIZE:
            return None
        settings, ports = 0x18, {}
        for port in range(4):
            at = settings + 0x98 + port * 0x5C
            if body[at + 1] in (0, 1):
                ports[port] = body[at] if body[at] < REPLAY_CHARACTER_LIMIT else -1
        return {"stage": struct.unpack(">H", body[settings + 0x1A:settings + 0x1C])[0], "ports": ports}
    except Exception:
        return None


class FeedRooms:
    """The feed of every room: what both servers (this one and Tools/orca/doubles-rooms.py, which
    loads this class) do with "fd" and "fs" messages and with watchers. Everything here runs under
    the rooms' lock. The class using it gives: lock, feed_seat, feed_conn, feed_tell, feed_members,
    feed_alive_rooms, feed_mode, feed_fed, feed_players, feed_replay_note, feed_room_known, feed_log
    and remove_watcher; it may give feed_off_counts, feed_tournament, feed_dispute_replay,
    feed_dispute_moved, feed_set_score and feed_extra_tick.

    Slice 2 (spectator-slice-plan-2.txt, sections 2 and 3): the server picks each game's sender
    (feed_pick), hands over when the sender says it struggles (feed_struggle) or another seat
    proves that the game went on without it (feed_stall), checks the sender's bytes against the
    other seats' hashes (feed_check) and says "disputed" when they differ (feed_dispute)."""

    def feed_setup(self):
        self.feeds = {}             # room -> the room's feed state (feed_new)
        self.watchers = {}          # room -> [Watcher]
        self.feed_ignored = set()
        self.feed_hellos = {}       # (room, player) -> {"conn", "u", "feed", "at"}: what that socket said
        self.feed_rates = {}        # (room, player) -> {"conn", "at", "count", "ignored"}: its "fs" messages
        self.feed_accept = FEED_ACCEPT
        self.feed_times = dict(FEED_TIMES)
        self.feed_cap = FEED_CAP
        self.feed_total_cap = FEED_TOTAL_CAP
        self.feed_opens_per_minute = FEED_OPENS_PER_MINUTE
        self.feed_proofs_kept = FEED_PROOFS_KEPT
        self.feed_total = 0         # stored feed text of all rooms, in characters
        self.feed_stop = threading.Event()
        self.feed_joined = {}       # room -> when a room socket last opened
        self.feed_shown = set()     # rooms that may be shown: every seat had its chance to say "off"
        self.feed_entered = set()   # (room, player): had a socket in this room
        self.feed_off_players = set()   # tests: these players' hellos count as "watch":"off"
        self.watch_prefs = {}       # (room, player) -> "on"/"off", kept while the player is a member; an "off"
                                    # in a casual room as long as the room lives
        self.watchers_max = WATCHERS_DEFAULT
        self.watch_ids = {}         # watch id -> room
        self.watch_names = {}       # room -> its watch id
        self.live_replays = {}      # a replay id the room held for a game -> the room (GET /v1/live)
        self.watch_listed = set()   # rooms the list showed when it was last built
        self.watch_cache = None     # (when, the list's reply)
        self.watch_asks = {}        # address -> the times of its lists of the last minute
        self.watch_high_at = None
        self.watch_hour = {"at": time.monotonic(), "most": 0, "sends": 0, "blocks": 0, "bytes": 0}

    def feed_settings(self, text):
        """Tests only: "quiet=1.5,linger=2,cap=20000,total_cap=..,opens=..,accept=0"."""
        for part in filter(None, (text or "").split(",")):
            name, _, value = part.partition("=")
            if name in self.feed_times:
                self.feed_times[name] = float(value)
            elif name in FEED_TIMES_UNUSED:
                float(value)
                self.feed_log("feed_setting_unused", name=name, value=value,
                              why="the server picks the sender now (pick, pick_most); this time does nothing")
            elif name == "cap":
                self.feed_cap = int(value)
            elif name == "total_cap":
                self.feed_total_cap = int(value)
            elif name == "opens":
                self.feed_opens_per_minute = int(value)
            elif name == "watchers_max":
                self.watchers_max = int(value)
            elif name == "proofs":
                self.feed_proofs_kept = int(value)
            elif name == "accept":
                self.feed_accept = value not in ("0", "false", "off")
            else:
                raise ValueError(f"unknown feed setting {name!r}")

    def feed_new(self, now):
        return {"state": "idle", "game": 0, "key": None, "id": "", "link": "", "head_raw": None,
                "frames": [], "bytes": 0, "blocks": 0, "next": 0, "sender": None,
                "held": {}, "held_at": 0.0,         # the HEADs offered for the next game (PICKING)
                "health": {},                       # player -> (p, rb) of its last note of the last game
                "chain": None,                      # the hashes of what was forwarded (feed_chain_new)
                "disputed": False, "dispute_why": None, "compat": 0, "offer_told": None,
                "taken_at": None, "struggles": 0, "lone_until": 0.0, "end_hold": None,
                "stall": None, "gap_most": 0.0, "last_pending": False,
                "paced": (now, 0),                  # (when, next): the last time the sender kept a game's speed
                "kept": {},                         # player -> a HEAD of another game than the open one, looked
                                                    # at again when the open game closes
                "counts": {},                       # feed_few: lines of one kind logged so far
                "heard": 0.0, "progress": 0.0, "gone_since": None, "order_at": 0.0,
                "seats": {},                        # player -> seat record of the open game
                "done": {},                         # player -> (u, n) of its feed of the last closed game
                "last": None, "last_stored": True, "live_stored": False, "prev_pending": False,
                "last_head_raw": None, "last_end_raw": None, "closed_at": 0.0, "opened": 0.0, "since": now,
                "opens": [], "empty_since": None, "peopled": False, "once": set(),
                "takeovers": 0, "repeats": 0, "gaps": 0, "straddles": 0, "unasked": 0, "dropped": 0,
                "bad": 0, "notes": 0, "notes_bad": 0, "refused": 0}

    def feed_of(self, room, now):
        feed = self.feeds.get(room)
        if feed is None:
            feed = self.feeds[room] = self.feed_new(now)
        return feed

    def feed_once(self, feed, key, event, /, **fields):
        if key not in feed["once"]:
            if len(feed["once"]) > 512:
                feed["once"].clear()
            feed["once"].add(key)
            self.feed_log(event, **fields)

    def feed_few(self, feed, key, event, /, **fields):
        """A line a player can cause as often as it likes: the first FEED_LOG_FIRST of one key
        are logged, then every 50th, each with its count."""
        counts = feed["counts"]
        if key not in counts and len(counts) > 512:
            counts.clear()
        count = counts[key] = counts.get(key, 0) + 1
        if count <= FEED_LOG_FIRST or count % 50 == 0:
            self.feed_log(event, **fields, count=count)

    def feed_offer(self, room):
        """The "feed" object of a welcome and of every roster: whether this room is fed."""
        quiet = self.feed_times["quiet"]
        return {"v": FEED_PROTOCOL,
                "accept": bool(self.feed_accept and self.feed_open_to(room) and
                               self.feed_total < self.feed_total_cap),
                "quiet": int(quiet) if quiet == int(quiet) else quiet,
                "elect": 1, "hash": FEED_HASH_STEP, "chks": FEED_CHKS_EVERY,
                # This server knows a hello's "watch":"unlisted" ("Disallow Spectators"). An app
                # that does not see this says "off" instead: stricter, never looser.
                "unlisted": 1}

    # Who may be watched (2.12). The class using this may override the three hooks here.

    def feed_off_counts(self, room):
        """Whether a player's "watch":"off" hides this room: casual rooms only."""
        return self.feed_mode(room) == "casual" and not self.feed_tournament(room)

    def feed_tournament(self, room):
        return False

    def feed_awaited(self, room):
        """The room's players who never had a socket in it: they could not say "off" yet."""
        return []

    def feed_set_score(self, room):
        """The games each of feed_players' names won in the room's set, in their order, or None when
        the room keeps no set."""
        return None

    def feed_extra_tick(self, now):
        pass

    def feed_hidden(self, room):
        """A player said "watch":"off": kept with its socket away, and after it left the room, whose
        list row would still name it."""
        return (any(pref == "off" and code == room for (code, _), pref in self.watch_prefs.items()) and
                self.feed_off_counts(room))

    def feed_unlisted(self, room):
        """A player said "watch":"unlisted" (the "Disallow Spectators" box): the room is fed and
        can be watched by its code or link as before, and is never in the public list. It counts
        where an "off" counts, and stays with the room like one. Any player's "off" still wins:
        that room is not watchable at all (feed_hidden)."""
        return (any(pref == "unlisted" and code == room for (code, _), pref in self.watch_prefs.items()) and
                self.feed_off_counts(room))

    def feed_open_to(self, room):
        return self.feed_fed(room) and not self.feed_hidden(room)

    def feed_ready(self, room, now):
        """Every connected seat said hello, or the last one joined hello_wait ago (a 1.2.0 seat
        never says hello): an "off" is known before anything of the room is shown. A room an "off"
        can hide waits for all its players to come in, and for a member whose socket went before
        its hello. Stays true."""
        if room in self.feed_shown:
            return True
        if self.feed_off_counts(room):
            if self.feed_awaited(room):
                return False
            if (any((room, player) not in self.watch_prefs for player in self.feed_members(room)) and
                    now - self.feed_joined.get(room, 0.0) < self.feed_times["hello_wait"]):
                return False
        there = [player for player in self.feed_members(room) if self.feed_conn(room, player) is not None]
        if not there or not (all(self.feed_hello(room, player) for player in there) or
                             now - self.feed_joined.get(room, 0.0) >= self.feed_times["hello_wait"]):
            return False
        self.feed_shown.add(room)
        return True

    def feed_compat_now(self, room, feed):
        """The open game's playback number, else the connected seats' (2.10)."""
        if feed and feed["state"] == "live":
            return feed["compat"]
        return self.feed_compat_agreed(self.feed_compat_seats(room))

    def feed_compat_seats(self, room):
        """{seat: the number of its hello}, of the connected seats that said one."""
        return {seat: self.feed_hello(room, player)["pc"] for player, seat in self.feed_members(room).items()
                if self.feed_hello(room, player)}

    @staticmethod
    def feed_compat_agreed(numbers):
        """The number all of them say, else 0 = unknown, which every watcher plays. Seats that play
        one game together run builds that play alike, so of two numbers one is false, and one seat's
        word must not keep every watcher out."""
        return next(iter(numbers.values())) if len(set(numbers.values())) == 1 else 0

    def feed_offer_changed(self, room, feed):
        """Tells the seats that said hello when the room's "accept" is another one now. True: told."""
        offer = self.feed_offer(room)
        if feed["offer_told"] is None or feed["offer_told"] == offer["accept"]:
            feed["offer_told"] = offer["accept"]
            return False
        feed["offer_told"] = offer["accept"]
        told = 0
        for player in self.feed_members(room):
            conn = self.feed_conn(room, player)
            if conn is not None and self.feed_hello(room, player, conn):
                told += self.feed_tell(conn, {"t": "feed", "feed": offer}) is not False
        self.feed_log("feed_offer_changed", room=room, accept=offer["accept"], hidden=self.feed_hidden(room), told=told)
        return True

    def feed_hello(self, room, player, conn=None):
        """What the player's CURRENT socket said in its hello, or None."""
        entry = self.feed_hellos.get((room, player))
        if conn is None:
            conn = self.feed_conn(room, player)
        return entry if entry and conn is not None and entry["conn"] is conn else None

    def feed_wanted(self, room, player):
        hello = self.feed_hello(room, player)
        return bool(hello and hello["feed"] == "on")

    def feed_state_frame(self, room, feed, now):
        live = feed["state"] == "live"
        # Of a live game: who played when it began. A seat can go to somebody else during a game (that
        # player waits for the next one), and a watcher who comes then must not read the new name.
        players, ports = feed["seated"] if live and feed.get("seated") else (self.feed_players(room), self.feed_ports(room))
        message = {"t": "fd-state", "v": FEED_PROTOCOL, "state": feed["state"], "game": feed["game"],
                   "id": feed["id"] if live else "", "link": feed["link"] if live else "",
                   "mode": self.feed_mode(room), "players": players,
                   "since": round(now - feed["since"], 1), "disputed": live and feed["disputed"],
                   "compat": self.feed_compat_now(room, feed), "watching": len(self.watchers.get(room, ())),
                   "tournament": bool(self.feed_tournament(room))}
        if ports is not None:
            message["ports"] = ports
        if feed["last"]:
            message["last"] = dict(feed["last"])
        return frame(message)

    def feed_ports(self, room):
        """The controller port (0-3) of each of feed_players' names, or None when it is not known."""
        return None

    def feed_role(self, room, feed, rec, role, start, why, pause=False):
        """S2: an order to one seat. Only a socket that said hello is told."""
        told = False
        conn = self.feed_conn(room, rec["player"])
        if rec["v2"] and conn is not None and self.feed_hello(room, rec["player"], conn):
            told = self.feed_tell(conn, {"t": "fd-role", "u": rec["ident"][0], "n": rec["ident"][1],
                                         "role": role, "from": start, "why": why,
                                         **({"pause": True} if pause else {})}) is not False
        rec["role"] = role
        self.feed_few(feed, ("role", feed["game"], rec["player"], role), "feed_role", room=room, game=feed["game"],
                      seat=rec["seat"], role=role, start=start, told=told, why=why, pause=pause)

    def feed_bad(self, room, feed, seat, why, **fields):
        feed["bad"] += 1
        if feed["bad"] <= 3:
            self.feed_log("feed_bad", room=room, count=feed["bad"], seat=seat, why=why, **fields)

    # One "fd" message.

    def feed_block(self, room, player, message):
        try:
            self.feed_block_checked(room, player, message)
        except Exception as error:
            self.feed_log("feed_fault", room=room, error=repr(error))

    def feed_block_checked(self, room, player, message):
        now = time.monotonic()
        seat = self.feed_seat(room, player)
        if seat is None:
            return
        feed = self.feed_of(room, now)
        feed["peopled"] = True
        if not self.feed_accept or not self.feed_open_to(room):
            self.feed_once(feed, "not_fed", "feed_not_fed", room=room, seat=seat, mode=self.feed_mode(room),
                           accept=self.feed_accept,
                           why="the feed is switched off on this server" if not self.feed_accept
                           else "a player does not want this room to be watched" if self.feed_fed(room)
                           else "rooms of this mode are not fed")
            return
        ident = None
        if "u" in message or "n" in message:
            tag, number = message.get("u"), message.get("n")
            if not (isinstance(tag, str) and FEED_TAG_PATTERN.fullmatch(tag) and
                    type(number) is int and 0 <= number < 2 ** 31):
                return self.feed_bad(room, feed, seat, "u is not 8 hex digits or n is not a number")
            ident = (tag.lower(), number)
        elif seat != 0:
            if (room, player) not in self.feed_ignored:
                self.feed_ignored.add((room, player))
                self.feed_log("feed_ignored", room=room, seat=seat,
                              why="only seat 0 feeds without the v2 fields (u, n)")
            return
        encoded = message.get("b")
        raw = None
        if isinstance(encoded, str) and len(encoded) <= FEED_TEXT_MAX:
            try:
                raw = base64.b64decode(encoded, validate=True)
            except ValueError:
                pass
        if raw is None or len(raw) < 12 or struct.unpack("!I", raw[4:8])[0] != len(raw) - 12:
            return self.feed_bad(room, feed, seat, "not base64 of one whole block (tag, length, payload, hash)",
                                 chars=len(encoded) if isinstance(encoded, str) else -1,
                                 bytes=len(raw) if raw is not None else -1)
        tag = raw[:4]
        text = ('{"t":"fd","b":"' + encoded + '"}').encode()
        data = text_frame(text)
        if tag in (b"HEAD", b"ENDF") and (len(raw) > FEED_SMALL_MAX or not self.feed_sound(raw)):
            return self.feed_bad(room, feed, seat, "a HEAD or ENDF that is too long or whose own hash is wrong",
                                 tag=tag.decode(), bytes=len(raw))
        if feed["state"] == "closed":
            self.feed_reopen(room, feed, now, "a player sent a block")
        if tag == b"HEAD":
            key = None
            if len(raw) < 20:
                return self.feed_bad(room, feed, seat, "a HEAD without stream_offset and section", bytes=len(raw))
            if ident is not None:
                key = message.get("k")
                if not (isinstance(key, str) and FEED_KEY_PATTERN.fullmatch(key)):
                    return self.feed_bad(room, feed, seat, "a v2 HEAD without k (16 hex digits)")
                key = key.lower()
            return self.feed_head(room, feed, player, seat, ident, key, raw, data, len(text), now)
        parsed = None
        if tag in (b"RECS", b"ENDF"):
            if len(raw) < 20:
                return self.feed_bad(room, feed, seat, "a RECS or ENDF block too short for its two numbers",
                                     bytes=len(raw))
            parsed = struct.unpack("!II", raw[8:16])    # a RECS block's records are checked in feed_records
        self.feed_body(room, feed, player, seat, ident, tag, parsed, raw, data, len(text), now)

    @staticmethod
    def feed_head_key(raw):
        """A HEAD's payload without the header bytes that two honest PCs write differently (2.5):
        the frame counts, idle counts, length, 0x1A, the process count at 0x370 and the two growing
        fields of the section's entry. ReplayCapture.cpp FeedHeaderKey zeroes the same list: change
        both or neither. A header that is too short is taken whole."""
        payload = bytearray(raw[8:-4])
        header = len(payload) - 8
        if header >= REPLAY_HEADER_SIZE:
            entry = 0x340 + 12 * struct.unpack("!I", payload[4:8])[0]
            for at, size in ((0x06, 2), (0x08, 8), (0x10, 4), (0x1A, 1), (0x370, 2), (entry + 4, 4), (entry + 8, 2)):
                if at + size <= header:
                    payload[8 + at:8 + at + size] = bytes(size)
        return bytes(payload)

    @classmethod
    def feed_key(cls, raw):
        """The key an honest seat gives this HEAD (ReplayCapture.cpp FeedStart: the header with those
        bytes zeroed, then the stream offset and the section)."""
        same = cls.feed_head_key(raw)
        return f"{xxh3(same[8:] + same[:8]):016x}"

    @staticmethod
    def feed_sound(raw):
        """The block's own hash is right. A watcher ends the whole game at one block whose hash is not."""
        return xxh3(raw[8:-4]) & 0xFFFFFFFF == struct.unpack("!I", raw[-4:])[0]

    def feed_head_same(self, feed, rec):
        """The same game as the open one, by the HEADs' own bytes. "k" is only a claim: a seat whose
        k is not its HEAD's is no witness (feed_check), but may stand by."""
        return self.feed_head_key(feed["head_raw"]) == self.feed_head_key(rec["head_raw"])

    def feed_head_differs(self, room, feed, mine, other, game):
        """One line a pair of HEADs: where two seats' games differ."""
        first, second = self.feed_head_key(mine["head_raw"]), self.feed_head_key(other["head_raw"])
        offsets = [at for at in range(max(len(first), len(second)))
                   if first[at:at + 1] != second[at:at + 1]][:8]
        self.feed_once(feed, ("differs", game, mine["player"], other["player"]), "feed_head_differs", room=room,
                       game=game, seats=[mine["seat"], other["seat"]], keys=[mine["k"], other["k"]],
                       bytes=[len(first), len(second)],
                       offsets=[hex(at - 8) if at >= 8 else f"payload {at}" for at in offsets],
                       values=[[first[at:at + 1].hex() for at in offsets], [second[at:at + 1].hex() for at in offsets]])

    @staticmethod
    def feed_rec(player, seat, ident, key, raw, data, chars, now):
        """What the server keeps of one seat's feed of one game."""
        return {"player": player, "seat": seat, "ident": ident, "v2": ident is not None, "k": key, "head": data,
                "head_raw": raw, "chars": chars, "have": 0, "q": 0, "heard": now, "at": now, "end": None,
                "conflict": False, "resigned": False, "role": None,
                "retake": None,      # "same" / "other": this seat began its feed of the open game anew
                "second": False,     # this HEAD was kept through one game's close already
                "st": "ok", "p": 0, "rb": 0,        # what its last note said of itself
                "noted": None, "have_at": None,     # when its last note and its first note with a record came
                "damaged": 0,                       # its RECS blocks that did not hold whole records
                "hk": 0, "proofs": collections.OrderedDict(),     # step -> (hi, hs, hh), the last FEED_PROOFS_KEPT
                "inputs_seen": set(), "state_seen": set(), "wrong": {},     # step -> "inputs" / "state"
                "tally": {"compared": 0, "equal": 0, "different": 0, "state_compared": 0, "state_skipped": 0}}

    FEED_REC_CARRIED = ("end", "have", "resigned", "retake", "at", "st", "p", "rb", "noted", "have_at", "damaged", "hk",
                        "proofs", "inputs_seen", "state_seen", "wrong", "tally")

    def feed_head(self, room, feed, player, seat, ident, key, raw, data, chars, now):
        rec = self.feed_rec(player, seat, ident, key, raw, data, chars, now)
        rec["seated"] = (self.feed_players(room), self.feed_ports(room))     # who plays the game of this HEAD
        if ident is not None and key != self.feed_key(raw):
            self.feed_few(feed, ("key", player), "feed_key_wrong", room=room, seat=seat, n=ident[1], says=key,
                          key=self.feed_key(raw), why="this seat's k is not its HEAD's key: it is no witness; the "
                          "game's hashes begin with the HEAD's own key")
        # H1: the HEAD of a game that is closed already.
        if ident is not None and feed["done"].get(player) == ident:
            self.feed_once(feed, ("stale", player, ident), "feed_head_stale", room=room, game=feed["game"],
                           seat=seat, u=ident[0], n=ident[1], why="this seat's feed of the last closed game")
            return self.feed_role(room, feed, rec, "off", 0, "this game is closed")
        if (ident is None and feed["state"] != "live" and raw == feed["last_head_raw"] and
                now - feed["closed_at"] < self.feed_times["stale_head"]):
            return self.feed_once(feed, ("stale", feed["game"]), "feed_head_stale", room=room, game=feed["game"],
                                  seat=seat, why="the HEAD of the game closed "
                                  f"{round(now - feed['closed_at'], 1)} s ago, sent again")
        if feed["state"] == "live":
            if player == feed["sender"]:
                sender = feed["seats"][player]
                if ident == sender["ident"] and (ident is not None or raw == sender["head_raw"]):
                    # H2: the sender's socket was replaced; nothing for watchers.
                    sender["heard"] = feed["heard"] = now
                    self.feed_few(feed, ("again", feed["game"], player), "feed_head_again", room=room,
                                  game=feed["game"], seat=seat, v2=rec["v2"], next=feed["next"],
                                  why="the sender sent the open game's HEAD again")
                    if sender["v2"]:
                        feed["order_at"] = now
                        self.feed_role(room, feed, sender, "send", feed["next"], "go on from what the server has")
                    return
                # H3: the sender began another feed.
                feed["kept"].pop(player, None)
                if feed["end_hold"]:
                    self.feed_end_finish(room, feed, "the sender's next game began", now)
                else:
                    self.feed_server_end(room, feed, "lost", "the sender began another feed", now)
            else:
                known = feed["seats"].get(player)
                if ident is None:
                    return self.feed_once(feed, ("legacy-conflict", feed["game"]), "feed_head_conflict", room=room,
                                          game=feed["game"], seat=seat, v2=False,
                                          why="a HEAD without u and n while another seat sends this game")
                again = known is not None and known["ident"] == ident
                if again and known["conflict"]:
                    return self.feed_role(room, feed, known, "off", 0, "this HEAD is not the open game's")
                if again:
                    rec.update((name, known[name]) for name in self.FEED_REC_CARRIED)
                # A seat whose own feed of the open game ended as a game ends (0 or 4) has begun its
                # NEXT game with any other HEAD, whatever that HEAD's key.
                finished = bool(known and not again and known["end"] and known["end"]["reason"] in (0, 4))
                if self.feed_head_same(feed, rec) and not finished:
                    # H4: the same game on another seat: a standby.
                    if known is not None and not again:
                        # This seat began its feed of the open game anew (ReplayCapture: its new take
                        # "has other bytes than were sent"): its records count from 0 again and
                        # nothing says they are the ones the watchers hold. It is no pick (feed_picks)
                        # unless its HEAD is byte for byte its old one and its count reached `next`.
                        rec["retake"] = "same" if raw == known["head_raw"] else "other"
                        self.feed_few(feed, ("retake", feed["game"], player), "feed_retake", room=room,
                                      game=feed["game"], seat=seat, u=ident[0], n=ident[1], old_n=known["ident"][1],
                                      head_same_as_before=rec["retake"] == "same", next=feed["next"],
                                      old_end=[known["end"]["total"], known["end"]["reason"]] if known["end"] else None,
                                      why="this seat began its feed of the open game anew; it can take over only "
                                          "with the same HEAD bytes and as many records as the server has")
                    if known is None:
                        self.feed_once(feed, ("late", feed["game"], player), "feed_pick_late", room=room,
                                       game=feed["game"], seat=seat, after=round(now - feed["opened"], 2),
                                       next=feed["next"], why="this HEAD came after the sender was picked")
                    feed["seats"][player] = rec
                    self.feed_few(feed, ("standby", feed["game"], player), "feed_standby", room=room,
                                  game=feed["game"], seat=seat, u=ident[0], n=ident[1], key=key,
                                  head_same=raw == feed["head_raw"], bytes=len(raw), next=feed["next"],
                                  retake=rec["retake"])
                    return self.feed_role(room, feed, rec, "standby", feed["next"], "another seat sends this game")
                # A HEAD of another game than the open one: most often this seat's NEXT game, ahead of
                # the sender's last blocks. It is kept aside and looked at again when the open game
                # closes; this seat's standby record of the open game stays as it is, and the seat is
                # NOT told "off" (which is final for a feed on the client). Seat 0's no longer ends the
                # open game either: only rule 6 does (feed_kept_tick).
                return self.feed_keep(room, feed, rec, known, now)
            if feed["state"] == "live":
                # The game's close let a kept HEAD open the next game: this HEAD meets that one.
                return self.feed_head(room, feed, player, seat, ident, key, raw, data, chars, now)
        return self.feed_head_idle(room, feed, rec, now)

    def feed_keep(self, room, feed, rec, known, now):
        player, ident, raw = rec["player"], rec["ident"], rec["head_raw"]
        had = feed["kept"].get(player)
        if had and had["ident"] == ident:
            rec.update((name, had[name]) for name in (*self.FEED_REC_CARRIED, "second"))
        feed["kept"][player] = rec
        if known is None:
            self.feed_head_differs(room, feed, feed["seats"][feed["sender"]], rec, feed["game"])
        self.feed_few(feed, ("kept", feed["game"], player), "feed_head_kept", room=room, game=feed["game"],
                      seat=rec["seat"], u=ident[0], n=ident[1], key=rec["k"], open_key=feed["key"], bytes=len(raw),
                      open_bytes=len(feed["head_raw"]), offsets=raw[8:16].hex(),
                      open_offsets=feed["head_raw"][8:16].hex(), next=feed["next"],
                      standby_n=known["ident"][1] if known else None,
                      standby_end=[known["end"]["total"], known["end"]["reason"]] if known and known["end"] else None,
                      why="this seat's HEAD is of another game than the open one: kept until the open game closes")

    def feed_kept_now(self, room, feed, kept, now):
        """The open game closed: each HEAD kept during it is taken as if it came now, lowest seat first."""
        for rec in sorted(kept.values(), key=lambda entry: entry["seat"]):
            player = rec["player"]
            if self.feed_seat(room, player) is None or feed["done"].get(player) == rec["ident"]:
                continue
            rec["second"] = True
            self.feed_log("feed_head_kept_now", room=room, game=feed["game"], seat=rec["seat"], u=rec["ident"][0],
                          n=rec["ident"][1], key=rec["k"], kept_seconds=round(now - rec["at"], 2),
                          end=[rec["end"]["total"], rec["end"]["reason"]] if rec["end"] else None,
                          state=feed["state"])
            if feed["state"] == "live":
                # A lower seat's kept HEAD opened the next game just now.
                self.feed_head(room, feed, player, rec["seat"], rec["ident"], rec["k"], rec["head_raw"],
                               rec["head"], rec["chars"], now)
                mine = feed["seats"].get(player) or feed["kept"].get(player)
                if mine and mine["ident"] == rec["ident"]:
                    mine.update(end=mine["end"] or rec["end"], second=True)
            else:
                self.feed_head_idle(room, feed, rec, now)

    def feed_head_idle(self, room, feed, rec, now):
        """H5: no game is open: this HEAD is an offer, and feed_pick ends the picking."""
        player, seat, ident, chars = rec["player"], rec["seat"], rec["ident"], rec["chars"]
        recent = [entry for entry in feed["opens"] if entry[0] > now - 60]
        feed["opens"] = recent
        # A game seat 0 did not offer is never counted against seat 0's own HEAD: a second seat
        # cannot use up the room's opens and keep the real game from being fed.
        counted = sum(1 for _, by_seat0 in recent if by_seat0) if seat == 0 else len(recent)
        refused = None
        if self.feed_total + chars > self.feed_total_cap:
            refused = "the server's feeds are at their total cap"
        elif counted >= self.feed_opens_per_minute:
            refused = f"{counted} games were opened in this room in the last minute"
        if refused:
            feed["refused"] += 1
            if feed["refused"] <= 3 or feed["refused"] % 20 == 0:
                self.feed_log("feed_open_refused", room=room, seat=seat, why=refused, total=self.feed_total,
                              cap=self.feed_total_cap, refused=feed["refused"])
            return self.feed_role(room, feed, rec, "off", 0, refused)
        if ident is None:
            return self.feed_open(room, feed, rec, now, 0.0)    # 1.2.0 (seat 0): as before, at once
        if rec["end"]:
            return self.feed_once(feed, ("ended-offer", player, ident), "feed_offer_dropped", room=room, seat=seat,
                                  u=ident[0], n=ident[1], why="this seat's game has ended already")
        had = feed["held"].get(player)
        if had and had["ident"] == ident:
            rec.update((name, had[name]) for name in (*self.FEED_REC_CARRIED, "second"))
        if not feed["held"]:
            feed["held_at"] = now
        feed["held"][player] = rec
        waiting = [self.feed_seat(room, other) for other in self.feed_members(room)
                   if other not in feed["held"] and self.feed_wanted(room, other)]
        self.feed_few(feed, ("held", feed["game"], player), "feed_offer_head", room=room, seat=seat, u=ident[0],
                      n=ident[1], key=rec["k"], bytes=len(rec["head_raw"]), waiting_for=sorted(waiting),
                      ready=self.feed_ready(room, now), watchers=len(self.watchers.get(room, ())))
        self.feed_pick(room, feed, now)

    def feed_pick(self, room, feed, now):
        """Ends PICKING when every connected seat that feeds has offered its HEAD, `pick` after an
        offering seat has records, or `pick_most` after the first HEAD: the game most seats offer
        (a tie: the one with seat 0), sent by the seat that was healthiest in the last game."""
        held = feed["held"]
        if feed["state"] != "idle" or not held:
            return
        members = self.feed_members(room)
        for player in [player for player in held if player not in members]:
            self.feed_log("feed_offer_dropped", room=room, seat=held[player]["seat"], why="the seat left")
            del held[player]
        there = [rec for rec in held.values() if self.feed_conn(room, rec["player"]) is not None]
        if not there or not self.feed_ready(room, now):
            return
        waiting = [player for player in members if player not in held and self.feed_wanted(room, player)]
        waited = now - feed["held_at"]
        records = min((rec["have_at"] for rec in held.values() if rec["have_at"] is not None), default=None)
        if not waiting:
            why = "every seat offered"
        elif records is not None and now - records >= self.feed_times["pick"]:
            why = "a seat has records already"
        elif waited >= self.feed_times["pick_most"]:
            why = "the longest wait"
        else:
            return
        groups = []
        for rec in sorted(there, key=lambda entry: entry["seat"]):
            same = next((group for group in groups
                         if self.feed_head_key(group[0]["head_raw"]) == self.feed_head_key(rec["head_raw"])), None)
            if same:
                same.append(rec)
            else:
                groups.append([rec])
        # The lists are in seat order: of equal sizes the group with the lowest seat is seat 0's when it is there.
        group = max(groups, key=len)
        if len(groups) > 1:
            self.feed_log("feed_pick_groups", room=room, game=feed["game"] + 1, sizes=[len(entry) for entry in groups],
                          seats=[[rec["seat"] for rec in entry] for entry in groups],
                          keys=[entry[0]["k"] for entry in groups], chosen=[rec["seat"] for rec in group])
            for other in groups:
                if other is not group:
                    self.feed_head_differs(room, feed, group[0], other[0], feed["game"] + 1)
        health = feed["health"]
        rec = min(group, key=lambda entry: (*health.get(entry["player"], (0, 0)), entry["seat"]))
        figures = [{"seat": entry["seat"], "p": health.get(entry["player"], (None, None))[0],
                    "rb": health.get(entry["player"], (None, None))[1], "st": entry["st"], "have": entry["have"]}
                   for entry in there]
        self.feed_log("feed_pick", room=room, game=feed["game"] + 1, chosen=rec["seat"], why=why,
                      waited=round(waited, 2), last_game=figures,
                      missing=sorted(self.feed_seat(room, player) for player in waiting))
        self.feed_open(room, feed, rec, now, waited)

    def feed_open(self, room, feed, rec, now, held_for):
        """H5: a new game for watchers, with this seat's HEAD; this seat sends."""
        note = self.feed_replay_note(room) or {}
        held, feed["held"] = feed["held"], {}
        held.pop(rec["player"], None)
        # Of the HEAD's own bytes, never the opener's "k": a false one would switch every check off.
        key = self.feed_key(rec["head_raw"]) if rec["v2"] else None
        feed.update(state="live", game=feed["game"] + 1, key=key, id=note.get("id", ""),
                    seated=rec["seated"],
                    link=note.get("link", ""), head_raw=rec["head_raw"], frames=[rec["head"]],
                    bytes=rec["chars"], blocks=1, next=0, sender=rec["player"], heard=now, progress=now,
                    gone_since=None, order_at=now, opened=now, since=now, seats={rec["player"]: rec},
                    prev_pending=feed["last"] is not None and not feed["last_stored"], live_stored=False,
                    takeovers=0, repeats=0, gaps=0, straddles=0, unasked=0, dropped=0,
                    chain=self.feed_chain_new(key) if key else None, disputed=False, dispute_why=None,
                    compat=self.feed_compat_agreed(self.feed_compat_seats(room)), taken_at=None, struggles=0, lone_until=0.0,
                    end_hold=None, stall=None, gap_most=0.0, paced=(now, 0))
        feed["opens"].append((now, rec["seat"] == 0 or any(
            other["seat"] == 0 and self.feed_head_same(feed, other) for other in held.values())))
        self.feed_total += rec["chars"]
        rec["heard"] = now
        numbers = self.feed_compat_seats(room)
        self.feed_log("feed_compat", room=room, game=feed["game"], compat=feed["compat"], seat=rec["seat"])
        if len(set(numbers.values())) > 1:
            self.feed_once(feed, ("compat", tuple(sorted(numbers.items()))), "feed_compat_mixed", room=room,
                           game=feed["game"], seats=numbers, why="the seats' builds say different playback numbers: the game's is unknown (0)")
        game = self.feed_game_message(feed)
        self.to_watchers(room, FD_RESET)    # no clear: an earlier game's unsent end must still arrive
        self.to_watchers(room, frame(game))
        if note:
            self.to_watchers(room, frame({"t": "replay", **note}))    # for watchers of before v2
        self.to_watchers(room, rec["head"])
        self.to_watchers(room, self.feed_state_frame(room, feed, now))
        self.feed_log("feed_head", room=room, game=feed["game"], key=key, id=feed["id"], seat=rec["seat"],
                      v2=rec["v2"], u=rec["ident"][0] if rec["v2"] else None, n=rec["ident"][1] if rec["v2"] else None,
                      bytes=len(rec["head_raw"]), chars=rec["chars"], held_seconds=round(held_for, 2),
                      standbys=len(held), watchers=len(self.watchers.get(room, ())))
        self.feed_role(room, feed, rec, "send", 0, "this seat opened the game")
        for other in sorted(held.values(), key=lambda entry: entry["seat"]):
            if not other["v2"] or self.feed_seat(room, other["player"]) is None:
                continue
            if self.feed_head_same(feed, other):
                feed["seats"][other["player"]] = other
                self.feed_log("feed_standby", room=room, game=feed["game"], seat=other["seat"], u=other["ident"][0],
                              n=other["ident"][1], key=other["k"], head_same=other["head_raw"] == feed["head_raw"],
                              bytes=len(other["head_raw"]), next=0, held=True)
                self.feed_role(room, feed, other, "standby", 0, "another seat sends this game")
            elif not other["second"]:
                # Not this game's HEAD: perhaps the game after it. Kept once, through this game.
                self.feed_keep(room, feed, other, None, now)
            else:
                # Kept through one game already and still no game's HEAD: this feed is off.
                other["conflict"] = True
                feed["seats"][other["player"]] = other
                self.feed_log("feed_head_conflict", room=room, game=feed["game"], seat=other["seat"], v2=True,
                              key=other["k"], open_key=feed["key"], bytes=len(other["head_raw"]),
                              open_bytes=len(feed["head_raw"]), held=True,
                              why="this seat's HEAD, kept through one game already, is of another game than "
                                  "the open one")
                self.feed_role(room, feed, other, "off", 0, "this HEAD is not the open game's")

    @staticmethod
    def feed_game_message(feed):
        return {"t": "fd-game", "game": feed["game"], "id": feed["id"], "link": feed["link"],
                "compat": feed["compat"]}

    def feed_body(self, room, feed, player, seat, ident, tag, parsed, raw, data, chars, now):
        """A block that is no HEAD (N1 to N4)."""
        name = tag.decode("latin-1")
        if feed["state"] != "live":
            held = feed["held"].get(player)
            if held and held["ident"] == ident:
                held["heard"] = now
                if tag == b"ENDF":
                    del feed["held"][player]
                    self.feed_few(feed, ("offer-end", feed["game"], player), "feed_offer_dropped", room=room,
                                  game=feed["game"] + 1, seat=seat, total=parsed[0], reason=parsed[1],
                                  left=len(feed["held"]), why="the seat ended its game before the sender was picked")
                    self.feed_pick(room, feed, now)
                return
            if tag == b"ENDF" and ident is not None and feed["done"].get(player) == ident and feed["last"]:
                # After the game closed: only logged (do the seats end a game alike?).
                return self.feed_once(feed, ("late-end", player, ident), "feed_standby_end", room=room,
                                      game=feed["last"]["game"], seat=seat, total=parsed[0], reason=parsed[1],
                                      late=True, same=raw == feed["last_end_raw"],
                                      closed_total=feed["last"]["total"], closed_reason=feed["last"]["reason"])
            feed["dropped"] += 1
            if feed["dropped"] == 1:
                self.feed_log("feed_block_dropped", room=room, tag=name, seat=seat, why="no game is open")
            return
        rec = feed["seats"].get(player)
        if rec is None or rec["ident"] != ident or rec["conflict"]:
            kept = feed["kept"].get(player)
            if kept and kept["ident"] == ident:
                # A block of the HEAD that waits for the open game's close: only its end is noted.
                kept["heard"] = now
                if tag == b"ENDF":
                    kept["end"] = {"frame": data, "raw": raw, "total": parsed[0], "reason": parsed[1], "at": now}
                    self.feed_few(feed, ("standby_end", feed["game"], player), "feed_standby_end", room=room,
                                  game=feed["game"], seat=seat, total=parsed[0], reason=parsed[1], kept=True)
                return
            feed["unasked"] += 1
            return self.feed_once(feed, ("other", feed["game"], player), "feed_unasked", room=room,
                                  game=feed["game"], seat=seat, tag=name,
                                  why="a block of another feed than this seat's HEAD of the open game")
        rec["heard"] = now
        if player != feed["sender"]:
            if tag == b"ENDF":
                # N3: a standby's end is kept, not forwarded. What it may do is feed_picks' matter:
                # only a game's own end (reason 0 or 4) near `next` can close the game or take over.
                rec["end"] = {"frame": data, "raw": raw, "total": parsed[0], "reason": parsed[1], "at": now}
                self.feed_few(feed, ("standby_end", feed["game"], player), "feed_standby_end", room=room,
                              game=feed["game"], seat=seat, total=parsed[0], reason=parsed[1],
                              next=feed["next"], usable=parsed[1] in (0, 4) and
                              parsed[0] >= feed["next"] - FEED_END_BELOW)
                if feed["end_hold"]:
                    self.feed_end_tick(room, feed, now)
                return
            feed["unasked"] += 1
            return self.feed_once(feed, ("unasked", feed["game"], player), "feed_unasked", room=room,
                                  game=feed["game"], seat=seat, tag=name, why="this seat is not the sender")
        # N4: the sender.
        feed["heard"] = now
        if tag == b"RECS":
            first, end = parsed[0], parsed[0] + parsed[1]
            ends = self.feed_records(raw, parsed[1])
            if ends is None:
                return self.feed_damaged(room, feed, rec, first, parsed[1], len(raw) - 20, now,
                                         "the block does not hold that many whole records: dropped")
            own = rec["end"]
            if feed["end_hold"]:
                feed["unasked"] += 1
                return      # its end is held: it has said that nothing follows
            if own and end > own["total"]:
                feed["unasked"] += 1
                return self.feed_once(feed, ("past-end", feed["game"], player), "feed_unasked", room=room,
                                      game=feed["game"], seat=seat, tag=name, first=first, end=end,
                                      total=own["total"], why="records past the end this seat told")
            if end <= feed["next"]:
                feed["repeats"] += 1
                if feed["repeats"] == 1 or feed["repeats"] % 50 == 0:
                    self.feed_log("feed_repeats", room=room, game=feed["game"], seat=seat, count=feed["repeats"],
                                  first=first, end=end, next=feed["next"])
                return
            if first > feed["next"]:
                feed["gaps"] += 1
                if rec["v2"]:
                    if now - feed["order_at"] >= self.feed_times["order_again"]:
                        feed["order_at"] = now
                        self.feed_log("feed_gap", room=room, game=feed["game"], seat=seat, first=first, end=end,
                                      next=feed["next"], gaps=feed["gaps"], forwarded=False)
                        self.feed_role(room, feed, rec, "send", feed["next"], "a gap: send from here")
                    return
                self.feed_log("feed_gap", room=room, game=feed["game"], seat=seat, first=first, end=end,
                              next=feed["next"], gaps=feed["gaps"], forwarded=True)
            elif first < feed["next"]:
                feed["straddles"] += 1
                self.feed_log("feed_straddle", room=room, game=feed["game"], seat=seat, first=first, end=end,
                              next=feed["next"], overlap=feed["next"] - first)
            if not self.feed_sound(raw):
                return self.feed_damaged(room, feed, rec, first, parsed[1], len(raw) - 20, now,
                                         "the block's own hash is wrong: dropped")
            if not self.feed_store(room, feed, data, chars, now):
                return
            had, feed["next"] = feed["next"], end
            gap = now - feed["progress"]
            if had:
                feed["gap_most"] = max(feed["gap_most"], gap)
            if end - feed["paced"][1] >= FEED_SLOW_RATE * self.feed_times["stall"]:
                feed["paced"] = (now, end)
            if feed["stall"] and not self.feed_slow(feed, now):
                self.feed_log("feed_stall_over", room=room, game=feed["game"], seat=seat, after=round(gap, 1),
                              had=had, next=end)
                feed["stall"] = None
            feed["progress"] = now
            if self.feed_chain_add(room, feed, raw, ends, first, had, end):
                self.feed_check(room, feed, now)
            if own and end >= own["total"]:
                self.feed_sender_end(room, feed, rec, now)    # the end this seat sent before its last records
            return
        if tag == b"ENDF":
            new = rec["end"] is None or rec["end"]["raw"] != raw
            rec["end"] = {"frame": data, "raw": raw, "total": parsed[0], "reason": parsed[1], "at": now}
            return self.feed_sender_end(room, feed, rec, now, new)
        if tag == b"CHKS":
            return self.feed_chks(room, feed, rec, raw, data, chars, now)
        # An unknown tag: ignored, as everyone does. Stored, it could fill the game's cap and end its feed.
        self.feed_few(feed, ("tag", feed["game"], player), "feed_tag_unknown", room=room, game=feed["game"], seat=seat,
                      tag=name, bytes=len(raw), why="not stored and not forwarded")

    # What the sender's bytes are worth (2.5, 2.6, 2.8 CHECKING).

    @staticmethod
    def feed_records(raw, count):
        """Where each of the block's records ends (from the first one), or None when its bytes are
        not `count` whole records."""
        size = len(raw) - 20
        if count > size:
            return None
        ends, at = [], 0
        for _ in range(count):
            if at >= size:
                return None
            at += FEED_RECORD_SIZES[raw[16 + at]]
            ends.append(at)
        return ends if at == size else None

    def feed_damaged(self, room, feed, rec, first, count, size, now, why):
        rec["damaged"] += 1
        self.feed_few(feed, ("damaged", feed["game"], rec["player"]), "feed_recs_refused", room=room,
                      game=feed["game"], seat=rec["seat"], first=first, records=count, bytes=size, next=feed["next"],
                      damaged=rec["damaged"], why=why)
        if rec["damaged"] >= FEED_DAMAGED_MAX and rec["v2"]:
            picks = [other for other in self.feed_picks(room, feed, now) if self.feed_reaches(feed, other, now)]
            if picks:
                self.feed_takeover(room, feed, "the sender's blocks are damaged", now, picks=picks)

    @staticmethod
    def feed_chain_new(key):
        """I0 (2.5): "SSI1" and the open game's key."""
        return {"digest": hashlib.sha1(b"SSI1" + key.encode()).digest(), "step": 0, "count": 0, "buffer": bytearray(),
                "digests": {}, "inputs": {}, "states": {}, "chks": 0}

    def feed_chain_add(self, room, feed, raw, ends, first, had, end):
        """The records had+1..end of a forwarded block go into the chain. True when a step ended."""
        chain = feed["chain"]
        if chain is None or first > had:
            feed["chain"] = None        # a 1.2.0 sender's gap: nothing after it can be hashed
            return False
        stepped = False
        at = ends[had - first - 1] if had > first else 0
        index = had - first
        while index < end - first:
            take = min(FEED_HASH_STEP - chain["count"], end - first - index)
            until = ends[index + take - 1]
            chain["buffer"] += raw[16 + at:16 + until]
            chain["count"] += take
            index, at = index + take, until
            if chain["count"] == FEED_HASH_STEP:
                chain["step"] += 1
                step = chain["step"]
                chain["digest"] = hashlib.sha1(chain["digest"] + chain["buffer"]).digest()
                chain["digests"][step] = chain["digest"]
                chain["inputs"][step] = chain["digest"].hex()[:16]
                chain["count"], chain["buffer"], stepped = 0, bytearray(), True
                if step % 10 == 0:
                    self.feed_log("feed_chain", room=room, game=feed["game"], step=step, input=chain["inputs"][step],
                                  state=chain["states"].get(step - 1, (None, 0))[0], state_step=step - 1)
        return stepped

    def feed_chks(self, room, feed, rec, raw, data, chars, now):
        """The sender's gameplay checksums. A bad block is dropped, never the seat or the game."""
        def refuse(why, **fields):
            self.feed_few(feed, ("chks", feed["game"], rec["player"]), "feed_chks_refused", room=room,
                          game=feed["game"], seat=rec["seat"], why=why, next=feed["next"], **fields)

        payload, chain = raw[8:-4], feed["chain"]
        if len(payload) < 16:
            return refuse("too short", bytes=len(payload))
        version, start, end, count = struct.unpack("!IIII", payload[:16])
        figures = {"version": version, "start": start, "end": end, "entries": count}
        if version != 1:
            return refuse("another version", **figures)
        if (start % FEED_HASH_STEP or end % FEED_HASH_STEP or end <= start or
                end - start > FEED_CHKS_STEPS * FEED_HASH_STEP or
                count > FEED_CHKS_STEPS * FEED_HASH_STEP // FEED_CHKS_EVERY or len(payload) != 16 + 12 * count):
            return refuse("a bad layout", bytes=len(payload), **figures)
        if chain is None or end > feed["next"]:
            return refuse("it is about records that were not forwarded", **figures)
        entries, before = {}, start
        for index in range(count):
            entry = payload[16 + 12 * index:28 + 12 * index]
            record = struct.unpack("!I", entry[:4])[0]
            if record % FEED_CHKS_EVERY or not before < record <= end:
                return refuse("its entries are not in order", record=record, **figures)
            before = record
            entries.setdefault((record - 1) // FEED_HASH_STEP + 1, []).append(entry)
        steps = range(start // FEED_HASH_STEP + 1, end // FEED_HASH_STEP + 1)
        fresh = [step for step in steps if step not in chain["states"]]
        if not fresh:
            return      # sent again after a takeover: the first copy counts
        if start > chain["chks"]:
            self.feed_few(feed, ("chks-gap", feed["game"]), "feed_chks_gap", room=room, game=feed["game"],
                          seat=rec["seat"], had=chain["chks"], start=start, end=end)
        if not self.feed_sound(raw):
            return refuse("its own hash is wrong", **figures)
        if not self.feed_store(room, feed, data, chars, now):
            return
        for step in fresh:
            mine = entries.get(step, [])
            chain["states"][step] = (hashlib.sha1(b"SSS1" + chain["digests"][step] + b"".join(mine)).hexdigest()[:16],
                                     len(mine))
        chain["chks"] = max(chain["chks"], end)
        self.feed_check(room, feed, now)

    def feed_check(self, room, feed, now):
        """Compares every seat's hashes with the hashes of what was forwarded, at each step both
        have. Two steps that differ against the same witness make the game disputed."""
        chain = feed["chain"]
        if not chain:
            return
        full = FEED_HASH_STEP // FEED_CHKS_EVERY
        for rec in list(feed["seats"].values()):
            if not rec["proofs"] or rec["k"] != feed["key"] or rec["retake"] or rec["conflict"]:
                continue
            sender, tally = rec["player"] == feed["sender"], rec["tally"]
            for step, (inputs, state, holes) in rec["proofs"].items():
                if step not in chain["inputs"] or step in rec["state_seen"]:
                    continue
                if step not in rec["inputs_seen"]:
                    rec["inputs_seen"].add(step)
                    same = inputs == chain["inputs"][step]
                    if sender:
                        rec["state_seen"].add(step)
                        if not same:
                            self.feed_few(feed, ("says-other", feed["game"], rec["player"]), "feed_sender_says_other",
                                          room=room, game=feed["game"], seat=rec["seat"], step=step, says=inputs,
                                          sent=chain["inputs"][step], why="the sender's own hash is not of the bytes it sent")
                        continue
                    tally["compared"] += 1
                    if not same:
                        rec["state_seen"].add(step)
                        self.feed_mismatch(room, feed, rec, "inputs", step, inputs, chain["inputs"][step], now)
                        continue
                    tally["equal"] += 1
                    if tally["equal"] % 10 == 0:
                        self.feed_log("feed_check_ok", room=room, game=feed["game"], seat=rec["seat"], step=step,
                                      equal=tally["equal"], states=tally["state_compared"])
                held = chain["states"].get(step)
                if state is not None and holes == 0 and held is None:
                    continue        # the sender's CHKS for this step may still come
                rec["state_seen"].add(step)
                if state is None or holes or held[1] < full:
                    tally["state_skipped"] += 1
                    self.feed_few(feed, ("state-skipped", feed["game"], rec["player"]), "feed_state_skipped", room=room,
                                  game=feed["game"], seat=rec["seat"], step=step, holes=holes,
                                  sent=held[1] if held else None,
                                  why="the seat has no sample here" if state is None or holes else
                                  "the sender's samples are not complete here")
                    continue
                tally["state_compared"] += 1
                if state != held[0]:
                    self.feed_mismatch(room, feed, rec, "state", step, state, held[0], now)

    def feed_mismatch(self, room, feed, rec, kind, step, theirs, sent, now):
        tally = rec["tally"]
        tally["different"] += 1
        rec["wrong"][step] = kind
        agree = [other["seat"] for other in feed["seats"].values()
                 if other is not rec and other["player"] != feed["sender"] and other["tally"]["compared"] and
                 not other["wrong"]]
        self.feed_few(feed, ("mismatch", feed["game"], rec["player"]), "feed_mismatch", room=room, game=feed["game"],
                      kind=kind, step=step, record=step * FEED_HASH_STEP, seat=rec["seat"], theirs=theirs, sent=sent,
                      sender_seat=feed["seats"][feed["sender"]]["seat"], equal_before=tally["equal"],
                      seats_that_agree=agree)
        if len(rec["wrong"]) >= 2 and not feed["disputed"]:
            self.feed_dispute(room, feed, rec, now)

    def feed_dispute(self, room, feed, rec, now):
        """The players' games did not match. It is told and written down; nobody is switched,
        blamed or stopped: with two seats the server cannot know who is wrong."""
        why = "inputs" if "inputs" in rec["wrong"].values() else "state"
        step = min(rec["wrong"])
        feed.update(disputed=True, dispute_why=why)
        self.feed_log("feed_disputed", room=room, game=feed["game"], why=why, step=step, record=step * FEED_HASH_STEP,
                      steps=sorted(rec["wrong"])[:8], seat=rec["seat"], id=feed["id"], equal=rec["tally"]["equal"],
                      sender_seat=feed["seats"][feed["sender"]]["seat"], watchers=len(self.watchers.get(room, ())))
        self.to_watchers(room, frame({"t": "fd-info", "game": feed["game"], "what": "disputed", "why": why,
                                      "record": step * FEED_HASH_STEP}))
        self.to_watchers(room, self.feed_state_frame(room, feed, now))
        if feed["id"]:
            self.feed_dispute_replay(feed["id"])

    def feed_dispute_replay(self, replay_id):
        """The replay library's mark: given by the class using this, when it has a library."""

    def feed_dispute_moved(self, old, new, keep_old):
        """The disputed game's replay is `new`, not `old` (W3)."""

    def feed_proof(self, feed, rec, need, now):
        """None when this seat's hashes prove that the game went on to record `need`, else the rule
        they break. A seat that only claims a high count proves nothing."""
        chain = feed["chain"]
        if not chain or not rec["proofs"]:
            return "it sent no hash" if chain else "the sender's game has no key"
        at = rec["hk"] * FEED_HASH_STEP
        if at < need:
            return "its hash is not far enough past the sender's records"
        if at > rec["have"]:
            return "its hash is past the records it says it has"
        if at > 72 * (now - feed["opened"]) + 600:
            return "faster than a game runs"
        common = [step for step in rec["proofs"] if step in chain["inputs"]]
        if not common:
            return None if feed["next"] < 3 * FEED_HASH_STEP else "no step in common with what was forwarded"
        step = max(common)
        return None if rec["proofs"][step][0] == chain["inputs"][step] else "its hash differs from what was forwarded"

    def feed_store(self, room, feed, data, chars, now):
        if feed["bytes"] + chars > self.feed_cap:
            self.feed_log("feed_over", room=room, game=feed["game"], blocks=feed["blocks"], bytes=feed["bytes"],
                          cap=self.feed_cap, watchers=len(self.watchers.get(room, ())))
            self.feed_server_end(room, feed, "cap", "the game's stored feed is at its cap", now)
            return False
        feed["frames"].append(data)
        feed["bytes"] += chars
        feed["blocks"] += 1
        self.feed_total += chars
        self.to_watchers(room, data)
        return True

    def feed_sender_end(self, room, feed, rec, now, new=False):
        end = rec["end"]
        if end["reason"] in (1, 2, 3) and self.feed_picks(room, feed, now):
            return self.feed_takeover(room, feed, f"the sender's game ended with reason {end['reason']}", now)
        if (end["reason"] in (0, 4) and end["total"] > feed["next"] and rec["v2"] and
                self.feed_hello(room, rec["player"])):
            # The end says more records than the server has (a gap before it): the end is held, not
            # forwarded, and the sender is ordered to send from `next`; its records up to its total
            # then close the game (N4). A sender that does not send them is replaced or the game
            # ends as lost (the tick: "the sender does not send up to its own end").
            if new:
                feed["progress"] = now
            ordered = new or now - feed["order_at"] >= self.feed_times["order_again"]
            self.feed_few(feed, ("end_held", feed["game"], rec["player"]), "feed_end_held", room=room,
                          game=feed["game"], seat=rec["seat"], total=end["total"], reason=end["reason"],
                          next=feed["next"], missing=end["total"] - feed["next"], ordered=ordered,
                          why="the sender's end says more records than the server has: held until they came")
            if ordered:
                feed["order_at"] = now
                self.feed_role(room, feed, rec, "send", feed["next"], "the end is past what the server has: "
                               "send from here")
            return
        if end["reason"] in (0, 4) and end["total"] <= feed["next"] and not feed["end_hold"]:
            # Rule 4: one seat's word could cut a game that goes on. Another seat that plays the same
            # game and has not ended is asked first: its end, or its hashes past this end.
            others = self.feed_end_others(room, feed, rec)
            if others:
                feed["end_hold"] = now
                self.feed_log("feed_end_held", room=room, game=feed["game"], seat=rec["seat"], total=end["total"],
                              reason=end["reason"], next=feed["next"], waits_for=[other["seat"] for other in others],
                              most=self.feed_times["end_hold"], why="the other seat has not ended yet")
                return self.feed_end_tick(room, feed, now)
        self.feed_end_finish(room, feed, None, now)

    def feed_end_others(self, room, feed, rec):
        """The seats that can speak against the sender's end: the same game, connected, not ended."""
        if not feed["chain"] or not rec["v2"]:
            return []
        return [other for other in feed["seats"].values()
                if other is not rec and other["v2"] and not other["conflict"] and not other["retake"] and
                not other["end"] and self.feed_hello(room, other["player"])]

    def feed_end_tick(self, room, feed, now):
        """The sender's end is held: is it true?"""
        rec = feed["seats"][feed["sender"]]
        end, waited = rec["end"], now - feed["end_hold"]
        ended = [other for other in feed["seats"].values()
                 if other is not rec and other["end"] and other["end"]["at"] >= feed["end_hold"]]
        others = self.feed_end_others(room, feed, rec)
        for other in others:
            if other["hk"] * FEED_HASH_STEP < end["total"] + FEED_HASH_STEP:
                continue
            broken = self.feed_proof(feed, other, end["total"] + FEED_HASH_STEP, now)
            if broken:
                self.feed_proof_refused(room, feed, other, broken)
            else:
                self.feed_log("feed_end_false", room=room, game=feed["game"], seat=rec["seat"], total=end["total"],
                              reason=end["reason"], witness=other["seat"], hk=other["hk"], have=other["have"],
                              waited=round(waited, 2), why="another seat's hashes go on past this end")
                picks = [pick for pick in self.feed_picks(room, feed, now) if pick["have"] > end["total"]]
                if picks:
                    feed["end_hold"] = None
                    return self.feed_takeover(room, feed, "the sender ended early", now, picks=picks)
        if ended or not others or waited >= self.feed_times["end_hold"]:
            self.feed_log("feed_end_kept", room=room, game=feed["game"], seat=rec["seat"], total=end["total"],
                          reason=end["reason"], waited=round(waited, 2),
                          others=[[other["seat"], other["end"]["total"], other["end"]["reason"]] for other in ended],
                          why="another seat ended too" if ended else "nobody is left to ask" if not others
                          else "nothing spoke against it in time")
            self.feed_end_finish(room, feed, None, now)

    def feed_end_finish(self, room, feed, why, now):
        """The sender's end goes to the watchers and closes the game."""
        rec = feed["seats"][feed["sender"]]
        end, feed["end_hold"] = rec["end"], None
        feed["blocks"] += 1
        self.to_watchers(room, end["frame"])
        # The total told with the close is what watchers can hold: never more than `next`.
        self.feed_game_closed(room, feed, end["reason"], min(end["total"], feed["next"]),
                              "the sender's end" + (f" ({why})" if why else ""), now, True, end["raw"], said=end["total"])

    def feed_proof_refused(self, room, feed, rec, why):
        self.feed_few(feed, ("proof", feed["game"], rec["player"], why), "feed_proof_refused", room=room,
                      game=feed["game"], seat=rec["seat"], why=why, hk=rec["hk"], have=rec["have"], next=feed["next"])

    # "fs": the hello and the once-a-second note.

    def feed_status(self, room, player, message):
        try:
            self.feed_status_checked(room, player, message)
        except Exception as error:
            self.feed_log("feed_fault", room=room, error=repr(error))

    def feed_status_checked(self, room, player, message):
        now = time.monotonic()
        conn = self.feed_conn(room, player)
        seat = self.feed_seat(room, player)
        if conn is None or seat is None:
            return
        rate = self.feed_rates.get((room, player))
        if not rate or rate["conn"] is not conn:
            rate = self.feed_rates[(room, player)] = {"conn": conn, "at": now, "count": 0, "ignored": 0}
        if now - rate["at"] >= 1:
            rate.update(at=now, count=0)
        rate["count"] += 1
        if rate["count"] > FEED_FS_PER_SECOND:
            rate["ignored"] += 1
            if rate["ignored"] == 1:
                self.feed_log("feed_fs_flood", room=room, seat=seat, limit=FEED_FS_PER_SECOND,
                              why="more fs messages in a second than the limit; the rest are ignored")
            return
        feed = self.feed_of(room, now)
        feed["peopled"] = True
        tag = message.get("u")
        if not (isinstance(tag, str) and FEED_TAG_PATTERN.fullmatch(tag)):
            feed["notes_bad"] += 1
            return
        tag = tag.lower()
        if message.get("hello"):
            wants = message.get("feed")
            if wants not in ("on", "off"):
                feed["notes_bad"] += 1
                return
            compat = message.get("pc")
            compat = compat if type(compat) is int and 0 <= compat < 2 ** 31 else 0
            pref = ("off" if message.get("watch") == "off" or player in self.feed_off_players else
                    "unlisted" if message.get("watch") == "unlisted" else "on")
            self.feed_hellos[(room, player)] = {"conn": conn, "u": tag, "feed": wants, "at": now, "pc": compat}
            self.watch_prefs[(room, player)] = pref
            if pref == "unlisted":
                self.feed_log("watch_unlisted_said" if self.feed_off_counts(room) else "watch_unlisted_ignored",
                              room=room, seat=seat, mode=self.feed_mode(room), tournament=self.feed_tournament(room))
            if feed["offer_told"] is None:
                feed["offer_told"] = self.feed_offer(room)["accept"] or self.feed_hidden(room)
            self.feed_log("feed_hello", room=room, seat=seat, u=tag, feed=wants, watch=pref, pc=compat,
                          accept=self.feed_offer(room)["accept"])
            if pref == "off":
                counts = self.feed_off_counts(room)
                self.feed_log("watch_off_said" if counts else "watch_off_ignored", room=room, seat=seat,
                              mode=self.feed_mode(room), tournament=self.feed_tournament(room))
                if counts and (feed["state"] == "live" or feed["held"] or self.watchers.get(room)):
                    self.feed_close_room(room, feed, "a player does not want this room to be watched", now)
            if not self.feed_offer_changed(room, feed) and self.feed_hidden(room):
                # Its welcome was written before the room was hidden.
                self.feed_tell(conn, {"t": "feed", "feed": self.feed_offer(room)})
            if feed["state"] == "idle":
                self.feed_pick(room, feed, now)
            return
        number, have, role, queued = message.get("n"), message.get("have"), message.get("role"), message.get("q", 0)
        if not (type(number) is int and 0 <= number < 2 ** 31 and type(have) is int and 0 <= have < 2 ** 31 and
                role in FEED_ROLES and type(queued) is int and 0 <= queued < 2 ** 31):
            feed["notes_bad"] += 1
            return
        rec = next((entry for entry in (feed["seats"].get(player), feed["kept"].get(player),
                                        feed["held"].get(player))
                    if entry and entry["ident"] == (tag, number)), None)
        if not rec:
            return
        feed["notes"] += 1
        rec.update(have=have, q=queued, heard=now, noted=now)
        if have > 0 and rec["have_at"] is None:
            rec["have_at"] = now
        was = rec["st"]
        self.feed_note_figures(room, feed, rec, message)
        sender = feed["state"] == "live" and player == feed["sender"] and rec is feed["seats"].get(player)
        if sender:
            feed["heard"] = now
        if role == "off" and not rec["resigned"]:
            rec["resigned"] = True
            self.feed_few(feed, ("resigned", feed["game"], player), "feed_resigned", room=room, game=feed["game"],
                          seat=seat, sender=sender, have=have, next=feed["next"])
            if sender:
                return self.feed_takeover(room, feed, "the sender resigned", now)
        if rec["st"] != was:
            self.feed_few(feed, ("st", feed["game"], player), "feed_seat_state", room=room, game=feed["game"], seat=seat,
                          st=rec["st"], was=was, p=rec["p"], rb=rec["rb"], sender=sender, have=have, next=feed["next"],
                          q=queued)
        if rec is not feed["seats"].get(player):
            if feed["state"] == "idle":
                self.feed_pick(room, feed, now)
            return
        self.feed_check(room, feed, now)
        if feed["end_hold"]:
            self.feed_end_tick(room, feed, now)
        elif sender and rec["st"] == "bad":
            self.feed_struggle(room, feed, rec, now)

    def feed_note_figures(self, room, feed, rec, message):
        """The fields of slice 2 (2.3). Each one alone: one that is missing, of a wrong type or out
        of range is as if it was not sent; the note itself is never refused for it."""
        def number(name, most=2 ** 31):
            value = message.get(name)
            return value if type(value) is int and 0 <= value < most else None

        state = message.get("st")
        rec["st"] = state if isinstance(state, str) and state in FEED_STATES else "ok"
        rec["p"], rec["rb"] = number("p") or 0, number("rb") or 0
        step, inputs, state, holes = number("hk"), message.get("hi"), message.get("hs"), number("hh", 5)
        if not (step and isinstance(inputs, str) and FEED_HASH_PATTERN.fullmatch(inputs)):
            return
        if step < rec["hk"] or step * FEED_HASH_STEP > rec["have"]:
            return self.feed_few(feed, ("hash-bad", feed["game"], rec["player"]), "feed_hash_bad", room=room,
                                 game=feed["game"], seat=rec["seat"], hk=step, had=rec["hk"], have=rec["have"],
                                 why="the step goes back" if step < rec["hk"] else "the step is past its records")
        if step in rec["proofs"] or not rec["v2"]:
            return
        if not rec["proofs"]:
            self.feed_log("feed_witness", room=room, game=feed["game"], seat=rec["seat"], step=step, input=inputs,
                          state=state if isinstance(state, str) else None, holes=holes,
                          same_key=rec["k"] == feed["key"], retake=rec["retake"])
        if not (isinstance(state, str) and FEED_HASH_PATTERN.fullmatch(state)):
            state = None
        rec["hk"] = step
        rec["proofs"][step] = (inputs, state if holes is not None else None, holes or 0)
        # The newest step that was forwarded too always stays: feed_proof needs it however long a stall lasts.
        forwarded = feed["chain"]["inputs"] if feed["chain"] and rec is feed["seats"].get(rec["player"]) else {}
        common = max((step for step in rec["proofs"] if step in forwarded), default=None)
        while len(rec["proofs"]) > max(self.feed_proofs_kept, 2):
            del rec["proofs"][next(step for step in rec["proofs"] if step != common)]

    # Handing over: the sender struggles (2.8 rule 1), or its records stopped (rule 2).

    @staticmethod
    def feed_reaches(feed, rec, now):
        """The seat holds what the server has, as far as a note can tell: notes come once a second
        and records ten times, so a seat in step says less than `next`. It need not hold `next`: it
        sends from next - 30 out of its shadow. One further behind than its note's age is no pick."""
        return (rec["noted"] is not None and
                rec["have"] + FEED_NOTE_LAG + 60 * (now - rec["noted"]) >= feed["next"])

    def feed_struggle(self, room, feed, rec, now):
        """The sender says "bad": a healthy seat that is in step takes over; with none the sender
        is told so and goes on. The feed never ends for this."""
        since = None if feed["taken_at"] is None else now - feed["taken_at"]
        if since is not None and since < self.feed_times["struggle_gap"]:
            return self.feed_few(feed, ("struggle-gap", feed["game"]), "feed_struggle", room=room, game=feed["game"],
                                 seat=rec["seat"], st=rec["st"], p=rec["p"], effect="none yet",
                                 why=f"the last takeover was {since:.1f} s ago")
        picks = [other for other in self.feed_picks(room, feed, now)
                 if FEED_STATES[other["st"]] == 0 and self.feed_reaches(feed, other, now) and
                 now - other["heard"] <= self.feed_times["standby_fresh"] and
                 (not other["end"] or other["end"]["total"] > feed["next"])]
        used = feed["struggles"] >= FEED_STRUGGLES_MAX
        if picks and not used:
            feed["struggles"] += 1
            self.feed_log("feed_struggle", room=room, game=feed["game"], seat=rec["seat"], st=rec["st"], p=rec["p"],
                          rb=rec["rb"], q=rec["q"], picks=[other["seat"] for other in picks], count=feed["struggles"],
                          effect="takeover")
            return self.feed_takeover(room, feed, "the sender struggles", now, picks=picks, pause=True)
        if now < feed["lone_until"]:
            return
        feed["lone_until"] = now + FEED_LONE_SECONDS
        conn = self.feed_conn(room, rec["player"])
        told = conn is not None and self.feed_tell(conn, {"t": "fd-note", "u": rec["ident"][0], "n": rec["ident"][1],
                                                          "lone": FEED_LONE_SECONDS}) is not False
        self.feed_log("feed_lone", room=room, game=feed["game"], seat=rec["seat"], told=told, next=feed["next"],
                      why=f"{FEED_STRUGGLES_MAX} handovers were made in this game" if used
                      else "no other seat is healthy and has the records",
                      others=[{"seat": other["seat"], "st": other["st"], "have": other["have"],
                               "heard_ms": round((now - other["heard"]) * 1000)}
                              for other in feed["seats"].values() if other is not rec])

    def feed_slow(self, feed, now):
        """For `stall` or longer the sender's records came slower than FEED_SLOW_RATE."""
        return now - feed["paced"][0] >= self.feed_times["stall"]

    def feed_stall(self, room, feed, rec, now):
        """No new record for `stall`, or so few that watchers fall behind (feed_slow: one record now
        and then must not keep a sender its place). Only another seat's hashes prove that the game
        goes on without them: a paused or a slow game is nobody's fault, and without proof nothing
        happens, however long it takes."""
        times, idle = self.feed_times, now - feed["progress"]
        stopped = idle >= times["stall"]
        if not stopped:
            idle = now - feed["paced"][0]
            if not any(self.feed_slow_proof(feed, other, now) for other in feed["seats"].values() if other is not rec):
                return      # slow, and so is the game, or it is catching up
        stall = feed["stall"]
        if stall is None:
            stall = feed["stall"] = {"said": None, "proof": None, "wait": None, "spared": False}
        asked, proofs = [], []
        for other in feed["seats"].values():
            if other is rec or not other["v2"] or other["conflict"]:
                continue
            need = (self.feed_slow_need(feed, other) if not stopped else
                    feed["next"] + 120 if feed["next"] else FEED_KEPT_OPENS)
            broken = self.feed_proof(feed, other, need, now)
            asked.append([other["seat"], broken or "proof"])
            if not broken:
                proofs.append(other)
            elif other["hk"] * FEED_HASH_STEP >= need:
                self.feed_proof_refused(room, feed, other, broken)
        if not proofs:
            if stall["said"] is None or now - stall["said"] >= 30:
                stall["said"] = now
                self.feed_log("feed_silent", room=room, game=feed["game"], seat=rec["seat"], idle=round(idle, 1),
                              next=feed["next"], asked=asked, why="no new records and no proof that the game went on")
            return
        if stall["proof"] is None:
            stall["proof"] = now
            self.feed_log("feed_stall_proof", room=room, game=feed["game"], seat=rec["seat"], idle=round(idle, 1),
                          records="none" if stopped else "too few",
                          witness=proofs[0]["seat"], hk=proofs[0]["hk"], have=proofs[0]["have"], next=feed["next"])
        picks = [other for other in self.feed_picks(room, feed, now) if other["have"] > feed["next"]]
        ranks = [FEED_STATES[other["st"]] for other in picks]
        if picks:
            wait = 0 if min(ranks) <= 1 else times["lone_wait"] if 3 in ranks else times["rest_wait"]
            if idle >= wait:
                return self.feed_takeover(room, feed, "the sender's records stopped" if stopped else
                                          "the sender's records come too slowly", now, picks=picks, kind="stalled")
            if stall["wait"] != wait:
                stall["wait"] = wait
                self.feed_log("feed_stall_wait", room=room, game=feed["game"], seat=rec["seat"], idle=round(idle, 1),
                              wait=wait, picks=[[other["seat"], other["st"]] for other in picks],
                              why="every seat that could take over is resting or stopped")
            return
        if idle < times["lone_wait"] or not stopped:
            return
        if rec["noted"] is not None and now - rec["noted"] <= times["standby_fresh"]:
            if not stall["spared"]:
                stall["spared"] = True
                self.feed_log("feed_stall_spared", room=room, game=feed["game"], seat=rec["seat"], idle=round(idle, 1),
                              why="nobody can take over and the sender's notes still arrive")
            return
        if any(not other["resigned"] and other["damaged"] < FEED_DAMAGED_MAX and
               self.feed_seat(room, other["player"]) is not None and self.feed_conn(room, other["player"]) is None
               for other in proofs):
            return      # its socket is away: it may come back and take over
        self.feed_log("feed_stall_lost", room=room, game=feed["game"], seat=rec["seat"], idle=round(idle, 1),
                      next=feed["next"])
        self.feed_server_end(room, feed, "lost", "the sender's records stopped and no seat can take over", now)

    @staticmethod
    def feed_slow_need(feed, rec):
        """How far a slow sender's witness must prove the game: well ahead, or, when the game has
        ended there, only on to records the server does not have."""
        return feed["next"] + (1 if rec["end"] else FEED_BEHIND)

    def feed_slow_proof(self, feed, rec, now):
        return (rec["v2"] and not rec["conflict"] and
                self.feed_proof(feed, rec, self.feed_slow_need(feed, rec), now) is None)

    def feed_kept_tick(self, room, feed, now):
        """Rule 6: a kept HEAD's game replaces the open one only when that one is dead: no record for
        `stall`, or under half a game's speed for twice that."""
        dead = (now - feed["progress"] >= self.feed_times["stall"] or
                now - feed["paced"][0] >= 2 * self.feed_times["stall"])
        for rec in sorted(feed["kept"].values(), key=lambda entry: entry["seat"]):
            if rec["have"] >= FEED_KEPT_OPENS and dead:
                self.feed_log("feed_kept_opens", room=room, game=feed["game"], seat=rec["seat"], key=rec["k"],
                              have=rec["have"], next=feed["next"], idle=round(now - feed["progress"], 1))
                return self.feed_server_end(room, feed, "lost", "its records stopped and another seat plays another "
                                            "game", now)
            if rec["have"] >= FEED_KEPT_TOLD:
                self.feed_once(feed, ("kept-long", feed["game"], rec["player"]), "feed_kept_waits", room=room,
                               game=feed["game"], seat=rec["seat"], key=rec["k"], have=rec["have"], next=feed["next"],
                               why="a seat plays another game than the one that is sent, which goes on")

    # Takeover, the server's own end, a game's close.

    def feed_picks(self, room, feed, now, ended=False):
        """The seats that can go on with the open game or close it, the healthiest first (its state,
        its pauses and rollbacks of this game, then the lowest seat).
        Never: the sender, a seat that resigned, a seat whose own end has reason 1, 2 or 3 (its
        take broke: that end says nothing about the game), a seat whose end is more than
        FEED_END_BELOW records below `next` (watchers hold more of the game than that seat
        recorded), a seat that began its feed anew unless its HEAD bytes are its old ones and its
        count reached `next`.
        A seat whose end (reason 0 or 4) is at or just below `next` needs no socket: its end
        block is here and closes the game. Every other pick has to SEND, so it needs a socket
        that said hello: with its end stored it sends up to its own total, however far that is
        past `next`; with no end it must have been heard of lately.
        ended: only seats whose own game ended (T5)."""
        picks = []
        for player, rec in feed["seats"].items():
            if (player == feed["sender"] or not rec["v2"] or rec["conflict"] or rec["resigned"] or
                    rec["damaged"] >= FEED_DAMAGED_MAX):
                continue
            if rec["retake"] and not (rec["retake"] == "same" and rec["have"] >= feed["next"]):
                continue
            end = rec["end"]
            if end:
                if end["reason"] not in (0, 4) or end["total"] < feed["next"] - FEED_END_BELOW:
                    continue
                if end["total"] <= feed["next"] or self.feed_hello(room, player):
                    picks.append(rec)
            elif (not ended and self.feed_hello(room, player) and
                  now - rec["heard"] <= self.feed_times["standby_fresh"]):
                picks.append(rec)
        return sorted(picks, key=lambda rec: (FEED_STATES[rec["st"]], rec["p"], rec["rb"], rec["seat"]))

    def feed_takeover(self, room, feed, why, now, ended=False, picks=None, kind="changed", pause=False):
        """kind: what watchers are told of the reason ("left", "stalled", "changed"): not whose PC
        or line is bad. pause: the old sender said it struggles and is to rest."""
        old = feed["seats"][feed["sender"]]
        if picks is None:
            picks = self.feed_picks(room, feed, now, ended)
        figures = {"room": room, "game": feed["game"], "from_seat": old["seat"], "why": why, "next": feed["next"],
                   "heard_ms": round((now - feed["heard"]) * 1000), "progress_ms": round((now - feed["progress"]) * 1000),
                   "seats": len(feed["seats"])}
        if not picks:
            self.feed_log("feed_takeover", **figures, to_seat=None, effect="no seat can take over: the game ends",
                          others=[{"seat": rec["seat"], "have": rec["have"], "resigned": rec["resigned"],
                                   "retake": rec["retake"], "heard_ms": round((now - rec["heard"]) * 1000),
                                   "end": [rec["end"]["total"], rec["end"]["reason"]] if rec["end"] else None}
                                  for player, rec in feed["seats"].items() if player != feed["sender"]])
            return self.feed_server_end(room, feed, "lost", why + "; no seat can take over", now)
        pick = picks[0]
        end = pick["end"]
        start = max(feed["next"] - FEED_OVERLAP, 0)
        feed["takeovers"] += 1
        self.feed_log("feed_takeover", **figures, to_seat=pick["seat"], start=start, have=pick["have"],
                      pick_heard_ms=round((now - pick["heard"]) * 1000),
                      pick_end=[end["total"], end["reason"]] if end else None, retake=pick["retake"],
                      pick_st=pick["st"], told=kind)
        if old["v2"] and self.feed_conn(room, old["player"]) is not None:
            self.feed_role(room, feed, old, "standby", feed["next"], "another seat sends now: " + why, pause)
        self.to_watchers(room, frame({"t": "fd-info", "game": feed["game"], "what": "sender", "seat": pick["seat"],
                                      "from": start, "why": kind}))
        if feed["next"]:
            feed["gap_most"] = max(feed["gap_most"], now - feed["progress"])
        feed.update(sender=pick["player"], heard=now, progress=now, gone_since=None, order_at=now, taken_at=now,
                    stall=None, end_hold=None, lone_until=0.0, paced=(now, feed["next"]))
        pick["heard"] = now
        if end and end["total"] <= feed["next"]:
            # Its game ended where the watchers are (at most FEED_END_BELOW records before): its end closes the game.
            feed["blocks"] += 1
            self.to_watchers(room, end["frame"])
            return self.feed_game_closed(room, feed, end["reason"], end["total"], "a standby's end", now, True,
                                         end["raw"])
        # A pick with a socket sends from next - 30 up to its own end, however far that is: the
        # tick replaces it (or ends the game) when it does not ("does not send up to its own end").
        self.feed_role(room, feed, pick, "send", start, why)

    def feed_server_end(self, room, feed, why, detail, now):
        """W6: the server ends the open game itself; every v2 seat is told to stop."""
        self.to_watchers(room, frame({"t": "fd-end", "why": why, "game": feed["game"], "total": feed["next"]}))
        self.feed_log("feed_server_end", room=room, game=feed["game"], why=why, detail=detail, next=feed["next"],
                      watchers=len(self.watchers.get(room, ())))
        for rec in list(feed["seats"].values()):
            if rec["v2"]:
                self.feed_role(room, feed, rec, "off", 0, "the server ended this game: " + detail)
        self.feed_game_closed(room, feed, FEED_LOST, feed["next"], why, now, False, None, rekeep=why != "closed")

    def feed_game_closed(self, room, feed, reason, total, by, now, over, end_raw, said=None, rekeep=True):
        """said: the total the end block itself says, when that is more than `total`. rekeep: the
        HEADs kept during this game are looked at again (not when the room itself closes)."""
        self.feed_check(room, feed, now)
        last = {"game": feed["game"], "reason": reason, "total": total, "id": feed["id"], "link": feed["link"],
                "disputed": feed["disputed"]}
        self.feed_check_total(room, feed, now)
        if over:
            self.to_watchers(room, frame({"t": "fd-over", **last}))
        self.feed_total -= feed["bytes"]
        sender = feed["seats"].get(feed["sender"])
        self.feed_log("feed_game_closed", room=room, game=feed["game"], by=by, reason=reason, total=total,
                      said=total if said is None else said, kept=len(feed["kept"]),
                      next=feed["next"], id=feed["id"], seconds=round(now - feed["opened"], 1),
                      blocks=feed["blocks"], bytes=feed["bytes"], takeovers=feed["takeovers"],
                      repeats=feed["repeats"], gaps=feed["gaps"], straddles=feed["straddles"],
                      unasked=feed["unasked"], notes=feed["notes"], sender_seat=sender["seat"] if sender else None,
                      seats=[{"seat": rec["seat"], "v2": rec["v2"], "have": rec["have"], "role": rec["role"],
                              "end": [rec["end"]["total"], rec["end"]["reason"]] if rec["end"] else None,
                              "conflict": rec["conflict"], "resigned": rec["resigned"], "retake": rec["retake"]}
                             for rec in sorted(feed["seats"].values(), key=lambda rec: rec["seat"])],
                      total_bytes=self.feed_total, watchers=len(self.watchers.get(room, ())))
        kept = feed["kept"]
        feed.update(state="idle", last=last, last_stored=feed["live_stored"], last_head_raw=feed["head_raw"],
                    last_end_raw=end_raw, closed_at=now, since=now, frames=[], bytes=0, notes=0,
                    done={player: rec["ident"] for player, rec in feed["seats"].items() if rec["v2"]},
                    seats={}, sender=None, held={}, kept={}, gone_since=None, dropped=0, chain=None, disputed=False,
                    end_hold=None, stall=None, last_pending=feed["prev_pending"])
        self.to_watchers(room, self.feed_state_frame(room, feed, now))
        if rekeep and kept:
            self.feed_kept_now(room, feed, kept, now)

    def feed_check_total(self, room, feed, now):
        """At every close: what was compared, and the health figures the next pick reads."""
        rows = []
        for rec in sorted(feed["seats"].values(), key=lambda entry: entry["seat"]):
            if not rec["v2"]:
                continue
            if rec["noted"] is not None:
                feed["health"][rec["player"]] = (rec["p"], rec["rb"])
            if len(rec["wrong"]) == 1:
                step, kind = next(iter(rec["wrong"].items()))
                self.feed_log("feed_mismatch_one", room=room, game=feed["game"], seat=rec["seat"], step=step, kind=kind,
                              why="one step alone differs: not disputed")
            rows.append({"seat": rec["seat"], **rec["tally"], "hk": rec["hk"]})
        chain = feed["chain"]
        self.feed_log("feed_check_total", room=room, game=feed["game"], steps=chain["step"] if chain else None,
                      states=len(chain["states"]) if chain else None,
                      compared=sum(row["compared"] for row in rows), equal=sum(row["equal"] for row in rows),
                      different=sum(row["different"] for row in rows),
                      state_compared=sum(row["state_compared"] for row in rows),
                      skipped=sum(row["state_skipped"] for row in rows),
                      witnesses=sum(1 for row in rows if row["compared"]), disputed=feed["disputed"],
                      why=feed["dispute_why"], seats=rows)
        self.feed_log("feed_health_kept", room=room, game=feed["game"],
                      seats=[{"seat": rec["seat"], "p": rec["p"], "rb": rec["rb"], "st": rec["st"]}
                             for rec in feed["seats"].values() if rec["noted"] is not None])
        self.feed_log("feed_progress", room=room, game=feed["game"], next=feed["next"],
                      longest_gap=round(feed["gap_most"], 2), struggles=feed["struggles"], takeovers=feed["takeovers"])

    def feed_replay_stored(self, room, stored=None, early=None):
        """A replay of the room was stored and the room holds a new id for its next game. When
        that was the game BEFORE the open one (its upload came late), the open game was opened
        under the id that upload used: it gets the new one and watchers are told again (W3).
        early: the records of a first version (a game decided at game set), else None. That one is
        stored while its own feed is still live. The feed is then about as long; a late first
        version of the game before comes when the open one has hardly begun."""
        try:
            feed = self.feeds.get(room)
            if not feed:
                return
            note = self.feed_replay_note(room) or {}
            if feed["state"] != "live":
                last = feed["last"]
                if (feed["last_pending"] and last and last["disputed"] and note.get("id") and
                        stored == last["id"] != note["id"]):
                    # The game before the disputed one was stored under the id both were told.
                    self.feed_dispute_moved(last["id"], note["id"], False)
                feed.update(last_stored=True, last_pending=False)
            elif stored is not None and stored != feed["id"]:
                pass
            elif stored is not None and early is not None and feed["next"] + FEED_EARLY_BEHIND >= early:
                feed.update(live_stored=True, prev_pending=False)
            elif feed["prev_pending"] and note.get("id") and note["id"] != feed["id"]:
                old = feed["id"]
                feed.update(id=note["id"], link=note.get("link", ""), prev_pending=False)
                self.to_watchers(room, frame(self.feed_game_message(feed)))
                if feed["disputed"]:
                    self.feed_dispute_moved(old, feed["id"], bool(feed["last"] and feed["last"]["disputed"]))
                self.feed_log("feed_id_moved", room=room, game=feed["game"], old=old, id=feed["id"],
                              why="the game before this one was stored after this one began",
                              watchers=len(self.watchers.get(room, ())))
            else:
                feed["live_stored"] = True
        except Exception as error:
            self.feed_log("feed_fault", room=room, error=repr(error))

    # The tick (T1 to T6), and what a socket's coming and going starts at once.

    def feed_tick_loop(self):
        while not self.feed_stop.wait(self.feed_times["tick"]):
            self.feed_tick()

    def feed_tick(self):
        try:
            with self.lock:
                now = time.monotonic()
                alive = self.feed_alive_rooms()
                for room in list(self.feeds):
                    try:
                        self.feed_tick_room(room, now, room in alive)
                    except Exception as error:
                        self.feed_log("feed_tick_fault", room=room, error=repr(error))
                self.watch_tick(now)
                self.feed_extra_tick(now)
        except Exception as error:
            self.feed_log("feed_tick_fault", room=None, error=repr(error))

    def feed_room_changed(self, room, player=None):
        """A room socket opened or closed, or a member left: under the lock, at once."""
        try:
            for table in (self.feed_hellos, self.feed_rates):
                entry = table.get((room, player))
                if entry and entry["conn"] is not self.feed_conn(room, player):
                    del table[(room, player)]
            now = time.monotonic()
            if self.feed_conn(room, player) is not None:
                self.feed_joined[room] = now
                self.feed_entered.add((room, player))
            hidden = self.feed_hidden(room)
            if self.feed_seat(room, player) is None and not (
                    self.watch_prefs.get((room, player)) in ("off", "unlisted") and self.feed_off_counts(room)):
                self.watch_prefs.pop((room, player), None)      # it left; only an "off" or an "unlisted" stays
                                                                # with the room
            if hidden and not self.feed_hidden(room) and room in self.feeds:
                self.feed_offer_changed(room, self.feeds[room])
            if room in self.feeds:
                if self.feed_conn(room, player) is not None:
                    self.feeds[room]["peopled"] = True
                self.feed_tick_room(room, now, room in self.feed_alive_rooms())
        except Exception as error:
            self.feed_log("feed_tick_fault", room=room, error=repr(error))

    def feed_reopen(self, room, feed, now, why):
        feed.update(state="idle", since=now, empty_since=None)
        self.feed_log("feed_room_back", room=room, why=why)

    def feed_tick_room(self, room, now, alive):
        feed = self.feeds.get(room)
        if not feed:
            return
        times = self.feed_times
        # A player whose game crashed stays a member (the seat waits for a reconnect), so members alone
        # do not make a room peopled for its watchers: a socket does.
        connected = any(self.feed_conn(room, player) is not None for player in self.feed_members(room))
        if feed["state"] == "closed":
            if connected:
                self.feed_reopen(room, feed, now, "a player is in the room again")
            return
        self.feed_offer_changed(room, feed)
        if feed["state"] == "idle" and feed["held"]:
            self.feed_pick(room, feed, now)     # T1
        if feed["state"] == "live":
            sender = feed["sender"]
            rec = feed["seats"][sender]
            if feed["end_hold"]:
                self.feed_end_tick(room, feed, now)
            elif self.feed_conn(room, sender) is None:
                # T2
                if self.feed_seat(room, sender) is None:
                    self.feed_log("feed_sender_gone", room=room, game=feed["game"], seat=rec["seat"], left=True,
                                  next=feed["next"])
                    self.feed_takeover(room, feed, "the sender left", now, kind="left")
                else:
                    if feed["gone_since"] is None:
                        feed["gone_since"] = now
                        self.feed_log("feed_sender_gone", room=room, game=feed["game"], seat=rec["seat"],
                                      left=False, next=feed["next"], wait=times["away"])
                    if self.feed_picks(room, feed, now):
                        self.feed_takeover(room, feed, "the sender's socket closed", now, kind="left")
                    elif now - feed["gone_since"] >= times["away"]:
                        self.feed_server_end(room, feed, "lost", "the sender's socket closed and it did not "
                                             "come back; no seat can take over", now)
            else:
                if feed["gone_since"] is not None:
                    self.feed_log("feed_sender_back", room=room, game=feed["game"], seat=rec["seat"],
                                  after=round(now - feed["gone_since"], 1), next=feed["next"])
                    feed["gone_since"] = None
                    feed["heard"] = now
                if not rec["v2"] and now - feed["heard"] >= times["quiet_legacy"]:
                    # T3 for a 1.2.0 sender, which nothing can be checked against.
                    self.feed_takeover(room, feed, "the sender is quiet", now, kind="stalled")
                elif rec["end"] is not None and now - feed["progress"] >= times["quiet"]:
                    # A seat that took over with its end stored and does not send up to it.
                    self.feed_takeover(room, feed, "the sender does not send up to its own end", now, kind="stalled")
                elif (rec["end"] is None and now - feed["progress"] >= times["end_wait"] and
                      rec["have"] <= feed["next"] and rec["q"] == 0):
                    # T5: the game ended on another seat and the sender shows no progress AND says
                    # itself that it holds nothing more (a sender that holds records back, or whose
                    # socket is behind, says have > next or q > 0 in its notes and is left alone).
                    # Only an end feed_picks takes counts: reason 0 or 4, not below what watchers hold.
                    if any(now - other["end"]["at"] >= times["end_wait"]
                           for other in self.feed_picks(room, feed, now, ended=True)):
                        self.feed_takeover(room, feed, "the game ended on another seat", now, ended=True)
                if (feed["state"] == "live" and feed["sender"] == sender and rec["v2"] and rec["end"] is None and
                        (now - feed["progress"] >= times["stall"] or self.feed_slow(feed, now))):
                    self.feed_stall(room, feed, rec, now)       # T3
            if feed["state"] == "live" and feed["kept"] and not feed["end_hold"]:
                self.feed_kept_tick(room, feed, now)
        # T6: the room emptied. With only lost players' seats left it closes after the longer wait.
        if connected:
            feed["empty_since"] = None
            feed["peopled"] = True
        elif feed["peopled"] and feed["state"] == "idle":
            if feed["empty_since"] is None:
                feed["empty_since"] = now
            elif now - feed["empty_since"] >= times["gone" if alive else "linger"]:
                self.feed_log("feed_room_empty", room=room, game=feed["game"], seconds=round(now - feed["empty_since"], 1),
                              held_seats=len(self.feed_members(room)), watchers=len(self.watchers.get(room, ())))
                self.feed_close_room(room, feed, "every player left the room", now)

    def feed_close_room(self, room, feed, why, now):
        """W1 closed, then the end as before v2; the room's watchers are let go once they have it."""
        if feed["state"] == "live":
            self.feed_server_end(room, feed, "closed", why, now)
        feed.update(state="closed", since=now, held={}, kept={})
        self.to_watchers(room, self.feed_state_frame(room, feed, now))
        self.to_watchers(room, frame({"t": "fd-end", "why": "closed", "game": feed["game"],
                                      "total": feed["last"]["total"] if feed["last"] else 0}))
        for watcher in list(self.watchers.get(room, ())):
            self.remove_watcher(room, watcher, why, drain=True)

    def feed_closed(self, room):
        feed = self.feeds.get(room)
        return bool(feed and feed["state"] == "closed")

    def feed_forget(self, room):
        """The room is removed: its feed state goes."""
        feed = self.feeds.pop(room, None)
        if feed:
            self.feed_total -= feed["bytes"]
        for table in (self.feed_hellos, self.feed_rates, self.watch_prefs):
            for key in [key for key in table if key[0] == room]:
                del table[key]
        self.feed_joined.pop(room, None)
        self.feed_entered = {key for key in self.feed_entered if key[0] != room}
        self.feed_shown.discard(room)
        self.watch_listed.discard(room)
        self.watch_ids.pop(self.watch_names.pop(room, None), None)
        for replay_id in [replay_id for replay_id, held_by in self.live_replays.items() if held_by == room]:
            del self.live_replays[replay_id]
        self.feed_ignored = {key for key in self.feed_ignored if key[0] != room}
        return feed

    def to_watchers(self, room, data, clear=False):
        for watcher in list(self.watchers.get(room, ())):
            try:
                kept = watcher.push(data, clear)
            except Exception:
                kept = False
            if not kept:
                self.remove_watcher(room, watcher, f"too slow: {watcher.pending_bytes} bytes unsent")

    def attach_watcher(self, room, watcher):
        """W1 first; a live game's id and its stored blocks; the "replay" note. One locked step
        with the registration: a live block can only come after. False: watcher.refused says why."""
        with self.lock:
            now = time.monotonic()
            feed = self.feed_of(room, now) if self.feed_room_known(room) else None
            watcher.refused = ("gone" if not feed or feed["state"] == "closed" or not self.watch_allowed(room)
                               else self.watch_full(watcher.address))
            if watcher.refused:
                return False
            self.watchers.setdefault(room, []).append(watcher)
            watcher.push(self.feed_state_frame(room, feed, now))
            live = feed["state"] == "live"
            if live:
                watcher.push(frame(self.feed_game_message(feed)))
                for data in feed["frames"]:
                    watcher.push(data)
            note = self.feed_replay_note(room)
            if note:
                watcher.push(frame({"t": "replay", **note}))
            total = self.watch_total()
            self.watch_hour["most"] = max(self.watch_hour["most"], total)
            self.feed_log("watcher_attached", room=room, state=feed["state"], game=feed["game"],
                          backlog=len(feed["frames"]) if live else 0, backlog_bytes=feed["bytes"] if live else 0,
                          last=feed["last"]["game"] if feed["last"] else None, watchers=len(self.watchers[room]),
                          total=total, limit=self.watchers_max)
            if self.watchers_max and total >= 0.8 * self.watchers_max and (
                    self.watch_high_at is None or now - self.watch_high_at >= 3600):
                self.watch_high_at = now
                self.feed_log("watchers_high", total=total, limit=self.watchers_max)
            return True

    # Watching: the limits (2.13), the public ids and the list (2.11, 2.12). All under the lock.

    def watch_total(self):
        return sum(len(group) for group in self.watchers.values())

    def watch_full(self, address):
        """None, "full" (the server's limit) or "address" (this address's)."""
        total = self.watch_total()
        if self.watchers_max and total >= self.watchers_max:
            log_limited("watchers_full", total=total, limit=self.watchers_max)
            return "full"
        if address is not None:
            mine = sum(1 for group in self.watchers.values() for watcher in group if watcher.address == address)
            if mine >= WATCHERS_PER_ADDRESS:
                log_limited("watchers_address_full", watchers=mine, limit=WATCHERS_PER_ADDRESS, total=total)
                return "address"
        return None

    def watch_allowed(self, room):
        """Whether the room may be watched at all, by its id or by its code."""
        return self.feed_room_known(room) and self.feed_open_to(room) and not self.feed_closed(room)

    def watch_name(self, room):
        """The room's public id: random, its own, forgotten with the room."""
        name = self.watch_names.get(room)
        while name is None:
            drawn = "".join(secrets.choice(REPLAY_ID_ALPHABET) for _ in range(WATCH_ID_LENGTH))
            if drawn not in self.watch_ids:
                name = self.watch_names[room] = drawn
                self.watch_ids[drawn] = room
                self.feed_log("watch_id_made", room=room, id=drawn)
        return name

    def watch_room(self, name):
        """The room of a public id that may be watched now, or None."""
        room = self.watch_ids.get(name) if isinstance(name, str) else None
        return room if room is not None and self.watch_listable(room, time.monotonic()) else None

    def live_of(self, replay_id):
        """GET /v1/live: the public id of the room that held this replay id for one of its games, when
        the room may be watched now, else None. A player's launcher knows its game's replay id and
        nothing else of the room that may be passed on; the public id is what the list shows anyway."""
        room = self.live_replays.get(replay_id) if isinstance(replay_id, str) else None
        if room is None or not self.watch_listable(room, time.monotonic()):
            return None
        return self.watch_name(room)

    def watch_listable(self, room, now):
        if not self.feed_accept or not self.watch_allowed(room) or not self.feed_ready(room, now):
            return False
        if self.feed_unlisted(room):
            return False            # "Disallow Spectators": watchable by its code, never listed, no public id
        return any(self.feed_wanted(room, player) for player in self.feed_members(room))

    @staticmethod
    def watch_fighters(info, ports, count):
        """The character number of each of `count` seats, in the seats' order, from feed_head_info's
        answer, or None when that is not known. ports: each seat's port. None (a With Friends
        launcher that does not say its host's port): not known, as fd-state sends no ports then. The
        header's ports in rising order would be a guess, wrong whenever the host is not on port 1."""
        if not info or count < 1 or ports is None or len(ports) != count:
            return None
        return [info["ports"].get(port, -1) for port in ports]

    def watch_more(self, room, feed, players):
        """The fields of a list row that came after 1.2.0's: whole numbers only, each left out when it
        is not known. A list that does not have them is as good as before, so nothing here may fail
        the list. feed: the room's open game, or None between games.
        "fighters" (a character number or -1 for each of "players", in their order) and "stage": of
        the open game's HEAD; "score" (the games each of the two "players" won) and "best_of": of a
        ranked set. The row's "seconds" is the open game's length already: there is no clock field."""
        more = {}
        try:
            info = feed_head_info(feed["head_raw"]) if feed else None
            if info:
                more["stage"] = info["stage"]
                # The header's characters belong to who was seated at the HEAD, on the ports they had
                # then. The row names who is seated now: somebody who sat down or took a seat during
                # the game gets -1 (no character), the ones who play keep theirs. Names that repeat
                # cannot be told apart: no fighters then, unless nobody moved.
                seated = feed.get("seated")
                began = list(seated[0]) if seated else []
                fighters = self.watch_fighters(info, seated[1], len(began)) if seated else None
                if fighters is not None:
                    if began == players:
                        more["fighters"] = fighters
                    elif len(set(began)) == len(began) and len(set(players)) == len(players):
                        was = dict(zip(began, fighters))
                        more["fighters"] = [was.get(name, -1) for name in players]
            wins = self.feed_set_score(room)
            if wins is not None and len(wins) == len(players) == 2:
                more["score"] = [min(max(int(won), 0), 9) for won in wins]
                more["best_of"] = 2 * SET_WINS - 1
        except Exception as error:
            log_limited("watch_more_fault", room=room, error=repr(error))
            return {}
        return more

    def watch_list(self, now):
        """The reply of GET /v1/watch, made at most once a second. No room code, ticket, account,
        replay id or link is in it."""
        if self.watch_cache and 0 <= now - self.watch_cache[0] < 1.0:
            return self.watch_cache[1]
        started = time.perf_counter()
        rows, listed, hidden = [], set(), 0
        for room in {room for room, _ in self.feed_hellos}:
            if not self.watch_listable(room, now):
                hidden += 1
                continue
            listed.add(room)
            feed = self.feeds.get(room)
            live = bool(feed and feed["state"] == "live")
            began = (feed["opened"] if live else feed["since"]) if feed else self.feed_joined.get(room, now)
            mode = self.feed_mode(room)
            players = self.feed_players(room)
            rows.append((not live, now - began, {
                "id": self.watch_name(room), "mode": mode if mode in QUEUE_MODES else "friends",
                "tournament": bool(self.feed_tournament(room)), "players": players,
                "state": "live" if live else "between", "game": feed["game"] if feed else 0,
                "seconds": int(now - began), "watchers": len(self.watchers.get(room, ())),
                "compat": self.feed_compat_now(room, feed), "disputed": bool(live and feed["disputed"]),
                **self.watch_more(room, feed if live else None, players)}))
        rows.sort(key=lambda row: row[:2])
        total = self.watch_total()
        reply = {"v": 1, "full": bool(self.watchers_max and total >= self.watchers_max), "watching": total,
                 "limit": self.watchers_max, "games": [row[2] for row in rows[:WATCH_LIST_ROWS]]}
        if len(rows) > WATCH_LIST_ROWS:
            reply["more"] = True
        for room in listed - self.watch_listed:
            self.feed_log("watch_listed", room=room, id=self.watch_names[room], mode=self.feed_mode(room))
        for room in self.watch_listed - listed:
            self.feed_log("watch_hidden", room=room, why="a player does not want it to be watched"
                          if self.feed_hidden(room) else "a player does not want it in the list"
                          if self.feed_unlisted(room) else "closed, or no connected seat feeds it")
        self.watch_listed = listed
        self.watch_cache = (now, reply)
        log_limited("watch_list", rows=len(rows), hidden=hidden, watching=total,
                    ms=round((time.perf_counter() - started) * 1000, 2))
        return reply

    def watch_asked(self, address, now):
        """Counts one request for the list. False: this address asked too often."""
        for key in [key for key, times in self.watch_asks.items() if now - times[-1] >= 60]:
            del self.watch_asks[key]
        times = self.watch_asks.setdefault(address, collections.deque())
        while times and now - times[0] >= 60:
            times.popleft()
        if len(times) >= WATCH_LISTS_PER_MINUTE:
            return False
        times.append(now)
        return True

    def watch_counted(self, watcher):
        """A watcher went: its sends go into the hour's figures."""
        hour = self.watch_hour
        hour["sends"] += watcher.sends
        hour["blocks"] += watcher.sent
        hour["bytes"] += watcher.sent_bytes

    def watch_tick(self, now):
        hour = self.watch_hour
        if now - hour["at"] < 3600:
            return
        there = [watcher for group in self.watchers.values() for watcher in group]
        sends = hour["sends"] + sum(watcher.sends for watcher in there)
        blocks = hour["blocks"] + sum(watcher.sent for watcher in there)
        if hour["most"] or sends:
            self.feed_log("watchers_most", most=hour["most"], now=len(there), limit=self.watchers_max,
                          bytes=hour["bytes"] + sum(watcher.sent_bytes for watcher in there),
                          process_cpu_seconds=round(time.process_time(), 1))
            self.feed_log("watch_send", sends=sends, blocks=blocks, mean_batch=round(blocks / sends, 2) if sends else None)
        # What the watchers still here sent so far is taken off again when they are counted next.
        self.watch_hour = {"at": now, "most": len(there), "sends": -sum(watcher.sends for watcher in there),
                           "blocks": -sum(watcher.sent for watcher in there),
                           "bytes": -sum(watcher.sent_bytes for watcher in there)}


def watch_address(handler):
    """What the limit of watchers and of With Friends rooms per address counts by, or None: a
    request of this machine itself (no proxy header) is not limited."""
    address = replay_address(handler)
    if address in ("127.0.0.1", "::1") and not handler.headers.get("X-Forwarded-For"):
        if not WATCH_LOOPBACK_SAID:
            WATCH_LOOPBACK_SAID.append(True)
            log("watch_loopback", why="a loopback address without X-Forwarded-For is not limited; behind a proxy "
                "that does not write the header the limit per address does nothing")
        return None
    return replay_address_key(address)


WATCH_LOOPBACK_SAID = []


class Rooms(FeedRooms):
    def __init__(self, ladder):
        self.ladder = ladder
        self.lock = threading.RLock()
        self.feed_setup()
        self.matches = {}
        self.tickets = {}
        self.members = {}
        self.sockets = {}
        self.away = set()
        self.captures = {}
        self.touched = {}
        self.leave_wait = LEAVE_REPORT_WAIT
        self.watch_tokens = {}
        self.replays = None         # the server's ReplayLibrary, or None: rooms run without one
        self.replay_site = ""       # the start of a replay's link when the library was given no origin
        # The upload grace: a room that closed is remembered here for replay_grace_seconds, with
        # its tickets, so that its players' replay PUTs (the game that was cut short when the
        # room went, mostly) are still taken. For replay_owner only: no socket, no ticket and no
        # roster is given from it. In memory: a server restart loses it, and those late uploads
        # then answer 403 (accepted: the file stays on the player's PC).
        self.replay_grace_seconds = REPLAY_GRACE_SECONDS
        self.friends = {}           # room -> a With Friends room registered by its host's launcher (friends_open)
        self.seat_name = None       # Server.seat_name(name, host account) when the server has accounts
        self.friends_lost_seconds = FRIENDS_LOST_SECONDS
        self.friends_asks = {}      # address -> the times it registered rooms in the last minute
        self.grace = collections.OrderedDict()  # room -> {"until", "closed", "match", "tickets": {token: player}}
        self.grace_tickets = {}                 # token -> room

    def replay_grace_open(self, room, match):
        """Under the lock, as a room closes: True when the room is remembered for late replay
        uploads (its reserved replay id is then kept until replay_grace_sweep ends the record).
        Not for a room no player ever entered: no game was played in it."""
        if self.replay_grace_seconds <= 0 or not match or not match.get("joined") or not self.replays:
            return False
        # A With Friends room's seat tickets, those of players who left too.
        tickets = {token: owner[3] for token, owner in self.tickets.items()
                   if owner[0] == room and len(owner) == 4}
        for player in match["players"]:
            # Each player's newest tickets: the one its game holds is among them.
            mine = [token for token, owner in self.tickets.items() if owner == (room, player)]
            tickets.update((token, player) for token in mine[-REPLAY_GRACE_TICKETS:])
        if not tickets:
            return False
        self.replay_grace_drop(room, release=False)
        while len(self.grace) >= REPLAY_GRACE_ROOMS_MAX:
            self.replay_grace_drop(next(iter(self.grace)), why="too many closed rooms are remembered")
        now = time.monotonic()
        current = match.get("set")
        self.grace[room] = {"until": now + self.replay_grace_seconds, "closed": now, "tickets": tickets,
                            "match": {"players": dict(match["players"]), "slots": dict(match["slots"]),
                                      "mode": match["mode"], "ladder": dict(match["ladder"]),
                                      "link_only": bool(match.get("link_only")),
                                      "friends_by": match.get("friends_by"),
                                      "set": {"id": current["id"]} if current else None}}
        for token in tickets:
            self.grace_tickets[token] = room
        log("replay_grace_open", room=room, seconds=self.replay_grace_seconds, tickets=len(tickets),
            reserved=self.replays.reservation(room), remembered=len(self.grace))
        return True

    def replay_grace_drop(self, room, release=True, why="the room's upload grace ended"):
        """Under the lock: the closed room is forgotten; the replay id it still held for a game
        that was never uploaded is free again (unless a new room has the code by now)."""
        record = self.grace.pop(room, None)
        if not record:
            return
        for token in record["tickets"]:
            if self.grace_tickets.get(token) == room:
                del self.grace_tickets[token]
        if release and room not in self.matches:
            self.replay_release(room, why)
        log("replay_grace_closed", room=room, why=why, after=round(time.monotonic() - record["closed"], 1),
            remembered=len(self.grace))

    def replay_grace_sweep(self):
        now = time.monotonic()
        with self.lock:
            for room in [room for room, record in self.grace.items() if now >= record["until"]]:
                self.replay_grace_drop(room)

    def replay_reserve(self, room, why):
        """Under the lock: the room's reserved replay id for its next game (made when it has
        none), or None. Never raises and never waits: reserve_id works in memory only (no library
        lock, no database, no replay volume), so rooms run whatever the library does."""
        library = self.replays
        if not library:
            return None
        try:
            replay_id = library.reserve_id(room, why, bool(self.matches.get(room, {}).get("link_only")))
            if replay_id:
                self.live_replays[replay_id] = room
            return replay_id
        except Exception as error:
            log_limited("replay_reserve_fault", room=room, why=why, error=repr(error))
            return None

    def replay_release(self, room, why):
        library = self.replays
        if not library:
            return
        try:
            library.release_id(room, why)
        except Exception as error:
            log_limited("replay_reserve_fault", room=room, why=why, error=repr(error))

    def replay_note(self, room):
        """{"id", "link"} of the room's next game, or None."""
        library = self.replays
        try:
            replay_id = library.reservation(room) if library else None
        except Exception:
            replay_id = None
        if not replay_id:
            return None
        return {"id": replay_id, "link": (library.origin or self.replay_site) + "/replay/" + replay_id}

    def replay_announce(self, owner, origin):
        """After a game's replay was stored under the room's reserved id: the room reserves the
        id of its next game and its players and watchers are told ({"t":"replay","id","link"})."""
        room = owner["room"]
        try:
            with self.lock:
                if room not in self.matches:
                    return
                if origin:
                    self.replay_site = origin
                self.replay_reserve(room, "the room's game before was stored")
                note = self.replay_note(room)
                if not note:
                    log("replay_id_not_announced", room=room, why="the room has no reserved id for its next game")
                    return
                message = {"t": "replay", **note}
                self.send_all(room, message)
                bridge = self.friends.get(room)
                if bridge:
                    # Once for the room, not once a seat (BridgeSeat drops it).
                    bridge["uploads"] += 1
                    told = bool(bridge["conn"] and bridge["conn"].send(message))
                    log("friends_replay_told", room=room, told=told, uploads=bridge["uploads"])
                self.to_watchers(room, frame(message))
                self.feed_replay_stored(room, owner.get("stored"), owner.get("early"))
                log("replay_id_announced", room=room, id=note["id"], link=note["link"],
                    players=sum(1 for code, _ in self.sockets if code == room),
                    watchers=len(self.watchers.get(room, ())), why="the room's game before was stored")
        except Exception as error:
            log("replay_announce_fault", room=room, error=repr(error))

    def replay_colours(self, owner, game, info):
        """A ranked game's replay was stored: the costume each player wore, for the ladder's "Most Used". The two
        players are the file's two ports in their order, as in the game report's "c" (seat 0, seat 1); the names in
        a file are nicknames and are not looked at."""
        try:
            ports = info["ports"]
            if owner["mode"] != "ranked" or len(ports) != 2 or any(port["cpu"] for port in ports):
                return
            by_seat = {member["slot"]: member["account"] for member in owner["members"]}
            players = {by_seat[seat]: (port["character"], port["colour"]) for seat, port in enumerate(ports)
                       if by_seat.get(seat) is not None and used_fighter(port["character"]) is not None}
            self.ladder.note_colours(owner["match"], game, players)
        except Exception as error:
            log_limited("ladder_used_fault", what="a replay's players", error=repr(error), effect="the replay is stored")

    def replay_to_watcher(self, room, watcher):
        note = self.replay_note(room)
        if note:
            watcher.push(frame({"t": "replay", **note}))

    # What FeedRooms asks of this class.

    def feed_seat(self, room, player):
        return self.members.get((room, player))

    def feed_conn(self, room, player):
        return self.sockets.get((room, player))

    def feed_tell(self, connection, payload):
        return connection.send(payload)

    def feed_members(self, room):
        return {player: seat for (code, player), seat in self.members.items() if code == room}

    def feed_alive_rooms(self):
        return {code for code, _ in self.members} | {code for code, _ in self.sockets}

    def feed_mode(self, room):
        match = self.matches.get(room)
        return match["mode"] if match else ""

    def feed_fed(self, room):
        """Casual, ranked, and the With Friends rooms whose launcher registered them for watching
        (friends_open), unless they are private: those are registered for their uploads only. Any
        other private room is not fed, not listed and not watchable."""
        return self.feed_mode(room) in QUEUE_MODES or (room in self.friends and not self.friends[room]["private"])

    def feed_unlisted(self, room):
        """Also a With Friends room whose launcher registered it with "unlisted" (friends_open)."""
        record = self.friends.get(room)
        return bool(record and record.get("unlisted")) or super().feed_unlisted(room)

    def feed_tournament(self, room):
        match = self.matches.get(room)
        return match["tournament"] if match else 0

    def feed_dispute_replay(self, replay_id):
        if self.replays:
            self.replays.dispute(replay_id)

    def feed_dispute_moved(self, old, new, keep_old):
        if self.replays:
            log("replay_dispute_moved", old=old, id=new, old_stays=keep_old)
            if not keep_old:
                self.replays.dispute(old, False)
            self.replays.dispute(new)

    def feed_extra_tick(self, now):
        for room, record in list(self.friends.items()):
            if record["lost"] is not None and now - record["lost"] >= self.friends_lost_seconds:
                self.friends_close(room, "its launcher was away too long")

    def feed_players(self, room):
        match = self.matches.get(room)
        if not match:
            return []
        return [name for _, name in sorted((match["slots"].get(player, 0), name)
                                           for player, name in match["players"].items())]

    def feed_ports(self, room):
        """A seat's port, as in the game (Orca::Online::SeatPort): the host is seat 0 and plays on its own
        port; whoever has port 1 then has the host's number as its seat. A queue's host is on port 1. A
        With Friends launcher that does not say its host's port: not known."""
        match = self.matches.get(room)
        host = match and match.get("host_port", 0 if match["mode"] in QUEUE_MODES else None)
        if host is None:
            return None
        return [host if seat == 0 else 0 if seat == host else seat
                for seat, _ in sorted((match["slots"].get(player, 0), name) for player, name in match["players"].items())]

    def feed_awaited(self, room):
        match = self.matches.get(room)
        return [player for player in match["players"] if (room, player) not in self.feed_entered] if match else []

    def feed_set_score(self, room):
        """Ranked rooms only: no other room keeps a set. In feed_players' order. A set that ended
        without its games deciding it (a forfeit, both left, not confirmed) has no score to show:
        the games won would read as a set still on, or name the loser as ahead."""
        match = self.matches.get(room)
        current = match.get("set") if match and match["mode"] == "ranked" else None
        if not current:
            return None
        if current["done"] and max(current["wins"].values(), default=0) < SET_WINS:
            return None
        return [current["wins"].get(player, 0)
                for _, _, player in sorted((match["slots"].get(player, 0), name, player)
                                           for player, name in match["players"].items())]

    def feed_replay_note(self, room):
        return self.replay_note(room)

    def feed_room_known(self, room):
        return room in self.matches

    def feed_log(self, event, **fields):
        log(event, **fields)

    def remove_watcher(self, room, watcher, reason, drain=False):
        try:
            with self.lock:
                group = self.watchers.get(room, [])
                if watcher in group:
                    group.remove(watcher)
                    if not group:
                        self.watchers.pop(room, None)
                    self.watch_counted(watcher)
                    log("watcher_removed", room=room, reason=reason, sent=watcher.sent,
                        sent_bytes=watcher.sent_bytes, unsent=watcher.pending_bytes, watchers=len(group),
                        total=self.watch_total(), sends=watcher.sends)
            watcher.close(drain)
        except Exception as error:
            log("feed_fault", room=room, error=repr(error))

    def drop_feed(self, room):
        """The room is removed: watchers get W1 closed and the end, then its feed state goes."""
        try:
            with self.lock:
                feed = self.feeds.get(room)
                group = list(self.watchers.get(room, ()))
                self.watch_tokens.pop(room, None)
                if feed or group:
                    log("feed_room_removed", room=room, game=feed["game"] if feed else 0,
                        state=feed["state"] if feed else None, bytes=feed["bytes"] if feed else 0,
                        watchers=len(group))
                if feed and feed["state"] != "closed":
                    self.feed_close_room(room, feed, "room removed", time.monotonic())
                for watcher in list(self.watchers.get(room, ())):
                    self.remove_watcher(room, watcher, "room removed", drain=True)
                self.feed_forget(room)
                record = self.friends.pop(room, None)
                if record and record["conn"]:
                    record["conn"].close()
        except Exception as error:
            log("feed_fault", room=room, error=repr(error))

    def mint_watch(self, room, name=None):
        """A watcher's ticket, good only for the name it was asked with: the room's code or its public id."""
        with self.lock:
            # A room every player left is closed for watchers until a player is back (T6).
            if not self.watch_allowed(room):
                return None
            token = secrets.token_urlsafe(24)
            self.tickets[token] = (room, None, name or room)
            tokens = self.watch_tokens.setdefault(room, [])
            tokens.append(token)
            while len(tokens) > WATCH_TICKETS_MAX:
                self.tickets.pop(tokens.pop(0), None)
            return token

    def watch_ticket(self, token, name):
        """The room this watch ticket is for, when it was given for this name; else None."""
        with self.lock:
            owner = self.tickets.get(token)
            return owner[0] if owner and owner[1] is None and owner[2] == name else None

    # With Friends (2.16): the host's launcher registers its lobby's room and passes the seats' feed
    # messages through one socket. Each seat is a member "seat<n>" here, so FeedRooms is unchanged.
    # Each player gets an upload ticket: (room, None, None, {"seat", "name"}) in self.tickets, good for
    # PUT /api/replays only (replay_owner). A private room is link only: not fed, listed or watchable.

    def friends_players(self, value):
        """{seat: name} of a "players" list, or None when it is not one."""
        if not isinstance(value, list) or len(value) > ROOM_SIZE:
            return None
        found = {}
        for entry in value:
            seat, name = (entry.get("seat"), entry.get("name")) if isinstance(entry, dict) else (None, None)
            if type(seat) is not int or not 0 <= seat < ROOM_SIZE or seat in found or not isinstance(name, str):
                return None
            found[seat] = FRIENDS_NAME_DROPPED.sub("", name)[:24].strip() or f"Player {seat + 1}"
        return found

    def friends_shown(self, players, host):
        """{seat: name} as the server shows it: a registered name that is neither the host
        account's nor a friend's of it is marked (Server.seat_name; review SEC-2)."""
        if not players or not self.seat_name:
            return players
        return {seat: self.seat_name(name, host) for seat, name in players.items()}

    def friends_open(self, body, address, host=None):
        """POST /v1/friends/open: (status, reply). host: the player id of the account whose token
        came with the request, or None."""
        def refuse(status, error, why):
            log_limited("friends_refused", status=status, why=why, open=len(self.friends))
            return status, {"error": error}

        body = body or {}
        players, private = self.friends_players(body.get("players")), body.get("private", False)
        players = self.friends_shown(players, host)
        tournament, compat = body.get("tournament", 0), body.get("pc", 0)
        host_port = body.get("host_port")
        if type(host_port) is not int or not 0 <= host_port <= 3:
            host_port = None        # an older launcher: its watchers get names without ports
        # "unlisted" (the "Disallow Spectators" box of an app that knows accounts): the room is fed
        # and can be watched by its code or link, and is never in the public list; its replays are
        # link-only, as a private room's are. It wins over "private", which such an app sends too
        # for a server that does not know "unlisted". An app that does not send it: as before.
        asked, unlisted = "unlisted" in body, body.get("unlisted", False)
        if not players or not isinstance(private, bool) or type(tournament) is not int or tournament not in (0, 3, 5) \
                or type(compat) is not int or compat < 0 or not isinstance(unlisted, bool):
            return refuse(400, "bad request", "bad fields")
        private = private and not tournament    # a tournament's rooms are always listed
        unlisted = unlisted and not tournament
        link_only = private or unlisted
        private = private and not unlisted
        now = time.monotonic()
        with self.lock:
            if address is not None:
                asks = self.friends_asks.setdefault(address, collections.deque())
                while asks and now - asks[0] >= 60:
                    asks.popleft()
                mine = sum(1 for record in self.friends.values() if record["address"] == address)
                if len(asks) >= FRIENDS_OPENS_PER_MINUTE or mine >= FRIENDS_ROOMS_PER_ADDRESS:
                    return refuse(429, "Too many rooms, try again later",
                                  f"{len(asks)} rooms in the last minute, {mine} open")
                asks.append(now)
                for key in [key for key, times in self.friends_asks.items() if not times or now - times[-1] >= 60]:
                    del self.friends_asks[key]
            room = room_code()
            while room in self.matches:
                room = room_code()
            token = secrets.token_urlsafe(24)
            self.matches[room] = {"players": {}, "slots": {}, "created": now, "mode": "private", "ladder": {},
                                  "set": None, "sets": 0, "trial": None, "link_only": link_only,
                                  "tournament": tournament, "friends_by": address, "host_port": host_port}
            self.touched[room] = now
            self.friends[room] = {"token": token, "conn": None, "address": address, "lost": now, "opened": now,
                                  "messages": 0, "private": private, "unlisted": unlisted, "host": host,
                                  "uploads": 0, "private_feed": False,
                                  "tickets": {},                        # seat -> its player's ticket
                                  "left": collections.deque(),          # tickets of players who left
                                  "changes": collections.deque(),       # when "seats" changed something
                                  "rate": (now, 0)}                     # messages of the running second
            self.replay_grace_drop(room, release=False, why="a new room has the code")
            self.replay_reserve(room, "the room was created")
            self.friends_seats(room, players)
            log("friends_open", room=room, players=len(players), tournament=tournament, private=private,
                unlisted=unlisted, link_only=link_only, pc=min(compat, 2 ** 31), host_port=host_port,
                open=len(self.friends))
            return 200, {"room": room, "token": token, **({"unlisted": unlisted} if asked else {})}

    def friends_seats(self, room, players):
        """Who is seated now: a seat that is not in the list, or has another name, is freed. A
        player who is new gets a ticket."""
        match, record = self.matches[room], self.friends[room]
        conn, made = record["conn"], {}
        for player, seat in self.feed_members(room).items():
            if players.get(seat) != match["players"].get(player):
                self.friends_gone(room, seat, True)
        for seat, name in players.items():
            player = f"seat{seat}"
            if seat not in record["tickets"]:
                made[str(seat)] = record["tickets"][seat] = token = secrets.token_urlsafe(24)
                self.tickets[token] = (room, None, None, {"seat": seat, "name": name})
            match["players"][player], match["slots"][player] = name, seat
            self.members[(room, player)] = seat
            if conn is not None and (room, player) not in self.sockets:
                self.sockets[(room, player)] = BridgeSeat(conn, seat)
                self.feed_room_changed(room, player)
        while record["left"] and len(record["left"]) + len(record["tickets"]) > FRIENDS_TICKETS_MAX:
            self.tickets.pop(record["left"].popleft(), None)
        if made:
            log_limited("friends_ticket_made", room=room, seats=sorted(made), left=len(record["left"]))
            if conn is not None:
                conn.send({"t": "tickets", "tickets": made})

    def friends_gone(self, room, seat, left):
        player = f"seat{seat}"
        self.sockets.pop((room, player), None)
        if left:
            token = self.friends[room]["tickets"].pop(seat, None)
            if token:
                self.friends[room]["left"].append(token)    # its last game may still be uploaded
                self.tickets[token][3]["left"] = time.monotonic()   # not for long: replay_owner
            log_limited("friends_seat_freed", room=room, seat=seat)
            self.members.pop((room, player), None)
            for table in (self.matches[room]["players"], self.matches[room]["slots"]):
                table.pop(player, None)
        self.feed_room_changed(room, player)

    def friends_attach(self, room, token, conn):
        """The launcher's socket: the first, or one that takes the place of the last."""
        with self.lock:
            record = self.friends.get(room)
            if not record or not secrets.compare_digest(record["token"].encode(), token.encode()):
                return False
            back, old = record["conn"] is not None or record["messages"] > 0, record["conn"]
            if old:
                old.close()
                self.friends_lost(room, old)
            now = time.monotonic()
            record.update(conn=conn, lost=None, rate=(now, 0))
            self.touched[room] = now
            self.matches[room]["joined"] = True     # a game may be played here (replay_grace_open)
            self.replay_reserve(room, "a launcher came to a room that held no id")
            conn.send({"t": "feed", "feed": self.feed_offer(room)})
            note = self.replay_note(room)
            if note:
                conn.send({"t": "replay", **note})
            conn.send({"t": "tickets", "tickets": {str(seat): token for seat, token in record["tickets"].items()}})
            for player, seat in self.feed_members(room).items():
                self.sockets[(room, player)] = BridgeSeat(conn, seat)
                self.feed_room_changed(room, player)
            log("friends_attached", room=room, back=back, seats=sorted(self.feed_members(room).values()),
                replay=bool(note), tickets=len(record["tickets"]))
            return True

    def friends_message(self, room, conn, message):
        """One message of the launcher. False: this socket is no longer the room's."""
        with self.lock:
            record = self.friends.get(room)
            if not record or record["conn"] is not conn:
                return False
            record["messages"] += 1
            now = self.touched[room] = time.monotonic()
            since, count = record["rate"] if now - record["rate"][0] < 1 else (now, 0)
            record["rate"] = (since, count + 1)
            if count >= FRIENDS_MESSAGES_PER_SECOND:
                log_limited("friends_too_fast", room=room, limit=FRIENDS_MESSAGES_PER_SECOND)
                return False
            kind, seat = message.get("t"), message.get("seat")
            if kind == "ping":
                conn.send({"t": "pong"})
            elif kind == "close":
                log("friends_close_said", room=room, messages=record["messages"])
                self.friends_close(room, "its launcher closed it")
                return False
            elif kind == "from" and record["private"]:
                if not record["private_feed"]:
                    record["private_feed"] = True
                    log("friends_private_feed", room=room, why="a private room is not fed; its feed messages are dropped")
            elif kind == "seats":
                players = self.friends_shown(self.friends_players(message.get("players")), record.get("host"))
                if players is None:
                    log_limited("friends_bad", room=room, why="bad players")
                elif not self.friends_change_allowed(room, record, players, now):
                    return False            # it connects again and says who is seated then
                else:
                    self.friends_seats(room, players)
            elif kind in ("from", "gone") and type(seat) is int and (room, f"seat{seat}") in self.members:
                player, inner = f"seat{seat}", message.get("m")
                if kind == "gone":
                    self.friends_gone(room, seat, message.get("left") is True)
                elif isinstance(inner, dict) and inner.get("t") in ("fd", "fs"):
                    if (room, player) not in self.sockets:
                        self.sockets[(room, player)] = BridgeSeat(conn, seat)
                        self.feed_room_changed(room, player)
                    (self.feed_block if inner["t"] == "fd" else self.feed_status)(room, player, inner)
            return True

    def friends_change_allowed(self, room, record, players, now):
        """Counts a "seats" message that changes something; False when there were too many."""
        named = self.matches[room]["players"]
        if players == {seat: named.get(player) for player, seat in self.feed_members(room).items()}:
            return True
        changes = record["changes"]
        while changes and now - changes[0] >= FRIENDS_CHANGES_SECONDS:
            changes.popleft()
        if len(changes) >= FRIENDS_CHANGES:
            log_limited("friends_too_fast", room=room, seat_changes=len(changes), limit=FRIENDS_CHANGES)
            return False
        changes.append(now)
        return True

    def friends_lost(self, room, conn):
        """The launcher's socket closed: its seats have none now; the room waits for it."""
        with self.lock:
            record = self.friends.get(room)
            if not record or record["conn"] is not conn:
                return
            record.update(conn=None, lost=time.monotonic())
            log("friends_lost", room=room, messages=record["messages"], wait=self.friends_lost_seconds)
            for player, seat in self.feed_members(room).items():
                self.friends_gone(room, seat, False)

    def friends_close(self, room, why):
        with self.lock:
            record = self.friends.get(room)
            if not record:
                return
            log("friends_closed", room=room, why=why, messages=record["messages"], uploads=record["uploads"],
                seconds=round(time.monotonic() - record["opened"], 1))
            # First, while its players and tickets are there: a game cut short is uploaded after this.
            remembered = self.replay_grace_open(room, self.matches.get(room))
            log("friends_grace", room=room, remembered=remembered,
                seconds=self.replay_grace_seconds if remembered else 0)
            self.drop_feed(room)        # forgets the bridge too
            for table in (self.members, self.sockets):
                for key in [key for key in table if key[0] == room]:
                    del table[key]
            for token in [token for token, owner in self.tickets.items() if owner[0] == room]:
                del self.tickets[token]
            self.matches.pop(room, None)
            self.touched.pop(room, None)
            if not remembered:
                self.replay_release(room, "the room closed")

    def add_match(self, room, host, joiner, mode="casual", ladder_ids=None, others=(), trial_ratings=None,
                  link_only=False, tournament=0):
        seated = [host, joiner, *others]
        with self.lock:
            self.matches[room] = {"players": {player: name for player, name in seated},
                                  "slots": {player: slot for slot, (player, _) in enumerate(seated)},
                                  "created": time.monotonic(),
                                  "mode": mode, "ladder": ladder_ids or {}, "set": None, "sets": 0,
                                  "trial": trial_ratings, "link_only": bool(link_only), "tournament": tournament}
            self.touched[room] = time.monotonic()
            self.replay_grace_drop(room, release=False, why="a new room has the code")
            # The id of the room's first game's replay is known from here on.
            self.replay_reserve(room, "the room was created")

    def mode(self, room):
        match = self.matches.get(room)
        return match["mode"] if match else "casual"

    def send_all(self, room, payload):
        for (code, _), connection in list(self.sockets.items()):
            if code == room:
                connection.send(payload)

    def opponent(self, room, player):
        match = self.matches.get(room)
        return next((other for other in match["players"] if other != player), None) if match else None

    def match_command(self, room, player, message):
        with self.lock:
            match = self.matches.get(room)
            if not match or match["mode"] != "ranked":
                return
            kind = message.get("t")
            current = match["set"]
            if kind == "begin":
                if current and not current["done"]:
                    return
                if match["sets"] >= 1:
                    self.sockets[(room, player)].send({"t": "command-error", "action": "begin",
                                                       "error": "The set is over"})
                    return
                match["sets"] += 1
                match["set"] = {"id": f"{room}-{match['sets']}", "reports": {}, "receipts": {},
                                "done": False, "wins": {p: 0 for p in match["players"]}, "timer": None,
                                "away_timers": {}}
                log("set_begin", room=room, match=match["set"]["id"])
                for (code, name), connection in list(self.sockets.items()):
                    if code == room:
                        connection.send(self.roster(room, name, "start"))
                return
            if not current or kind not in ("game-report", "finish"):
                return
            key = (message.get("matchId"), message.get("id", "$final") if kind == "game-report" else "$final")
            if key in current["receipts"]:
                self.sockets[(room, player)].send(current["receipts"][key])
                return
            if message.get("matchId") != current["id"] or current["done"]:
                return
            reports = current["reports"].setdefault(key, {})
            reports[player] = message
            leaver = current.get("leaver")
            if kind == "finish" and leaver and player != leaver:
                if message.get("winner") in match["players"] and not message.get("void"):
                    return self.final(room, message["winner"], "games", claimant=player)
                return
            if kind == "game-report" and leaver and player != leaver and leaver not in reports:
                return self.settle_game(room, key, {player: message})
            if len(reports) < 2:
                if kind == "finish" and current["timer"] is None:
                    timer = threading.Timer(FINISH_WAIT, self.finish_timeout, (room, current["id"]))
                    timer.daemon = True
                    current["timer"] = timer
                    timer.start()
                return
            if kind == "game-report":
                return self.settle_game(room, key, reports)
            outcomes = {(r.get("winner"), bool(r.get("draw")), bool(r.get("void"))) for r in reports.values()}
            outcome = outcomes.pop() if len(outcomes) == 1 else (None, False, True)
            if outcome[2] or (not outcome[1] and outcome[0] not in match["players"]):
                self.final(room, None, "void", draw=False)
            elif outcome[1]:
                self.final(room, list(match["players"])[0], "games", draw=True)
            else:
                self.final(room, outcome[0], "games")

    def settle_game(self, room, key, reports):
        match = self.matches[room]
        current = match["set"]
        outcomes = {(r.get("winner"), bool(r.get("draw")), bool(r.get("void"))) for r in reports.values()}
        outcome = outcomes.pop() if len(outcomes) == 1 else (None, False, True)
        verdict = {"t": "game-result", "matchId": current["id"], "id": key[1]}
        if outcome[2]:
            verdict["void"] = True
        elif outcome[1]:
            verdict["draw"] = True
        else:
            verdict["ranking"] = [outcome[0], self.opponent(room, outcome[0])]
            if outcome[0] in current["wins"]:
                current["wins"][outcome[0]] += 1
        detail = next((r["detail"] for r in reports.values() if "detail" in r), None)
        if detail is not None:
            verdict["detail"] = detail
        current["receipts"][key] = verdict
        self.send_all(room, verdict)
        if current.get("leaver"):
            best = max(current["wins"], key=current["wins"].get)
            if current["wins"][best] >= SET_WINS:
                self.final(room, best, "games")

    def score_text(self, room, winner):
        match = self.matches[room]
        wins = match["set"]["wins"]
        if winner and winner in wins:
            loser = self.opponent(room, winner)
            return f"{wins[winner]}-{wins.get(loser, 0)}"
        return "-".join(str(v) for v in wins.values())

    def final(self, room, winner, disposition, draw=False, reason=None, claimant=None):
        match = self.matches.get(room)
        current = match["set"] if match else None
        if not current or current["done"]:
            return
        current["done"] = True
        if current["timer"]:
            current["timer"].cancel()
        for timer in current["away_timers"].values():
            timer.cancel()
        verdict = {"t": "result", "matchId": current["id"], "disposition": disposition}
        players = list(match["players"])
        ladder_ids = match["ladder"]
        score = self.score_text(room, winner)
        if winner is None:
            verdict["void"] = True
            if reason:
                verdict["reason"] = reason
            if match["trial"] is None:
                self.ladder.void(room, [ladder_ids.get(p) for p in players], disposition, score)
        else:
            loser = self.opponent(room, winner)
            if draw:
                verdict["draw"] = True
            else:
                verdict["ranking"] = [winner, loser]
            if reason:
                verdict["reason"] = reason
            if match["trial"] is None:
                changes = self.ladder.record(room, ladder_ids[winner], ladder_ids[loser], disposition, score, draw)
                try:
                    self.ladder.record_used(current["id"], used_games(match, current, claimant))
                except Exception as error:
                    log_limited("ladder_used_fault", what="a set's reports", error=repr(error),
                                effect="the set and its ratings are recorded")
                verdict["ratings"] = {pid: {"before": changes[ladder_ids[pid]][0],
                                            "after": changes[ladder_ids[pid]][1]} for pid in (winner, loser)}
            else:
                verdict["ratings"] = {pid: {"before": match["trial"][pid], "after": match["trial"][pid]}
                                      for pid in (winner, loser)}
        current["receipts"][(current["id"], "$final")] = verdict
        log("set_final", room=room, match=current["id"], disposition=disposition,
            winner=self.name(room, winner) if winner else None, draw=draw, score=score,
            trial=match["trial"] is not None)
        self.send_all(room, verdict)
        self.send_all(room, {"t": "set-over", "ms": SET_OVER_MS})

    def finish_timeout(self, room, match_id):
        with self.lock:
            match = self.matches.get(room)
            current = match["set"] if match else None
            if not current or current["id"] != match_id or current["done"]:
                return
            present = [p for p in match["players"] if (room, p) in self.sockets]
            reports = current["reports"].get((match_id, "$final"), {})
            if len(present) == 1 and present[0] in reports:
                claim = reports[present[0]]
                winner = claim.get("winner")
                if winner in match["players"] and not claim.get("void") and not claim.get("draw"):
                    return self.final(room, winner, "games", claimant=present[0])
            self.final(room, None, "unconfirmed", reason="The set's result could not be confirmed.")

    def forfeit(self, room, player, why):
        with self.lock:
            match = self.matches.get(room)
            current = match["set"] if match else None
            if not current or current["done"]:
                return
            if why == "away" and (room, player) in self.sockets:
                return
            winner = self.opponent(room, player)
            claim = current["reports"].get((current["id"], "$final"), {}).get(winner)
            if claim and claim.get("winner") in match["players"] and not claim.get("void"):
                return self.final(room, claim["winner"], "games", claimant=winner)
            leaver = current.get("leaver")
            if (room, winner) not in self.sockets or (leaver and leaver != player):
                return self.abandon(room)
            if why == "left" and not leaver:
                current["leaver"] = player
                for key, reports in list(current["reports"].items()):
                    if (key[1] != "$final" and key not in current["receipts"] and winner in reports and
                            player not in reports):
                        self.settle_game(room, key, {winner: reports[winner]})
                        if current["done"]:
                            return
                best = max(current["wins"], key=current["wins"].get)
                if current["wins"][best] >= SET_WINS:
                    return self.final(room, best, "games")
                timer = threading.Timer(self.leave_wait, self.forfeit, (room, player, "left-waited"))
                timer.daemon = True
                current["away_timers"]["$leave"] = timer
                timer.start()
                return
            # A player who vanished without a leave message: the games as played stand for it too. What the
            # player who stayed reported alone is settled (a leaver's is above), and a set decided by its
            # games is no forfeit, whoever won it.
            for key, reports in list(current["reports"].items()):
                if (why == "away" and key[1] != "$final" and key not in current["receipts"] and winner in reports and
                        player not in reports):
                    self.settle_game(room, key, {winner: reports[winner]})
            best = max(current["wins"], key=current["wins"].get)
            if current["wins"][best] >= SET_WINS:
                return self.final(room, best, "games")
            self.final(room, winner, "forfeit",
                       reason="The other player left the set. You win this set.")

    def abandon(self, room):
        match = self.matches[room]
        current = match["set"]
        for key, reports in list(current["reports"].items()):
            if key[1] != "$final" and key not in current["receipts"] and reports:
                self.settle_game(room, key, reports)
                if current["done"]:
                    return
        for reports in current["reports"].get((current["id"], "$final"), {}).values():
            if reports.get("winner") in match["players"] and not reports.get("void") and not reports.get("draw"):
                return self.final(room, reports["winner"], "games")
        best = max(current["wins"], key=current["wins"].get)
        if current["wins"][best] >= SET_WINS:
            return self.final(room, best, "games")
        self.final(room, None, "abandoned", reason="Both players left before the set was decided.")

    def player_gone(self, room, player, departed):
        with self.lock:
            match = self.matches.get(room)
            current = match["set"] if match else None
            if not current or current["done"]:
                return
            if departed:
                return self.forfeit(room, player, "left")
            timer = threading.Timer(FORFEIT_GRACE, self.forfeit, (room, player, "away"))
            timer.daemon = True
            current["away_timers"][player] = timer
            timer.start()

    def player_back(self, room, player):
        with self.lock:
            match = self.matches.get(room)
            current = match["set"] if match else None
            if current and player in current["away_timers"]:
                current["away_timers"].pop(player).cancel()

    def mint(self, room, player):
        with self.lock:
            match = self.matches.get(room)
            if not match or player not in match["players"]:
                return None
            if room in self.friends:    # its seats are no players of this server; "seat0" can be guessed
                log_limited("friends_ticket_misused", room=room, why="a room ticket was asked for a With Friends room")
                return None
            token = secrets.token_urlsafe(24)
            self.tickets[token] = (room, player)
            self.touched[room] = time.monotonic()
            return token

    def ticket(self, token, room=None):
        with self.lock:
            owner = self.tickets.get(token)
            if owner and len(owner) == 4:
                log_limited("friends_ticket_misused", room=owner[0], seat=owner[3]["seat"],
                            why="an upload ticket was used for something else")
            if not owner or owner[1] is None or (room is not None and owner[0] != room):
                return None
            return owner

    def name(self, room, player):
        match = self.matches.get(room)
        return match["players"].get(player, player) if match else player

    def replay_owner(self, token, match_id=None):
        """For a replay upload: the ticket's room and player, and the room's own mode and player
        list as they are now (the room may be gone before an unsaved replay's time ends). "match" is the
        key the replay is stored under, which is the room's and not the sender's: a ranked room's
        set id (a room has one set, and it stays here after it is over), a casual room's code.
        The match id of the path is only compared: "match" is None when a ranked room's set is
        not the one named ("sets" says which the room has)."""
        with self.lock:
            owner = self.tickets.get(token)
            match = self.matches.get(owner[0]) if owner else None
            late = None
            if not match and token in self.grace_tickets:
                # The room closed less than replay_grace_seconds ago: its players' tickets still
                # upload its replays (and do nothing else: only this method reads the record).
                room = self.grace_tickets[token]
                record = self.grace.get(room)
                if record and time.monotonic() < record["until"]:
                    held, match = record["tickets"][token], record["match"]
                    owner = (room, None, None, held) if isinstance(held, dict) else (room, held)
                    late = round(time.monotonic() - record["closed"], 1)
                    log_limited("replay_late_ticket", room=room, closed_seconds_ago=late, accepted=True,
                                grace=self.replay_grace_seconds)
                else:
                    log_limited("replay_late_ticket", room=room, accepted=False, grace=self.replay_grace_seconds,
                                why="the room's upload grace is over")
            if not match:
                return None
            held = owner[3] if len(owner) == 4 else None
            if held:                    # a With Friends seat's ticket: its player may have left
                if "left" in held and time.monotonic() - held["left"] >= FRIENDS_LEFT_SECONDS:
                    log_limited("friends_ticket_old", room=owner[0], seat=held["seat"], limit=FRIENDS_LEFT_SECONDS,
                                why="its player left too long ago")
                    return None
                player, name = f"seat{held['seat']}", held["name"]
            elif owner[1] in match["players"]:
                player, name = owner[1], match["players"][owner[1]]
            else:
                return None
            current = match["set"]
            if match["mode"] == "ranked":
                sets = [current["id"]] if current else []
                key = match_id if match_id in sets else None
            else:
                sets, key = [], owner[0]
            return {"room": owner[0], "player": player, "name": name, "friends_by": match.get("friends_by"),
                    "held": held,
                    "mode": match["mode"], "match": key, "sets": sets,
                    **({"grace": f"the room closed {late} s ago"} if late is not None else {}),
                    "link_only": bool(match.get("link_only")),
                    "members": [{"slot": match["slots"].get(player, 0), "id": player, "name": name,
                                 "account": match["ladder"].get(player)}
                                for player, name in match["players"].items()]}

    def roster(self, room, local, kind="welcome", changed=None, away=False):
        members = sorted((seat, name) for (code, name), seat in self.members.items() if code == room)
        ranked = self.mode(room) == "ranked"
        match = self.matches.get(room)
        current = match["set"] if match else None
        extra = {"matchId": current["id"]} if current and not current["done"] else {}
        # The replay id and link of the room's next game (additive: a client that does not know
        # the field ignores it). It changes when a game's replay is stored: see replay_announce.
        note = self.replay_note(room)
        if note:
            extra["replay"] = note
        # Whether this room's games are fed to watchers (additive too): a v2 client feeds a room
        # only when this says accept, so the default is the server's, per room.
        try:
            extra["feed"] = self.feed_offer(room)
        except Exception as error:
            log_limited("feed_fault", room=room, error=repr(error))
        return {"t": kind, "me": local, "host": members[0][1] if members else local,
                "lifecycle": "game", "revision": 1, **extra,
                "room": {"code": room, "queue": "ranked" if ranked else "private",
                         "size": 2 if ranked else (len(match["players"]) if match else ROOM_SIZE),
                         "doubles": False},
                "player": {"id": changed or local},
                "players": [{"id": player, "name": self.name(room, player),
                             **({"away": True} if (room, player) in self.away or
                                (away and player == changed) else {})}
                            for _, player in members],
                "participants": [{"id": player, "connectionId": player, "slot": seat,
                                  "name": self.name(room, player)} for seat, player in members]}

    def others(self, room, player):
        return [(name, connection) for (code, name), connection in list(self.sockets.items())
                if code == room and name != player]

    def notify_away(self, room, player):
        with self.lock:
            if (room, player) not in self.away:
                return
            for name, other in self.others(room, player):
                other.send(self.roster(room, name, "away", player, True))

    def sweep(self):
        now = time.monotonic()
        with self.lock:
            for room in list(self.touched):
                if room in self.friends:
                    continue            # it lives as long as its launcher's socket (feed_extra_tick)
                connected = any(code == room for code, _ in self.sockets)
                match = self.matches.get(room)
                stale_match = (match and not connected and
                               not any(code == room for code, _ in self.members) and
                               now - match["created"] > MATCH_JOIN_SECONDS)
                idle = not connected and now - self.touched[room] > ROOM_IDLE_SECONDS
                if stale_match or idle:
                    remembered = self.replay_grace_open(room, match)
                    self.matches.pop(room, None)
                    self.touched.pop(room, None)
                    for key in [key for key in self.members if key[0] == room]:
                        self.members.pop(key, None)
                    self.away = {key for key in self.away if key[0] != room}
                    for key in [key for key in self.captures if key[0] == room]:
                        self.captures.pop(key, None)
                    for token in [token for token, owner in self.tickets.items() if owner[0] == room]:
                        self.tickets.pop(token, None)
                    self.drop_feed(room)
                    # The id the room held for a game not uploaded yet (the one that was cut short
                    # when it closed) stays its own while the grace record lives: a late upload is
                    # stored under the id the players were told. It is released when the grace
                    # ends unused (replay_grace_drop).
                    if not remembered:
                        self.replay_release(room, "the room closed")
                    log("room_closed", room=room, upload_grace=self.replay_grace_seconds if remembered else 0)
        self.replay_grace_sweep()


class BridgeSeat:
    """A With Friends seat's "socket": what the feed tells the seat goes to the room's launcher."""

    def __init__(self, conn, seat):
        self.conn, self.seat = conn, seat

    def send(self, payload):
        kind = payload.get("t")
        if kind in ("fd-role", "fd-note"):
            return self.conn.send({"t": "to", "seat": self.seat, "m": payload})
        return self.conn.send(payload) if kind == "feed" else True

    def close(self):
        pass


class Waiting:
    def __init__(self, connection, name, version, max_ping, mode="casual", profile=None, players=2):
        self.id = secrets.token_hex(8)
        self.connection = connection
        self.name = name
        self.version = version
        self.max_ping = max_ping
        self.mode = mode
        self.profile = profile
        self.players = players
        self.found = 0
        self.since = time.monotonic()
        self.state = "searching"
        self.probe = None


class Probe:
    def __init__(self, players):
        self.id = secrets.token_hex(8)
        self.secret = secrets.token_hex(16)
        self.players = list(players)
        self.endpoints = {}
        self.results = {}
        self.started = time.monotonic()
        self.peers_sent = False


class Matchmaker:
    def __init__(self, rooms):
        self.rooms = rooms
        self.lock = threading.RLock()
        self.waiting = []
        self.probes = {}
        self.avoid = {}
        self.udp = None
        self.udp_port = 0

    def join(self, entry):
        with self.lock:
            self.waiting.append(entry)
            log("queue_join", player=entry.id, name=entry.name, version=entry.version,
                max_ping=entry.max_ping, waiting=len(self.waiting))
            entry.connection.send({"t": "searching", "waiting": len(self.waiting)})
            self.pair()

    def leave(self, entry, why):
        with self.lock:
            if entry in self.waiting:
                self.waiting.remove(entry)
                log("queue_leave", player=entry.id, why=why, waiting=len(self.waiting))
            probe = entry.probe
            if probe and probe.id in self.probes:
                self.finish(probe, None, why)
            else:
                self.report_found()

    def avoided(self, first, second):
        key = frozenset((first.id, second.id))
        until = self.avoid.get(key)
        if until is None:
            return False
        if until < time.monotonic():
            self.avoid.pop(key, None)
            return False
        return True

    def window(self, first, second):
        waited = time.monotonic() - min(first.since, second.since)
        return min(RANKED_WINDOW_MAX, RANKED_WINDOW + RANKED_WINDOW_PER_SECOND * waited)

    def suits(self, first, second):
        if (first.version != second.version or first.mode != second.mode or
                first.players != second.players or self.avoided(first, second)):
            return False
        if first.mode != "ranked":
            return True
        if first.profile["id"] == second.profile["id"]:
            return False
        return abs(first.profile["exact"] - second.profile["exact"]) <= self.window(first, second)

    def pair(self):
        with self.lock:
            ready = [entry for entry in self.waiting if entry.state == "searching"]
            for index, first in enumerate(ready):
                group = [first]
                for other in ready[index + 1:]:
                    if all(self.suits(member, other) for member in group):
                        group.append(other)
                        if len(group) == first.players:
                            break
                if len(group) == first.players:
                    self.start_probe(group)
                    return self.pair()
            self.report_found()

    def report_found(self):
        with self.lock:
            ready = [entry for entry in self.waiting if entry.state == "searching"]
            for entry in ready:
                if entry.players <= 2:
                    continue
                found = min(entry.players - 1,
                            sum(1 for other in ready if other is not entry and self.suits(entry, other)))
                if found != entry.found:
                    entry.found = found
                    entry.connection.send({"t": "found", "count": found, "players": entry.players})

    def repair(self):
        while True:
            time.sleep(PAIR_EVERY)
            self.pair()

    def queued_already(self, profile):
        with self.lock:
            return any(entry.profile and entry.profile["id"] == profile["id"] for entry in self.waiting)

    def start_probe(self, group):
        probe = Probe(group)
        self.probes[probe.id] = probe
        for entry in probe.players:
            entry.state = "probing"
            entry.probe = probe
            entry.connection.send({"t": "probe", "id": probe.id, "secret": probe.secret,
                                   "udp": self.udp_port, "seconds": PROBE_SECONDS})
        log("probe_start", probe=probe.id, players=[entry.id for entry in group])
        timer = threading.Timer(PROBE_SECONDS + 2, self.expire, (probe.id,))
        timer.daemon = True
        timer.start()

    def expire(self, probe_id):
        with self.lock:
            probe = self.probes.get(probe_id)
            if probe:
                self.decide(probe)

    def udp_hello(self, probe_id, secret, player, address):
        with self.lock:
            probe = self.probes.get(probe_id)
            if not probe or probe.secret != secret:
                self.note_refused_hello(probe_id, player, "no such probe" if not probe else "wrong secret")
                return False
            entry = next((p for p in probe.players if p.id == player), None)
            if not entry:
                self.note_refused_hello(probe_id, player, "player not in this probe")
                return False
            if entry.id not in probe.endpoints:
                # Log only: the first test packet of each player, so a "no ping" names the side it came from.
                log("probe_hello", probe=probe.id, player=entry.id, family="v6" if ":" in str(address[0]) else "v4",
                    port=address[1], after_ms=int((time.monotonic() - probe.started) * 1000))
            probe.endpoints[entry.id] = address
            if len(probe.players) == 2 and len(probe.endpoints) == 2 and not probe.peers_sent:
                probe.peers_sent = True
                first, second = probe.players
                first.connection.send({"t": "peer", "id": probe.id, "host": probe.endpoints[second.id][0],
                                       "port": probe.endpoints[second.id][1]})
                second.connection.send({"t": "peer", "id": probe.id, "host": probe.endpoints[first.id][0],
                                        "port": probe.endpoints[first.id][1]})
            return True

    def note_refused_hello(self, probe_id, player, why):
        # Log only, at most 20 lines a minute: a test packet this server did not accept.
        now = time.monotonic()
        if now - getattr(self, "refused_since", 0.0) > 60:
            self.refused_since, self.refused_count = now, 0
        self.refused_count += 1
        if self.refused_count <= 20:
            log("probe_hello_refused", probe=str(probe_id)[:32], player=str(player)[:32], why=why)

    def result(self, entry, message):
        with self.lock:
            probe = entry.probe
            if not probe or probe.id != message.get("id") or probe.id not in self.probes:
                return
            ping = message.get("ping")
            server = message.get("server")
            probe.results[entry.id] = (ping if isinstance(ping, int) and 0 <= ping < 10000 else None,
                                       server if isinstance(server, int) and 0 <= server < 10000 else None)
            # Log only: what this player measured (direct to the opponent, and to this server), and whether its
            # own test packet reached this server.
            log("probe_result", probe=probe.id, player=entry.id, name=entry.name, version=entry.version,
                direct=probe.results[entry.id][0], server=probe.results[entry.id][1],
                hello_seen=entry.id in probe.endpoints, peers_sent=probe.peers_sent,
                after_ms=int((time.monotonic() - probe.started) * 1000))
            if len(probe.results) == len(probe.players):
                self.decide(probe)

    def decide(self, probe):
        direct = [value[0] for value in probe.results.values() if value[0] is not None]
        servers = sorted(value[1] for value in probe.results.values() if value[1] is not None)
        if len(probe.players) == 2 and direct:
            measured, how = max(direct), "direct"
        elif len(servers) == len(probe.players):
            measured, how = servers[-1] + servers[-2], "server"
        else:
            measured, how = None, "none"
        limit = min(entry.max_ping for entry in probe.players)
        accepted = measured is not None and measured <= limit
        log("probe_end", probe=probe.id, ping=measured, how=how, limit=limit, accepted=accepted,
            reported=sorted(probe.results), hello_seen=sorted(probe.endpoints), players=[e.id for e in probe.players])
        self.finish(probe, measured if accepted else None, "accepted" if accepted else
                    ("no_ping" if measured is None else "too_far"), measured)

    def finish(self, probe, ping, why, measured=None):
        self.probes.pop(probe.id, None)
        for entry in probe.players:
            entry.probe = None
        alive = [entry for entry in probe.players if entry.connection.open and entry in self.waiting]
        if why == "accepted" and len(alive) == len(probe.players):
            for entry in probe.players:
                self.waiting.remove(entry)
            seated = sorted(probe.players, key=lambda entry: entry.since)
            host = seated[0]
            room = room_code()
            ids = {entry.id: secrets.token_hex(12) for entry in seated}
            ranked = host.mode == "ranked"
            ladder_ids = {ids[entry.id]: entry.profile["id"] for entry in seated} if ranked else None
            trial = ranked and not RELEASE_PATTERN.fullmatch(host.version)
            trial_ratings = {ids[entry.id]: entry.profile["rating"] for entry in seated} if trial else None
            players = [(ids[entry.id], entry.name) for entry in seated]
            self.rooms.add_match(room, players[0], players[1], host.mode, ladder_ids, players[2:], trial_ratings)
            for entry in seated:
                others = [other for other in seated if other is not entry]
                entry.state = "matched"
                payload = {"t": "match", "room": room, "player": ids[entry.id], "host": entry is host,
                           "opponent": ", ".join(other.name for other in others),
                           "opponents": [other.name for other in others], "players": len(seated),
                           "ping": ping, "mode": host.mode}
                if ranked:
                    payload["rating"] = entry.profile["rating"]
                    payload["opponent_rating"] = others[0].profile["rating"]
                entry.connection.send(payload)
            log("match", room=room, mode=host.mode, host=host.name, joiner=", ".join(e.name for e in seated[1:]),
                players=len(seated), ping=ping, version=host.version, trial=trial)
            return
        for index, first in enumerate(probe.players):
            for second in probe.players[index + 1:]:
                self.avoid[frozenset((first.id, second.id))] = time.monotonic() + AVOID_SECONDS
        for entry in alive:
            entry.state = "searching"
            entry.found = -1
            entry.connection.send({"t": "declined", "reason": why, "ping": measured})
        self.pair()

    def serve_udp(self, sock):
        while True:
            try:
                data, address = sock.recvfrom(2048)
            except OSError:
                return
            try:
                message = json.loads(data)
            except ValueError:
                continue
            if not isinstance(message, dict) or message.get("kind") != "hello":
                continue
            if self.udp_hello(str(message.get("probe")), str(message.get("secret")),
                              str(message.get("player")), address):
                reply = {"kind": "hello-ack", "seq": message.get("seq"), "probe": message.get("probe")}
                try:
                    sock.sendto(json.dumps(reply).encode(), address)
                except OSError:
                    pass


class ReplayError(Exception):
    def __init__(self, why, status=400):
        self.why, self.status = why, status
        super().__init__(why)


def lz11_decode(source, at, expected):
    if at + 4 > len(source) or source[at] != 0x11:
        raise ReplayError("the replay data is not LZ11")
    size = source[at + 1] | source[at + 2] << 8 | source[at + 3] << 16
    p = at + 4
    if size == 0:
        if p + 4 > len(source):
            raise ReplayError("the replay data is cut short")
        size = int.from_bytes(source[p:p + 4], "little")
        p += 4
    if size != expected:
        raise ReplayError("the replay data has another size than its header says")
    out = bytearray()
    try:
        while len(out) < size:
            flags = source[p]
            p += 1
            for bit in range(8):
                if len(out) >= size:
                    break
                if not flags & (0x80 >> bit):
                    out.append(source[p])
                    p += 1
                    continue
                b = source[p]
                if b >> 4 == 0:
                    count = ((b & 0xF) << 4 | source[p + 1] >> 4) + 0x11
                    back = ((source[p + 1] & 0xF) << 8 | source[p + 2]) + 1
                    p += 3
                elif b >> 4 == 1:
                    count = ((b & 0xF) << 12 | source[p + 1] << 4 | source[p + 2] >> 4) + 0x111
                    back = ((source[p + 2] & 0xF) << 8 | source[p + 3]) + 1
                    p += 4
                else:
                    count = (b >> 4) + 1
                    back = ((b & 0xF) << 8 | source[p + 1]) + 1
                    p += 2
                if back > len(out):
                    raise ReplayError("the replay data is damaged")
                count = min(count, size - len(out))
                piece = bytes(out[len(out) - back:])
                out += (piece * (count // back + 1))[:count]
    except IndexError:
        raise ReplayError("the replay data is cut short") from None
    return bytes(out)


def replay_icon(character):
    for number, first, second in REPLAY_STOCKS:
        if character in (first, second):
            return number
    return REPLAY_STOCKS[0][0]


def replay_group(icon):
    return REPLAY_TRAINER_ICONS[0] if icon in REPLAY_TRAINER_ICONS else icon


def replay_stage_frame(stage):
    at = REPLAY_STAGE_OVERRIDES.get(stage)
    if at is None:
        at = next((index for index, entry in enumerate(REPLAY_STAGES) if entry[0] == stage), len(REPLAY_STAGES))
    return REPLAY_STAGES[at][1] if at < len(REPLAY_STAGES) else 0


def replay_name(data):
    text = data.decode("utf-8", "replace")
    return "".join(c for c in text if c >= " " and c != "\x7f")[:64]


def parse_replay(data):
    """The fields of a saved .sse the library is searched by; ReplayError when it does not read."""
    if len(data) < REPLAY_FILE_HEADER or data[0x15] != 0x02 or data[0x17] != 0xDB:
        raise ReplayError("it isn't a Brawl replay")
    raw_size, packed_size = struct.unpack(">II", data[0x18:0x20])
    end = REPLAY_FILE_HEADER + packed_size
    if end > len(data) or raw_size <= REPLAY_PAYLOAD_PAD + REPLAY_HEADER_SIZE:
        raise ReplayError("the file is cut short")
    if raw_size > REPLAY_RAW_MAX:
        raise ReplayError(f"the replay data is over {REPLAY_RAW_MAX} bytes", 413)
    if zlib.crc32(data[:0x10] + b"\xDE\xAD\xBE\xEF" + data[0x14:end]) != struct.unpack(">I", data[0x10:0x14])[0]:
        raise ReplayError("the file is damaged (checksum)")
    raw = data[REPLAY_FILE_HEADER:end] if packed_size == raw_size else lz11_decode(data[:end], REPLAY_FILE_HEADER, raw_size)
    body = raw[REPLAY_PAYLOAD_PAD:]
    if body[:4] != b"PR05":
        raise ReplayError("the replay data is missing")
    settings = 0x18
    info = {"frames": struct.unpack(">H", body[0x06:0x08])[0],
            "stage": struct.unpack(">H", body[settings + 0x1A:settings + 0x1C])[0],
            "teams": body[settings + 0x13] != 0,
            "file_time": struct.unpack(">Q", data[0x08:0x10])[0] // REPLAY_TICKS_PER_SECOND,
            "file_mode": 0, "result": None, "ports": [], "unfinished": False, "early": False}
    info["stage_frame"] = replay_stage_frame(info["stage"])
    if info["file_time"]:
        info["file_time"] += REPLAY_YEAR_2000
    names = [""] * 4
    at = (end + 0x1F) & ~0x1F
    if data[at:at + 5] == b"SSEN\x01":
        at += 5
        for port in range(4):
            if at >= len(data) or at + 1 + data[at] > len(data):
                raise ReplayError("the names after the replay are cut short")
            names[port] = replay_name(data[at + 1:at + 1 + data[at]])
            at += 1 + data[at]
        if data[at:at + 5] == b"SSER\x01" and at + 13 <= len(data):
            r = data[at + 5:at + 13]
            info["result"] = {"kind": ("win", "draw")[r[0]] if r[0] < 2 else "void", "winners": r[1] & 0xF,
                              "seconds": r[2] | (r[1] >> 4 & 3) << 8 if r[1] & 0x80 else -1,
                              "stocks": [value - 256 if value > 127 else value for value in r[4:8]]}
            info["file_mode"] = r[3]
            # Read from the file and from nowhere else: no header of the request says it.
            info["unfinished"] = r[0] == 2 and bool(r[1] & REPLAY_UNFINISHED_BIT)
            info["early"] = r[0] < 2 and bool(r[1] & REPLAY_UNFINISHED_BIT)
    for port in range(4):
        p = settings + 0x98 + port * 0x5C
        character, slot = body[p], body[p + 1]
        if slot not in (0, 1) or character >= REPLAY_CHARACTER_LIMIT:
            continue
        icon = replay_icon(character)
        info["ports"].append({"port": port, "name": names[port], "character": character, "icon": icon,
                              "group": replay_group(icon), "colour": body[p + 0x06], "team": body[p + 0x0B],
                              "cpu": slot == 1})
    if not info["ports"]:
        raise ReplayError("the replay has no players")
    seconds = info["result"]["seconds"] if info["result"] else -1
    info["seconds"] = seconds if seconds >= 0 else info["frames"] // 60
    return info


def replay_inflate(packed):
    engine = zlib.decompressobj()
    try:
        data = engine.decompress(packed, REPLAY_FILE_MAX + 1)
    except zlib.error:
        raise ReplayError("the body is not zlib data") from None
    if len(data) > REPLAY_FILE_MAX:
        raise ReplayError(f"the replay is over {REPLAY_FILE_MAX} bytes when unpacked", 413)
    if not engine.eof or engine.unused_data:
        raise ReplayError("the zlib data is cut short or has other bytes after it")
    return data


def replay_numbers(text, most, limit=64):
    parts = [part.strip() for part in text.split(",") if part.strip()]
    if not parts or len(parts) > limit or not all(re.fullmatch(r"[0-9]{1,3}", part) for part in parts):
        return None
    values = [int(part) for part in parts]
    return values if all(value <= most for value in values) else None


def replay_time(text):
    if re.fullmatch(r"[0-9]{1,12}", text):
        return int(text), 1
    try:
        day = datetime.date.fromisoformat(text) if re.fullmatch(r"[0-9]{4}-[0-9]{2}-[0-9]{2}", text) else None
    except ValueError:
        day = None
    if not day:
        return None
    return int(datetime.datetime(day.year, day.month, day.day, tzinfo=datetime.timezone.utc).timestamp()), 86400


def replay_sync_folder(folder):
    """Has a folder's entries (a file renamed into it, a folder made in it) on the disk before it
    returns, where the platform can do that for a folder: not on Windows, where replay_place asks
    for the same thing in the rename itself. A volume that cannot do it is not an error."""
    if os.name == "nt":
        return
    try:
        handle = os.open(folder, os.O_RDONLY)
    except OSError:
        return
    try:
        os.fsync(handle)
    except OSError:
        pass
    finally:
        os.close(handle)


def replay_place(part, path):
    """Renames a written and fsynced file into its place, with the new name on the disk before
    this returns: on Windows a rename that waits for the disk (MOVEFILE_WRITE_THROUGH), elsewhere
    the rename and then an fsync of the folder."""
    if os.name == "nt":
        try:
            import ctypes
            kernel = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel.MoveFileExW.argtypes = [ctypes.c_wchar_p, ctypes.c_wchar_p, ctypes.c_uint32]
            kernel.MoveFileExW.restype = ctypes.c_int
            if kernel.MoveFileExW(part, path, 0x1 | 0x8):   # REPLACE_EXISTING | WRITE_THROUGH
                return
        except (ImportError, OSError, AttributeError):
            pass
        return os.replace(part, path)   # the plain rename, which also says why when it cannot be done
    os.replace(part, path)
    replay_sync_folder(os.path.dirname(path))


def replay_term(term):
    exact = len(term) >= 2 and term[0] == '"' and term[-1] == '"'
    text = (term[1:-1].strip() if exact else term).casefold()
    return ("p.name_key = ?" if exact else "instr(p.name_key, ?) > 0"), text


class ReplayLibrary:
    """Every online room's replays: one file a replay under `folder` (two-letter folder, then the
    replay's id), one row a replay in subspace-replays.db under `data`. Every game has its own id
    and link; a room holds the id of its next game from its creation (reserve_id), and the upload is
    stored under it. Nothing is saved by the server itself: a replay of any mode goes
    unsaved_seconds after its upload unless someone saves it, and its id is then free again. A
    row's n is never given twice, and with "uploaded" tells two games apart that had the same id."""

    COLUMNS = ("n, id, match_id, game_id, mode, uploaded, saved, saved_by, saved_at, size, raw_size, sha256, "
               "players, teams, stage, stage_frame, frames, seconds, file_time, result, room, unfinished, disputed")

    def __init__(self, data, folder, unsaved_seconds=REPLAY_UNSAVED_SECONDS, reserve=REPLAY_RESERVE, cap=0,
                 per_minute=REPLAY_UPLOADS_PER_MINUTE, clock=time.time,
                 room_attempts=REPLAY_ROOM_ATTEMPTS_PER_MINUTE, gets_per_minute=REPLAY_GETS_PER_MINUTE,
                 search_seconds=REPLAY_SEARCH_SECONDS, saves_per_minute=REPLAY_SAVES_PER_MINUTE, origin=None,
                 id_alphabet=REPLAY_ID_ALPHABET, saves_per_hour=REPLAY_SAVES_PER_HOUR):
        """Opens the database and looks for the volume's marker; reconcile() (one stat a row and a
        walk of the folder) is for the caller to run on another thread once it is listening."""
        self.folder = os.path.abspath(folder)
        self.unsaved_seconds, self.reserve, self.cap, self.per_minute = unsaved_seconds, reserve, cap, per_minute
        self.room_attempts, self.gets_per_minute, self.search_seconds = room_attempts, gets_per_minute, search_seconds
        self.saves_per_minute, self.saves_per_hour = saves_per_minute, saves_per_hour
        self.save_read_seconds = REPLAY_READ_SECONDS
        self.new_saves = collections.deque()    # the times of the last hour's first saves, all addresses
        self.ceiling_logged, self.ceiling_refused = None, 0
        self.reserved = {}          # room -> the id held for its next game; no row, no file yet
        # `reserving` guards reserved, drawn and row_ids: memory only, never held over the disk or
        # the database, so a room path (which holds its rooms' lock) may take it.
        self.reserving = threading.Lock()
        self.disputes = collections.OrderedDict()   # id -> True (disputed) / False, not written to its row yet
        self.drawn = set()          # ids an upload drew for itself (new_id) until its claim ends
        self.row_ids = set()        # the ids that have a row, kept beside the table (ids_reload)
        if origin and not REPLAY_ORIGIN_PATTERN.fullmatch(origin.rstrip("/")):
            raise ValueError(f"the public origin {origin!r} is not http(s)://host[:port]")
        self.origin = origin.rstrip("/") if origin else None    # else a link's origin is the request's Host
        if not id_alphabet or set(id_alphabet) - set(REPLAY_ID_ALPHABET):
            raise ValueError(f"the id alphabet {id_alphabet!r} has characters outside {REPLAY_ID_ALPHABET}")
        self.id_alphabet = id_alphabet                           # shorter in tests only, to see an id used again
        self.clock = clock
        self.lock = threading.RLock()
        self.claims = {}            # (room, match, game) -> {"id", "done": Event} while a first upload is stored
        self.freed = collections.OrderedDict()   # id -> (n, uploaded) of the last replay the sweep took it from
        self.recent = collections.deque()
        self.attempts = {}          # room -> the times of its PUTs of the last minute
        self.gets = {}              # address -> the times of its GETs of the last minute
        self.saves = {}             # address -> the times of its saves of the last minute
        self.repeats = {}           # address -> the times of its saves of replays that were saved already
        self.friends_puts = {}      # address -> the times of the PUTs of the With Friends rooms it registered
        self.limits = threading.Lock()
        self.saving = {}            # replay id -> how many counted saves of it are being served now
        self.saving_done = threading.Condition(self.limits)
        self.warned = None
        self.volume_missing = None  # why uploads, the sweep and the missing marks are off, or None
        self.recheck_after = 0
        self.closed = False
        os.makedirs(self.folder, exist_ok=True)
        self.marker = os.path.join(self.folder, REPLAY_MARKER)
        self.path = os.path.join(data, "subspace-replays.db")
        self.db = sqlite3.connect(self.path, check_same_thread=False)
        # WAL: a search reads on its own connection while an upload or the sweep writes.
        self.journal = self.db.execute("PRAGMA journal_mode=WAL").fetchone()[0]
        # FULL, said here and not left to the build's default: a commit has the write-ahead log on
        # the disk before it returns, so a save or an upload that was answered is still there
        # after the machine stops. The answer is written only after the commit (save, store).
        self.db.execute("PRAGMA synchronous=FULL")
        level = self.db.execute("PRAGMA synchronous").fetchone()[0]
        self.synchronous = {0: "off", 1: "normal", 2: "full", 3: "extra"}.get(level, str(level))
        self.db.executescript("""
            CREATE TABLE IF NOT EXISTS replay_meta (
                name TEXT PRIMARY KEY,
                value TEXT NOT NULL
            );
            CREATE TABLE IF NOT EXISTS replays (
                n INTEGER PRIMARY KEY AUTOINCREMENT,
                id TEXT UNIQUE NOT NULL,
                room TEXT NOT NULL,
                match_id TEXT NOT NULL,
                game_id TEXT NOT NULL,
                mode TEXT NOT NULL,
                uploaded INTEGER NOT NULL,
                saved INTEGER NOT NULL DEFAULT 0,
                saved_by TEXT,
                saved_at INTEGER,
                missing INTEGER NOT NULL DEFAULT 0,
                size INTEGER NOT NULL,
                raw_size INTEGER NOT NULL,
                sha256 TEXT NOT NULL,
                players INTEGER NOT NULL,
                teams INTEGER NOT NULL,
                stage INTEGER NOT NULL,
                stage_frame INTEGER NOT NULL,
                frames INTEGER NOT NULL,
                seconds INTEGER NOT NULL,
                file_time INTEGER NOT NULL,
                file_mode INTEGER NOT NULL,
                result TEXT NOT NULL,
                uploader TEXT NOT NULL,
                room_players TEXT NOT NULL DEFAULT '[]',
                link_only INTEGER NOT NULL DEFAULT 0,
                unfinished INTEGER NOT NULL DEFAULT 0,
                disputed INTEGER NOT NULL DEFAULT 0,
                early INTEGER NOT NULL DEFAULT 0,
                UNIQUE (room, match_id, game_id)
            );
            CREATE TABLE IF NOT EXISTS replay_replacing (
                n INTEGER PRIMARY KEY,
                sha256 TEXT NOT NULL,
                fields TEXT NOT NULL,
                at INTEGER NOT NULL
            );
            CREATE TABLE IF NOT EXISTS replay_players (
                replay INTEGER NOT NULL,
                port INTEGER NOT NULL,
                name TEXT NOT NULL,
                name_key TEXT NOT NULL,
                character INTEGER NOT NULL,
                icon INTEGER NOT NULL,
                grp INTEGER NOT NULL,
                colour INTEGER NOT NULL,
                team INTEGER NOT NULL,
                cpu INTEGER NOT NULL,
                member INTEGER,
                PRIMARY KEY (replay, port)
            );
            CREATE INDEX IF NOT EXISTS replays_uploaded ON replays (uploaded, n);
            CREATE INDEX IF NOT EXISTS replays_unsaved ON replays (saved, uploaded);
            CREATE INDEX IF NOT EXISTS replays_mode ON replays (mode, uploaded);
            CREATE INDEX IF NOT EXISTS replays_stage ON replays (stage_frame, uploaded);
            CREATE INDEX IF NOT EXISTS replays_players ON replays (players, uploaded);
            CREATE INDEX IF NOT EXISTS replay_players_name ON replay_players (name_key);
            CREATE INDEX IF NOT EXISTS replay_players_group ON replay_players (grp);
        """)
        self.db.commit()
        # The first slice's table of who may save (player id hashes, accounts). Nothing asks it any
        # more: anyone with the id may save. Its rows are left as they are and go with their replay.
        self.has_members = bool(self.db.execute(
            "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'replay_members'").fetchone())
        self.migrate()
        self.replace_tries = REPLAY_REPLACE_TRIES
        self.ids_reload("the library was opened")
        row = self.db.execute("SELECT value FROM replay_meta WHERE name = 'address_salt'").fetchone()
        if not row:
            row = (secrets.token_hex(16),)
            self.db.execute("INSERT INTO replay_meta (name, value) VALUES ('address_salt', ?)", row)
            self.db.commit()
        self.address_salt = row[0]
        absolute = os.path.abspath(self.path).replace("\\", "/")
        self.uri = "file:" + ("" if absolute.startswith("/") else "///") + urllib.parse.quote(absolute) + "?mode=ro"
        self.total = self.db.execute("SELECT COALESCE(SUM(size), 0) FROM replays WHERE missing = 0").fetchone()[0]
        for row in self.db.execute("SELECT id FROM replays WHERE link_only = 1 ORDER BY n").fetchall():
            log_hide(row[0])
        self.volume_missing = self.volume_check()
        # A replacement that a stop cut in two (replace) is finished or taken back before anything
        # is served; with the volume away it waits for the sweep.
        self.replace_recover("the library was opened")
        count, saved = self.db.execute("SELECT COUNT(*), COALESCE(SUM(saved), 0) FROM replays").fetchone()
        log("replay_library_open", folder=self.folder, db=self.path, journal=self.journal,
            synchronous=self.synchronous, replays=count,
            saved=saved, bytes=self.total, marker=self.marker, volume_missing=self.volume_missing,
            unsaved_seconds=self.unsaved_seconds, saves_per_minute=self.saves_per_minute,
            saves_per_hour=self.saves_per_hour, origin=self.origin,
            ids=f"{REPLAY_ID_LENGTH} of {len(self.id_alphabet)} characters",
            rules="every room's game is stored; nothing is saved by the server; unsaved replays go after "
                  "unsaved_seconds and are reachable by id only (the search lists saved replays); the first "
                  "save of a replay saves it, every later one changes nothing and counts toward no limit")
        if self.journal != "wal" or self.synchronous != "full":
            log("replay_durability_warning", db=self.path, journal=self.journal, synchronous=self.synchronous,
                wanted="journal wal, synchronous full",
                effect="an answered save or upload may not be on the disk if the machine stops")
        if self.volume_missing:
            log("replay_volume_missing", folder=self.folder, marker=self.marker, why=self.volume_missing,
                replays=count, effect="uploads answer 503; no sweep and no missing marks until the marker is back")

    def close(self):
        self.closed = True
        with self.lock:
            self.db.close()

    def file(self, replay_id):
        return os.path.join(self.folder, replay_id[:2], replay_id)

    def migrate(self):
        """A database of an earlier build is taken as it is: no row is removed, no saved row is
        unsaved and no id or file is renamed, so its links and downloads still answer. The first
        slice's (32-hex ids, a replay_members table, no room_players column) rows get their
        room's player names from replay_members; the second build's get the link_only column
        (0: listed). Rows that the second build saved by itself ("ranked set") stay saved; a
        ranked row that is not saved is now an unsaved replay like any other and goes after its
        time. Every step can be run again after a stop in the middle."""
        with self.lock:
            columns = [row[1] for row in self.db.execute("PRAGMA table_info(replays)")]
            row = self.db.execute("SELECT value FROM replay_meta WHERE name = 'schema'").fetchone()
            was = row[0] if row else None
            if (was == REPLAY_SCHEMA and "room_players" in columns and "link_only" in columns and
                    "unfinished" in columns and "disputed" in columns and "early" in columns):
                return
            named = 0
            try:
                if "room_players" not in columns:
                    self.db.execute("ALTER TABLE replays ADD COLUMN room_players TEXT NOT NULL DEFAULT '[]'")
                if "link_only" not in columns:
                    self.db.execute("ALTER TABLE replays ADD COLUMN link_only INTEGER NOT NULL DEFAULT 0")
                # Schema 4: every row of an earlier build is a finished game (0): no file written
                # before this had the unfinished bit. The replay_replacing table is made with the
                # others (CREATE TABLE IF NOT EXISTS above).
                if "unfinished" not in columns:
                    self.db.execute("ALTER TABLE replays ADD COLUMN unfinished INTEGER NOT NULL DEFAULT 0")
                # Schema 5: no game of an earlier build was checked (0). An older server ignores the column.
                if "disputed" not in columns:
                    self.db.execute("ALTER TABLE replays ADD COLUMN disputed INTEGER NOT NULL DEFAULT 0")
                # Schema 6: no file of an earlier build was a first version (0). An older server ignores the
                # column: it keeps a first version as the finished game, and what it stores has a 0 here.
                if "early" not in columns:
                    self.db.execute("ALTER TABLE replays ADD COLUMN early INTEGER NOT NULL DEFAULT 0")
                if self.has_members:
                    lists = {}
                    for n, name in self.db.execute(
                            "SELECT m.replay, m.name FROM replay_members m JOIN replays r ON r.n = m.replay "
                            "WHERE r.room_players = '[]' ORDER BY m.replay, m.slot").fetchall():
                        lists.setdefault(n, []).append(name)
                    for n, names in lists.items():
                        named += self.db.execute("UPDATE replays SET room_players = ? WHERE n = ?",
                                                 (json.dumps(names), n)).rowcount
                self.db.execute("INSERT OR REPLACE INTO replay_meta (name, value) VALUES ('schema', ?)",
                                (REPLAY_SCHEMA,))
                self.db.commit()
            except sqlite3.Error:
                self.db.rollback()
                raise
            rows, saved, old_ids = self.db.execute(
                "SELECT COUNT(*), COALESCE(SUM(saved), 0), COALESCE(SUM(length(id) = 32), 0) FROM replays").fetchone()
            kept = self.db.execute("SELECT COUNT(*) FROM replays WHERE saved = 1 AND saved_by = ?",
                                   (REPLAY_RANKED_SAVER,)).fetchone()[0]
            ranked = self.db.execute("SELECT COUNT(*) FROM replays WHERE saved = 0 AND mode = 'ranked'").fetchone()[0]
        if rows or was or "room_players" not in columns and self.has_members:
            log("replay_library_migrated", db=self.path, schema_was=was, schema=REPLAY_SCHEMA, replays=rows,
                saved=saved, first_slice_ids=old_ids,
                columns_added=[name for name in ("room_players", "link_only") if name not in columns],
                unfinished_column_added="unfinished" not in columns, disputed_column_added="disputed" not in columns,
                early_column_added="early" not in columns,
                room_names_filled=named, ranked_set_saved_kept=kept, ranked_unsaved=ranked,
                members_table="kept, no longer read" if self.has_members else None,
                effect="no row, id or file was removed or renamed and no saved row was unsaved; nothing is "
                       "saved by the server any more: an unsaved ranked row goes after its time like any other")

    def address_hash(self, address):
        """What the log says of an address: the same for one address in this library, not the address."""
        return hashlib.sha256(f"{self.address_salt}\0{address}".encode()).hexdigest()[:12]

    def show(self, n):
        """Under the lock, for the caller to commit: the row whose file is in place becomes
        visible (missing = 0). Nothing else changes: no replay is saved here. 0: nothing changed;
        1: visible."""
        return self.db.execute("UPDATE replays SET missing = 0 WHERE n = ? AND missing = 1", (n,)).rowcount

    def any_file(self):
        with self.lock:
            known = [row[0] for row in self.db.execute("SELECT id FROM replays")]
        return any(os.path.isfile(self.file(replay_id)) for replay_id in known)

    def volume_check(self):
        """None when the replay folder is this library's own volume, else why it is not. The
        folder holds a marker file whose text the database records. With replays in the database
        and no such marker the folder is taken to be the bare mount point (the volume is not
        mounted): nothing is written, removed or marked missing there. A library with no replays
        (or one of before the marker, with at least one of its files in the folder) gets the marker."""
        with self.lock:
            row = self.db.execute("SELECT value FROM replay_meta WHERE name = 'marker'").fetchone()
            recorded = row[0] if row else None
            rows = self.db.execute("SELECT COUNT(*) FROM replays").fetchone()[0]
            try:
                with open(self.marker, "r", encoding="ascii", errors="replace") as source:
                    found = source.read(80).strip() or None
            except OSError:
                found = None
            if recorded and found == recorded:
                return None
            if recorded:
                # Whatever the row count: with an empty library too, a recorded marker that is not in
                # the folder means the volume is not mounted, and uploads must not go to the root disk.
                return ("the marker file is not in the replay folder" if found is None else
                        "the marker file in the replay folder is another library's")
            if rows and not self.any_file():
                return "no marker is recorded and none of the replays' files is in the folder"
            value = found or recorded or secrets.token_hex(16)
            if found is None:
                with open(self.marker, "w", encoding="ascii") as out:
                    out.write(value + "\n")
                    out.flush()
                    os.fsync(out.fileno())
            if recorded != value:
                self.db.execute("INSERT OR REPLACE INTO replay_meta (name, value) VALUES ('marker', ?)", (value,))
                self.db.commit()
            log("replay_volume_marked", marker=self.marker, written=found is None, recorded=recorded != value,
                replays=rows)
            return None

    def volume_refresh(self):
        """Looks for the marker again. True when the volume has just come back."""
        why = self.volume_check()
        was, self.volume_missing = self.volume_missing, why
        if why and why != was:
            log("replay_volume_missing", folder=self.folder, marker=self.marker, why=why,
                effect="uploads answer 503; no sweep and no missing marks until the marker is back")
        elif was and not why:
            log("replay_volume_back", folder=self.folder, marker=self.marker, was=was)
        return bool(was and not why)

    def claimed(self):
        return {claim["id"] for claim in self.claims.values()}

    def mark(self, group, missing):
        """Sets rows (n, id, saved, size) missing or back; a row an upload is writing is left alone."""
        changed = 0
        with self.lock:
            busy = self.claimed()
            for n, replay_id, saved, size in group:
                if replay_id in busy:
                    continue
                shown = 0 if missing else self.show(n)
                if shown or missing and self.db.execute("UPDATE replays SET missing = 1 WHERE n = ? AND missing = 0",
                                                        (n,)).rowcount:
                    self.total += -size if missing else size
                    changed += 1
                    if changed <= REPLAY_LISTED:
                        log("replay_file_missing" if missing else "replay_file_back", id=replay_id, n=n,
                            saved=bool(saved), path=self.file(replay_id))
            self.db.commit()
        return changed

    def reconcile(self):
        """After the start, off the serving threads: a row whose file is gone is marked missing
        (never searched or served, and put back when the file returns); a file with no row is only
        logged, never deleted; <id>.part files, which are this server's own unfinished writes and
        never a replay, are removed. Nothing is marked while the volume is missing."""
        started = time.monotonic()
        if self.volume_missing:
            log("replay_reconcile_skipped", folder=self.folder, why=self.volume_missing)
            return
        with self.lock:
            rows = self.db.execute("SELECT n, id, saved, missing, size FROM replays").fetchall()
        known = {row[1] for row in rows}
        gone, back, strays, stray_bytes, listed, parts = [], [], 0, 0, 0, 0
        for n, replay_id, saved, missing, size in rows:
            present = os.path.isfile(self.file(replay_id))
            if present == bool(missing):
                (back if present else gone).append((n, replay_id, saved, size))
        if gone:
            self.volume_refresh()
            if self.volume_missing:
                log("replay_reconcile_skipped", folder=self.folder, why=self.volume_missing)
                return
        for folder, _, names in os.walk(self.folder):
            for name in names:
                path = os.path.join(folder, name)
                if name in known or path == self.marker:
                    continue
                if REPLAY_PART_PATTERN.fullmatch(name):
                    with self.lock:
                        if name[:-5] in self.claimed():
                            continue
                        try:
                            size = os.path.getsize(path)
                            os.remove(path)
                            parts += 1
                            log("replay_part_removed", path=path, bytes=size,
                                why="an upload's write that did not finish; never a replay")
                        except FileNotFoundError:
                            pass
                        except OSError as error:
                            log("replay_part_not_removed", path=path, error=repr(error))
                    continue
                with self.lock:
                    if self.db.execute("SELECT 1 FROM replays WHERE id = ?", (name,)).fetchone():
                        continue
                strays += 1
                try:
                    stray_bytes += os.path.getsize(path)
                except OSError:
                    pass
                if listed < REPLAY_LISTED:
                    listed += 1
                    log("replay_stray_file", path=path, why="no row for this file; it is left alone")
        marked, returned = self.mark(gone, 1), self.mark(back, 0)
        with self.lock:
            count, saved = self.db.execute("SELECT COUNT(*), COALESCE(SUM(saved), 0) FROM replays").fetchone()
        free = shutil.disk_usage(self.folder).free
        log("replay_library", folder=self.folder, db=self.path, replays=count, saved=saved, bytes=self.total,
            files_missing=marked, files_back=returned, stray_files=strays, stray_bytes=stray_bytes,
            parts_removed=parts, free=free, reserve=self.reserve, cap=self.cap,
            unsaved_seconds=self.unsaved_seconds, uploads_per_minute=self.per_minute,
            room_attempts_per_minute=self.room_attempts, gets_per_minute=self.gets_per_minute,
            saves_per_minute=self.saves_per_minute,
            search_ms=round(self.search_seconds * 1000), ms=round((time.monotonic() - started) * 1000, 1))

    def recheck_missing(self):
        """A missing row whose file is there again is offered again, without a restart."""
        with self.lock:
            rows = self.db.execute("SELECT n, id, saved, size FROM replays WHERE missing = 1 AND n > ? "
                                   "ORDER BY n LIMIT ?", (self.recheck_after, REPLAY_RECHECK_ROWS)).fetchall()
        self.recheck_after = rows[-1][0] if len(rows) == REPLAY_RECHECK_ROWS else 0
        return self.mark([row for row in rows if os.path.isfile(self.file(row[1]))], 0)

    def limited(self, table, name, most):
        """Counts one request of `name`; the count of its last minute when that is `most` already
        (the request is then refused), else 0. most <= 0: no limit."""
        if most <= 0:
            return 0
        now = time.monotonic()
        with self.limits:
            times = table.setdefault(name, collections.deque())
            while times and now - times[0] >= 60:
                times.popleft()
            if len(times) >= most:
                return len(times)
            times.append(now)
            return 0

    def refund(self, table, name):
        """Takes back the last request counted for `name` (limited): it turned out to be one that
        counts toward no limit (a save of a replay that someone else saved a moment before)."""
        with self.limits:
            times = table.get(name)
            if times:
                times.pop()

    def save_begin(self, replay_id, name):
        """Counts a save of a replay that is not saved yet for the address `name` (as limited
        does, against saves_per_minute) and, in the same step, notes that a counted save of this
        replay is being served, until save_end. 0 when counted; else the address's count, which
        is full: the request is then neither counted nor noted."""
        now = time.monotonic()
        with self.limits:
            if self.saves_per_minute > 0:
                times = self.saves.setdefault(name, collections.deque())
                while times and now - times[0] >= 60:
                    times.popleft()
                if len(times) >= self.saves_per_minute:
                    return len(times)
                times.append(now)
            self.saving[replay_id] = self.saving.get(replay_id, 0) + 1
            return 0

    def save_end(self, replay_id):
        with self.saving_done:
            left = self.saving.get(replay_id, 0) - 1
            if left > 0:
                self.saving[replay_id] = left
            else:
                self.saving.pop(replay_id, None)
            self.saving_done.notify_all()

    def save_wait(self, replay_id, seconds):
        """Waits, `seconds` at most, until no counted save of the replay is being served (at
        once when none is). True when none is left."""
        with self.saving_done:
            return self.saving_done.wait_for(lambda: replay_id not in self.saving, seconds)

    def prune_limits(self):
        now = time.monotonic()
        with self.limits:
            for table in (self.attempts, self.gets, self.saves, self.repeats, self.friends_puts):
                for name in [name for name, times in table.items() if not times or now - times[-1] >= 60]:
                    del table[name]

    def space(self, incoming=0):
        """Why an upload of `incoming` bytes cannot be taken (None when it can), and the figures."""
        usage = shutil.disk_usage(self.folder)
        with self.lock:
            total = self.total
        full = None
        if usage.free - incoming < self.reserve:
            full = "free space on the replay volume is under the reserve"
        elif self.cap and total + incoming > self.cap:
            full = "the library is at its size cap"
        figures = {"free": usage.free, "volume": usage.total, "reserve": self.reserve, "library": total,
                   "cap": self.cap}
        level = max(1 - usage.free / usage.total if usage.total else 1.0, total / self.cap if self.cap else 0.0)
        now = time.monotonic()
        if (full or level > REPLAY_WARN_LEVEL) and (self.warned is None or now - self.warned >= REPLAY_WARN_SECONDS):
            self.warned = now
            log("replay_space_warning", level=round(level, 3), refusing=bool(full), why=full, **figures)
        return full, figures

    def stored(self, key):
        """(id, uploaded, saved, missing, n, unfinished, frames, early) of a room's game, or None."""
        return self.db.execute("SELECT id, uploaded, saved, missing, n, unfinished, frames, early FROM replays WHERE "
                               "room = ? AND match_id = ? AND game_id = ?", key).fetchone()

    def have_reply(self, row):
        """The 200 "have" body of a stored row (stored()). "unfinished": true is there only when
        the stored file is an unfinished game's; a finished game's body is as it always was."""
        cut = {"unfinished": True} if row[5] else {}
        if row[2]:
            return {"id": row[0], "have": True, "expires": 0, "saved": True, "uploaded": row[1], **cut}
        return {"id": row[0], "have": True, "expires": row[1] + self.unsaved_seconds, "saved": False,
                "uploaded": row[1], **cut}

    def held(self):
        """The ids rooms hold for their next games."""
        with self.reserving:
            return set(self.reserved.values())

    def id_free(self, replay_id):
        """Under the lock: no row has the id (so never a saved replay's, and an unsaved one's only
        after the sweep removed its file and then its row) and it names no file in the folder (a
        complete file without a row is never written over)."""
        if self.db.execute("SELECT 1 FROM replays WHERE id = ?", (replay_id,)).fetchone():
            return False
        path = self.file(replay_id)
        if os.path.lexists(path) or os.path.lexists(path + ".part"):
            log_limited("replay_id_skipped", id=replay_id, path=path,
                        why="a file of this name with no row is in the folder; it is left alone")
            return False
        return True

    def ids_reload(self, why):
        """Under the lock: row_ids is made the table's ids again (at the start and after a
        rollback, when a row this code added or dropped in memory may not have gone the same way)."""
        ids = {row[0] for row in self.db.execute("SELECT id FROM replays")}
        with self.reserving:
            self.row_ids = ids
        return len(ids)

    def new_id(self):
        """Under the lock: an id that is free (id_free), that no upload is being stored under and
        that no room holds for its next game. None when no such id was drawn. The id stays in
        `drawn` until its claim ends (release), so that no room reserves it meanwhile."""
        busy = self.claimed()
        for _ in range(REPLAY_ID_DRAWS):
            replay_id = "".join(secrets.choice(self.id_alphabet) for _ in range(REPLAY_ID_LENGTH))
            if replay_id in busy or not self.id_free(replay_id):
                continue
            with self.reserving:
                if replay_id in self.drawn or replay_id in self.reserved.values():
                    continue
                self.drawn.add(replay_id)
            return replay_id
        return None

    def reservation(self, room):
        with self.reserving:
            return self.reserved.get(room)

    def reserve_id(self, room, why, link_only=False):
        """The id held for the room's next game: the one it has, else a new one (None when none
        is free; the upload then draws its id itself). A reserved id is not in the library: it
        has no row and no file, and save, page and download answer 404 for it until the game's
        replay is stored under it.
        The caller may hold its rooms' lock: this works in memory only. It never takes the
        library's lock and never asks the database or the replay volume, so a stalled volume or
        a busy library cannot hold a room up. The id is checked against the ids rooms hold, the
        ids uploads drew and the ids that have a row (row_ids); whether a stray file has its
        name is checked at the upload (claim), which then draws another id and logs it."""
        if self.closed:
            return None
        replay_id = None
        with self.reserving:
            had = self.reserved.get(room)
            if had:
                return had
            held = set(self.reserved.values())
            for _ in range(REPLAY_ID_DRAWS):
                drawn = "".join(secrets.choice(self.id_alphabet) for _ in range(REPLAY_ID_LENGTH))
                if drawn not in held and drawn not in self.drawn and drawn not in self.row_ids:
                    replay_id = self.reserved[room] = drawn
                    break
            count = len(self.reserved)
        if replay_id:
            if link_only:
                log_hide(replay_id)
            log("replay_id_reserved", room=room, id=replay_id, why=why, reserved=count)
        else:
            log_limited("replay_id_not_reserved", room=room, asked=why,
                        why=f"{REPLAY_ID_DRAWS} ids drawn from {len(self.id_alphabet)} characters were all in "
                            "use; the upload draws an id")
        return replay_id

    def release_id(self, room, why):
        """The room is gone: the id it held for a game that was never uploaded is free again."""
        with self.reserving:
            replay_id = self.reserved.pop(room, None)
            self.disputes.pop(replay_id, None)      # the id may be another game's next time
            count = len(self.reserved)
        if replay_id:
            log("replay_id_released", room=room, id=replay_id, why=why, reserved=count,
                effect="no replay was stored under it; the id is free")
        return replay_id

    def dispute(self, replay_id, disputed=True):
        """The players' games of this replay did not match (or: that was another replay's game).
        The game is still played, mostly, so there is no row yet: the id is remembered until the
        upload (store). The caller may hold its rooms' lock: the row is written on a thread of its own."""
        if self.closed:
            return
        with self.reserving:
            self.disputes.pop(replay_id, None)
            self.disputes[replay_id] = bool(disputed)
            while len(self.disputes) > REPLAY_DISPUTES_KEPT:
                self.disputes.popitem(last=False)
        threading.Thread(target=self.dispute_apply, args=(replay_id, "the game was checked"), daemon=True).start()

    def dispute_apply(self, replay_id, when):
        """Writes a remembered mark to the replay's row, when it has one. Never raises: an upload
        does not fail for it."""
        try:
            with self.lock:
                with self.reserving:
                    disputed = self.disputes.get(replay_id)
                if disputed is None:
                    return
                row = self.db.execute("SELECT n FROM replays WHERE id = ? AND (missing = 0 OR saved = 1)",
                                      (replay_id,)).fetchone()
                if row:
                    try:
                        self.db.execute("UPDATE replays SET disputed = ? WHERE n = ?", (int(disputed), row[0]))
                        self.db.commit()
                    except sqlite3.Error:
                        self.db.rollback()
                        raise
                if row or not disputed:
                    with self.reserving:
                        if self.disputes.get(replay_id) == disputed:
                            del self.disputes[replay_id]
            if row:
                log("replay_disputed" if when != "the upload" else "replay_dispute_applied", id=replay_id, n=row[0],
                    disputed=disputed, when=when)
            elif disputed:
                log("replay_dispute_waits", id=replay_id, why="its replay is not uploaded yet")
        except Exception as error:
            if not self.closed:
                log_limited("replay_dispute_failed", id=replay_id, error=repr(error))

    def have(self, key, hint=None):
        """The 200 reply when the room's game is stored already and nothing sent now could change
        that, else None. A row an upload is still writing, or an unsaved one whose write never
        finished, is not "stored". A stored FINISHED game is final: 200 whatever is sent. A stored
        UNFINISHED one may be replaced (claim, replace), which the upload's file decides, so its
        body is read: None, unless `hint` (what the request's own headers say of its file:
        (unfinished, frames)) already says it is an unfinished file that is not longer. A hint
        can only bring this "have" on its own sender: nothing is ever stored or replaced on one.
        A SAVED unfinished one whose file is gone from the volume (missing) is read too: the
        upload's bytes may put it back under its id (replace), also with the same frame count.
        A stored FIRST VERSION (early) is read for the same reason: the game's full file replaces it.
        No unfinished file does, so a hint that says so has its "have" at once."""
        with self.lock:
            row = self.stored(key)
            if row and key not in self.claims and (row[2] or not row[3]):
                if row[5] and not (hint and hint[0] and (hint[1] < row[6] if row[3] else hint[1] <= row[6])):
                    return None
                if row[7] and not (hint and hint[0]):
                    return None
                return self.have_reply(row)
        return None

    def claim(self, key, size, may_reserved=True):
        """The first upload of a room's game wins, unless what is stored is an unfinished game or a
        first version that stops at game set (early).
        (201, claim) when this upload is the one to store (the caller ends it with store() or
        release()), or, with claim["replace"] set, the one whose file is compared with the stored
        one (the caller ends it with replace() or release()); (200, reply) when a finished game's
        full file is stored;
        while another upload of it is being stored this one waits a few seconds for that one's end:
        200 when a finished row is there, this upload's own turn when it failed or left an
        unfinished one, 500 when it is still
        not done; (429/503/507, reply) when nothing new is taken. may_reserved False: a new game
        never takes the room's reserved id (a With Friends player who left)."""
        deadline = time.monotonic() + REPLAY_CLAIM_WAIT_SECONDS
        while True:
            with self.lock:
                row = self.stored(key)
                first = self.claims.get(key)
                # A stored unfinished game or first version, and also a SAVED one whose file is gone from
                # the volume (missing): the upload's file may take its place, or put it back, under its id.
                replacing = bool(row and (row[5] or row[7]) and (row[2] or not row[3]))
                if row and not first and (row[2] or not row[3]) and not replacing:
                    return 200, self.have_reply(row)
                if not first:
                    if self.volume_missing:
                        return 503, {"error": "The replay volume is not there", "why": self.volume_missing}
                    full, figures = self.space(size)
                    if full:
                        return 507, {"error": "The replay library is full", "why": f"{full}: {figures}"}
                    if replacing:
                        # The stored row's own id: the sweep, the look at every file and any
                        # other upload of this game leave it alone while this claim is held.
                        # Not counted toward the library's uploads of the minute here: most such
                        # turns end as "have" or 409 and store nothing, as a duplicate of a stored
                        # game always did. replace() counts the one that writes a file (upload_counted).
                        mine = {"id": row[0], "done": threading.Event(), "reserved": False, "stale": None,
                                "stale_id": None, "reused": None,
                                "replace": {"n": row[4], "uploaded": row[1], "frames": row[6], "early": bool(row[7])}}
                        self.claims[key] = mine
                        return 201, mine
                    now = int(self.clock())
                    while self.recent and now - self.recent[0] >= 60:
                        self.recent.popleft()
                    if len(self.recent) >= self.per_minute:
                        return 429, {"error": "Too many replay uploads, try again in a minute",
                                     "why": f"{len(self.recent)} uploads in the last minute, "
                                            f"the limit is {self.per_minute}"}
                    held = (self.db.execute("SELECT COUNT(*) FROM replays WHERE room = ?", (key[0],)).fetchone()[0] +
                            sum(1 for other in self.claims if other[0] == key[0]) - (1 if row else 0))
                    if held >= REPLAY_ROOM_MAX:
                        return 429, {"error": "This room has too many replays",
                                     "why": f"{held} replays of this room are kept, the limit is {REPLAY_ROOM_MAX}"}
                    # The room's reserved id, which its players were told when the game began; an
                    # upload of a room that holds none (none was free then) draws one now.
                    replay_id = self.reservation(key[0]) if may_reserved else None
                    reserved = bool(replay_id)
                    if reserved and replay_id in self.claimed():
                        # Another game of this room is being stored under it at this moment.
                        replay_id, reserved = None, False
                    elif reserved and not self.id_free(replay_id):
                        log("replay_reservation_dropped", room=key[0], id=replay_id, game=key[2],
                            why="the room's reserved id has a row or names a file; a new id is drawn")
                        with self.reserving:
                            if self.reserved.get(key[0]) == replay_id:
                                del self.reserved[key[0]]
                        replay_id, reserved = None, False
                    if not replay_id:
                        replay_id = self.new_id()
                    if not replay_id:
                        return 503, {"error": "No replay id is free, try again later",
                                     "why": f"{REPLAY_ID_DRAWS} ids drawn from {len(self.id_alphabet)} characters "
                                            "were all in use"}
                    was = self.freed.get(replay_id)
                    mine = {"id": replay_id, "done": threading.Event(), "reserved": reserved,
                            "stale": row[4] if row else None, "stale_id": row[0] if row else None,
                            "reused": {"n": was[0], "uploaded": was[1]} if was else None}
                    self.claims[key] = mine
                    self.recent.append(now)
                    return 201, mine
            left = deadline - time.monotonic()
            if left <= 0 or not first["done"].wait(left):
                # 500, not 503: the game tries a 500 again and then gets the "have" answer with the id.
                return 500, {"error": "Another upload of this game is still being stored",
                             "why": f"the first upload ({first['id']}) was not done after "
                                    f"{REPLAY_CLAIM_WAIT_SECONDS} s"}

    def release(self, key, claim):
        with self.lock:
            if self.claims.get(key) is claim:
                del self.claims[key]
        with self.reserving:
            self.drawn.discard(claim["id"])
        claim["done"].set()

    def drop_row(self, n, unsaved_only=False):
        """Removes a replay's rows; with unsaved_only nothing of a saved replay. True when the
        replay's own row went."""
        had = self.db.execute("SELECT id FROM replays WHERE n = ?", (n,)).fetchone()
        gone = self.db.execute("DELETE FROM replays WHERE n = ?" + (" AND saved = 0" if unsaved_only else ""),
                               (n,)).rowcount
        if not gone:
            return False
        if had:
            with self.reserving:
                self.row_ids.discard(had[0])
        tables = [("replay_players", "replay")]
        if self.has_members:
            tables.append(("replay_members", "replay"))
        for table, column in tables:
            self.db.execute(f"DELETE FROM {table} WHERE {column} = ?", (n,))
        return True

    def store(self, packed, data, info, room, match_id, game_id, mode, members, uploader, claim, link_only=False):
        """Stores the upload that holds `claim`. The row goes in first, marked missing; then the
        file is written beside its place and renamed into it; then the row is marked present.
        Nothing is saved here. A stop between the steps leaves a missing unsaved row, which the
        sweep removes when it has no file (with its file in place the next start shows it), and
        at most an <id>.part file, which the next start removes. Once the commit that shows the
        row is done nothing can reach the failure path, which removes the row and the file.
        `members` gives the room's player names, kept on the row for the log and the search;
        nobody's id is kept. link_only: the replay is left out of the search. Returns (status, reply)."""
        key = (room, match_id, game_id)
        replay_id = claim["id"]
        now = int(self.clock())
        path = self.file(replay_id)
        part = path + ".part"
        n = None
        try:
            try:
                by_name = {}
                for member in members:
                    by_name.setdefault(member["name"].casefold(), []).append(member["slot"])
                with self.lock:
                    try:
                        if claim["stale"] is not None and self.db.execute(
                                "SELECT 1 FROM replays WHERE n = ? AND saved = 0 AND missing = 1",
                                (claim["stale"],)).fetchone():
                            self.drop_row(claim["stale"], unsaved_only=True)
                            log("replay_row_replaced", id=claim["stale_id"], by=replay_id, room=room, game=game_id,
                                why="an unsaved row whose file was never written or is gone")
                        n = self.db.execute(
                            "INSERT INTO replays (id, room, match_id, game_id, mode, uploaded, missing, size, "
                            "raw_size, sha256, players, teams, stage, stage_frame, frames, seconds, file_time, "
                            "file_mode, result, uploader, room_players, link_only, unfinished, early) VALUES "
                            "(?, ?, ?, ?, ?, ?, 1, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                            (replay_id, room, match_id, game_id, mode, now, len(packed), len(data),
                             hashlib.sha256(data).hexdigest(), len(info["ports"]), int(info["teams"]), info["stage"],
                             info["stage_frame"], info["frames"], info["seconds"], info["file_time"],
                             info["file_mode"], json.dumps(info["result"]), uploader,
                             json.dumps([member["name"] for member in sorted(members, key=lambda m: m["slot"])]),
                             int(bool(link_only)), int(bool(info.get("unfinished"))), int(bool(info.get("early"))))
                        ).lastrowid
                        with self.reserving:
                            self.row_ids.add(replay_id)
                        for port in info["ports"]:
                            name = "CPU" if port["cpu"] else port["name"]
                            slots = [] if port["cpu"] else by_name.get(name.casefold(), [])
                            self.db.execute(
                                "INSERT INTO replay_players (replay, port, name, name_key, character, icon, grp, "
                                "colour, team, cpu, member) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                                (n, port["port"], name, name.casefold(), port["character"], port["icon"],
                                 port["group"], port["colour"], port["team"], int(port["cpu"]),
                                 slots[0] if len(slots) == 1 else None))
                        self.db.commit()
                    except sqlite3.Error:
                        n = None
                        self.db.rollback()
                        self.ids_reload("an upload's rows were rolled back")
                        raise
                # In this order, each step on the disk before the next and all of it before the
                # caller's 201: the file's bytes (fsync), its name in its folder (replay_place),
                # then the commit that shows the row (synchronous=FULL).
                if not os.path.isdir(os.path.dirname(path)):
                    os.makedirs(os.path.dirname(path), exist_ok=True)
                    replay_sync_folder(self.folder)
                with open(part, "wb") as out:
                    out.write(packed)
                    out.flush()
                    os.fsync(out.fileno())
                replay_place(part, path)
                with self.lock:
                    shown = self.show(n)
                    self.db.commit()
                    # The row is visible from here on: nothing below this line is inside the try.
            except (OSError, sqlite3.Error) as error:
                row_left = None
                dropped = n is None
                with self.lock:
                    try:
                        self.db.rollback()
                        if n is not None:
                            # Never a saved replay's row or file, whatever went wrong.
                            dropped = self.drop_row(n, unsaved_only=True)
                            self.db.commit()
                    except sqlite3.Error as second:
                        row_left = repr(second)
                    try:
                        self.ids_reload("a failed upload's row was removed")
                    except sqlite3.Error:
                        pass    # a row's id missing from row_ids is caught at the upload (claim, id_free)
                for own in ((part, path) if dropped else (part,)):
                    try:
                        os.remove(own)
                    except OSError:
                        pass
                if isinstance(error, OSError) and error.errno == errno.ENOSPC:
                    return 507, {"error": "The replay library is full", "why": "the replay volume has no room left"}
                return 500, {"error": "The replay could not be stored",
                             "why": repr(error) + (f"; its row stays, marked missing: {row_left}" if row_left else
                                                   "" if dropped else "; its row is saved and stays"),
                             "path": path}
            with self.lock:
                if shown:
                    self.total += len(packed)
            # The id is a stored replay's now and no longer the room's reservation for a game to
            # come; the caller has the room reserve its next one (announce).
            with self.reserving:
                used = self.reserved.get(room) == replay_id
                if used:
                    del self.reserved[room]
            self.dispute_apply(replay_id, "the upload")
        finally:
            self.release(key, claim)
        return 201, {"id": replay_id, "expires": now + self.unsaved_seconds, "saved": False, "n": n, "uploaded": now,
                     "reused": claim["reused"], "reserved": claim.get("reserved", False) and used,
                     "link_only": bool(link_only), **({"unfinished": True} if info.get("unfinished") else {})}

    def replace(self, packed, data, info, key, claim, uploader):
        """The upload that holds a claim with "replace" (claim): the room's game is stored as an
        UNFINISHED file, and this one takes its place when it is the finished game, or an
        unfinished file with more frames; or it is stored as a FIRST VERSION (early: it stops at game
        set), and this one takes its place, once, when it is the game's full file. Never a full
        finished file's (claim gives no such turn).
          200 "have": this file is unfinished too and has no more frames, or the stored one is a
               first version and this one is unfinished or another first version; nothing changes.
          409: its names, characters or stage are not the stored row's, or it has fewer frames
               (a first version over an unfinished file: over REPLAY_EARLY_SLACK fewer, for the
               other player's cut can run on past game set), or its result is not the stored first
               version's: it is another game's file, or the two PCs disagree; the stored one stays.
          201 "replaced": the file is the new one under the SAME id and link. saved, saved_by,
               saved_at and link_only stay (a saved partial stays saved) and so does "uploaded",
               the first upload's time: the save's ?uploaded= guard, the download's upload-time
               header and the search cursor of a link already given out stay true, and an unsaved
               replay's expiry is NOT moved (it goes 15 minutes after the first upload, whatever
               replaced it).
        Durable as a first store is, and in this order: the new bytes beside the file (.part,
        fsync); a row in replay_replacing that says which bytes the row is about to describe
        (commit); the rename over the old file (replay_place); the replay's row and the removal of
        that note, in one transaction (commit). A stop before the rename leaves the old file and
        the old row; a stop after it leaves the new file and the note, from which the next start
        (replace_recover) writes the new row: never one's file with the other's row. The rename
        and the row's commit are made under the library's lock, so a download (fetch) never
        returns one's bytes with the other's sizes."""
        replay_id, n = claim["id"], claim["replace"]["n"]
        path = self.file(replay_id)
        part = path + ".part"
        restore = False
        try:
            with self.lock:
                try:
                    # A replacement before this one whose rename was made and whose row was not
                    # written (its commit failed): the file in place is then NOT the one the row
                    # describes. Its row is written from the note first, or the note taken back,
                    # and nothing is compared or written until that is done: a row that says
                    # "unfinished, 900 frames" over the finished file would let a shorter
                    # unfinished file take the finished one's place.
                    pending = "SELECT 1 FROM replay_replacing WHERE n = ?"
                    if self.db.execute(pending, (n,)).fetchone():
                        self.replace_recover("another upload of the game", replay_id)
                        if self.db.execute(pending, (n,)).fetchone():
                            return 500, {"error": "The stored replay is being repaired, try again later",
                                         "why": f"the row of {replay_id} could not be written from the note of the "
                                                "replacement before this one; nothing was compared or written"}
                    read = ("SELECT id, uploaded, saved, missing, n, unfinished, frames, stage, size, early, result "
                            "FROM replays WHERE n = ? AND id = ?")
                    row = self.db.execute(read, (n, replay_id)).fetchone()
                    if row and row[3] and row[2] and (row[5] or row[9]):
                        # Saved, and marked missing: its file was not on the volume when it was
                        # last asked for. Back by now: the row is shown again and the upload is
                        # compared as with any stored file. Still gone: this upload's bytes put
                        # the replay back under its id, when they are that game's (restore).
                        if os.path.isfile(path):
                            if self.show(n):
                                self.total += row[8]
                            self.db.commit()
                            row = self.db.execute(read, (n, replay_id)).fetchone()
                        elif not os.path.isfile(self.marker):
                            return 503, {"error": "The replay volume is not there",
                                         "why": "neither the replay's file nor the volume's marker is in the folder"}
                        else:
                            restore = True
                    ports = self.db.execute("SELECT port, name, character FROM replay_players WHERE replay = ? "
                                            "ORDER BY port", (n,)).fetchall() if row else []
                except sqlite3.Error as error:
                    try:
                        self.db.rollback()
                    except sqlite3.Error:
                        pass
                    return 500, {"error": "The replay could not be stored",
                                 "why": f"{error!r}; the stored file and its row are as they were", "path": path}
            if row and not row[5] and not row[9] and (row[2] or not row[3]):
                # The note's replacement was the finished game: a finished game is final.
                return 200, {**self.have_reply(row), "frames": info["frames"], "stored_frames": row[6],
                             "why": "the finished game is stored (its row was written from the note of the "
                                    "replacement before this one); the stored one stays"}
            if not row or not (row[5] or row[9]) or (row[3] and not restore):
                return 500, {"error": "The stored replay changed while this upload was read, try again",
                             "why": f"row {n} of {replay_id} is no longer a stored unfinished game or first version"}
            cut, early = bool(info.get("unfinished")), bool(info.get("early"))
            figures = {"frames": info["frames"], "stored_frames": row[6]}
            if row[9] and (cut or (early and not restore)):
                return 200, {**self.have_reply(row), **figures,
                             "why": "the stored file is the finished game up to game set; only the game's full file "
                                    "replaces it"}
            if cut and (info["frames"] < row[6] or (info["frames"] == row[6] and not restore)):
                return 200, {**self.have_reply(row), **figures,
                             "why": "an unfinished file with no more frames than the stored one; the stored one stays"}
            mine = [(port["port"], "CPU" if port["cpu"] else port["name"], port["character"])
                    for port in info["ports"]]
            other = ("its stage is not the stored game's" if info["stage"] != row[7] else
                     "its players' names or characters are not the stored game's" if mine != [tuple(p) for p in ports]
                     else f"it ends over {REPLAY_EARLY_SLACK} frames before the stored file"
                     if early and row[5] and info["frames"] + REPLAY_EARLY_SLACK < row[6]
                     else "it has fewer frames than the stored file"
                     if info["frames"] < row[6] and not (early and row[5])
                     else "its result is not the stored game's"
                     if row[9] and self.outcome(info["result"]) != self.outcome(json.loads(row[10])) else None)
            if other:
                return 409, {"error": "This is not the replay of the game stored under this id: " + other +
                                      ". The stored file stays.", "id": replay_id, "why": other, **figures}
            # This upload writes a file: only now is it one of the library's uploads of the minute.
            refused = self.upload_counted()
            if refused:
                return 429, refused
            fields = self.replace_fields(packed, data, info, uploader)
            if restore:
                fields["restore"] = 1   # the row is shown again with the new file (replace_apply)
            noted = placed = False
            try:
                if not os.path.isdir(os.path.dirname(path)):
                    os.makedirs(os.path.dirname(path), exist_ok=True)
                    replay_sync_folder(self.folder)
                with open(part, "wb") as out:
                    out.write(packed)
                    out.flush()
                    os.fsync(out.fileno())
                with self.lock:
                    try:
                        self.db.execute("INSERT OR REPLACE INTO replay_replacing (n, sha256, fields, at) VALUES "
                                        "(?, ?, ?, ?)", (n, fields["sha256"], json.dumps(fields), int(self.clock())))
                        self.db.commit()
                    except sqlite3.Error:
                        self.db.rollback()
                        raise
                    noted = True
                    for attempt in range(max(1, self.replace_tries)):
                        try:
                            replay_place(part, path)
                            break
                        except PermissionError:
                            # Windows: a download has the old file open for the moment it reads it.
                            if attempt + 1 >= max(1, self.replace_tries):
                                raise
                            time.sleep(0.01)
                    placed = True
                    saved = self.replace_apply(n, fields)
                    self.total += len(packed) - (0 if restore else row[8])
            except (OSError, sqlite3.Error) as error:
                left = "the stored file and its row are as they were"
                with self.lock:
                    try:
                        self.db.rollback()
                        if placed:
                            # The new file is in place and its row is not written: the note is
                            # still there, and the row is written from it now or at the next sweep.
                            left = ("the new file is in place; its row " +
                                    ("was written from the note" if self.replace_recover("a replacement's row failed", replay_id)
                                     else "is written from the note at the next sweep"))
                        elif noted:
                            self.db.execute("DELETE FROM replay_replacing WHERE n = ?", (n,))
                            self.db.commit()
                    except sqlite3.Error as second:
                        left += "; " + repr(second)
                if not placed:
                    try:
                        os.remove(part)
                    except OSError:
                        pass
                if isinstance(error, OSError) and error.errno == errno.ENOSPC:
                    return 507, {"error": "The replay library is full", "why": "the replay volume has no room left"}
                return 500, {"error": "The replay could not be stored", "why": f"{error!r}; {left}", "path": path}
            self.dispute_apply(replay_id, "the upload")
        finally:
            self.release(key, claim)
        return 201, {"id": replay_id, "expires": 0 if saved else row[1] + self.unsaved_seconds, "saved": bool(saved),
                     "n": n, "uploaded": row[1], "replaced": True, **({"unfinished": True} if cut else {}),
                     "was": {"frames": row[6], "bytes": row[8], **({"missing": True} if restore else {})}}

    @staticmethod
    def outcome(result):
        """What two files of one game must agree on: win or draw, and who won."""
        return (result["kind"], result["winners"]) if result else None

    def upload_counted(self):
        """Counts one upload that writes a file toward the library's uploads of the minute
        (per_minute, all rooms together). The 429 body when the minute is full already, and then
        nothing is counted; else None."""
        with self.lock:
            now = int(self.clock())
            while self.recent and now - self.recent[0] >= 60:
                self.recent.popleft()
            if len(self.recent) >= self.per_minute:
                return {"error": "Too many replay uploads, try again in a minute",
                        "why": f"{len(self.recent)} uploads in the last minute, the limit is {self.per_minute}"}
            self.recent.append(now)
        return None

    def settle(self, replay_id, why):
        """Under the lock, before a replay's row is read for an answer: a replacement of it whose
        rename was made and whose row was not written (replace) has its row written from the
        note now, so the row that is answered from is the one of the file in place."""
        try:
            if self.db.execute("SELECT 1 FROM replay_replacing p JOIN replays r ON r.n = p.n WHERE r.id = ?",
                               (replay_id,)).fetchone():
                self.replace_recover(why)
        except sqlite3.Error:
            pass    # answered from the row as it is; the sweep tries again

    @staticmethod
    def replace_fields(packed, data, info, uploader):
        """What a replay's row says of its file: the columns a replacement writes (replace_apply)."""
        return {"size": len(packed), "raw_size": len(data), "sha256": hashlib.sha256(data).hexdigest(),
                "players": len(info["ports"]), "teams": int(info["teams"]), "stage": info["stage"],
                "stage_frame": info["stage_frame"], "frames": info["frames"], "seconds": info["seconds"],
                "file_time": info["file_time"], "file_mode": info["file_mode"],
                "result": json.dumps(info["result"]), "unfinished": int(bool(info.get("unfinished"))),
                "early": int(bool(info.get("early"))), "uploader": uploader}

    def replace_apply(self, n, fields):
        """Under the lock: the replay's row is made the new file's and the note of the replacement
        goes, in one transaction. What is the game's and not the file's stays: id, room, match,
        game, mode, uploaded, saved, saved_by, saved_at, link_only, missing, the players' rows
        (their names and characters were compared, replace). Returns the row's saved."""
        names = ("size", "raw_size", "sha256", "players", "teams", "stage", "stage_frame", "frames", "seconds",
                 "file_time", "file_mode", "result", "unfinished", "uploader")
        try:
            # A note an older server left has no "early": it knew no first versions.
            self.db.execute("UPDATE replays SET " + ", ".join(name + " = ?" for name in names) +
                            ", early = ? WHERE n = ?",
                            (*(fields[name] for name in names), fields.get("early", 0), n))
            if fields.get("restore"):
                # The row was a saved replay's whose file was gone: its file is in place again.
                self.show(n)
            self.db.execute("DELETE FROM replay_replacing WHERE n = ?", (n,))
            saved = self.db.execute("SELECT saved FROM replays WHERE n = ?", (n,)).fetchone()
            self.db.commit()
        except sqlite3.Error:
            self.db.rollback()
            raise
        return saved[0] if saved else 0

    def replace_recover(self, why, own=None):
        """A replacement that was stopped half way (the process killed, the row's commit failing):
        for each note in replay_replacing the file in place is read. It is the note's bytes: the
        rename was made, and the row is now written from the note. It is not: the rename was never
        made, the old file and row are whole, and only the note goes (the .part beside it is
        removed by the look at every file). Nothing is done while the volume is away or for a row
        an upload holds at this moment. Returns how many rows were written."""
        written = 0
        with self.lock:
            try:
                notes = self.db.execute("SELECT n, sha256, fields FROM replay_replacing").fetchall()
            except sqlite3.Error:
                return 0
            if not notes or self.volume_missing:
                return 0
            busy = self.claimed()
            for n, digest, fields in notes:
                row = self.db.execute("SELECT id, size, missing, frames FROM replays WHERE n = ?", (n,)).fetchone()
                if row and row[0] in busy and row[0] != own:
                    continue
                outcome, found = "taken back", None
                if row:
                    try:
                        with open(self.file(row[0]), "rb") as source:
                            found = hashlib.sha256(replay_inflate(source.read())).hexdigest()
                    except FileNotFoundError:
                        if not os.path.isfile(self.marker):
                            continue    # the volume went: looked at again when it is back
                    except ReplayError:
                        pass
                    except OSError:
                        continue
                try:
                    if row and found == digest:
                        values = json.loads(fields)
                        self.replace_apply(n, values)
                        if not row[2]:
                            self.total += values["size"] - row[1]
                        elif values.get("restore"):
                            self.total += values["size"]
                        outcome = "finished"
                        written += 1
                    else:
                        self.db.execute("DELETE FROM replay_replacing WHERE n = ?", (n,))
                        self.db.commit()
                except (sqlite3.Error, ValueError, KeyError) as error:
                    try:
                        self.db.rollback()
                    except sqlite3.Error:
                        pass
                    log_limited("replay_replace_not_recovered", n=n, id=row[0] if row else None, error=repr(error))
                    continue
                log("replay_replace_recovered", n=n, id=row[0] if row else None, outcome=outcome, when=why,
                    why="the file in place is the new one: its row was written from the note" if outcome == "finished"
                    else "the file in place is the old one (or its row is gone): the row was left as it is",
                    old_frames=row[3] if row else None)
        return written

    def saved_already(self, replay_id):
        """Read only: {"n", "uploaded", "by", "mode", "unfinished"} of the replay when it is saved, else None
        (unsaved, not stored, no such id). What a save request is asked first, before any limit
        counts it: one game is saved once, and a save of a saved replay is only answered."""
        with self.lock:
            self.settle(replay_id, "a save")
            row = self.db.execute("SELECT n, uploaded, saved_by, mode, unfinished FROM replays WHERE id = ? AND "
                                  "saved = 1", (replay_id,)).fetchone()
        return {"n": row[0], "uploaded": row[1], "by": row[2], "mode": row[3],
                "unfinished": bool(row[4])} if row else None

    def save(self, replay_id, uploaded=None):
        """Anyone who has the id saves the replay, once it is stored: no credential is asked for.
        One game is saved once: the first save writes the row (saved, by whom, when) and has its
        commit on the disk before this returns; for a replay that is saved already nothing is
        written and nothing is counted ("first": False), whoever asks and however often.
        404 when no stored replay has the id (never uploaded, write not finished, swept).
        `uploaded`, when the caller gives it, is the upload time of the game it means: 409 when
        the id now belongs to a game of another time (the first one was swept and the id given
        out again). 429 when the whole library's new saves of the last hour are at saves_per_hour
        (a brake on mass saving; saving a replay again never counts). Never refused for space:
        nothing is written but the row."""
        now = int(self.clock())
        with self.lock:
            self.settle(replay_id, "a save")
            row = self.db.execute("SELECT n, saved, saved_by, uploaded, missing, mode, unfinished FROM replays "
                                  "WHERE id = ?", (replay_id,)).fetchone()
            if not row or (row[4] and not row[1]):
                return 404, {"error": "No such replay; it is not on the server yet or it was removed",
                             "why": "its file is not stored" if row else
                                    "no row has this id" + (" (a room holds it for a game not uploaded yet)"
                                                            if replay_id in self.held() else "")}
            if uploaded is not None and uploaded != row[3]:
                return 409, {"error": "This link now belongs to another game", "uploaded": row[3],
                             "why": f"asked for the game uploaded at {uploaded}; the id's game is of {row[3]}"}
            if not row[1]:
                # Saved replays are never deleted, so nothing is saved that has no file: the file
                # is looked for here, and not only the row's mark (which the look at every file
                # after a start sets late, on another thread). A row left without its file (a
                # sweep stopped half way by an older server, a file removed by hand) is marked
                # missing and answers as removed; the sweep takes it at its time.
                if not os.path.isfile(self.file(replay_id)):
                    if not os.path.isfile(self.marker):
                        return 503, {"error": "The replay library is not available right now, try again later",
                                     "why": "neither the replay's file nor the volume's marker is in the folder"}
                    try:
                        if self.db.execute("UPDATE replays SET missing = 1 WHERE n = ? AND saved = 0 AND "
                                           "missing = 0", (row[0],)).rowcount:
                            self.total -= self.db.execute("SELECT size FROM replays WHERE n = ?",
                                                          (row[0],)).fetchone()[0]
                        self.db.commit()
                    except sqlite3.Error:
                        self.db.rollback()
                        raise
                    log("replay_file_missing", id=replay_id, n=row[0], saved=False, path=self.file(replay_id),
                        why="found gone at a save; the replay was not saved")
                    return 404, {"error": "No such replay; it is not on the server yet or it was removed",
                                 "why": "its row is there and its file is not"}
                clock = time.monotonic()
                while self.new_saves and clock - self.new_saves[0] >= 3600:
                    self.new_saves.popleft()
                if 0 < self.saves_per_hour <= len(self.new_saves):
                    self.ceiling_refused += 1
                    if self.ceiling_logged is None or clock - self.ceiling_logged >= 60:
                        log("replay_save_ceiling", status=429, new_saves_last_hour=len(self.new_saves),
                            limit=self.saves_per_hour, refused_since_last_line=self.ceiling_refused, id=replay_id,
                            effect="no replay is newly saved until the hour's count falls; replays already saved "
                                   "and uploads are not affected; unsaved replays still go after their time")
                        self.ceiling_logged, self.ceiling_refused = clock, 0
                    return 429, {"error": "Too many replays were saved in the last hour, try again later",
                                 "why": f"{len(self.new_saves)} new saves in the last hour, all addresses together; "
                                        f"the limit is {self.saves_per_hour}", "ceiling": True}
                try:
                    self.db.execute("UPDATE replays SET saved = 1, saved_by = ?, saved_at = ? WHERE n = ? AND "
                                    "saved = 0", (REPLAY_LINK_SAVER, now, row[0]))
                    # The caller answers 200 only after this has returned.
                    self.db.commit()
                except sqlite3.Error:
                    self.db.rollback()
                    raise
                self.new_saves.append(clock)
        return 200, {"saved": True, "by": row[2] if row[1] else REPLAY_LINK_SAVER, "first": not row[1],
                     "n": row[0], "uploaded": row[3], "mode": row[5], "unfinished": bool(row[6])}

    def describe(self, replay_id):
        """What the replay's page shows, or None when no stored replay has the id. A saved replay
        whose file is not there now is still described ("missing": True): it was not removed."""
        with self.lock:
            self.settle(replay_id, "the replay's page")
            row = self.db.execute(
                "SELECT n, id, mode, uploaded, saved, saved_by, saved_at, raw_size, stage, seconds, teams, "
                "file_time, result, game_id, missing, unfinished, frames, disputed FROM replays WHERE id = ? AND "
                "(missing = 0 OR saved = 1)",
                (replay_id,)).fetchone()
            if not row:
                return None
            ports = self.db.execute("SELECT port, name, icon, team, cpu FROM replay_players WHERE replay = ? "
                                    "ORDER BY port", (row[0],)).fetchall()
        return {"missing": bool(row[14]), "unfinished": bool(row[15]), "frames": row[16], "disputed": bool(row[17]),
                "n": row[0], "id": row[1], "mode": row[2], "uploaded": row[3], "saved": bool(row[4]),
                "saved_by": row[5], "saved_at": row[6], "file_size": row[7], "stage": row[8], "seconds": row[9],
                "teams": bool(row[10]), "file_time": row[11], "result": json.loads(row[12]), "game": row[13],
                "expires": None if row[4] else row[3] + self.unsaved_seconds,
                "ports": [{"port": port[0], "name": port[1], "icon": port[2], "team": port[3], "cpu": bool(port[4])}
                          for port in ports]}

    def search(self, query):
        """The list of SAVED replays, and of nothing else: every filter, order and page narrows
        that list. An unsaved replay is never in it, whatever is asked (saved=0 gives an empty
        list, and there is no option that adds the unsaved ones): it answers by its id only (its
        page, its download, its save), and so does a link-only replay, saved or not."""
        def first(name):
            return (query.get(name) or [""])[0].strip()

        where, args = ["r.saved = 1", "r.missing = 0", "r.link_only = 0"], []
        mode = first("mode")
        if mode:
            if mode not in REPLAY_MODES:
                return 400, {"error": "mode is casual, ranked or private"}
            where.append("r.mode = ?")
            args.append(mode)
        for name, column, most in (("players", "r.players", 4), ("stage", "r.stage_frame", 255)):
            if first(name):
                values = replay_numbers(first(name), most)
                if values is None:
                    return 400, {"error": f"{name} is a number or numbers with commas between, at most {most}"}
                where.append(f"{column} IN ({','.join('?' * len(values))})")
                args += values
        low, high = first("from"), first("to")
        if low and high and replay_time(low) and replay_time(high) and replay_time(high)[0] < replay_time(low)[0]:
            low, high = high, low
        for text, compare, is_end in ((low, "r.uploaded >= ?", False), (high, "r.uploaded < ?", True)):
            if text:
                value = replay_time(text)
                if not value:
                    return 400, {"error": "from and to are unix seconds or YYYY-MM-DD (UTC)"}
                where.append(compare)
                args.append(value[0] + (value[1] if is_end else 0))
        # saved= is still read, for the clients that send it: 1 is the whole list, and 0 is no
        # row at all (beside "r.saved = 1" above), as if no unsaved replay were on the server.
        saved = first("saved").lower()
        if saved:
            if saved not in ("0", "1", "false", "true"):
                return 400, {"error": "saved is 1 or 0"}
            where.append("r.saved = ?")
            args.append(int(saved in ("1", "true")))
        disputed = first("disputed").lower()
        if disputed:
            if disputed not in ("0", "1", "false", "true"):
                return 400, {"error": "disputed is 1 or 0"}
            where.append("r.disputed = ?")
            args.append(int(disputed in ("1", "true")))
        terms = [term.strip() for term in first("name").split(",")]
        terms = [replay_term(term) for term in terms if term and replay_term(term)[1]]
        if len(terms) > REPLAY_TERMS_MAX or any(len(text) > 64 for _, text in terms):
            return 400, {"error": f"name takes at most {REPLAY_TERMS_MAX} names of at most 64 characters"}
        for clause, text in terms:
            where.append(f"EXISTS (SELECT 1 FROM replay_players p WHERE p.replay = r.n AND {clause})")
            args.append(text)
        if first("character"):
            icons = replay_numbers(first("character"), 255, 8)
            if icons is None:
                return 400, {"error": "character is up to 8 icon numbers with commas between"}
            # The browser's rule (ReplayBrowser.cpp MatchesCharacters): a character given twice asks
            # for two of it; with names, each name is looked for as one of the characters.
            picked = collections.Counter(replay_group(icon) for icon in icons)
            marks = ",".join("?" * len(picked))
            count = "(SELECT COUNT(*) FROM replay_players p WHERE p.replay = r.n AND p.grp = ?)"
            line_up = any(wanted > 1 for wanted in picked.values())
            if line_up:
                for group, wanted in picked.items():
                    if wanted > 1:
                        where.append(f"{count} >= ?")
                        args += [group, wanted]
                    else:
                        where.append(f"(r.players < ? OR {count} >= 1)")
                        args += [len(icons), group]
            if terms:
                found = []
                for clause, text in terms:
                    found.append(f"EXISTS (SELECT 1 FROM replay_players p WHERE p.replay = r.n AND "
                                 f"p.grp IN ({marks}) AND {clause})")
                    args += [*picked, text]
                where.append(f"({' + '.join(found)}) >= ?")
                args.append(min(len(terms), len(icons)))
            elif not line_up:
                where.append(f"EXISTS (SELECT 1 FROM replay_players p WHERE p.replay = r.n AND p.grp IN ({marks}))")
                args += list(picked)
        order = first("order") or "newest"
        if order not in ("newest", "oldest"):
            return 400, {"error": "order is newest or oldest"}
        after = first("after")
        if after:
            # A cursor is the row's upload time and its id, both of which the row shows anyway.
            # Never its row number: that counts every upload, so two listed rows' numbers would
            # tell how many replays between them are unsaved or link-only. The older cursor
            # (<uploaded>.<row number>) is refused, not read: read, it could be used to find a
            # listed row's number by asking again and again.
            cursor = re.fullmatch(r"([0-9]{1,12})\.(" + REPLAY_ID_TEXT + ")", after)
            if not cursor:
                return 400, {"error": "after is the cursor of the last row of the page before"}
            # The list's order is unchanged (upload time, then the order of arrival): the place
            # of the cursor's row among those of its second is looked up here from its id, and
            # only a listed row's is (an id that is no listed replay's stands for no place: the
            # page then starts at the next second).
            place = "(SELECT c.n FROM replays c WHERE c.id = ? AND c.saved = 1 AND c.link_only = 0)"
            where.append(f"(r.uploaded < ? OR (r.uploaded = ? AND r.n < {place}))" if order == "newest" else
                         f"(r.uploaded > ? OR (r.uploaded = ? AND r.n > {place}))")
            args += [int(cursor[1]), int(cursor[1]), cursor[2]]
        limit = first("limit") or str(REPLAY_SEARCH_DEFAULT)
        if not re.fullmatch(r"[0-9]{1,6}", limit):
            return 400, {"error": f"limit is a number, at most {REPLAY_SEARCH_MAX}"}
        limit = max(1, min(REPLAY_SEARCH_MAX, int(limit)))
        way = "DESC" if order == "newest" else "ASC"
        columns = ", ".join("r." + column for column in self.COLUMNS.split(", "))
        # A search reads on a connection of its own, read-only and outside the library's lock, so
        # it never holds up an upload, a save or the sweep; one that runs past its time is stopped.
        deadline = time.monotonic() + self.search_seconds
        db = sqlite3.connect(self.uri, uri=True, timeout=1, check_same_thread=False)
        try:
            db.set_progress_handler(lambda: 1 if time.monotonic() >= deadline else 0, 50)
            rows = db.execute(f"SELECT {columns} FROM replays r WHERE {' AND '.join(where)} "
                              f"ORDER BY r.uploaded {way}, r.n {way} LIMIT ?", (*args, limit)).fetchall()
            ports = {}
            if rows:
                for port in db.execute(
                        "SELECT replay, port, name, character, icon, grp, colour, team, cpu FROM replay_players "
                        f"WHERE replay IN ({','.join('?' * len(rows))}) ORDER BY replay, port",
                        [row[0] for row in rows]):
                    ports.setdefault(port[0], []).append(
                        {"port": port[1], "name": port[2], "character": port[3], "icon": port[4],
                         "group": port[5], "colour": port[6], "team": port[7], "cpu": bool(port[8])})
        except sqlite3.OperationalError as error:
            if time.monotonic() < deadline:
                raise
            return 503, {"error": "The search took too long; try a narrower one",
                         "why": f"stopped after {round(self.search_seconds * 1000)} ms ({error})"}
        finally:
            db.close()
        # A ranked match id holds the room's code, and the code is all a watcher's ticket asks for:
        # rows carry "set", the same for every game of one match, in place of the match id.
        return 200, [{"id": row[1], "set": hashlib.sha256(f"{row[20]}\0{row[2]}".encode()).hexdigest()[:16],
                      "gameId": row[3], "mode": row[4], "uploaded": row[5],
                      "expires": None if row[6] else row[5] + self.unsaved_seconds, "saved": bool(row[6]),
                      "saved_by": row[7], "saved_at": row[8], "size": row[9], "file_size": row[10],
                      "sha256": row[11], "players": row[12], "teams": bool(row[13]), "stage": row[14],
                      "stage_frame": row[15], "frames": row[16], "seconds": row[17], "file_time": row[18],
                      "result": json.loads(row[19]), "ports": ports.get(row[0], []),
                      # Only on an unfinished game's row: a finished game's row is as it always was.
                      **({"unfinished": True} if row[21] else {}), **({"disputed": True} if row[22] else {}),
                      "cursor": f"{row[5]}.{row[1]}"} for row in rows]

    def fetch(self, replay_id):
        """(the bytes as stored, the .sse's size, the upload time, the players' names) or None. The row is looked at
        again after the file was read: when the sweep took the replay in between (and the id may
        by now be another game's, with another file), nothing is returned, so the bytes are
        always the ones of the game whose upload time goes with them. The same look tells a file
        that was replaced meanwhile (an unfinished game's by the finished one, replace): the row's
        hash is then another, and the file is read again, so the bytes and the size always go together."""
        for _ in range(4):
            found = self.fetch_once(replay_id)
            if found != "replaced":
                return found
        log_limited("replay_download_raced", id=replay_id, why="the replay's file was replaced at every read")
        return None

    def fetch_once(self, replay_id):
        with self.lock:
            row = self.db.execute("SELECT n, raw_size, size, uploaded, sha256 FROM replays WHERE id = ? AND "
                                  "missing = 0", (replay_id,)).fetchone()
        if not row:
            return None
        try:
            with open(self.file(replay_id), "rb") as source:
                data = source.read()
        except FileNotFoundError:
            # One file gone is a missing file; the marker gone too is the volume gone, and then
            # no row is marked. The sweep offers the replay again when its file is back.
            self.volume_refresh()
            if self.volume_missing:
                return None
            with self.lock:
                marked = self.db.execute("UPDATE replays SET missing = 1 WHERE n = ? AND missing = 0",
                                         (row[0],)).rowcount
                if marked:
                    self.total -= row[2]
                self.db.commit()
            if marked:
                log("replay_file_missing", id=replay_id, n=row[0], path=self.file(replay_id),
                    why="found gone at a download")
            return None
        with self.lock:
            still = self.db.execute("SELECT sha256 FROM replays WHERE n = ? AND id = ? AND missing = 0",
                                    (row[0], replay_id)).fetchone()
            if still and still[0] != row[4]:
                return "replaced"
            if still and self.db.execute("SELECT 1 FROM replay_replacing WHERE n = ?", (row[0],)).fetchone():
                # A replacement whose row was not written (its commit failed): the file read may
                # be the new one under the old row. The row is written from the note now, or the
                # note goes, and the file is read again.
                self.replace_recover("a download")
                return "replaced"
            names = [("CPU" if cpu else name) for name, cpu in self.db.execute(
                "SELECT name, cpu FROM replay_players WHERE replay = ? ORDER BY port", (row[0],))] if still else []
        if not still:
            log("replay_download_raced", id=replay_id, n=row[0], uploaded=row[3],
                why="the replay was removed while its file was read; nothing was sent")
            return None
        return data, row[1], row[3], names

    def sweep(self):
        """The only automatic deletion: unsaved replays older than unsaved_seconds. A saved replay
        is never touched. One replay at a time, under the lock a save takes: the row is marked
        missing first (committed: no save can take it from then on), then the file goes, then
        the row, and the row only when the file is gone, so a stop in between leaves a row that
        cannot be saved (taken on the next pass) and never a file without a row, nor a saved
        row without a file. Only when the row is gone is the id free
        for another upload (new_id looks for the row under this same lock). A ranked game is
        treated like every other: unsaved, it goes. Nothing is removed while the volume is
        missing. Returns how many replays went."""
        now = int(self.clock())
        self.prune_limits()
        returned = self.volume_refresh()
        if self.volume_missing:
            log_limited("replay_sweep_skipped", why=self.volume_missing, folder=self.folder)
            return 0
        if returned:
            self.reconcile()
        self.replace_recover("the sweep")
        self.recheck_missing()
        with self.lock:
            rows = self.db.execute("SELECT n, id, uploaded, size, mode FROM replays WHERE saved = 0 AND "
                                   "uploaded <= ?", (now - self.unsaved_seconds,)).fetchall()
        removed = 0
        for n, replay_id, uploaded, size, mode in rows:
            path = self.file(replay_id)
            with self.lock:
                if replay_id in self.claimed():
                    continue
                row = self.db.execute("SELECT missing, size FROM replays WHERE n = ? AND id = ? AND saved = 0",
                                      (n, replay_id)).fetchone()
                if not row:
                    continue
                size = row[1]       # as it is now: the file may have been replaced since the list was read
                # Before the file is touched the row is marked missing, and that is on the disk
                # (commit): from here on nobody can save the replay (save answers 404 for an
                # unsaved missing row), whatever stops this pass after the file is gone: the
                # process killed, or the row's removal failing. Without it a save right after
                # such a stop would make a saved replay that has no file.
                if not row[0]:
                    try:
                        self.db.execute("UPDATE replays SET missing = 1 WHERE n = ? AND saved = 0", (n,))
                        self.db.commit()
                    except sqlite3.Error as error:
                        self.db.rollback()
                        log_limited("replay_expired_kept", id=replay_id, path=path, age=now - uploaded,
                                    why="the row could not be marked; its file stays and it is tried again: " +
                                        repr(error))
                        continue
                    self.total -= size
                try:
                    os.remove(path)
                    outcome = "removed"
                except FileNotFoundError:
                    outcome = "was already gone"
                    if not row[0] and not os.path.isfile(self.marker):
                        # The volume went, not the file: the mark is taken back.
                        try:
                            if self.show(n):
                                self.total += size
                            self.db.commit()
                        except sqlite3.Error:
                            self.db.rollback()      # stays missing; put back when its file is seen again
                        self.volume_refresh()
                        log("replay_sweep_stopped", id=replay_id, path=path, why=self.volume_missing,
                            removed=removed, of=len(rows))
                        break
                except OSError as error:
                    # Marked missing with its file in place: recheck_missing shows it again at the
                    # next pass, which then tries again.
                    log_limited("replay_expired_kept", id=replay_id, path=path, age=now - uploaded,
                                why="the file could not be removed; the row stays and is tried again: " +
                                    repr(error))
                    continue
                try:
                    if not self.drop_row(n, unsaved_only=True):
                        self.db.rollback()
                        continue
                    self.db.commit()
                except sqlite3.Error as error:
                    # The file is gone and the row is not: it stays, missing (committed above), so
                    # it is neither served nor saved, and the next pass removes it.
                    try:
                        self.db.rollback()
                        self.ids_reload("a swept replay's row could not be removed")
                    except sqlite3.Error:
                        pass
                    log_limited("replay_expired_kept", id=replay_id, path=path, age=now - uploaded,
                                why="the file is removed and the row could not be; it stays marked missing "
                                    "and is tried again: " + repr(error))
                    continue
                self.freed[replay_id] = (n, uploaded)
                self.freed.move_to_end(replay_id)
                while len(self.freed) > REPLAY_FREED_KEPT:
                    self.freed.popitem(last=False)
            removed += 1
            log("replay_expired", id=replay_id, n=n, mode=mode, uploaded=uploaded, age=now - uploaded,
                window=self.unsaved_seconds, bytes=size, file=outcome, path=path, id_free=True)
        self.space()
        return removed


def replay_request(handler, method, library, upload_owner, announce=None, colours=None):
    """Every /api/replays request, the GET /replays page and every GET /replay/<id> page of either server. True when the
    path was one of them. announce(owner, origin), when given, is called after an upload was
    stored: the server has the room reserve the id of its next game and tells the room.
    colours(owner, game id, parsed file), when given, is called for every file that was stored."""
    url = urllib.parse.urlsplit(handler.path)
    page = method == "GET" and url.path.startswith("/replay/")
    listing = method == "GET" and url.path == "/replays"
    if not listing and url.path != "/api/replays" and not url.path.startswith("/api/replays/") and not page:
        return False
    parts = [urllib.parse.unquote(part) for part in url.path.split("/")[2 if page else 3:]]
    query = urllib.parse.parse_qs(url.query)
    try:
        if library is None:
            handler.close_connection = True
            handler.reply({"error": "This server keeps no replays"}, 503)
        elif method == "GET" and library.limited(library.gets, replay_address_key(replay_address(handler)),
                                                 library.gets_per_minute):
            log_limited("replay_rate_limited", address=library.address_hash(replay_address(handler)),
                        path=url.path[:60], limit=library.gets_per_minute,
                        why="this address's searches, pages and downloads of the last minute are at the limit")
            handler.reply({"error": "Too many requests, try again in a minute"}, 429)
        elif listing:
            replay_list_page(handler, library, query)
        elif page:
            replay_page(handler, library, parts[0] if len(parts) == 1 else "", query)
        elif method == "GET" and not parts:
            replay_search(handler, library, query)
        elif method == "GET" and len(parts) == 1:
            replay_download(handler, library, parts[0], query)
        elif method == "PUT" and len(parts) == 2:
            replay_upload(handler, library, parts[0], parts[1], query.get("ticket", [""])[0], upload_owner,
                          announce, colours)
        elif method == "POST" and len(parts) == 2 and parts[1] == "save":
            replay_save(handler, library, parts[0], query)
        else:
            handler.close_connection = True
            handler.reply({}, 404)
    except Exception as error:
        log("replay_fault", method=method, path=url.path[:120], error=repr(error))
        handler.close_connection = True
        try:
            handler.reply({"error": "server fault"}, 500)
        except OSError:
            pass
    return True


def replay_address(handler):
    """Whose request it is: the socket's address, or behind this machine's own proxy the last
    address the proxy wrote. Never logged as it is: see ReplayLibrary.address_hash."""
    peer = handler.client_address[0]
    forwarded = handler.headers.get("X-Forwarded-For", "")
    if peer in ("127.0.0.1", "::1") and forwarded:
        return forwarded.split(",")[-1].strip()[:64] or peer
    return peer


def replay_address_key(address):
    """What a per-address limit counts by: the address, or an IPv6 address's /64 (one customer)."""
    if ":" in address:
        try:
            return str(ipaddress.ip_network(address.split("%")[0] + "/64", strict=False).network_address) + "/64"
        except ValueError:
            pass
    return address


def replay_origin(handler, library):
    """The start of a replay's link: the library's public origin when it was given one, else the
    address this request was sent to (its Host header; https when this machine's own proxy says
    so). "" (the link is then a path) when the Host header is not a host."""
    if library.origin:
        return library.origin
    host = handler.headers.get("Host", "")
    if not REPLAY_HOST_PATTERN.fullmatch(host):
        return ""
    proxied = handler.client_address[0] in ("127.0.0.1", "::1")
    return ("https" if proxied and handler.headers.get("X-Forwarded-Proto") == "https" else "http") + "://" + host


def replay_link(handler, library, replay_id):
    return replay_origin(handler, library) + "/replay/" + replay_id


def replay_search(handler, library, query):
    started = time.monotonic()
    status, result = library.search(query)
    if status == 503:
        log_limited("replay_search_stopped", why=result.pop("why"),
                    address=library.address_hash(replay_address(handler)),
                    filters={name[:16]: values[0][:80] for name, values in list(query.items())[:12]},
                    ms=round((time.monotonic() - started) * 1000, 1))
        return handler.reply(result, status)
    log_limited("replay_search", status=status, rows=len(result) if status == 200 else 0,
                why=None if status == 200 else result["error"],
                filters={name[:16]: values[0][:80] for name, values in list(query.items())[:12]},
                ms=round((time.monotonic() - started) * 1000, 1))
    handler.reply(result, status)


def replay_file_name(names, replay_id):
    """The name a person's download is saved under: the players' names cut to letters, digits,
    "_" and "-" (anything else becomes "_"), then the id. Only these characters reach the header."""
    safe = []
    for name in names:
        text = re.sub(r"_+", "_", re.sub(r"[^A-Za-z0-9_-]", "_", name)).strip("_-")[:20].strip("_-")
        if text:
            safe.append(text)
    return ("-vs-".join(safe)[:90].strip("_-") or "replay") + "-" + replay_id + ".sse"


def replay_download(handler, library, replay_id, query=None):
    """GET /api/replays/<id>: the bytes as the game sent them (zlib-packed), which is what the
    game fetches. With ?format=sse: the .sse itself, unpacked, as a file to save
    (Content-Disposition: attachment), which is what the page's Download link asks for."""
    form = (query or {}).get("format", [""])[0]
    if form not in ("", "sse"):
        log_limited("replay_download", id=log_text(replay_id), found=False, status=400, format=log_text(form),
                    why="format is sse or is left out")
        return handler.reply({"error": "format is sse, or leave it out for the packed bytes"}, 400)
    found = library.fetch(replay_id) if REPLAY_ID_PATTERN.fullmatch(replay_id) else None
    data, name = (found[0] if found else b""), None
    if found and form == "sse":
        try:
            data = replay_inflate(found[0])
        except ReplayError as error:
            log("replay_download_failed", id=replay_id, status=500, uploaded=found[2], bytes=len(found[0]),
                why="the stored bytes do not unpack: " + error.why, path=library.file(replay_id))
            return handler.reply({"error": "The replay could not be read"}, 500)
        name = replay_file_name(found[3], replay_id)
    log_limited("replay_download", id=log_text(replay_id), found=bool(found), bytes=len(data),
                uploaded=found[2] if found else None, format=form or "packed", file_name=name,
                address=library.address_hash(replay_address(handler)))
    if not found:
        return handler.reply({"error": "No such replay; it is not on the server yet or it was removed"}, 404)
    handler.send_response(200)
    if form == "sse":
        handler.send_header("Content-Type", "application/octet-stream")
        handler.send_header("Content-Disposition", f'attachment; filename="{name}"')
        handler.send_header("X-Content-Type-Options", "nosniff")
    else:
        handler.send_header("Content-Type", REPLAY_CONTENT_TYPE)
    handler.send_header("Content-Length", str(len(data)))
    handler.send_header("X-Subspace-Replay-Size", str(found[1]))
    # An unsaved replay's id is given out again after it is removed: the upload time says which
    # game these bytes are, for a caller that kept a link.
    handler.send_header("X-Subspace-Replay-Uploaded", str(found[2]))
    handler.end_headers()
    handler.wfile.write(data)


REPLAY_PAGE_STYLE = """
body { font-family: Verdana, Helvetica, Arial, sans-serif; font-size: 14px; background: #f4f4f4; color: #222; margin: 0; padding: 24px 12px; }
main { max-width: 640px; margin: 0 auto; }
h1 { font-size: 22px; margin: 0 0 4px; overflow-wrap: anywhere; }
p.sub { margin: 0 0 16px; color: #555; }
table { width: 100%; border-collapse: collapse; background: #fff; border: 1px solid #aaa; margin-bottom: 16px; }
th, td { padding: 4px 8px; border-bottom: 1px solid #ddd; text-align: left; overflow-wrap: anywhere; }
th { background: #e3e9f1; border-bottom: 1px solid #aaa; }
td.name { font-weight: bold; }
dl { display: grid; grid-template-columns: max-content 1fr; gap: 4px 16px; margin: 0 0 16px; }
dt { color: #555; }
dd { margin: 0; }
a.button, button { display: inline-block; font: inherit; padding: 6px 14px; border: 1px solid #567; background: #e3e9f1; color: #123; text-decoration: none; cursor: pointer; }
form { display: inline; }
p.actions { margin: 0 0 8px; }
form.find { display: block; margin: 0 0 16px; }
form.find input { font: inherit; padding: 5px 8px; border: 1px solid #567; width: 14em; max-width: 60%; box-sizing: border-box; }
p.nav { margin: 0 0 16px; }
table.list th, table.list td { overflow-wrap: normal; }
table.list td.name { overflow-wrap: anywhere; }
table.list td.when { white-space: nowrap; }
@media (max-width: 560px) {
  table.list, table.list tbody, table.list tr, table.list td.name { display: block; }
  table.list tr.head { display: none; }
  table.list tr { padding: 6px 0; border-bottom: 1px solid #ddd; }
  table.list td { display: inline-block; border: 0; padding: 2px 8px; }
}
p.note { color: #555; }
p.notice { background: #fff3cd; border: 1px solid #c9a227; padding: 8px 12px; margin: 0 0 16px; }
"""
# The script asks for the JSON answer (the form's address without its page=1), so that every
# status shows its own text; only a save that was made reloads the page.
REPLAY_PAGE_SCRIPT = """
(function () {
  var form = document.getElementById('save'), state = document.getElementById('state');
  if (!form || !window.fetch) { return; }
  form.addEventListener('submit', function (event) {
    event.preventDefault();
    var button = form.querySelector('button');
    button.disabled = true;
    fetch(form.action.replace('&page=1', ''), {method: 'POST', headers: {'Content-Type': 'application/json'}, body: '{}', redirect: 'error'}).then(function (reply) {
      if (reply.status === 200) { location.reload(); return; }
      if (reply.status === 409) {
        state.textContent = 'The replay you had open was removed. This link now shows another game; reload the page to see it. Nothing was saved.';
        return;
      }
      if (reply.status === 404) {
        state.textContent = 'This replay is no longer on the server. It was not saved in time.';
        return;
      }
      button.disabled = false;
      state.textContent = reply.status === 429 ? 'Too many saves right now. Try again in a minute.' :
        'The replay could not be saved (' + reply.status + ').';
    }).catch(function () {
      button.disabled = false;
      state.textContent = 'The server could not be reached.';
    });
  });
})();
"""
REPLAY_PAGE_NOTICES = {
    "moved": "The replay you had open was removed (it was not saved in time). This link now shows another game, "
             "below. Nothing was saved.",
    "gone": "The replay you had open is no longer on the server: it was not saved in time.",
    "busy": "Too many saves right now, so this replay was not saved. Try again in a minute."}


def replay_page_hash(inline):
    return "'sha256-" + base64.b64encode(hashlib.sha256(inline.encode()).digest()).decode() + "'"


# Nothing is loaded from anywhere; only this page's own style and script (by their hashes) run, and
# the script may only talk to this server (the save).
REPLAY_PAGE_POLICY = ("default-src 'none'; style-src " + replay_page_hash(REPLAY_PAGE_STYLE) + "; script-src " +
                      replay_page_hash(REPLAY_PAGE_SCRIPT) + "; connect-src 'self'; form-action 'self'; "
                      "base-uri 'none'; frame-ancestors 'none'")


def replay_utc(seconds):
    return time.strftime("%Y-%m-%d %H:%M:%S UTC", time.gmtime(seconds))


def replay_page_html(row, link, now, notice=""):
    """The page of one stored replay (row: ReplayLibrary.describe), or of none (row None). Every
    value is escaped, the players' names (which are a file's own text) with the rest. notice: one
    of REPLAY_PAGE_NOTICES, where the page's own Save form sends a save that was not made."""
    def e(value):
        return html.escape(str(value), quote=True)

    head = ('<!DOCTYPE html>\n<html lang="en">\n<head>\n<meta charset="utf-8">\n'
            '<meta name="viewport" content="width=device-width, initial-scale=1">\n'
            '<meta name="robots" content="noindex">\n<title>{title}</title>\n<style>' + REPLAY_PAGE_STYLE +
            '</style>\n</head>\n<body>\n')
    told = (f'<p class="notice" id="notice" role="status">{e(REPLAY_PAGE_NOTICES[notice])}</p>\n'
            if notice in REPLAY_PAGE_NOTICES else "")
    if not row:
        return (head.replace("{title}", "Subspace replay not found") +
                f'<main>\n<h1>Replay not found</h1>\n{told}<p class="note">No replay with this link is on the '
                'server. Its game has not been played or uploaded yet, or it was not saved and has been removed.'
                '</p>\n</main>\n</body>\n</html>\n')
    if row["missing"]:
        return (head.replace("{title}", e("Subspace replay " + row["id"])) +
                f'<main data-id="{e(row["id"])}" data-uploaded="{row["uploaded"]}" data-saved="1" data-missing="1">\n'
                f'<h1>Replay not available right now</h1>\n{told}<p class="note" id="missing">This replay is saved '
                'and has not been removed, but its file cannot be read on the server at the moment. Try again '
                'later.</p>\n</main>\n</body>\n</html>\n')
    names = [("CPU" if port["cpu"] else port["name"]) or f"Player {port['port'] + 1}" for port in row["ports"]]
    players = "".join(
        f'<tr><td>{port["port"] + 1}</td><td class="name">{e(name)}</td>'
        f'<td>{e(REPLAY_CHARACTER_NAMES.get(port["icon"], "Character " + str(port["icon"])))}</td>'
        + (f'<td>{port["team"] + 1}</td>' if row["teams"] else "") + '</tr>\n'
        for port, name in zip(row["ports"], names))
    if row["saved"]:
        how = ("by the server, under an earlier rule that kept ranked games" if row["saved_by"] == REPLAY_RANKED_SAVER
               else "with its link" if row["saved_by"] == REPLAY_LINK_SAVER else "by a player of the match")
        saved = "Yes, " + how + (f' (<time datetime="{e(replay_iso(row["saved_at"]))}">'
                                 f'{e(replay_utc(row["saved_at"]))}</time>)' if row["saved_at"] else "") + \
                ". It is not removed."
    else:
        left = max(0, row["expires"] - now)
        saved = (f'No. It is removed at <time id="expires" datetime="{e(replay_iso(row["expires"]))}">'
                 f'{e(replay_utc(row["expires"]))}</time> (in about {max(1, round(left / 60))} '
                 f'minute{"" if round(left / 60) <= 1 else "s"}) unless someone saves it.')
    save = "" if row["saved"] else (
        f'<form id="save" method="post" action="/api/replays/{e(row["id"])}/save?uploaded={row["uploaded"]}&amp;page=1">'
        '<button type="submit">Save replay</button></form>')
    return (head.replace("{title}", e("Subspace replay " + row["id"])) +
            f'<main data-id="{e(row["id"])}" data-uploaded="{row["uploaded"]}" data-saved="{int(row["saved"])}"'
            + (' data-unfinished="1"' if row.get("unfinished") else "") + '>\n'
            f'<h1>{e(" vs ".join(names))}</h1>\n'
            f'<p class="sub">Subspace replay <code>{e(row["id"])}</code> &middot; {e(link)}</p>\n{told}'
            + ('<p class="note" id="unfinished">Unfinished: the game was cut short</p>\n'
               if row.get("unfinished") else "")
            + (f'<p class="note" id="disputed">Disputed: the {"two " if len(names) <= 2 else ""}players\' games did '
               'not match</p>\n' if row.get("disputed") else "") +
            '<table>\n<tr><th>Port</th><th>Player</th><th>Character</th>' +
            ("<th>Team</th>" if row["teams"] else "") + f'</tr>\n{players}</table>\n<dl>\n'
            f'<dt>Stage</dt><dd>{e(REPLAY_STAGE_NAMES.get(row["stage"], "Stage " + str(row["stage"])))}</dd>\n'
            f'<dt>Mode</dt><dd>{e(REPLAY_MODE_NAMES.get(row["mode"], row["mode"].capitalize()))}</dd>\n'
            # Without a stored match clock (older files) the time is the recording's own length.
            f'<dt>{"Match time" if (row["result"] or {}).get("seconds", -1) >= 0 else "Length"}</dt>'
            f'<dd>{row["seconds"] // 60}:{row["seconds"] % 60:02d}</dd>\n'
            f'<dt>Uploaded</dt><dd><time id="uploaded" datetime="{e(replay_iso(row["uploaded"]))}">'
            f'{e(replay_utc(row["uploaded"]))}</time></dd>\n'
            f'<dt>Saved</dt><dd id="saved">{saved}</dd>\n</dl>\n'
            f'<p class="actions"><a class="button" id="download" href="/api/replays/{e(row["id"])}?format=sse" '
            f'download>Download</a> {save}</p>\n'
            '<p class="note" id="state" role="status"></p>\n'
            '<p class="nav"><a href="/replays">All saved replays</a></p>\n'
            '<p class="note">The download is the game\'s .sse replay file, as the game wrote it.</p>\n'
            + ("" if row["saved"] else "<script>" + REPLAY_PAGE_SCRIPT + "</script>\n") +
            '</main>\n</body>\n</html>\n')


def replay_iso(seconds):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(seconds))


def replay_list_html(rows, name, older, error=""):
    """The page of the saved replays (rows: ReplayLibrary.search, so never an unsaved or a
    link-only one). older: the cursor of the next page, or "". Every value is escaped."""
    def e(value):
        return html.escape(str(value), quote=True)

    def sides(row):
        teams = collections.OrderedDict()
        for port in row["ports"]:
            text = (("CPU" if port["cpu"] else port["name"]) or f"Player {port['port'] + 1}") + \
                f" ({REPLAY_CHARACTER_NAMES.get(port['icon'], 'Character ' + str(port['icon']))})"
            teams.setdefault(port["team"] if row["teams"] else port["port"], []).append(text)
        return " vs ".join(" & ".join(side) for side in teams.values()) or "Replay " + row["id"]

    lines = "".join(
        f'<tr><td class="name"><a href="/replay/{e(row["id"])}">{e(sides(row))}</a>'
        + (" &middot; Unfinished" if row.get("unfinished") else "")
        + (" &middot; Disputed" if row.get("disputed") else "") + '</td>'
        f'<td>{e(REPLAY_STAGE_NAMES.get(row["stage"], "Stage " + str(row["stage"])))}</td>'
        f'<td>{e(REPLAY_MODE_NAMES.get(row["mode"], row["mode"].capitalize()))}</td>'
        f'<td class="when">{row["seconds"] // 60}:{row["seconds"] % 60:02d}</td>'
        f'<td class="when">{e(time.strftime("%Y-%m-%d", time.gmtime(row["uploaded"])))}</td></tr>\n' for row in rows)
    empty = "No saved replays with this name." if name else "No replays have been saved yet."
    more = urllib.parse.urlencode({**({"name": name} if name else {}), "after": older}) if older else ""
    return ('<!DOCTYPE html>\n<html lang="en">\n<head>\n<meta charset="utf-8">\n'
            '<meta name="viewport" content="width=device-width, initial-scale=1">\n'
            '<meta name="robots" content="noindex">\n<title>Subspace replays</title>\n<style>' + REPLAY_PAGE_STYLE +
            '</style>\n</head>\n<body>\n<main>\n<h1>Subspace Replays</h1>\n'
            '<p class="sub">Saved replays, newest first</p>\n'
            '<p class="nav"><a class="button" href="/ladder">Ranked ladder</a> '
            '<a class="button" href="/spectate">Spectate</a></p>\n'
            '<form class="find" method="get" action="/replays"><input type="search" name="name" maxlength="64" '
            f'placeholder="Player name" aria-label="Player name" value="{e(name)}"> '
            '<button type="submit">Search</button></form>\n'
            + (f'<p class="notice" id="notice" role="status">{e(error)}</p>\n' if error else
               '<table class="list">\n<tr class="head"><th>Players</th><th>Stage</th><th>Mode</th><th>Time</th><th>Date</th></tr>\n' + lines +
               '</table>\n' if rows else f'<p class="note" id="empty">{e(empty)}</p>\n')
            + (f'<p class="nav"><a class="button" id="older" href="/replays?{e(more)}">Older</a></p>\n' if more else "")
            + '</main>\n</body>\n</html>\n')


def watch_page_html(listed, replays):
    """GET /spectate: the public list of GET /v1/watch (listed; None: this address asked too often)
    for people. It has no script: the page loads itself again. A game is watched in Subspace only."""
    def e(value):
        return html.escape(str(value), quote=True)

    def line(game):
        mode = "Tournament" if game["tournament"] else {"ranked": "Ranked", "friends": "With Friends"}.get(
            game["mode"], "Casual")
        status = (f'Game {game["game"]}, {game["seconds"] // 60}:{game["seconds"] % 60:02d}'
                  if game["state"] == "live" else "Between games") + (" &middot; Disputed" if game["disputed"] else "")
        return (f'<tr><td class="name"><a href="/live/{e(game["id"])}">{e(" vs ".join(game["players"]) or "?")}</a>'
                f'</td><td>{mode}</td>'
                f'<td class="when">{status}</td><td class="when">{game["watchers"]} watching</td></tr>\n')

    if listed is None:
        body = '<p class="notice" id="notice" role="status">Too many requests, try again in a minute.</p>\n'
    elif not listed["games"]:
        body = '<p class="note" id="empty">Nobody is playing right now.</p>\n'
    else:
        body = ('<table class="list">\n<tr class="head"><th>Players</th><th>Mode</th><th>Status</th><th>Watching</th>'
                '</tr>\n' + "".join(line(game) for game in listed["games"]) + '</table>\n' +
                ('<p class="note">More games are being played than fit in this list.</p>\n'
                 if listed.get("more") else "") +
                ('<p class="notice" id="full" role="status">Too many people are watching right now. Try again in a few '
                 'minutes.</p>\n' if listed["full"] else ""))
    return ('<!DOCTYPE html>\n<html lang="en">\n<head>\n<meta charset="utf-8">\n'
            '<meta name="viewport" content="width=device-width, initial-scale=1">\n'
            f'<meta name="robots" content="noindex">\n<meta http-equiv="refresh" content="{60 if listed is None else 15}">\n'
            '<title>Spectate Subspace</title>\n<style>' + REPLAY_PAGE_STYLE +
            '</style>\n</head>\n<body>\n<main>\n<h1>Spectate</h1>\n'
            '<p class="sub">Matches being played now. This page updates every 15 seconds.</p>\n'
            '<p class="nav"><a class="button" href="/ladder">Ranked ladder</a>'
            + (' <a class="button" href="/replays">Replays</a>' if replays else "") + '</p>\n' + body +
            '<p class="note">To watch a match, click its players, or open Subspace, click '
            'Spectate in the toolbar and pick it from the list. Subspace 1.2.0 and older cannot watch.</p>\n'
            '</main>\n</body>\n</html>\n')


WATCH_LINK_SCHEME = "subspace"   # the app's own link type: subspace://watch/<public id> (DolphinQt/WatchLink.cpp)
WATCH_DOWNLOAD = "https://github.com/h1nkage/Subspace/releases/latest"   # as in WinUpdater/WinUI.cpp
# The page of one game opens the app's link by itself, once for a tab (a reload does not open it again).
WATCH_GAME_SCRIPT = """
(function () {
  var open = document.getElementById("open");
  if (!open) return;
  var agent = navigator.userAgent, mac = /Macintosh/.test(agent);
  // An iPad says it is a Mac; no Mac has a touch screen.
  if (/Android|iPhone|iPad|iPod|Mobile/.test(agent) || (mac && navigator.maxTouchPoints > 1)) {
    document.getElementById("computer").hidden = true;
    document.getElementById("phone").hidden = false;
    return;
  }
  var system = /Windows/.test(agent) ? "Windows" : mac ? "Mac" :
      /Linux/.test(agent) && !/CrOS/.test(agent) ? "Linux" : "";
  if (system) document.getElementById("system").textContent = system;
  var key = "opened " + open.getAttribute("href");
  try {
    if (sessionStorage.getItem(key)) return;
    sessionStorage.setItem(key, "1");
  } catch (error) {}
  location.href = open.getAttribute("href");
})();
"""
WATCH_GAME_POLICY = ("default-src 'none'; style-src " + replay_page_hash(REPLAY_PAGE_STYLE) + "; script-src " +
                     replay_page_hash(WATCH_GAME_SCRIPT) + "; base-uri 'none'; frame-ancestors 'none'")


def watch_game_html(name, game, replays, limited=False):
    """GET /live/<public id>: one game of the public list, for a link that is passed on (a league's
    Discord, a friend). game: its row of GET /v1/watch; {} when the room may be watched but is beyond the
    list's rows; None when no room that may be watched has this id (over, hidden, never made). The
    page opens a link of the app's own type by itself (WATCH_GAME_SCRIPT; the button is the same link,
    for a browser that did not): the browser asks before it opens Subspace, which then watches the
    game as from its Spectate window. The script also names the visitor's system in the help, and on a
    phone or tablet opens nothing and says so; without it the page names all three systems. Nothing is
    watched in the browser. A page with the link does not load itself again. Every value is escaped."""
    def e(value):
        return html.escape(str(value), quote=True)

    refresh = 60 if limited else 0
    if limited:
        title, described = "Spectate Subspace", "A Subspace match."
        body = '<p class="notice" id="notice" role="status">Too many requests, try again in a minute.</p>\n'
    elif game is None:
        title, described = "This match is over", "This Subspace match is over or can't be watched."
        body = ('<p class="note" id="over">This match is over or can\'t be watched.</p>\n'
                + ('<p class="note">If a player or a spectator saved it, it is among the '
                   '<a href="/replays">replays</a>.</p>\n' if replays else ""))
    else:
        players = " vs ".join(game.get("players") or []) or "A match"
        mode = "Tournament" if game.get("tournament") else {"ranked": "Ranked", "friends": "With Friends"}.get(
            game.get("mode"), "Casual")
        status = "" if not game else (
            f'Game {game["game"]}, {game["seconds"] // 60}:{game["seconds"] % 60:02d}' if game["state"] == "live"
            else "Between games")
        title = players
        described = " \u00b7 ".join(part for part in (mode if game else "", status, "Watch it live in Subspace") if part)
        body = ((f'<p class="sub" id="status">{e(mode)} &middot; {e(status)} &middot; {game["watchers"]} watching</p>\n'
                 if game else "") +
                '<div id="computer">\n'
                f'<p class="actions"><a class="button" id="open" href="{WATCH_LINK_SCHEME}://watch/{e(name)}">'
                'Open in Subspace</a></p>\n'
                '<p class="note">Subspace should open by itself: allow it when your browser asks. The match opens in '
                'its own window, played by Subspace on your computer with your own copy of the game. Nothing is shown in '
                'the browser.</p>\n'
                '<p class="note">Nothing happens? You need the newest Subspace for <span id="system">Windows, Mac or '
                f'Linux</span>, started once: <a id="download" href="{e(WATCH_DOWNLOAD)}">get Subspace</a>. Or open '
                'Subspace, click Spectate in the toolbar and pick the match from the list.</p>\n</div>\n'
                '<p class="note" id="phone" hidden>Matches can\'t be watched on a phone or tablet. Open this page on a '
                'computer that has Subspace (Windows, Mac or Linux).</p>\n')
    return ('<!DOCTYPE html>\n<html lang="en">\n<head>\n<meta charset="utf-8">\n'
            '<meta name="viewport" content="width=device-width, initial-scale=1">\n'
            '<meta name="robots" content="noindex">\n'
            + (f'<meta http-equiv="refresh" content="{refresh}">\n' if refresh else "") +
            f'<meta property="og:site_name" content="Subspace">\n<meta property="og:title" content="{e(title)}">\n'
            f'<meta property="og:description" content="{e(described)}">\n'
            f'<title>{e(title)} - Spectate Subspace</title>\n<style>' + REPLAY_PAGE_STYLE +
            f'</style>\n</head>\n<body>\n<main>\n<h1>{e(title)}</h1>\n' + body +
            '<p class="nav"><a href="/spectate">All matches being played now</a></p>\n</main>\n'
            + ("<script>" + WATCH_GAME_SCRIPT + "</script>\n" if 'id="open"' in body else "") + '</body>\n</html>\n')


def replay_list_page(handler, library, query):
    """GET /replays?name=&after=: the public list, a page at a time; no other filter is read."""
    asked = {name: [query[name][0]] for name in ("name", "after") if query.get(name)}
    status, found = library.search({**asked, "limit": [str(REPLAY_SEARCH_DEFAULT + 1)]})
    rows = found[:REPLAY_SEARCH_DEFAULT] if status == 200 else []
    older = rows[-1]["cursor"] if status == 200 and len(found) > REPLAY_SEARCH_DEFAULT else ""
    data = replay_list_html(rows, asked.get("name", [""])[0].strip()[:64], older,
                            "" if status == 200 else found["error"]).encode()
    log_limited("replay_list_page", status=status, rows=len(rows), more=bool(older),
                why=None if status == 200 else found.get("why") or found["error"],
                address=library.address_hash(replay_address(handler)))
    handler.send_response(status)
    handler.send_header("Content-Type", "text/html; charset=utf-8")
    handler.send_header("Content-Length", str(len(data)))
    handler.send_header("X-Content-Type-Options", "nosniff")
    handler.send_header("Content-Security-Policy", REPLAY_PAGE_POLICY)
    handler.send_header("Referrer-Policy", "no-referrer")
    handler.send_header("Cache-Control", "no-store")
    handler.end_headers()
    handler.wfile.write(data)


def replay_page(handler, library, replay_id, query=None):
    """GET /replay/<id>: where "Save replay" sends a user. 404 (a page too) for an id no stored
    replay has, a reserved id of a game not uploaded yet among them; 503 (a page) for a saved
    replay whose file cannot be read now. ?moved=1, ?gone=1 and ?busy=1 are where the page's own
    Save form lands when the save was not made: the page then says why."""
    row = library.describe(replay_id) if REPLAY_ID_PATTERN.fullmatch(replay_id) else None
    link = replay_link(handler, library, replay_id) if row else ""
    notice = next((name for name in REPLAY_PAGE_NOTICES if (query or {}).get(name) == ["1"]), "")
    status = 404 if not row else 503 if row["missing"] else 200
    data = replay_page_html(row, link, int(library.clock()), notice).encode()
    log_limited("replay_page", id=log_text(replay_id), status=status, n=row["n"] if row else None,
                saved=row["saved"] if row else None, uploaded=row["uploaded"] if row else None,
                expires=row["expires"] if row else None, notice=notice or None,
                why=None if status == 200 else "a saved replay whose file is missing" if row else
                "a room holds this id for a game not uploaded yet" if replay_id in library.held() else
                "no stored replay has this id",
                address=library.address_hash(replay_address(handler)))
    handler.send_response(status)
    handler.send_header("Content-Type", "text/html; charset=utf-8")
    handler.send_header("Content-Length", str(len(data)))
    handler.send_header("X-Content-Type-Options", "nosniff")
    handler.send_header("Content-Security-Policy", REPLAY_PAGE_POLICY)
    handler.send_header("Referrer-Policy", "no-referrer")
    handler.send_header("Cache-Control", "no-store")
    if row:
        handler.send_header("X-Subspace-Replay-Uploaded", str(row["uploaded"]))
    handler.end_headers()
    handler.wfile.write(data)


def replay_upload(handler, library, match_id, game_id, ticket, upload_owner, announce=None, colours=None):
    """PUT /api/replays/<match id>/<game id>?ticket=. Every online room's game is taken, whatever
    the room's mode. The room, its mode, its players and the key the replay is kept under are the
    ticket's room's; the path's match id is only a label (a ranked room answers 403 to one that
    is not its set's). The replay is stored under the id the room holds for this game (the one
    its players were told), and the room is then told the id of its next game. In order, before
    the body is read: the room's attempts of the last minute, and "the room's game is stored
    already" (200)."""
    started = time.monotonic()
    state = {"unread": 0}

    def drain():
        # An answer before the body was read: read a body of up to four times the limit and drop
        # it, so the answer reaches the sender; hang up on a larger one.
        if 0 < state["unread"] <= 4 * REPLAY_PUT_MAX:
            try:
                handler.connection.settimeout(REPLAY_READ_SECONDS)
                left = state["unread"]
                while left > 0:
                    piece = handler.rfile.read(min(left, 65536))
                    if not piece:
                        handler.close_connection = True
                        break
                    left -= len(piece)
                handler.connection.settimeout(None)
            except OSError:
                handler.close_connection = True
        elif state["unread"]:
            handler.close_connection = True
        state["unread"] = 0

    def refuse(status, why, always=False, **fields):
        drain()
        (log if always else log_limited)("replay_refused", status=status, why=why, match=log_text(match_id),
                                         game=log_text(game_id), **fields)
        handler.reply({"error": why}, status)

    try:
        length = int(handler.headers.get("Content-Length", ""))
    except ValueError:
        length = -1
    if length < 0:
        handler.close_connection = True
        return refuse(400, "a Content-Length is needed")
    state["unread"] = length
    if not REPLAY_MATCH_PATTERN.fullmatch(match_id) or not REPLAY_GAME_PATTERN.fullmatch(game_id):
        return refuse(400, "the path is /api/replays/<match id>/g<number>")
    owner = upload_owner(ticket, match_id)
    if not owner:
        return refuse(403, "bad ticket")
    # log() leaves the names and the link out of a line that says link_only.
    seen = {"room": owner["room"], "mode": owner["mode"], "by": owner["name"], "bytes": length,
            "link_only": bool(owner.get("link_only"))}
    if not owner.get("match"):
        return refuse(403, "the match id is not this room's set", always=True, **seen,
                      room_sets=owner.get("sets", []))
    key = (owner["room"], owner["match"], game_id)
    seen["key"] = owner["match"]
    if library.volume_missing:
        return refuse(503, "the replay volume is not there", **seen, volume=library.volume_missing)
    # A With Friends player's ticket has its own share first: one player cannot use up the room's.
    held = owner.get("held")
    if held and library.limited(library.attempts, "ticket " + ticket, FRIENDS_TICKET_PUTS_PER_MINUTE):
        log_limited("friends_upload_limited", room=owner["room"], seat=held["seat"], limit=FRIENDS_TICKET_PUTS_PER_MINUTE)
        return refuse(429, "too many uploads from this player, try again in a minute", **seen)
    used = library.limited(library.attempts, owner["room"], library.room_attempts)
    if used:
        return refuse(429, f"too many uploads from this room: {used} in the last minute, the limit is "
                           f"{library.room_attempts}", **seen)
    # One person alone can open With Friends rooms, so whoever opened them has a limit too.
    if owner.get("friends_by") and library.limited(library.friends_puts, owner["friends_by"], FRIENDS_PUTS_PER_MINUTE):
        log_limited("friends_upload_limited", room=owner["room"], limit=FRIENDS_PUTS_PER_MINUTE)
        return refuse(429, "too many uploads from this address's rooms, try again in a minute", **seen)
    # Optional, and never trusted to store or replace anything: what the sender says of its own
    # file. They only spare the reading of an unfinished file that cannot replace the stored one.
    hint = None
    if handler.headers.get("X-Replay-Unfinished") == "1":
        said = handler.headers.get("X-Replay-Frames", "")
        if re.fullmatch(r"[0-9]{1,9}", said):
            hint = (True, int(said))
    if owner.get("grace"):
        seen["late"] = owner["grace"]
    reply = library.have(key, hint)
    if reply:
        drain()
        reply["link"] = replay_link(handler, library, reply["id"])
        log("replay_duplicate", status=200, id=reply["id"], match=match_id, game=game_id, **seen,
            expires=reply["expires"], saved=reply["saved"], uploaded=reply["uploaded"], link=reply["link"],
            unfinished=bool(reply.get("unfinished")), said=hint,
            body="not read", ms=round((time.monotonic() - started) * 1000, 1))
        return handler.reply(reply, 200)
    if length > REPLAY_PUT_MAX:
        return refuse(413, f"over {REPLAY_PUT_MAX} bytes", **seen)
    if length == 0:
        return refuse(400, "empty body", **seen)
    try:
        handler.connection.settimeout(REPLAY_READ_SECONDS)
        packed = handler.rfile.read(length)
        handler.connection.settimeout(None)
    except OSError as error:
        handler.close_connection = True
        return log_limited("replay_refused", status=0, why="the body did not arrive: " + repr(error), **seen)
    state["unread"] = 0
    if len(packed) != length:
        handler.close_connection = True
        return refuse(400, f"the body ended after {len(packed)} of {length} bytes", **seen)
    # The claim comes before the file is unpacked and read, so of the two to four uploads that
    # arrive together at a game's end only the first is unpacked.
    left = bool(held and "left" in held)
    if left:
        # Its last game may come late, no other. The game's number is what the sender says, so it
        # never takes the id the room was told for its next game either.
        with library.lock:
            row = library.stored(key)
            fresh = not row or (row[3] and not row[2])
            if fresh and held.setdefault("game", game_id) != game_id:
                return refuse(403, "a player who left can upload one game", **seen)
    status, claim = library.claim(key, length, not left)
    if status == 201 and owner.get("link_only"):
        log_hide(claim["id"])
    if status != 201:
        if status == 200:
            claim["link"] = replay_link(handler, library, claim["id"])
        log("replay_duplicate" if status == 200 else "replay_not_stored", status=status, id=claim.get("id"),
            match=match_id, game=game_id, **seen, expires=claim.get("expires"), saved=claim.get("saved"),
            uploaded=claim.get("uploaded"), link=claim.get("link"), why=claim.get("why"),
            body="read, not unpacked", ms=round((time.monotonic() - started) * 1000, 1))
        claim.pop("why", None)
        return handler.reply(claim, status)
    try:
        try:
            data = replay_inflate(packed)
            info = parse_replay(data)
        except ReplayError as error:
            return refuse(error.status, error.why, **seen)
        room_players = [member["name"] for member in owner["members"]]
        names = [port["name"] for port in info["ports"]]
        humans = sum(1 for port in info["ports"] if not port["cpu"])
        # A queue room can play on with fewer humans than were matched (a player left, a CPU fills
        # in), so only a count the room cannot have is refused. A With Friends room's players come
        # and go, and one of them may play alone against CPUs: any count a room can seat is taken.
        # Names are not compared: the names in a file are nicknames.
        queue = owner["mode"] in QUEUE_MODES
        most, least = (len(room_players), 2) if queue else (max(len(room_players), ROOM_SIZE), 1)
        if humans > most or humans < least:
            return refuse(400, f"the replay has {humans} players and the room has {len(room_players)}",
                          always=True, **seen, file_names=names, room_names=room_players,
                          file_players=len(info["ports"]), file_humans=humans, allowed=f"{least} to {most}")
        # "Unfinished" is what the parsed file's result trailer says. Nothing under 10 seconds of
        # play is kept of a game that was cut short; a finished game has no such rule.
        if info["unfinished"] and info["frames"] < REPLAY_UNFINISHED_MIN_FRAMES:
            return refuse(400, f"an unfinished replay of {info['frames']} frames is not kept: under "
                               f"{REPLAY_UNFINISHED_MIN_FRAMES} frames (10 seconds of play)", always=True, **seen)
        if hint and (not info["unfinished"] or hint[1] != info["frames"]):
            log_limited("replay_header_mismatch", **seen, said_unfinished=True, said_frames=hint[1],
                        unfinished=info["unfinished"], frames=info["frames"], effect="the file decides")
        kind = handler.headers.get("Content-Type", "")
        if claim.get("replace"):
            status, reply = library.replace(packed, data, info, key, claim, owner["name"])
        else:
            status, reply = library.store(packed, data, info, owner["room"], owner["match"], game_id, owner["mode"],
                                          owner["members"], owner["name"], claim, bool(owner.get("link_only")))
    finally:
        library.release(key, claim)
    if status == 201 and colours:
        colours(owner, game_id, info)
    if claim.get("replace"):
        # A stored unfinished game or first version and this upload of it: replaced (201), kept (200, 409)
        # or not stored.
        if status in (200, 201):
            reply["link"] = replay_link(handler, library, reply["id"])
        was = reply.pop("was", None) or {}
        had_early, why = claim["replace"]["early"], reply.pop("why", None)
        log("replay_replaced" if status == 201 else "replay_kept" if status in (200, 409) else "replay_not_stored",
            status=status, id=reply.get("id"), n=reply.pop("n", None), match=match_id, game=game_id, **seen,
            file_bytes=len(data), frames=info["frames"],
            old_frames=was.get("frames", reply.pop("stored_frames", None)), old_bytes=was.get("bytes"),
            unfinished=info["unfinished"], old_unfinished=not had_early, early=info["early"], old_early=had_early,
            saved=reply.get("saved"),
            uploaded=reply.get("uploaded"), expires=reply.get("expires"), link=reply.get("link"),
            why=why, ms=round((time.monotonic() - started) * 1000, 1))
        event = ("replay_early_refused" if status == 409 and (info["early"] or had_early) else
                 "replay_early_stored" if status == 201 and info["early"] else
                 "replay_early_replaced" if status == 201 and had_early else None)
        if event:
            log(event, room=owner["room"], game=game_id, id=reply.get("id"), link_only=seen["link_only"],
                old="a first version" if had_early else "cut short", early=info["early"], result=info["result"],
                frames=info["frames"], old_frames=claim["replace"]["frames"], why=why)
        for name in ("path", "frames", "stored_frames"):
            reply.pop(name, None)
        # No announce: the room's next-game id was told when the first upload of this game was stored.
        return handler.reply(reply, status)
    if status == 201:
        reply["link"] = replay_link(handler, library, reply["id"])
    # id_used_before: this id was an unsaved replay's that the sweep removed (its n and upload time).
    # reserved_id: the id is the one the room held for this game from before it began.
    log("replay_stored" if status == 201 else "replay_not_stored", status=status,
        id=reply.get("id"), n=reply.pop("n", None), match=match_id, game=game_id, **seen, file_bytes=len(data),
        file_players=len(info["ports"]), room_players=room_players, names=names,
        characters=[port["character"] for port in info["ports"]],
        stage=info["stage"], frames=info["frames"], unfinished=info["unfinished"],
        seconds=info["seconds"], file_mode=info["file_mode"],
        uploaded=reply.get("uploaded"), expires=reply.get("expires"), saved=reply.get("saved"),
        link=reply.get("link"), reserved_id=reply.pop("reserved", None),
        id_used_before=reply.pop("reused", None), why=reply.get("why"),
        **({} if kind == REPLAY_CONTENT_TYPE else {"content_type": kind[:64]}),
        ms=round((time.monotonic() - started) * 1000, 1))
    if status == 201 and info["early"]:
        log("replay_early_stored", room=owner["room"], game=game_id, id=reply.get("id"), link_only=seen["link_only"],
            old=None, result=info["result"], frames=info["frames"])
    for name in ("why", "path", "link_only"):
        reply.pop(name, None)
    # Before the answer: when the uploader has its 201 the room already holds its next game's id.
    # Not for a player who left: the room's reserved id is still free then.
    if status == 201 and announce and not left:
        try:
            owner["stored"] = reply.get("id")   # for the feed: which id this game took (feed_replay_stored)
            owner["early"] = info["frames"] if info["early"] else None
            announce(owner, replay_origin(handler, library))
        except Exception as error:
            log("replay_announce_fault", room=owner["room"], error=repr(error))
    handler.reply(reply, status)


def replay_save(handler, library, replay_id, query):
    """POST /api/replays/<id>/save, body empty or {}: anyone who has the id saves the replay, once
    it is stored (404 before, a room's reserved id included). No credential (the first slice's
    key, player and ticket fields are ignored).
    One game is saved once. The first save of a replay, by anyone, saves it: 200
    {"saved": true, "link", "uploaded"}, written after the row's commit has returned. Every
    later save of that replay is only answered: 200 with the same body, nothing written to the
    database (who saved it and when stay the first save's) and nothing counted, neither the
    address's saves a minute nor the library's new saves an hour; so a save sent again after a
    lost answer always gets its 200 and its link. For that the replay's row is read first.
    Before the body is read, in this order: the id's form; whether the replay is saved already;
    then for a replay that is not, the address's saves of the last minute (every such request
    counts, 429), and for one that is, only a wide flood limit of its own (the address's
    requests-a-minute figure, counted apart from its saves and its GETs; 429); the body's size;
    the body is then read under a socket timeout. New saves of all addresses together are
    limited by the hour (429 too). The
    log names an address by its hash only. ?uploaded=<the upload time> (or "uploaded" in the
    body), which the page's button sends, makes the save mean that game only (409 when the id is
    another game's by now; for a saved replay too, but never when the time is that replay's
    own). With ?page=1, which only the page's own form has, the answer is the
    way back to the replay's page (303) and not JSON: to the page itself when the save was made,
    else to the page with the reason (?moved=1 for 409, ?gone=1 for 404, ?busy=1 for 429). The
    body's content type decides nothing, since many a client sends a form's with an empty POST."""
    address = replay_address(handler)
    who = library.address_hash(address)
    form = query.get("page") == ["1"]
    try:
        length = int(handler.headers.get("Content-Length", 0))
    except ValueError:
        length = -1

    def answer(status, reply):
        if form and status in (200, 404, 409, 429):
            handler.send_response(303)
            handler.send_header("Location", "/replay/" + replay_id +
                                {200: "", 404: "?gone=1", 409: "?moved=1", 429: "?busy=1"}[status])
            handler.send_header("Content-Length", "0")
            handler.end_headers()
        else:
            handler.reply(reply, status)

    def unread(status, reply, why):
        # An answer before the body is read: it is sent first; a small body is then given a moment
        # to arrive and is dropped, so the answer is not lost with the connection, which closes.
        log_limited("replay_save_refused", id=log_text(replay_id), status=status, address=who, why=why,
                    form=form, body="not read")
        handler.close_connection = True
        answer(status, reply)
        if 0 < length <= REPLAY_SAVE_BODY_MAX:
            try:
                handler.connection.settimeout(1)
                handler.rfile.read(length)
            except OSError:
                pass

    if not REPLAY_ID_PATTERN.fullmatch(replay_id):
        form = False
        return unread(400, {"error": "bad request"}, "not a replay id")
    # The row first, before any limit counts the request: a replay that is saved already is not
    # saved again, and asking for it is charged to neither save limit.
    def repeat_refused():
        used = library.limited(library.repeats, replay_address_key(address), library.gets_per_minute)
        if used:
            unread(429, {"error": "Too many requests, try again in a minute"},
                   f"{used} saves of replays that are saved already from this address in the last "
                   f"minute, the limit is {library.gets_per_minute}; nothing was changed")
        return bool(used)

    already = library.saved_already(replay_id)
    counted = False
    if already:
        if repeat_refused():
            return
    else:
        used = library.save_begin(replay_id, replay_address_key(address))
        counted = not used
        if used:
            # The address's count is full, and the look above is a moment old: someone else's
            # save of this very replay may be on its way through (it was counted before this
            # one, perhaps as the save that filled the count) or just done. Then this request
            # is a save of a saved replay, which is never refused for the save limit: it waits
            # for that save (counted as a repeat, the flood limit of its own) and reads the row
            # again. Only when the replay is still unsaved after that is it the 429.
            waited = replay_id in library.saving
            if waited:
                if repeat_refused():
                    return
                library.save_wait(replay_id, REPLAY_SAVE_WAIT_SECONDS)
            already = library.saved_already(replay_id)
            if not already:
                return unread(429, {"error": "Too many saves, try again in a minute"},
                              f"{used} saves from this address in the last minute, the limit is "
                              f"{library.saves_per_minute}")
            if not waited and repeat_refused():
                return
    try:
        replay_save_counted(handler, library, replay_id, query, already, form, length, address, answer, unread)
    finally:
        if counted:
            library.save_end(replay_id)


def replay_save_counted(handler, library, replay_id, query, already, form, length, address, answer, unread):
    """The rest of replay_save, after the limits: the body, then the save or the answer of a
    replay that is saved already (`already`, its row as saved_already read it)."""
    who = library.address_hash(address)
    if not 0 <= length <= REPLAY_SAVE_BODY_MAX:
        return unread(400, {"error": "bad request"},
                      f"no Content-Length that reads, or a body over {REPLAY_SAVE_BODY_MAX} bytes")
    try:
        handler.connection.settimeout(library.save_read_seconds)
        raw = handler.rfile.read(length)
        handler.connection.settimeout(None)
    except OSError as error:
        handler.close_connection = True
        return log_limited("replay_save_refused", id=replay_id, status=0, address=who, form=form,
                           why=f"the body of {length} bytes did not arrive in {library.save_read_seconds} s: "
                               + repr(error))
    if len(raw) != length:
        handler.close_connection = True
        log_limited("replay_save_refused", id=replay_id, status=400, address=who, form=form,
                    why=f"the body ended after {len(raw)} of {length} bytes")
        return handler.reply({"error": "bad request"}, 400)
    body = {}
    if not form:
        try:
            body = json.loads(raw or b"{}")
        except ValueError:
            body = None
    wanted = query.get("uploaded", [None])[0]
    if wanted is None and isinstance(body, dict):
        wanted = body.get("uploaded")
    if isinstance(wanted, str) and re.fullmatch(r"[0-9]{1,12}", wanted):
        wanted = int(wanted)
    if not isinstance(body, dict) or not (wanted is None or type(wanted) is int):
        log_limited("replay_save_refused", id=replay_id, status=400, address=who, form=form,
                    why="not JSON, or an upload time that is no number")
        return handler.reply({"error": "bad request"}, 400)
    if already and wanted in (None, already["uploaded"]):
        # Saved before this request came: answered from the row read above, nothing written.
        status, reply = 200, {"saved": True, "first": False, **already}
    else:
        # The first save, or (already, with another game's upload time) the 409 of a stale link.
        # Its commit has returned when this does; the answer is written after it.
        status, reply = library.save(replay_id, wanted)
        if status == 200 and not reply["first"] and not already:
            # Someone else's save came between the look above and this one: this request saved
            # nothing, so it is taken off the address's count again.
            library.refund(library.saves, replay_address_key(address))
    ignored = [name for name in ("key", "player", "ticket") if name in body]
    if status == 200:
        link = replay_link(handler, library, replay_id)
        # The save that changes something is always logged; a repeat of it only through the limited log.
        (log if reply["first"] else log_limited)(
            "replay_saved" if reply["first"] else "replay_save_repeat", id=replay_id, n=reply["n"],
            mode=reply["mode"], uploaded=reply["uploaded"], by=reply["by"], first=reply["first"], address=who,
            link=link, form=form, asked_uploaded=wanted, ignored=ignored)
        reply = {"saved": True, "link": link, "uploaded": reply["uploaded"],
                 **({"unfinished": True} if reply.get("unfinished") else {})}
    else:
        reply.pop("ceiling", None)
        log_limited("replay_save_refused", id=replay_id, status=status, why=reply.pop("why"), address=who,
                    form=form, asked_uploaded=wanted, ignored=ignored)
    answer(status, reply)


# Accounts and friends (2026-12-24). The owner's words: "Subspace phase0/accounts-friends-owner-spec.md";
# the plan: PORT_GUIDE.md, "Accounts (user, 2026-12-22)". Like Pokemon Showdown: everyone plays under a
# name; a password is optional and is all that secures a name; a forgotten password is not recovered.
#   guest       a name with no password, under the name rule of before (NAME_PATTERN). Anyone who types
#               it plays on its ladder row. No token, no friends, not found by the name search.
#   registered  a name with a password. From then on that name, in upper or lower case, is refused in both
#               queues and in "enter" unless the token is given. Every other name is another player's to
#               take, however alike it looks ("B0b", "B.ob" and "Bob!" beside "Bob").
# A name that is chosen now has 1 to 20 of a-z (upper or lower case), 0-9 and letters with accents (the owner,
# 2026-12-26: "only allow a-z, 0-9, and letters with accents"). A name of before with other signs in it goes on
# working where it exists: its account signs in, and a ladder row's name can be entered and registered as it is.
# Nobody can register "Player" (ACCOUNT_FIRST_NAME).
# Nothing here logs a password, a token, a host code, a request's body or an address.
# Lines marked OWNER'S CALL are choices the owner has not made: each is built to its recommendation.

# Accented letters: the Latin blocks of Unicode without what is no letter with an accent (x and : as signs, ae, oe,
# eth, thorn, sharp s, dotless i, ...). The app has the same list (Account.cpp, ACCENTED).
ACCOUNT_NAME_PATTERN = re.compile(
    "[A-Za-z0-9\u00c0-\u00c5\u00c7-\u00cf\u00d1-\u00d6\u00d8-\u00dd\u00e0-\u00e5\u00e7-\u00ef\u00f1-\u00f6\u00f8-\u00fd"
    "\u00ff-\u0130\u0134-\u0137\u0139-\u013e\u0141-\u0148\u014c-\u0151\u0154-\u017e\u01a0\u01a1\u01af\u01b0\u01cd-\u01dc"
    "\u01de-\u01e1\u01e6-\u01ed\u01f0\u01f4\u01f5\u01f8-\u01fb\u01fe-\u021b\u021e\u021f\u0226-\u0233\u1e00-\u1e99\u1ea0-\u1ef9]{1,20}")
ACCOUNT_BAD_NAME = "A name has 1 to 20 letters and digits. Letters with accents are fine; spaces and signs are not."
ACCOUNT_FIRST_NAME = "player"               # the name of an app where none was chosen (1.2.0): registered by one
                                            # player, it would keep all the others from playing
ACCOUNT_PASSWORD_MIN = 5                    # the owner, 2026-12-24 night: "5 or more charactes only, dont refuse
                                            # common ones": the length is the only rule
ACCOUNT_PASSWORD_MAX = 128
ACCOUNT_SCRYPT = {"n": 2 ** 15, "r": 8, "p": 1, "dklen": 32}   # hashlib.scrypt; kept with each row ("params")
ACCOUNT_SCRYPT_MAXMEM = 64 * 1024 * 1024
ACCOUNT_SALT_BYTES = 16
ACCOUNT_HASHES_AT_ONCE = 2                  # password hashes worked out at one time (each takes 32 MiB)
ACCOUNT_HASH_WAIT_SECONDS = 3.0             # ... another one waits this long, then 503
ACCOUNT_SESSION_SECONDS = 30 * 24 * 3600    # OWNER'S CALL 9: a token lives this long after its last use
ACCOUNT_SESSIONS_MAX = 8                    # tokens of one account; the one used longest ago goes
ACCOUNT_SESSION_TOUCH_SECONDS = 300         # a token's "used" is written at most this often
ACCOUNT_GUESTS_PLAY_RANKED = True           # OWNER'S CALL 7
ACCOUNT_TOKEN_PATTERN = re.compile(r"[A-Za-z0-9_-]{20,128}")
ACCOUNT_LIMITS = {                          # name -> (most, in this many seconds); 0 = no limit
    "calls": (120, 60),                     # /v1/account and /v1/social requests of one address (not in the
                                            # contract: a brake on floods, far above what an app sends)
    "fails_name_address": (5, 900),         # wrong passwords for one name from one address
    "fails_address": (20, 900),             # ... from one address, whatever the name
    "fails_name": (50, 3600),               # ... for one name, whatever the address
    "registers": (3, 3600)}                 # names one address may register
ACCOUNT_GUARDED = "This name has a password now. Update Subspace to sign in, or pick another name."
ACCOUNT_SIGNIN = "Your sign-in has ended. Sign in again."
# An account's avatar is the number of one picture of the game's own friend list (MenWifiListIcn.NNN
# on the player's disc): 0 to 78, and 999. Only the number is kept; no picture is ever sent or stored.
ACCOUNT_AVATAR_LAST = 78
ACCOUNT_AVATAR_EXTRA = 999


def account_avatar_ok(value):
    return type(value) is int and (0 <= value <= ACCOUNT_AVATAR_LAST or value == ACCOUNT_AVATAR_EXTRA)


ACCOUNT_SCHEMA = (
    """CREATE TABLE account (
        player INTEGER PRIMARY KEY,
        id_key TEXT UNIQUE NOT NULL,
        salt BLOB NOT NULL,
        hash BLOB NOT NULL,
        params TEXT NOT NULL,
        registered TEXT NOT NULL,
        pw_changed TEXT NOT NULL,
        old_key_hash TEXT)""",
    """CREATE TABLE name_index (
        player INTEGER PRIMARY KEY,
        id_key TEXT NOT NULL)""",
    "CREATE INDEX name_index_id_key ON name_index (id_key)",
    """CREATE TABLE session (
        token_hash TEXT PRIMARY KEY,
        player INTEGER NOT NULL,
        created INTEGER NOT NULL,
        used INTEGER NOT NULL)""",
    "CREATE INDEX session_player ON session (player)",
    """CREATE TABLE friend (
        a INTEGER NOT NULL,
        b INTEGER NOT NULL,
        state TEXT NOT NULL,
        "by" INTEGER NOT NULL,
        at TEXT NOT NULL,
        PRIMARY KEY (a, b),
        CHECK (a < b))""",
    "CREATE INDEX friend_b ON friend (b)",
    """CREATE TABLE block (
        player INTEGER NOT NULL,
        blocked INTEGER NOT NULL,
        PRIMARY KEY (player, blocked))""",
    "CREATE TABLE account_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)")

SOCIAL_FRIENDS_MAX = 200
SOCIAL_REQUESTS_OUT_MAX = 20                # open requests one account has sent
SOCIAL_REQUESTS_IN_MAX = 200                # ... and has received (not in the contract: a full list takes no more)
SOCIAL_SEARCH_MIN = 2                       # the owner: "shortest is 2 letters"
SOCIAL_SEARCH_MAX = 20
SOCIAL_SEARCH_RESULTS = 20                  # OWNER'S CALL 2: the most names one search returns
SOCIAL_INVITE_MOST = 3                      # friends one invitation names (the owner: "2 or 3 people", or 1)
SOCIAL_INVITE_SECONDS = 60.0                # the owner, 2026-12-26: how long an invitation waits for its answer
SOCIAL_CODE_WAIT_SECONDS = 20.0             # from the first accept to the inviter's host code
SOCIAL_CODE_KEEP_SECONDS = 60.0             # a host code is kept this long for those who accept later
SOCIAL_AUTH_SECONDS = 5.0                   # a live socket says its token within this time
SOCIAL_IDLE_SECONDS = 90.0                  # ... and is closed when nothing came for this long (apps ping)
SOCIAL_MESSAGE_MAX = 2048                   # bytes of one message of a live socket
SOCIAL_UNAUTHED_PER_ADDRESS = 4             # live sockets of one address that have not said their token yet
SOCIAL_SOCKETS_MAX = 4000                   # live sockets of the whole server (each has two threads); 503 beyond
                                            # (not in the contract)
SOCIAL_RECHECK_SECONDS = 600                # a live socket's token is looked up again this often
SOCIAL_CODE_PATTERN = re.compile(r"[0-9A-Za-z]{4,16}")     # a traversal host code
SOCIAL_STATES = ("idle", "room", "match")   # what an app says of itself; OWNER'S CALL 8: "match" = a game is running
SOCIAL_LIMITS = {
    "friends": (12, 60),                    # GET /v1/social/friends of one account
    "searches": (30, 60),
    "adds": (20, 3600),
    "invites": (6, 60),                     # invitations one account sends
    "pair": (3, 300),                       # ... to one friend
    "chats": (12, 10),                      # chat lines one account sends, to all its friends together
    "chats_in": (30, 10),                   # ... and one account is sent, by all its friends together
    "messages": (20, 10)}                   # messages of one live socket; closed beyond that
SOCIAL_CHAT_CHARACTERS = 200                # one chat line, after chat_text
SOCIAL_SETTINGS = ("friends_max", "requests_out_max", "requests_in_max", "search_results", "invite_seconds",
                   "code_wait", "code_keep", "auth_seconds", "idle_seconds", "unauthed_max")
SOCIAL_CALLS = {("GET", "friends"), ("POST", "search"), ("POST", "add"), ("POST", "accept"), ("POST", "decline"),
                ("POST", "remove"), ("POST", "block"), ("POST", "unblock")}
LIMITS_KEYS_MAX = 200000
ACCOUNT_LOOPBACK_SAID = []
SOCIAL_DECLINED_SECONDS = 10 * 24 * 3600    # a declined or removed account's new requests do nothing this long
                                            # (the owner, 2026-12-24 night: "10 days is fine")


def account_id_key(name):
    """The key names had until 2026-12-26: the ASCII letters, in lower case, and the ASCII digits; "" for a name
    with a letter or digit that is not ASCII. It decides nothing here any more. It is still written (name_index,
    account.id_key) for the server of before, which finds an account by it, if that one has to go back."""
    if any(not char.isascii() and char.isalnum() for char in name):
        return ""
    return "".join(char.lower() for char in name if char.isalnum())


def text_sound(value, depth=2):
    """Whether every string in this value is Unicode text sqlite and the logs can take: JSON
    "\\ud800" decodes to a lone surrogate, which is none (review SEC-7)."""
    if isinstance(value, str):
        try:
            value.encode("utf-8")
        except UnicodeEncodeError:
            return False
        return True
    if depth > 0 and isinstance(value, dict):
        return all(text_sound(key, 0) and text_sound(item, depth - 1) for key, item in value.items())
    if depth > 0 and isinstance(value, list):
        return all(text_sound(item, depth - 1) for item in value)
    return True


def chat_text(value):
    """A chat line as it is passed on: one line of plain text without control characters, direction
    marks and invisible characters (the app's own rule, ChatModel.cpp CleanText). "" for one that
    is no text, is empty or is too long."""
    if not isinstance(value, str):
        return ""
    kept = []
    for char in value:
        c = ord(char)
        if c < 0x20 or 0x7F <= c <= 0x9F or c in (0x2028, 0x2029):
            kept.append(" ")
        elif not (0x200B <= c <= 0x200F or 0x202A <= c <= 0x202E or 0x2060 <= c <= 0x206F or
                  c in (0x061C, 0x180E, 0xFEFF, 0xFFFC) or 0xE0000 <= c <= 0xE007F or 0xD800 <= c <= 0xDFFF or
                  0xFDD0 <= c <= 0xFDEF or c & 0xFFFE == 0xFFFE):
            kept.append(char)
    text = "".join(kept).strip()
    return text if len(text) <= SOCIAL_CHAT_CHARACTERS else ""


def account_token_hash(token):
    return hashlib.sha256(token.encode()).hexdigest()


def account_error(status, code, text):
    return status, {"error": text, "code": code}


def account_settings(accounts, social, text):
    """Tests only (--account-set): "registers=1000/3600,scrypt_n=1024,invite_seconds=2"."""
    for part in filter(None, (text or "").split(",")):
        name, _, value = part.partition("=")
        table = accounts.limit if name in accounts.limit else social.limit if name in social.limit else None
        if name == "scrypt_n":
            accounts.scrypt["n"] = int(value)
        elif table is not None:
            most, _, seconds = value.partition("/")
            table[name] = (int(most), float(seconds) if seconds else table[name][1])
        elif name in SOCIAL_SETTINGS:
            setattr(social, name, type(getattr(social, name))(value))
        else:
            raise ValueError(f"unknown account setting {name!r}")


class Limits:
    """What happened how often in the last while, by key. In memory: a restart forgets it."""

    def __init__(self, clock=time.monotonic, keep=3600.0):
        self.clock, self.keep = clock, keep
        self.guard = threading.Lock()
        self.times = {}
        self.swept = clock()

    def full(self, key, limit):
        """Whether `most` were counted in the last `seconds`. Counts nothing."""
        most, seconds = limit
        if most <= 0:
            return False
        now = self.clock()
        with self.guard:
            times = self.times.get(key)
            while times and now - times[0] >= seconds:
                times.popleft()
            return bool(times) and len(times) >= most

    def add(self, key):
        now = self.clock()
        with self.guard:
            self.times.setdefault(key, collections.deque(maxlen=4096)).append(now)
            self.sweep(now)

    def take(self, key, limit):
        """Counts one. False, and nothing counted: the limit is reached."""
        most, seconds = limit
        if most <= 0:
            return True
        now = self.clock()
        with self.guard:
            times = self.times.setdefault(key, collections.deque(maxlen=4096))
            while times and now - times[0] >= seconds:
                times.popleft()
            if len(times) >= most:
                return False
            times.append(now)
            self.sweep(now)
            return True

    def clear(self, key):
        with self.guard:
            self.times.pop(key, None)

    def take_all(self, keys):
        """Counts one for every (key, limit), in one step: requests that come together cannot
        all see the counters empty (review SEC-3). False, and nothing counted: one is full."""
        now = self.clock()
        with self.guard:
            found = []
            for key, (most, seconds) in keys:
                if most <= 0:
                    continue
                times = self.times.setdefault(key, collections.deque(maxlen=4096))
                while times and now - times[0] >= seconds:
                    times.popleft()
                if len(times) >= most:
                    return False
                found.append(times)
            for times in found:
                times.append(now)
            self.sweep(now)
            return True

    def untake(self, key):
        """Takes back the newest one counted for this key."""
        with self.guard:
            times = self.times.get(key)
            if times:
                times.pop()

    def sweep(self, now):
        if now - self.swept < 60 and len(self.times) <= LIMITS_KEYS_MAX:
            return
        self.swept = now
        for key in [key for key, times in self.times.items() if not times or now - times[-1] >= self.keep]:
            del self.times[key]
        if len(self.times) > LIMITS_KEYS_MAX:
            for key in list(self.times)[:LIMITS_KEYS_MAX // 10]:
                del self.times[key]


class Accounts:
    """Names, passwords and tokens. Its tables are new ones in subspace-accounts.db, beside the
    ladder's "players", which keeps every row and every id: a rating never moves. Everything that
    touches the file runs under the ladder's lock, on the ladder's connection."""

    def __init__(self, ladder):
        if not hasattr(hashlib, "scrypt"):
            raise RuntimeError("this Python has no hashlib.scrypt")
        self.ladder = ladder
        self.db = ladder.accounts
        self.lock = ladder.lock
        self.limits = Limits()
        self.limit = dict(ACCOUNT_LIMITS)
        self.scrypt = dict(ACCOUNT_SCRYPT)      # of new passwords; tests make it cheaper
        self.hashing = threading.BoundedSemaphore(ACCOUNT_HASHES_AT_ONCE)
        self.hash_wait = ACCOUNT_HASH_WAIT_SECONDS
        self.now = time.time                    # tests move it
        self.sessions_ended = None              # Social: told the token hashes that are no longer good
        self.private_file(os.path.join(ladder.folder, "subspace-accounts.db"))
        self.migrate()
        self.keep_names()
        ladder.named = self.index_name
        ladder.avatar = self.avatar_of

    # The file.

    @staticmethod
    def players_digest(db):
        """(rows, a hash of every row) of the ladder's players table."""
        digest, rows = hashlib.sha256(), 0
        for row in db.execute("SELECT id, key_hash, name, name_key, created FROM players ORDER BY id"):
            digest.update(json.dumps(row).encode())
            rows += 1
        return rows, digest.hexdigest()

    @staticmethod
    def accounts_digest(db):
        """(rows, a hash of every row) of the players, account and friend tables: what a file that
        has accounts must not lose. The account columns are those of before avatars."""
        digest, rows = hashlib.sha256(), 0
        for query in ("SELECT id, key_hash, name, name_key, created FROM players ORDER BY id",
                      "SELECT player, id_key, salt, hash, params, registered, pw_changed, old_key_hash FROM account "
                      "ORDER BY player",
                      'SELECT a, b, state, "by", at FROM friend ORDER BY a, b'):
            for row in db.execute(query):
                digest.update(repr(row).encode())
                rows += 1
        return rows, digest.hexdigest()

    @staticmethod
    def ratings_digest(db):
        """(rows, a hash of every row) of a season file's ratings table."""
        digest, rows = hashlib.sha256(), 0
        for row in db.execute("SELECT player, name, rating, wins, losses FROM ratings ORDER BY player"):
            digest.update(json.dumps(row).encode())
            rows += 1
        return rows, digest.hexdigest()

    @staticmethod
    def private_file(path):
        """Review SEC-6: the file now holds password hashes. On a Unix host only the server's
        own user may read it (and sqlite's side files, when they exist). Windows: nothing to do."""
        if os.name != "posix":
            return
        for name in (path, path + "-journal", path + "-wal", path + "-shm"):
            try:
                if os.path.exists(name):
                    os.chmod(name, 0o600)
            except OSError as error:
                log("accounts_chmod_failed", file=os.path.basename(name), error=type(error).__name__,
                    why="the file may be readable by other users of this machine")

    def copy_checked(self, source, digest, path):
        """`source` copied by sqlite itself to `path`: written under a .tmp name, read back, and
        given its name only when it holds what the file holds (review C2: a start that is killed
        during the copy leaves no half file with the final name)."""
        before = digest(source)
        partial = path + ".tmp"
        if os.path.exists(partial):
            os.remove(partial)
        copy = sqlite3.connect(partial)
        try:
            source.backup(copy)
            held = digest(copy)
        finally:
            copy.close()
        if held != before:
            os.remove(partial)
            raise RuntimeError(f"the copy {os.path.basename(path)} does not hold what the file holds")
        self.private_file(partial)
        os.replace(partial, path)
        return before

    def migrate(self):
        """The first start with accounts (no account_meta table): a copy of the file beside it
        (subspace-accounts.db.before-accounts-<utc>), then the new tables, every row of before
        in name_index. No row of players is changed. One transaction: a start
        that fails here leaves the file as it was. Every later start: reindex."""
        with self.lock:
            db = self.db
            if db.execute("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'account_meta'").fetchone():
                self.avatar_column()
                return self.reindex()
            db.commit()
            path = os.path.join(self.ladder.folder, "subspace-accounts.db")
            stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
            backup, number = f"{path}.before-accounts-{stamp}", 1
            while os.path.exists(backup):
                number += 1
                backup = f"{path}.before-accounts-{stamp}-{number}"
            # Review C2: the season's ladder file is copied in the same step, under the same stamp.
            # The ratings are in it, by players.id: the two copies go back together or not at all.
            season_db = self.ladder.current()
            season_db.commit()
            season_path = os.path.join(self.ladder.folder, f"subspace-ladder-{self.ladder.season}.db")
            season_backup = f"{season_path}.before-accounts-{backup.rpartition('.before-accounts-')[2]}"
            before = self.copy_checked(db, self.players_digest, backup)
            ratings = self.copy_checked(season_db, self.ratings_digest, season_backup)
            try:
                db.execute("BEGIN")
                for statement in ACCOUNT_SCHEMA:
                    db.execute(statement)
                self.avatar_column(said=False)
                rows = db.execute("SELECT id, name FROM players").fetchall()
                db.executemany("INSERT INTO name_index (player, id_key) VALUES (?, ?)",
                               [(player, account_id_key(name)) for player, name in rows])
                db.executemany("INSERT INTO account_meta (key, value) VALUES (?, ?)",
                               [("schema", "1"), ("migrated", now_text()), ("backup", os.path.basename(backup)),
                                ("backup_ladder", os.path.basename(season_backup))])
                db.commit()
            except Exception:
                db.rollback()
                raise
            if self.players_digest(db) != before:
                raise RuntimeError("the players table changed while the account tables were made")
            log("accounts_migrated", players=before[0], ratings=ratings[0], backup=os.path.basename(backup),
                backup_ladder=os.path.basename(season_backup),
                why="first start with accounts: the accounts file and the season's ladder file were copied, "
                    "then the account tables were added; no row of players was changed. Going back by the "
                    "copies means putting BOTH back, never one")

    def avatar_column(self, said=True):
        """Under the lock, before the caller's commit: the account table of a file from before
        avatars gets its column. Only added, never rebuilt: every row stays and has avatar 0. A
        server of before runs on the file as it did (it names the columns it writes)."""
        if "avatar" not in {row[1] for row in self.db.execute("PRAGMA table_info(account)")}:
            backup = None
            if said:
                # A file that has accounts: a copy of it is made beside it first, as the first start
                # with accounts does it. No copy, no change: the start fails (see Server.__init__).
                self.db.commit()
                path = os.path.join(self.ladder.folder, "subspace-accounts.db")
                stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
                backup, number = f"{path}.before-avatars-{stamp}", 1
                while os.path.exists(backup):
                    number += 1
                    backup = f"{path}.before-avatars-{stamp}-{number}"
                self.copy_checked(self.db, self.accounts_digest, backup)
            self.db.execute("ALTER TABLE account ADD COLUMN avatar INTEGER NOT NULL DEFAULT 0")
            if said:
                log("accounts_avatar_column", backup=os.path.basename(backup),
                    why="a file from before avatars: the file was copied, then the column was added to the account "
                        "table; no row was changed")

    def avatar_of(self, player):
        with self.lock:
            row = self.db.execute("SELECT avatar FROM account WHERE player = ?", (player,)).fetchone()
        return row[0] if row and account_avatar_ok(row[0]) else 0

    def set_avatar(self, token, value):
        """Bearer; avatar -> avatar. The number of the picture friends see beside this account's
        name: 0 to 78, or 999."""
        player = self.player_of(token)
        if player is None:
            return account_error(401, "signin", ACCOUNT_SIGNIN)
        if not account_avatar_ok(value):
            return account_error(400, "bad-avatar", "That picture cannot be chosen.")
        with self.lock:
            changed = self.db.execute("UPDATE account SET avatar = ? WHERE player = ?", (value, player)).rowcount
            self.db.commit()
        if not changed:
            return account_error(401, "signin", ACCOUNT_SIGNIN)
        log_limited("account_avatar", player=player, avatar=value)
        return 200, {"avatar": value}

    def reindex(self):
        """name_index follows players: rows the server of before made or renamed while it ran on
        this file get their entry here."""
        fixed = 0
        for player, name, had in self.db.execute(
                "SELECT p.id, p.name, n.id_key FROM players p LEFT JOIN name_index n ON n.player = p.id").fetchall():
            if had is None or had != account_id_key(name):
                self.index_name(player, name)
                fixed += 1
        self.db.commit()
        if fixed:
            log("accounts_reindexed", rows=fixed, why="rows made or renamed while a server without accounts ran")

    def index_name(self, player, name):
        """Under the lock, before the caller's commit: a new row of players, or a renamed one."""
        self.db.execute("INSERT OR REPLACE INTO name_index (player, id_key) VALUES (?, ?)",
                        (player, account_id_key(name)))

    # Names.

    def account_row(self, name):
        """(player, name, id_key, salt, hash, params) of the account with this name, in upper or lower case, or
        None."""
        with self.lock:
            return self.db.execute("SELECT a.player, p.name, a.id_key, a.salt, a.hash, a.params FROM account a "
                                   "JOIN players p ON p.id = a.player WHERE p.name_key = ?",
                                   (name.casefold(),)).fetchone()

    def name_of(self, player):
        with self.lock:
            row = self.db.execute("SELECT name FROM players WHERE id = ?", (player,)).fetchone()
        return row[0] if row else ""

    def guarded(self, name, token=None):
        """The text an app is shown when this name is somebody's registered one and the token is
        not that account's; None when the name may be used."""
        return self.guarded_for(name, self.player_of(token) if token is not None else None)

    def guarded_for(self, name, player=None):
        """guarded, for the account `player` (None: nobody is signed in). Refused is only another account's own
        name, in upper or lower case."""
        if not isinstance(name, str):
            return None
        row = self.account_row(name)
        return ACCOUNT_GUARDED if row and row[0] != player else None

    def claim_name(self, name):
        """Ranked for a guest (no key, no token): (profile, problem). The row is found by the
        name, as typed by anyone; a name nobody used gets a new row at the start rating."""
        if not ACCOUNT_GUESTS_PLAY_RANKED:
            return None, "Register a password to play ranked."
        problem = self.guarded(name)
        if problem:
            return None, problem
        with self.lock:
            row = self.db.execute("SELECT id FROM players WHERE name_key = ?", (name.casefold(),)).fetchone()
            if row:
                player = row[0]
            else:
                player = self.db.execute(
                    "INSERT INTO players (key_hash, name, name_key, created) VALUES (?, ?, ?, ?)",
                    ("guest:" + secrets.token_hex(16), name, name.casefold(), now_text())).lastrowid
                self.index_name(player, name)
                self.db.commit()
                log("ladder_register", player=player, name=name, guest=True)
            return self.ladder.profile(player), None

    def guest_row(self, name):
        """Whether this name's ladder row was made for a guest (claim_name), bound to no key."""
        with self.lock:
            row = self.db.execute("SELECT key_hash FROM players WHERE name_key = ?", (name.casefold(),)).fetchone()
        return bool(row) and row[0].startswith("guest:")

    def record_of_name(self, name):
        """POST /v1/profile by name: what the ladder shows of it."""
        with self.lock:
            row = self.db.execute("SELECT id FROM players WHERE name_key = ?", (name.casefold(),)).fetchone()
            rating = self.ladder.current().execute("SELECT rating, wins, losses FROM ratings WHERE player = ?",
                                                   (row[0],)).fetchone() if row else None
        if not rating:
            return {"rating": round(RANKED_START), "wins": 0, "losses": 0}
        return {"rating": round(rating[0]), "wins": rating[1], "losses": rating[2]}

    def rating_name(self, player, name):
        """Under the lock: the season's ladder row takes the registered name."""
        db = self.ladder.current()
        row = db.execute("SELECT name FROM ratings WHERE player = ?", (player,)).fetchone()
        if row and row[0] != name:
            if row[0].casefold() != name.casefold():
                db.execute("INSERT INTO former_names (player, name, at) VALUES (?, ?, ?)", (player, row[0], now_text()))
            db.execute("UPDATE ratings SET name = ? WHERE player = ?", (name, player))
            db.commit()

    # Tokens. The server keeps a token's SHA-256 only.

    def player_of(self, token):
        """The account's player id, or None: no such token, or not used for too long."""
        if not isinstance(token, str) or not ACCOUNT_TOKEN_PATTERN.fullmatch(token):
            return None
        return self.touch(account_token_hash(token))

    def touch(self, token_hash):
        now = int(self.now())
        with self.lock:
            row = self.db.execute("SELECT player, used FROM session WHERE token_hash = ?", (token_hash,)).fetchone()
            if not row:
                return None
            if now - row[1] > ACCOUNT_SESSION_SECONDS:
                self.db.execute("DELETE FROM session WHERE token_hash = ?", (token_hash,))
                self.db.commit()
                return None
            if now - row[1] >= ACCOUNT_SESSION_TOUCH_SECONDS:
                self.db.execute("UPDATE session SET used = ? WHERE token_hash = ?", (now, token_hash))
                self.db.commit()
            return row[0]

    def signed(self, token):
        """(player, name) of a good token, or None."""
        player = self.player_of(token)
        return (player, self.name_of(player)) if player is not None else None

    def new_session(self, player):
        """Under the lock, before the caller's commit: (a new token, the hashes of this account's
        tokens that had to go for it)."""
        token, now = secrets.token_urlsafe(32), int(self.now())
        self.db.execute("DELETE FROM session WHERE used < ?", (now - ACCOUNT_SESSION_SECONDS,))
        self.db.execute("INSERT INTO session (token_hash, player, created, used) VALUES (?, ?, ?, ?)",
                        (account_token_hash(token), player, now, now))
        old = [row[0] for row in self.db.execute(
            "SELECT token_hash FROM session WHERE player = ? ORDER BY used DESC, created DESC, rowid DESC "
            "LIMIT -1 OFFSET ?", (player, ACCOUNT_SESSIONS_MAX))]
        self.db.executemany("DELETE FROM session WHERE token_hash = ?", [(token_hash,) for token_hash in old])
        return token, old

    def ended(self, token_hashes):
        """Not under the lock: their live sockets are closed."""
        if token_hashes and self.sessions_ended:
            try:
                self.sessions_ended(token_hashes)
            except Exception as error:
                log_limited("account_fault", error=repr(error))

    # Passwords: hashlib.scrypt, a random salt for each, the parameters kept with the row.

    def params_text(self):
        return "scrypt:{n}:{r}:{p}:{dklen}".format(**self.scrypt)

    @staticmethod
    def params_of(text):
        kind, n, r, p, dklen = text.split(":")
        if kind != "scrypt":
            raise ValueError("unknown password hash")
        return {"n": int(n), "r": int(r), "p": int(p), "dklen": int(dklen)}

    def hash_password(self, password, salt, params):
        """The hash, or None: too many are being worked out (the caller answers 503)."""
        if not self.hashing.acquire(timeout=self.hash_wait):
            log_limited("account_busy", why="password hashes in work", at_once=ACCOUNT_HASHES_AT_ONCE)
            return None
        try:
            return hashlib.scrypt(password.encode("utf-8", "surrogatepass"), salt=salt, n=params["n"], r=params["r"],
                                  p=params["p"], dklen=params["dklen"], maxmem=ACCOUNT_SCRYPT_MAXMEM)
        finally:
            self.hashing.release()

    def verify(self, row, password, address):
        """None when this is the account's password, else (status, reply). The limits are looked
        at first: an address or a name over its limit costs no hash. A wrong password counts for
        the name with the address, for the address and for the name."""
        player, _, id_key, salt, stored, params = row
        counted = (("fails_name_address", id_key, address), ("fails_address", address), ("fails_name", id_key))
        # Counted BEFORE the hash, all three in one step, and taken back when the password is right
        # (or was not looked at): guesses sent at the same time cannot pass the limit (review SEC-3).
        if not self.limits.take_all([(key, self.limit[key[0]]) for key in counted]):
            log_limited("account_limited", player=player)
            return account_error(429, "limit", "Too many wrong passwords. Wait a few minutes and try again.")
        right = False
        if isinstance(password, str) and 0 < len(password) <= ACCOUNT_PASSWORD_MAX:
            try:
                digest = self.hash_password(password, salt, self.params_of(params))
            except Exception:
                for key in counted:
                    self.limits.untake(key)
                raise
            if digest is None:
                for key in counted:
                    self.limits.untake(key)
                return account_error(503, "busy", "The server is busy. Try again in a moment.")
            right = hmac.compare_digest(digest, stored)
        if not right:
            log_limited("account_password_wrong", player=player)
            return account_error(401, "password", "Wrong password.")
        for key in counted:
            self.limits.untake(key)
        self.limits.clear(counted[0])
        return None

    # The calls of /v1/account: each answers (status, reply).

    def typed(self, name):
        """A name as it was typed, without spaces around it; a letter and its accent typed apart are one letter,
        unless a row of before is written that way."""
        name = name.strip() if isinstance(name, str) else ""
        with self.lock:
            if self.db.execute("SELECT 1 FROM players WHERE name_key = ?", (name.casefold(),)).fetchone():
                return name
        return unicodedata.normalize("NFC", name)

    def may_choose(self, name):
        """Whether a name may be entered or registered now: the rule, or a name of before it (keep_names)."""
        if ACCOUNT_NAME_PATTERN.fullmatch(name):
            return True
        if not NAME_PATTERN.fullmatch(name) or len(name) > GUEST_NAME_NEW_MAX:
            return False
        with self.lock:
            return bool(self.db.execute("SELECT 1 FROM account_meta WHERE key = ?",
                                        ("kept:" + name.casefold(),)).fetchone())

    def keep_names(self):
        """Once, at the first start with the rule for new names: the names outside it that have a row now. The
        queue still makes rows for any name (apps of before), and such a later row is no name of before."""
        with self.lock:
            if self.db.execute("SELECT 1 FROM account_meta WHERE key = 'name_rule'").fetchone():
                return
            kept = [("kept:" + key, "") for name, key in self.db.execute("SELECT name, name_key FROM players").fetchall()
                    if not ACCOUNT_NAME_PATTERN.fullmatch(name)]
            self.db.executemany("INSERT OR IGNORE INTO account_meta (key, value) VALUES (?, ?)", kept)
            self.db.execute("INSERT INTO account_meta (key, value) VALUES ('name_rule', ?)", (now_text(),))
            self.db.commit()
        log("accounts_names_kept", names=len(kept), why="names of before with other signs than a new name may have")

    def enter(self, name, password, address):
        """name, password? -> name, registered, token?. A guest's name is taken as typed; a
        registered one is given back as it was registered."""
        name = self.typed(name)
        # Entering is choosing a name: 20 at most (GUEST_NAME_NEW_MAX). A registered name never has more.
        if not self.may_choose(name):
            return account_error(400, "bad-name", ACCOUNT_BAD_NAME)
        if password is not None and not isinstance(password, str):
            return account_error(400, "bad-request", "Bad request.")
        row = self.account_row(name)
        if not row:
            if password:
                return account_error(401, "password", "This name has no password. Leave the password empty, "
                                                      "or use Register to set one.")
            return 200, {"name": name, "registered": False}
        if not password:
            return account_error(401, "password", "This name has a password. Type it to sign in.")
        problem = self.verify(row, password, address)
        if problem:
            return problem
        with self.lock:
            token, old = self.new_session(row[0])
            self.db.commit()
        self.ended(old)
        log_limited("account_entered", player=row[0])
        # "avatar": an app of before does not read it. A guest's answer (above) has none.
        return 200, {"name": row[1], "registered": True, "token": token, "avatar": self.avatar_of(row[0])}

    def register_target(self, name):
        """Under the lock: (the players row with this name, which the registration takes, or None for a new one;
        the problem or None)."""
        row = self.db.execute("SELECT p.id, a.player FROM players p LEFT JOIN account a ON a.player = p.id "
                              "WHERE p.name_key = ?", (name.casefold(),)).fetchone()
        if row and row[1] is not None:
            return None, account_error(409, "taken", "This name is taken.")
        return row[0] if row else None, None

    def new_id_key(self, name):
        """Under the lock: account.id_key of a new account. The key of before when it has one of its own, so that
        the server of before finds the account; else the whole name behind a "=", which no key of before has."""
        key = account_id_key(name)
        if len(key) < 2 or self.db.execute("SELECT 1 FROM account WHERE id_key = ?", (key,)).fetchone():
            key = "=" + name.casefold()
        return key

    def register(self, name, password, address):
        """name, password -> 201 name, token. The row's id and rating stay; its key_hash is
        replaced, so no key of an app of before can use it or rename it any more."""
        name = self.typed(name)
        if not self.may_choose(name):
            return account_error(400, "bad-name", ACCOUNT_BAD_NAME)
        if name.casefold() == ACCOUNT_FIRST_NAME:
            return account_error(400, "bad-name", "Everybody without a name is called Player. Pick another name to "
                                                  "register.")
        if not isinstance(password, str) or not ACCOUNT_PASSWORD_MIN <= len(password) <= ACCOUNT_PASSWORD_MAX:
            return account_error(400, "bad-password", f"A password has {ACCOUNT_PASSWORD_MIN} to "
                                                      f"{ACCOUNT_PASSWORD_MAX} characters.")
        limited = account_error(429, "limit", "Too many names registered from here. Try again in an hour.")
        if self.limits.full(("registers", address), self.limit["registers"]):
            return limited
        with self.lock:
            _, problem = self.register_target(name)
        if problem:
            return problem
        salt = secrets.token_bytes(ACCOUNT_SALT_BYTES)
        digest = self.hash_password(password, salt, self.scrypt)
        if digest is None:
            return account_error(503, "busy", "The server is busy. Try again in a moment.")
        with self.lock:
            target, problem = self.register_target(name)     # again: the hash took a while
            if problem:
                return problem
            if not self.limits.take(("registers", address), self.limit["registers"]):
                return limited
            key_hash, stamp = "acct:" + secrets.token_hex(16), now_text()
            try:
                if target is None:
                    old_key = None
                    player = self.db.execute(
                        "INSERT INTO players (key_hash, name, name_key, created) VALUES (?, ?, ?, ?)",
                        (key_hash, name, name.casefold(), stamp)).lastrowid
                else:
                    player = target
                    old_key = self.db.execute("SELECT key_hash FROM players WHERE id = ?", (player,)).fetchone()[0]
                    self.db.execute("UPDATE players SET key_hash = ?, name = ?, name_key = ? WHERE id = ?",
                                    (key_hash, name, name.casefold(), player))
                self.index_name(player, name)
                self.db.execute(
                    "INSERT INTO account (player, id_key, salt, hash, params, registered, pw_changed, "
                    "old_key_hash) VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
                    (player, self.new_id_key(name), salt, digest, self.params_text(), stamp, stamp, old_key))
                token, old = self.new_session(player)
                self.db.commit()
            except Exception:
                self.db.rollback()
                raise
            self.rating_name(player, name)
        self.ended(old)
        log("account_registered", player=player, name=name, row="new" if target is None else "of before")
        return 201, {"name": name, "token": token}

    def change_password(self, token, old, new, address):
        """Bearer; old, new -> token. Every token of the account ends; the reply has the one new one."""
        player = self.player_of(token)
        if player is None:
            return account_error(401, "signin", ACCOUNT_SIGNIN)
        if not isinstance(new, str) or not ACCOUNT_PASSWORD_MIN <= len(new) <= ACCOUNT_PASSWORD_MAX:
            return account_error(400, "bad-password", f"A password has {ACCOUNT_PASSWORD_MIN} to "
                                                      f"{ACCOUNT_PASSWORD_MAX} characters.")
        with self.lock:
            row = self.db.execute("SELECT a.player, p.name, a.id_key, a.salt, a.hash, a.params FROM account a "
                                  "JOIN players p ON p.id = a.player WHERE a.player = ?", (player,)).fetchone()
        if not row:
            return account_error(401, "signin", ACCOUNT_SIGNIN)
        problem = self.verify(row, old, address)
        if problem:
            return problem
        salt = secrets.token_bytes(ACCOUNT_SALT_BYTES)
        digest = self.hash_password(new, salt, self.scrypt)
        if digest is None:
            return account_error(503, "busy", "The server is busy. Try again in a moment.")
        with self.lock:
            ended = [found[0] for found in self.db.execute("SELECT token_hash FROM session WHERE player = ?", (player,))]
            self.db.execute("UPDATE account SET salt = ?, hash = ?, params = ?, pw_changed = ? WHERE player = ?",
                            (salt, digest, self.params_text(), now_text(), player))
            self.db.execute("DELETE FROM session WHERE player = ?", (player,))
            fresh, _ = self.new_session(player)
            self.db.commit()
        self.ended(ended)
        log("account_password_changed", player=player, tokens_ended=len(ended))
        return 200, {"name": row[1], "token": fresh}

    def signout(self, token):
        """Bearer. The token is deleted; one that is dead already answers the same (the app
        deletes its own copy either way). No token at all: 401."""
        if not isinstance(token, str) or not ACCOUNT_TOKEN_PATTERN.fullmatch(token):
            return account_error(401, "signin", ACCOUNT_SIGNIN)
        token_hash = account_token_hash(token)
        with self.lock:
            gone = self.db.execute("DELETE FROM session WHERE token_hash = ?", (token_hash,)).rowcount
            self.db.commit()
        if gone:
            self.ended([token_hash])
        return 200, {}


class LiveSocket(BridgeConnection):
    """A signed-in app's socket of /v1/social/live. send only queues (BridgeConnection), so an app
    that does not read never holds a lock."""

    def __init__(self, sock):
        super().__init__(sock, "social-live")
        self.player = None          # set once it said a good token
        self.name = ""
        self.token_hash = ""
        self.state = "idle"
        self.game_room = None       # the room code its app says it is in
        self.chat = False           # its app said, with its token, that it takes chat lines
        self.in_game = False        # its app says a game program of any kind runs (a replay, a watched game)
        self.full = False           # its app says that it can hold no more chat lines until the game ends
        self.gave = collections.deque(maxlen=8)     # (invitation, host code) it gave, also of those that are over
        self.times = collections.deque()
        self.checked = time.monotonic()

    def send_chat(self, name, text):
        """A chat line goes as UTF-8, not as \\u escapes: 200 emoji written that way are more than the
        2048 bytes an app takes for one message."""
        return self.send_data(text_frame(json.dumps({"t": "chat", "from": name, "text": text},
                                                    ensure_ascii=False).encode()))

    def last(self, payload):
        """Sends this, then closes: once it is out, or a second later."""
        if self.send(payload):
            deadline = time.monotonic() + 1.0
            while time.monotonic() < deadline:
                with self.some:
                    if not self.open or self.pending_bytes <= 0:
                        break
                time.sleep(0.01)
        self.close()


class Social:
    """The friends list (registered accounts only), who is online, invitations, and chat lines from
    friend to friend (passed on, never kept). The lists are
    in subspace-accounts.db (friend, block); who is online and the invitations are in memory.
    Locks: the ladder's for the file, self.lock for memory, the rooms' for a watch id; never one
    inside another, except that a socket is only queued to (LiveSocket.send) under self.lock."""

    def __init__(self, accounts, rooms):
        self.accounts, self.rooms = accounts, rooms
        self.db, self.dblock = accounts.db, accounts.lock
        self.lock = threading.RLock()
        self.limits = Limits()
        self.limit = dict(SOCIAL_LIMITS)
        self.friends_max = SOCIAL_FRIENDS_MAX
        self.requests_out_max = SOCIAL_REQUESTS_OUT_MAX
        self.requests_in_max = SOCIAL_REQUESTS_IN_MAX
        self.search_results = SOCIAL_SEARCH_RESULTS
        self.invite_seconds = SOCIAL_INVITE_SECONDS
        self.code_wait = SOCIAL_CODE_WAIT_SECONDS
        self.code_keep = SOCIAL_CODE_KEEP_SECONDS
        self.auth_seconds = SOCIAL_AUTH_SECONDS
        self.idle_seconds = SOCIAL_IDLE_SECONDS
        self.unauthed_max = SOCIAL_UNAUTHED_PER_ADDRESS
        self.sockets = {}           # player -> {token hash: LiveSocket}
        self.unauthed = {}          # address -> live sockets that have not said their token
        self.invites = {}           # invitation id -> its record (invite)
        self.popups = {}            # player -> the invitation it has not answered yet (one at a time)
        self.stop = threading.Event()
        accounts.sessions_ended = self.sessions_ended

    # The file. Each of these under self.dblock.

    def account_named(self, name):
        """(player, name) of the registered account a typed name means, or None. A guest has none."""
        if not isinstance(name, str) or len(name) > 64:
            return None
        row = self.accounts.account_row(self.accounts.typed(name))
        return (row[0], row[1]) if row else None

    def relation(self, one, two):
        """(state, by) of the two accounts' row, or None."""
        return self.db.execute('SELECT state, "by" FROM friend WHERE a = ? AND b = ?',
                               (min(one, two), max(one, two))).fetchone()

    def blocks(self, player, other):
        return bool(self.db.execute("SELECT 1 FROM block WHERE player = ? AND blocked = ?", (player, other)).fetchone())

    def friends_of(self, player):
        return self.db.execute("SELECT COUNT(*) FROM friend WHERE (a = ? OR b = ?) AND state = 'friends'",
                               (player, player)).fetchone()[0]

    def requests_of(self, player, sent):
        return self.db.execute("SELECT COUNT(*) FROM friend WHERE (a = ? OR b = ?) AND state = 'pending' AND " +
                               ('"by" = ?' if sent else '"by" != ?'), (player, player, player)).fetchone()[0]

    # Memory.

    def tell(self, player, payload):
        with self.lock:
            for conn in list(self.sockets.get(player, {}).values()):
                conn.send(payload)

    def state_of(self, player):
        """Under self.lock: ("offline", None), or the state and room code its app says; of several
        apps of one account the one that plays counts."""
        found = ("offline", None)
        for conn in self.sockets.get(player, {}).values():
            if found[0] == "offline" or SOCIAL_STATES.index(conn.state) > SOCIAL_STATES.index(found[0]):
                found = (conn.state, conn.game_room)
        return found

    # The calls of /v1/social: each answers (status, reply). The caller has checked the token.

    def friends(self, player):
        """-> friends[{name, state, avatar, watch_id?}], requests_in[], requests_out[], avatar,
        request_avatars{name: avatar}. state: offline, idle, room or match, as the friend's own app
        says. watch_id: only of a game that is in the public list now (GET /v1/watch has the same
        id). avatar: the picture's number (the caller's own at the top). The two request lists stay
        plain names, as an app of before reads them; their pictures are in request_avatars."""
        if not self.limits.take(("friends", player), self.limit["friends"]):
            return account_error(429, "limit", "Too many refreshes. Wait a minute.")
        with self.dblock:
            rows = self.db.execute(
                'SELECT p.id, p.name, f.state, f."by", a.avatar FROM friend f JOIN players p '
                "ON p.id = CASE WHEN f.a = ? THEN f.b ELSE f.a END LEFT JOIN account a ON a.player = p.id "
                "WHERE f.a = ? OR f.b = ? ORDER BY lower(p.name), p.id", (player, player, player)).fetchall()
            own = self.db.execute("SELECT avatar FROM account WHERE player = ?", (player,)).fetchone()
        with self.lock:
            states = {other: self.state_of(other) for other, _, state, _, _ in rows if state == "friends"}
        friends, asked_me, asked_by_me, in_rooms, request_avatars = [], [], [], [], {}
        for other, name, state, by, avatar in rows:
            if state == "declined":
                continue                # a kept decision: in nobody's list
            avatar = avatar if account_avatar_ok(avatar) else 0
            if state != "friends":
                (asked_by_me if by == player else asked_me).append(name)
                request_avatars[name] = avatar
                continue
            entry = {"name": name, "state": states[other][0], "avatar": avatar}
            friends.append(entry)
            if states[other][1]:
                in_rooms.append((entry, states[other][1]))
        if in_rooms:
            now = time.monotonic()
            with self.rooms.lock:
                for entry, room in in_rooms:
                    if self.rooms.watch_listable(room, now):
                        entry["watch_id"] = self.rooms.watch_name(room)
        return 200, {"friends": friends, "requests_in": asked_me, "requests_out": asked_by_me,
                     "avatar": own[0] if own and account_avatar_ok(own[0]) else 0, "request_avatars": request_avatars}

    def add(self, player, name):
        """A request; the other accepts or declines. Two requests that cross make a friendship."""
        if not self.limits.take(("adds", player), self.limit["adds"]):
            return account_error(429, "limit", "Too many friend requests. Try again later.")
        full = account_error(409, "full", "A friends list or a request list is full.")
        made = asked = False
        with self.dblock:
            other = self.account_named(name)
            if not other:
                return account_error(404, "no-account", "No registered account has this name.")
            other = other[0]
            if other == player:
                return account_error(400, "self", "That is your own name.")
            row = self.relation(player, other)
            pair = (min(player, other), max(player, other))
            if row and row[0] == "pending" and row[1] == other:
                if self.friends_of(player) >= self.friends_max or self.friends_of(other) >= self.friends_max:
                    return full
                self.db.execute("UPDATE friend SET state = 'friends', at = ? WHERE a = ? AND b = ?", (now_text(), *pair))
                made = True
            elif row and row[0] == "declined" and row[1] == player and self.declined_young(player, other):
                # Review SEC-4: this account was declined (or removed) by the other one not long
                # ago. Its new request does nothing, and it is not told.
                pass
            elif not row or row[0] == "declined":
                # Somebody who blocked this account gets no request, and this account is not told.
                hidden = self.blocks(other, player)
                if not hidden and (self.friends_of(player) >= self.friends_max or
                                   self.requests_of(player, True) >= self.requests_out_max or
                                   self.requests_of(other, False) >= self.requests_in_max):
                    return full
                # Asking somebody this account had blocked takes the block back.
                self.db.execute("DELETE FROM block WHERE player = ? AND blocked = ?", (player, other))
                if not hidden:
                    self.db.execute('INSERT OR REPLACE INTO friend (a, b, state, "by", at) VALUES (?, ?, ?, ?, ?)',
                                    (*pair, "pending", player, now_text()))
                    asked = True
            self.db.commit()
            mine = self.accounts.name_of(player)
        if asked:
            self.tell(other, {"t": "request", "from": mine})
        if made:
            self.tell(other, {"t": "changed"})
            self.tell(player, {"t": "changed"})
        return 200, {}

    def accept(self, player, name):
        with self.dblock:
            other = self.account_named(name)
            row = self.relation(player, other[0]) if other else None
            if not row or row[0] != "pending" or row[1] != other[0]:
                return account_error(404, "no-request", "This player has not asked to be your friend.")
            other = other[0]
            if self.friends_of(player) >= self.friends_max or self.friends_of(other) >= self.friends_max:
                return account_error(409, "full", "A friends list is full.")
            self.db.execute("UPDATE friend SET state = 'friends', at = ? WHERE a = ? AND b = ?",
                            (now_text(), min(player, other), max(player, other)))
            self.db.commit()
        self.tell(other, {"t": "changed"})
        self.tell(player, {"t": "changed"})
        return 200, {}

    def declined_young(self, asker, other):
        """Under self.dblock: whether the "declined" row of the two is younger than SOCIAL_DECLINED_SECONDS."""
        return bool(self.db.execute(
            "SELECT 1 FROM friend WHERE a = ? AND b = ? AND state = 'declined' AND "
            "strftime('%s', 'now') - strftime('%s', at) < ?",
            (min(asker, other), max(asker, other), SOCIAL_DECLINED_SECONDS)).fetchone())

    def unlink(self, player, name, state=None, by_other=False, forget=False):
        """Ends the two accounts' row (of this state, asked by the other one): the other
        account's player id when a row went, else None; (status, reply) for a name that is none.
        Review SEC-4: the decision is kept. A request of the other one that is declined, and a
        friendship that is ended, leave a "declined" row naming the other one, whose new requests
        then do nothing for a while. A request of this account's own, and forget=True, delete."""
        with self.dblock:
            other = self.account_named(name)
            if not other:
                return account_error(404, "no-account", "No registered account has this name.")
            row = self.relation(player, other[0])
            if not row or row[0] == "declined" and not forget or (state and row[0] != state) or \
                    (by_other and row[1] != other[0]):
                return None
            pair = (min(player, other[0]), max(player, other[0]))
            if forget or (row[0] == "pending" and row[1] == player):
                self.db.execute("DELETE FROM friend WHERE a = ? AND b = ?", pair)
            else:
                self.db.execute('UPDATE friend SET state = \'declined\', "by" = ?, at = ? WHERE a = ? AND b = ?',
                                (other[0], now_text(), *pair))
            self.db.commit()
            return other[0] if row[0] != "declined" else None

    def decline(self, player, name):
        """A request of the other account is deleted. The other one is not told."""
        found = self.unlink(player, name, "pending", True)
        return found if isinstance(found, tuple) else (200, {})

    def remove(self, player, name):
        """The owner: "removes from both". Also takes back a request, or drops one that came."""
        found = self.unlink(player, name)
        if isinstance(found, tuple):
            return found
        if found is not None:
            self.tell(found, {"t": "changed"})
            self.tell(player, {"t": "changed"})
        return 200, {}

    def block(self, player, name):
        """No window has it yet (OWNER'S CALL 11): the friendship or request goes, the blocked
        account's requests and invitations do nothing from now on and it does not find this name."""
        found = self.unlink(player, name, forget=True)
        if isinstance(found, tuple):
            return found
        with self.dblock:
            other = self.account_named(name)
            if other and other[0] != player:
                self.db.execute("INSERT OR IGNORE INTO block (player, blocked) VALUES (?, ?)", (player, other[0]))
                self.db.commit()
        if found is not None:
            self.tell(found, {"t": "changed"})
        return 200, {}

    def unblock(self, player, name):
        with self.dblock:
            other = self.account_named(name)
            if not other:
                return account_error(404, "no-account", "No registered account has this name.")
            self.db.execute("DELETE FROM block WHERE player = ? AND blocked = ?", (player, other[0]))
            self.db.commit()
        return 200, {}

    def search(self, player, q):
        """q -> names[], more. Registered names that contain q, whatever the case: the name that
        is q first, then those that start with it, then the others, each group by the alphabet."""
        text = unicodedata.normalize("NFC", q.strip()).casefold() if isinstance(q, str) else ""
        if not SOCIAL_SEARCH_MIN <= len(text) <= SOCIAL_SEARCH_MAX:
            return account_error(400, "bad-query", f"Type {SOCIAL_SEARCH_MIN} to {SOCIAL_SEARCH_MAX} characters.")
        if not self.limits.take(("searches", player), self.limit["searches"]):
            return account_error(429, "limit", "Too many searches. Wait a minute.")
        most = max(1, self.search_results)
        with self.dblock:
            rows = self.db.execute(
                "SELECT p.name FROM account a JOIN players p ON p.id = a.player "
                "WHERE instr(p.name_key, ?) > 0 AND a.player != ? AND NOT EXISTS "
                "(SELECT 1 FROM block b WHERE b.player = a.player AND b.blocked = ?) "
                "ORDER BY p.name_key != ?, instr(p.name_key, ?) != 1, p.name_key LIMIT ?",
                (text, player, player, text, text, most + 1)).fetchall()
        return 200, {"names": [row[0] for row in rows[:most]], "more": len(rows) > most}

    # WS /v1/social/live.

    def unauthed_less(self, address):
        """Under self.lock."""
        left = self.unauthed.get(address, 0) - 1
        if left > 0:
            self.unauthed[address] = left
        else:
            self.unauthed.pop(address, None)

    def live_unsigned(self, conn):
        with self.lock:
            late = conn.player is None
        if late:
            log_limited("social_live_unsigned", why="no token in time; closed")
            conn.close()

    def live(self, handler, address=None):
        """One socket of a signed-in app. Its first message, within auth_seconds, is
        {"t":"auth","token"}: the token is never in the address. A second socket with the same
        token takes the first one's place."""
        if address is None:
            address = replay_address_key(replay_address(handler))
        if not handler.headers.get("Sec-WebSocket-Key") or handler.headers.get("Upgrade", "").lower() != "websocket":
            return handler.reply({"error": "websocket only"}, 400)
        with self.lock:
            waiting = self.unauthed.get(address, 0)
            total = sum(len(group) for group in self.sockets.values()) + sum(self.unauthed.values())
            refused = waiting >= self.unauthed_max or total >= SOCIAL_SOCKETS_MAX
            if not refused:
                self.unauthed[address] = waiting + 1
        if refused:
            log_limited("social_live_refused", waiting=waiting, sockets=total,
                        why="sockets of one address that did not sign in yet, or of the whole server")
            status, reply = account_error(429 if waiting >= self.unauthed_max else 503, "limit",
                                          "Too many connections. Try again in a moment.")
            return handler.reply(reply, status)
        counted, conn, timer = True, None, None
        try:
            if not handler.upgrade():
                return
            conn = LiveSocket(handler.connection)
            # Two clocks: no single read waits longer than this, and the timer ends a socket that
            # trickles bytes to stay open. (A read that is already waiting is not ended by the
            # timer's shutdown on every system; its own timeout ends it.)
            handler.connection.settimeout(self.auth_seconds + 1.0)
            timer = threading.Timer(self.auth_seconds, self.live_unsigned, (conn,))
            timer.daemon = True
            timer.start()
            message = read_frame(handler.rfile, SOCIAL_MESSAGE_MAX)
            token = message.get("token") if message.get("t") == "auth" else None
            signed = self.accounts.signed(token)
            if not signed:
                return conn.last({"t": "error", "code": "signin", "error": ACCOUNT_SIGNIN})
            with self.lock:
                if not conn.open:
                    return
                conn.player, conn.name = signed
                conn.chat = message.get("chat") == 1
                conn.token_hash = account_token_hash(token)
                self.unauthed_less(address)
                counted = False
                group = self.sockets.setdefault(conn.player, {})
                old, group[conn.token_hash] = group.get(conn.token_hash), conn
                sockets = sum(len(group) for group in self.sockets.values())
            timer.cancel()
            if old:
                old.close()
                self.live_gone(old)     # now, not when its own thread notices
            handler.connection.settimeout(self.idle_seconds)
            conn.send({"t": "ok", "name": conn.name, "chat": 1})     # chat: this server passes chat lines on
            log_limited("social_live", player=conn.player, replaced=bool(old), sockets=sockets)
            while self.live_message(conn, read_frame(handler.rfile, SOCIAL_MESSAGE_MAX)):
                pass
        except (EOFError, OSError, ValueError, RecursionError, struct.error):
            pass
        finally:
            if timer:
                timer.cancel()
            if counted:
                with self.lock:
                    self.unauthed_less(address)
            if conn:
                self.live_gone(conn)
                conn.close()
            handler.close_connection = True

    def live_message(self, conn, message):
        """One message of a live socket. False: the socket is closed."""
        now = time.monotonic()
        most, seconds = self.limit["messages"]
        while conn.times and now - conn.times[0] >= seconds:
            conn.times.popleft()
        if most > 0 and len(conn.times) >= most:
            log_limited("social_live_fast", player=conn.player, limit=most, seconds=seconds)
            conn.last({"t": "error", "code": "rate", "error": "Too many messages."})
            return False
        conn.times.append(now)
        if not text_sound(message):
            return True                 # not Unicode text (review SEC-7): dropped, counted
        if now - conn.checked >= SOCIAL_RECHECK_SECONDS:
            conn.checked = now
            if self.accounts.touch(conn.token_hash) != conn.player:
                conn.last({"t": "error", "code": "signin", "error": ACCOUNT_SIGNIN})
                return False
        kind = message.get("t")
        if kind == "ping":
            conn.send({"t": "pong"})
        elif kind == "state":
            state, room = message.get("s"), message.get("room")
            if state in SOCIAL_STATES:
                with self.lock:
                    conn.state = state
                    conn.game_room = (room if state != "idle" and isinstance(room, str) and
                                      WATCH_ROOM_PATTERN.fullmatch(room) else None)
                    conn.in_game = state == "match" or message.get("game") is True
                    conn.full = message.get("full") is True
        elif kind == "invite":
            self.invite(conn, message)
        elif kind == "answer":
            self.answer(conn, message)
        elif kind == "host-code":
            self.host_code(conn, message)
        elif kind == "chat":
            self.chat(conn, message)
        return True

    def live_gone(self, conn):
        """A live socket closed: its invitations end; who it had invited or was invited by is told."""
        with self.lock:
            if conn.player is None:
                return
            group = self.sockets.get(conn.player)
            if group and group.get(conn.token_hash) is conn:
                del group[conn.token_hash]
                if not group:
                    del self.sockets[conn.player]
            for invite_id, record in list(self.invites.items()):
                if record["socket"] is conn:
                    self.invite_drop(invite_id, "the inviter's socket closed")
                    continue
                target = record["targets"].get(conn.player)
                if target and ((target["r"] == "sent" and conn.player not in self.sockets) or
                               (target["r"] == "accepted" and target["socket"] is conn and not target["joined"])):
                    target["r"] = "offline"
                    if self.popups.get(conn.player) == invite_id:
                        del self.popups[conn.player]
                    record["socket"].send({"t": "result", "id": invite_id, "to": target["name"], "r": "offline"})

    def sessions_ended(self, token_hashes):
        """Signed out, the password changed, or too many tokens: those apps' live sockets close."""
        with self.lock:
            found = [conn for group in self.sockets.values() for token_hash, conn in group.items()
                     if token_hash in token_hashes]
        for conn in found:
            self.live_gone(conn)        # offline at once, whenever its own thread notices the close
            conn.last({"t": "error", "code": "signin", "error": ACCOUNT_SIGNIN})

    # Invitations. up: invite{to[], watch}, answer{id, accept}, host-code{id, code};
    # down: invited{id, from, watch, seconds}, result{id, to, r}, join{id, code, watch}.

    def invite(self, conn, message):
        """1 to 3 friends are asked into one room. Each name is answered at once: sent, in-match
        (the owner: refused while the invitee is in a match), offline (also: no friend, no such
        account, blocked) or busy (an invitation is open on that friend's screen, or too many
        went to that friend). watch: the room has 4 players already, the friend is asked to watch."""
        names, watch = message.get("to"), message.get("watch") is True
        if (not isinstance(names, list) or not 1 <= len(names) <= SOCIAL_INVITE_MOST or
                not all(isinstance(name, str) and 0 < len(name) <= 64 for name in names)):
            return conn.send({"t": "error", "code": "bad-request", "error": "An invitation names 1 to 3 friends."})
        if not self.limits.take(("invites", conn.player), self.limit["invites"]):
            return conn.send({"t": "error", "code": "rate", "error": "Too many invitations. Wait a minute."})
        found = []
        with self.dblock:
            for name in names:
                other = self.account_named(name)
                row = self.relation(conn.player, other[0]) if other and other[0] != conn.player else None
                found.append(other[0] if row and row[0] == "friends" and not self.blocks(other[0], conn.player)
                             and not self.blocks(conn.player, other[0]) else None)
        invite_id, now = secrets.token_hex(8), time.monotonic()
        record = {"by": conn.player, "socket": conn, "watch": watch, "made": now, "targets": {},
                  "code": None, "code_at": None, "accepted": None}
        results = []
        with self.lock:
            for name, other in zip(names, found):
                if other is None or other in record["targets"] or other not in self.sockets:
                    result = "offline"
                elif self.state_of(other)[0] == "match":
                    result = "in-match"
                elif other in self.popups or not self.limits.take(("pair", conn.player, other), self.limit["pair"]):
                    result = "busy"
                else:
                    result = "sent"
                    record["targets"][other] = {"name": name, "r": "sent", "socket": None, "joined": False}
                    self.popups[other] = invite_id
                    self.tell(other, {"t": "invited", "id": invite_id, "from": conn.name, "watch": watch,
                                      "seconds": int(self.invite_seconds)})
                results.append(result)
                conn.send({"t": "result", "id": invite_id, "to": name, "r": result})
            if record["targets"]:
                self.invites[invite_id] = record
        log_limited("social_invite", player=conn.player, results=results, watch=watch)

    def chat(self, conn, message):
        """up: chat{n, to, text}; down: chat{from, text} to the friend, chat-result{n, r} to the
        sender. A line is passed on and forgotten: it is in no file and in no log. Friends only,
        looked up for every line, so a remove or a block ends it at once. r: sent; in-game (passed
        on; the friend's app holds it until his game ends); offline (not passed on; also: no
        friend, blocked, no such account, so that a block is not told); old-app (none of his apps
        knows chat); limit (this account sends too fast); busy (the friend is sent too much by
        everybody together); full (not passed on: every app of his that knows chat said that it can
        hold no more lines until his game ends; the sender's app says "not sent" for a word it does
        not know, so an app of before says it too); bad (no text, or too long)."""
        number, name, text = message.get("n"), message.get("to"), chat_text(message.get("text"))
        if type(number) is not int or not 0 <= number < 2 ** 32:
            return
        with self.dblock:
            other = self.account_named(name)
            other = other[0] if other and other[0] != conn.player else None
            row = self.relation(conn.player, other) if other is not None else None
            if not row or row[0] != "friends" or self.blocks(other, conn.player) or self.blocks(conn.player, other):
                other = None
            mine = self.accounts.name_of(conn.player)       # as it is now: conn.name is of the sign-in
        if not self.limits.take(("chats", conn.player), self.limit["chats"]):
            result = "limit"
        elif not text:
            result = "bad"
        else:
            with self.lock:
                apps = list(self.sockets.get(other, {}).values()) if other is not None else []
                able = [app for app in apps if app.chat]
                room = [app for app in able if not app.full]
                if not apps:
                    result = "offline"
                elif not able:
                    result = "old-app"
                elif not room:
                    result = "full"
                elif not self.limits.take(("chats_in", other), self.limit["chats_in"]):
                    result = "busy"
                elif not any([app.send_chat(mine, text) for app in room]):
                    result = "offline"
                else:
                    result = "in-game" if any(app.in_game for app in apps) else "sent"
        conn.send({"t": "chat-result", "n": number, "r": result})
        log_limited("social_chat", player=conn.player, result=result)

    def answer(self, conn, message):
        """The invited friend's Accept or Decline. One that is late, or of nobody who was asked, does nothing."""
        invite_id, accept = message.get("id"), message.get("accept") is True
        with self.lock:
            record = self.invites.get(invite_id) if isinstance(invite_id, str) else None
            target = record["targets"].get(conn.player) if record else None
            if not target or target["r"] != "sent":
                return
            if self.popups.get(conn.player) == invite_id:
                del self.popups[conn.player]
            target.update(r="accepted" if accept else "declined", socket=conn)
            record["socket"].send({"t": "result", "id": invite_id, "to": target["name"], "r": target["r"]})
            if accept:
                if record["accepted"] is None:
                    record["accepted"] = time.monotonic()
                self.invite_join(invite_id, record)
        log_limited("social_answer", player=conn.player, accept=accept)

    def host_code(self, conn, message):
        """The inviter's traversal host code, from the socket that sent the invitation and no
        other. It goes to those who accepted, and to nobody else. Never logged. An app gives the
        same code again for each further friend who accepts: that is no error."""
        invite_id, code = message.get("id"), message.get("code")
        with self.lock:
            record = self.invites.get(invite_id) if isinstance(invite_id, str) else None
            if (invite_id, code) in conn.gave:
                return
            if not record or record["socket"] is not conn:
                why = "no invitation of this socket"
            elif not isinstance(code, str) or not SOCIAL_CODE_PATTERN.fullmatch(code):
                why = "not a host code"
            elif record["code"] is not None:
                why = "it has its host code already"
            else:
                why = None
                record["code"], record["code_at"] = code, time.monotonic()
                conn.gave.append((invite_id, code))
                self.invite_join(invite_id, record)
        if why:
            log_limited("social_code_refused", player=conn.player, why=why)
            conn.send({"t": "error", "code": "bad-code", "error": "The invitation is over."})

    def invite_join(self, invite_id, record):
        """Under self.lock: those who accepted get the host code, once it is there."""
        if record["code"] is None:
            return
        for target in record["targets"].values():
            if target["r"] == "accepted" and not target["joined"]:
                target["joined"] = True
                target["socket"].send({"t": "join", "id": invite_id, "code": record["code"], "watch": record["watch"]})

    def invite_drop(self, invite_id, why):
        """Under self.lock."""
        record = self.invites.pop(invite_id, None)
        if record:
            for player in record["targets"]:
                if self.popups.get(player) == invite_id:
                    del self.popups[player]
            log_limited("social_invite_over", player=record["by"], why=why,
                        results=[target["r"] for target in record["targets"].values()])

    def tick(self, now):
        with self.lock:
            for invite_id, record in list(self.invites.items()):
                targets = record["targets"]
                for player, target in targets.items():
                    if target["r"] == "sent" and now - record["made"] >= self.invite_seconds:
                        target["r"] = "timeout"
                        if self.popups.get(player) == invite_id:
                            del self.popups[player]
                        record["socket"].send({"t": "result", "id": invite_id, "to": target["name"], "r": "timeout"})
                if record["code"] is None and record["accepted"] is not None and \
                        now - record["accepted"] >= self.code_wait:
                    self.invite_drop(invite_id, "the inviter sent no host code in time")
                elif record["code"] is not None and now - record["code_at"] >= self.code_keep:
                    self.invite_drop(invite_id, "its host code was kept long enough")
                elif not any(target["r"] == "sent" or (target["r"] == "accepted" and not target["joined"])
                             for target in targets.values()):
                    self.invite_drop(invite_id, "everybody answered")

    def run(self):
        while not self.stop.wait(0.2):
            try:
                self.tick(time.monotonic())
            except Exception as error:
                log_limited("social_fault", error=repr(error))


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, data=".", clock=utc_now, replay_dir=None, replay_options=None, sweep_seconds=15,
                 test_rooms=(), replay_grace=REPLAY_GRACE_SECONDS):
        self.ladder = Ladder(data, clock)
        self.rooms = Rooms(self.ladder)
        self.rooms.replay_grace_seconds = replay_grace
        self.matchmaker = Matchmaker(self.rooms)
        self.sweep_seconds = sweep_seconds
        # Accounts and friends that cannot be set up (the backup before the first change of the
        # accounts file failed, say) must not stop matchmaking, rooms and the ladder: the server
        # runs as it did before them, /v1/status does not say "accounts", every /v1/account and
        # /v1/social request answers 503, and the accounts file is as it was.
        # That is right only while nothing is registered (the first change of the file failed).
        # Once the file has the account tables, a server without accounts would let anybody play
        # under a registered name: then it does not start at all (review C4, fail closed). The
        # operator fixes the cause, or runs the server file of before on purpose.
        had_accounts = bool(self.ladder.accounts.execute(
            "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'account_meta'").fetchone())
        try:
            self.accounts = Accounts(self.ladder)
            self.social = Social(self.accounts, self.rooms)
            self.rooms.seat_name = self.seat_name
        except Exception as error:
            if had_accounts:
                log("accounts_failed", db=os.path.join(data, "subspace-accounts.db"), error=repr(error),
                    effect="the file has registered accounts, so the server does NOT start without them: "
                           "their names would be open to anybody")
                raise
            self.accounts = self.social = None
            self.ladder.named = self.ladder.avatar = None
            log("accounts_failed", db=os.path.join(data, "subspace-accounts.db"), error=repr(error),
                effect="the server runs without accounts and friends; their requests answer 503")
        # A replay library that cannot be opened must not stop matchmaking, rooms and the ladder:
        # the server runs without one and every /api/replays request answers 503.
        folder = replay_dir or os.path.join(data, "replays")
        try:
            self.replays = ReplayLibrary(data, folder, **(replay_options or {}))
        except Exception as error:
            self.replays = None
            log("replay_library_failed", folder=os.path.abspath(folder),
                db=os.path.join(data, "subspace-replays.db"), error=repr(error),
                effect="the server runs without the replay library; replay requests answer 503")
        self.rooms.replays = self.replays
        # Tests only: rooms this server does not make by itself (a With Friends room, a room whose
        # replays are link-only), there from the start.
        for code, mode, players, link_only in test_rooms:
            self.rooms.add_match(code, players[0], players[1], mode, others=players[2:], link_only=link_only)
            log("test_room", room=code, mode=mode, players=[name for _, name in players], link_only=link_only)
        super().__init__(address, Handler)
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        udp.bind((address[0], self.server_port))
        self.matchmaker.udp = udp
        self.matchmaker.udp_port = udp.getsockname()[1]
        threading.Thread(target=self.matchmaker.serve_udp, args=(udp,), daemon=True).start()
        threading.Thread(target=self.sweep, daemon=True).start()
        threading.Thread(target=self.rooms.feed_tick_loop, daemon=True).start()
        threading.Thread(target=self.matchmaker.repair, daemon=True).start()
        if self.social:
            threading.Thread(target=self.social.run, daemon=True).start()
        if self.replays:
            threading.Thread(target=self.replay_sweep, args=(self.replays,), daemon=True).start()

    def seat_name(self, name, host):
        """A With Friends seat's name as the server shows it (review SEC-2). The host's launcher
        types every seat's name, so a registered name is shown as typed only for the host's own
        account (`host`: its player id, from the Bearer token of /v1/friends/open) and for that
        account's friends. Any other registered name gets a mark in front."""
        if not self.accounts.guarded_for(name, host):
            return name
        if host is not None:
            other = self.social.account_named(name)
            if other:
                with self.accounts.lock:
                    row = self.social.relation(host, other[0])
                if row and row[0] == "friends":
                    return name
        return ("~" + name)[:24]

    def replay_sweep(self, library):
        """The library's own thread, started once the server listens: the look at every file that
        a start needs, then the sweep of unsaved replays. The rooms and ladder sweep never waits for it."""
        try:
            library.reconcile()
        except Exception as error:
            if not library.closed:
                log("replay_reconcile_failed", folder=library.folder, error=repr(error))
        while not library.closed:
            time.sleep(self.sweep_seconds)
            try:
                if not library.closed:
                    library.sweep()
            except Exception as error:
                if not library.closed:
                    log("replay_sweep_failed", error=repr(error))

    def sweep(self):
        while True:
            time.sleep(self.sweep_seconds)
            try:
                self.rooms.sweep()
            except Exception as error:
                log("sweep_failed", error=repr(error))
            try:
                self.ladder.decay_due()
            except sqlite3.Error as error:
                log("decay_failed", error=str(error))

    def server_close(self):
        self.rooms.feed_stop.set()
        if self.social:
            self.social.stop.set()
        super().server_close()
        try:
            self.matchmaker.udp.close()
        except OSError:
            pass

    def handle_error(self, request, address):
        pass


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

    def reply_html(self, text, status=200, policy=None):
        data = text.encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        if policy:
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("Content-Security-Policy", policy)
            self.send_header("Referrer-Policy", "no-referrer")
            self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def body(self):
        try:
            count = int(self.headers.get("Content-Length", 0))
            if not 0 <= count <= 16384:
                self.close_connection = True    # what is not read must not be taken for a request
                return None
            value = json.loads(self.rfile.read(count))
        except (ValueError, RecursionError):
            return None
        return value if isinstance(value, dict) else None

    def upgrade(self):
        key = self.headers.get("Sec-WebSocket-Key")
        if not key or self.headers.get("Upgrade", "").lower() != "websocket":
            self.reply({"error": "websocket only"}, 400)
            return None
        self.send_response(101)
        self.send_header("Connection", "Upgrade")
        self.send_header("Upgrade", "websocket")
        accept = hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
        self.send_header("Sec-WebSocket-Accept", base64.b64encode(accept).decode())
        self.end_headers()
        self.wfile.flush()
        return Connection(self.connection)

    def replay(self, method):
        return replay_request(self, method, self.server.replays, self.server.rooms.replay_owner,
                              self.server.rooms.replay_announce, self.server.rooms.replay_colours)

    def replay_site(self):
        """Keeps the start of a replay's link for the rosters when the library was given no public origin."""
        library = self.server.replays
        if library and not library.origin:
            origin = replay_origin(self, library)
            if origin:
                self.server.rooms.replay_site = origin

    def do_POST(self):
        if self.replay("POST"):
            return
        if self.path == "/v1/profile":
            body = self.body() or {}
            key = str(body.get("key", ""))
            if not KEY_PATTERN.fullmatch(key):
                # An app that knows accounts asks by name: a rating is public, as on the ladder.
                name, accounts = body.get("name"), self.server.accounts
                if "key" not in body and accounts and isinstance(name, str) and text_sound(name) and \
                        NAME_PATTERN.fullmatch(name.strip()):
                    return self.reply(accounts.record_of_name(name.strip()))
                return self.reply({"error": "bad request"}, 400)
            return self.reply(self.server.ladder.record_of(key))
        if self.path.startswith(("/v1/account/", "/v1/social/")):
            return self.account_call("POST", self.path)
        if self.path == "/v1/friends/open":
            # The host's account, when its app sent the token (never read from the address or body).
            accounts = self.server.accounts
            host = accounts.player_of(self.bearer()) if accounts else None
            status, reply = self.server.rooms.friends_open(self.body(), watch_address(self), host)
            return self.reply(reply, status)
        if self.path != "/api/multiplayer/ticket":
            return self.reply({}, 404)
        body = self.body()
        if not body:
            return self.reply({"error": "bad request"}, 400)
        proxied = self.client_address[0] in ("127.0.0.1", "::1")
        scheme = "https" if proxied and self.headers.get("X-Forwarded-Proto") == "https" else "http"
        if "watch_id" in body or "watch" in body:
            return self.watch_give(body, scheme)
        token = self.server.rooms.mint(str(body.get("room", "")), str(body.get("player_id", "")))
        if not token:
            return self.reply({"error": "This match is over or was never made"}, 403)
        self.reply({"url": scheme + "://" + self.headers.get("Host", ""), "ticket": token,
                    "direct": True, "ice": ICE_SERVERS})

    def watch_give(self, body, scheme):
        """A watcher's ticket: for a room of the public list ("watch_id", looked up among those ids
        only), or for a room's code ("watch", looked up among the codes only)."""
        rooms, by_id = self.server.rooms, "watch_id" in body
        name = body.get("watch_id" if by_id else "watch")
        if not isinstance(name, str) or not WATCH_ROOM_PATTERN.fullmatch(name):
            log_limited("watch_ticket", room=log_text(name), by_id=by_id, given=False, full=False, why="not a name")
            return self.reply({"error": "bad request"}, 400)
        with rooms.lock:
            room = rooms.watch_room(name) if by_id else name
            token = rooms.mint_watch(room, name) if room is not None else None
            full = rooms.watch_full(watch_address(self)) if token else None
            if full:
                rooms.tickets.pop(token, None)
                rooms.watch_tokens[room].remove(token)
        log_limited("watch_ticket", room=log_text(name), by_id=by_id, given=bool(token) and not full, full=full)
        if full:
            return self.watch_refuse(full)
        if not token:
            return self.reply({"error": WATCH_OVER}, 403)
        self.reply({"url": scheme + "://" + self.headers.get("Host", ""), "ticket": token, "watch": "/watch/" + name})

    def watch_refuse(self, full):
        self.reply({"error": WATCH_FULL, "full": True, **({"address": True} if full == "address" else {})}, 503)

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path)
        if self.replay("GET"):
            return
        if path.path == "/v1/watch":
            rooms, now = self.server.rooms, time.monotonic()
            with rooms.lock:
                listed = (rooms.watch_list(now) if rooms.watch_asked(replay_address_key(replay_address(self)), now)
                          else None)
            return self.reply(listed) if listed else self.reply({"error": "Too many requests, try again in a minute"}, 429)
        if path.path == "/spectate":
            rooms, now = self.server.rooms, time.monotonic()
            with rooms.lock:
                listed = (rooms.watch_list(now) if rooms.watch_asked(replay_address_key(replay_address(self)), now)
                          else None)
            return self.reply_html(watch_page_html(listed, self.server.replays is not None), 200 if listed else 429)
        if path.path == "/v1/live":
            # A player's launcher asks for its own match's public id ("Copy spectate link"), by the replay
            # id it was told for one of the room's games. Counts as one asking of the list.
            replay_id = urllib.parse.parse_qs(path.query).get("replay", [""])[0]
            rooms = self.server.rooms
            with rooms.lock:
                asked = rooms.watch_asked(replay_address_key(replay_address(self)), time.monotonic())
                name = rooms.live_of(replay_id) if asked and REPLAY_ID_PATTERN.fullmatch(replay_id) else None
            log_limited("live_asked", found=name is not None, limited=not asked)
            if not asked:
                return self.reply({"error": "Too many requests, try again in a minute"}, 429)
            return self.reply({"id": name}) if name else self.reply({"error": "This match can't be spectated"}, 404)
        if path.path.startswith("/live/"):
            # One game's page. It counts as one asking of the list, which it is made from.
            name, rooms, now = path.path[len("/live/"):], self.server.rooms, time.monotonic()
            game = None
            with rooms.lock:
                asked = rooms.watch_asked(replay_address_key(replay_address(self)), now)
                if asked and WATCH_ROOM_PATTERN.fullmatch(name) and rooms.watch_room(name) is not None:
                    game = next((row for row in rooms.watch_list(now)["games"] if row["id"] == name), {})
            log_limited("watch_game_page", id=log_text(name), found=game is not None, limited=not asked)
            return self.reply_html(watch_game_html(name, game, self.server.replays is not None, not asked),
                                   429 if not asked else 200 if game is not None else 404, WATCH_GAME_POLICY)
        if path.path.startswith("/friends/"):
            return self.friends(path.path[len("/friends/"):],
                                urllib.parse.parse_qs(path.query).get("token", [""])[0])
        if path.path == "/v1/queue":
            return self.queue()
        if path.path.startswith("/api/orca/keyframes/"):
            return self.keyframe("get")
        if path.path.startswith("/room/"):
            return self.room(path.path[len("/room/"):],
                             urllib.parse.parse_qs(path.query).get("ticket", [""])[0])
        if path.path.startswith("/watch/"):
            return self.watch(path.path[len("/watch/"):],
                              urllib.parse.parse_qs(path.query).get("ticket", [""])[0])
        if path.path == "/v1/ladder":
            return self.reply({"season": self.server.ladder.season, "players": self.server.ladder.top()})
        if path.path in ("/", "/ladder"):
            players = self.server.ladder.top()
            return self.reply_html(ladder_page(self.server.ladder.season, players, self.server.replays is not None))
        if path.path == "/v1/status":
            with self.server.matchmaker.lock:
                waiting = len(self.server.matchmaker.waiting)
            return self.reply({"waiting": waiting, **({"accounts": 1} if self.server.accounts else {})})
        if path.path.startswith("/v1/social/"):
            # No token is ever read from the address: path.query is not looked at.
            return self.account_call("GET", path.path)
        return self.reply({}, 404)

    def bearer(self):
        """The token of "Authorization: Bearer <token>", or None. Never logged."""
        value = self.headers.get("Authorization", "")
        return value[len("Bearer "):].strip() if value.startswith("Bearer ") else None

    def account_call(self, method, path):
        """/v1/account/... and /v1/social/...: accounts, sessions and the friends list. Errors are
        {"error": text, "code": word}. Nothing of a request's body or headers is logged."""
        accounts, social = self.server.accounts, self.server.social
        if not accounts or not social:
            if method == "POST":
                self.body()
            return self.reply({"error": "Accounts are not available on this server.", "code": "unavailable"}, 503)
        address = replay_address_key(replay_address(self))
        # Review SEC-8: every account limit counts by the caller's address. Behind a proxy that
        # does not write X-Forwarded-For all players are one address. The limits stay on (guessing
        # passwords must stay limited); the log says it once.
        if self.client_address[0] in ("127.0.0.1", "::1") and not self.headers.get("X-Forwarded-For") \
                and not ACCOUNT_LOOPBACK_SAID:
            ACCOUNT_LOOPBACK_SAID.append(True)
            log("account_loopback", why="a loopback address without X-Forwarded-For: behind a proxy that does "
                "not write the header every player counts as ONE address for the sign-in and register limits")
        if path == "/v1/social/live" and method == "GET":
            return social.live(self, address)
        # A POST without a body (sign-out has no field) is an empty one.
        sized = self.headers.get("Content-Length", "0").strip() not in ("", "0")
        body = self.body() if method == "POST" and sized else {}
        if not accounts.limits.take(("calls", address), accounts.limit["calls"]):
            return self.reply(*reversed(account_error(429, "limit", "Too many requests. Wait a minute.")))
        if body is None or not text_sound(body):
            return self.reply(*reversed(account_error(400, "bad-request", "Bad request.")))
        # Review SEC-7: a fault in here is answered and logged by its type only (its text can
        # hold what was sent), not left as a closed connection nobody sees.
        try:
            return self.account_do(method, path, body, address)
        except (OSError, EOFError):
            raise
        except Exception as error:
            log_limited("account_fault", error=type(error).__name__)
            return self.reply({"error": "Server fault.", "code": "fault"}, 500)

    def account_do(self, method, path, body, address):
        accounts, social = self.server.accounts, self.server.social
        token = self.bearer()
        kind, _, action = path[len("/v1/"):].partition("/")
        if kind == "account" and method == "POST":
            if action == "enter":
                status, reply = accounts.enter(body.get("name"), body.get("password"), address)
            elif action == "register":
                status, reply = accounts.register(body.get("name"), body.get("password"), address)
            elif action == "password":
                status, reply = accounts.change_password(token, body.get("old"), body.get("new"), address)
            elif action == "signout":
                status, reply = accounts.signout(token)
            elif action == "avatar":
                status, reply = accounts.set_avatar(token, body.get("avatar"))
            else:
                status, reply = 404, {}
            return self.reply(reply, status)
        player = accounts.player_of(token)
        if kind != "social" or (method, action) not in SOCIAL_CALLS:
            return self.reply({}, 404)
        if player is None:
            return self.reply(*reversed(account_error(401, "signin", ACCOUNT_SIGNIN)))
        if action == "friends":
            status, reply = social.friends(player)
        elif action == "search":
            status, reply = social.search(player, body.get("q"))
        else:
            status, reply = getattr(social, action)(player, body.get("name"))
        return self.reply(reply, status)

    def do_PUT(self):
        if self.replay("PUT"):
            return
        self.keyframe("put")

    def do_DELETE(self):
        self.keyframe("delete")

    def queue(self):
        connection = self.upgrade()
        if not connection:
            return
        matchmaker = self.server.matchmaker
        entry = None
        try:
            while True:
                message = read_frame(self.rfile)
                kind = message.get("t")
                if kind == "ping":
                    connection.send({"t": "pong", "at": message.get("at")})
                elif kind == "queue" and entry is None:
                    name = str(message.get("name", "")).strip()
                    if not text_sound(name):
                        name = ""           # not Unicode text (review SEC-7): "Bad queue request."
                    version = str(message.get("version", ""))
                    max_ping = message.get("max_ping")
                    mode = message.get("mode", "casual")
                    key = str(message.get("key", ""))
                    players = message.get("players", 2)
                    if not isinstance(players, int) or not 2 <= players <= ROOM_SIZE or mode == "ranked":
                        players = 2
                    # Accounts: "token" (an app that is signed in) puts the account's name in place of
                    # the typed one. Without it, a name somebody registered is refused in both queues;
                    # an app from before accounts shows that text as it shows any queue error.
                    accounts, account = self.server.accounts, None
                    if accounts and "token" in message:
                        account = accounts.signed(message.get("token"))
                        if not account:
                            connection.send({"t": "error", "error": ACCOUNT_SIGNIN, "code": "signin"})
                            break
                        name = account[1]
                    # Ranked without "key" (an app that knows accounts): the row is found by the name.
                    keyless = bool(accounts) and "key" not in message
                    if (not NAME_PATTERN.fullmatch(name) or not VERSION_PATTERN.fullmatch(version) or
                            not isinstance(max_ping, int) or not 20 <= max_ping <= 500 or
                            mode not in ("casual", "ranked") or
                            (mode == "ranked" and not account and not keyless and not KEY_PATTERN.fullmatch(key))):
                        connection.send({"t": "error", "error": "Bad queue request."})
                        break
                    if accounts and not account:
                        problem = accounts.guarded(name)
                        if problem:
                            connection.send({"t": "error", "error": problem, "code": "guarded"})
                            break
                    profile = None
                    if mode == "ranked":
                        if account:
                            profile, problem = self.server.ladder.profile(account[0]), None
                        elif keyless:
                            profile, problem = accounts.claim_name(name)
                            name = profile["name"] if profile else name
                        else:
                            profile, problem = self.server.ladder.claim(key, name)
                            # Review C5: a name whose row a guest of a new app made is a guest name:
                            # anyone who types it plays on its row, an app of before with its key too.
                            if problem and accounts and accounts.guest_row(name):
                                profile, problem = accounts.claim_name(name)
                        if problem:
                            connection.send({"t": "error", "error": problem})
                            break
                        if matchmaker.queued_already(profile):
                            connection.send({"t": "error", "error": "You are already searching for a ranked set."})
                            break
                    entry = Waiting(connection, name, version, max_ping, mode, profile, players)
                    queued = {"t": "queued", "player": entry.id, "mode": mode, "players": players}
                    if profile:
                        queued.update(rating=profile["rating"], wins=profile["wins"], losses=profile["losses"])
                    connection.send(queued)
                    matchmaker.join(entry)
                elif kind == "probe-result" and entry is not None:
                    matchmaker.result(entry, message)
                elif kind == "cancel":
                    break
        except (EOFError, OSError, ValueError):
            pass
        finally:
            if entry is not None:
                matchmaker.leave(entry, "closed")
            connection.close()
            self.close_connection = True

    def room(self, room, token):
        rooms = self.server.rooms
        owner = rooms.ticket(token, room)
        if not owner:
            return self.reply({"error": "bad ticket"}, 403)
        player = owner[1]
        with rooms.lock:
            key = (room, player)
            if key not in rooms.members:
                match = rooms.matches.get(room)
                rooms.members[key] = match["slots"].get(player, 1) if match else 1
            if rooms.matches.get(room):
                rooms.matches[room]["joined"] = True    # a player entered: a game may be played here
        connection = self.upgrade()
        if not connection:
            return
        departed = False
        self.replay_site()
        with rooms.lock:
            # A room made while no id was free gets its id here (memory only: see reserve_id).
            rooms.replay_reserve(room, "a player joined a room that held no id")
            returning = (room, player) in rooms.sockets or (room, player) in rooms.away
            old = rooms.sockets.get((room, player))
            if old:
                old.close()
            rooms.away.discard((room, player))
            rooms.sockets[(room, player)] = connection
            rooms.touched[room] = time.monotonic()
            rooms.player_back(room, player)
            rooms.feed_room_changed(room, player)
            connection.send(rooms.roster(room, player))
            for name, other in rooms.others(room, player):
                other.send(rooms.roster(room, name, "back" if returning else "join", player))
        log("room_join", room=room, player=rooms.name(room, player), returning=returning)
        try:
            while True:
                message = read_frame(self.rfile)
                with rooms.lock:
                    rooms.touched[room] = time.monotonic()
                    kind = message.get("t")
                    if kind == "ping":
                        connection.send({"t": "pong", "at": message.get("at")})
                    elif kind == "msg":
                        outgoing = {"t": "msg", "from": player, "d": message.get("d")}
                        target = message.get("to")
                        if target:
                            other = rooms.sockets.get((room, target))
                            if other:
                                other.send(outgoing)
                        else:
                            for _, other in rooms.others(room, player):
                                other.send(outgoing)
                    elif kind == "fd":
                        rooms.feed_block(room, player, message)
                    elif kind == "fs":
                        rooms.feed_status(room, player, message)
                    elif kind in ("begin", "game-start", "game-report", "finish"):
                        rooms.match_command(room, player, message)
                    elif kind in ("local-add", "local-remove"):
                        connection.send({"t": "command-error", "action": kind, "error": "not-doubles"})
                    elif kind == "leave":
                        rooms.members.pop((room, player), None)
                        for name, other in rooms.others(room, player):
                            other.send(rooms.roster(room, name, "leave", player))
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
                    rooms.player_gone(room, player, departed)
                # The feed's sender left or lost its socket: another seat takes over at once (T2).
                rooms.feed_room_changed(room, player)
            connection.close()
            log("room_leave", room=room, player=rooms.name(room, player), departed=departed)
            self.close_connection = True

    def friends(self, room, token):
        """The one socket of a With Friends room's launcher."""
        rooms = self.server.rooms
        with rooms.lock:
            record = rooms.friends.get(room)
            known = bool(record) and secrets.compare_digest(record["token"].encode(), token.encode())
        if not known:
            log_limited("friends_refused", status=403, why="bad token or the room has closed", open=len(rooms.friends))
            return self.reply({"error": "bad token"}, 403)
        connection = self.upgrade()
        if not connection:
            return
        self.replay_site()
        connection = BridgeConnection(self.connection, room)
        try:
            self.connection.settimeout(FRIENDS_IDLE_SECONDS)
            if rooms.friends_attach(room, token, connection):
                while rooms.friends_message(room, connection, read_frame(self.rfile)):
                    pass
        except (EOFError, OSError, ValueError, RecursionError, struct.error):
            pass
        finally:
            rooms.friends_lost(room, connection)
            connection.close()
            self.close_connection = True

    def watch(self, name, token):
        rooms = self.server.rooms
        room = rooms.watch_ticket(token, name)
        if room is None:
            log_limited("watcher_refused", room=log_text(name), status=403, why="bad ticket")
            return self.reply({"error": "bad ticket"}, 403)
        if not self.headers.get("Sec-WebSocket-Key") or self.headers.get("Upgrade", "").lower() != "websocket":
            return self.reply({"error": "websocket only"}, 400)
        watcher = Watcher(self.connection, room, rooms.remove_watcher)
        watcher.address = watch_address(self)
        self.replay_site()
        if not rooms.attach_watcher(room, watcher):
            log_limited("watcher_refused", room=log_text(room), status=403 if watcher.refused == "gone" else 503,
                        why=watcher.refused)
            return (self.reply({"error": WATCH_OVER}, 403) if watcher.refused == "gone" else
                    self.watch_refuse(watcher.refused))
        reason = "socket closed"
        try:
            if not self.upgrade():
                return
            watcher.start()
            while True:
                message = read_frame(self.rfile)
                watcher.heard = time.monotonic()
                kind = message.get("t")
                if kind == "ping":
                    if not watcher.pong(message.get("at")):
                        reason = f"too slow: {watcher.pending_bytes} bytes unsent (pongs)"
                        break
                elif kind == "leave":
                    reason = "left"
                    break
        except (EOFError, OSError, ValueError, struct.error):
            pass
        finally:
            rooms.remove_watcher(room, watcher, reason)
            self.close_connection = True

    def keyframe(self, operation):
        parts = urllib.parse.urlsplit(self.path).path.split("/")
        authorization = self.headers.get("Authorization", "")
        if len(parts) != 6 or not authorization.startswith("Ticket "):
            return self.reply({}, 403)
        if not self.server.rooms.ticket(authorization[len("Ticket "):], parts[4]):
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


class TestClient:
    def __init__(self, site, path):
        address = urllib.parse.urlsplit(site)
        self.sock = socket.create_connection((address.hostname, address.port), timeout=10)
        self.sock.sendall((f"GET {path} HTTP/1.1\r\nHost: {address.netloc}\r\nUpgrade: websocket\r\n"
                           "Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n").encode())
        self.stream = self.sock.makefile("rb")
        status = int(self.stream.readline().split()[1])
        while self.stream.readline().strip():
            pass
        if status != 101:
            raise RuntimeError(f"HTTP {status}")

    def send(self, payload):
        self.sock.sendall(masked_frame(payload))

    def receive(self, kind=None):
        while True:
            message = read_frame(self.stream)
            if kind is None or message.get("t") == kind:
                return message

    def close(self):
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.stream.close()
        self.sock.close()


def run_probe(site, message, player, answer_ping=True):
    host = urllib.parse.urlsplit(site).hostname
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind(("127.0.0.1", 0))
    udp.settimeout(0.2)
    hello = {"kind": "hello", "probe": message["id"], "secret": message["secret"], "player": player, "seq": 1}
    sent = time.monotonic()
    server_ms = None
    for _ in range(10):
        udp.sendto(json.dumps(hello).encode(), (host, message["udp"]))
        try:
            data, _ = udp.recvfrom(2048)
            if json.loads(data).get("kind") == "hello-ack":
                server_ms = int((time.monotonic() - sent) * 1000)
                break
        except socket.timeout:
            pass
    return udp, server_ms


def ranked_game_set_self_test(rooms, enter):
    """Games reported at "GAME!": they stand whoever leaves after it, with or without a leave message
    (P12); a set its games did not decide is still the leaver's loss. Trial sets: no rating moves."""
    global FORFEIT_GRACE
    grace, wait = FORFEIT_GRACE, rooms.leave_wait
    FORFEIT_GRACE = rooms.leave_wait = 0.3

    def played(room, games, alone=(), order=("va", "vb")):
        """A set of these games, each (winner), reported by both; `alone` by vb only."""
        rooms.add_match(room, ("va", "Alice"), ("vb", "Bob"), "ranked", {"va": 1, "vb": 2}, (), {"va": 1000, "vb": 1000})
        seats = {player: enter(room, player) for player in ("va", "vb")}
        seats["va"].receive("join")
        seats["va"].send({"t": "begin", "revision": 1})
        match_id = seats["va"].receive("start")["matchId"]
        seats["vb"].receive("start")
        for number, winner in enumerate((*games, *alone), 1):
            report = {"t": "game-report", "matchId": match_id, "id": f"g{number}", "winner": winner}
            seats["vb"].send(report)
            if number <= len(games):
                seats["va"].send(report)
                for seat in seats.values():
                    assert seat.receive("game-result")["ranking"][0] == winner
        return seats, match_id

    def ended(seats, stays, disposition, winner):
        final = seats[stays].receive("result")
        assert (final["disposition"], final["ranking"][0]) == (disposition, winner), final
        for seat in seats.values():
            seat.close()

    try:
        # The winner of the deciding game goes at its "GAME!": politely, and by vanishing (only the stayer's
        # connection is left to say anything; it never says "finish").
        seats, _ = played("setroom1", ("va", "va"))
        seats["va"].send({"t": "leave"})
        ended(seats, "vb", "games", "va")
        seats, _ = played("setroom2", ("va", "va"))
        seats["va"].close()
        ended(seats, "vb", "games", "va")
        # ... and vanishing before its own report of it got out.
        seats, _ = played("setroom3", ("va",), ("va",))
        time.sleep(0.2)
        seats["va"].close()
        ended(seats, "vb", "games", "va")
        # Won one game and left at its "GAME!": the set is lost, both ways.
        for room, polite in (("setroom4", True), ("setroom5", False)):
            seats, _ = played(room, ("va",))
            if polite:
                seats["va"].send({"t": "leave"})
            else:
                seats["va"].close()
            ended(seats, "vb", "forfeit", "vb")
        # Both go at the deciding "GAME!", with nobody left to hear it.
        seats, match_id = played("setroom6", ("va", "vb", "vb"))
        for seat in seats.values():
            seat.send({"t": "leave"})
        deadline = time.monotonic() + 3
        while not rooms.matches["setroom6"]["set"]["done"] and time.monotonic() < deadline:
            time.sleep(0.02)
        final = rooms.matches["setroom6"]["set"]["receipts"][(match_id, "$final")]
        assert (final["disposition"], final["ranking"][0]) == ("games", "vb"), final
        for seat in seats.values():
            seat.close()
    finally:
        FORFEIT_GRACE, rooms.leave_wait = grace, wait
    print('PASS: ranked games reported at "GAME!" stand when a player leaves or vanishes after it: a decided set '
          "stays decided, an undecided one is the leaver's forfeit")


def ladder_used_self_test():
    """The ladder's "Most Used": sets played by the rooms' own commands, replays uploaded over HTTP. Nothing in it
    waits for a clock: the server's day is `clock`."""
    data = tempfile.TemporaryDirectory()
    clock = {"now": datetime.datetime(2026, 12, 10, 12)}
    keys = {name: hashlib.sha256(name.encode()).hexdigest() for name in ("Ann", "Ben", "Cat", "Dov", "Eve", "Fay")}
    ids, tickets, servers = {}, {}, []
    mario, link, samus, zero, fox = 0x00, 0x02, FIGHTER_SAMUS, FIGHTER_ZERO_SUIT, 0x07
    zelda, sheik, wario, charizard, squirtle, ivysaur = FIGHTER_ZELDA, FIGHTER_SHEIK, 0x17, 0x1D, 0x1F, 0x21

    def start():
        server = Server(("127.0.0.1", self_test_port()), data.name, lambda: clock["now"], sweep_seconds=3600)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        servers.append(server)
        for name, key in keys.items():
            ids[name] = server.ladder.claim(key, name)[0]["id"]
        return server

    def stop():
        server = servers.pop()
        server.shutdown()
        server.server_close()
        server.ladder.db.close()
        server.ladder.accounts.close()
        server.replays.close()

    def rooms():
        return servers[-1].rooms

    def begin(room, names=("Ann", "Ben"), trial=None):
        """A ranked room with its set begun; seat 0 is the first name. Its players' ids are h and j."""
        rooms().add_match(room, ("h", names[0]), ("j", names[1]), "ranked", {"h": ids[names[0]], "j": ids[names[1]]}, (),
                          trial)
        rooms().match_command(room, "h", {"t": "begin"})
        tickets[room] = urllib.parse.quote(rooms().mint(room, "h"))

    def report(room, game, winner, mine, theirs=None, only=None):
        """Both players' reports of a game (`only`: that player's alone): `mine` and `theirs` are their "c"."""
        for player, played in (("h", mine), ("j", mine if theirs is None else theirs)):
            if only in (None, player):
                end = {"draw": True} if winner is None else {"void": True} if winner == "void" else {"winner": winner}
                rooms().match_command(room, player, {
                    "t": "game-report", "matchId": room + "-1", "id": game, **end,
                    **({} if played == "none" else {"detail": {"f": 5000, "st": 1, "c": played, "s": [1, 0], "to": 0}})})

    def finish(room, winner="h", void=False):
        for player in ("h", "j"):
            rooms().match_command(room, player, {"t": "finish", "matchId": room + "-1",
                                                 **({"void": True} if void else {"winner": winner})})
        return rooms().matches[room]["set"]["receipts"][(room + "-1", "$final")]

    def upload(room, game, characters, colours, **more):
        body = zlib.compress(test_replay_file(["nick one", "nick two"], characters, colours=(*colours, 0, 0), **more))
        request = urllib.request.Request(
            f"http://127.0.0.1:{servers[-1].server_port}/api/replays/{room}-1/{game}?ticket={tickets[room]}", body,
            {"Content-Type": REPLAY_CONTENT_TYPE}, method="PUT")
        with urllib.request.urlopen(request, timeout=30) as reply:
            return reply.status

    def rows(room):
        ladder = servers[-1].ladder
        with ladder.lock:
            return ladder.current().execute("SELECT game, player, character, colour, won FROM used_characters WHERE "
                                            "set_id = ? ORDER BY id", (room + "-1",)).fetchall()

    def answer():
        with urllib.request.urlopen(f"http://127.0.0.1:{servers[-1].server_port}/v1/ladder", timeout=30) as reply:
            return {row["name"]: row for row in json.loads(reply.read())["players"]}

    def used(name):
        return [(entry["c"], entry["colour"], entry["games"]) for entry in answer()[name]["most_used"]]

    try:
        start()
        ann, ben, cat, dov, eve, fay = (ids[name] for name in keys)
        # A set of three games: a replay before the set's end, one after it, none at all (NULL, never 0).
        begin("useda")
        report("useda", "g100", "h", [mario, fox])
        assert upload("useda", "g100", [mario, fox], [4, 2]) == 201 and rows("useda") == []
        report("useda", "g200", "j", [mario, fox])
        report("useda", "g300", "h", [link, fox])
        assert finish("useda")["disposition"] == "games"
        assert rows("useda") == [("g100", ann, mario, 4, 1), ("g100", ben, fox, 2, 0), ("g200", ann, mario, None, 0),
                                 ("g200", ben, fox, None, 1), ("g300", ann, link, None, 1), ("g300", ben, fox, None, 0)]
        assert used("Ann") == [(mario, 4, 2), (link, 0, 1)] and used("Ben") == [(fox, 2, 3)]
        assert upload("useda", "g200", [mario, fox], [5, 0]) == 201
        assert [row[3] for row in rows("useda")] == [4, 2, 5, 0, None, None]
        assert upload("useda", "g200", [mario, fox], [1, 1]) == 200     # stored already: nothing changes
        assert [row[3] for row in rows("useda")] == [4, 2, 5, 0, None, None]
        # Colours 4 and 5 once each: the later one; Fox 2 and 0 once each: 0, which is a known colour here.
        assert used("Ann") == [(mario, 5, 2), (link, 0, 1)] and used("Ben") == [(fox, 0, 3)]
        # A first version, then the game's full file: the colour comes once. A replay of other characters than the
        # reported ones gives no colour, of that player only.
        begin("usedb", ("Cat", "Dov"))
        report("usedb", "g1", "h", [wario, link])
        assert upload("usedb", "g1", [wario, mario], [11, 3], early=True, frames=900) == 201
        assert upload("usedb", "g1", [wario, mario], [11, 3], frames=1000) == 201
        report("usedb", "g2", "h", [wario, link])
        finish("usedb")
        assert rows("usedb") == [("g1", cat, wario, 11, 1), ("g1", dov, link, None, 0),
                                 ("g2", cat, wario, None, 1), ("g2", dov, link, None, 0)]
        assert used("Cat") == [(wario, 11, 2)] and used("Dov") == [(link, 0, 2)]
        # The reports differ: Zelda against Sheik is Zelda in colour 0 whatever the replay says; any other
        # difference and every "c" that is no fighter leave out that player's game, not the other's.
        begin("usedc", ("Eve", "Fay"))
        report("usedc", "g1", "h", [zelda, mario], [sheik, mario])
        assert upload("usedc", "g1", [sheik, mario], [3, 1]) == 201
        report("usedc", "g2", "j", [samus, mario], [zero, mario])
        report("usedc", "g3", None, [fox, mario])               # a tie: played to its end, won by nobody
        report("usedc", "g4", "h", [fox, 0x3E], [fox, 0x3E])
        final = finish("usedc")
        assert final["ratings"]["h"]["after"] == 1040
        assert rows("usedc") == [("g1", eve, zelda, 0, 1), ("g1", fay, mario, 1, 0), ("g2", fay, mario, None, 1),
                                 ("g3", eve, fox, None, None), ("g3", fay, mario, None, None), ("g4", eve, fox, None, 1)]
        assert upload("usedc", "g3", [fox, mario], [2, 2]) == 201
        assert used("Eve") == [(fox, 2, 2), (zelda, 0, 1)] and used("Fay") == [(mario, 2, 3)]
        kept = {name: used(name) for name in keys}
        for number, played in enumerate(("none", None, [], [mario], [mario, fox, fox], [-1, -1], [True, False], [1.0, 2.0],
                                         ["0", "1"], [0x12, 0x3D], [None, None], {"0": 0}, "00", [10 ** 40, 255])):
            begin(f"usedbad{number}")
            report(f"usedbad{number}", "g1", "h", played)
            report(f"usedbad{number}", "g2", "h", played)
            assert finish(f"usedbad{number}")["disposition"] == "games"
            fighters = [row[2] for row in rows(f"usedbad{number}")]
            assert all(used_fighter(value) is not None for value in fighters) and (
                len(fighters) == 0 or played == [0x12, 0x3D]), (played, fighters)
        # Not counted: a void set, a trial set, a void game, a set both left, a game without a reported end.
        begin("usedvoid")
        report("usedvoid", "g1", "h", [link, link])
        assert upload("usedvoid", "g1", [link, link], [1, 1]) == 201 and finish("usedvoid", void=True)["void"]
        begin("usedtrial", trial={"h": 1000, "j": 1000})
        report("usedtrial", "g1", "h", [link, link])
        report("usedtrial", "g2", "h", [link, link])
        assert finish("usedtrial")["ratings"]["h"] == {"before": 1000, "after": 1000}
        begin("usedleft")
        report("usedleft", "g1", "h", [link, link])
        rooms().forfeit("usedleft", "h", "away")
        assert rooms().matches["usedleft"]["set"]["receipts"][("usedleft-1", "$final")]["disposition"] == "abandoned"
        for room in ("usedvoid", "usedtrial", "usedleft"):
            assert rows(room) == [], room
        assert {name: used(name) for name in keys} == kept
        # A forfeit: the finished game counts, the void one and the one that was cut short do not. The last game of
        # a set that only the player who stayed could report counts.
        begin("usedforfeit", ("Cat", "Dov"))
        report("usedforfeit", "g1", "h", [samus, fox])
        report("usedforfeit", "g2", "void", "none")
        report("usedforfeit", "g3", "h", [samus, fox], only="h")
        rooms().match_command("usedforfeit", "j", {"t": "game-report", "matchId": "usedforfeit-1", "id": "g3", "winner": "j"})
        assert upload("usedforfeit", "g4", [samus, fox], [1, 1], unfinished=True, frames=900) == 201
        rooms().sockets[("usedforfeit", "j")] = type("Sock", (), {"send": staticmethod(lambda payload: True)})
        rooms().forfeit("usedforfeit", "h", "away")
        assert rooms().matches["usedforfeit"]["set"]["receipts"][("usedforfeit-1", "$final")]["disposition"] == "forfeit"
        assert rows("usedforfeit") == [("g1", cat, samus, None, 1), ("g1", dov, fox, None, 0)]
        begin("usedalone", ("Cat", "Dov"))
        report("usedalone", "g1", "j", [samus, fox])
        report("usedalone", "g2", "j", [zero, fox], only="j")
        rooms().sockets[("usedalone", "j")] = rooms().sockets[("usedforfeit", "j")]
        rooms().forfeit("usedalone", "h", "away")
        assert rows("usedalone") == [("g1", cat, samus, None, 0), ("g1", dov, fox, None, 1),
                                     ("g2", cat, zero, None, 0), ("g2", dov, fox, None, 1)]
        # What only the player who left reported does not count, nor does it push out the games both reported.
        sock = rooms().sockets[("usedforfeit", "j")]
        for room, why in (("usedleaver1", ("away",)), ("usedleaver2", ("left", "left-waited"))):
            begin(room, ("Cat", "Dov"))
            report(room, "g1", "j", [samus, fox])
            report(room, "g2", "h", [link, link], only="h")
            rooms().sockets[(room, "j")] = sock
            for step in why:
                rooms().forfeit(room, "h", step)
            assert rooms().matches[room]["set"]["receipts"][(room + "-1", "$final")]["disposition"] == "forfeit"
            assert rows(room) == [("g1", cat, samus, None, 0), ("g1", dov, fox, None, 1)], room
        begin("usedlone", ("Cat", "Dov"))
        for game in ("g1", "g2"):
            report("usedlone", game, "h", [link, link], only="h")
        for game in ("g3", "g4"):
            report("usedlone", game, "j", [samus, fox])
        assert finish("usedlone", "j")["disposition"] == "games"
        assert rows("usedlone") == [("g3", cat, samus, None, 0), ("g3", dov, fox, None, 1),
                                    ("g4", cat, samus, None, 0), ("g4", dov, fox, None, 1)]
        # The set decided by the word of the player who stayed: that player's reports count, the leaver's do not.
        for room, way in (("usedclaim1", "away"), ("usedclaim2", "timeout"), ("usedclaim3", "left")):
            begin(room, ("Cat", "Dov"))
            report(room, "g1", "h", [link, link], only="h")
            report(room, "g2", "j", [samus, fox], only="j")
            rooms().sockets[(room, "j")] = sock
            if way == "left":
                rooms().forfeit(room, "h", "left")
            rooms().match_command(room, "j", {"t": "finish", "matchId": room + "-1", "winner": "j"})
            if way == "away":
                rooms().forfeit(room, "h", "away")
            elif way == "timeout":
                rooms().finish_timeout(room, room + "-1")
            assert rooms().matches[room]["set"]["receipts"][(room + "-1", "$final")]["disposition"] == "games"
            assert rows(room) == [("g2", cat, samus, None, 0), ("g2", dov, fox, None, 1)], room
        # The replay's fighter at the start, the report's at the end: the costume number carries over between two
        # forms of one player, both ways; the trainer's Pokemon are one entry; Zelda and Sheik are two.
        begin("usedform", ("Cat", "Dov"))
        report("usedform", "g1", "h", [zero, sheik])
        assert upload("usedform", "g1", [samus, zelda], [5, 4]) == 201
        report("usedform", "g2", "j", [samus, zelda])
        report("usedform", "g3", "h", [charizard, ivysaur])
        finish("usedform")
        assert upload("usedform", "g2", [zero, sheik], [3, 2]) == 201
        assert upload("usedform", "g3", [squirtle, charizard], [2, 1]) == 201
        assert [row[2:4] for row in rows("usedform")] == [(zero, 5), (sheik, 4), (samus, 3), (zelda, 2), (charizard, 2),
                                                          (ivysaur, 1)]
        assert [used_colour_carries(*pair) for pair in ((samus, zelda), (mario, link), (squirtle, mario), (0x0C, 0x2C))] == [
            False, False, False, True]
        # Ties: most games, then the one played last; the colour most used of the known ones, then the last; three
        # are shown and all are kept.
        assert used_top([(link, None, 2, 9), (link, 3, 1, 4), (link, 5, 1, 7), (fox, 1, 4, 8), (mario, None, 1, 30),
                         (wario, 6, 1, 31), (samus, 0, 9, 3)]) == [
            {"c": samus, "colour": 0, "games": 9}, {"c": link, "colour": 5, "games": 4}, {"c": fox, "colour": 1, "games": 4}]
        assert used_top([(squirtle, 2, 1, 1), (charizard, 3, 1, 2), (ivysaur, 2, 1, 3), (mario, 1, 2, 9)]) == [
            {"c": ivysaur, "colour": 2, "games": 3}, {"c": mario, "colour": 1, "games": 2}] and used_top([]) == []
        assert len(used("Cat")) == 3 and len({row[2] for room in ("usedb", "usedforfeit", "usedalone", "usedform")
                                              for row in rows(room) if row[1] == cat}) == 4
        # A restart between, both orders. The rooms are gone then: they are made again under their codes.
        begin("usedr1", ("Eve", "Fay"))
        assert upload("usedr1", "g1", [link, link], [3, 4]) == 201
        begin("usedr2", ("Eve", "Fay"))
        report("usedr2", "g1", "h", [link, link])
        report("usedr2", "g2", "h", [link, link])
        finish("usedr2")
        shown = answer()
        stop()
        start()
        assert answer() == shown
        begin("usedr1", ("Eve", "Fay"))
        report("usedr1", "g1", "h", [link, link])
        finish("usedr1")
        begin("usedr2", ("Eve", "Fay"))
        assert upload("usedr2", "g2", [link, link], [5, 5]) == 201
        assert [row[3] for row in rows("usedr1")] == [3, 4] and [row[3] for row in rows("usedr2")] == [None, None, 5, 5]
        # A player who renames keeps them; the old name is in no answer. What every app reads is there as before.
        renamed = servers[-1].ladder.claim(keys["Ann"], "Annabel")[0]
        now = answer()
        assert renamed["id"] == ann and "Ann" not in now and now["Annabel"]["most_used"] == shown["Ann"]["most_used"]
        for row in now.values():
            assert sorted(row) == ["avatar", "elo", "glicko", "gxe", "losses", "most_used", "name", "rank", "rating", "wins"]
            assert all(sorted(entry) == ["c", "colour", "games"] and all(type(value) is int for value in entry.values())
                       for entry in row["most_used"])
        with urllib.request.urlopen(f"http://127.0.0.1:{servers[-1].server_port}/ladder", timeout=30) as reply:
            page = reply.read().decode()
        assert '<td class="name">Annabel</td><td class="used">Mario, Link</td>' in page and "<img" not in page
        servers[-1].ladder.claim(keys["Ann"], "Ann")
        # A fault in the tables: the set, its ratings, the upload and the ladder are as without them.
        ladder = servers[-1].ladder

        def ratings():
            return [(row["name"], row["rating"], row["wins"], row["losses"]) for row in answer().values()]

        before = ratings()
        with ladder.lock:
            sets = ladder.db.execute("SELECT COUNT(*) FROM sets").fetchone()[0]
            ladder.db.execute("ALTER TABLE used_characters RENAME TO used_kept")
            ladder.db.commit()
        begin("usedfault", ("Cat", "Dov"))
        report("usedfault", "g1", "h", [fox, fox])
        assert upload("usedfault", "g1", [fox, fox], [1, 1]) == 201
        report("usedfault", "g2", "h", [fox, fox])
        final = finish("usedfault")
        assert final["disposition"] == "games" and final["ratings"]["h"]["after"] > final["ratings"]["h"]["before"]
        after = answer()
        assert ladder.db.execute("SELECT COUNT(*) FROM sets").fetchone()[0] == sets + 1 and ratings() != before
        assert after["Cat"]["rating"] == final["ratings"]["h"]["after"] and all(not r["most_used"] for r in after.values())
        real, ladder.record_used = ladder.record_used, None         # not even callable
        begin("usedfault2", ("Cat", "Dov"))
        assert finish("usedfault2")["disposition"] == "games"
        ladder.record_used = real
        # A file of the server before this table: opened, the tables made, no row of it changed.
        with ladder.lock:
            ladder.db.execute("DROP TABLE used_colours")
            ladder.db.commit()
            old = {table: ladder.db.execute(f"SELECT * FROM {table}").fetchall() for table in ("sets", "former_names")}
        stop()
        start()
        ladder = servers[-1].ladder
        assert all(ladder.db.execute(f"SELECT * FROM {table}").fetchall() == old[table] for table in old)
        assert all(row["most_used"] == [] for row in answer().values())
        with ladder.lock:
            ladder.db.execute("DROP TABLE used_characters")
            ladder.db.execute("ALTER TABLE used_kept RENAME TO used_characters")
            ladder.db.commit()
        assert used("Eve") and used("Ann")
        # A new season starts empty. A set whose games, replays and end lie on both sides of the change: its rows
        # are in the season that counted it, and the colours find them for a day.
        clock["now"] = datetime.datetime(2027, 2, 28, 23, 50)
        begin("useds1", ("Eve", "Fay"))
        report("useds1", "g1", "h", [mario, link])
        assert upload("useds1", "g1", [mario, link], [1, 2]) == 201
        begin("useds2", ("Eve", "Fay"))
        report("useds2", "g1", "h", [mario, link])
        report("useds2", "g2", "h", [mario, link])
        finish("useds2")
        clock["now"] = datetime.datetime(2027, 3, 1, 0, 10)
        assert answer() == {} and ladder.season == "spring-2027"
        assert upload("useds2", "g1", [mario, link], [4, 5]) == 201
        assert rows("useds2") == []
        finish("useds1")
        assert rows("useds1") == [("g1", eve, mario, 1, 1), ("g1", fay, link, 2, 0)]
        assert used("Eve") == [(mario, 1, 1)] and used("Fay") == [(link, 2, 1)]
        winter = sqlite3.connect(os.path.join(data.name, "subspace-ladder-winter-2026.db"))
        try:
            assert winter.execute("SELECT game, colour FROM used_characters WHERE set_id = 'useds2-1' ORDER BY id"
                                  ).fetchall() == [("g1", 4), ("g1", 5), ("g2", None), ("g2", None)]
            assert winter.execute("SELECT COUNT(*) FROM used_characters WHERE set_id = 'useda-1'").fetchone() == (6,)
        finally:
            winter.close()
        # Colours whose set never ended are dropped after USED_WAIT.
        begin("usedlost", ("Eve", "Fay"))
        assert upload("usedlost", "g1", [mario, link], [1, 1]) == 201
        waiting = "SELECT set_id FROM used_colours"
        assert ladder.db.execute(waiting).fetchall() == [("usedlost-1",)] * 2
        clock["now"] += USED_WAIT + datetime.timedelta(hours=1)
        begin("usedlater", ("Eve", "Fay"))
        finish("usedlater")
        assert ladder.db.execute(waiting).fetchall() == []
    finally:
        while servers:
            stop()
        data.cleanup()
    print('PASS: ladder "Most Used": a row a player a counted game (agreeing and differing reports, Zelda or Sheik, ties, '
          "void, trial, left and forfeited sets), the replay's colour before, after and never, across a restart and a "
          "season's change, transformations, the top three and their colour, a rename, a fault in the tables changes no "
          "set and no rating, a file of before opens")


def ranked_self_test(server, site):
    key_a, key_b, key_c = "a" * 64, "b" * 64, "c" * 64

    def queue(name, mode, key=None):
        client = TestClient(site, "/v1/queue")
        message = {"t": "queue", "name": name, "version": "Subspace-1.0.7", "max_ping": 120, "mode": mode}
        if key:
            message["key"] = key
        client.send(message)
        return client

    def ticket(room, player):
        request = urllib.request.Request(site + "/api/multiplayer/ticket", json.dumps(
            {"room": room, "player_id": player}).encode(), {"Content-Type": "application/json"})
        with urllib.request.urlopen(request, timeout=3) as response:
            return json.load(response)["ticket"]

    def enter(room, player):
        client = TestClient(site, f"/room/{room}?ticket={urllib.parse.quote(ticket(room, player))}")
        assert client.receive("welcome")["room"]["queue"] == "ranked"
        return client

    alice = queue("Alice", "ranked", key_a)
    queued = alice.receive("queued")
    assert queued["mode"] == "ranked" and queued["rating"] == 1000
    thief = queue("ALICE", "ranked", key_c)
    assert "registered" in thief.receive("error")["error"]
    twin = queue("Alice", "ranked", key_a)
    assert "already" in twin.receive("error")["error"]
    casual = queue("Cas", "casual")
    casual.receive("queued")
    bob = queue("Bob", "ranked", key_b)
    bob.receive("queued")
    probes = {"Alice": alice.receive("probe"), "Bob": bob.receive("probe")}
    assert probes["Alice"]["id"] == probes["Bob"]["id"]
    alice.send({"t": "probe-result", "id": probes["Alice"]["id"], "ping": 5, "server": 1})
    bob.send({"t": "probe-result", "id": probes["Bob"]["id"], "ping": 6, "server": 1})
    found = {"Alice": alice.receive("match"), "Bob": bob.receive("match")}
    assert found["Alice"]["mode"] == "ranked" and found["Bob"]["opponent_rating"] == 1000
    room = found["Alice"]["room"]
    a_id, b_id = found["Alice"]["player"], found["Bob"]["player"]
    host = enter(room, a_id)
    joiner = enter(room, b_id)
    host.receive("join")
    host.send({"t": "begin", "revision": 1})
    start = host.receive("start")
    assert joiner.receive("start")["matchId"] == start["matchId"]
    match_id = start["matchId"]
    for game, winner in (("g1", a_id), ("g2", b_id), ("g3", a_id)):
        host.send({"t": "game-report", "matchId": match_id, "id": game, "winner": winner, "detail": {}})
        joiner.send({"t": "game-report", "matchId": match_id, "id": game, "winner": winner, "detail": {}})
        verdict = host.receive("game-result")
        assert verdict["id"] == game and verdict["ranking"][0] == winner
        assert joiner.receive("game-result")["id"] == game
    host.send({"t": "game-report", "matchId": match_id, "id": "g9", "winner": a_id})
    joiner.send({"t": "game-report", "matchId": match_id, "id": "g9", "winner": b_id})
    assert host.receive("game-result")["void"] and joiner.receive("game-result")["void"]
    host.send({"t": "finish", "matchId": match_id, "winner": a_id})
    joiner.send({"t": "finish", "matchId": match_id, "winner": a_id})
    final = host.receive("result")
    assert final["ranking"] == [a_id, b_id] and final["disposition"] == "games"
    assert final["ratings"][a_id] == {"before": 1000, "after": 1040}
    assert final["ratings"][b_id] == {"before": 1000, "after": 1000}
    assert joiner.receive("result")["ratings"] == final["ratings"]
    assert host.receive("set-over")["ms"] == SET_OVER_MS and joiner.receive("set-over")
    joiner.send({"t": "finish", "matchId": match_id, "winner": a_id})
    assert joiner.receive("result")["ratings"] == final["ratings"]
    host.send({"t": "begin", "revision": 1})
    assert host.receive("command-error")["action"] == "begin"
    for client in (alice, bob, thief, twin, casual, host, joiner):
        client.close()

    rooms = server.rooms
    profiles = {name: server.ladder.claim(key, name)[0] for name, key in (("Alice", key_a), ("Bob", key_b))}
    rooms.add_match("forfeitroom", ("pa", "Alice"), ("pb", "Bob"), "ranked",
                    {"pa": profiles["Alice"]["id"], "pb": profiles["Bob"]["id"]})
    first, second = enter("forfeitroom", "pa"), enter("forfeitroom", "pb")
    first.receive("join")
    first.send({"t": "begin", "revision": 1})
    match_id = first.receive("start")["matchId"]
    second.receive("start")
    rooms.leave_wait = 0.3
    first.send({"t": "leave"})
    final = second.receive("result")
    assert final["disposition"] == "forfeit" and final["ranking"] == ["pb", "pa"]
    assert final["ratings"]["pb"] == {"before": 1000, "after": 1044}
    assert final["ratings"]["pa"] == {"before": 1040, "after": 1023}
    assert second.receive("set-over")
    first.close()
    second.close()
    rooms.add_match("trialroom", ("ta", "Alice"), ("tb", "Bob"), "ranked",
                    {"ta": profiles["Alice"]["id"], "tb": profiles["Bob"]["id"]}, (), {"ta": 1023, "tb": 1044})
    first, second = enter("trialroom", "ta"), enter("trialroom", "tb")
    first.receive("join")
    first.send({"t": "begin", "revision": 1})
    first.receive("start")
    second.receive("start")
    first.send({"t": "leave"})
    final = second.receive("result")
    assert final["disposition"] == "forfeit" and final["ranking"] == ["tb", "ta"]
    assert final["ratings"] == {"tb": {"before": 1044, "after": 1044}, "ta": {"before": 1023, "after": 1023}}
    assert second.receive("set-over")
    first.close()
    second.close()
    assert RELEASE_PATTERN.fullmatch("Subspace-1.0.9") and RELEASE_PATTERN.fullmatch("Subspace-1.0.9-3")
    assert not RELEASE_PATTERN.fullmatch("Subspace-1.0.9-dirty")
    assert not RELEASE_PATTERN.fullmatch("Subspace-1.0.9-3-dirty")
    ladder = json.load(urllib.request.urlopen(site + "/v1/ladder", timeout=3))["players"]
    assert [p["name"] for p in ladder] == ["Bob", "Alice"] and ladder[0]["wins"] == 1
    assert all(p["glicko"] == {"r": 1500, "rd": 117} and p["gxe"] == 50.0 for p in ladder)
    assert all(p["avatar"] == 0 for p in ladder)
    page = urllib.request.urlopen(site + "/ladder", timeout=3).read().decode()
    assert "Glicko-1" in page and "1500 &plusmn; 117" in page and "50.0%" in page and 'href="/spectate"' in page
    page = urllib.request.urlopen(site + "/spectate", timeout=3).read().decode()
    assert "<h1>Spectate</h1>" in page and 'http-equiv="refresh" content="15"' in page and "<script" not in page
    game = {"id": "watchid234", "mode": "ranked", "tournament": False, "players": ["<b>Al</b>", "Bo"], "state": "live",
            "game": 2, "seconds": 65, "watchers": 3, "compat": 3, "disputed": False}
    page = watch_page_html({"games": [game, {**game, "state": "between", "tournament": True, "disputed": True}],
                            "full": True, "more": True}, True)
    assert "&lt;b&gt;Al&lt;/b&gt; vs Bo" in page and "<b>" not in page and "Game 2, 1:05" in page and "Ranked<" in page
    assert "Between games &middot; Disputed" in page and "Tournament" in page and 'id="full"' in page
    assert "3 watching" in page and "More games" in page and 'href="/replays"' in page
    assert page.count('href="/live/watchid234"') == 2 and "subspace://" not in page
    page = watch_game_html("watchid234", game, True)
    assert 'href="subspace://watch/watchid234"' in page and "<h1>&lt;b&gt;Al&lt;/b&gt; vs Bo</h1>" in page
    assert "<b>" not in page and "Ranked &middot; Game 2, 1:05 &middot; 3 watching" in page
    assert page.count("<script>") == 1 and "<script>" + WATCH_GAME_SCRIPT + "</script>" in page
    assert 'og:title" content="&lt;b&gt;Al&lt;/b&gt; vs Bo"' in page and 'http-equiv="refresh"' not in page
    for part in ("open", "computer", "phone", "system"):
        assert page.count(f'id="{part}"') == 1 and f'getElementById("{part}")' in WATCH_GAME_SCRIPT, part
    assert '<p class="note" id="phone" hidden>' in page and '>Windows, Mac or Linux</span>' in page
    page = watch_game_html("watchid234", {}, False)
    assert 'href="subspace://watch/watchid234"' in page and "<h1>A match</h1>" in page and 'id="status"' not in page
    page = watch_game_html("watchid234", None, True)
    assert "subspace://" not in page and 'id="over"' in page and 'href="/replays"' in page and "<script" not in page
    page = watch_game_html("watchid234", None, False, True)
    assert "subspace://" not in page and "<script" not in page and 'http-equiv="refresh" content="60"' in page
    for wrong, status in (("nosuchgame", 404), ("bad%20id", 404), ("x" * 40, 404)):
        try:
            urllib.request.urlopen(site + "/live/" + wrong, timeout=3)
            assert False, wrong
        except urllib.error.HTTPError as error:
            assert error.code == status and b'id="over"' in error.read(), wrong
            assert error.headers["Content-Security-Policy"] == WATCH_GAME_POLICY
    for wrong in ("", "nosuchgame", "bad%20id"):
        try:
            urllib.request.urlopen(site + "/v1/live?replay=" + wrong, timeout=3)
            assert False, wrong
        except urllib.error.HTTPError as error:
            assert error.code == 404 and b"watchid" not in error.read(), wrong
    assert "Nobody is playing" in watch_page_html({"games": [], "full": False}, False)
    assert "Too many requests" in watch_page_html(None, False)
    clock = server.ladder.clock
    server.ladder.clock = lambda: clock() + datetime.timedelta(days=30)
    later = server.ladder.top()
    assert later[0]["glicko"]["r"] == 1500 and later[0]["glicko"]["rd"] > 117
    server.ladder.clock = clock
    ladder = server.ladder
    assert [ladder.decay_points(r, n) for r, n in ((1450, 0), (1450, 1), (1450, 2), (1250, 0), (1299, 1), (1210, 0))] == [5, 1, 0, 1, 0, 0]
    with ladder.lock:
        ladder.db.execute("UPDATE ratings SET rating = 1450 WHERE name = 'Alice'")
        ladder.db.execute("UPDATE ratings SET rating = 1450 WHERE name = 'Bob'")
        ladder.db.execute("UPDATE sets SET at = '2026-12-01 12:00:00'")
        ladder.db.commit()
    changed = dict((ladder.profile(p)["name"], (b, a)) for p, b, a in ladder.decay_day(datetime.date(2026, 12, 2)))
    assert changed == {}
    changed = dict((ladder.profile(p)["name"], (b, a)) for p, b, a in ladder.decay_day(datetime.date(2026, 12, 3)))
    assert changed == {"Alice": (1450, 1445), "Bob": (1450, 1445)}
    ladder.decay_due(datetime.datetime(2026, 12, 5, 10))
    assert round(ladder.profile(1)["exact"]) == 1437
    assert os.path.exists(os.path.join(ladder.folder, "subspace-ladder-winter-2026.db"))
    clock = server.ladder.clock
    server.ladder.clock = lambda: datetime.datetime(2027, 3, 1, 0, 5)
    fresh = ladder.claim(key_a, "Alice")[0]
    assert ladder.season == "spring-2027" and fresh["rating"] == 1000 and fresh["wins"] == 0
    assert "registered" in ladder.claim(key_c, "alice")[1]
    assert os.path.exists(os.path.join(ladder.folder, "subspace-ladder-spring-2027.db"))
    assert ladder.top() == []
    server.ladder.clock = clock
    assert ladder.claim(key_a, "Alice")[0]["rating"] == 1437
    near = Waiting(None, "N", "v", 120, "ranked", {"id": 10, "exact": 1000.0})
    far = Waiting(None, "F", "v", 120, "ranked", {"id": 11, "exact": 1300.0})
    assert not server.matchmaker.suits(near, far)
    near.since -= 25
    assert server.matchmaker.suits(near, far)
    assert not server.matchmaker.suits(near, Waiting(None, "S", "v", 120, "ranked", {"id": 10, "exact": 1000.0}))
    assert not server.matchmaker.suits(near, Waiting(None, "C", "v", 120))
    def record(key):
        request = urllib.request.Request(site + "/v1/profile", data=json.dumps({"key": key}).encode(),
                                         headers={"Content-Type": "application/json"})
        return json.load(urllib.request.urlopen(request, timeout=3))
    alice = ladder.profile(1)
    assert record(key_a) == {"rating": alice["rating"], "wins": alice["wins"], "losses": alice["losses"]}
    assert record("d" * 64) == {"rating": 1000, "wins": 0, "losses": 0}
    rooms.add_match("leaveroom", ("la", "Alice"), ("lb", "Bob"), "ranked", {"la": 1, "lb": 2})
    first, second = enter("leaveroom", "la"), enter("leaveroom", "lb")
    first.receive("join")
    first.send({"t": "begin", "revision": 1})
    leave_id = first.receive("start")["matchId"]
    second.receive("start")
    rooms.leave_wait = 5
    first.send({"t": "leave"})
    time.sleep(0.3)
    second.send({"t": "finish", "matchId": leave_id, "winner": "la"})
    final = second.receive("result")
    assert final["disposition"] == "games" and final["ranking"] == ["la", "lb"]
    first.close()
    second.close()
    rooms.add_match("leaveroom2", ("ma", "Alice"), ("mb", "Bob"), "ranked", {"ma": 1, "mb": 2})
    first, second = enter("leaveroom2", "ma"), enter("leaveroom2", "mb")
    first.receive("join")
    first.send({"t": "begin", "revision": 1})
    leave_id = first.receive("start")["matchId"]
    second.receive("start")
    for game in ("g1", "g2"):
        first.send({"t": "game-report", "matchId": leave_id, "id": game, "winner": "ma"})
        if game == "g1":
            second.send({"t": "game-report", "matchId": leave_id, "id": game, "winner": "ma"})
            assert second.receive("game-result")["ranking"] == ["ma", "mb"]
    second.send({"t": "game-report", "matchId": leave_id, "id": "g2", "winner": "ma"})
    second.receive("game-result")
    first.send({"t": "leave"})
    final = second.receive("result")
    assert final["disposition"] == "games" and final["ranking"] == ["ma", "mb"]
    rooms.add_match("leaveroom3", ("na", "Alice"), ("nb", "Bob"), "ranked", {"na": 1, "nb": 2})
    third, fourth = enter("leaveroom3", "na"), enter("leaveroom3", "nb")
    third.receive("join")
    third.send({"t": "begin", "revision": 1})
    leave_id = third.receive("start")["matchId"]
    fourth.receive("start")
    third.send({"t": "game-report", "matchId": leave_id, "id": "g1", "winner": "na"})
    fourth.send({"t": "game-report", "matchId": leave_id, "id": "g1", "winner": "na"})
    fourth.receive("game-result")
    third.send({"t": "leave"})
    time.sleep(0.2)
    fourth.send({"t": "game-report", "matchId": leave_id, "id": "g2", "winner": "na"})
    final = fourth.receive("result")
    assert final["disposition"] == "games" and final["ranking"] == ["na", "nb"]
    ranked_game_set_self_test(rooms, enter)
    rooms.add_match("bothroom", ("oa", "Alice"), ("ob", "Bob"), "ranked", {"oa": 1, "ob": 2})
    fifth, sixth = enter("bothroom", "oa"), enter("bothroom", "ob")
    fifth.receive("join")
    fifth.send({"t": "begin", "revision": 1})
    both_id = fifth.receive("start")["matchId"]
    sixth.receive("start")
    for game in ("g1", "g2"):
        fifth.send({"t": "game-report", "matchId": both_id, "id": game, "winner": "oa" if game == "g1" else "ob"})
        sixth.send({"t": "game-report", "matchId": both_id, "id": game, "winner": "oa" if game == "g1" else "ob"})
        fifth.receive("game-result")
    rooms.leave_wait = 5
    sets_before = ladder.db.execute("SELECT COUNT(*) FROM sets").fetchone()[0]
    fifth.send({"t": "leave"})
    time.sleep(0.2)
    sixth.send({"t": "leave"})
    time.sleep(0.3)
    with rooms.lock:
        done = rooms.matches["bothroom"]["set"]
        assert done["done"] and done["receipts"][(both_id, "$final")]["disposition"] == "abandoned"
        assert done["receipts"][(both_id, "$final")]["void"]
    row = ladder.db.execute("SELECT disposition, winner_after FROM sets ORDER BY rowid DESC LIMIT 1").fetchone()
    assert ladder.db.execute("SELECT COUNT(*) FROM sets").fetchone()[0] == sets_before + 1
    assert row[0] == "abandoned" and row[1] is None
    rooms.leave_wait = 0.3
    for client in (first, second, third, fourth, fifth, sixth):
        client.close()
    ladder.claim(key_a, "hinkpink")
    ladder.claim(key_a, "HinkPink")
    ladder.claim(key_a, "en <cage>")
    ladder.claim(key_a, "en <cage>")
    entry = [p for p in ladder.top() if p["name"] == "en <cage>"][0]
    # The old names are kept in the table and are shown to nobody.
    assert "formerly" not in entry and entry["most_used"] == []
    assert ladder.db.execute("SELECT name FROM former_names WHERE player = 1 ORDER BY id").fetchall() == [
        ("Alice",), ("HinkPink",)]
    page = urllib.request.urlopen(site + "/ladder", timeout=3).read().decode()
    assert '<td class="name">en &lt;cage&gt;</td><td class="used"></td>' in page and "ormerly" not in page
    assert "HinkPink" not in page and page.index("<th>Name</th><th>Most Used</th><th>Elo</th>")


# The feed's black-box tests (spectator-slice-plan.txt 5.2, B1 to B28, and spectator-slice-plan-2.txt 3, P1 to P28): sockets and HTTP only, so the
# same code tests this server in its own self-test, Tools/orca/doubles-rooms.py in its self-test, and
# both as child processes from test/phase0/replay-library-test.py.
FEED_TEST_TIMES = ("tick=0.1,quiet=1.5,quiet_legacy=3,pick=0.4,pick_most=1.2,hello_wait=0.4,stall=1,rest_wait=2.6,"
                   "lone_wait=1.8,struggle_gap=1.5,end_hold=0.6,away=3,standby_fresh=1,end_wait=1,linger=2,gone=4,"
                   "order_again=0.3,cap=60000,proofs=4")
FEED_TEST_RECORD = 5     # bytes of one test record


class FeedTestSocket:
    """A WebSocket client that can wait a bounded time for a message and keeps all it received."""

    def __init__(self, port, path, address=None):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.sock.sendall((f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\n"
                           "Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n" +
                           (f"X-Forwarded-For: {address}\r\n" if address else "") +
                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n").encode())
        self.buffer = b""
        self.log = []
        self.closed = False
        while b"\r\n\r\n" not in self.buffer:
            data = self.sock.recv(65536)
            if not data:
                break
            self.buffer += data
        head, _, self.buffer = self.buffer.partition(b"\r\n\r\n")
        self.status = int(head.split()[1]) if head.split()[1:] else 0
        if self.status != 101:
            self.sock.close()
            raise RuntimeError(f"HTTP {self.status}")

    def parse(self):
        """One whole frame off the buffer: a message, False for a frame that is none, None when
        no whole frame is there."""
        data = self.buffer
        if len(data) < 2:
            return None
        size, at = data[1] & 127, 2
        if size == 126:
            if len(data) < 4:
                return None
            size, at = struct.unpack("!H", data[2:4])[0], 4
        elif size == 127:
            if len(data) < 10:
                return None
            size, at = struct.unpack("!Q", data[2:10])[0], 10
        if len(data) < at + size:
            return None
        body, self.buffer = data[at:at + size], data[at + size:]
        if data[0] & 15 == 8:
            self.closed = True
            raise EOFError
        if data[0] & 15 != 1:
            return False
        message = json.loads(body)
        if not isinstance(message, dict):
            return False
        self.log.append(message)
        return message

    def read(self, timeout=3.0):
        """The next message, or None when none came in time. EOFError when the socket closed."""
        deadline = time.monotonic() + timeout
        while True:
            message = self.parse()
            if message:
                return message
            if message is False:
                continue
            if self.closed:
                raise EOFError
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            self.sock.settimeout(max(remaining, 0.005))
            try:
                data = self.sock.recv(65536)
            except socket.timeout:
                return None
            except OSError:
                data = b""
            if not data:
                self.closed = True
                raise EOFError
            self.buffer += data

    def take(self, kind, timeout=3.0, where=None):
        """The next message of this kind (others are read past), or None."""
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            try:
                message = self.read(remaining)
            except EOFError:
                return None
            if message and message.get("t") == kind and (where is None or where(message)):
                return message

    def gather(self, seconds):
        """Everything that comes in this time."""
        found = []
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            try:
                message = self.read(deadline - time.monotonic())
            except EOFError:
                break
            if message:
                found.append(message)
        return found

    def until(self, done, timeout=3.0):
        """Reads until done(self.log) is true. False when the time or the socket ended first."""
        deadline = time.monotonic() + timeout
        while not done(self.log):
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return False
            try:
                self.read(remaining)
            except EOFError:
                return bool(done(self.log))
        return True

    def send(self, payload):
        try:
            self.sock.sendall(masked_frame(payload))
        except OSError:
            pass

    def close(self, leave=False):
        if leave and not self.closed:
            self.send({"t": "leave"})
            time.sleep(0.05)
        self.closed = True
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()


class FeedTestSeat(FeedTestSocket):
    """A player's room socket."""

    def __init__(self, port, path, tag=None):
        super().__init__(port, path)
        self.u = tag or secrets.token_hex(4)
        self.welcome = self.take("welcome", 5)

    def hello(self, feed="on", **more):
        self.send({"t": "fs", "hello": 1, "u": self.u, "feed": feed, **more})

    def fd(self, block, n=None, key=None):
        message = {"t": "fd", "b": base64.b64encode(block).decode()}
        if n is not None:
            message.update(u=self.u, n=n)
        if key is not None:
            message["k"] = key
        self.send(message)
        return message["b"]

    def note(self, n, have, role="send", q=0, **more):
        self.send({"t": "fs", "u": self.u, "n": n, "have": have, "role": role, "q": q, **more})

    def records(self, n, first, end, step=20):
        sent = []
        for at in range(first, end, step):
            sent.append(self.fd(feed_test_recs(at, min(step, end - at)), n))
        return sent

    def role(self, role=None, timeout=3.0):
        return self.take("fd-role", timeout, (lambda message: message.get("role") == role) if role else None)


def feed_test_block(tag, payload):
    return tag + struct.pack("!I", len(payload)) + payload + struct.pack("!I", xxh3(payload) & 0xFFFFFFFF)


def feed_test_spoiled(block):
    """The same block with another hash behind it."""
    return block[:-1] + bytes([block[-1] ^ 1])


def feed_test_head(seed=1, size=0x390, offset=0x20, section=1):
    return feed_test_block(b"HEAD", struct.pack("!II", offset, section) +
                           bytes((seed * 7 + index) & 0xFF for index in range(size)))


FEED_TEST_KEY = FeedRooms.feed_key(feed_test_head(1))


def feed_test_head_game(stage, fighters, magic=b"PR05", size=0x390, cut=None, seed=3):
    """A HEAD whose header reads as a game's: its stage number and {port: (character, 0 player or
    1 CPU)}, nobody on the other ports. cut: only that many of the header's bytes."""
    header = bytearray((seed * 7 + index) & 0xFF for index in range(size))
    header[0:4] = magic
    header[0x18 + 0x1A:0x18 + 0x1C] = struct.pack(">H", stage)
    for port in range(4):
        at = 0x18 + 0x98 + port * 0x5C
        header[at], header[at + 1] = fighters.get(port, (0, 3))
    return feed_test_block(b"HEAD", struct.pack("!II", 0x20, 1) + bytes(header[:cut]))


def feed_test_head_with(block, *offsets):
    """The same HEAD with these bytes of its .sse header changed."""
    payload = bytearray(block[8:-4])
    for offset in offsets:
        payload[8 + offset] ^= 0xFF
    return feed_test_block(b"HEAD", bytes(payload))


def feed_test_entries(start, end, wrong_from=None, leave=()):
    """The state samples of records start+1..end; from wrong_from on another game's."""
    return [struct.pack("!III", record, record + 300,
                        (record * 48271 + (record >= (wrong_from or 2 ** 31))) & 0xFFFFFFFF)
            for record in range(start + 15, end + 1, 15) if record not in leave]


def feed_test_chks(start, end, entries=None, version=1, count=None):
    entries = feed_test_entries(start, end) if entries is None else entries
    return feed_test_block(b"CHKS", struct.pack("!IIII", version, start, end, len(entries) if count is None else count) +
                           b"".join(entries))


def feed_test_hashes(steps, key=FEED_TEST_KEY, wrong_record=None, wrong_state=None):
    """What an honest seat's notes say at each step: {step: {"hk", "hi", "hs", "hh"}}; with another
    byte in one record, or other states from one record on, what a seat of another game says."""
    digest, found = hashlib.sha1(b"SSI1" + key.encode()).digest(), {}
    for step in range(1, steps + 1):
        first = FEED_HASH_STEP * (step - 1)
        records = bytearray(feed_test_records(first, FEED_HASH_STEP))
        if wrong_record is not None and first <= wrong_record < first + FEED_HASH_STEP:
            records[(wrong_record - first) * FEED_TEST_RECORD + 2] ^= 1
        digest = hashlib.sha1(digest + records).digest()
        state = hashlib.sha1(b"SSS1" + digest + b"".join(feed_test_entries(first, first + FEED_HASH_STEP, wrong_state)))
        found[step] = {"hk": step, "hi": digest.hex()[:16], "hs": state.hexdigest()[:16], "hh": 0}
    return found


def feed_test_records(first, count):
    return b"".join(b"\x10" + struct.pack("!I", index * 2654435761 & 0xFFFFFFFF) for index in range(first, first + count))


def feed_test_recs(first, count, records=None):
    return feed_test_block(b"RECS", struct.pack("!II", first, count) +
                           (feed_test_records(first, count) if records is None else records))


def feed_test_endf(total, reason=0):
    return feed_test_block(b"ENDF", struct.pack("!II", total, reason) + bytes(8) + bytes(16))


def feed_test_assemble(log):
    """What a v2 watcher holds after these messages, per game number: a record it holds already is
    compared and kept (the overlap after a sender change), the next one is added, one further on
    is damage; an end block's total truncates."""
    games, current = {}, None
    for message in log:
        kind = message.get("t")
        if kind == "fd-game":
            current = games.setdefault(message.get("game"), {
                "head": None, "heads": 0, "records": bytearray(), "count": 0, "ended": False, "reason": None,
                "total": None, "ids": [], "over": None, "end": None, "compared": 0, "different": 0,
                "damaged": False, "blocks": []})
            current["ids"].append(message.get("id"))
        elif kind == "fd" and current is not None:
            raw = base64.b64decode(message["b"])
            tag, payload = raw[:4], raw[8:-4]
            current["blocks"].append(message["b"])
            if tag == b"HEAD":
                current["heads"] += 1
                if current["head"] is None:
                    current["head"] = payload
            elif tag == b"RECS":
                first, count = struct.unpack("!II", payload[:8])
                for index in range(count):
                    record = payload[8 + index * FEED_TEST_RECORD:8 + (index + 1) * FEED_TEST_RECORD]
                    at = first + index
                    if at < current["count"]:
                        current["compared"] += 1
                        held = current["records"][at * FEED_TEST_RECORD:(at + 1) * FEED_TEST_RECORD]
                        current["different"] += bytes(held) != record
                    elif at == current["count"]:
                        current["records"] += record
                        current["count"] += 1
                    else:
                        current["damaged"] = True
                        break
            elif tag == b"ENDF":
                total, reason = struct.unpack("!II", payload[:8])
                current.update(ended=True, reason=reason, total=total)
                if total < current["count"]:
                    del current["records"][total * FEED_TEST_RECORD:]
                    current["count"] = total
        elif kind == "fd-over" and message.get("game") in games:
            games[message["game"]]["over"] = message
        elif kind == "fd-end" and message.get("game") in games:
            games[message["game"]]["end"] = message
    return games


def feed_protocol_test(env):
    """env: port; new_room(mode) -> room code ("casual", or "private" for a room that is not
    fed); room_path(room, seat) -> the path of that seat's room socket (a new ticket each time);
    watch(room) -> (status of the ticket request, the watch path or None); times (the server's
    feed times); cap (its cap of one game's stored feed); check(name, passed, detail);
    events() -> the server's log lines as dicts, or None; tune(text) -> changes the server's feed
    settings, or None; upload(room, seat) -> stores a replay of the room and returns its id, or
    None. Returns nothing: every finding goes through check."""
    names = [name for name, _, _ in FEED_SCENARIOS]
    only = [word for word in (getattr(env, "only", "") or "").split(",") if word]
    # Four at a time, each in rooms of its own; the ones that change the whole server's settings last, alone.
    waiting = collections.deque(name for name, _, alone in FEED_SCENARIOS
                                if not alone and (not only or set(only) & set(name.split())))

    def work():
        while True:
            try:
                name = waiting.popleft()
            except IndexError:
                return
            feed_protocol_scenarios(env, [name])

    workers = [threading.Thread(target=work, daemon=True) for _ in range(4)]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
    feed_protocol_scenarios(env, [name for name, _, alone in FEED_SCENARIOS
                                  if alone and (not only or set(only) & set(name.split()))])
    if not only:
        feed_protocol_events(env)
    assert len(set(names)) == len(names)


def feed_protocol_scenarios(env, wanted):
    port, times, check = env.port, env.times, env.check
    opened = []
    head = feed_test_head(1)
    key = FEED_TEST_KEY

    def seat(room, index, hello="on", tag=None):
        client = FeedTestSeat(port, env.room_path(room, index), tag)
        opened.append(client)
        if hello:
            client.hello(hello)
        return client

    def watcher(room):
        status, path = env.watch(room)
        if status != 200:
            raise RuntimeError(f"watch ticket {status}")
        client = FeedTestSocket(port, path)
        opened.append(client)
        return client

    def ask(method, path, body=None, address=None):
        """(status, the reply, its bytes) of one HTTP request; address: as a proxy would name the asker."""
        request = urllib.request.Request(f"http://127.0.0.1:{port}{path}",
                                         json.dumps(body).encode() if body is not None else None,
                                         {"Content-Type": "application/json",
                                          **({"X-Forwarded-For": address} if address else {})}, method=method)
        try:
            with urllib.request.urlopen(request, timeout=5) as response:
                status, data = response.status, response.read()
        except urllib.error.HTTPError as error:
            status, data = error.code, error.read()
        try:
            return status, json.loads(data), data
        except ValueError:
            return status, None, data

    def listed():
        """The public list, as an address that asks for the first time; not one made before now."""
        time.sleep(1.1)
        return ask("GET", "/v1/watch", address=f"10.{secrets.randbelow(250)}.{secrets.randbelow(250)}.{secrets.randbelow(250)}")

    def row_of(answer, watchers):
        """The list's row of the room with that many watchers (names repeat from room to room)."""
        return [row for row in (answer[1] or {}).get("games", []) if row["watchers"] == watchers]

    def logged(room, event):
        return [entry for entry in env.events() or () if entry.get("room") == room and entry.get("ev") == event]

    def watch_status(room):
        status, path = env.watch(room)
        if status != 200:
            return status
        try:
            opened.append(FeedTestSocket(port, path))
        except RuntimeError as error:
            return int(str(error).split()[-1])
        return 200

    def kinds(log, *wanted):
        return [message.get("t") for message in log if not wanted or message.get("t") in wanted]

    def tags(log):
        """The feed messages a watcher got, blocks by their tag."""
        found = []
        for message in log:
            kind = message.get("t")
            if kind == "fd":
                found.append(base64.b64decode(message["b"])[:4].decode())
            elif kind in ("fd-reset", "fd-game", "fd-over", "fd-end", "fd-info"):
                found.append(kind)
            elif kind == "fd-state":
                found.append("state-" + str(message.get("state")))
        return found

    def has(kind, where=None):
        return lambda log: any(message.get("t") == kind and (where is None or where(message)) for message in log)

    def noting(noters, target, kind, timeout, where=None):
        """Waits for a message on `target` while each (seat, n, have, role[, more]) sends its note four times a second."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for client, n, have, role, *more in noters:
                client.note(n, have, role, **(more[0] if more else {}))
            message = target.take(kind, 0.25, where)
            if message:
                return message
        return None

    def pair(room, standby=True, watch=True):
        """Two v2 seats that said hello; seat 0 opened game 1, seat 1 is its standby (or feeds nothing)."""
        first, second = seat(room, 0), seat(room, 1, "on" if standby else "off")
        viewer = watcher(room) if watch else None
        time.sleep(0.1)
        if standby:
            second.fd(head, 1, key)
        first.fd(head, 1, key)
        order = first.role()
        return first, second, viewer, order, second.role() if standby else None

    def scenario(name, body):
        try:
            body()
        except Exception as error:
            check(f"feed {name}: the test ran to its end", False, f"{error!r} {traceback.format_exc()[-1500:]}")
        finally:
            for client in opened:
                try:
                    client.close(leave=isinstance(client, FeedTestSeat))
                except Exception:
                    pass
            opened.clear()

    reference = {"head": head[8:-4], "records": feed_test_records(0, 180), "total": 180, "reason": 0}

    def b1_legacy_and_three_games():
        room = env.new_room("casual")
        first = seat(room, 0, hello=None)
        second = seat(room, 1, hello=None)
        offer = (first.welcome or {}).get("feed")
        joined = first.take("join", 3) or {}
        check("feed B22: the welcome and the roster of a casual room carry feed {v 2, accept true, quiet, elect 1, "
              "hash 60, chks 15}",
              offer == {"v": 2, "accept": True, "quiet": offer.get("quiet") if offer else None, "elect": 1, "hash": 60,
                        "chks": 15, "unlisted": 1} and
              isinstance(offer.get("quiet"), (int, float)) and joined.get("feed") == offer, f"{offer} {joined.get('feed')}")
        told = (first.welcome or {}).get("replay", {})
        early = watcher(room)
        state = early.take("fd-state", 3) or {}
        check("feed B1: a watcher that attaches before any game is first told the state: idle, game 0, no last",
              early.log and early.log[0].get("t") == "fd-state" and state.get("state") == "idle" and
              state.get("game") == 0 and "last" not in state and state.get("v") == 2 and
              isinstance(state.get("players"), list) and "mode" in state, str(early.log[:2]))
        sent = [first.fd(head), first.fd(feed_test_recs(0, 40)), first.fd(feed_test_recs(40, 40)),
                first.fd(feed_test_endf(80, 0))]
        early.until(has("fd-state", lambda message: message.get("state") == "idle" and "last" in message), 5)
        got = tags(early.log)
        check("feed B1: a 1.2.0-style seat 0 alone: state live, reset, the game's number and id, the blocks, the "
              "game's end, state idle with the last game",
              got == ["state-idle", "fd-reset", "fd-game", "HEAD", "state-live", "RECS", "RECS", "ENDF", "fd-over",
                      "state-idle"], str(got))
        blocks = [message["b"] for message in early.log if message.get("t") == "fd"]
        check("feed B1: the blocks reach the watcher byte for byte", blocks == sent)
        game = next((message for message in early.log if message.get("t") == "fd-game"), {})
        over = next((message for message in early.log if message.get("t") == "fd-over"), {})
        last = (early.log[-1] if early.log else {}).get("last")
        check("feed B1: the game's number, id and link are told before its HEAD and again with its end; the id is "
              "the one the players were told",
              game == {"t": "fd-game", "game": 1, "id": told.get("id", ""), "link": told.get("link", ""), "compat": 0} and
              over == {"t": "fd-over", "game": 1, "reason": 0, "total": 80, "id": game.get("id"),
                       "link": game.get("link"), "disputed": False} and
              last == {"game": 1, "reason": 0, "total": 80, "id": game.get("id"), "link": game.get("link"),
                       "disputed": False},
              f"{game} {over} {last} told {told}")
        old = [entry for entry in tags(early.log) if entry in ("fd-reset", "HEAD", "RECS", "ENDF", "fd-end")]
        check("feed B19: a watcher that knows only the old messages still gets reset, HEAD, RECS, RECS, ENDF in order",
              old == ["fd-reset", "HEAD", "RECS", "RECS", "ENDF"], str(old))
        # A watcher that comes between games: the state, the last game, no block of it.
        between = watcher(room)
        first_state = between.take("fd-state", 3) or {}
        quiet = between.gather(0.5)
        check("feed B1/B3: a watcher that attaches between games gets state idle with the last game and NO blocks "
              "(the stored feed is cleared at the game's end)",
              first_state.get("state") == "idle" and first_state.get("last") == last and first_state.get("game") == 1
              and not [message for message in quiet if message.get("t") in ("fd", "fd-reset", "fd-game")],
              f"{first_state} {kinds(quiet)}")
        # The same HEAD again right after the close is the old game's, not a new game.
        first.fd(head)
        check("feed B16: a 1.2.0-style HEAD of the game just closed, sent again, opens no game",
              not [message for message in between.gather(0.4) if message.get("t") in ("fd", "fd-reset")])
        # Games 2 and 3, now from a v2 seat 0 (as after an update): the watcher follows both.
        first.hello()
        second.hello()
        for number in (2, 3):
            own = feed_test_head(number)
            first.fd(own, number, key)
            second.fd(own, number, key)
            first.role("send", 3)
            first.records(number, 0, 60)
            first.fd(feed_test_endf(60, 0), number)
            second.fd(feed_test_endf(60, 0), number)
            between.until(has("fd-over", lambda message, number=number: message.get("game") == number), 5)
        between.gather(0.3)
        games = feed_test_assemble(between.log)
        check("feed B2/B3: a watcher attached between games follows the next two games whole, numbered 2 and 3, each "
              "from its HEAD, each with the id the players were told",
              sorted(games) == [2, 3] and all(
                  games[number]["head"] == feed_test_head(number)[8:-4] and games[number]["ended"] and
                  bytes(games[number]["records"]) == feed_test_records(0, 60) and games[number]["total"] == 60 and
                  not games[number]["damaged"] and games[number]["ids"] == [told.get("id", "")] and
                  games[number]["over"] and games[number]["over"]["id"] == told.get("id", "") for number in (2, 3)),
              str({number: (game["count"], game["ids"], game["ended"]) for number, game in games.items()}))
        got = tags(between.log)
        check("feed B2: between two games the watcher gets the end, state idle, then reset, the next number, HEAD, "
              "state live",
              got[:1] == ["state-idle"] and
              [entry for entry in got if entry != "RECS"] == ["state-idle"] + ["fd-reset", "fd-game", "HEAD", "state-live",
                                                                               "ENDF", "fd-over", "state-idle"] * 2,
              str(got))
        early.gather(0.3)
        early_games = feed_test_assemble(early.log)
        check("feed: the watcher that was there from the start followed three games in one connection",
              sorted(early_games) == [1, 2, 3] and all(game["ended"] and not game["damaged"]
                                                       for game in early_games.values()), str(sorted(early_games)))
        # A late watcher of an open game gets it whole.
        own = feed_test_head(4)
        second.hello("off")
        time.sleep(0.1)
        first.fd(own, 4, key)
        first.records(4, 0, 40)
        late = watcher(room)
        late.until(has("fd", lambda message: base64.b64decode(message["b"])[:4] == b"RECS" and
                       struct.unpack("!I", base64.b64decode(message["b"])[8:12])[0] == 20), 3)
        first.records(4, 40, 80)
        first.fd(feed_test_endf(80, 0), 4)
        late.until(has("fd-over"), 5)
        got = tags(late.log)
        games = feed_test_assemble(late.log)
        check("feed: a watcher that attaches during a game is told state live, the game's id, and gets it from its "
              "HEAD, with no reset",
              got[:3] == ["state-live", "fd-game", "HEAD"] and "fd-reset" not in got and 4 in games and
              bytes(games[4]["records"]) == feed_test_records(0, 80) and games[4]["compared"] == 0, str(got))

    def reference_game():
        room = env.new_room("casual")
        first, second, viewer, order, other = pair(room)
        check("feed B4: seat 0 of two v2 seats is told to send from record 0, seat 1 is the standby",
              order and order.get("role") == "send" and order.get("from") == 0 and order.get("u") == first.u and
              order.get("n") == 1 and other and other.get("role") == "standby" and other.get("u") == second.u,
              f"{order} {other}")
        first.records(1, 0, 60)
        second.fd(feed_test_recs(0, 10, bytes(10 * FEED_TEST_RECORD)), 1)     # against the order
        second.fd(feed_test_recs(60, 10, bytes(10 * FEED_TEST_RECORD)), 1)
        first.records(1, 60, 180)
        first.fd(feed_test_endf(180, 0), 1)
        viewer.until(has("fd-over"), 5)
        games = feed_test_assemble(viewer.log)
        game = games.get(1, {})
        reference.update(game)
        check("feed B4: the standby's records, sent against the order, never reach the watcher",
              game and bytes(game["records"]) == feed_test_records(0, 180) and game["compared"] == 0 and
              len(game["blocks"]) == 1 + 9 + 1 and "fd-info" not in tags(viewer.log), str(tags(viewer.log)))

    def b5_host_drop():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 100)
        first.note(1, 100)
        second.note(1, 130, "standby")
        viewer.until(lambda log: tags(log).count("RECS") == 5, 3)
        dropped = time.monotonic()
        first.close()
        order = noting([(second, 1, 130, "standby")], second, "fd-role", 3, lambda message: message.get("role") == "send")
        took = time.monotonic() - dropped
        check("feed B5: seat 0's socket closes mid-game: within a second seat 1 is ordered to send from next - 30",
              order and order.get("from") == 70 and order.get("n") == 1 and order.get("u") == second.u and took < 1.0,
              f"{order} after {took:.2f} s")
        second.fd(feed_test_recs(70, 60), 1)        # the straddling block: 30 records the watcher holds, 30 new
        # B9: the old sender comes back and sends its HEAD and records again.
        back = seat(room, 0, tag=first.u)
        back.fd(head, 1, key)
        told = back.role()
        back.records(1, 100, 140)
        second.fd(feed_test_recs(130, 50), 1)
        second.fd(feed_test_endf(180, 0), 1)
        viewer.until(has("fd-over"), 5)
        viewer.gather(0.3)
        got = tags(viewer.log)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed B5: the watcher's data through the host's drop equals an undisturbed feed byte for byte (the "
              "same HEAD, the same 180 records, the same end)",
              bool(game) and bool(reference) and game["head"] == reference["head"] and
              bytes(game["records"]) == bytes(reference["records"]) and game["total"] == reference["total"] == 180 and
              game["reason"] == reference["reason"] == 0 and not game["damaged"],
              f"{game.get('count')} records, damaged {game.get('damaged')}")
        check("feed B5: the 30 records of the overlap came twice and were the same; the watcher was told of the "
              "sender change; the game ended with a real end, not the server's",
              game and game["compared"] == 30 and game["different"] == 0 and got.count("fd-info") == 1 and
              "fd-end" not in got and got[-2:] == ["fd-over", "state-idle"], f"{game.get('compared')} {got}")
        check("feed B9: the old sender, back after the takeover, is told to stand by; nothing it sends reaches the "
              "watcher and no new game opens",
              told and told.get("role") == "standby" and got.count("fd-reset") == 1 and got.count("HEAD") == 1 and
              got.count("RECS") == 5 + 2, f"{told} {got}")
        events = env.events()
        if events is not None:
            mine = [event for event in events if event.get("room") == room]
            check("feed B5: the server logged one takeover, with its figures, and no end of its own",
                  [event.get("to_seat") for event in mine if event.get("ev") == "feed_takeover"] == [1] and
                  not [event for event in mine if event.get("ev") == "feed_server_end"],
                  str([event for event in mine if event.get("ev") in ("feed_takeover", "feed_server_end")]))

    def b6_quiet_sender():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 100)
        silent = time.monotonic()
        order = noting([(second, 1, 250, "standby", feed_test_hashes(4)[4])], second, "fd-role", times["stall"] + 3,
                       lambda message: message.get("role") == "send")
        took = time.monotonic() - silent
        demoted = first.role("standby", 2)
        check(f"feed B6/P8: seat 0 silent with its socket open and seat 1's hashes prove that the game went on: seat 1 "
              f"is ordered to send after the stall time ({times['stall']} s here), seat 0 is told to stand by, "
              "watchers are told 'stalled'",
              order and order.get("from") == 70 and times["stall"] - 0.3 <= took <= times["stall"] + 1.0 and demoted and
              not demoted.get("pause") and (viewer.take("fd-info", 2) or {}).get("why") == "stalled",
              f"{order} after {took:.2f} s, {demoted}")
        second.records(1, 70, 180, 55)
        second.fd(feed_test_endf(180, 0), 1)
        viewer.until(has("fd-over"), 5)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed B6: after that takeover the watcher's data also equals the undisturbed feed byte for byte",
              bool(game) and bool(reference) and bytes(game["records"]) == bytes(reference["records"]) and
              game["total"] == 180 and game["compared"] == 30 and game["different"] == 0 and not game["damaged"],
              f"{game.get('count')} {game.get('compared')}")

    def b6b_b7_no_takeover():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 60)
        # Seat 0 notes and sends no records; seat 1 claims to hold far more (rule R3).
        order = noting([(first, 1, 60, "send"), (second, 1, 1000000, "standby")], second, "fd-role",
                       3 * times["stall"] + 0.3, lambda message: message.get("role") == "send")
        viewer.gather(0.2)
        check("feed B6b/P7: a sender that only notes, and a standby that claims a huge count, for three times the "
              "stall time: NO takeover and no end, for nothing proves that the game went on",
              order is None and not {"fd-info", "fd-end", "fd-over"} & set(tags(viewer.log)), str(order))
        # B7: quiet for less than the quiet time, then on.
        first.records(1, 60, 100)
        deadline = time.monotonic() + times["stall"] * 0.6
        while time.monotonic() < deadline:
            second.note(1, 100, "standby")
            time.sleep(0.25)
        first.records(1, 100, 180)
        first.fd(feed_test_endf(180, 0), 1)
        viewer.until(has("fd-over"), 5)
        got = tags(viewer.log)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed B7: a sender quiet for less than the quiet time, then sending on: no takeover, nothing twice, "
              "nothing missing",
              bool(game) and bytes(game["records"]) == feed_test_records(0, 180) and game["compared"] == 0 and
              not game["damaged"] and "fd-info" not in got and second.role("send", 0.2) is None, str(got))

    def b8_straddle_gap():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.fd(feed_test_recs(0, 50), 1)
        first.fd(feed_test_recs(30, 40), 1)         # straddles: 20 held, 20 new
        first.fd(feed_test_recs(10, 30), 1)         # a repeat
        time.sleep(times["order_again"] + 0.1)
        first.fd(feed_test_recs(90, 10), 1)         # a gap
        order = first.role("send", 3)
        first.fd(feed_test_recs(70, 30), 1)
        first.fd(feed_test_endf(100, 0), 1)
        viewer.until(has("fd-over"), 5)
        game = feed_test_assemble(viewer.log).get(1, {})
        firsts = [struct.unpack("!II", base64.b64decode(block)[8:16]) for block in game.get("blocks", [])[1:-1]]
        check("feed B8: a block that straddles `next` is forwarded whole, a repeat is dropped, a block past `next` is "
              "not forwarded and the sender is ordered again from `next`",
              firsts == [(0, 50), (30, 40), (70, 30)] and order and order.get("from") == 70 and
              bytes(game["records"]) == feed_test_records(0, 100) and game["compared"] == 20 and
              game["different"] == 0 and not game["damaged"], f"{firsts} {order}")

    def b10_socket_replaced():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.records(1, 0, 60)
        viewer.until(lambda log: tags(log).count("RECS") == 3, 3)
        first.close()
        time.sleep(times["away"] * 0.5)
        back = seat(room, 0, tag=first.u)
        back.fd(head, 1, key)
        order = back.role("send", 3)
        back.records(1, 60, 100)
        back.fd(feed_test_endf(100, 0), 1)
        viewer.until(has("fd-over"), 5)
        got = tags(viewer.log)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed B10/B11: the sender's socket is replaced and there is no standby: it is back inside the wait, "
              "its HEAD again is answered with an order from `next`; no reset, no end, nothing twice",
              order and order.get("from") == 60 and got.count("fd-reset") == 1 and got.count("HEAD") == 1 and
              "fd-end" not in got and bytes(game["records"]) == feed_test_records(0, 100) and
              game["compared"] == 0 and game["ended"], f"{order} {got}")
        # The same with a 1.2.0-style sender: it sends the whole feed again.
        room = env.new_room("casual")
        first = seat(room, 0, hello=None)
        viewer = watcher(room)
        first.fd(head)
        first.fd(feed_test_recs(0, 30))
        first.fd(feed_test_recs(30, 30))
        viewer.until(lambda log: tags(log).count("RECS") == 2, 3)
        first.close()
        back = seat(room, 0, hello=None)
        for block in (head, feed_test_recs(0, 30), feed_test_recs(30, 30), feed_test_recs(60, 20), feed_test_endf(80, 0)):
            back.fd(block)
        viewer.until(has("fd-over"), 5)
        got = tags(viewer.log)
        check("feed B10: a 1.2.0-style sender whose socket was replaced sends its whole feed again: the repeats are "
              "dropped by record number, the watcher gets each block once",
              [entry for entry in got if not entry.startswith("state")] ==
              ["fd-reset", "fd-game", "HEAD", "RECS", "RECS", "RECS", "ENDF", "fd-over"], str(got))

    def b11_no_standby():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.records(1, 0, 40)
        viewer.until(lambda log: tags(log).count("RECS") == 2, 3)
        left = time.monotonic()
        first.close(leave=True)
        ended = viewer.take("fd-end", 3)
        took = time.monotonic() - left
        check("feed B11: the sender LEAVES and nobody can take over: the watcher gets the end at once (why lost)",
              ended == {"t": "fd-end", "why": "lost", "game": 1, "total": 40} and took < 1.0, f"{ended} {took:.2f} s")
        state = viewer.take("fd-state", 2) or {}
        check("feed B11: after the server's own end the state is idle and the last game has reason 103",
              state.get("state") == "idle" and (state.get("last") or {}).get("reason") == 103 and
              state["last"].get("total") == 40 and "fd-over" not in tags(viewer.log), str(state))
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.records(1, 0, 40)
        viewer.until(lambda log: tags(log).count("RECS") == 2, 3)
        dropped = time.monotonic()
        first.close()
        ended = viewer.take("fd-end", times["away"] + 3)
        took = time.monotonic() - dropped
        check(f"feed B11: the sender's socket closes with no leave and nobody can take over: the end comes after the "
              f"wait for it to come back ({times['away']} s here), not before",
              ended and ended.get("why") == "lost" and times["away"] - 0.3 <= took <= times["away"] + 1.0,
              f"{ended} {took:.2f} s")

    def b12_standby_ended():
        for total, wanted in ((90, "end"), (150, "send"), (400, "send")):
            room = env.new_room("casual")
            first, second, viewer, _, _ = pair(room)
            first.records(1, 0, 100)
            second.fd(feed_test_endf(total, 4), 1)
            second.note(1, total, "standby")
            viewer.until(lambda log: tags(log).count("RECS") == 5, 3)
            time.sleep(0.15)
            first.close()
            if wanted == "end":
                viewer.until(has("fd-over"), 2)
                game = feed_test_assemble(viewer.log).get(1, {})
                check("feed B12: the standby's game had ended at or below `next` when the sender died: its end block "
                      "closes the game at once (cut short, total 90)",
                      game.get("over") and game["over"].get("reason") == 4 and game["over"].get("total") == 90 and
                      game["count"] == 90 and bytes(game["records"]) == feed_test_records(0, 90) and
                      "fd-end" not in tags(viewer.log), str(tags(viewer.log)))
            elif wanted == "send":
                order = second.role("send", 2)
                second.records(1, 70, total, 40)
                second.fd(feed_test_endf(total, 4), 1)
                viewer.until(has("fd-over"), 3)
                viewer.gather(0.3)
                got = tags(viewer.log)
                game = feed_test_assemble(viewer.log).get(1, {})
                check(f"feed B12/C3: the standby's end is {total - 100} records past `next` and it is connected: it "
                      f"is ordered to send, its records and its end close the game (one end block, total {total}); "
                      "nothing of the game is lost",
                      order and order.get("from") == 70 and game.get("over") and game["over"].get("total") == total and
                      game["over"].get("reason") == 4 and bytes(game["records"]) == feed_test_records(0, total) and
                      got.count("ENDF") == 1 and "fd-end" not in got, f"{order} {got}")

    def b13_sender_end_reasons():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 60)
        second.note(1, 60, "standby")
        first.fd(feed_test_endf(60, 2), 1)
        order = second.role("send", 2)
        quiet = viewer.gather(0.3)
        check("feed B13: the sender's end with reason 2 (restarted) and a standby: the standby takes over, the end "
              "is not forwarded",
              order and order.get("from") == 30 and "ENDF" not in tags(viewer.log) and "fd-over" not in tags(viewer.log),
              f"{order} {tags(quiet)}")
        second.records(1, 30, 90, 30)
        second.fd(feed_test_endf(90, 0), 1)
        viewer.until(has("fd-over"), 3)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed B13: the game then goes on and ends on the new sender",
              game.get("over") and game["over"].get("reason") == 0 and bytes(game["records"]) == feed_test_records(0, 90),
              str(tags(viewer.log)))
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.records(1, 0, 60)
        first.fd(feed_test_endf(60, 2), 1)
        viewer.until(has("fd-over"), 3)
        over = feed_test_assemble(viewer.log).get(1, {}).get("over") or {}
        check("feed B13: the same end with no standby is forwarded and closes the game with its reason",
              over.get("reason") == 2 and over.get("total") == 60 and tags(viewer.log).count("ENDF") == 1, str(over))

    def resign():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 60)
        second.note(1, 60, "standby")
        first.note(1, 60, "off")
        order = second.role("send", 2)
        second.records(1, 30, 80, 50)
        second.fd(feed_test_endf(80, 0), 1)
        viewer.until(has("fd-over"), 3)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed: a sender that says it can no longer send (role off in its note) is replaced at once",
              order and order.get("from") == 30 and bytes(game.get("records", b"")) == feed_test_records(0, 80) and
              game.get("compared") == 30 and game.get("different") == 0, f"{order} {tags(viewer.log)}")

    def b14_old_seat0():
        room = env.new_room("casual")
        first = seat(room, 0, hello=None)
        second = seat(room, 1)
        viewer = watcher(room)
        sent = time.monotonic()
        second.fd(head, 1, key)
        order = second.role("send", times["hello_wait"] + 3)
        took = time.monotonic() - sent
        viewer.until(has("fd-state", lambda message: message.get("state") == "live"), 2)
        check(f"feed B14: seat 0 said no hello (an old game): seat 1's HEAD opens the game after the short wait "
              f"for its hello ({times['hello_wait']} s after it joined here) and seat 1 sends from 0",
              order and order.get("from") == 0 and took <= times["hello_wait"] + 1.0 and
              tags(viewer.log)[:5] == ["state-idle", "fd-reset", "fd-game", "HEAD", "state-live"],
              f"{order} {took:.2f} s {tags(viewer.log)}")
        second.records(1, 0, 40)
        second.fd(feed_test_endf(40, 0), 1)
        viewer.until(has("fd-over"), 3)
        check("feed B14: that game reaches the watcher whole",
              bytes(feed_test_assemble(viewer.log).get(1, {}).get("records", b"")) == feed_test_records(0, 40))

    def b15_conflict():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.records(1, 0, 40)
        answers = []
        for number, block in enumerate((feed_test_head(1, offset=0x40), feed_test_head(1, size=0x391),
                                        feed_test_head_with(head, 0x20)), 1):
            second.fd(block, number, key)
            answers.append((second.role(None, 0.5) or {}).get("role"))
            second.note(number, 40, "standby")
        first.close()
        order = noting([(second, 3, 40, "standby")], second, "fd-role", 1.0, lambda message: message.get("role") == "send")
        viewer.gather(0.2)
        check("feed B15/P24: a second seat whose HEAD differs from the open game's (its stream offset, its length or "
              "a header byte), under the SAME k, is kept aside with no order at all and is never chosen, also when "
              "the sender's socket closes",
              answers == [None, None, None] and order is None and
              tags(viewer.log).count("HEAD") == 1 and "fd-info" not in tags(viewer.log), f"{answers} {order}")
        # The bytes decide, not k: another k over the same game may take over, and is no witness.
        room = env.new_room("casual")
        first, second = seat(room, 0), seat(room, 1)
        viewer = watcher(room)
        time.sleep(0.1)
        second.fd(feed_test_head_with(head, 0x06, 0x0B, 0x10, 0x1A, 0x371, 0x34C + 4, 0x34C + 8), 1, "ffffffffffffffff")
        first.fd(head, 1, key)
        first.role("send")
        told = second.role()
        first.records(1, 0, 240)
        wrong = feed_test_hashes(4, "ffffffffffffffff")
        for step in (3, 4):
            second.note(1, 260, "standby", **wrong[step])
        viewer.until(lambda log: tags(log).count("RECS") == 12, 3)
        time.sleep(0.2)
        first.close(leave=True)
        order = second.role("send", 2)
        viewer.gather(0.3)
        check("feed B15/P24: HEADs that differ only in the bytes two honest PCs write differently are one game: the "
              "seat is a standby and takes over; with another k its hashes say nothing (not disputed); watchers are "
              "told 'left'",
              told and told.get("role") == "standby" and order and order.get("from") == 210 and
              [m.get("why") for m in viewer.log if m.get("t") == "fd-info"] == ["left"], f"{told} {order}")

    def b16_stale_and_new_process():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.records(1, 0, 20)
        first.fd(feed_test_endf(20, 0), 1)
        viewer.until(has("fd-over"), 3)
        before = len(viewer.log)
        first.fd(head, 1, key)
        told = first.role(None, 2)
        quiet = viewer.gather(0.4)
        check("feed B16: the HEAD of the closed game again (the same u and n) is dropped and the seat is told off",
              told and told.get("role") == "off" and not [m for m in quiet if m.get("t") in ("fd", "fd-reset")],
              f"{told} {kinds(viewer.log[before:])}")
        again = seat(room, 0)       # a new process of the same player: another u, n starts at 1 again
        again.fd(feed_test_head(9), 1, key)
        viewer.until(has("fd-game", lambda message: message.get("game") == 2), 3)
        check("feed B16: a new process of the same player (another u, n = 1 again) opens a new game",
              2 in feed_test_assemble(viewer.log) and (again.role("send", 2) or {}).get("from") == 0)

    def b17_cap():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        size = max(1, env.cap // 3 * 3 // 4 // FEED_TEST_RECORD)      # a third of the cap a block, as base64
        for index in range(4):
            first.fd(feed_test_recs(index * size, size), 1)
        ended = viewer.take("fd-end", 3)
        offs = [first.role("off", 2), second.role("off", 2)]
        state = viewer.take("fd-state", 2) or {}
        check("feed B17: a game whose stored feed passes the cap is ended for watchers (why cap) and both seats are "
              "told off; the room is idle",
              ended and ended.get("why") == "cap" and ended.get("game") == 1 and all(offs) and
              state.get("state") == "idle", f"{ended} {offs} {state}")
        first.fd(feed_test_head(3), 2, key)
        viewer.until(has("fd-game", lambda message: message.get("game") == 2), 3)
        check("feed B17: the next HEAD opens a new game", 2 in feed_test_assemble(viewer.log))

    def b18_room_empties():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.fd(feed_test_endf(0, 0), 1)
        viewer.until(has("fd-over"), 3)
        first.close(leave=True)
        second.close(leave=True)
        time.sleep(times["linger"] * 0.4)
        back = seat(room, 1)
        quiet = viewer.gather(times["linger"] + 1.0)
        check("feed B18: every player left and one is back inside the wait: nothing closes for the watcher",
              not viewer.closed and "closed" not in [message.get("state") for message in quiet] and
              env.watch(room)[0] == 200, f"{kinds(quiet)} closed {viewer.closed}")
        left = time.monotonic()
        back.close(leave=True)
        viewer.until(has("fd-state", lambda message: message.get("state") == "closed"), times["linger"] + 3)
        took = time.monotonic() - left
        rest = viewer.gather(2)
        check(f"feed B18: the room empties: after the wait ({times['linger']} s here) the watcher is told the state "
              f"closed, gets the old end message too, and its socket is closed",
              times["linger"] - 0.3 <= took <= times["linger"] + 1.5 and viewer.closed and
              [entry for entry in tags(viewer.log) if entry in ("state-closed", "fd-end")] == ["state-closed", "fd-end"],
              f"{took:.2f} s closed {viewer.closed} {tags(viewer.log)[-4:]} {kinds(rest)}")
        check("feed B18: no watch ticket is given for the closed room (403)", watch_status(room) == 403,
              str(env.watch(room)[0]))
        again = seat(room, 0)
        time.sleep(0.3)
        check("feed B18: a player is back: the room can be watched again", watch_status(room) == 200)

    def b18_lost_player():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.fd(feed_test_endf(0, 0), 1)
        viewer.until(has("fd-over"), 3)
        first.close()                       # a crash: the socket closes with no leave, the seat is held
        second.close(leave=True)
        time.sleep(times["gone"] * 0.5)
        back = seat(room, 0)
        quiet = viewer.gather(times["gone"] + 0.5)
        check("feed B18c: the lost player is back inside the wait: nothing closes for the watcher",
              not viewer.closed and "closed" not in [message.get("state") for message in quiet],
              f"{kinds(quiet)} closed {viewer.closed}")
        lost = time.monotonic()
        back.close()
        viewer.until(has("fd-state", lambda message: message.get("state") == "closed"), times["gone"] + 3)
        took = time.monotonic() - lost
        viewer.gather(1)
        check(f"feed B18c: only a lost player's seat is left: after the wait ({times['gone']} s here) the room is "
              f"closed for its watcher", times["gone"] - 0.3 <= took <= times["gone"] + 1.5 and viewer.closed,
              f"{took:.2f} s closed {viewer.closed} {tags(viewer.log)[-4:]}")
        again = seat(room, 0)
        time.sleep(0.3)
        check("feed B18c: the lost player is back after that: the room can be watched again", watch_status(room) == 200)

    def b20_malformed():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        viewer.until(has("fd-state", lambda message: message.get("state") == "live"), 3)
        block = base64.b64encode(feed_test_recs(0, 20)).decode()
        for message in ({"t": "fd", "b": block, "u": "nothex!!", "n": 1}, {"t": "fd", "b": block, "u": first.u, "n": "1"},
                        {"t": "fd", "b": block, "u": first.u, "n": True}, {"t": "fd", "b": block, "u": first.u},
                        {"t": "fd", "b": "!!!", "u": first.u, "n": 1}, {"t": "fd", "u": first.u, "n": 1},
                        {"t": "fd", "b": base64.b64encode(b"RECS" + bytes(6)).decode(), "u": first.u, "n": 1},
                        {"t": "fd", "b": base64.b64encode(feed_test_block(b"RECS", struct.pack("!II", 0, 5000))).decode(),
                         "u": first.u, "n": 1},
                        {"t": "fd", "b": base64.b64encode(feed_test_block(b"HEAD", bytes(40))).decode(), "u": first.u,
                         "n": 2, "k": 7},
                        {"t": "fs", "u": 5}, {"t": "fs", "u": first.u, "n": 1, "have": 10 ** 30, "role": "send"},
                        {"t": "fs", "u": first.u, "n": 1, "have": 5, "role": "boss"}, {"t": "fs", "hello": 1, "u": first.u, "feed": 7},
                        {"t": "fs"}, {"t": "fd-role", "role": "send"}, {"t": "fs", "u": first.u, "n": [1], "have": {}}):
            first.send(message)
        for _ in range(40):
            second.note(1, 2 ** 31 - 1, "standby")      # a flood, and the largest count that is still a number
        quiet = viewer.gather(1.2)
        first.records(1, 0, 40)
        first.fd(feed_test_endf(40, 0), 1)
        viewer.until(has("fd-over"), 3)
        game = feed_test_assemble(viewer.log).get(1, {})
        first.send({"t": "ping", "at": 3})
        check("feed B20: malformed fd and fs messages and a flood of notes are ignored: nothing of them reaches the "
              "watcher, no takeover, and the game then plays through as usual",
              not [m for m in quiet if m.get("t") in ("fd", "fd-info", "fd-end")] and
              bytes(game.get("records", b"")) == feed_test_records(0, 40) and (first.take("pong", 2) or {}).get("at") == 3,
              f"{kinds(quiet)} {tags(viewer.log)}")

    def b21_watchers():
        room = env.new_room("casual")
        first, _ = seat(room, 0), seat(room, 1, "off")
        viewers = [watcher(room) for _ in range(40)]
        check("feed B21/P19: 40 watchers of one room, and the next one is taken too (no limit per room)",
              all(viewer.take("fd-state", 3) for viewer in viewers) and watch_status(room) == 200)
        viewers[0].send({"t": "ping", "at": 7})
        check("feed B21: a watcher's ping is answered", (viewers[0].take("pong", 2) or {}).get("at") == 7)
        first.fd(head, 1, key)
        check("feed B21: every one of them gets the game",
              all(viewer.until(has("fd"), 3) for viewer in viewers))

    def b23_seat1_first():
        room = env.new_room("casual")
        first, second = seat(room, 0), seat(room, 1)
        viewer = watcher(room)
        time.sleep(0.2)
        # The same game on the other PC: one of the header's growing fields differs.
        second.fd(feed_test_head_with(head, 0x0E), 1, key)
        quiet = viewer.gather(times["pick_most"] * 0.6)
        mine = first.fd(head, 1, key)
        order, told = first.role("send", 2), second.role("standby", 2)
        viewer.until(has("fd"), 2)
        blocks = [message["b"] for message in viewer.log if message.get("t") == "fd"]
        check("feed B23: seat 1's HEAD comes first and seat 0 (hello, feed on) sends its own later: nothing reaches "
              "the watcher before seat 0's HEAD, the game opens with SEAT 0's bytes, seat 1 is the standby",
              not [m for m in quiet if m.get("t") in ("fd", "fd-reset", "fd-game")] and blocks == [mine] and
              order and order.get("from") == 0 and told is not None and second.role("send", 0.2) is None,
              f"{kinds(quiet)} {order} {told}")
        # The same with no HEAD from seat 0 at all: seat 1's opens the game after the long wait.
        room = env.new_room("casual")
        first, second = seat(room, 0), seat(room, 1)
        viewer = watcher(room)
        time.sleep(0.2)
        sent = time.monotonic()
        second.fd(head, 1, key)
        order = second.role("send", times["pick_most"] + 3)
        took = time.monotonic() - sent
        check(f"feed B23: seat 0 is there (hello, feed on) and never sends a HEAD: seat 1's opens the game after the "
              f"long wait ({times['pick_most']} s here)",
              order and order.get("from") == 0 and times["pick_most"] - 0.3 <= took <= times["pick_most"] + 1.0,
              f"{order} {took:.2f} s")

    def b24_garbage_seat1():
        room = env.new_room("casual")
        first = seat(room, 0, hello=None)
        second = seat(room, 1)
        viewer = watcher(room)
        garbage = feed_test_block(b"HEAD", struct.pack("!II", 0x999, 77) + b"garbage" * 30)
        second.fd(garbage, 1, "badbadbadbadbad0")
        opened_by = second.role("send", times["hello_wait"] + 3)
        second.fd(feed_test_recs(0, 30, bytes(30)), 1)      # 30 records of one byte
        viewer.until(lambda log: "RECS" in tags(log), 3)
        first.hello()
        mine = first.fd(head, 1, key)
        for at in range(30, 210, 30):       # longer than the stall time, and seat 0 says it holds 400 records
            first.note(1, 400)
            second.fd(feed_test_recs(at, 30, bytes(30)), 1)
            time.sleep(0.25)
        early = first.role(None, 0.1)
        check("feed B24/P23: a second seat opened a game with a garbage HEAD while seat 0 had said nothing; seat 0 then "
              "sends its own HEAD and has 400 records: nothing ends while the open game's records keep coming",
              opened_by is not None and early is None and not {"fd-end", "fd-over"} & set(tags(viewer.log)),
              f"{early} {tags(viewer.log)}")
        order = noting([(first, 1, 400, "send")], first, "fd-role", times["stall"] + 3)
        off = second.role("off", 2)
        viewer.until(has("fd-game", lambda message: message.get("game") == 2), 3)
        viewer.gather(0.3)
        got = [entry for entry in tags(viewer.log) if not entry.startswith("state")]
        blocks = [message["b"] for message in viewer.log if message.get("t") == "fd"]
        check("feed B24/P23: its records then stop: that game ends as lost, a new game opens on seat 0's HEAD, the "
              "other seat is told off",
              [entry for entry in got if entry != "RECS"] ==
              ["fd-reset", "fd-game", "HEAD", "fd-end", "fd-reset", "fd-game", "HEAD"] and blocks[-1] == mine and order and
              order.get("role") == "send" and order.get("from") == 0 and off is not None, f"{got} {order} {off}")
        second.fd(feed_test_recs(210, 30, bytes(30)), 1)
        second.fd(garbage, 2, "badbadbadbadbad0")
        told = second.role(None, 0.6)
        first.records(1, 0, 40)
        first.fd(feed_test_endf(40, 0), 1)
        viewer.until(has("fd-over"), 3)
        game = feed_test_assemble(viewer.log).get(2, {})
        check("feed B24: after that nothing of the garbage seat reaches the watcher: its HEAD is kept aside (no "
              "order), the game is seat 0's",
              told is None and bytes(game.get("records", b"")) == feed_test_records(0, 40) and
              game.get("heads") == 1, f"{told} {tags(viewer.log)}")

    def b25_frozen_sender():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 100)
        second.fd(feed_test_endf(95, 4), 1)
        deadline = time.monotonic() + times["end_wait"] + 1.0
        at = 100
        while time.monotonic() < deadline:
            first.fd(feed_test_recs(at, 5), 1)
            first.note(1, at + 5)
            at += 5
            time.sleep(0.25)
        viewer.gather(0.1)
        check("feed B25: a standby's end (cut) while records still come from the sender: nothing happens",
              "fd-over" not in tags(viewer.log) and "fd-info" not in tags(viewer.log), str(tags(viewer.log)[-4:]))
        frozen = time.monotonic()
        over = noting([(first, 1, at, "send")], viewer, "fd-over", times["end_wait"] + 3)
        took = time.monotonic() - frozen
        game = feed_test_assemble(viewer.log).get(1, {})
        check(f"feed B25: the sender then only notes (its game is frozen): {times['end_wait']} s later the game "
              f"closes with the standby's end (cut short, its total)",
              over and over.get("reason") == 4 and over.get("total") == 95 and
              times["end_wait"] - 0.4 <= took <= times["end_wait"] + 1.2 and game.get("count") == 95 and
              bytes(game["records"]) == feed_test_records(0, 95) and "fd-end" not in tags(viewer.log),
              f"{over} {took:.2f} s")

    def b26_not_fed():
        room = env.new_room("private")
        first = seat(room, 0)
        offer = (first.welcome or {}).get("feed") or {}
        first.fd(head, 1, key)
        first.records(1, 0, 20)
        order = first.role(None, 0.6)
        check("feed B26: a With Friends room that nobody registered for watching: its welcome says accept false, its fd "
              "is dropped, and no watch ticket is given for it (403)",
              offer.get("accept") is False and offer.get("v") == 2 and order is None and watch_status(room) == 403,
              f"{offer} {order} {watch_status(room)}")

    def b27_end_before_reset():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.records(1, 0, 40)
        first.fd(feed_test_head(5), 2, key)         # the sender began another feed with the game still open
        viewer.until(has("fd-game", lambda message: message.get("game") == 2), 3)
        viewer.gather(0.2)
        got = [entry for entry in tags(viewer.log) if not entry.startswith("state")]
        ended = next((message for message in viewer.log if message.get("t") == "fd-end"), {})
        check("feed B27: a game the server ends just before the next HEAD: the watcher gets that game's end BEFORE "
              "the reset of the next one (the reset clears nothing)",
              got == ["fd-reset", "fd-game", "HEAD", "RECS", "RECS", "fd-end", "fd-reset", "fd-game", "HEAD"] and
              ended == {"t": "fd-end", "why": "lost", "game": 1, "total": 40}, f"{got} {ended}")

    def b28_limits():
        room = env.new_room("casual")
        first, _ = seat(room, 0), seat(room, 1, "off")
        time.sleep(0.1)
        viewer = watcher(room)
        for number in range(1, 8):
            first.fd(feed_test_head(number), number, key)
            first.fd(feed_test_endf(0, 0), number)
        refusal = first.take("fd-role", 3, lambda message: message.get("role") == "off" and message.get("n") == 7)
        viewer.gather(0.5)
        check("feed B28: the seventh game opened in one room inside a minute is refused: the seat is told off, the "
              "watcher gets six games",
              refusal is not None and sorted(feed_test_assemble(viewer.log)) == [1, 2, 3, 4, 5, 6],
              f"{refusal} {sorted(feed_test_assemble(viewer.log))}")

    def b28_total_cap():
        if env.tune:
            room = env.new_room("casual")
            env.tune("total_cap=0")
            try:
                first = seat(room, 0)
                viewer = watcher(room)
                first.fd(head, 1, key)
                refusal = first.role("off", 2)
                check("feed B28: over the server's total feed cap no game is opened (the seat is told off) and a "
                      "welcome says accept false",
                      refusal is not None and (first.welcome or {}).get("feed", {}).get("accept") is False and
                      "fd-reset" not in tags(viewer.gather(0.3)), f"{refusal} {(first.welcome or {}).get('feed')}")
                # Hellos said while accept is false: one room with an "off", one without.
                shut, free = env.new_room("casual"), env.new_room("casual")
                wishes = [seat(shut, 0), seat(shut, 1, hello=None), seat(free, 0), seat(free, 1)]
                wishes[1].hello(watch="off")
                time.sleep(times["hello_wait"] + 0.2)
                during = watch_status(shut)
            finally:
                env.tune(f"total_cap={FEED_TOTAL_CAP}")
            told = [client.take("feed", 2, lambda m: m["feed"].get("accept") is True) for client in wishes[2:]]
            wrong = [client.take("feed", 0.3, lambda m: m["feed"].get("accept") is True) for client in wishes[:2]]
            check("feed B28: an 'off' said while the total cap makes accept false hides the room then and after the total "
                  "falls; the seats of another room that said hello meanwhile are told accept true",
                  during == 403 and watch_status(shut) == 403 and all(told) and not any(wrong),
                  f"{during} {told} {wrong}")

    def b2b_late_upload():
        if not env.upload:
            return
        room = env.new_room("casual")
        first, second = seat(room, 0), seat(room, 1, "off")
        viewer = watcher(room)
        time.sleep(0.1)
        told = (first.welcome or {}).get("replay", {}).get("id")
        first.fd(head, 1, key)
        first.records(1, 0, 20)
        first.fd(feed_test_endf(20, 0), 1)
        first.fd(feed_test_head(2), 2, key)         # game 2 begins before game 1's replay is stored
        viewer.until(has("fd-game", lambda message: message.get("game") == 2), 3)
        stored = env.upload(room, 0)
        next_told = (first.take("replay", 5) or {}).get("id")
        viewer.until(lambda log: [m.get("game") for m in log if m.get("t") == "fd-game"] == [1, 2, 2], 3)
        first.records(2, 0, 20)
        first.fd(feed_test_endf(20, 0), 2)
        viewer.until(has("fd-over", lambda message: message.get("game") == 2), 3)
        viewer.gather(0.3)
        games = feed_test_assemble(viewer.log)
        last = next((m.get("last") for m in reversed(viewer.log) if m.get("t") == "fd-state"), None) or {}
        check("feed B2b: game 1's replay is stored AFTER game 2's HEAD: the watcher gets a second fd-game for game 2 "
              "with the room's new id; game 1 keeps its own id; game 2 ends with the new one",
              stored and told and stored == told and next_told and next_told != told and
              games.get(1, {}).get("ids") == [told] and games.get(2, {}).get("ids") == [told, next_told] and
              (games[1]["over"] or {}).get("id") == told and (games[2]["over"] or {}).get("id") == next_told and
              last.get("id") == next_told, f"told {told} stored {stored} next {next_told} "
              f"{ {number: game['ids'] for number, game in games.items()} } last {last}")

    # C1 to C7: what the review of build A found (each fails on the server as it was before).

    def c1_broken_standby_end():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 100)
        second.fd(feed_test_endf(10, 3), 1)         # the standby's own take broke at record 10
        second.note(1, 10, "standby")
        viewer.until(lambda log: tags(log).count("RECS") == 5, 3)
        time.sleep(0.15)
        first.close()                               # the sender's socket closes, no leave
        quiet = viewer.gather(min(1.0, times["away"] * 0.4))
        check("feed C1: a standby whose own take ended with reason 3 at record 10 is no pick: when the sender's "
              "socket closes nothing is forwarded, the game is not cut to 10 records, the server waits for the sender",
              not [m for m in quiet if m.get("t") in ("fd", "fd-over", "fd-end", "fd-info")] and
              second.role("send", 0.1) is None, str(tags(quiet)))
        back = seat(room, 0, tag=first.u)
        back.fd(head, 1, key)
        order = back.role("send", 3)
        back.records(1, 100, 180)
        back.fd(feed_test_endf(180, 0), 1)
        viewer.until(has("fd-over"), 5)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed C1: the sender, back inside the wait, goes on from `next`; the watcher's game is whole (180 "
              "records, a real end)",
              order and order.get("from") == 100 and bool(game) and bytes(game["records"]) == feed_test_records(0, 180)
              and game["total"] == 180 and game["reason"] == 0 and "fd-end" not in tags(viewer.log),
              f"{order} {tags(viewer.log)}")
        # The same for an end that is a game's end (reason 0) but far below what watchers hold.
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 100)
        second.fd(feed_test_endf(100 - FEED_END_BELOW - 1, 0), 1)
        viewer.until(lambda log: tags(log).count("RECS") == 5, 3)
        time.sleep(0.15)
        first.close(leave=True)
        ended = viewer.take("fd-end", 2)
        check(f"feed C1: a standby's end more than {FEED_END_BELOW} records below `next` cannot close the game: the "
              "sender leaves and the game ends as lost at `next`, not cut to the standby's total",
              ended == {"t": "fd-end", "why": "lost", "game": 1, "total": 100} and "fd-over" not in tags(viewer.log)
              and "ENDF" not in tags(viewer.log), f"{ended} {tags(viewer.log)}")

    def c2_lying_standby_end():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        second.fd(feed_test_endf(0, 0), 1)          # "the game ended, 0 records", at once
        first.records(1, 0, 100)
        first.note(1, 100)
        frozen = noting([(first, 1, 100, "send")], viewer, "fd-over", times["end_wait"] + 1.0)
        check("feed C2: a second seat that says 'ended, 0 records' cannot end the game: the sender shows no new "
              f"records for more than the end wait ({times['end_wait']} s here) and nothing happens",
              frozen is None and "fd-info" not in tags(viewer.log) and "ENDF" not in tags(viewer.log),
              f"{frozen} {tags(viewer.log)[-4:]}")
        # A true end on the standby, while the sender HOLDS records back (decision 3): its notes say so.
        second.fd(feed_test_endf(140, 0), 1)
        held = noting([(first, 1, 140, "send")], viewer, "fd-info", times["end_wait"] + 0.8)
        check("feed C2: the standby's game truly ended and the sender holds records back (its notes say it has more "
              "than the server): no takeover while the hold is shorter than the quiet time's rule allows",
              held is None and "fd-over" not in tags(viewer.log), str(held))
        first.records(1, 100, 140)
        first.fd(feed_test_endf(140, 0), 1)
        viewer.until(has("fd-over"), 3)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed C2: the sender then sends what it held and its own end: the watcher's game is whole",
              bool(game) and bytes(game["records"]) == feed_test_records(0, 140) and game["total"] == 140 and
              game["compared"] == 0 and "fd-info" not in tags(viewer.log), str(tags(viewer.log)))

    def c4_next_game_head_early():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 60)
        viewer.until(lambda log: tags(log).count("RECS") == 3, 3)
        other_head, other_key = feed_test_head(2), "ffffffffffffffff"
        second.fd(feed_test_endf(60, 0), 1)         # the standby's game 1 ended ...
        second.fd(other_head, 2, other_key)         # ... and its game 2 began, before the sender's end came
        answer = second.take("fd-role", 0.6, lambda message: message.get("n") == 2)
        check("feed C4: a standby's HEAD of its NEXT game while this game is open is kept: the seat is not told off",
              answer is None and "fd-reset" not in tags(viewer.log)[2:], str(answer))
        first.close()
        viewer.until(has("fd-over"), 2)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed C4: the seat is still the open game's standby: the sender's socket closes and the standby's end "
              "closes the game at once (reason 0, total 60)",
              game.get("over") and game["over"].get("reason") == 0 and game["over"].get("total") == 60 and
              bytes(game["records"]) == feed_test_records(0, 60) and "fd-end" not in tags(viewer.log),
              str(tags(viewer.log)))
        back = seat(room, 0, tag=first.u)
        back.fd(other_head, 2, other_key)
        order = back.take("fd-role", 3, lambda message: message.get("n") == 2)
        told = second.take("fd-role", 3, lambda message: message.get("n") == 2)
        viewer.until(has("fd-game", lambda message: message.get("game") == 2), 3)
        check("feed C4: the kept HEAD is looked at again when the game closed: it opens game 2 (seat 0 has no socket "
              "then) and seat 0, back with the same HEAD, is its standby, not off",
              told and told.get("role") == "send" and told.get("u") == second.u and order and
              order.get("role") == "standby", f"{order} {told}")
        second.records(2, 0, 40)
        back.note(2, 40, "standby")
        viewer.until(lambda log: tags(log).count("RECS") == 5, 3)
        second.close(leave=True)
        took = back.take("fd-role", 2, lambda message: message.get("role") == "send" and message.get("n") == 2)
        check("feed C4: and it takes over game 2 when the sender leaves", took and took.get("from") == 10, str(took))
        # A HEAD that is no game's: kept through ONE game, then off.
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.records(1, 0, 20)
        second.fd(feed_test_head(8), 5, "ffffffffffffffff")
        during = second.take("fd-role", 0.5)
        first.fd(feed_test_endf(20, 0), 1)
        first.fd(feed_test_head(3), 2, key)
        after = second.take("fd-role", 2, lambda message: message.get("n") == 5)
        second.fd(feed_test_head(8), 5, "ffffffffffffffff")
        again = second.take("fd-role", 2, lambda message: message.get("n") == 5)
        viewer.until(has("fd-game", lambda message: message.get("game") == 2), 2)
        check("feed C4: a HEAD that is not the open game's and not the next game's either is kept through one game "
              "(no order), then told off; sent again it is told off again; it opens no game",
              during is None and after and after.get("role") == "off" and again and again.get("role") == "off" and
              sorted(feed_test_assemble(viewer.log)) == [1, 2], f"{during} {after} {again}")

    def c5_retake():
        other = feed_test_head_with(head, 0x08)     # a byte that two honest PCs write differently: the same game
        for name, again, have, wanted in (("other bytes", other, 60, False), ("too few records", head, 20, False),
                                          ("the same bytes and enough records", head, 60, True)):
            room = env.new_room("casual")
            first, second, viewer, _, _ = pair(room)
            first.records(1, 0, 60)
            second.note(1, 60, "standby")
            second.fd(feed_test_endf(40, 2), 1)     # the standby's take was restarted ...
            second.fd(again, 2, key)                # ... and its new take begins: the same key, records from 0
            told = second.take("fd-role", 2, lambda message: message.get("n") == 2)
            second.note(2, have, "standby")
            viewer.until(lambda log: tags(log).count("RECS") == 3, 3)
            time.sleep(0.2)
            first.fd(feed_test_endf(60, 2), 1)      # the sender's take is restarted too
            order = second.take("fd-role", 1.0, lambda message: message.get("role") == "send")
            viewer.gather(0.3)
            got = tags(viewer.log)
            if wanted:
                check(f"feed C5: a standby that began its feed anew with {name} can take over",
                      told and told.get("role") == "standby" and order and order.get("n") == 2 and
                      order.get("from") == 30 and "fd-over" not in got, f"{told} {order} {got}")
            else:
                over = feed_test_assemble(viewer.log).get(1, {}).get("over") or {}
                check(f"feed C5: a standby that began its feed anew with {name} is a standby but NO pick: the "
                      "sender's end with reason 2 is forwarded and closes the game; records of another take are "
                      "never spliced in",
                      told and told.get("role") == "standby" and order is None and over.get("reason") == 2 and
                      over.get("total") == 60 and "fd-info" not in got, f"{told} {order} {got}")

    def c6_end_past_next():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.fd(feed_test_recs(0, 60), 1)
        time.sleep(times["order_again"] + 0.1)
        first.fd(feed_test_recs(120, 60), 1)        # a gap: 60 to 119 never came
        first.fd(feed_test_endf(180, 0), 1)
        early = viewer.take("fd-over", 0.6)
        order = first.take("fd-role", 2, lambda message: message.get("role") == "send" and message.get("from") == 60)
        check("feed C6: the sender's end says 180 records and the server has 60: the end is NOT forwarded, the game "
              "stays open and the sender is ordered to send from 60",
              early is None and "ENDF" not in tags(viewer.log) and order is not None, f"{early} {order}")
        first.records(1, 60, 180, 60)
        viewer.until(has("fd-over"), 3)
        viewer.gather(0.2)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed C6: its records up to its total then close the game with the end it had sent: 180 records, one "
              "end block, the total told is what the watcher holds",
              bool(game) and bytes(game["records"]) == feed_test_records(0, 180) and not game["damaged"] and
              tags(viewer.log).count("ENDF") == 1 and (game["over"] or {}).get("total") == 180 == game["count"],
              str(tags(viewer.log)))
        # The same end from a sender that never sends the missing records: lost at `next`, after the quiet time.
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.fd(feed_test_recs(0, 60), 1)
        first.fd(feed_test_endf(180, 0), 1)
        ended = noting([(first, 1, 180, "send")], viewer, "fd-end", times["quiet"] + 2)
        check("feed C6: a sender that does not send up to the end it told: the game ends as lost at 60, never as a "
              "saved game of 180",
              ended and ended.get("why") == "lost" and ended.get("total") == 60 and "fd-over" not in tags(viewer.log),
              str(ended))

    def c7_opens_and_log():
        room = env.new_room("casual")
        first = seat(room, 0, hello=None)
        second = seat(room, 1)
        viewer = watcher(room)
        for number in range(1, 7):                  # six games opened by seat 1 alone, each ended at once
            second.fd(feed_test_head(number), number, key)
            second.take("fd-role", 3, lambda message: message.get("role") == "send")
            second.fd(feed_test_endf(0, 0), number)
            viewer.until(has("fd-over", lambda message, number=number: message.get("game") == number),
                         times["hello_wait"] + 3)
        second.fd(feed_test_head(7), 7, key)
        refusal = second.take("fd-role", 3, lambda message: message.get("n") == 7)
        first.hello()
        first.fd(head, 1, key)
        order = first.take("fd-role", 3)
        first.records(1, 0, 40)
        first.fd(feed_test_endf(40, 0), 1)
        viewer.until(has("fd-over", lambda message: message.get("game") == 7), 3)
        games = feed_test_assemble(viewer.log)
        check("feed C7: seat 1 used up the room's opens of a minute (its seventh HEAD is refused); seat 0's own HEAD "
              "is still taken: seat 0 is told to send and its game reaches the watcher",
              refusal and refusal.get("role") == "off" and order and order.get("role") == "send" and
              sorted(games) == [1, 2, 3, 4, 5, 6, 7] and bytes(games[7]["records"]) == feed_test_records(0, 40),
              f"{refusal} {order} {sorted(games)}")
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        for number in range(60):                    # the standby's HEAD again and again, and HEADs of other games
            second.fd(head, 1, key)
            second.fd(feed_test_head(9), 100 + number, "ffffffffffffffff")
        first.records(1, 0, 20)
        first.fd(feed_test_endf(20, 0), 1)
        viewer.until(has("fd-over"), 5)
        events = env.events()
        if events is not None:
            lines = [event.get("ev") for event in events if event.get("room") == room and event.get("seat") == 1]
            check("feed C7: 120 HEADs from one standby in one game write a bounded number of log lines",
                  0 < len(lines) <= 40, f"{len(lines)} lines: { {name: lines.count(name) for name in set(lines)} }")

    # P1 to P28: slice 2.

    def p1_healthiest():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.note(1, 20, p=1, rb=50, st="ok")
        second.note(1, 20, "standby", p=0, rb=70)
        first.records(1, 0, 40)
        for client in (first, second):
            client.fd(feed_test_endf(40, 0), 1)
        viewer.until(has("fd-over"), 3)
        first.fd(feed_test_head(2), 2, key)
        second.fd(feed_test_head(2), 2, key)
        orders = [client.take("fd-role", 3, lambda message: message.get("n") == 2) for client in (first, second)]
        check("feed P1: game 1 is opened by seat 0; seat 1 had fewer pauses in it: seat 1 sends game 2, seat 0 stands by",
              [(order or {}).get("role") for order in orders] == ["standby", "send"], str(orders))

    def p2_one_head():
        room = env.new_room("casual")
        first, second = seat(room, 0), seat(room, 1)
        time.sleep(0.1)
        first.fd(head, 1, key)
        first.note(1, 0)
        early = first.role(None, 0.2)
        sent = time.monotonic()
        first.note(1, 5)
        order = first.role("send", 3)
        took = time.monotonic() - sent
        check(f"feed P2: the other seat never offers its HEAD: the game opens {times['pick']} s after this seat has "
              "records, not after the longest wait",
              early is None and order and times["pick"] - 0.15 <= took <= times["pick"] + 0.4, f"{early} {order} {took:.2f}")
        second.fd(feed_test_head_with(head, 0x1A), 1, key)
        late = second.role()
        check("feed P2: a HEAD that comes after the pick is the standby's", late and late.get("role") == "standby", str(late))

    def p3_two_groups():
        room = env.new_room("casual")
        first, second = seat(room, 0), seat(room, 1)
        viewer = watcher(room)
        time.sleep(0.1)
        second.fd(feed_test_head(7), 1, key)
        mine = first.fd(head, 1, key)
        order, other = first.role("send"), second.role(None, 0.4)
        viewer.until(has("fd"), 2)
        check("feed P3: the seats offer HEADs of two games under one k: seat 0's is opened, the other seat gets no order",
              order and other is None and [m["b"] for m in viewer.log if m.get("t") == "fd"] == [mine], f"{order} {other}")
        if env.events() is not None:
            check("feed P3: the log says which bytes differ", len(logged(room, "feed_head_differs")) == 1 and
                  len(logged(room, "feed_pick_groups")) == 1, str(logged(room, "feed_head_differs")))

    def p4_struggle():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 100)
        second.note(1, 130, "standby", st="ok")
        first.note(1, 100, st="ok")
        time.sleep(0.1)
        asked = time.monotonic()
        first.note(1, 100, st="bad", q=9000)
        order = second.role("send", 2)
        took = time.monotonic() - asked
        told = first.role("standby", 2)
        info = viewer.take("fd-info", 2) or {}
        check("feed P4: the sender says it struggles and a healthy standby has as much: takeover at once, the old sender "
              "is told to rest (pause), watchers are told only 'changed'",
              order and order.get("from") == 70 and took < 0.5 and told and told.get("pause") is True and
              info.get("why") == "changed", f"{order} {took:.2f} {told} {info}")
        second.records(1, 70, 130, 60)
        # P25: the new sender struggles too, at once.
        again = noting([(first, 1, 200, "standby", {"st": "ok", "p": 1}), (second, 1, 130, "send", {"st": "bad"})], first,
                       "fd-role", 4, lambda message: message.get("role") == "send")
        waited = time.monotonic() - asked
        check(f"feed P25: two handovers for a struggle are at least {times['struggle_gap']} s apart",
              again and again.get("from") == 100 and times["struggle_gap"] - 0.2 <= waited <= times["struggle_gap"] + 1.0,
              f"{again} {waited:.2f}")
        first.records(1, 100, 180, 80)
        first.fd(feed_test_endf(180, 0), 1)
        viewer.until(has("fd-over"), 3)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed P4: the watcher's game is whole through both", bool(game) and not game["damaged"] and
              bytes(game["records"]) == feed_test_records(0, 180) and game["different"] == 0, str(tags(viewer.log)))

    def p5_lone():
        for name, other in (("the standby rests", {"st": "rest"}), ("P25: both seats struggle", {"st": "bad"}),
                            ("the standby is far behind, not only its note", {"st": "ok", "behind": 1})):
            room = env.new_room("casual")
            first, second, viewer, _, _ = pair(room)
            have = 60 if other.pop("behind", 0) else 430
            first.records(1, 0, 400, 80)
            second.note(1, have, "standby", **other)
            time.sleep(0.1)
            order = noting([(second, 1, have, "standby", other), (first, 1, 400, "send", {"st": "bad"})], second, "fd-role",
                           1.2, lambda message: message.get("role") == "send")
            first.records(1, 400, 440)
            first.gather(0.2)
            notes = [m for m in first.log if m.get("t") == "fd-note"]
            viewer.until(lambda log: tags(log).count("RECS") == 7, 2)
            check(f"feed P5: the sender struggles and nobody can take over ({name}): it is told so once (fd-note, lone "
                  "30), keeps sending and the game goes on",
                  order is None and notes == [{"t": "fd-note", "u": first.u, "n": 1, "lone": 30}] and
                  tags(viewer.log).count("RECS") == 7 and not {"fd-info", "fd-end"} & set(tags(viewer.log)),
                  f"{order} {notes} {tags(viewer.log)}")

    def p6_rest_and_stopped():
        started = {}
        for state in ("rest", "stopped"):
            room = env.new_room("casual")
            first, second, viewer, _, _ = pair(room, watch=False)
            first.records(1, 0, 100)
            started[state] = (second, time.monotonic(), feed_test_hashes(4)[4])
        found = {}
        deadline = time.monotonic() + times["rest_wait"] + 2
        while len(found) < 2 and time.monotonic() < deadline:
            for state, (second, since, proof) in started.items():
                if state not in found:
                    second.note(1, 250, "standby", st=state, **proof)
                    if second.take("fd-role", 0.12, lambda message: message.get("role") == "send"):
                        found[state] = time.monotonic() - since
        check(f"feed P6: a proven stall when the only other seat rests: it takes over after {times['rest_wait']} s; when "
              f"it has stopped: after {times['lone_wait']} s",
              all(state in found and times[wait] - 0.2 <= found[state] <= times[wait] + 1.0
                  for state, wait in (("rest", "rest_wait"), ("stopped", "lone_wait"))), str(found))

    def p6_nobody_can():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 100)
        second.note(1, 250, "off", **feed_test_hashes(4)[4])
        spared = noting([(first, 1, 100, "send"), (second, 1, 250, "off")], viewer, "fd-end", times["lone_wait"] + 1.0)
        since = time.monotonic()
        ended = noting([(second, 1, 250, "off")], viewer, "fd-end", times["standby_fresh"] + 2)
        check("feed P6: the only proof is from a seat that can never send: the game is not ended while the sender's "
              "notes arrive, and is ended as lost when they stop too",
              spared is None and ended and ended.get("why") == "lost" and time.monotonic() - since >= 0.5, f"{spared} {ended}")

    def p7b_false_proofs():
        good, bad = feed_test_hashes(40), feed_test_hashes(6, wrong_record=100)
        cases = {"one step past the sender": ([good[3], good[4]], 400),
                 "a hash past its own records": ([good[3], good[6]], 200),
                 "faster than a game": ([good[3], good[40]], 5000),
                 "another chain": ([bad[1], bad[2], bad[3], bad[6]], 400)}
        rooms = {}
        for name, (notes, have) in cases.items():
            room = env.new_room("casual")
            first, second, viewer, _, _ = pair(room)
            first.records(1, 0, 180, 60)
            for note in notes:
                second.note(1, have, "standby", **note)
            rooms[name] = (room, second, viewer)
        time.sleep(times["stall"] * 2.2)
        for name, (room, second, viewer) in rooms.items():
            viewer.gather(0.05)
            check(f"feed P7b: a silent sender and a false proof ({name}): no takeover, no end",
                  second.role("send", 0.05) is None and
                  not {"fd-info", "fd-end", "fd-over"} & (set(tags(viewer.log)) - ({"fd-info"} if name == "another chain" else set()))
                  and not [m for m in viewer.log if m.get("t") == "fd-info" and m.get("what") == "sender"],
                  str(tags(viewer.log)))

    def p9_equal_chains():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        good = feed_test_hashes(20)
        sender, other, sent = first, second, 0
        for step in range(1, 21):
            until = min(60 * step + 1, 1200)
            sender.fd(feed_test_recs(sent, until - sent), 1)
            sender.fd(feed_test_chks(60 * (step - 1), 60 * step), 1)
            sent = until
            for client in (first, second):
                client.note(1, 60 * step + 1, "send" if client is sender else "standby", **good[step])
            if step == 10:
                time.sleep(0.3)
                first.note(1, 601, "off")
                order = second.role("send", 2)
                sender, other, sent = second, first, order["from"] if order else 0
                second.fd(feed_test_recs(sent, 601 - sent), 1)
                second.fd(feed_test_chks(540, 600), 1)
                sent = 601
            time.sleep(0.3)
        second.fd(feed_test_endf(1200, 0), 1)
        viewer.until(has("fd-over"), 3)
        total = (logged(room, "feed_check_total") or [{}])[-1]
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed P9: two honest seats over 20 steps and a takeover: every step compared, no difference in inputs or "
              "state, not disputed; the sender's CHKS reach the watcher, each step once",
              (env.events() is None or (total.get("compared") == 20 and total.get("different") == 0 and
                                        total.get("state_compared") == 20 and total.get("disputed") is False)) and
              game["over"].get("disputed") is False and tags(viewer.log).count("CHKS") == 20 and not
              [m for m in viewer.log if m.get("what") == "disputed"], f"{total} {tags(viewer.log).count('CHKS')}")

    def told_disputed(viewer):
        """(the fd-info of the dispute, whether fd-state and fd-over and last said so)"""
        infos = [m for m in viewer.log if m.get("t") == "fd-info" and m.get("what") == "disputed"]
        states = [m for m in viewer.log if m.get("t") == "fd-state"]
        over = [m for m in viewer.log if m.get("t") == "fd-over"]
        return infos, (any(m["state"] == "live" and m["disputed"] for m in states), bool(over and over[-1]["disputed"]),
                       bool((states[-1].get("last") or {}).get("disputed")))

    def p10_flip():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        good = feed_test_hashes(6)
        damaged = bytearray(feed_test_records(120, 60))
        damaged[10 * FEED_TEST_RECORD + 2] ^= 1
        first.records(1, 0, 120, 60)
        first.fd(feed_test_recs(120, 60, bytes(damaged)), 1)
        first.records(1, 180, 360, 60)
        for step in range(1, 5):
            second.note(1, 361, "standby", **good[step])
        first.note(1, 361, "send", **good[3])               # it says A and sent B
        viewer.until(has("fd-info"), 2)
        late = watcher(room)
        state = late.take("fd-state", 2) or {}
        first.fd(feed_test_endf(360, 0), 1)
        second.fd(feed_test_endf(360, 0), 1)
        viewer.until(has("fd-over"), 3)
        viewer.gather(0.2)
        infos, said = told_disputed(viewer)
        check("feed P10: the sender's sent copy has one other bit in record 130: disputed (inputs, by record 180), told "
              "once; the feed goes on to the game's end and says it there too; a late watcher is told in its state",
              infos == [{"t": "fd-info", "game": 1, "what": "disputed", "why": "inputs", "record": 180}] and
              said == (True, True, True) and state.get("disputed") is True and
              feed_test_assemble(viewer.log)[1]["count"] == 360 and second.role("send", 0.1) is None, f"{infos} {said} {state}")
        if env.events() is not None:
            check("feed P10: the log says which seat, how many steps were equal before, and that the sender's own hash is "
                  "not of the bytes it sent", logged(room, "feed_disputed")[0].get("equal") == 2 and
                  logged(room, "feed_sender_says_other"), str(logged(room, "feed_disputed")))

    def p11_state():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 360, 60)
        first.fd(feed_test_chks(0, 300), 1)
        other = feed_test_hashes(5, wrong_state=130)
        for step in range(1, 5):
            second.note(1, 361, "standby", **other[step])
        viewer.until(has("fd-info"), 2)
        infos, _ = told_disputed(viewer)
        check("feed P11: the inputs are equal and the other seat's game state differs from record 130 on: disputed (state)",
              [(m["why"], m["record"]) for m in infos] == [("state", 180)], str(infos))

    def p12_p13_one_and_holes():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        good, other = feed_test_hashes(4), feed_test_hashes(4, wrong_state=200)
        first.records(1, 0, 241, 60)
        first.fd(feed_test_chks(0, 240), 1)
        for note in (good[1], good[2], good[3], other[4]):
            second.note(1, 260, "standby", **note)
        time.sleep(0.2)
        for client in (first, second):
            client.fd(feed_test_endf(241, 0), 1)
        viewer.until(has("fd-over"), 3)
        infos, said = told_disputed(viewer)
        check("feed P12: one step alone that differs does not make a game disputed", not infos and not any(said) and
              (env.events() is None or len(logged(room, "feed_mismatch_one")) == 1), f"{infos} {said}")
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        other = feed_test_hashes(5, wrong_state=130)
        first.records(1, 0, 301, 60)
        first.fd(feed_test_chks(0, 300, feed_test_entries(0, 300, leave=(75,))), 1)     # step 2 has a hole here
        for step, holes in ((1, 0), (2, 0), (3, 2), (4, 0)):                            # step 3 has holes there
            second.note(1, 310, "standby", **{**other[step], "hh": holes})
        viewer.gather(0.4)
        early, _ = told_disputed(viewer)
        time.sleep(1.1)         # a seat has five notes in a second
        second.note(1, 310, "standby", **other[5])
        viewer.until(has("fd-info"), 2)
        infos, _ = told_disputed(viewer)
        total = logged(room, "feed_state_skipped")
        check("feed P13: a step with a missing sample on either side is skipped, not a difference; the wrong state is "
              "found at the steps after it",
              not early and [(m["why"], m["record"]) for m in infos] == [("state", 240)] and
              (env.events() is None or sorted(entry["step"] for entry in total) == [2, 3]), f"{early} {infos} {total}")

    def p14_chks_layouts():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.records(1, 0, 1261, 60)
        entries = feed_test_entries(0, 60)
        bad = (feed_test_chks(0, 60, version=2), feed_test_chks(0, 50, entries[:3]), feed_test_chks(10, 70, entries),
               feed_test_chks(60, 60, []), feed_test_chks(0, 1020), feed_test_chks(0, 60, count=5),
               feed_test_chks(0, 60, entries[::-1]), feed_test_chks(0, 60, [entries[0]] * 2), feed_test_chks(60, 120, entries),
               feed_test_chks(0, 60, [struct.pack("!III", 16, 1, 1)]), feed_test_chks(1260, 1320),
               feed_test_block(b"CHKS", b"1234"))
        for block in bad:
            first.fd(block, 1)
        fine = [first.fd(feed_test_chks(0, 960), 1), first.fd(feed_test_chks(960, 1020, []), 1)]
        first.fd(feed_test_chks(0, 60), 1)      # the first copy of a step counts
        first.fd(feed_test_endf(1261, 0), 1)
        viewer.until(has("fd-over"), 3)
        blocks = [m["b"] for m in viewer.log if m.get("t") == "fd" and base64.b64decode(m["b"])[:4] == b"CHKS"]
        check(f"feed P14: {len(bad)} CHKS blocks with a bad layout are dropped, the good ones (one of them with no "
              "samples) reach the watcher once, the game is whole",
              blocks == fine and feed_test_assemble(viewer.log)[1]["count"] == 1261, str(len(blocks)))

    def p15_dispute_and_replay():
        if not env.upload:
            return
        for name in ("the upload comes after the mark", "the mark comes after the game before was uploaded late"):
            late = name != "the upload comes after the mark"
            room = env.new_room("casual")
            first, second, viewer, _, _ = pair(room)
            told = (first.welcome or {}).get("replay", {}).get("id")
            number = 1
            if late:
                first.records(1, 0, 20)
                for client in (first, second):
                    client.fd(feed_test_endf(20, 0), 1)
                viewer.until(has("fd-over"), 3)
                number = 2
                for client in (first, second):
                    client.fd(feed_test_head(2), 2, FeedRooms.feed_key(feed_test_head(2)))
                first.take("fd-role", 3, lambda message: message.get("role") == "send" and message.get("n") == 2)
            first.records(number, 0, 240, 60)
            wrong = feed_test_hashes(4, FeedRooms.feed_key(feed_test_head(2)) if late else key, wrong_record=5)
            for step in (3, 4):
                second.note(number, 241, "standby", **wrong[step])
            viewer.until(has("fd-info"), 2)
            stored = env.upload(room, 0)
            status, _, page = ask("GET", f"/replay/{stored}")
            saved = ask("POST", f"/api/replays/{stored}/save", {})[0]
            rows = {flag: {row["id"]: row.get("disputed") for row in ask("GET", f"/api/replays?limit=100{flag}")[1]}
                    for flag in ("", "&disputed=1", "&disputed=0")}
            marked = b"Disputed: the two players' games did not match" in html.unescape(page.decode()).encode()
            check(f"feed P15: a disputed game's replay ({name}): " +
                  ("the game BEFORE it is not marked by its page or its row" if late else
                   "its page, its row in the search and the filter disputed=1 say so"),
                  stored == told and status == saved == 200 and marked is not late and
                  rows[""].get(stored, "no row") is (None if late else True) and (stored in rows["&disputed=1"]) is not late and
                  (stored in rows["&disputed=0"]) is late, f"{status} {saved} {marked} {rows}")
            if late and env.events() is not None:
                check("feed P15/W3: the mark moved to the id the disputed game has now", logged_any("replay_dispute_moved", told),
                      "")

    def logged_any(event, old):
        return any(entry.get("ev") == event and entry.get("old") == old and entry.get("id") != old
                   for entry in env.events() or ())

    def p17_list():
        room = env.new_room("casual")
        first, second = seat(room, 0, hello=None), seat(room, 1, hello=None)
        first.hello(pc=3)
        second.hello(pc=3)
        viewers = [watcher(room) for _ in range(7)]
        answer = listed()
        rows = row_of(answer, 7)
        code_seen = room.encode() in answer[2]
        check("feed P17: GET /v1/watch lists the room (between games) with exactly the fields of the contract",
              answer[0] == 200 and len(rows) == 1 and set(answer[1]) - {"more"} == {"v", "full", "watching", "limit", "games"} and
              answer[1]["v"] == 1 and set(rows[0]) == {"id", "mode", "tournament", "players", "state", "game", "seconds",
                                                        "watchers", "compat", "disputed"} and
              re.fullmatch("[" + REPLAY_ID_ALPHABET + "]{10}", rows[0]["id"]) is not None and rows[0]["state"] == "between" and
              rows[0]["compat"] == 3 and len(rows[0]["players"]) == 2 and rows[0]["disputed"] is False, str(rows))
        name = rows[0]["id"] if rows else "x"
        for client in (first, second):
            client.fd(head, 1, key)
        first.role()
        state = viewers[0]
        state.until(has("fd-state", lambda message: message.get("state") == "live"), 2)
        live = state.log[-1]
        answer = listed()
        rows = row_of(answer, 7)
        replay_id = (first.welcome or {}).get("replay", {}).get("id") or "?"
        check("feed P17: the open game is live in the list, with its number and the seats' playback number; no room "
              "code and no replay id is anywhere in the reply, nor the code in any message to a watcher",
              rows and rows[0]["state"] == "live" and rows[0]["game"] == 1 and rows[0]["compat"] == 3 and
              not {"fighters", "stage", "score", "best_of"} & set(rows[0]) and      # this HEAD is no game's header
              rows[0]["id"] == name and not code_seen and room.encode() not in answer[2] and
              replay_id.encode() not in answer[2] and room not in json.dumps(state.log) and live.get("compat") == 3 and
              live.get("watching") == 7 and live.get("tournament") is False, f"{rows} {live}")
        asker = f"10.{secrets.randbelow(250)}.{secrets.randbelow(250)}.{secrets.randbelow(250)}"
        page = ask("GET", "/live/" + name, address=asker)
        over = ask("GET", "/live/" + ("A" if name[0] != "A" else "B") + name[1:], address=asker)
        by_code = ask("GET", "/live/" + room, address=asker)
        whole = ask("GET", "/spectate", address=asker)
        mine = ask("GET", "/v1/live?replay=" + replay_id, address=asker)
        not_mine = [ask("GET", "/v1/live?replay=" + other, address=asker)[0] for other in (room, name, replay_id[:-1])]
        check("feed P17: GET /v1/live gives a player's launcher the room's public id for the replay id it was told, "
              "and 404 for the room's code, the public id itself and a shortened replay id",
              mine[0] == 200 and mine[1] == {"id": name} and not_mine == [404, 404, 404], f"{mine[:2]} {not_mine}")
        check("feed P17: GET /live/<id> is the live game's page with the app's link and no room code or replay id; "
              "another id and the room's code get the 'over' page; the list page links to the game's page",
              page[0] == 200 and f'href="subspace://watch/{name}"'.encode() in page[2] and b"Game 1, " in page[2] and
              b"7 watching" in page[2] and room.encode() not in page[2] and replay_id.encode() not in page[2] and
              page[2].count(b"<script>") == 1 and b"<script" not in over[2] and
              over[0] == 404 and b'id="over"' in over[2] and b"subspace://" not in over[2] and
              by_code[0] == 404 and b"subspace://" not in by_code[2] and
              whole[0] == 200 and f'href="/live/{name}"'.encode() in whole[2] and room.encode() not in whole[2],
              f"{page[0]} {over[0]} {by_code[0]} {whole[0]} {page[2][:600]}")
        status, reply, _ = ask("POST", "/api/multiplayer/ticket", {"watch_id": name})
        path = f"{reply.get('watch')}?ticket={urllib.parse.quote(reply.get('ticket', ''))}&v=2" if reply else "/"
        by_id = FeedTestSocket(port, path)
        opened.append(by_id)
        got = by_id.take("fd-state", 2) or {}
        check("feed P17: a ticket for the list's id opens the room's feed, and nothing in the answer names the room",
              status == 200 and reply["watch"] == "/watch/" + name and room not in json.dumps(reply) and
              got.get("state") == "live", f"{status} {reply} {got}")
        crossed = []
        for wrong in (path.replace(name, room), f"/watch/{name}?ticket=nope"):
            try:
                opened.append(FeedTestSocket(port, wrong))
                crossed.append(101)
            except RuntimeError as error:
                crossed.append(int(str(error).split()[-1]))
        check("feed P17: a watch id is no room code and a room code no watch id: both 403, as any unknown id; a ticket is "
              "good only for the name it was given for",
              ask("POST", "/api/multiplayer/ticket", {"watch_id": room})[0] == 403 and
              ask("POST", "/api/multiplayer/ticket", {"watch_id": "x" * 10})[:2] ==
              (403, {"error": "This match is over or can't be watched"}) and
              ask("POST", "/api/multiplayer/ticket", {"watch_id": 5})[0] == 400 and crossed == [403, 403], str(crossed))

    WATCH_ROW_1_2_0 = {"id", "mode", "tournament", "players", "state", "game", "seconds", "watchers", "compat", "disputed"}

    def listed_row(watchers, done):
        """(the list's answer, the room's rows) once done(its row) holds; asked for five times at most."""
        for _ in range(5):
            answer = listed()
            rows = row_of(answer, watchers)
            if len(rows) == 1 and done(rows[0]):
                break
        return answer, rows

    def filled(room, count):
        """The room's two seats and `count` watchers. The seats say hello only when the watchers are there: the
        room comes into the list with its full count, and is never taken for another scenario's room, which
        row_of knows by a smaller count."""
        first, second = seat(room, 0, hello=None), seat(room, 1, hello=None)
        viewers = [watcher(room) for _ in range(count)]
        first.hello("on")
        second.hello("on")
        return first, second, viewers

    def p17c_fields():
        game = feed_test_head_game(0x21, {0: (0x15, 0), 1: (0x02, 1), 3: (0x3E, 0)})
        info = feed_head_info(game)
        fighters = FeedRooms.watch_fighters
        check("feed P17c: a HEAD's stage and characters are read from a whole PR05 header only (a CPU's too, -1 for a "
              "number no character has); anything else is None and nothing raises; the seats' characters go by the "
              "seats' ports only: ports that are not known give none, the header's order is no guess for them",
              info == {"stage": 0x21, "ports": {0: 0x15, 1: 0x02, 3: -1}} and
              all(feed_head_info(bad) is None for bad in (
                  None, b"", 5, "text", [1, 2], head, game[:200], feed_test_head_game(0x21, {0: (1, 0)}, magic=b"PR04"),
                  feed_test_head_game(0x21, {0: (1, 0)}, cut=REPLAY_HEADER_SIZE - 1))) and
              feed_head_info(feed_test_head_game(0xFFFF, {}, cut=REPLAY_HEADER_SIZE)) == {"stage": 0xFFFF, "ports": {}} and
              fighters(info, [1, 0, 3], 3) == [0x02, 0x15, -1] and fighters(info, [2, 0], 2) == [-1, 0x15] and
              fighters(info, None, 3) is None and fighters(info, None, 2) is None and
              fighters(info, [0, 1], 3) is None and fighters(None, [0, 1], 2) is None and fighters(info, [], 0) is None,
              str(info))
        room = env.new_room("casual")
        first, second, viewers = filled(room, 16)
        _, between = listed_row(16, lambda row: True)
        played = feed_test_head_game(0x21, {0: (0x15, 0), 1: (0x02, 0)})
        for client in (first, second):
            client.fd(played, 1, FeedRooms.feed_key(played))
        first.role()
        answer, rows = listed_row(16, lambda row: row["state"] == "live")
        check("feed P17c: a live game's row has 1.2.0's fields and, of its HEAD, each player's character and the stage; "
              "between games and in a casual room there is no score; no room code is in the reply",
              len(viewers) == 16 and len(between) == 1 and set(between[0]) == WATCH_ROW_1_2_0 and len(rows) == 1 and
              set(rows[0]) == WATCH_ROW_1_2_0 | {"fighters", "stage"} and rows[0]["fighters"] == [0x15, 0x02] and
              rows[0]["stage"] == 0x21 and rows[0]["players"] == ["Alice", "Bob"] and rows[0]["state"] == "live" and
              answer[1]["v"] == 1 and room.encode() not in answer[2], f"{between} {rows}")
        first.records(1, 0, 20)
        for client in (first, second):
            client.fd(feed_test_endf(20, 0), 1)
        viewers[0].until(has("fd-over"), 3)
        _, after = listed_row(16, lambda row: row["state"] == "between")
        short = feed_test_head_game(0x21, {0: (0x15, 0), 1: (0x02, 0)}, cut=0x200)
        for client in (first, second):
            client.fd(short, 2, FeedRooms.feed_key(short))
        first.take("fd-role", 3, lambda message: message.get("n") == 2)
        _, rows = listed_row(16, lambda row: row["state"] == "live")
        check("feed P17c: after the game the row has 1.2.0's fields only again, and so has a live game whose HEAD is too "
              "short for a header: it is listed all the same",
              len(after) == 1 and set(after[0]) == WATCH_ROW_1_2_0 and after[0]["state"] == "between" and len(rows) == 1 and
              set(rows[0]) == WATCH_ROW_1_2_0 and rows[0]["state"] == "live" and rows[0]["game"] == 2, f"{after} {rows}")

    def p17d_score():
        if not getattr(env, "ranked_sets", False):
            return
        room = env.new_room("ranked set")
        first, second, viewers = filled(room, 17)
        _, before = listed_row(17, lambda row: True)
        first.send({"t": "begin", "revision": 1})
        match_id = (first.take("start", 3) or {}).get("matchId")
        _, begun = listed_row(17, lambda row: "score" in row)
        for client in (second, first):
            client.send({"t": "game-report", "matchId": match_id, "id": "g1", "winner": "fa"})
        settled = first.take("game-result", 3) or {}
        answer, rows = listed_row(17, lambda row: row.get("score") == [1, 0])
        check("feed P17d: a ranked room's row has no score before its set, 0 to 0 of a best of 3 when the set began and "
              "1 to 0 after one settled game, in the order of its players; no fighters or stage between games",
              len(viewers) == 17 and len(before) == 1 and set(before[0]) == WATCH_ROW_1_2_0 and before[0]["mode"] == "ranked" and
              len(begun) == 1 and begun[0].get("score") == [0, 0] and begun[0].get("best_of") == 3 and
              settled.get("ranking") == ["fa", "fb"] and len(rows) == 1 and
              set(rows[0]) == WATCH_ROW_1_2_0 | {"score", "best_of"} and rows[0]["score"] == [1, 0] and
              rows[0]["best_of"] == 3 and rows[0]["players"] == ["Alice", "Bob"] and room.encode() not in answer[2],
              f"{before} {begun} {settled} {rows}")
        # Alice, who leads 1 to 0, leaves: the set is Bob's by forfeit. "1 - 0" would name her as ahead.
        first.send({"t": "leave"})
        final = second.take("result", LEAVE_REPORT_WAIT + 5) or {}
        _, rows = listed_row(17, lambda row: "score" not in row)
        check("feed P17d: a set that ended by a forfeit, not by its games, has no score in the list any more; the row "
              "is 1.2.0's again",
              final.get("disposition") == "forfeit" and final.get("ranking") == ["fb", "fa"] and
              len(rows) == 1 and set(rows[0]) == WATCH_ROW_1_2_0, f"{final} {rows}")

    def p17e_friends_ports():
        if not getattr(env, "friends", False):
            return
        def register(body):
            return ask("POST", "/v1/friends/open", body, "203.0.113.17")

        def room_of(body, count):
            """A With Friends room of two seats with its launcher's socket and `count` watchers; both seats said
            hello, after the watchers came (as in filled)."""
            status, reply, _ = register({"players": [{"seat": 0, "name": "Hana"}, {"seat": 1, "name": "Ivo"}],
                                         "private": False, "tournament": 0, "pc": 1, **body})
            if status != 200:
                raise RuntimeError(f"friends open {status}")
            bridge = FeedTestSocket(port, f"/friends/{reply['room']}?token={urllib.parse.quote(reply['token'])}")
            opened.append(bridge)
            bridge.take("tickets", 2)
            tag = {number: secrets.token_hex(4) for number in (0, 1)}
            viewers = [watcher(reply["room"]) for _ in range(count)]
            for number in tag:
                bridge.send({"t": "from", "seat": number,
                             "m": {"t": "fs", "hello": 1, "u": tag[number], "feed": "on", "pc": 1}})
            return reply["room"], bridge, tag, viewers

        def play(bridge, tag, raw):
            for number in tag:
                bridge.send({"t": "from", "seat": number,
                             "m": {"t": "fd", "u": tag[number], "n": 1, "k": FeedRooms.feed_key(raw),
                                   "b": base64.b64encode(raw).decode()}})
            return bridge.take("to", 3, lambda m: m["m"].get("t") == "fd-role")

        played = feed_test_head_game(0x21, {0: (0x15, 0), 1: (0x02, 0)})
        room, bridge, tag, viewers = room_of({"host_port": 1}, 18)
        order = play(bridge, tag, played)
        answer, rows = listed_row(18, lambda row: row["state"] == "live")
        check("feed P17e: a With Friends room whose host is on port 2: each name gets the character of its own port "
              "(seat 0 the one on port 2), not the header's order; no room code is in the reply",
              order and len(viewers) == 18 and len(rows) == 1 and rows[0]["mode"] == "friends" and
              rows[0]["players"] == ["Hana", "Ivo"] and rows[0].get("fighters") == [0x02, 0x15] and
              rows[0].get("stage") == 0x21 and "score" not in rows[0] and "best_of" not in rows[0] and
              room.encode() not in answer[2], f"{order} {rows}")
        # Somebody sits down during the game: the two who play keep their characters, the new one has none.
        bridge.send({"t": "seats", "players": [{"seat": 0, "name": "Hana"}, {"seat": 1, "name": "Ivo"},
                                               {"seat": 2, "name": "Kim"}]})
        _, rows = listed_row(18, lambda row: len(row["players"]) == 3)
        check("feed P17e: who sits down during a game has no character (-1) in the list, the ones who play keep theirs",
              len(rows) == 1 and rows[0]["players"] == ["Hana", "Ivo", "Kim"] and rows[0]["state"] == "live" and
              rows[0].get("fighters") == [0x02, 0x15, -1] and rows[0].get("stage") == 0x21, str(rows))
        # The new seat goes to a name one of the players has: names that repeat cannot be told apart.
        bridge.send({"t": "seats", "players": [{"seat": 0, "name": "Hana"}, {"seat": 1, "name": "Ivo"},
                                               {"seat": 2, "name": "Ivo"}]})
        _, rows = listed_row(18, lambda row: row["players"][-1:] == ["Ivo"] and len(row["players"]) == 3)
        check("feed P17e: a name that repeats after a seat changed: the row keeps its stage and has no fighters",
              len(rows) == 1 and rows[0]["players"] == ["Hana", "Ivo", "Ivo"] and rows[0]["state"] == "live" and
              "fighters" not in rows[0] and rows[0].get("stage") == 0x21, str(rows))
        # A launcher that does not say its host's port: the seats' ports are not known.
        room, bridge, tag, viewers = room_of({}, 19)
        order = play(bridge, tag, played)
        _, rows = listed_row(19, lambda row: row["state"] == "live")
        check("feed P17e: a With Friends room whose launcher gave no host port: the live row has the stage and no "
              "fighters (the header's order would put them under the wrong names)",
              order and len(viewers) == 19 and len(rows) == 1 and rows[0]["players"] == ["Hana", "Ivo"] and
              set(rows[0]) == WATCH_ROW_1_2_0 | {"stage"} and rows[0]["stage"] == 0x21, f"{order} {rows}")

    def p17f_fault():
        if not getattr(env, "watch_fault", None):
            return
        room = env.new_room("casual")
        first, second, viewers = filled(room, 20)
        played = feed_test_head_game(0x21, {0: (0x15, 0), 1: (0x02, 0)})
        for client in (first, second):
            client.fd(played, 1, FeedRooms.feed_key(played))
        first.role()
        _, good = listed_row(20, lambda row: row["state"] == "live" and "stage" in row)
        env.watch_fault(True)
        try:
            answer, rows = listed_row(20, lambda row: "stage" not in row)
        finally:
            env.watch_fault(False)
        _, again = listed_row(20, lambda row: "stage" in row)
        check("feed P17f: a fault in the list's newer fields costs those fields only: the list still answers 200 and "
              "the row is 1.2.0's; they are back when the fault is",
              len(viewers) == 20 and len(good) == 1 and good[0].get("fighters") == [0x15, 0x02] and answer[0] == 200 and
              len(rows) == 1 and set(rows[0]) == WATCH_ROW_1_2_0 and rows[0]["state"] == "live" and
              len(again) == 1 and again[0].get("stage") == 0x21, f"{good} {answer[0]} {rows} {again}")

    def p17_unlisted():
        asker = f"192.0.2.{secrets.randbelow(200)}"
        statuses = [ask("GET", "/v1/watch", address=asker)[0] for _ in range(61)]
        check("feed P17: one address may ask for the list 60 times in a minute, then 429", statuses == [200] * 60 + [429],
              str(statuses[-3:]))
        old, private = env.new_room("casual"), env.new_room("private")
        seat(old, 0, hello=None), seat(old, 1, hello=None), seat(private, 0)
        for viewer in [watcher(old) for _ in range(9)]:
            viewer.take("fd-state", 2)
        time.sleep(times["hello_wait"])
        answer = listed()
        check("feed P17: a room whose seats are all 1.2.0 (no hello) is not listed, nor is a private one",
              answer[0] == 200 and not row_of(answer, 9) and private.encode() not in answer[2], str(answer[1]))
        if getattr(env, "ranked", False):
            room = env.new_room("ranked")
            first, second = seat(room, 0), seat(room, 1, hello=None)
            second.hello(watch="off")
            viewers = [watcher(room) for _ in range(11)]
            rows = row_of(listed(), 11)
            check("feed P17: a ranked room is listed also when a player says off", len(viewers) == 11 and
                  [row["mode"] for row in rows] == ["ranked"], str(rows))

    def p27_off():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        viewers = [viewer] + [watcher(room) for _ in range(12)]
        rows = row_of(listed(), 13)
        name = rows[0]["id"] if rows else "x"
        first.records(1, 0, 40)
        viewer.until(lambda log: "RECS" in tags(log), 2)
        second.hello(watch="off")
        ended = viewer.take("fd-end", 2) or {}
        viewer.gather(1.0)
        told = first.take("feed", 2) or {}

        def refused():
            return [ask("POST", "/api/multiplayer/ticket", body)[0] for body in ({"watch": room}, {"watch_id": name})]

        now = refused()
        second.close()              # no leave: its wish stays while it is a member
        time.sleep(0.3)
        away, hidden = refused(), listed()
        check("feed P27: a player of a casual room says off with a game open: watchers get that game's end (closed) and "
              "are let go, tickets answer 403 by code and by id, the room is not listed, the seats are told accept "
              "false; the same after that player's socket dropped",
              len(viewers) == 13 and rows and ended.get("why") == "closed" and viewer.closed and now == away == [403, 403] and
              name.encode() not in hidden[2] and (told.get("feed") or {}).get("accept") is False,
              f"{rows} {ended} {viewer.closed} {now} {away} {told}")
        back = seat(room, 1, hello=None, tag=second.u)
        back.hello(watch="on")
        time.sleep(0.4)
        again = refused()
        third = listed()
        check("feed P27: it says on again: the room can be watched and is listed, under the same id",
              again == [200, 200] and name.encode() in third[2] and
              (first.take("feed", 2) or {}).get("feed", {}).get("accept") is True, f"{again}")

    def p18_watchers_max():
        if not env.tune:
            return
        rooms = [env.new_room("casual"), env.new_room("casual")]
        for room in rooms:
            seat(room, 0)
        env.tune("watchers_max=3")
        try:
            tickets = [env.watch(rooms[1])[1] for _ in range(2)]
            viewers = [watcher(rooms[0]), watcher(rooms[0]), FeedTestSocket(port, tickets[0])]
            opened.append(viewers[2])
            try:
                opened.append(FeedTestSocket(port, tickets[1]))
                attach = 101
            except RuntimeError as error:
                attach = int(str(error).split()[-1])
            status, reply, _ = ask("POST", "/api/multiplayer/ticket", {"watch": rooms[1]})
            answer = listed()[1]
            check("feed P18: --watchers-max 3 over two rooms: the 4th watcher gets 503 with 'full' at the ticket, and at "
                  "the socket when it had its ticket before; the list says full",
                  status == 503 and reply.get("full") is True and "Too many people" in reply["error"] and
                  "address" not in reply and attach == 503 and answer["full"] is True and answer["watching"] == 3 and
                  answer["limit"] == 3, f"{status} {reply} {attach} {answer}")
            viewers[0].close(leave=True)
            time.sleep(0.3)
            check("feed P18: one leaves: the next one is taken", watch_status(rooms[1]) == 200)
        finally:
            env.tune(f"watchers_max={WATCHERS_DEFAULT}")

    def p26_addresses():
        room = env.new_room("casual")
        seat(room, 0)
        net = f"10.77.{secrets.randbelow(250)}"

        def attach(address):
            status, reply, _ = ask("POST", "/api/multiplayer/ticket", {"watch": room}, address)
            if status != 200:
                return status, reply
            try:
                opened.append(FeedTestSocket(port, f"{reply['watch']}?ticket={urllib.parse.quote(reply['ticket'])}", address))
                return 101, None
            except RuntimeError as error:
                return int(str(error).split()[-1]), None

        many = [attach(f"{net}.{index}")[0] for index in range(40)]
        one = [attach("198.51.100.7") for _ in range(33)]
        check("feed P26: 40 watchers of 40 addresses behind the proxy are all in; of one address 32 are, the 33rd gets "
              "503 with 'address'; bare loopback (this test's other watchers) is not limited",
              many == [101] * 40 and [status for status, _ in one] == [101] * 32 + [503] and
              one[-1][1].get("address") is True and one[-1][1].get("full") is True, f"{many} {one[-2:]}")

    def p20_old_and_bad_fields():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 60)
        for more in ({"st": 5, "p": "x", "rb": -1, "hk": "2", "hi": 7}, {"st": "sick", "hk": 1, "hi": "XYZ", "hs": 3, "hh": 9},
                     {"st": ["ok"], "hk": 1, "hi": "0" * 16, "hs": None, "hh": True}, {"hk": 2 ** 40, "hi": "0" * 16}):
            second.note(1, 60, "standby", **more)
        time.sleep(1.1)
        second.note(1, 60, "standby", p=1)
        time.sleep(0.2)
        first.close(leave=True)
        order = second.role("send", 2)
        check("feed P20: new fields of a wrong type or range are as if they were not sent; the note counts and the seat "
              "takes over", order and order.get("from") == 30 and not
              [m for m in viewer.gather(0.2) if m.get("what") == "disputed"], str(order))

    def p22_false_end():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 100)
        second.note(1, 250, "standby", **feed_test_hashes(4)[4])
        time.sleep(0.1)
        first.fd(feed_test_endf(100, 0), 1)
        order = second.role("send", 2)
        second.records(1, 70, 180, 55)
        second.fd(feed_test_endf(180, 0), 1)
        viewer.until(has("fd-over"), 3)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed P22: the sender ends the game while the standby's hashes go on past that end: takeover; watchers see "
              "one end, the real one",
              order and order.get("from") == 70 and tags(viewer.log).count("ENDF") == 1 and game["over"]["total"] == 180 and
              bytes(game["records"]) == feed_test_records(0, 180), f"{order} {tags(viewer.log)}")
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 100)
        second.note(1, 80, "standby")
        first.fd(feed_test_endf(100, 4), 1)
        early = viewer.take("fd-over", 0.3)
        sent = time.monotonic()
        second.fd(feed_test_endf(90, 4), 1)
        over = viewer.take("fd-over", 2)
        check("feed P22: the end waits for the standby's; it comes, 10 records off: the game closes at once with the "
              "sender's end", early is None and over and over["total"] == 100 and over["reason"] == 4 and
              time.monotonic() - sent < 0.4, f"{early} {over}")
        first.fd(feed_test_head(2), 2, key)
        second.fd(feed_test_head(2), 2, key)
        first.role("send")
        first.records(2, 0, 40)
        sent = time.monotonic()
        first.fd(feed_test_endf(40, 0), 2)
        over = viewer.take("fd-over", 3)
        took = time.monotonic() - sent
        check(f"feed P22: the standby says nothing: the game closes after the hold ({times['end_hold']} s here)",
              over and over["total"] == 40 and times["end_hold"] - 0.2 <= took <= times["end_hold"] + 0.6, f"{over} {took:.2f}")

    def p28_damaged():
        damaged = feed_test_block(b"RECS", struct.pack("!II", 60, 20) + feed_test_records(60, 20)[:-1])
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 60)
        second.note(1, 90, "standby")
        first.fd(damaged, 1)
        first.fd(damaged, 1)
        early = second.role("send", 0.3)
        first.fd(damaged, 1)
        order = second.role("send", 1)
        check("feed P28: RECS that do not hold whole records are dropped; after the third the standby takes over",
              early is None and order and order.get("from") == 30 and tags(viewer.log).count("RECS") <= 3, f"{early} {order}")
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room, standby=False)
        first.records(1, 0, 60)
        for _ in range(4):
            first.fd(damaged, 1)
        first.records(1, 60, 100)
        first.fd(feed_test_endf(100, 0), 1)
        viewer.until(has("fd-over"), 3)
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed P28: from the only seat they are dropped too, and it goes on sending",
              game.get("count") == 100 and not game["damaged"] and "fd-end" not in tags(viewer.log), str(tags(viewer.log)))

    def p21_friends():
        if not getattr(env, "friends", False):
            return
        def register(body, address="203.0.113.5"):
            return ask("POST", "/v1/friends/open", body, address)

        three = [{"seat": number, "name": name} for number, name in ((0, "Hana\n"), (1, "I" * 40), (3, "Joe"))]
        bad = [register(body)[0] for body in ({}, {"players": []},
                                              {"players": three, "tournament": 4}, {"players": [{"seat": 4, "name": "x"}]},
                                              {"players": [{"seat": 0, "name": "x"}] * 2}, {"players": three, "private": 1})]
        status, reply, _ = register({"players": three, "private": False, "tournament": 0, "pc": 1, "host_port": 1})
        check("feed P21: a launcher registers its With Friends room (200, room and token); bad fields are refused (400)",
              bad == [400] * 6 and status == 200 and set(reply) == {"room", "token"}, f"{bad} {status}")
        room, path = reply["room"], f"/friends/{reply['room']}?token={urllib.parse.quote(reply['token'])}"
        try:
            FeedTestSocket(port, f"/friends/{room}?token=nope")
            refused = 101
        except RuntimeError as error:
            refused = int(str(error).split()[-1])
        bridge = FeedTestSocket(port, path)
        opened.append(bridge)
        offer = bridge.take("feed", 2) or {}
        note, tickets = bridge.take("replay", 2) or {}, (bridge.take("tickets", 2) or {}).get("tickets", {})
        check("feed P21: the launcher is told the next game's replay id and an upload ticket for each seat",
              note.get("id") and note.get("link", "").endswith("/replay/" + note["id"]) and
              set(tickets) == {"0", "1", "3"} and len(set(tickets.values())) == 3, f"{sorted(note)} {sorted(tickets)}")
        tag = {number: secrets.token_hex(4) for number in (0, 1, 3)}

        def up(number, message, on=None):
            (on or bridge).send({"t": "from", "seat": number, "m": message})

        def block(number, raw, **more):
            up(number, {"t": "fd", "u": tag[number], "n": 1, "b": base64.b64encode(raw).decode(), **more})

        def told(number, kind="fd-role", timeout=2, on=None):
            message = (on or bridge).take("to", timeout, lambda m: m.get("seat") == number and m["m"].get("t") == kind)
            return message["m"] if message else None

        for number in tag:
            up(number, {"t": "fs", "hello": 1, "u": tag[number], "feed": "on", "watch": "off", "pc": 1})
        up(0, {"t": "msg", "d": {"k": "x"}})
        viewers = [watcher(room) for _ in range(5)]
        rows = [row for row in listed()[1]["games"] if row["mode"] == "friends"]
        check("feed P21: it is listed as 'friends' with its seats' names (cut to 24, no control characters); a guest's off "
              "does nothing; a wrong token gets 403",
              len(rows) == 1 and rows[0]["players"] == ["Hana", "I" * 24, "Joe"] and rows[0]["tournament"] is False and
              rows[0]["watchers"] == 5 and (offer.get("feed") or {}).get("accept") is True and refused == 403,
              f"{rows} {offer} {refused}")
        viewers[0].until(has("fd-state"), 2)
        states = [message for message in viewers[0].log if message.get("t") == "fd-state"]
        check("feed P21: watchers are told each name's port: the host (seat 0) is on port 2, and seat 1 on port 1",
              states and states[0].get("players") == ["Hana", "I" * 24, "Joe"] and states[0].get("ports") == [1, 0, 3],
              str(states))
        block(0, feed_test_head(6), k=key)
        block(1, head, k=key)
        block(3, feed_test_head_with(head, 0x1A), k=key)
        send, standby = told(1), told(3)
        viewers[0].until(has("fd"), 2)
        opened_with = [m["b"] for m in viewers[0].log if m.get("t") == "fd"]
        check("feed P21/P3: three seats, two of them offer the same game: it wins against seat 0's; the orders come down "
              "as {to, seat, m}",
              send and send.get("role") == "send" and standby and standby.get("role") == "standby" and
              opened_with == [base64.b64encode(head).decode()], f"{send} {standby}")
        block(1, feed_test_recs(0, 60))
        up(3, {"t": "fs", "u": tag[3], "n": 1, "have": 70, "role": "standby", "q": 0})
        viewers[0].until(lambda log: "RECS" in tags(log), 2)
        bridge.send({"t": "gone", "seat": 1, "left": True})
        order = told(3)
        bridge.send({"t": "ping"})
        game = next((m for m in viewers[0].log if m.get("t") == "fd-game"), {})
        check("feed P21: a seat's game is gone: another seat takes over; ping is answered; watchers get the replay's id",
              order and order.get("role") == "send" and order.get("from") == 30 and bridge.take("pong", 2) is not None and
              game.get("id") == note.get("id") and game.get("link") == note.get("link") and
              "replay" in kinds(viewers[0].log), f"{order} {game}")
        # The launcher's socket is replaced; it says again who is there.
        second = FeedTestSocket(port, path)
        opened.append(second)
        again = second.take("feed", 2)
        second.send({"t": "seats", "players": [{"seat": 0, "name": "Hana"}, {"seat": 3, "name": "Joe"}]})
        for number in (0, 3):
            up(number, {"t": "fs", "hello": 1, "u": tag[number], "feed": "on"}, second)
        up(3, {"t": "fd", "u": tag[3], "n": 1, "k": key, "b": base64.b64encode(feed_test_head_with(head, 0x1A)).decode()},
           second)
        order = told(3, on=second)
        viewers[0].gather(0.3)
        check("feed P21: a second socket with the token takes the first one's place and the open game goes on",
              again is not None and order and order.get("role") == "send" and order.get("from") == 60 and
              not {"fd-end", "fd-over"} & set(tags(viewers[0].log)), f"{again} {order} {tags(viewers[0].log)}")
        # Seat 1, whose player left, goes to somebody else while the game is on; then a watcher comes.
        second.send({"t": "seats", "players": [{"seat": 0, "name": "Hana"}, {"seat": 1, "name": "Kim"}, {"seat": 3, "name": "Joe"}]})
        second.send({"t": "ping"})
        second.take("pong", 2)
        late = watcher(room)
        late.until(has("fd-state"), 2)
        state = next((message for message in late.log if message.get("t") == "fd-state"), {})
        check("feed P21: who comes during a game is told who played when it began, not who has the seat now",
              state.get("state") == "live" and state.get("players") == ["Hana", "I" * 24, "Joe"] and
              state.get("ports") == [1, 0, 3], str(state))
        answers = [register({"players": three, **more}) for more in ({}, {"host_port": 4}, {"host_port": True}, {}, {}, {})]
        codes, silent = [answer[0] for answer in answers], []
        for answer in answers[:3]:
            old = watcher(answer[1]["room"]) if answer[0] == 200 else None
            if old:
                old.until(has("fd-state"), 2)
            state = next((message for message in old.log if message.get("t") == "fd-state"), None) if old else None
            silent.append(bool(state) and "ports" not in state and len(state["players"]) == 3)
        check("feed P21: no host port, or a bad one: the room opens and its watchers get names without ports",
              silent == [True] * 3, str(silent))
        check("feed P21: one address has at most 4 open rooms and 6 registrations a minute (429)",
              codes == [200] * 3 + [429] * 3, str(codes))
        if getattr(env, "friends_lost", None):
            env.friends_lost(0.5)
            try:
                second.close()
                viewers[0].until(has("fd-state", lambda message: message.get("state") == "closed"), 3)
                viewers[0].gather(0.4)
                check("feed P21: the launcher stays away too long: the room closes, its watchers are let go, its token is "
                      "no longer good", viewers[0].closed and "fd-end" in tags(viewers[0].log) and
                      watch_status(room) == 403, f"{tags(viewers[0].log)} {viewers[0].closed} {watch_status(room)}")
            finally:
                env.friends_lost(FRIENDS_LOST_SECONDS)

    # P29 to P37: what the review of slice 2 found (each fails on the server as it was before).

    def p29_note_lag():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 240, 60)
        second.note(1, 185, "standby", st="ok")         # in step: its note is most of a second old
        time.sleep(0.1)
        first.note(1, 240, st="bad")
        order = second.role("send", 1)
        first.gather(0.2)
        check("feed P29: the sender struggles and the healthy standby's last note is 55 records behind `next`, as a "
              "note a second old is: it takes over, and nobody is told that the sender is alone",
              order and order.get("from") == 210 and "fd-note" not in kinds(first.log), f"{order} {kinds(first.log)}")

    def p30_false_key():
        false = "f" * 16
        good = feed_test_hashes(6)

        def lying():
            room = env.new_room("casual")
            first, second = seat(room, 0), seat(room, 1)
            viewer = watcher(room)
            time.sleep(0.1)
            second.fd(head, 1, key)
            first.fd(head, 1, false)            # the right HEAD under another key
            return room, first, second, viewer, first.role("send")

        room, first, second, viewer, order = lying()
        forged = bytearray(feed_test_records(60, 60))
        forged[2] ^= 1
        first.records(1, 0, 60)
        first.fd(feed_test_recs(60, 60, bytes(forged)), 1)
        first.records(1, 120, 240, 60)
        for step in (1, 2, 3):
            second.note(1, 241, "standby", **good[step])
        viewer.until(has("fd-info"), 2)
        infos, _ = told_disputed(viewer)
        check("feed P30: the opener gives its HEAD a false k and forges a record: the other seat is still a witness and "
              "the game is disputed (inputs)", order and [(m["why"], m["record"]) for m in infos] == [("inputs", 120)],
              f"{order} {infos}")
        room, first, second, viewer, order = lying()
        first.records(1, 0, 200, 50)
        second.note(1, 201, "standby", **good[3])
        order = noting([(first, 1, 200, "send"), (second, 1, 400, "standby", good[6])], second, "fd-role",
                       times["stall"] + 2, lambda message: message.get("role") == "send")
        check("feed P30: such an opener that stops sending is replaced on the other seat's proof",
              order and order.get("from") == 170, str(order))
        room, first, second, viewer, order = lying()
        first.records(1, 0, 200, 50)
        second.note(1, 400, "standby", **good[3])
        second.note(1, 400, "standby", **good[6])
        time.sleep(0.1)
        first.fd(feed_test_endf(200, 0), 1)
        order = second.role("send", 2)
        check("feed P30: and its false end does not close the game", order and order.get("from") == 170 and
              "ENDF" not in tags(viewer.log), f"{order} {tags(viewer.log)}")

    def p31_wrong_block_hash():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 60)
        second.note(1, 90, "standby")
        first.fd(feed_test_spoiled(feed_test_chks(0, 60)), 1)
        good = first.fd(feed_test_chks(0, 60), 1)
        for _ in range(2):
            first.fd(feed_test_spoiled(feed_test_recs(60, 20)), 1)
        early = second.role("send", 0.3)
        first.fd(feed_test_spoiled(feed_test_recs(60, 20)), 1)
        order = second.role("send", 1)
        second.records(1, 30, 120, 30)
        second.fd(feed_test_endf(120, 0), 1)
        viewer.until(has("fd-over"), 3)
        late = [message["b"] for message in viewer.log if message.get("t") == "fd"]
        wrong = [text for text in late if not FeedRooms.feed_sound(base64.b64decode(text))]
        game = feed_test_assemble(viewer.log).get(1, {})
        check("feed P31: right records and right samples with a wrong hash behind the block, at which a watcher would end "
              "the game: none reaches a watcher, the third of the RECS brings the takeover, the game is whole",
              early is None and order and order.get("from") == 30 and not wrong and good in late and
              bytes(game.get("records", b"")) == feed_test_records(0, 120) and not game["damaged"], f"{early} {order} {wrong}")
        room = env.new_room("casual")
        first, second = seat(room, 0), seat(room, 1, "off")
        viewer = watcher(room)
        time.sleep(0.1)
        first.fd(feed_test_spoiled(head), 1, key)
        none = first.role(None, 0.4)
        first.fd(head, 1, key)
        order = first.role("send", 2)
        first.records(1, 0, 40)
        first.fd(feed_test_spoiled(feed_test_endf(40, 0)), 1)
        quiet = viewer.gather(0.4)
        first.fd(feed_test_endf(40, 0), 1)
        over = viewer.take("fd-over", 2)
        check("feed P31: a HEAD or an end with a wrong hash is dropped; the right one that follows counts",
              none is None and order and "ENDF" not in tags(quiet) and "fd-over" not in tags(quiet) and over and
              over["total"] == 40 and tags(viewer.log).count("HEAD") == 1, f"{none} {order} {tags(viewer.log)}")

    def p32_trickle():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        good = feed_test_hashes(10)
        first.records(1, 0, 200, 50)
        second.note(1, 201, "standby", **good[3])
        at, begun, order = 200, time.monotonic(), None
        while order is None and time.monotonic() - begun < 3 * times["stall"] + 1:
            first.fd(feed_test_recs(at, 1), 1)          # never silent for the stall time
            first.note(1, at + 1, st="ok")
            second.note(1, 601, "standby", **good[10])
            at += 1
            order = second.role("send", times["stall"] * 0.3)
        took = time.monotonic() - begun
        check("feed P32: a sender that sends one record now and then while the other seat's hashes prove the game far "
              "ahead is replaced like one that stopped", order and times["stall"] - 0.3 <= took <= times["stall"] + 1.2,
              f"{order} {took:.2f}")
        # The same lead, with records coming at a game's speed: nobody's fault.
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 200, 50)
        second.note(1, 201, "standby", **good[3])
        begun, at = time.monotonic(), 200
        while time.monotonic() - begun < 2.5 * times["stall"]:
            until = 200 + int(66 * (time.monotonic() - begun))
            if until > at:
                first.fd(feed_test_recs(at, until - at), 1)
                at = until
            if at // 60 + 5 <= 10:
                second.note(1, 601, "standby", **good[at // 60 + 5])
            time.sleep(0.25)
        check("feed P32: a sender that is behind and sends at a game's speed keeps its place",
              second.role("send", 0.1) is None and "fd-info" not in tags(viewer.gather(0.2)), str(at))

    def p33_unknown_tags():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        for _ in range(4):
            first.fd(feed_test_block(b"JUNK", bytes(env.cap // 4)), 1)      # together more than the game's cap
        first.records(1, 0, 60)
        first.fd(feed_test_endf(60, 0), 1)
        second.fd(feed_test_endf(60, 0), 1)
        viewer.until(has("fd-over"), 3)
        got = tags(viewer.log)
        check("feed P33: blocks with an unknown tag are neither forwarded nor counted against the game's cap",
              "JUNK" not in got and "fd-end" not in got and got.count("RECS") == 3 and "fd-over" in got, str(got))

    def p34_second_player_awaited():
        if not getattr(env, "friends", False):
            return          # only the production server knows who is still to come
        room = env.new_room("casual")
        first = seat(room, 0)
        first.fd(head, 1, key)
        first.note(1, 100)
        viewers = [watcher(room) for _ in range(14)]
        time.sleep(max(times["hello_wait"], times["pick_most"]) + 0.2)
        alone = row_of(listed(), 14)
        order = first.role(None, 0.1)
        second = seat(room, 1, hello=None)
        early = row_of(listed(), 14) if times["hello_wait"] > 1.2 else []
        second.hello()
        order_then = first.role("send", 2)
        both = row_of(listed(), 14)
        check("feed P34: one player of a casual match is in, hello and HEAD said: the room is not on the list and no game "
              "is opened until the other player came in too", not alone and order is None and not early and order_then and
              len(both) == 1, f"{alone} {order} {early} {order_then} {both}")
        room = env.new_room("casual")
        first = seat(room, 0)
        viewers = [watcher(room) for _ in range(15)]
        before = row_of(listed(), 15)
        seat(room, 1, hello=None).hello(watch="off")
        time.sleep(0.2)
        seen = listed()
        check("feed P34: when that player then says off, its name was never on the list",
              len(viewers) == 15 and not before and not row_of(seen, 15) and watch_status(room) == 403, f"{before}")

    def p35_off_then_left():
        room = env.new_room("casual")
        first, second = seat(room, 0), seat(room, 1, hello=None)
        second.hello(watch="off")
        time.sleep(0.3)
        shut = watch_status(room)
        second.close(leave=True)
        time.sleep(max(times["hello_wait"], 0.4) + 0.2)
        after = watch_status(room)
        listed()
        opened_again = first.take("feed", 0.3, lambda message: message["feed"].get("accept") is True)
        check("feed P35: the player who said off leaves the casual room: it stays hidden (403, no accept true), for its "
              "row would still name that player", shut == after == 403 and opened_again is None,
              f"{shut} {after} {opened_again}")
        if env.events() is not None:
            check("feed P35: and it was never listed", not logged(room, "watch_listed"), str(logged(room, "watch_listed")))
        back = seat(room, 1, hello=None)
        back.hello(watch="on")
        time.sleep(0.3)
        check("feed P35: only that player's own 'on' shows it again", watch_status(room) == 200)

    def p36_long_stall():
        room = env.new_room("casual")
        first, second, viewer, _, _ = pair(room)
        first.records(1, 0, 200, 50)
        good = feed_test_hashes(10)
        begun, order, sent = time.monotonic(), None, 0
        steps = (3, 5, 6, 7, 8, 9, 10)          # more steps than the server keeps of a seat here (proofs=4)
        while order is None and time.monotonic() - begun < times["rest_wait"] + 2:
            second.note(1, 601, "standby", st="rest", **good[steps[min(sent, len(steps) - 1)]])
            sent += 1
            order = second.role("send", 0.25)
        took = time.monotonic() - begun
        check(f"feed P36: a proven stall whose witness only rests, longer than its hashes are kept: the proof still holds "
              f"when the wait ({times['rest_wait']} s here) is over", order and order.get("from") == 170 and
              times["rest_wait"] - 0.3 <= took <= times["rest_wait"] + 1.0, f"{order} {took:.2f}")

    def p37_false_compat():
        found = []
        for numbers in ((999999, 1), (1, 999999), (1, 1)):
            room = env.new_room("casual")
            first, second = seat(room, 0, hello=None), seat(room, 1, hello=None)
            first.hello(pc=numbers[0])
            second.hello(pc=numbers[1])
            time.sleep(0.2)
            viewer = watcher(room)
            between = viewer.take("fd-state", 2) or {}
            for client in (first, second):
                client.fd(head, 1, key)
            game = viewer.take("fd-game", 2) or {}
            found.append((between.get("compat"), game.get("compat")))
        check("feed P37: seats that say different playback numbers give the room and its game the number 0 (unknown, which "
              "every watcher plays): one seat's 999999 locks nobody out; the same number from both is told",
              found == [(0, 0), (0, 0), (1, 1)], str(found))

    # P38: accounts and friends (2026-12-24). "Disallow Spectators" hides a room from the list, and
    # from nothing else: a hello's "watch":"unlisted", and "unlisted" of POST /v1/friends/open.

    def p38_disallow_spectators():
        def by_code(code):
            return ask("POST", "/api/multiplayer/ticket", {"watch": code})[0]

        room, shown = env.new_room("casual"), env.new_room("casual")
        first, second = seat(room, 0, hello=None), seat(room, 1)
        first.hello(watch="unlisted")
        seat(shown, 0), seat(shown, 1)
        offer = (first.welcome or {}).get("feed") or {}
        viewers = [watcher(room) for _ in range(21)]
        others = [watcher(shown) for _ in range(22)]
        state = viewers[0].take("fd-state", 2)
        time.sleep(times["hello_wait"])
        answer = listed()
        said = env.events() is None or logged(room, "watch_unlisted_said")
        check("feed P38: the offer says unlisted 1; a casual room whose player says watch unlisted is fed (accept true) "
              "and watched by its code, and is not in the list, where a room beside it is",
              offer.get("unlisted") == 1 and offer.get("accept") is True and state is not None and len(viewers) == 21 and
              len(others) == 22 and len(row_of(answer, 22)) == 1 and not row_of(answer, 21) and by_code(room) == 200 and
              said, f"{offer} {state} {row_of(answer, 22)} {row_of(answer, 21)} {by_code(room)} {bool(said)}")
        second.fd(head, 1, key)
        first.fd(head, 1, key)
        fed = viewers[0].until(has("fd"), 3)
        first.close(leave=True)
        time.sleep(0.4)
        after = listed()
        check("feed P38: its game reaches its watchers; the player who said unlisted leaves and the room stays out of "
              "the list", fed and not row_of(after, 21) and len(row_of(after, 22)) == 1,
              f"{fed} {row_of(after, 21)} {tags(viewers[0].log)}")
        second.hello(watch="off")
        ended = viewers[1].take("fd-end", 3)
        viewers[1].gather(0.5)
        check("feed P38: another player's off still wins: the watchers are let go and the code answers 403",
              ended is not None and viewers[1].closed and by_code(room) == 403, f"{ended} {viewers[1].closed}")
        if getattr(env, "ranked", False):
            ranked = env.new_room("ranked")
            seat(ranked, 0, hello=None).hello(watch="unlisted")
            seat(ranked, 1)
            crowd = [watcher(ranked) for _ in range(23)]
            time.sleep(times["hello_wait"])
            rows = row_of(listed(), 23)
            check("feed P38: a ranked room is listed also when a player says unlisted", len(crowd) == 23 and
                  [row["mode"] for row in rows] == ["ranked"], str(rows))
        if not getattr(env, "friends", False):
            return

        def register(body):
            return ask("POST", "/v1/friends/open", body, "203.0.113.38")

        def bridge_of(reply):
            bridge = FeedTestSocket(port, f"/friends/{reply['room']}?token={urllib.parse.quote(reply['token'])}")
            opened.append(bridge)
            return bridge, (bridge.take("feed", 2) or {}).get("feed") or {}

        two = [{"seat": 0, "name": "Una"}, {"seat": 1, "name": "Vic"}]
        bad = register({"players": two, "unlisted": 1})[0]
        status, reply, _ = register({"players": two, "private": True, "unlisted": True})
        _, old, _ = register({"players": two, "private": True})
        _, cup, _ = register({"players": two, "private": True, "unlisted": True, "tournament": 3})
        bridge, offer = bridge_of(reply)
        _, old_offer = bridge_of(old)
        for number in (0, 1):
            bridge.send({"t": "from", "seat": number,
                         "m": {"t": "fs", "hello": 1, "u": secrets.token_hex(4), "feed": "on", "pc": 1}})
        crowd = [watcher(reply["room"]) for _ in range(24)]
        time.sleep(times["hello_wait"])
        answer = listed()
        check("feed P38: a With Friends room opened with private and unlisted (an app with the one box, checked) is fed "
              "and watched by its code and is not in the list; the reply says unlisted true; with private alone it is "
              "as before (not fed, no unlisted in the reply, 403 by its code); a tournament's room is never unlisted; "
              "unlisted that is no true or false is refused (400)",
              bad == 400 and status == 200 and reply.get("unlisted") is True and set(old) == {"room", "token"} and
              cup.get("unlisted") is False and offer.get("accept") is True and offer.get("unlisted") == 1 and
              old_offer.get("accept") is False and len(crowd) == 24 and not row_of(answer, 24) and
              reply["room"].encode() not in answer[2] and by_code(old["room"]) == 403,
              f"{bad} {status} {sorted(reply)} {sorted(old)} {cup.get('unlisted')} {offer} {old_offer} "
              f"{row_of(answer, 24)} {by_code(old['room'])}")

    bodies = locals()
    for name, body, _ in FEED_SCENARIOS:
        if name in wanted:
            scenario(name, bodies[body])


# (its numbers, the function in feed_protocol_scenarios, whether it changes the whole server and runs alone).
# The longest first: four run at a time.
FEED_SCENARIOS = (
    ("P9", "p9_equal_chains", False), ("P17 P20b", "p17_list", False), ("B1 B2 B3 B19 B22", "b1_legacy_and_three_games", False),
    ("P27", "p27_off", False), ("B18", "b18_room_empties", False), ("B18c", "b18_lost_player", False),
    ("P21", "p21_friends", False),
    ("B11", "b11_no_standby", False), ("P6b", "p6_nobody_can", False), ("B6b B7 P7", "b6b_b7_no_takeover", False),
    ("C7", "c7_opens_and_log", False), ("P5", "p5_lone", False), ("C2", "c2_lying_standby_end", False),
    ("C1", "c1_broken_standby_end", False), ("C4", "c4_next_game_head_early", False), ("C5", "c5_retake", False),
    ("C6", "c6_end_past_next", False), ("B24 P23", "b24_garbage_seat1", False), ("B25", "b25_frozen_sender", False),
    ("B15 P24", "b15_conflict", False), ("P7b", "p7b_false_proofs", False), ("P6", "p6_rest_and_stopped", False),
    ("P4 P25", "p4_struggle", False), ("P26", "p26_addresses", False), ("P17b", "p17_unlisted", False),
    ("P17c", "p17c_fields", False), ("P17d", "p17d_score", False),
    ("B4", "reference_game", False), ("B5 B9", "b5_host_drop", False), ("B6 P8", "b6_quiet_sender", False),
    ("B8", "b8_straddle_gap", False), ("B10", "b10_socket_replaced", False), ("B12", "b12_standby_ended", False),
    ("B13", "b13_sender_end_reasons", False), ("resign", "resign", False), ("B14", "b14_old_seat0", False),
    ("B16", "b16_stale_and_new_process", False), ("B17", "b17_cap", False), ("B20", "b20_malformed", False),
    ("B21 P19", "b21_watchers", False), ("B23", "b23_seat1_first", False), ("B26", "b26_not_fed", False),
    ("B27", "b27_end_before_reset", False), ("B28", "b28_limits", False), ("B2b", "b2b_late_upload", False),
    ("P1", "p1_healthiest", False), ("P2", "p2_one_head", False), ("P3", "p3_two_groups", False),
    ("P10", "p10_flip", False), ("P11", "p11_state", False), ("P12 P13", "p12_p13_one_and_holes", False),
    ("P14", "p14_chks_layouts", False), ("P15", "p15_dispute_and_replay", False), ("P20", "p20_old_and_bad_fields", False),
    ("P22", "p22_false_end", False), ("P28", "p28_damaged", False), ("P29", "p29_note_lag", False),
    ("P30", "p30_false_key", False), ("P31", "p31_wrong_block_hash", False), ("P32", "p32_trickle", False),
    ("P33", "p33_unknown_tags", False), ("P34", "p34_second_player_awaited", False), ("P35", "p35_off_then_left", False),
    ("P36", "p36_long_stall", False), ("P37", "p37_false_compat", False),
    ("P38", "p38_disallow_spectators", False),
    ("B28b", "b28_total_cap", True), ("P18", "p18_watchers_max", True),
    # After the others: P21 counts the list's With Friends rooms, and a fault is the whole server's.
    ("P17e", "p17e_friends_ports", True), ("P17f", "p17f_fault", True))


def feed_protocol_events(env):
    """After all of them: no fault was logged, and every event they cause is in the log."""
    events, check = env.events(), env.check
    if events is not None:
        faults = [event for event in events if event.get("ev") in ("feed_fault", "feed_tick_fault")]
        check("feed B20: the server logged no feed fault and no tick fault in all of this", not faults, str(faults[:3]))
        seen = {event.get("ev") for event in events}
        wanted = {"feed_hello", "feed_head", "feed_head_again", "feed_head_stale",
                  "feed_head_conflict", "feed_standby", "feed_standby_end", "feed_role",
                  "feed_takeover", "feed_gap", "feed_straddle", "feed_repeats", "feed_unasked", "feed_resigned", "feed_sender_gone",
                  "feed_sender_back", "feed_end_held", "feed_head_kept", "feed_head_kept_now", "feed_retake", "feed_server_end", "feed_game_closed", "feed_open_refused",
                  "feed_room_empty", "feed_not_fed",
                  "feed_offer_head", "feed_pick", "feed_pick_groups", "feed_pick_late", "feed_head_differs", "feed_health_kept",
                  "feed_struggle", "feed_lone", "feed_seat_state", "feed_silent", "feed_stall_proof", "feed_stall_wait",
                  "feed_stall_over", "feed_stall_lost", "feed_stall_spared", "feed_proof_refused", "feed_end_kept",
                  "feed_end_false", "feed_progress", "feed_witness", "feed_hash_bad", "feed_check_ok", "feed_state_skipped",
                  "feed_chain", "feed_mismatch", "feed_mismatch_one", "feed_sender_says_other", "feed_recs_refused",
                  "feed_chks_refused", "feed_check_total", "feed_disputed", "feed_kept_opens", "feed_compat",
                  "feed_compat_mixed", "feed_offer_changed", "watch_id_made", "watch_listed", "watch_hidden",
                  "watch_off_said", "watcher_attached", "feed_key_wrong", "feed_tag_unknown", "feed_bad"}
        check("feed: every event of the plan's lists that these tests can cause was logged", wanted <= seen,
              str(sorted(wanted - seen)))


def feed_self_test(server, site, only=""):
    """The feed's black-box tests against this server, with its feed times shortened, then the
    watcher socket's own limits and the room's removal."""
    rooms = server.rooms
    events = []
    plain_log = rooms.feed_log

    def keep(event, **fields):
        events.append({"ev": event, **fields})
        plain_log(event, **fields)

    def post(body):
        request = urllib.request.Request(site + "/api/multiplayer/ticket", json.dumps(body).encode(),
                                         {"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(request, timeout=3) as response:
                return json.load(response)
        except urllib.error.HTTPError as error:
            return {"status": error.code}

    made = []
    results = []

    def new_room(mode):
        room = f"feedt{len(made)}"
        made.append(room)
        if mode == "ranked set":    # a ranked room whose set can be played: a trial set, no rating moves
            rooms.add_match(room, ("fa", "Alice"), ("fb", "Bob"), "ranked", {"fa": 1, "fb": 2}, (), {"fa": 1000, "fb": 1000})
        else:
            rooms.add_match(room, ("fa", "Alice"), ("fb", "Bob"), mode)
        return room

    def room_path(room, index):
        return f"/room/{room}?ticket={urllib.parse.quote(post({'room': room, 'player_id': ('fa', 'fb')[index]})['ticket'])}"

    def watch_path(room):
        reply = post({"watch": room})
        if "ticket" not in reply:
            return reply.get("status", 0), None
        return 200, f"{reply['watch']}?ticket={urllib.parse.quote(reply['ticket'])}&v=2"

    def check(name, passed, detail=""):
        results.append((name, bool(passed), detail))
        if not passed:
            print(f"FAIL: {name} [{detail}]", flush=True)

    def watch_fault(on):
        """The hook the list's newer fields ask raises (on), or is the class's own again."""
        def broken(room):
            raise RuntimeError("the self-test's fault")
        if on:
            rooms.feed_set_score = broken
        else:
            vars(rooms).pop("feed_set_score", None)

    saved = (dict(rooms.feed_times), rooms.feed_cap)
    rooms.feed_log = keep
    rooms.feed_settings(FEED_TEST_TIMES)
    try:
        feed_protocol_test(argparse.Namespace(
            port=server.server_port, new_room=new_room, room_path=room_path, watch=watch_path,
            times=rooms.feed_times, cap=rooms.feed_cap, check=check, events=lambda: list(events),
            tune=rooms.feed_settings, upload=None, only=only, ranked=True, ranked_sets=True, friends=True,
            watch_fault=watch_fault,
            friends_lost=lambda seconds: setattr(rooms, "friends_lost_seconds", seconds)))
    finally:
        rooms.feed_times, rooms.feed_cap = saved
        rooms.feed_proofs_kept = FEED_PROOFS_KEPT
        rooms.feed_log = plain_log
    failed = [name for name, passed, _ in results if not passed]
    assert not failed, failed
    if not only:
        watcher_self_test()
    if only:
        return print(f"PASS: live feed v2, only {only}: {len(results)} black-box checks")
    with rooms.lock:
        assert rooms.feed_total == 0, rooms.feed_total
    print(f"PASS: live feed v2, {len(results)} black-box checks (B1 to B28, P1 to P28): one sender and old watchers, the "
          "next games followed, standby and takeover on a closed socket, on silence, on leave and on a resigned or "
          "ended sender, the splice by record number equal to an undisturbed feed byte for byte, the old sender "
          "back, a garbage second seat, stale and repeated HEADs, caps and limits, room closed; the sender "
          "picked by health, handover for a struggle and for a proven stall, false proofs and false ends, hashes "
          "and disputes, the public list, hidden rooms, watcher limits, With Friends")

    room = "feedroom"
    rooms.add_match(room, ("fa", "Alice"), ("fb", "Bob"))

    def fd(block):
        return {"t": "fd", "b": base64.b64encode(block).decode()}

    def watch(backlog):
        reply = post({"watch": room, "dev": ""})
        client = TestClient(site, f"{reply['watch']}?ticket={urllib.parse.quote(reply['ticket'])}")
        state = client.receive()
        assert state["t"] == "fd-state" and state["state"] == "live" and state["players"] == ["Alice", "Bob"], state
        assert client.receive()["t"] == "fd-game"
        assert [client.receive() for _ in backlog] == backlog
        with rooms.lock:
            return client, rooms.watchers[room][-1]

    def closed(client, wanted=None):
        seen = []
        try:
            while True:
                seen.append(client.receive().get("t"))
        except (EOFError, OSError):
            pass
        assert wanted is None or wanted in seen, seen
        client.close()

    def until(condition):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            with rooms.lock:
                if condition():
                    return
            time.sleep(0.02)
        raise AssertionError("the server did not reach the expected state")

    players = [TestClient(site, f"/room/{room}?ticket={urllib.parse.quote(post({'room': room, 'player_id': player})['ticket'])}")
               for player in ("fa", "fb")]
    for client in players:
        assert client.receive("welcome")["feed"] == {"v": 2, "accept": True, "quiet": 5, "elect": 1, "hash": 60,
                                                    "chks": 15, "unlisted": 1}
    assert post({"watch": "x" * 16000})["status"] == 400 and post({"watch": 5})["status"] == 400
    assert post({"watch": "nosuchroom"})["status"] == 403
    game = [fd(feed_test_head(2)), fd(feed_test_recs(0, 20)), fd(feed_test_recs(20, 18))]
    for message in game:
        players[0].send(message)
    players[0].send({"t": "ping", "at": 1})
    assert players[0].receive("pong")["at"] == 1
    # A watcher that comes during the game gets what is stored of it.
    late, watcher = watch(game)
    late.send({"t": "ping"})
    assert late.receive("pong")["at"] is None
    late.send({"t": "ping", "at": "x" * 5000})
    assert late.receive("pong")["at"] is None
    late.send({"t": "ping", "at": 7})
    assert late.receive("pong")["at"] == 7
    # Pongs count against the unsent limit like feed blocks.
    with watcher.cond:
        watcher.limit = 0
    late.send({"t": "ping", "at": 8})
    closed(late)
    until(lambda: room not in rooms.watchers)
    # A watcher that is not heard from is removed.
    quiet, watcher = watch(game)
    with watcher.cond:
        watcher.idle = 0.3
        watcher.cond.notify()
    closed(quiet)
    until(lambda: room not in rooms.watchers)
    # The open game's first version is stored while its feed is live (38 records here): the game keeps
    # the id. A late replay of the game before, a first version or not, moves it to the new id.
    moves = []
    rooms.feed_replay_note = lambda code: {"id": "next", "link": "/replay/next"}
    rooms.feed_dispute_moved = lambda *move: moves.append(move)
    try:
        with rooms.lock:
            feed = rooms.feeds[room]
            before = {name: feed[name] for name in ("id", "link", "prev_pending", "live_stored", "disputed")}
            assert feed["state"] == "live" and feed["next"] == 38, feed["next"]
            for early, wanted in ((40, ("this", False, True)), (FEED_EARLY_BEHIND + 38, ("this", False, True)),
                                  (FEED_EARLY_BEHIND + 39, ("next", False, False)), (None, ("next", False, False))):
                feed.update(id="this", link="/replay/this", prev_pending=True, live_stored=False, disputed=True)
                moves.clear()
                rooms.feed_replay_stored(room, "this", early)
                assert (feed["id"], feed["prev_pending"], feed["live_stored"]) == wanted, (early, feed["id"])
                assert moves == ([] if wanted[0] == "this" else [("this", "next", False)]), (early, moves)
            feed.update(before)
    finally:
        del rooms.feed_replay_note, rooms.feed_dispute_moved
    # Room removal: the feed, its watchers and every ticket of the room go.
    last, watcher = watch(game)
    for client in players:
        client.close()
    until(lambda: not any(code == room for code, _ in rooms.sockets))
    with rooms.lock:
        rooms.touched[room] -= ROOM_IDLE_SECONDS + 1
    rooms.sweep()
    closed(last, "fd-end")
    with rooms.lock:
        assert room not in rooms.matches and room not in rooms.feeds and room not in rooms.watchers
        assert room not in rooms.watch_tokens and rooms.feed_total == 0
        assert not any(owner[0] == room for owner in rooms.tickets.values())
        assert not any(key[0] == room for key in rooms.feed_hellos)
    assert post({"watch": room})["status"] == 403
    print("PASS: feed backlog of an open game, watch ticket checks, small pongs, pong limit, "
          "idle watcher removed, a first version stored under its own live feed keeps the game's id, "
          "room removal drops the feed, its watchers and its tickets")

def test_replay_file(names, characters, stage=0x01, seconds=95, mode=2, unfinished=False, frames=None, kind=0,
                     early=False, winners=1, colours=(0, 0, 0, 0)):
    """A small .sse as the game lays it out, its replay data stored unpacked. unfinished: a game
    that was cut short, as ReplayCapture.cpp marks it (result kind 2, bit 0x40 of the trailer's
    second byte, no winners, stocks -1), of `frames` frames. kind 2 alone is a "no contest";
    early: a first version, which stops at game set (the bit on a win or a draw)."""
    body = bytearray(REPLAY_HEADER_SIZE + 0x40)
    body[0:4] = b"PR05"
    body[0x06:0x08] = struct.pack(">H", seconds * 60 if frames is None else frames)
    body[0x18 + 0x1A:0x18 + 0x1C] = struct.pack(">H", stage)
    for port in range(4):
        p = 0x18 + 0x98 + port * 0x5C
        body[p:p + 2] = bytes([characters[port], 0]) if port < len(characters) else b"\x3e\x03"
        body[p + 0x06], body[p + 0x0B] = colours[port], port
    raw = bytes(REPLAY_PAYLOAD_PAD) + bytes(body)
    head = bytearray(REPLAY_FILE_HEADER)
    struct.pack_into(">Q4s4sII", head, 0x08, 850000000 * REPLAY_TICKS_PER_SECOND, b"\xDE\xAD\xBE\xEF",
                     b"\x21\x02\x00\xDB", len(raw), len(raw))
    data = bytearray(head + raw)
    struct.pack_into(">I", data, 0x10, zlib.crc32(bytes(data)))
    data += bytes(-len(data) % 32) + b"SSEN\x01"
    for port in range(4):
        name = names[port].encode() if port < len(names) else b""
        data += bytes([len(name)]) + name
    time_bits = 0x80 | (seconds >> 8 & 3) << 4
    if unfinished:
        data += b"SSER\x01" + bytes([2, time_bits | REPLAY_UNFINISHED_BIT, seconds & 0xFF, mode, 0xFF, 0xFF, 0xFF, 0xFF])
    else:
        data += b"SSER\x01" + bytes([kind, time_bits | (0 if kind == 2 else winners) | (REPLAY_UNFINISHED_BIT if early else 0),
                                     seconds & 0xFF, mode, 2, 0, 0xFF, 0xFF])
    return bytes(data)


def replay_partial_self_test(server, site):
    """Unfinished games (a player quit or dropped): the mark is read from the file; nothing under
    600 frames; a stored unfinished file is replaced by the finished one or a longer unfinished
    one under the same id, link, upload time and saved state, and by nothing else; a replacement
    stopped at any step leaves the old file with the old row or the new file with the new row;
    a closed room's tickets upload for the grace and for nothing else."""
    rooms, library = server.rooms, server.replays
    new_place = replay_place

    def put(ticket, game, data, headers=None):
        request = urllib.request.Request(f"{site}/api/replays/m1/{game}?ticket={urllib.parse.quote(ticket)}",
                                         zlib.compress(data), headers or {}, method="PUT")
        try:
            with urllib.request.urlopen(request, timeout=8) as response:
                return response.status, json.load(response)
        except urllib.error.HTTPError as error:
            return error.code, json.loads(error.read() or b"{}")

    def cut(frames, seconds=None, **more):
        return test_replay_file(more.pop("names", ["Alice", "Bob"]), more.pop("characters", [0x15, 0x06]),
                                stage=more.pop("stage", 0x21), seconds=frames // 60 if seconds is None else seconds,
                                unfinished=True, frames=frames, **more)

    def row_of(source, replay_id):
        return source.db.execute("SELECT frames, unfinished, saved, saved_at, uploaded, sha256, size FROM replays "
                                 "WHERE id = ?", (replay_id,)).fetchone()

    full = test_replay_file(["Alice", "Bob"], [0x15, 0x06], stage=0x21, seconds=300)
    info = parse_replay(cut(900))
    assert info["unfinished"] is True and info["frames"] == 900 and info["seconds"] == 15
    assert info["result"] == {"kind": "void", "winners": 0, "seconds": 15, "stocks": [-1, -1, -1, -1]}, info["result"]
    # A "no contest" (kind 2 without the bit) is a finished game; the bit on a win or a draw says
    # that the file is a first version, whose result reads as any other's.
    info = parse_replay(test_replay_file(["Alice", "Bob"], [0x15, 0x06], kind=2))
    assert info["unfinished"] is False and info["early"] is False and parse_replay(cut(900))["early"] is False
    for kind in (0, 1):
        info, plain = (parse_replay(test_replay_file(["Alice", "Bob"], [0x15, 0x06], kind=kind, early=early))
                       for early in (True, False))
        assert info["unfinished"] is False and info["early"] is True and plain["early"] is False
        assert info["result"] == plain["result"] and info["seconds"] == plain["seconds"], (info, plain)
    assert parse_replay(full)["unfinished"] is False and parse_replay(full)["result"]["winners"] == 1
    attempts, library.room_attempts, clock, library.clock = library.room_attempts, 0, library.clock, time.time
    # What the checks before this one left between the library's byte count and its rows.
    drift = library.total - library.db.execute(
        "SELECT COALESCE(SUM(size), 0) FROM replays WHERE missing = 0").fetchone()[0]
    try:
        rooms.add_match("cutroom", ("ca", "Alice"), ("cb", "Bob"), "casual")
        ta, tb = rooms.mint("cutroom", "ca"), rooms.mint("cutroom", "cb")
        held = library.reservation("cutroom")
        status, body = put(ta, "g1", cut(599))
        assert status == 400 and "600" in body["error"] and library.reservation("cutroom") == held, (status, body)
        status, body = put(ta, "g1", cut(600))
        first = body
        assert status == 201 and body == {"id": held, "expires": body["uploaded"] + library.unsaved_seconds,
                                          "saved": False, "uploaded": body["uploaded"], "unfinished": True,
                                          "link": f"{site}/replay/{held}"}, (status, body)
        told = library.reservation("cutroom")
        assert told and told != held
        have = {"id": held, "have": True, "expires": first["expires"], "saved": False, "uploaded": first["uploaded"],
                "unfinished": True, "link": first["link"]}
        # Equal or fewer frames: the stored one stays. More: it is replaced, under the same id.
        assert put(tb, "g1", cut(600, seconds=11)) == (200, have)
        assert library.fetch(held)[0] == zlib.compress(cut(600))
        time.sleep(1.1)     # a replacement that took its own time as "uploaded" would now show
        status, body = put(tb, "g1", cut(900))
        assert status == 201 and body == {"id": held, "expires": first["expires"], "saved": False,
                                          "uploaded": first["uploaded"], "unfinished": True, "replaced": True,
                                          "link": first["link"]}, (status, body)
        assert library.fetch(held)[0] == zlib.compress(cut(900)) and row_of(library, held)[:2] == (900, 1)
        assert library.reservation("cutroom") == told       # a replacement reserves and announces nothing
        assert put(ta, "g1", cut(700)) == (200, have)
        # What the request's headers say of the file only ever spares reading it ("have").
        said = {"X-Replay-Unfinished": "1", "X-Replay-Frames": "700"}
        assert put(ta, "g1", full, said) == (200, have) and row_of(library, held)[:2] == (900, 1)
        assert put(ta, "g1", cut(700), {"X-Replay-Unfinished": "1", "X-Replay-Frames": "5000"}) == (200, have)
        # Another game's file never replaces it: other characters, stage or names, or fewer frames.
        for other in (test_replay_file(["Alice", "Bob"], [0x15, 0x07], stage=0x21, seconds=300),
                      test_replay_file(["Alice", "Bob"], [0x15, 0x06], stage=0x01, seconds=300),
                      test_replay_file(["Alice", "Rob"], [0x15, 0x06], stage=0x21, seconds=300),
                      test_replay_file(["Alice", "Bob", "Cid"], [0x15, 0x06, 0x07], stage=0x21, seconds=300),
                      cut(1000, characters=[0x06, 0x15]),
                      test_replay_file(["Alice", "Bob"], [0x15, 0x06], stage=0x21, seconds=10)):
            status, body = put(tb, "g1", other)
            # (the three-player file is refused before that, for the room's player count)
            assert status in (409, 400) and (status == 400) == (len(parse_replay(other)["ports"]) == 3), (status, body)
            assert status == 400 or (body["id"] == held and "stored file stays" in body["error"]), body
        assert library.fetch(held)[0] == zlib.compress(cut(900)) and row_of(library, held)[:2] == (900, 1)
        page = replay_page_html(library.describe(held), "", int(time.time()))
        assert "Unfinished: the game was cut short" in page and 'data-unfinished="1"' in page
        assert "<dt>Match time</dt><dd>0:15</dd>" in page and "<dt>Length</dt>" not in page
        clockless = {**library.describe(held), "result": None}
        assert "<dt>Length</dt><dd>0:15</dd>" in replay_page_html(clockless, "", int(time.time()))
        # Saved while unfinished: listed, marked; replaced by the finished game it stays saved.
        assert library.search({})[1] == [] or all(row["id"] != held for row in library.search({})[1])
        request = urllib.request.Request(f"{site}/api/replays/{held}/save", b"", method="POST")
        with urllib.request.urlopen(request, timeout=8) as response:
            assert json.load(response) == {"saved": True, "link": first["link"], "uploaded": first["uploaded"],
                                           "unfinished": True}
        listed = [row for row in library.search({})[1] if row["id"] == held]
        assert len(listed) == 1 and listed[0]["unfinished"] is True and listed[0]["frames"] == 900
        saved_at = row_of(library, held)[3]
        time.sleep(1.1)
        status, body = put(ta, "g1", full)
        assert status == 201 and body == {"id": held, "expires": 0, "saved": True, "uploaded": first["uploaded"],
                                          "replaced": True, "link": first["link"]}, (status, body)
        assert row_of(library, held) == (18000, 0, 1, saved_at, first["uploaded"], hashlib.sha256(full).hexdigest(),
                                         len(zlib.compress(full)))
        found = library.fetch(held)
        assert found[0] == zlib.compress(full) and found[1] == len(full) and found[2] == first["uploaded"]
        listed = [row for row in library.search({})[1] if row["id"] == held]
        assert len(listed) == 1 and "unfinished" not in listed[0] and listed[0]["saved_at"] == saved_at
        assert "Unfinished" not in replay_page_html(library.describe(held), "", int(time.time()))
        assert library.total - drift == library.db.execute(
            "SELECT COALESCE(SUM(size), 0) FROM replays WHERE missing = 0").fetchone()[0]
        assert not os.path.exists(library.file(held) + ".part")
        assert library.db.execute("SELECT COUNT(*) FROM replay_replacing").fetchone()[0] == 0
        # A finished game is final: first wins, as before.
        finished = {"id": held, "have": True, "expires": 0, "saved": True, "uploaded": first["uploaded"],
                    "link": first["link"]}
        assert put(tb, "g1", cut(17000)) == (200, finished) and put(tb, "g1", full) == (200, finished)
        with urllib.request.urlopen(urllib.request.Request(f"{site}/api/replays/{held}/save", b"", method="POST"),
                                    timeout=8) as response:
            assert json.load(response) == {"saved": True, "link": first["link"], "uploaded": first["uploaded"]}
        # A no contest is a finished game however short; so is any finished file (no 600-frame rule).
        status, body = put(ta, "g2", test_replay_file(["Alice", "Bob"], [0x15, 0x06], seconds=5, kind=2))
        assert status == 201 and body["id"] == told and "unfinished" not in body, (status, body)
        assert put(tb, "g2", cut(900, stage=0x01))[0] == 200 and row_of(library, told)[:2] == (300, 0)

        # The grace: a closed room's tickets upload its replays, under the id the room held.
        rooms.add_match("graceroom", ("ga", "Alice"), ("gb", "Bob"), "casual")
        rooms.add_match("idleroom", ("ia", "Alice"), ("ib", "Bob"), "casual")
        rooms.add_match("emptyroom", ("ea", "Alice"), ("eb", "Bob"), "casual")
        tga, tgb, tia = rooms.mint("graceroom", "ga"), rooms.mint("graceroom", "gb"), rooms.mint("idleroom", "ia")
        watch = rooms.mint_watch("graceroom")
        ids = {room: library.reservation(room) for room in ("graceroom", "idleroom", "emptyroom")}
        with rooms.lock:
            for room in ids:
                rooms.matches[room]["joined"] = room != "emptyroom"     # as a player's room socket sets it
                rooms.matches[room]["created"] -= 100000
                rooms.touched[room] -= 100000
        rooms.sweep()
        assert not any(room in rooms.matches for room in ids) and rooms.ticket(tga) is None
        assert rooms.mint("graceroom", "ga") is None and not rooms.watch_ticket(watch, "graceroom")
        # (rooms of the checks before this one may be remembered too) Not the room nobody entered.
        assert {"graceroom", "idleroom"} <= set(rooms.grace) and "emptyroom" not in rooms.grace, list(rooms.grace)
        assert library.reservation("graceroom") == ids["graceroom"] and library.reservation("idleroom") == ids["idleroom"]
        assert library.reservation("emptyroom") is None and ids["emptyroom"] not in library.held()
        owner = rooms.replay_owner(tga)
        assert owner["room"] == "graceroom" and owner["player"] == "ga" and "closed" in owner["grace"]
        assert rooms.replay_owner(watch) is None and rooms.replay_owner("nobody") is None
        status, body = put(tga, "g1", cut(900))
        assert status == 201 and body["id"] == ids["graceroom"] and body["unfinished"] is True, (status, body)
        status, body = put(tgb, "g1", full)
        assert status == 201 and body["id"] == ids["graceroom"] and body["replaced"] is True, (status, body)
        assert library.reservation("graceroom") is None     # used; a closed room is told no next id
        with rooms.lock:
            for record in rooms.grace.values():
                record["until"] = 0
        rooms.sweep()
        assert not rooms.grace and not rooms.grace_tickets and rooms.replay_owner(tga) is None
        assert put(tga, "g2", full)[0] == 403 and put(tia, "g1", full)[0] == 403
        assert library.reservation("idleroom") is None and ids["idleroom"] not in library.held()   # ended unused
    finally:
        library.room_attempts, library.clock = attempts, clock

    # A replacement stopped half way, on a library of its own. Each "stop" is the state the disk
    # has when the process is killed at that step; the library is then opened again.
    folder = tempfile.mkdtemp(prefix="subspace-replays-cut-")
    files = os.path.join(folder, "files")
    members = [{"slot": 0, "id": "a", "name": "Alice", "account": None},
               {"slot": 1, "id": "b", "name": "Bob", "account": None}]
    short, short_packed, full_packed = cut(900), zlib.compress(cut(900)), zlib.compress(full)

    def first_upload(own, game):
        status, claim = own.claim(("room", "room", game), len(short_packed))
        assert status == 201 and not claim.get("replace")
        status, reply = own.store(short_packed, short, parse_replay(short), "room", "room", game, "casual", members,
                                  "Alice", claim)
        assert status == 201 and reply["unfinished"] is True
        return reply["id"]

    def second_upload(own, game, data=full):
        status, claim = own.claim(("room", "room", game), len(zlib.compress(data)))
        assert status == 201 and claim["replace"], (status, claim)
        return own.replace(zlib.compress(data), data, parse_replay(data), ("room", "room", game), claim, "Bob")

    def note(own, replay_id):
        n = own.db.execute("SELECT n FROM replays WHERE id = ?", (replay_id,)).fetchone()[0]
        fields = own.replace_fields(full_packed, full, parse_replay(full), "Bob")
        own.db.execute("INSERT INTO replay_replacing (n, sha256, fields, at) VALUES (?, ?, ?, 0)",
                       (n, fields["sha256"], json.dumps(fields)))
        own.db.commit()
        with open(own.file(replay_id) + ".part", "wb") as out:
            out.write(full_packed)

    own = ReplayLibrary(folder, files, reserve=0)
    try:
        before, after = first_upload(own, "g1"), first_upload(own, "g2")
        assert own.save(after)[0] == 200
        was = row_of(own, after)
        note(own, before)                   # stopped after the note, before the rename
        note(own, after)                    # stopped after the rename, before the row
        os.replace(own.file(after) + ".part", own.file(after))
    finally:
        own.close()
    own = ReplayLibrary(folder, files, reserve=0)
    try:
        own.reconcile()
        assert own.db.execute("SELECT COUNT(*) FROM replay_replacing").fetchone()[0] == 0
        assert row_of(own, before)[:2] == (900, 1) and own.fetch(before)[0] == short_packed
        assert not os.path.exists(own.file(before) + ".part")       # the look at every file removed it
        assert row_of(own, after) == (18000, 0, 1, was[3], was[4], hashlib.sha256(full).hexdigest(), len(full_packed))
        assert own.fetch(after)[:3] == (full_packed, len(full), was[4])
        assert own.total == own.db.execute("SELECT SUM(size) FROM replays WHERE missing = 0").fetchone()[0]
        # The row's commit fails after the rename: the answer is 500, and the row is written from
        # the note before anything is served (here at the download).
        third = first_upload(own, "g3")
        real, failures = own.replace_apply, []

        def failing(n, fields):
            if len(failures) < 2:
                failures.append(n)
                raise sqlite3.OperationalError("self-test: the row's commit failed")
            return real(n, fields)

        own.replace_apply = failing
        status, reply = second_upload(own, "g3")
        assert status == 500 and len(failures) == 2 and row_of(own, third)[:2] == (900, 1), (status, reply)
        assert own.db.execute("SELECT COUNT(*) FROM replay_replacing").fetchone()[0] == 1
        assert own.fetch(third)[:2] == (full_packed, len(full)) and row_of(own, third)[:2] == (18000, 0)
        assert own.db.execute("SELECT COUNT(*) FROM replay_replacing").fetchone()[0] == 0
        own.replace_apply = real
        # The rename cannot be made (a download holds the old file open, on Windows): nothing changes.
        fourth = first_upload(own, "g4")
        own.replace_tries = 3
        tried = []

        def held_open(part, path):
            tried.append(path)
            raise PermissionError(13, "self-test: the file is open")

        globals()["replay_place"] = held_open
        try:
            status, reply = second_upload(own, "g4")
        finally:
            globals()["replay_place"] = new_place
        assert status == 500 and len(tried) == 3 and row_of(own, fourth)[:2] == (900, 1), (status, reply)
        assert own.fetch(fourth)[0] == short_packed and not os.path.exists(own.file(fourth) + ".part")
        assert own.db.execute("SELECT COUNT(*) FROM replay_replacing").fetchone()[0] == 0
        status, reply = second_upload(own, "g4")
        assert status == 201 and reply["replaced"] is True and own.fetch(fourth)[0] == full_packed

        def on_disk(replay_id):
            with open(own.file(replay_id), "rb") as source:
                return source.read()

        def notes():
            return own.db.execute("SELECT COUNT(*) FROM replay_replacing").fetchone()[0]

        # The row's commit fails after the rename and keeps failing: the finished file is in
        # place under a row that still says "unfinished, 900 frames". No other upload of the game
        # is compared with that row: nothing is written while the note cannot be resolved, and
        # once it can the finished game is final (a longer unfinished file does not replace it).
        mid = cut(1200)
        fifth, sixth = first_upload(own, "g5"), first_upload(own, "g6")
        assert own.save(fifth)[0] == 200

        def never(n, fields):
            raise sqlite3.OperationalError("self-test: the row's commit failed")

        own.replace_apply = never
        assert second_upload(own, "g5")[0] == 500 and notes() == 1
        assert row_of(own, fifth)[:3] == (900, 1, 1) and on_disk(fifth) == full_packed
        status, reply = second_upload(own, "g5", mid)
        assert status == 500 and "repaired" in reply["error"], (status, reply)
        assert on_disk(fifth) == full_packed and not os.path.exists(own.file(fifth) + ".part") and notes() == 1
        own.replace_apply = real
        status, reply = second_upload(own, "g5", mid)
        assert status == 200 and reply["have"] is True and reply["saved"] is True and "unfinished" not in reply, reply
        assert row_of(own, fifth)[:3] == (18000, 0, 1) and own.fetch(fifth)[0] == full_packed and notes() == 0
        # A save and the page answer from the row of the file in place, not from the stale one.
        own.replace_apply = never
        assert second_upload(own, "g6")[0] == 500 and notes() == 1 and row_of(own, sixth)[:2] == (900, 1)
        own.replace_apply = real
        status, reply = own.save(sixth)
        assert status == 200 and reply["unfinished"] is False and notes() == 0, (status, reply)
        assert own.describe(sixth)["unfinished"] is False and own.describe(sixth)["frames"] == 18000
        assert own.total == own.db.execute("SELECT SUM(size) FROM replays WHERE missing = 0").fetchone()[0]

        # A SAVED unfinished replay whose file is gone from the volume: the finished file of the
        # game (or the same unfinished one again) puts it back under its id; a shorter one and
        # another game's file do not.
        seventh, eighth = first_upload(own, "g7"), first_upload(own, "g8")
        for lost in (seventh, eighth):
            assert own.save(lost)[0] == 200
            os.remove(own.file(lost))
            assert own.fetch(lost) is None and own.describe(lost)["missing"] is True
        assert own.have(("room", "room", "g7")) is None and own.have(("room", "room", "g7"), (True, 900)) is None
        assert own.have(("room", "room", "g7"), (True, 899))["have"] is True
        assert second_upload(own, "g7", cut(800))[0] == 200 and not os.path.exists(own.file(seventh))
        other = test_replay_file(["Alice", "Bob"], [0x15, 0x06], stage=0x01, seconds=300)
        assert second_upload(own, "g7", other)[0] == 409 and not os.path.exists(own.file(seventh))
        status, reply = second_upload(own, "g7")
        assert status == 201 and reply["id"] == seventh and reply["replaced"] is True and reply["saved"] is True, reply
        assert own.fetch(seventh)[0] == full_packed and row_of(own, seventh)[:3] == (18000, 0, 1)
        assert own.describe(seventh)["missing"] is False
        status, reply = second_upload(own, "g8", short)
        assert status == 201 and reply["id"] == eighth and reply["unfinished"] is True and reply["saved"] is True
        assert own.fetch(eighth)[0] == short_packed and row_of(own, eighth)[:3] == (900, 1, 1)
        assert own.total == own.db.execute("SELECT SUM(size) FROM replays WHERE missing = 0").fetchone()[0]

        # Only an upload that writes a file is one of the library's uploads of the minute: the
        # "have" and 409 answers of a stored unfinished game cost nothing, as a duplicate always did.
        ninth = first_upload(own, "g9")
        assert own.save(ninth)[0] == 200
        budget, counted = own.per_minute, len(own.recent)
        own.per_minute = counted + 1
        for _ in range(4):
            assert second_upload(own, "g9", short)[0] == 200 and second_upload(own, "g9", other)[0] == 409
        assert len(own.recent) == counted
        assert second_upload(own, "g9", mid)[0] == 201 and len(own.recent) == counted + 1
        status, reply = second_upload(own, "g9", cut(1500))
        assert status == 429 and len(own.recent) == counted + 1 and own.fetch(ninth)[0] == zlib.compress(mid), reply
        assert second_upload(own, "g9", short)[0] == 200    # still answered: nothing would be written
        own.per_minute = budget
        # The sweep takes an unsaved replaced replay at the FIRST upload's time, and nothing saved.
        assert own.sweep() == 0
        own.clock = lambda: time.time() + own.unsaved_seconds + 5
        assert own.sweep() == 3 and own.fetch(after)[0] == full_packed and own.fetch(fourth) is None
        assert own.total == own.db.execute("SELECT SUM(size) FROM replays WHERE missing = 0").fetchone()[0]
    finally:
        own.close()
    shutil.rmtree(folder, ignore_errors=True)
    print("PASS: unfinished games: the mark read from the file (kind 2 and bit 0x40; a no contest is finished), "
          "nothing under 600 frames, \"unfinished\" in every reply, the page and the list, a stored unfinished file "
          "replaced by the finished one or a longer unfinished one under the same id, link, upload time, expiry "
          "and saved state (201 replaced) and by nothing else (200 have, 409), no second announcement, headers "
          "never trusted, a replacement stopped before or after its rename or failing at its commit or its rename "
          "(old file with old row, or new with new), the sweep at the first upload's time, a closed room's "
          "tickets uploading during the grace under the id the room held and released after it, schema 6")


def replay_early_self_test():
    """First versions (a win or a draw decided at game set, marked "stops at game set"): stored as a
    finished game, replaced once by the game's full file and by nothing else; and a first version
    over a cut-short file that runs on up to REPLAY_EARLY_SLACK frames longer."""
    folder = tempfile.mkdtemp(prefix="subspace-replays-early-")
    own = ReplayLibrary(folder, os.path.join(folder, "files"), reserve=0)
    members = [{"slot": 0, "id": "a", "name": "Alice", "account": None},
               {"slot": 1, "id": "b", "name": "Bob", "account": None}]

    def made(frames, **more):
        return test_replay_file(more.pop("names", ["Alice", "Bob"]), more.pop("characters", [0x15, 0x06]),
                                stage=more.pop("stage", 0x21), seconds=more.pop("seconds", 100), frames=frames, **more)

    def upload(game, data):
        """As replay_upload does it: have, claim, then store or replace."""
        key, packed = ("room", "room", game), zlib.compress(data)
        reply = own.have(key)
        if reply:
            return 200, reply
        status, claim = own.claim(key, len(packed))
        if status != 201:
            return status, claim
        if claim.get("replace"):
            return own.replace(packed, data, parse_replay(data), key, claim, "Bob")
        return own.store(packed, data, parse_replay(data), *key, "ranked", members, "Alice", claim)

    def state(replay_id):
        return (*own.db.execute("SELECT frames, unfinished, early FROM replays WHERE id = ?", (replay_id,)).fetchone(),
                own.fetch(replay_id)[0])

    try:
        first, second, full = made(6000, early=True), made(6001, early=True), made(6200)
        # Early, then what does not replace it, then the full file, once.
        status, reply = upload("g1", first)
        one, uploaded = reply["id"], reply["uploaded"]
        assert status == 201 and not {"unfinished", "early", "have"} & set(reply), reply
        assert state(one) == (6000, 0, 1, zlib.compress(first))
        page = replay_page_html(own.describe(one), "", int(time.time()))
        assert "Unfinished" not in page and 'data-unfinished="1"' not in page
        for other in (first, second, made(7000, unfinished=True), made(6100, unfinished=True)):
            status, reply = upload("g1", other)
            assert status == 200 and reply["have"] is True and reply["id"] == one and "unfinished" not in reply, reply
        assert own.have(("room", "room", "g1"), (True, 9000))["have"] is True     # an unfinished file is not even read
        for other, why in ((made(6200, winners=2), "result"), (made(6200, kind=1), "result"), (made(6200, kind=2), "result"),
                           (made(5999), "fewer frames"), (made(6200, stage=0x01), "stage"),
                           (made(6200, characters=[0x15, 0x07]), "characters"), (made(6200, names=["Alice", "Rob"]), "names")):
            status, reply = upload("g1", other)
            assert status == 409 and why in reply["why"] and "stored file stays" in reply["error"], (why, status, reply)
        assert state(one) == (6000, 0, 1, zlib.compress(first)) and own.save(one)[0] == 200
        status, reply = upload("g1", full)
        assert status == 201 and reply["id"] == one and reply["replaced"] is True and reply["saved"] is True, reply
        assert reply["uploaded"] == uploaded and "unfinished" not in reply and state(one) == (6200, 0, 0, zlib.compress(full))
        for other in (made(6300), first, made(7000, unfinished=True)):      # the full file is final
            status, reply = upload("g1", other)
            assert status == 200 and reply["have"] is True and state(one)[0] == 6200, reply
        # Full first: final at once. A first version of a draw, and its full file of the same length.
        status, reply = upload("g2", full)
        assert status == 201 and upload("g2", first)[0] == 200 and state(reply["id"])[:3] == (6200, 0, 0)
        status, reply = upload("g3", made(6000, kind=1, early=True))
        assert status == 201 and upload("g3", made(6000, kind=1))[0] == 201 and state(reply["id"])[:3] == (6000, 0, 0)
        # Cut short, then a first version: up to 900 frames fewer; then the full file.
        for game, frames, wanted in (("g4", 5000, 201), ("g5", 6900, 201), ("g6", 6901, 409)):
            stored = upload(game, made(frames, unfinished=True))[1]["id"]
            status, reply = upload(game, first)
            assert status == wanted, (frames, status, reply)
            if wanted == 409:
                assert "900 frames" in reply["why"] and state(stored)[:3] == (frames, 1, 0)
                assert upload(game, made(6850))[0] == 409       # the slack is a first version's alone
                assert upload(game, made(6901))[0] == 201 and state(stored)[:3] == (6901, 0, 0)
            else:
                assert "unfinished" not in reply and reply["id"] == stored and state(stored)[:3] == (6000, 0, 1)
                assert upload(game, made(6900, unfinished=True))[0] == 200 and state(stored)[:3] == (6000, 0, 1)
                assert upload(game, full)[0] == 201 and state(stored)[:3] == (6200, 0, 0)
        stored = upload("g7", made(6200, unfinished=True))[1]["id"]
        assert upload("g7", made(6000, early=True, stage=0x01))[0] == 409 and state(stored)[:3] == (6200, 1, 0)
        # A SAVED first version whose file is gone from the volume: the same game puts it back.
        lost = upload("g8", first)[1]["id"]
        assert own.save(lost)[0] == 200
        os.remove(own.file(lost))
        assert own.fetch(lost) is None and upload("g8", made(7000, unfinished=True))[0] == 200 and own.fetch(lost) is None
        assert upload("g8", made(6000, early=True, winners=2))[0] == 409 and own.fetch(lost) is None
        assert upload("g8", second)[0] == 201 and state(lost) == (6001, 0, 1, zlib.compress(second))
        assert upload("g8", full)[0] == 201 and state(lost)[:3] == (6200, 0, 0)
        # A note an older server left (no "early" in it) is finished as the full file it describes.
        noted = upload("g9", made(900, unfinished=True))[1]["id"]
        n = own.stored(("room", "room", "g9"))[4]
        fields = own.replace_fields(zlib.compress(full), full, parse_replay(full), "Bob")
        del fields["early"]
        own.db.execute("INSERT INTO replay_replacing (n, sha256, fields, at) VALUES (?, ?, ?, 0)",
                       (n, fields["sha256"], json.dumps(fields)))
        own.db.commit()
        with open(own.file(noted), "wb") as out:
            out.write(zlib.compress(full))
        assert own.replace_recover("self-test") == 1 and state(noted)[:3] == (6200, 0, 0)
        assert own.total == own.db.execute("SELECT SUM(size) FROM replays WHERE missing = 0").fetchone()[0]
    finally:
        own.close()
    shutil.rmtree(folder, ignore_errors=True)
    print("PASS: first versions (decided at game set): stored as a finished game, replaced once by the full file with "
          "the same result, 409 for another result, 200 have for another first version or a cut-short file, "
          "over a cut-short file up to 900 frames longer, a full file final")


def replay_self_test(server, site):
    rooms, library = server.rooms, server.replays

    def call(method, path, body=None):
        request = urllib.request.Request(site + path, body, method=method)
        try:
            with urllib.request.urlopen(request, timeout=5) as response:
                return response.status, response.read(), response.headers
        except urllib.error.HTTPError as error:
            return error.code, error.read(), error.headers

    def raw_post(path, length, body=b""):
        """A POST whose body may never come: (status or 0 when the server hung up, seconds)."""
        address = urllib.parse.urlsplit(site)
        started = time.monotonic()
        with socket.create_connection((address.hostname, address.port), timeout=8) as sock:
            sock.sendall(f"POST {path} HTTP/1.1\r\nHost: {address.netloc}\r\nContent-Length: {length}\r\n\r\n"
                         .encode() + body)
            try:
                head = sock.recv(4096)
            except OSError:
                head = b""
        return (int(head.split()[1]) if head.startswith(b"HTTP/") else 0), time.monotonic() - started

    assert lz11_decode(bytes.fromhex("110800002061625001"), 0, 8) == b"abababab"
    data = test_replay_file(["Alice", "Bob"], [0x15, 0x06], stage=0x21, seconds=300)
    info = parse_replay(data)
    assert [(p["port"], p["name"], p["icon"]) for p in info["ports"]] == [(0, "Alice", 18), (1, "Bob", 5)]
    assert (info["stage_frame"], info["seconds"], info["frames"], info["file_mode"]) == (27, 300, 18000, 2)
    assert info["file_time"] == 850000000 + REPLAY_YEAR_2000 and info["result"]["winners"] == 1
    for damaged in (data[:0x40], data[:0x30] + b"\x01" + data[0x31:], b"\x00" * 64):
        try:
            parse_replay(damaged)
            raise AssertionError("a damaged replay was read")
        except ReplayError:
            pass
    rooms.add_match("replayroom", ("ra", "Alice"), ("rb", "Bob"), "casual")
    rooms.add_match("friendroom", ("fa", "Alice"), ("fb", "Bob"), "private")
    rooms.add_match("otherroom", ("oa", "Carol"), ("ob", "Dan"), "casual")
    rooms.add_match("hiddenroom", ("ha", "Hal"), ("hb", "Ida"), "private", link_only=True)
    tickets = {player: urllib.parse.quote(rooms.mint(room, player)) for room, player in
               (("replayroom", "ra"), ("replayroom", "rb"), ("friendroom", "fa"), ("otherroom", "oa"),
                ("hiddenroom", "ha"))}
    packed = zlib.compress(data)
    new_id = re.compile("[" + REPLAY_ID_ALPHABET + "]{8}")
    # Every room holds the id of its next game from its creation, and no two rooms the same one.
    # Such an id is not in the library yet: its save, page and download answer 404.
    held = {room: library.reservation(room) for room in ("replayroom", "friendroom", "otherroom", "hiddenroom")}
    assert all(new_id.fullmatch(value or "") for value in held.values()) and len(set(held.values())) == 4, held
    rid = held["replayroom"]
    assert call("POST", f"/api/replays/{rid}/save", b"")[0] == 404 and call("GET", "/replay/" + rid)[0] == 404
    assert call("GET", "/api/replays/" + rid)[0] == 404 and json.loads(call("GET", "/api/replays")[1]) == []
    # The room's players are told it in the welcome, a feed watcher when it attaches.
    player = TestClient(site, f"/room/replayroom?ticket={tickets['ra']}")
    assert player.receive("welcome")["replay"] == {"id": rid, "link": f"{site}/replay/{rid}"}
    watch = json.loads(call("POST", "/api/multiplayer/ticket", json.dumps({"watch": "replayroom"}).encode())[1])
    watcher = TestClient(site, f"{watch['watch']}?ticket={urllib.parse.quote(watch['ticket'])}")
    assert watcher.receive("replay") == {"t": "replay", "id": rid, "link": f"{site}/replay/{rid}"}
    # The upload is stored under exactly that id; the room then holds, and is told, its next one.
    status, body, _ = call("PUT", f"/api/replays/m1/g1?ticket={tickets['ra']}", packed)
    first = json.loads(body)
    assert status == 201 and first["id"] == rid and set(first) == {"id", "expires", "saved", "link", "uploaded"}
    assert time.time() + REPLAY_UNSAVED_SECONDS - 10 < first["expires"] <= time.time() + REPLAY_UNSAVED_SECONDS + 1
    assert REPLAY_UNSAVED_SECONDS == 900 and first["saved"] is False and first["link"] == f"{site}/replay/{first['id']}"
    assert first["uploaded"] == first["expires"] - REPLAY_UNSAVED_SECONDS
    told = player.receive("replay")
    assert new_id.fullmatch(told["id"]) and told["id"] not in held.values()
    assert told == {"t": "replay", "id": library.reservation("replayroom"), "link": f"{site}/replay/{told['id']}"}
    assert watcher.receive("replay") == told
    assert call("POST", f"/api/replays/{told['id']}/save", b"")[0] == 404
    status, body, _ = call("PUT", f"/api/replays/m1/g1?ticket={tickets['rb']}", zlib.compress(data + bytes(32)))
    assert status == 200 and json.loads(body) == {"id": first["id"], "have": True, "expires": first["expires"],
                                                  "saved": False, "uploaded": first["uploaded"],
                                                  "link": first["link"]}
    # The key is the room's: another label in the path is the same game of a casual room.
    assert json.loads(call("PUT", f"/api/replays/casual/g1?ticket={tickets['ra']}", packed)[1])["id"] == first["id"]
    # Every online room's game is stored: a With Friends (private) room's too, under its mode, and
    # with any number of players such a room can seat.
    status, body, _ = call("PUT", f"/api/replays/m1/g1?ticket={tickets['fa']}", packed)
    friend_id = json.loads(body)["id"]
    assert status == 201 and friend_id == held["friendroom"] and json.loads(body)["saved"] is False
    trio = zlib.compress(test_replay_file(["Alice", "Bob", "Eve"], [0x15, 0x06, 0x01]))
    status, body, _ = call("PUT", f"/api/replays/m1/g2?ticket={tickets['fa']}", trio)
    friend_trio = json.loads(body)["id"]
    assert status == 201 and friend_trio == library.db.execute(
        "SELECT id FROM replays WHERE room = 'friendroom' AND game_id = 'g2' AND mode = 'private'").fetchone()[0]
    assert [row[0] for row in library.db.execute("SELECT id FROM replays WHERE mode = 'private' ORDER BY n DESC")] \
        == [friend_trio, friend_id]
    # The search does not cover unsaved replays: stored, reachable by id, and in no list.
    assert json.loads(call("GET", "/api/replays?mode=private")[1]) == []
    assert call("PUT", "/api/replays/m1/g1?ticket=nope", packed)[0] == 403
    assert call("PUT", f"/api/replays/m1/g2?ticket={tickets['ra']}", zlib.compress(b"x" * 500))[0] == 400
    assert call("PUT", f"/api/replays/m1/g2?ticket={tickets['ra']}", b"not zlib")[0] == 400
    assert call("PUT", f"/api/replays/m1/g2?ticket={tickets['ra']}", bytes(REPLAY_PUT_MAX + 1))[0] == 413
    assert call("PUT", f"/api/replays/m1/g2?ticket={tickets['ra']}",
                zlib.compress(bytes(REPLAY_FILE_MAX + 1)))[0] == 413
    status, body, _ = call("PUT", f"/api/replays/m1/g2?ticket={tickets['ra']}", trio)
    assert status == 400 and "3 players and the room has 2" in json.loads(body)["error"]
    # None of the refused uploads used up the room's id: the next game is stored under it.
    second = json.loads(call("PUT", f"/api/replays/m1/g2?ticket={tickets['rb']}", packed)[1])["id"]
    assert second == told["id"] and player.receive("replay")["id"] == library.reservation("replayroom") != second
    assert call("PUT", f"/api/replays/m1/g1234567890?ticket={tickets['oa']}", b"")[0] == 400
    assert call("PUT", f"/api/replays/m1/g12345678901?ticket={tickets['oa']}", packed)[0] == 400
    # A ranked room: its set's id or 403, before a set and for another set's id. Its games are
    # treated like all others: nothing is saved by the server.
    rooms.add_match("rankroom", ("ka", "Kim"), ("kb", "Lee"), "ranked")
    ranked = urllib.parse.quote(rooms.mint("rankroom", "ka"))
    ranked_held = library.reservation("rankroom")
    assert call("PUT", f"/api/replays/rankroom-1/g1?ticket={ranked}", packed)[0] == 403
    rooms.match_command("rankroom", "ka", {"t": "begin"})
    assert call("PUT", f"/api/replays/rankroom-2/g1?ticket={ranked}", packed)[0] == 403
    assert call("PUT", f"/api/replays/casual/g1?ticket={ranked}", packed)[0] == 403
    status, body, _ = call("PUT", f"/api/replays/rankroom-1/g1?ticket={ranked}", packed)
    ranked_reply = json.loads(body)
    ranked_id = ranked_reply["id"]
    assert status == 201 and ranked_id == ranked_held and ranked_reply == {
        "id": ranked_id, "expires": ranked_reply["uploaded"] + REPLAY_UNSAVED_SECONDS, "saved": False,
        "uploaded": ranked_reply["uploaded"], "link": f"{site}/replay/{ranked_id}"}
    rooms.matches["rankroom"]["set"]["done"] = True
    assert json.loads(call("PUT", f"/api/replays/rankroom-1/g1?ticket={ranked}", packed)[1]) == {
        "id": ranked_id, "have": True, "expires": ranked_reply["expires"], "saved": False,
        "uploaded": ranked_reply["uploaded"], "link": f"{site}/replay/{ranked_id}"}
    status, body, _ = call("PUT", f"/api/replays/rankroom-1/g2?ticket={ranked}", packed)
    ranked_second = json.loads(body)["id"]
    assert status == 201 and json.loads(body)["saved"] is False and ranked_second != ranked_id
    status, body, headers = call("GET", "/api/replays/" + first["id"])
    assert status == 200 and body == packed and zlib.decompress(body) == data
    assert headers["X-Subspace-Replay-Size"] == str(len(data)) and "Content-Disposition" not in headers
    # For people: the .sse itself, byte for byte, as a file to save, named by the players and the id.
    status, body, headers = call("GET", f"/api/replays/{first['id']}?format=sse")
    assert status == 200 and body == data and headers["Content-Type"] == "application/octet-stream"
    assert headers["Content-Disposition"] == f'attachment; filename="Alice-vs-Bob-{first["id"]}.sse"'
    assert headers["X-Subspace-Replay-Uploaded"] == str(first["uploaded"])
    assert call("GET", f"/api/replays/{first['id']}?format=zip")[0] == 400
    assert call("GET", f"/api/replays/{'2' * 8}?format=sse")[0] == 404
    assert replay_file_name(["<script>alert(1)</script>", 'Dan"&<b>', "", "../..\\x"], "abcdefgh") == \
        "script_alert_1_scrip-vs-Dan_b-vs-x-abcdefgh.sse"
    assert replay_file_name(['"\r\n', "\u00e9\u00e8"], "abcdefgh") == "replay-abcdefgh.sse"
    # Six replays are stored and none is saved: no search, filter, order or page lists any of
    # them, and no parameter brings them back (saved=0 is an empty list, others are not read).
    assert library.db.execute("SELECT COUNT(*), SUM(saved) FROM replays WHERE missing = 0").fetchone() == (6, 0)
    for asked in ("", "?saved=0", "?saved=false", "?limit=100", "?order=oldest", "?mode=casual", "?mode=ranked",
                  "?name=ali,bob&character=18&stage=27&mode=casual&players=2", "?unsaved=1", "?include=unsaved",
                  "?saved=0&include_unsaved=1&all=1", "?from=0", "?order=oldest&after=0.22222222", "?saved=1"):
        status, body, _ = call("GET", "/api/replays" + asked)
        assert status == 200 and json.loads(body) == [], (asked, status, body)
    assert call("GET", "/api/replays?saved=all")[0] == 400
    assert call("GET", "/replay/" + second)[0] == 200 and call("GET", "/api/replays/" + ranked_second)[0] == 200
    assert headers["X-Subspace-Replay-Uploaded"] == str(first["uploaded"])
    assert json.loads(call("GET", "/api/replays?name=carol")[1]) == []
    assert json.loads(call("GET", "/api/replays?character=18,18")[1]) == []
    assert call("GET", "/api/replays?mode=friends")[0] == 400
    # A link-only replay: left out of every search, but its page, its download and its save answer by its id.
    hidden = zlib.compress(test_replay_file(["Hal", "Ida"], [0x01, 0x02]))
    status, body, _ = call("PUT", f"/api/replays/m1/g1?ticket={tickets['ha']}", hidden)
    hidden_id = json.loads(body)["id"]
    assert status == 201 and hidden_id == held["hiddenroom"]
    assert library.db.execute("SELECT link_only FROM replays WHERE id = ?", (hidden_id,)).fetchone() == (1,)
    listed = [row["id"] for row in json.loads(call("GET", "/api/replays?limit=100")[1])]
    assert listed == [] and json.loads(call("GET", "/api/replays?name=hal")[1]) == []
    assert call("GET", "/replay/" + hidden_id)[0] == 200 and call("GET", "/api/replays/" + hidden_id)[1] == hidden
    assert json.loads(call("POST", f"/api/replays/{hidden_id}/save", b"")[1])["saved"] is True
    assert json.loads(call("GET", "/api/replays?name=hal&saved=1")[1]) == []
    assert library.db.execute("SELECT COUNT(*) FROM replays WHERE link_only = 0").fetchone()[0] == 6
    # A game whose names are markup: its page shows them as text. The page of an unsaved game has
    # the Save button and when it goes; the page of an id nobody has is a 404 page.
    nasty = zlib.compress(test_replay_file(["<script>alert(1)</script>", 'Dan"&<b>'], [0x15, 0x06]))
    nasty_id = json.loads(call("PUT", f"/api/replays/casual/g1?ticket={tickets['oa']}", nasty)[1])["id"]
    assert nasty_id == held["otherroom"]
    status, body, headers = call("GET", "/replay/" + nasty_id)
    page = body.decode()
    assert status == 200 and headers["Content-Type"] == "text/html; charset=utf-8"
    assert headers["X-Content-Type-Options"] == "nosniff" and headers["Content-Security-Policy"] == REPLAY_PAGE_POLICY
    assert "default-src 'none'" in REPLAY_PAGE_POLICY and "unsafe" not in REPLAY_PAGE_POLICY
    assert "&lt;script&gt;alert(1)&lt;/script&gt;" in page and "Dan&quot;&amp;&lt;b&gt;" in page
    assert "<script>alert" not in page and "<b>" not in page and page.count("<script>") == 1
    assert f'action="/api/replays/{nasty_id}/save?uploaded=' in page
    assert f'href="/api/replays/{nasty_id}?format=sse"' in page and 'id="notice"' not in page
    assert "Falco" in page and "Kirby" in page and "Battlefield" in page and "Casual" in page and "1:35" in page
    assert 'id="expires"' in page and headers["X-Subspace-Replay-Uploaded"] in page
    status, body, headers = call("GET", f"/api/replays/{nasty_id}?format=sse")
    assert re.fullmatch(r'attachment; filename="[A-Za-z0-9_-]+\.sse"', headers["Content-Disposition"])
    assert body == zlib.decompress(nasty)
    for unknown in ("2" * 8, "0" * 32, "nope", "..%2F..%2Fx"):
        status, body, headers = call("GET", "/replay/" + unknown)
        assert status == 404 and b"Replay not found" in body and headers["Content-Type"] == "text/html; charset=utf-8"
        assert headers["X-Content-Type-Options"] == "nosniff"
    # A ranked game's page is an unsaved replay's like any other; a With Friends game's names its mode.
    page = call("GET", "/replay/" + ranked_id)[1].decode()
    assert "Ranked" in page and "<form" in page and 'id="expires"' in page and "unless someone saves it" in page
    assert "With Friends" in call("GET", "/replay/" + friend_id)[1].decode()
    # Save: anyone who has the id, with no credential; only a stored replay; the same answer again.
    save = "/api/replays/" + first["id"] + "/save"
    assert call("POST", "/api/replays/" + "2" * 8 + "/save", b"{}")[0] == 404
    assert call("POST", "/api/replays/" + "0" * 32 + "/save", b"")[0] == 404
    assert call("POST", "/api/replays/not-an-id/save", b"{}")[0] == 400
    assert call("POST", save, b"[]")[0] == 400 and call("POST", save, b"{")[0] == 400
    assert call("POST", save + "?uploaded=1", b"")[0] == 409
    saved_reply = {"saved": True, "link": first["link"], "uploaded": first["uploaded"]}
    status, body, _ = call("POST", save, b"")
    assert status == 200 and json.loads(body) == saved_reply
    # One game is saved once: every later save of it, by anyone, answers 200 with the same body
    # and writes nothing at all (the row keeps the first save's time), also with the stale-link
    # guard when the time is this replay's own; another game's time is still a 409.
    library.db.execute("UPDATE replays SET saved_at = saved_at - 500 WHERE id = ?", (first["id"],))
    library.db.commit()
    row_before = library.db.execute("SELECT * FROM replays WHERE id = ?", (first["id"],)).fetchone()
    writes, hour_count = library.db.total_changes, len(library.new_saves)
    assert json.loads(call("POST", save, json.dumps({"player": "oa", "key": "a" * 64, "ticket": "x"}).encode())[1]) \
        == saved_reply
    assert json.loads(call("POST", save + f"?uploaded={first['uploaded']}", b"{}")[1]) == saved_reply
    assert json.loads(call("POST", save, json.dumps({"uploaded": first["uploaded"]}).encode())[1]) == saved_reply
    for _ in range(5):
        status, body, _ = call("POST", save, b"")
        assert status == 200 and json.loads(body) == saved_reply
    assert call("POST", save + "?uploaded=1", b"")[0] == 409
    assert library.db.total_changes == writes and len(library.new_saves) == hour_count
    assert library.db.execute("SELECT * FROM replays WHERE id = ?", (first["id"],)).fetchone() == row_before
    assert not library.db.in_transaction
    assert json.loads(call("POST", f"/api/replays/{ranked_id}/save", b"{}")[1])["saved"] is True
    kept = library.db.execute("SELECT saved, saved_by FROM replays WHERE id IN (?, ?) ORDER BY n",
                              (first["id"], ranked_id)).fetchall()
    assert kept == [(1, REPLAY_LINK_SAVER), (1, REPLAY_LINK_SAVER)], kept
    # The search is the saved replays that are not link-only: two of the eight stored now.
    rows = json.loads(call("GET", "/api/replays?name=ali,bob&character=18&stage=27&mode=casual&players=2")[1])
    assert [row["id"] for row in rows] == [first["id"]] and rows[0]["ports"][1]["name"] == "Bob"
    assert rows[0]["uploaded"] == first["uploaded"] and rows[0]["saved"] is True and rows[0]["expires"] is None
    ranked_rows = json.loads(call("GET", "/api/replays?mode=ranked")[1])
    assert [(row["id"], row["saved"], row["saved_by"], row["expires"]) for row in ranked_rows] == [
        (ranked_id, True, REPLAY_LINK_SAVER, None)], ranked_rows
    for asked in ("", "?saved=1", "?saved=true", "?limit=100", "?unsaved=1&include=unsaved"):
        assert sorted(row["id"] for row in json.loads(call("GET", "/api/replays" + asked)[1])) == \
            sorted([first["id"], ranked_id]), asked
    assert [row["id"] for row in json.loads(call("GET", "/api/replays?order=oldest")[1])] == [first["id"], ranked_id]
    page_two = json.loads(call("GET", f"/api/replays?limit=1&after={ranked_rows[0]['cursor']}")[1])
    assert [row["id"] for row in page_two] == [first["id"]]
    assert json.loads(call("GET", f"/api/replays?limit=1&after={page_two[0]['cursor']}")[1]) == []
    # The public page of the list: the same rows and no other, newest first; names are text.
    status, body, headers = call("GET", "/replays")
    page = body.decode()
    assert status == 200 and headers["Content-Security-Policy"] == REPLAY_PAGE_POLICY and "<script" not in page
    assert re.findall(r'href="/replay/([^"]+)"', page) == [ranked_id, first["id"]] and 'id="older"' not in page
    assert hidden_id not in page and nasty_id not in page and second not in page
    assert re.findall(r'href="/replay/([^"]+)"', call("GET", "/replays?name=ali&saved=0&mode=private")[1].decode())
    page = call("GET", "/replays?name=%3Cb%3Ehal")[1].decode()
    assert 'id="empty"' in page and 'value="&lt;b&gt;hal"' in page and "/replay/" not in page
    status, body, _ = call("GET", "/replays?after=nope")
    assert status == 400 and 'id="notice"' in body.decode()
    nasty_row = {**ranked_rows[0], "ports": [{**ranked_rows[0]["ports"][0], "name": "<script>x</script>"}]}
    page = replay_list_html([nasty_row], 'a"&b', ranked_rows[0]["cursor"])
    assert "&lt;script&gt;x" in page and "<script" not in page and 'id="older"' in page
    assert f'/replays?name=a%22%26b&amp;after={ranked_rows[0]["cursor"]}"' in page
    assert 'href="/replays"' in ladder_page("winter-2026", [], True) and "/replays" not in ladder_page("winter-2026", [])
    assert 'href="/replays"' in call("GET", "/replay/" + first["id"])[1].decode()
    # A cursor is the row's upload time and id and never its row number, which counts every
    # upload (six of the eight here are in no list); a cursor with a row number is not read.
    assert all(row["cursor"] == f"{row['uploaded']}.{row['id']}" for row in ranked_rows + page_two)
    numbers = [row[0] for row in library.db.execute("SELECT n FROM replays WHERE saved = 1")]
    assert numbers and not any(row["cursor"].endswith(f".{n}") for row in ranked_rows + page_two for n in numbers)
    assert all(call("GET", f"/api/replays?after={first['uploaded']}.{n}")[0] == 400 for n in numbers)
    assert json.loads(call("GET", "/api/replays?saved=0")[1]) == []
    assert json.loads(call("GET", "/api/replays?saved=0&mode=ranked&order=oldest&limit=100")[1]) == []
    budget, library.search_seconds = library.search_seconds, -1
    assert call("GET", "/api/replays?name=ali,bob&character=18,18")[0] == 503
    library.search_seconds = budget
    assert call("GET", "/api/replays?name=ali,bob")[0] == 200
    assert "room" not in rows[0] and rows[0]["sha256"] == hashlib.sha256(data).hexdigest()
    # The page's own form (?page=1) is sent back to the page when the save was made; a save that
    # was not made lands on the page with its reason, never silently on another game's page.
    status, body, _ = call("POST", f"/api/replays/{first['id']}/save?page=1", b"")
    assert status == 200 and b"with its link" in body and b"<form" not in body and b'id="notice"' not in body
    status, body, _ = call("POST", f"/api/replays/{second}/save?uploaded=1&page=1", b"")
    assert status == 200 and b'id="notice"' in body and b"now shows another game" in body and b"<form" in body
    assert library.db.execute("SELECT saved FROM replays WHERE id = ?", (second,)).fetchone() == (0,)
    status, body, _ = call("POST", f"/api/replays/{'2' * 8}/save?page=1", b"")
    assert status == 404 and b'id="notice"' in body and b"no longer on the server" in body
    assert "replace('&page=1', '')" in REPLAY_PAGE_SCRIPT and "reply.status === 409" in REPLAY_PAGE_SCRIPT
    # A write that is not done yet (its row is there, marked missing) is not a stored replay.
    library.db.execute("UPDATE replays SET missing = 1 WHERE id = ?", (second,))
    library.db.commit()
    assert call("POST", f"/api/replays/{second}/save", b"{}")[0] == 404 and call("GET", "/replay/" + second)[0] == 404
    library.db.execute("UPDATE replays SET missing = 0 WHERE id = ?", (second,))
    # A saved replay whose file is not there does not look unsaved or removed.
    library.db.execute("UPDATE replays SET missing = 1 WHERE id = ?", (first["id"],))
    library.db.commit()
    status, body, _ = call("GET", "/replay/" + first["id"])
    assert status == 503 and b"is saved and has not been removed" in body and b"Replay not found" not in body
    assert call("POST", save, b"")[0] == 200
    library.db.execute("UPDATE replays SET missing = 0 WHERE id = ?", (first["id"],))
    library.db.commit()
    # The address's limit comes before the body: a save over it is answered though its body never comes.
    # Only a save of a replay that is not saved yet counts (here two that answer 404): a save of a
    # saved replay never does, before the limit is met or after it.
    limit, library.saves_per_minute = library.saves_per_minute, 2
    library.saves.clear()
    assert [call("POST", save, b"{}")[0] for _ in range(6)] == [200] * 6 and not library.saves
    unknown = "/api/replays/" + "2" * 8 + "/save"
    assert [call("POST", unknown, b"{}")[0] for _ in range(3)] == [404, 404, 429]
    assert [call("POST", save, b"{}")[0] for _ in range(6)] == [200] * 6
    assert json.loads(call("POST", save, b"")[1]) == saved_reply
    status, took = raw_post(f"/api/replays/{second}/save", 50)
    assert status == 429 and took < 7, (status, took)
    assert library.db.execute("SELECT saved FROM replays WHERE id = ?", (second,)).fetchone() == (0,)
    library.saves_per_minute = limit
    library.saves.clear()
    # A flood of saves of one saved replay meets a limit of its own (the address's requests a
    # minute, counted apart from its saves and its GETs), also before the body.
    gets, library.gets_per_minute = library.gets_per_minute, 3
    library.repeats.clear()
    assert [call("POST", save, b"")[0] for _ in range(4)] == [200, 200, 200, 429] and not library.saves
    status, took = raw_post(save, 50)
    assert status == 429 and took < 7, (status, took)
    library.gets_per_minute = gets
    library.repeats.clear()
    library.gets.clear()
    # Two saves of one unsaved replay at the same moment: one saves it, the other is answered
    # the same and is taken off the address's count again (refund).
    assert library.limited(library.saves, "198.51.100.7", 5) == 0 and len(library.saves["198.51.100.7"]) == 1
    library.refund(library.saves, "198.51.100.7")
    assert not library.saves["198.51.100.7"]
    library.saves.clear()
    # Under the limit, a body that never comes is waited for under a socket timeout only.
    wait, library.save_read_seconds = library.save_read_seconds, 0.4
    status, took = raw_post(f"/api/replays/{second}/save", 50)
    assert status == 0 and took < 7, (status, took)
    assert library.db.execute("SELECT saved FROM replays WHERE id = ?", (second,)).fetchone() == (0,)
    library.save_read_seconds = wait
    # All addresses together: new saves an hour. A replay that is saved already never counts.
    hourly, library.saves_per_hour = library.saves_per_hour, 1
    library.new_saves.clear()
    assert call("POST", f"/api/replays/{nasty_id}/save", b"")[0] == 200
    status, body, _ = call("POST", f"/api/replays/{friend_id}/save", b"")
    assert status == 429 and "last hour" in json.loads(body)["error"] and set(json.loads(body)) == {"error"}
    assert call("POST", f"/api/replays/{nasty_id}/save", b"")[0] == 200 and call("POST", save, b"")[0] == 200
    assert library.db.execute("SELECT saved FROM replays WHERE id = ?", (friend_id,)).fetchone() == (0,)
    library.saves_per_hour = hourly
    library.new_saves.clear()
    library.saves.clear()
    # Two saves of one unsaved replay from one address, the first of them filling the address's
    # count and still on its way (its body not yet sent): the second is not refused 429 for the
    # limit. It waits for the first and is then answered as a save of a saved replay: 200.
    limit, library.saves_per_minute = library.saves_per_minute, 2
    assert call("POST", unknown, b"{}")[0] == 404
    address = urllib.parse.urlsplit(site)
    friend_save = f"/api/replays/{friend_id}/save"
    waiting = []
    with socket.create_connection((address.hostname, address.port), timeout=8) as slow:
        slow.sendall(f"POST {friend_save} HTTP/1.1\r\nHost: {address.netloc}\r\nContent-Length: 2\r\n\r\n".encode())
        deadline = time.monotonic() + 5
        while friend_id not in library.saving and time.monotonic() < deadline:
            time.sleep(0.01)
        assert library.saving.get(friend_id) == 1 and sum(len(times) for times in library.saves.values()) == 2
        second_save = threading.Thread(target=lambda: waiting.append(call("POST", friend_save, b"")))
        second_save.start()
        time.sleep(0.3)
        assert not waiting, waiting
        assert library.db.execute("SELECT saved FROM replays WHERE id = ?", (friend_id,)).fetchone() == (0,)
        slow.sendall(b"{}")
        head = slow.recv(4096)
    second_save.join(8)
    assert head.split()[1] == b"200", head
    assert waiting and waiting[0][0] == 200, waiting
    assert json.loads(waiting[0][1])["saved"] is True and json.loads(waiting[0][1])["link"].endswith("/" + friend_id)
    assert friend_id not in library.saving and sum(len(times) for times in library.saves.values()) == 2
    assert library.db.execute("SELECT saved FROM replays WHERE id = ?", (friend_id,)).fetchone() == (1,)
    # With nobody saving it, a save of an unsaved replay over the limit is the 429, at once.
    status, took = raw_post(f"/api/replays/{second}/save", 0)
    assert status == 429 and took < 7, (status, took)
    library.saves_per_minute = limit
    library.new_saves.clear()
    library.saves.clear()
    library.repeats.clear()
    clock = library.clock
    # 60 s, not 5: on a slow machine more than 5 s can have passed since the uploads.
    library.clock = lambda: clock() + REPLAY_UNSAVED_SECONDS - 60
    assert library.sweep() == 0
    library.clock = lambda: clock() + REPLAY_UNSAVED_SECONDS + 5
    # The volume gone (no marker): nothing is swept or marked and uploads answer 503.
    marker = open(library.marker).read()
    os.remove(library.marker)
    assert library.sweep() == 0 and library.volume_missing and os.path.exists(library.file(second))
    assert call("PUT", f"/api/replays/m1/g7?ticket={tickets['ra']}", packed)[0] == 503
    assert call("GET", "/api/replays/" + second)[0] == 200
    with open(library.marker, "w") as out:
        out.write(marker)
    part = os.path.join(library.folder, "ab", "abcdefgh.part")
    old_part = os.path.join(library.folder, "ab", "ab" + "0" * 30 + ".part")
    stray = os.path.join(library.folder, "ab", "left-by-hand")
    os.makedirs(os.path.dirname(part), exist_ok=True)
    for path in (part, old_part, stray):
        with open(path, "wb") as out:
            out.write(b"x")
    # The sweep after 15 minutes: every unsaved replay goes, the unsaved game of the ranked set
    # and the With Friends games among them; the saved ones stay.
    assert library.sweep() == 3 and not library.volume_missing and not os.path.exists(library.file(second))
    assert not os.path.exists(library.file(ranked_second)) and os.path.exists(library.file(friend_id))
    assert not os.path.exists(part) and not os.path.exists(old_part) and os.path.exists(stray)
    library.clock = clock
    rows = json.loads(call("GET", "/api/replays")[1])
    assert sorted((row["id"], row["saved"], row["saved_by"], row["expires"]) for row in rows) == sorted([
        (first["id"], True, REPLAY_LINK_SAVER, None), (ranked_id, True, REPLAY_LINK_SAVER, None),
        (nasty_id, True, REPLAY_LINK_SAVER, None), (friend_id, True, REPLAY_LINK_SAVER, None)]), rows
    assert call("GET", "/api/replays/" + second)[0] == 404 and os.path.exists(library.file(first["id"]))
    assert call("GET", "/replay/" + second)[0] == 404 and call("POST", f"/api/replays/{second}/save", b"")[0] == 404
    assert call("GET", "/api/replays/" + hidden_id)[0] == 200
    player.close()
    watcher.close()
    # A room that closes with no upload gives its id back; a closed room's id is nobody's reservation.
    rooms.add_match("ghostroom", ("ga", "Gia"), ("gb", "Hugh"), "casual")
    ghost = library.reservation("ghostroom")
    assert new_id.fullmatch(ghost) and ghost in library.held()
    with rooms.lock:
        rooms.touched["ghostroom"] -= ROOM_IDLE_SECONDS + 1
    rooms.sweep()
    assert "ghostroom" not in rooms.matches and library.reservation("ghostroom") is None
    assert ghost not in library.held()
    # Two rooms never hold the same id: with one id to give, the second room holds none.
    alphabet, library.id_alphabet = library.id_alphabet, "4"
    rooms.add_match("onlyroom", ("pa", "Pia"), ("pb", "Quin"), "casual")
    rooms.add_match("lateroom", ("la", "Lou"), ("lb", "Mo"), "casual")
    assert library.reservation("onlyroom") == "4" * 8 and library.reservation("lateroom") is None
    assert "replay" not in rooms.roster("lateroom", "la") and rooms.roster("onlyroom", "pa")["replay"]["id"] == "4" * 8
    for room in ("onlyroom", "lateroom"):
        with rooms.lock:
            rooms.touched[room] -= ROOM_IDLE_SECONDS + 1
    rooms.sweep()
    assert "4" * 8 not in library.held()
    # Ids used again: with one id to give ("22222222"), a second game gets none while the first
    # has it; when the sweep has removed the first, the id goes to the next upload, and the
    # upload time tells the two games apart; once that one is saved the id is never given again.
    library.release_id("replayroom", "self-test")
    library.id_alphabet = "2"
    only = json.loads(call("PUT", f"/api/replays/m1/g10?ticket={tickets['ra']}", packed)[1])
    assert only["id"] == "2" * 8 and only["saved"] is False and library.reservation("replayroom") is None
    game_one = int(call("GET", "/api/replays/" + only["id"])[2]["X-Subspace-Replay-Uploaded"])
    other = zlib.compress(test_replay_file(["Alice", "Bob"], [0x01, 0x02], stage=0x02, seconds=61))
    assert call("PUT", f"/api/replays/m1/g11?ticket={tickets['ra']}", other)[0] == 503
    library.clock = lambda: clock() + REPLAY_UNSAVED_SECONDS + 5
    # A sweep stopped between the file and the row (here the row's removal fails; a process
    # killed at that point leaves the same on the disk): the row is marked missing, committed
    # before the file went, so no save can make a saved replay that has no file.
    drop, size = library.drop_row, library.total

    def no_drop(*args, **kwargs):
        raise sqlite3.OperationalError("self-test: the row's removal fails")

    library.drop_row = no_drop
    assert library.sweep() == 0 and not os.path.exists(library.file(only["id"]))
    library.drop_row = drop
    state = "SELECT saved, missing FROM replays WHERE id = ?"
    assert library.db.execute(state, (only["id"],)).fetchone() == (0, 1) and not library.db.in_transaction
    assert only["id"] in library.row_ids and library.total == size - len(packed)
    assert library.save(only["id"])[0] == 404 and call("POST", f"/api/replays/{only['id']}/save", b"")[0] == 404
    assert call("GET", "/replay/" + only["id"])[0] == 404
    # The same from an older server's stopped sweep, which did not mark the row: unsaved, not
    # missing, no file. A save looks for the file itself, before the look at every file has.
    library.db.execute("UPDATE replays SET missing = 0 WHERE id = ?", (only["id"],))
    library.db.commit()
    library.total += len(packed)
    assert library.save(only["id"])[0] == 404 and call("POST", f"/api/replays/{only['id']}/save", b"")[0] == 404
    assert library.db.execute(state, (only["id"],)).fetchone() == (0, 1) and library.total == size - len(packed)
    library.saves.clear()
    assert library.sweep() == 1 and call("GET", "/api/replays/" + only["id"])[0] == 404
    again = json.loads(call("PUT", f"/api/replays/m1/g11?ticket={tickets['ra']}", other)[1])
    assert again["id"] == only["id"] and again["link"] == only["link"]
    status, body, headers = call("GET", "/api/replays/" + again["id"])
    game_two = int(headers["X-Subspace-Replay-Uploaded"])
    assert status == 200 and body == other and game_two >= game_one + REPLAY_UNSAVED_SECONDS
    assert f'data-uploaded="{game_two}"' in call("GET", "/replay/" + again["id"])[1].decode()
    stale = call("POST", f"/api/replays/{again['id']}/save?uploaded={game_one}", b"")
    assert stale[0] == 409 and json.loads(stale[1])["uploaded"] == game_two
    assert json.loads(call("POST", f"/api/replays/{again['id']}/save?uploaded={game_two}", b"")[1])["uploaded"] \
        == game_two
    library.clock = lambda: clock() + 3 * REPLAY_UNSAVED_SECONDS
    assert library.sweep() == 0 and call("PUT", f"/api/replays/m1/g12?ticket={tickets['ra']}", packed)[0] == 503
    assert call("GET", "/api/replays/" + again["id"])[1] == other
    library.id_alphabet = alphabet
    # A stray complete file is never written over: an id that names one is not given out.
    os.makedirs(os.path.join(library.folder, "33"), exist_ok=True)
    with open(os.path.join(library.folder, "33", "33333333"), "wb") as out:
        out.write(b"someone's file")
    library.id_alphabet = "3"
    assert call("PUT", f"/api/replays/m1/g12?ticket={tickets['ra']}", packed)[0] == 503
    assert open(os.path.join(library.folder, "33", "33333333"), "rb").read() == b"someone's file"
    library.id_alphabet = alphabet
    library.clock = clock
    # A busy or stalled library never holds a room up: while another thread holds the library's
    # lock (a sweep stuck on the volume), with the database and the volume's file checks made to
    # fail, a new room still gets its id at once and a join of a room that has one costs nothing.
    stalled, let_go = threading.Event(), threading.Event()

    def stall():
        with library.lock:
            stalled.set()
            let_go.wait(30)
    staller = threading.Thread(target=stall, daemon=True)
    staller.start()
    assert stalled.wait(5)
    real_db, real_lexists = library.db, os.path.lexists

    def no_disk(path):
        raise AssertionError(f"a room path asked the replay volume about {path}")
    library.db, os.path.lexists = None, no_disk
    try:
        began = time.monotonic()
        rooms.add_match("stallroom", ("sa", "Sam"), ("sb", "Tess"), "casual")
        stall_id = library.reservation("stallroom")
        assert rooms.replay_reserve("stallroom", "self-test") == stall_id
        note = rooms.roster("stallroom", "sa").get("replay")
        took = time.monotonic() - began
    finally:
        library.db, os.path.lexists = real_db, real_lexists
        let_go.set()
        staller.join(5)
    assert new_id.fullmatch(stall_id or "") and note and note["id"] == stall_id and took < 10, (stall_id, note, took)
    # A reserved id is never a stored replay's: with ids of "2" only, and 22222222 a saved replay,
    # a new room holds none; and never one an upload drew for itself and is still storing under.
    assert "2" * 8 in library.row_ids and stall_id not in library.row_ids
    library.id_alphabet = "2"
    rooms.add_match("rowroom", ("wa", "Wes"), ("wb", "Xan"), "casual")
    assert library.reservation("rowroom") is None
    library.id_alphabet = "5"
    with library.lock:
        own = library.new_id()
    assert own == "5" * 8 and library.reserve_id("rowroom", "self-test") is None
    library.release(("rowroom", "m", "g"), {"id": own, "done": threading.Event()})
    assert library.reserve_id("rowroom", "self-test") == "5" * 8
    library.id_alphabet = alphabet
    for room in ("stallroom", "rowroom"):
        with rooms.lock:
            rooms.touched[room] -= ROOM_IDLE_SECONDS + 1
    rooms.sweep()
    assert not {stall_id, "5" * 8} & library.held()
    assert library.row_ids == {row[0] for row in library.db.execute("SELECT id FROM replays")}
    # Full storage refuses uploads only: a replay that is stored can still be saved.
    waiting = json.loads(call("PUT", f"/api/replays/m1/g3?ticket={tickets['ra']}", packed)[1])["id"]
    reserve, library.reserve = library.reserve, 2 ** 62
    assert call("PUT", f"/api/replays/m1/g4?ticket={tickets['ra']}", packed)[0] == 507
    status, body, _ = call("PUT", f"/api/replays/m1/g1?ticket={tickets['ra']}", packed)
    assert status == 200 and json.loads(body) == {"id": first["id"], "have": True, "expires": 0, "saved": True,
                                                  "uploaded": first["uploaded"], "link": first["link"]}
    assert call("POST", f"/api/replays/{waiting}/save", b"")[0] == 200
    library.reserve = reserve
    # A row whose write never finished (a stop between the row and the file) is not "stored".
    library.db.execute("UPDATE replays SET missing = 1, saved = 0 WHERE id = ?", (first["id"],))
    library.db.commit()
    again = json.loads(call("PUT", f"/api/replays/m1/g1?ticket={tickets['ra']}", packed)[1])
    assert again["id"] != first["id"] and call("GET", "/api/replays/" + again["id"])[0] == 200
    # A failure after the row was shown never removes a saved replay: the failure path drops
    # unsaved rows only.
    with library.lock:
        assert library.drop_row(library.db.execute("SELECT n FROM replays WHERE id = ?", (waiting,)).fetchone()[0],
                                unsaved_only=True) is False
        library.db.rollback()
    assert call("GET", "/api/replays/" + waiting)[0] == 200
    # The room's cap counts the replays it has stored now: a room that has played more than 40
    # games is taken again once its old unsaved ones were swept.
    rooms.add_match("longroom", ("wa", "Wes"), ("wb", "Xia"), "private")
    long_ticket = urllib.parse.quote(rooms.mint("longroom", "wa"))
    for index in range(REPLAY_ROOM_MAX):
        library.db.execute(
            "INSERT INTO replays (id, room, match_id, game_id, mode, uploaded, missing, size, raw_size, sha256, "
            "players, teams, stage, stage_frame, frames, seconds, file_time, file_mode, result, uploader) VALUES "
            "(?, 'longroom', 'longroom', ?, 'private', ?, 0, 0, 0, '', 2, 0, 1, 1, 60, 1, 0, 2, 'null', 'Wes')",
            (f"long{index:04d}", f"g{index + 1}", int(clock()) - 30))
    library.db.commit()
    status, body, _ = call("PUT", f"/api/replays/m1/g100?ticket={long_ticket}", packed)
    assert status == 429 and "too many replays" in json.loads(body)["error"]
    library.clock = lambda: clock() + REPLAY_UNSAVED_SECONDS + 5
    assert library.sweep() >= REPLAY_ROOM_MAX
    library.clock = clock
    assert library.db.execute("SELECT COUNT(*) FROM replays WHERE room = 'longroom'").fetchone()[0] == 0
    status, body, _ = call("PUT", f"/api/replays/m1/g100?ticket={long_ticket}", packed)
    assert status == 201 and json.loads(body)["id"] == library.db.execute(
        "SELECT id FROM replays WHERE room = 'longroom'").fetchone()[0]
    attempts, library.room_attempts = library.room_attempts, 2
    library.attempts.clear()
    answers = [call("PUT", f"/api/replays/m1/g5?ticket={tickets['oa']}", b"junk")[0] for _ in range(3)]
    assert answers == [400, 400, 429], answers
    library.room_attempts = attempts
    gets, library.gets_per_minute = library.gets_per_minute, 1
    library.gets.clear()
    assert [call("GET", "/api/replays")[0] for _ in range(2)] == [200, 429]
    library.gets_per_minute = gets
    assert replay_address_key("2001:db8:1:2:3:4:5:6") == replay_address_key("2001:db8:1:2::9") == "2001:db8:1:2::/64"
    assert replay_address_key("203.0.113.7") == "203.0.113.7"
    replay_migration_self_test(data)
    replay_partial_self_test(server, site)
    replay_early_self_test()
    print("PASS: replay library: the .sse reader, every room's game uploaded once under the room's own key "
          "(casual, ranked, With Friends), the room's reserved id told at creation and after each stored game "
          "and released when the room closes, never two rooms' the same, nothing saved by the server (an "
          "unsaved ranked game is swept), a ranked set's id or 403, size, file and player-count refusals, the "
          "room's attempt limit and its cap of stored replays, search of saved replays only (no filter lists "
          "an unsaved one) and its time budget, link-only replays "
          "out of the search, download packed and as a .sse file, save by anyone with the id (404 before it is "
          "stored, the per-address limit before the body, the socket timeout, the hourly limit), one save a "
          "game (a later save answers the same, writes nothing and counts toward no limit), synchronous FULL, the page "
          "(escaped names, saved, unsaved, unknown, moved, saved with its file missing), the 15-minute sweep "
          "(saved replays stay), an id used again only after the sweep and never a saved one, the volume "
          "marker, .part files, full storage, databases of the earlier builds opened in place (schema 6)")


def replay_migration_self_test(data):
    """Databases of the two earlier builds are opened in place: every saved row stays saved (the
    second build's "ranked set" rows too), old ids still download, and what is unsaved, ranked or
    not, goes after its time."""
    packed = zlib.compress(data)

    def build(schema, rows, with_members):
        folder = tempfile.mkdtemp(prefix="subspace-replays-old-")
        files = os.path.join(folder, "files")
        db = sqlite3.connect(os.path.join(folder, "subspace-replays.db"))
        db.executescript(REPLAY_FIRST_SLICE_SCHEMA)
        if schema:
            db.execute("ALTER TABLE replays ADD COLUMN room_players TEXT NOT NULL DEFAULT '[]'")
            db.execute("INSERT INTO replay_meta VALUES ('schema', ?)", (schema,))
        if schema == "3":
            db.execute("ALTER TABLE replays ADD COLUMN link_only INTEGER NOT NULL DEFAULT 0")
        for index, (replay_id, mode, saved, by, uploaded) in enumerate(rows):
            db.execute("INSERT INTO replays (id, room, match_id, game_id, mode, uploaded, saved, saved_by, saved_at, "
                       "missing, size, raw_size, sha256, players, teams, stage, stage_frame, frames, seconds, "
                       "file_time, file_mode, result, uploader) VALUES (?, 'oldroom', 'm', ?, ?, ?, ?, ?, ?, 0, ?, ?, "
                       "?, 2, 0, 33, 27, 18000, 300, 0, 2, 'null', 'Alice')",
                       (replay_id, f"g{index}", mode, uploaded, saved, by, uploaded if saved else None, len(packed),
                        len(data), hashlib.sha256(data).hexdigest()))
            for slot, name in enumerate(("Alice", "Bob")):
                db.execute("INSERT INTO replay_players VALUES (?, ?, ?, ?, 21, 18, 18, 0, 0, 0, ?)",
                           (index + 1, slot, name, name.casefold(), slot))
                if with_members:
                    db.execute("INSERT INTO replay_members VALUES (?, ?, ?, ?, NULL)",
                               (index + 1, slot, name, "0" * 64))
            os.makedirs(os.path.join(files, replay_id[:2]), exist_ok=True)
            with open(os.path.join(files, replay_id[:2], replay_id), "wb") as out:
                out.write(packed)
        db.commit()
        db.close()
        return folder, files

    now = int(time.time())
    # The first slice: 32-hex ids, replay_members, no room_players, no schema number.
    folder, files = build(None, (("a" * 32, "casual", 1, "Bob", now - 86400), ("b" * 32, "ranked", 0, None, now - 3000),
                                 ("c" * 32, "casual", 0, None, now - 3000), ("d" * 32, "casual", 0, None, now - 60)),
                          True)
    library = ReplayLibrary(folder, files, reserve=0)
    try:
        library.reconcile()
        assert library.sweep() == 2     # the two of 50 minutes ago, the ranked one like the casual one
        kept = library.db.execute("SELECT id, saved, saved_by, room_players, missing, link_only FROM replays "
                                  "ORDER BY n").fetchall()
        assert kept == [("a" * 32, 1, "Bob", '["Alice", "Bob"]', 0, 0),
                        ("d" * 32, 0, None, '["Alice", "Bob"]', 0, 0)], kept
        assert library.fetch("a" * 32)[0] == packed and library.fetch("b" * 32) is None
        assert library.describe("a" * 32)["saved_by"] == "Bob" and not os.path.exists(library.file("c" * 32))
        assert library.save("d" * 32)[0] == 200 and library.search({"name": ["alice"]})[0] == 200
        assert len(library.search({})[1]) == 2
        # Schema 4 on the first slice's table: every old row is a finished game.
        assert library.db.execute("SELECT COUNT(*), SUM(unfinished) FROM replays").fetchone() == (2, 0)
        assert library.db.execute("SELECT value FROM replay_meta WHERE name = 'schema'").fetchone() == ("6",)
        assert library.db.execute("SELECT COUNT(*) FROM replay_replacing").fetchone() == (0,)
        assert all("unfinished" not in row for row in library.search({})[1])
        assert library.describe("a" * 32)["unfinished"] is False
    finally:
        library.close()
    again = ReplayLibrary(folder, files, reserve=0)     # a second start changes nothing
    try:
        assert again.db.execute("SELECT COUNT(*), SUM(saved) FROM replays").fetchone() == (2, 2)
        assert again.db.execute("SELECT COUNT(*) FROM replay_members").fetchone()[0] == 4
    finally:
        again.close()
    shutil.rmtree(folder, ignore_errors=True)
    # The second build (schema 2): it saved every ranked game by itself, as "ranked set". Those
    # rows stay saved; an unsaved ranked row is now an unsaved replay like any other.
    folder, files = build("2", (("r2r2r2r2", "ranked", 1, REPLAY_RANKED_SAVER, now - 86400),
                                ("s3s3s3s3", "casual", 1, REPLAY_LINK_SAVER, now - 86400),
                                ("t4t4t4t4", "ranked", 0, None, now - 3000),
                                ("u5u5u5u5", "ranked", 0, None, now - 60)), False)
    library = ReplayLibrary(folder, files, reserve=0)
    try:
        library.reconcile()
        assert "link_only" in [row[1] for row in library.db.execute("PRAGMA table_info(replays)")]
        assert library.db.execute("SELECT value FROM replay_meta WHERE name = 'schema'").fetchone() == (REPLAY_SCHEMA,)
        assert library.sweep() == 1 and not os.path.exists(library.file("t4t4t4t4"))
        kept = library.db.execute("SELECT id, saved, saved_by, link_only FROM replays ORDER BY n").fetchall()
        assert kept == [("r2r2r2r2", 1, REPLAY_RANKED_SAVER, 0), ("s3s3s3s3", 1, REPLAY_LINK_SAVER, 0),
                        ("u5u5u5u5", 0, None, 0)], kept
        # The search lists the two saved rows; the unsaved ranked one is there by its id only.
        assert library.fetch("r2r2r2r2")[0] == packed and library.fetch("u5u5u5u5")[0] == packed
        assert [row["id"] for row in library.search({})[1]] == ["s3s3s3s3", "r2r2r2r2"]
        assert library.search({"saved": ["0"]}) == (200, []) and library.synchronous == "full"
        assert "an earlier rule" in replay_page_html(library.describe("r2r2r2r2"), "", now)
        library.clock = lambda: now + 10 * REPLAY_UNSAVED_SECONDS
        assert library.sweep() == 1 and library.fetch("r2r2r2r2")[0] == packed
        assert [row[0] for row in library.db.execute("SELECT id FROM replays ORDER BY n")] == ["r2r2r2r2", "s3s3s3s3"]
        assert library.db.execute("SELECT COUNT(*), SUM(unfinished) FROM replays").fetchone() == (2, 0)
    finally:
        library.close()
    shutil.rmtree(folder, ignore_errors=True)
    # The build before this one (schema 3: link_only, no unfinished column, no replay_replacing
    # table): the column is added (0: every row a finished game), nothing else changes, and an
    # unfinished game is then stored, replaced and listed beside the old rows.
    folder, files = build("3", (("v6v6v6v6", "casual", 1, REPLAY_LINK_SAVER, now - 86400),
                                ("w7w7w7w7", "ranked", 0, None, now - 60)), False)
    before = sqlite3.connect(os.path.join(folder, "subspace-replays.db"))
    assert "unfinished" not in [row[1] for row in before.execute("PRAGMA table_info(replays)")]
    was = before.execute("SELECT * FROM replays ORDER BY n").fetchall()
    before.close()
    for start in range(2):      # the second start changes nothing
        library = ReplayLibrary(folder, files, reserve=0)
        try:
            library.reconcile()
            columns = [row[1] for row in library.db.execute("PRAGMA table_info(replays)")]
            assert columns[-3:] == ["unfinished", "disputed", "early"] and columns.count("early") == 1, columns
            assert library.db.execute("SELECT value FROM replay_meta WHERE name = 'schema'").fetchone() == ("6",)
            assert [row[:-3] for row in library.db.execute("SELECT * FROM replays ORDER BY n")][:2] == was
            assert ([row[-3:] for row in library.db.execute("SELECT * FROM replays ORDER BY n")] ==
                    ([(0, 0, 0), (0, 0, 0), (1, 1, 0)] if start else [(0, 0, 0), (0, 0, 0)]))
            assert library.db.execute("SELECT COUNT(*) FROM replay_replacing").fetchone() == (0,)
            assert library.sweep() == 0 and library.fetch("w7w7w7w7")[0] == packed
            assert [row["id"] for row in library.search({})[1]][-1] == "v6v6v6v6"
            if not start:
                cut = test_replay_file(["Alice", "Bob"], [0x15, 0x06], seconds=20, unfinished=True, frames=1200)
                status, claim = library.claim(("newroom", "newroom", "g1"), 100)
                status, reply = library.store(zlib.compress(cut), cut, parse_replay(cut), "newroom", "newroom", "g1",
                                              "casual", [], "Alice", claim)
                assert status == 201 and reply["unfinished"] is True and library.save(reply["id"])[0] == 200
                assert [row.get("unfinished") for row in library.search({})[1]] == [True, None]
                # The players' games differed: the mark, after the upload and before it.
                library.dispute(reply["id"])
                deadline = time.monotonic() + 5
                while not library.describe(reply["id"])["disputed"] and time.monotonic() < deadline:
                    time.sleep(0.02)
                assert [row.get("disputed") for row in library.search({})[1]] == [True, None]
                assert [len(library.search({"disputed": [value]})[1]) for value in ("1", "0")] == [1, 1]
                assert library.search({"disputed": ["x"]})[0] == 400
                assert "Disputed: the two players' games did not match" in replay_page_html(
                    library.describe(reply["id"]), "", now)
                assert "Disputed" not in replay_page_html(library.describe("v6v6v6v6"), "", now)
        finally:
            library.close()
    # The build before this one runs on this database again (schema "4": it writes its own number, its
    # INSERT does not name the disputed column) and then this one: no row and no mark is lost.
    old = sqlite3.connect(os.path.join(folder, "subspace-replays.db"))
    old.execute("UPDATE replay_meta SET value = '4' WHERE name = 'schema'")
    old.execute("INSERT INTO replays (id, room, match_id, game_id, mode, uploaded, missing, size, raw_size, sha256, "
                "players, teams, stage, stage_frame, frames, seconds, file_time, file_mode, result, uploader, "
                "room_players, link_only, unfinished) SELECT 'x8x8x8x8', room, match_id, 'g9', mode, uploaded, 1, size, "
                "raw_size, sha256, players, teams, stage, stage_frame, frames, seconds, file_time, file_mode, result, "
                "uploader, room_players, link_only, unfinished FROM replays WHERE id = 'w7w7w7w7'")
    old.commit()
    old.close()
    library = ReplayLibrary(folder, files, reserve=0)
    try:
        assert library.db.execute("SELECT value FROM replay_meta WHERE name = 'schema'").fetchone() == ("6",)
        assert library.db.execute("SELECT disputed FROM replays ORDER BY n").fetchall() == [(0,), (0,), (1,), (0,)]
    finally:
        library.close()
    shutil.rmtree(folder, ignore_errors=True)


REPLAY_FIRST_SLICE_SCHEMA = """
    CREATE TABLE replay_meta (name TEXT PRIMARY KEY, value TEXT NOT NULL);
    CREATE TABLE replays (
        n INTEGER PRIMARY KEY AUTOINCREMENT, id TEXT UNIQUE NOT NULL, room TEXT NOT NULL, match_id TEXT NOT NULL,
        game_id TEXT NOT NULL, mode TEXT NOT NULL, uploaded INTEGER NOT NULL, saved INTEGER NOT NULL DEFAULT 0,
        saved_by TEXT, saved_at INTEGER, missing INTEGER NOT NULL DEFAULT 0, size INTEGER NOT NULL,
        raw_size INTEGER NOT NULL, sha256 TEXT NOT NULL, players INTEGER NOT NULL, teams INTEGER NOT NULL,
        stage INTEGER NOT NULL, stage_frame INTEGER NOT NULL, frames INTEGER NOT NULL, seconds INTEGER NOT NULL,
        file_time INTEGER NOT NULL, file_mode INTEGER NOT NULL, result TEXT NOT NULL, uploader TEXT NOT NULL,
        UNIQUE (room, match_id, game_id));
    CREATE TABLE replay_players (
        replay INTEGER NOT NULL, port INTEGER NOT NULL, name TEXT NOT NULL, name_key TEXT NOT NULL,
        character INTEGER NOT NULL, icon INTEGER NOT NULL, grp INTEGER NOT NULL, colour INTEGER NOT NULL,
        team INTEGER NOT NULL, cpu INTEGER NOT NULL, member INTEGER, PRIMARY KEY (replay, port));
    CREATE TABLE replay_members (
        replay INTEGER NOT NULL, slot INTEGER NOT NULL, name TEXT NOT NULL, id_hash TEXT NOT NULL, account INTEGER);
    CREATE INDEX replay_members_replay ON replay_members (replay);
"""


def accounts_self_test():
    """Accounts and friends: every message of the contract (accounts-stage/contract.md) and every
    threat it names, against servers of its own in folders of their own. Invented names only."""
    global log
    results, lines, secrets_used, servers, folders = [], [], [], [], []
    plain = log
    counter = [0]

    def kept(event, **fields):
        lines.append(json.dumps({"ev": event, **fields}, default=str))
        plain(event, **fields)

    def check(name, passed, detail=""):
        results.append((name, bool(passed)))
        if not passed:
            print(f"FAIL: accounts: {name} [{detail}]", flush=True)

    def part(name, body):
        try:
            body()
        except Exception as error:
            check(f"{name}: the test ran to its end", False, f"{error!r} {traceback.format_exc()[-1800:]}")

    def folder():
        folders.append(tempfile.TemporaryDirectory())
        return folders[-1].name

    def start(data):
        server = Server(("127.0.0.1", self_test_port()), data, sweep_seconds=3600)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        servers.append(server)
        if server.accounts:
            server.accounts.scrypt["n"] = 2 ** 10       # the real cost is measured once, below
            server.accounts.limit["calls"] = (0, 60)
            for name in ("friends", "searches", "adds", "invites", "pair", "messages", "chats", "chats_in"):
                server.social.limit[name] = (0, server.social.limit[name][1])
        return server

    def stop(server):
        servers.remove(server)
        server.shutdown()
        server.server_close()
        server.ladder.db.close()
        server.ladder.accounts.close()
        if server.replays:
            server.replays.close()

    def address():
        counter[0] += 1
        return f"198.51.{100 + counter[0] // 250}.{1 + counter[0] % 250}"

    def call(server, method, path, body=None, token=None, where=None):
        """(status, reply) of one request, as the proxy would pass it on for the address `where`."""
        headers = {"Content-Type": "application/json", "X-Forwarded-For": where or address()}
        if token:
            headers["Authorization"] = "Bearer " + token
        request = urllib.request.Request(f"http://127.0.0.1:{server.server_port}{path}",
                                         json.dumps(body).encode() if body is not None else None, headers, method=method)
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                status, data = response.status, response.read()
        except urllib.error.HTTPError as error:
            status, data = error.code, error.read()
        try:
            return status, json.loads(data)
        except ValueError:
            return status, {}

    def code_of(answer):
        return answer[0], answer[1].get("code")

    def sql(server, text, *values):
        with server.ladder.lock:
            return server.ladder.accounts.execute(text, values).fetchall()

    def register(server, name, password=None, where=None):
        password = password or pw(name)
        secrets_used.append(password)
        status, reply = call(server, "POST", "/v1/account/register", {"name": name, "password": password}, where=where)
        if status == 201:
            secrets_used.append(reply["token"])
        return status, reply

    def pw(name):
        """A password of the tests."""
        return "pw " + hashlib.sha256(str(name).encode()).hexdigest()[:12] + " 123"

    def enter(server, name, password=None, where=None):
        body = {"name": name} if password is None else {"name": name, "password": password}
        status, reply = call(server, "POST", "/v1/account/enter", body, where=where)
        if reply.get("token"):
            secrets_used.append(reply["token"])
        return status, reply

    def queue(server, name, mode="casual", keep=False, **more):
        """The first answer ("queued" or "error") of a queue socket; with keep the socket stays."""
        client = FeedTestSocket(server.server_port, "/v1/queue")
        client.send({"t": "queue", "name": name, "version": "Subspace-1.2.0", "max_ping": 120, "mode": mode, **more})
        answer, deadline = {}, time.monotonic() + 5
        while not answer and time.monotonic() < deadline:
            try:
                message = client.read(deadline - time.monotonic())
            except EOFError:
                break
            if message and message.get("t") in ("queued", "error"):
                answer = message
        if keep:
            return answer, client
        client.close()
        settle(server)
        return answer

    def settle(server):
        """Waits until nobody is in the queue any more."""
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            with server.matchmaker.lock:
                if not server.matchmaker.waiting:
                    break
            time.sleep(0.02)

    def waiting(server, count=1):
        deadline = time.monotonic() + 2
        while True:
            with server.matchmaker.lock:
                found = [(entry.name, entry.profile["id"] if entry.profile else None)
                         for entry in server.matchmaker.waiting]
            if len(found) >= count or time.monotonic() > deadline:
                return found
            time.sleep(0.02)

    def live(server, token, where=None):
        client = FeedTestSocket(server.server_port, "/v1/social/live", where or address())
        client.send({"t": "auth", "token": token})
        client.ok = client.take("ok", 3)
        return client

    def quiet(client, kind, seconds=0.5):
        """Nothing of this kind comes in this time."""
        return client.take(kind, seconds) is None

    def players_of(path):
        db = sqlite3.connect(path)
        try:
            return (db.execute("SELECT id, key_hash, name, name_key, created FROM players ORDER BY id").fetchall(),
                    {row[0] for row in db.execute("SELECT name FROM sqlite_master WHERE type = 'table'")})
        finally:
            db.close()

    def key_of(number):
        return f"{number:064x}"

    def old_file(data, names, ratings):
        """The accounts file and the season's ladder as the server of before leaves them."""
        ladder = Ladder(data)
        ids = {name: ladder.claim(key_of(number), name)[0]["id"] for number, name in enumerate(names, 1)}
        for name, rating in ratings.items():
            ladder.db.execute("UPDATE ratings SET rating = ?, wins = 3 WHERE player = ?", (rating, ids[name]))
        ladder.db.commit()
        ladder.db.close()
        ladder.accounts.close()
        return ids

    def logged(event, since=0):
        return [json.loads(line) for line in lines[since:] if json.loads(line).get("ev") == event]

    # 1. Names and limits, without a server.

    def names_and_limits():
        check("names: id_key, kept for the server of before, is the ASCII letters in lower case and the ASCII digits; a "
              "name with a letter that is not ASCII has none",
              account_id_key("A.l-i_ce 9") == "alice9" and account_id_key("\u00dcn\u00ef") == "" and
              account_id_key("\u0130x\uff21") == "" and account_id_key("BOB") == account_id_key("bob") == "bob" and
              account_id_key("B0b") == "b0b" and account_id_key("al1ce") != account_id_key("alice") and
              account_id_key("corn") != account_id_key("com") and account_id_key("Av\u0430") == "" and
              "account_skeleton" not in globals() and "account_guard_key" not in globals())
        check("settings of the owner (2026-12-24 night): the quiet time after a decline or a remove is 10 days; a "
              "password has 5 or more characters and no other rule; the name search needs 2 letters and gives 20 names; "
              "a guest plays ranked",
              SOCIAL_DECLINED_SECONDS == 10 * 24 * 3600 and ACCOUNT_PASSWORD_MIN == 5 and
              not hasattr(Accounts, "weak_password") and "ACCOUNT_COMMON_PASSWORDS" not in globals() and
              SOCIAL_SEARCH_MIN == 2 and SOCIAL_SEARCH_RESULTS == 20 and ACCOUNT_GUESTS_PLAY_RANKED is True)
        clock = [100.0]
        limits = Limits(lambda: clock[0])
        first = [limits.take("k", (2, 10)) for _ in range(3)]
        full = limits.full("k", (2, 10))
        clock[0] += 10
        again = limits.take("k", (2, 10))
        limits.add("j")
        limits.add("j")
        both = [limits.take_all([("p", (2, 10)), ("q", (1, 10))]) for _ in range(2)]
        limits.untake("q")
        third = limits.take_all([("p", (2, 10)), ("q", (1, 10))])
        check("limits: several keys are counted in one step or not at all (take_all); untake takes the newest back",
              both == [True, False] and third and limits.full("p", (2, 10)) and limits.full("q", (1, 10)) and
              len(limits.times["p"]) == 2, f"{both} {third}")
        check("limits: `most` in `seconds`, then no more until the oldest is that old; 0 = no limit; cleared",
              first == [True, True, False] and full and again and not limits.full("k", (2, 10)) and
              limits.full("j", (2, 10)) and not limits.full("j", (0, 10)) and limits.take("j", (0, 10)) and
              (limits.clear("j") or not limits.full("j", (2, 10))), f"{first} {full} {again}")

    # 2. The first start on a file of before, the app of before on the new server, and the way back.

    def migration():
        data = folder()
        names = ("Alice", "A.lice", "Bob", "B0b", "\u00dcn\u00ef", "Mila", "Ca.rl", "C-arl", "Zed")
        ids = old_file(data, names, {"Alice": 1234, "A.lice": 1050, "Zed": 1111})
        path = os.path.join(data, "subspace-accounts.db")
        before, tables_before = players_of(path)
        mark = len(lines)
        server = start(data)
        copies = [name for name in os.listdir(data) if name.startswith("subspace-accounts.db.before-accounts-")]
        copy, copy_tables = players_of(os.path.join(data, copies[0])) if len(copies) == 1 else (None, set())
        after, tables_after = players_of(path)
        stamp = copies[0].rpartition(".before-accounts-")[2] if copies else "?"
        ladder_copies = [name for name in os.listdir(data) if name.startswith("subspace-ladder-") and
                         ".before-accounts-" in name]
        ladder_copy = sqlite3.connect(os.path.join(data, ladder_copies[0])) if len(ladder_copies) == 1 else None
        copied = dict(ladder_copy.execute("SELECT player, rating FROM ratings")) if ladder_copy else {}
        if ladder_copy:
            ladder_copy.close()
        meta = dict(sql(server, "SELECT key, value FROM account_meta"))
        check("migration: the season's ladder file is copied in the same step under the same stamp (the ratings are in "
              "it, by players.id: both copies go back together); both names are kept in account_meta; no .tmp is left",
              len(ladder_copies) == 1 and ladder_copies[0].endswith(".before-accounts-" + stamp) and
              copied.get(ids["Alice"]) == 1234 and copied.get(ids["Zed"]) == 1111 and len(copied) == 9 and
              meta.get("backup") == copies[0] and meta.get("backup_ladder") == ladder_copies[0] and
              not [name for name in os.listdir(data) if name.endswith(".tmp")], f"{ladder_copies} {copied} {meta}")
        index = sql(server, "SELECT COUNT(*) FROM name_index")[0]
        columns = {table: [row[1] for row in sql(server, f"PRAGMA table_info({table})")] for table in ("account", "name_index")}
        check("migration: the first start copies the file (subspace-accounts.db.before-accounts-<utc>) and the copy "
              "holds every row; then the new tables are there and no row of players has changed",
              len(copies) == 1 and copy == before and "account_meta" not in copy_tables and after == before and
              tables_after - tables_before == {"account", "name_index", "session", "friend", "block", "account_meta"},
              f"{copies} {tables_after - tables_before}")
        check("migration: every row of before is in name_index, and no table has a look-alike column",
              index == (9,) and len(logged("accounts_migrated", mark)) == 1 and
              columns["name_index"] == ["player", "id_key"] and "skeleton" not in columns["account"],
              f"{index} {columns}")
        status = call(server, "GET", "/v1/status")
        check("status: GET /v1/status says accounts 1", status[0] == 200 and status[1].get("accounts") == 1 and
              "waiting" in status[1], str(status))
        # An app of before (1.2.0, the current build) on the new server: as today.
        own = queue(server, "Alice", "ranked", key=key_of(1))
        thief = queue(server, "ALICE", "ranked", key=key_of(50))
        by_key = call(server, "POST", "/v1/profile", {"key": key_of(1)})
        by_name = call(server, "POST", "/v1/profile", {"name": "alice"})
        bad = [call(server, "POST", "/v1/profile", body)[0] for body in ({}, {"key": "zz", "name": "Alice"}, {"name": ""})]
        check("old app: its key plays ranked on its row with its rating, another key that types the name gets 'Name "
              "already registered.', /v1/profile by key is as before; by name (public) gives the same rating",
              (own.get("t"), own.get("rating"), own.get("wins")) == ("queued", 1234, 3) and
              thief.get("error") == "Name already registered." and by_key == (200, {"rating": 1234, "wins": 3, "losses": 0})
              and by_name == by_key and bad == [400, 400, 400], f"{own} {thief} {by_key} {by_name} {bad}")
        guest = queue(server, "zed", "ranked")
        made = queue(server, "Guesty", "ranked")
        guest_row = sql(server, "SELECT key_hash FROM players WHERE name = 'Guesty'")
        old_on_guest = queue(server, "guesty", "ranked", key=key_of(70))
        check("mixed apps (review C5): a guest name first used by a new app is a guest name for an app of before too: "
              "its key plays on that row; no row is made for the key; a name bound to a real key is still refused",
              (old_on_guest.get("t"), old_on_guest.get("rating")) == ("queued", 1000) and
              sql(server, "SELECT COUNT(*) FROM players WHERE key_hash = ?",
                  hashlib.sha256(key_of(70).encode()).hexdigest()) == [(0,)] and
              queue(server, "Zed", "ranked", key=key_of(70)).get("error") == "Name already registered.",
              str(old_on_guest))
        check("guest: ranked without a key finds the row by the name as anyone types it (a name of before is free: its "
              "rating is used); a name nobody used gets a row at the start rating",
              (guest.get("t"), guest.get("rating")) == ("queued", 1111) and (made.get("t"), made.get("rating")) ==
              ("queued", 1000) and len(guest_row) == 1 and guest_row[0][0].startswith("guest:"), f"{guest} {made}")
        # Registering: which row is taken.
        mark = len(lines)
        taken = register(server, "alice")
        row = sql(server, "SELECT id, key_hash, name FROM players WHERE name_key = 'alice'")
        account = sql(server, "SELECT player, id_key, old_key_hash FROM account WHERE id_key = 'alice'")
        noted = logged("account_registered", mark)
        check("register: the row with the same name is taken: its id and rating stay, its key_hash is replaced (the old "
              "one is kept in account.old_key_hash)",
              taken[0] == 201 and taken[1].get("name") == "alice" and row and row[0][0] == ids["Alice"] and
              row[0][1].startswith("acct:") and account == [(ids["Alice"], "alice",
                                                             hashlib.sha256(key_of(1).encode()).hexdigest())] and
              call(server, "POST", "/v1/profile", {"name": "Alice"})[1].get("rating") == 1234 and
              noted and noted[0].get("row") == "of before", f"{taken[0]} {row} {account} {noted}")
        ranked = queue(server, "Alice", "ranked", key=key_of(1))
        casual = queue(server, "ALICE")
        moved = queue(server, "Alyce", "ranked", key=key_of(1))
        still = sql(server, "SELECT name FROM players WHERE id = ?", ids["Alice"])
        check("old app after its name was registered: the name (in upper or lower case) answers "
              "'This name has a password now...' in both queues; under another name its key starts a new row at the "
              "start rating; the registered row is not renamed",
              ranked.get("error") == ACCOUNT_GUARDED and casual.get("error") == ACCOUNT_GUARDED and
              (moved.get("t"), moved.get("rating")) == ("queued", 1000) and still == [("alice",)] and
              len(sql(server, "SELECT id FROM players WHERE name = 'Alyce'")) == 1, f"{ranked} {casual} {moved} {still}")
        near = queue(server, "A.lice", "ranked", key=key_of(2))
        away = queue(server, "Alba", "ranked", key=key_of(2))
        entry = sql(server, "SELECT p.name, n.id_key FROM players p JOIN name_index n ON n.player = p.id "
                            "WHERE p.id = ?", ids["A.lice"])
        check("a name that differs from a registered one by a sign only (A.lice beside alice) is its own: its key plays on "
              "its row and can take it to another name, and name_index follows the rename",
              (near.get("t"), near.get("rating")) == ("queued", 1050) == (away.get("t"), away.get("rating")) and
              entry == [("Alba", "alba")], f"{near} {away} {entry}")
        plain = register(server, "Carl")
        dotted = register(server, "ca.rl")
        other = queue(server, "C-arl", "ranked", key=key_of(8))
        carls = sql(server, "SELECT p.name, a.player, a.id_key FROM account a JOIN players p ON p.id = a.player "
                            "WHERE p.name_key IN ('carl', 'ca.rl') ORDER BY p.name_key")
        check("register: Carl beside the old rows Ca.rl and C-arl is a new row; ca.rl takes the row with that name; both "
              "are accounts with an id_key of their own; C-arl still plays",
              plain[0] == dotted[0] == 201 and carls[0] == ("ca.rl", ids["Ca.rl"], "=ca.rl") and
              carls[1][0] == "Carl" and carls[1][1] not in ids.values() and carls[1][2] == "carl" and
              other.get("t") == "queued", f"{plain[0]} {dotted[0]} {carls} {other}")
        alike = [register(server, name)[0] for name in ("M1la", "Mlla")]
        real = register(server, "Mila")
        later = code_of(register(server, "M1la"))
        twin = register(server, "B0b")
        key_still = queue(server, "Bob", "ranked", key=key_of(3))
        bob_then = sql(server, "SELECT name FROM players WHERE id = ?", ids["Bob"])
        guest_alike = code_of(enter(server, "Mi1a"))
        key_moved = queue(server, "Robert", "ranked", key=key_of(3))
        bob_row = sql(server, "SELECT name FROM players WHERE id = ?", ids["Bob"])
        check("look-alikes are allowed (the owner, 2026-12-24 night): names that only look like an old ranked name "
              "(M1la, Mlla beside Mila) register as names of their own, on new rows; the old name registers on its own "
              "row; the very same name again is 409 taken; B0b registers while Bob, not registered, keeps playing by its "
              "key on its row under its name (nobody is moved to a new name); a guest may enter as another look-alike; "
              "a key still renames its own row when its player types a new name",
              alike == [201, 201] and real[0] == 201 and later == (409, "taken") and twin[0] == 201 and
              sql(server, "SELECT player FROM account WHERE id_key IN ('mila', 'b0b') ORDER BY player") ==
              [(ids["B0b"],), (ids["Mila"],)] and
              sql(server, "SELECT COUNT(*) FROM account WHERE id_key IN ('m1la', 'mlla') AND player NOT IN (?, ?)",
                  ids["Mila"], ids["B0b"]) == [(2,)] and
              key_still.get("t") == "queued" and bob_then == [("Bob",)] and guest_alike == (200, None) and
              key_moved.get("t") == "queued" and bob_row == [("Robert",)],
              f"{alike} {real[0]} {later} {twin[0]} {key_still} {bob_then} {guest_alike} {key_moved}")
        odd = "\u00dcn\u00ef"
        free = enter(server, odd), queue(server, odd, "ranked", key=key_of(5)).get("t")
        own = register(server, odd)
        check("a name of before with letters that are not ASCII enters, its key plays, and it can be registered: on its row",
              free == ((200, {"name": odd, "registered": False}), "queued") and own[0] == 201 and
              sql(server, "SELECT player, id_key FROM account WHERE player = ?", ids[odd]) ==
              [(ids[odd], "=" + odd.casefold())] and code_of(enter(server, odd)) == (401, "password"), f"{free} {own[0]}")
        kept_ids = {row[0] for row in sql(server, "SELECT id FROM players")}
        check("no row of players was deleted", set(ids.values()) <= kept_ids and len(kept_ids) == 14, str(sorted(kept_ids)))
        # A second start: nothing is copied or made again.
        stop(server)
        mark = len(lines)
        server = start(data)
        copies = [name for name in os.listdir(data) if name.startswith("subspace-accounts.db.before-accounts-")]
        check("migration: a later start makes no second copy and keeps the accounts",
              len(copies) == 1 and not logged("accounts_migrated", mark) and
              code_of(enter(server, "Alice", pw("alice"))) == (200, None) and
              sql(server, "SELECT COUNT(*) FROM account") == [(8,)])
        stop(server)
        original, mark = Accounts.reindex, len(lines)

        def broken_start(self):
            raise RuntimeError("the self-test's fault")

        Accounts.reindex = broken_start
        try:
            Server(("127.0.0.1", self_test_port()), data, sweep_seconds=3600)
            started = True
        except RuntimeError:
            started = False
        finally:
            Accounts.reindex = original
        check("fail closed (review C4): a file that has accounts and a start that cannot set them up: the server does "
              "not start (it would let anybody play under a registered name), and the log says why",
              not started and len(logged("accounts_failed", mark)) == 1 and
              "does NOT start" in logged("accounts_failed", mark)[0].get("effect", ""))
        # Going back: the server of before runs on the same file (its Ladder, which knows no accounts).
        old = Ladder(data)
        same = old.claim(key_of(3), "Robert")
        refused = [old.claim(key_of(number), name)[1] for number, name in ((1, "alice"), (60, "Mila"), (61, "Guesty"))]
        new = old.claim(key_of(62), "Newbie")
        old.db.close()
        old.accounts.close()
        mark = len(lines)
        server = start(data)
        fresh = sql(server, "SELECT n.id_key FROM name_index n JOIN players p ON p.id = n.player "
                            "WHERE p.name = 'Newbie'")
        check("going back: the server of before runs on the file: a key of before plays on its row; a name registered "
              "or first used by a guest since answers 'Name already registered.'; back on the new server the rows it "
              "made are indexed and the accounts still sign in",
              same[0] and same[0]["id"] == ids["Bob"] and refused == ["Name already registered."] * 3 and new[0] and
              fresh == [("newbie",)] and len(logged("accounts_reindexed", mark)) == 1 and
              enter(server, "mila", pw("Mila"))[0] == 200, f"{same} {refused} {fresh}")
        stop(server)

    def migration_fails():
        """The copy cannot be made, or does not hold the file: no table is added, the server runs as before."""
        original = Accounts.copy_checked
        for fault in ("the copy cannot be written", "the copy is not the file"):
            data = folder()
            old_file(data, ("Hal",), {"Hal": 1300})
            path = os.path.join(data, "subspace-accounts.db")
            before = players_of(path)

            def broken(self, source, digest, target, fault=fault):
                if fault == "the copy cannot be written":
                    raise OSError("the self-test's fault")
                calls = []

                def changing(db):
                    calls.append(1)
                    return len(calls), "not it"

                return original(self, source, changing, target)

            Accounts.copy_checked = broken
            mark = len(lines)
            try:
                server = start(data)
            finally:
                Accounts.copy_checked = original
            status = call(server, "GET", "/v1/status")
            answers = [code_of(call(server, method, target, body)) for method, target, body in (
                ("POST", "/v1/account/enter", {"name": "Hal"}), ("GET", "/v1/social/friends", None),
                ("POST", "/v1/social/add", {"name": "Hal"}))]
            own = queue(server, "Hal", "ranked", key=key_of(1))
            nokey = queue(server, "Hal", "ranked")
            check(f"migration fails ({fault}): the file is as it was, the server runs without accounts (no accounts in "
                  "status, 503 unavailable), and the queue is as before",
                  server.accounts is None and players_of(path) == before and "accounts" not in status[1] and
                  answers == [(503, "unavailable")] * 3 and (own.get("t"), own.get("rating")) == ("queued", 1300) and
                  nokey.get("error") == "Bad queue request." and len(logged("accounts_failed", mark)) == 1 and
                  not [name for name in os.listdir(data) if "before-accounts" in name],
                  f"{status} {answers} {own} {nokey}")
            stop(server)

    # 3. Accounts, passwords, tokens and their limits.

    shared = {}

    def accounts_calls():
        server = shared["server"] = start(folder())
        accounts = server.accounts
        accounts.scrypt["n"] = ACCOUNT_SCRYPT["n"]
        began = time.monotonic()
        made = register(server, "Orla", "correct horse 1")
        took = time.monotonic() - began
        accounts.scrypt["n"] = 2 ** 10
        token = made[1].get("token", "")
        row = sql(server, "SELECT a.salt, a.hash, a.params, p.key_hash FROM account a JOIN players p ON p.id = a.player "
                          "WHERE a.id_key = 'orla'")
        sessions = sql(server, "SELECT token_hash FROM session")
        check("register: 201 name and token; the password is kept as hashlib.scrypt n=2^15 r=8 p=1, 32 bytes, with a "
              "16-byte salt of its own and its parameters; the token is kept as its SHA-256 only",
              made[0] == 201 and made[1].get("name") == "Orla" and len(token) >= 43 and len(row) == 1 and
              len(row[0][0]) == 16 and row[0][2] == "scrypt:32768:8:1:32" and row[0][3].startswith("acct:") and
              row[0][1] == hashlib.scrypt(b"correct horse 1", salt=row[0][0], n=2 ** 15, r=8, p=1, dklen=32,
                                          maxmem=ACCOUNT_SCRYPT_MAXMEM) and
              sessions == [(hashlib.sha256(token.encode()).hexdigest(),)], f"{made[0]} {row and row[0][2]} {took:.2f}s")
        shared["scrypt_seconds"] = took
        guest = enter(server, "  Gus ")
        bad = [code_of(enter(server, name)) for name in ("", "x" * 25, "a\nb", None, 7)]
        check("enter: a name without a password is a guest (200, registered false, no token); a bad name is 400 bad-name",
              guest == (200, {"name": "Gus", "registered": False}) and bad == [(400, "bad-name")] * 5 and
              code_of(call(server, "POST", "/v1/account/enter", {"name": "Gus", "password": 5})) == (400, "bad-request"),
              f"{guest} {bad}")
        twenty = enter(server, "t" * 20)
        longer = [enter(server, "t" * count) for count in (21, 24)]
        old_app = [queue(server, "q" * count).get("t") for count in (20, 21, 24, 25)]
        check("names (the owner, 2026-12-25): a new guest name has 20 characters at most: enter takes 20 and answers 400 "
              "bad-name to 21 and to 24; an app of before (1.2.0), which only queues, "
              "still plays under a kept name of 21 or 24 (queued), and 25 is refused as before",
              GUEST_NAME_NEW_MAX == 20 and twenty == (200, {"name": "t" * 20, "registered": False}) and
              [code_of(answer) for answer in longer] == [(400, "bad-name")] * 2 and
              all(answer[1].get("error") == ACCOUNT_BAD_NAME for answer in longer) and
              old_app == ["queued", "queued", "queued", "error"], f"{twenty} {longer} {old_app}")
        names = ("", "  ", "A" * 21, "\U0001f600" * 21, "a\tb", "a\nb", "Player", " pLAYER ", None, 7, "a b", "a-b",
                 "a_b", "a.b", "Ava!", "<b>", "\u540d\u524d", "\u0418\u0432\u0430\u043d", "\U0001f600", "Ava\u200b", "\u00df", "\u00d7", "\uff21")
        refused = [code_of(register(server, name)) for name in names]
        passwords = [code_of(call(server, "POST", "/v1/account/register", {"name": "Finename", "password": password}))
                     for password in ("4chr", "x" * 129, None, 12345678, "")]
        check("register: no name, one over 20 characters, one with anything but a-z, 0-9 and letters with accents, and Player are 400 bad-name; a password under 5 or over 128 "
              "characters is 400 bad-password", refused == [(400, "bad-name")] * len(names) and
              passwords == [(400, "bad-password")] * 5, f"{refused} {passwords}")
        simple = (("Pwfive", "12345"), ("Pwsame", "aaaaa"), ("Pwnamed", "Pwnamed"), ("Pwknown", "password"),
                  ("Pwblank", " " * 5))
        plain_ones = [call(server, "POST", "/v1/account/register", {"name": name, "password": password})[0]
                      for name, password in simple]
        signed = [enter(server, name, password)[0] for name, password in simple]
        check("passwords (the owner, 2026-12-24 night): 5 or more characters is the only rule: a common one, one of a "
              "single character, the name itself and five spaces all register (201) and sign in",
              plain_ones == [201] * 5 and signed == [200] * 5 and
              sql(server, "SELECT COUNT(*) FROM account WHERE id_key IN ('pwfive', 'pwsame', 'pwnamed', 'pwknown', "
                          "'pwblank')") == [(5,)], f"{plain_ones} {signed}")
        lone = "\ud800"
        odd_text = [code_of(enter(server, lone + "ab")),
                    code_of(call(server, "POST", "/v1/account/register", {"name": "Finename", "password": lone * 9})),
                    code_of(call(server, "POST", "/v1/social/search", {"q": lone * 2}, token=token)),
                    code_of(call(server, "POST", "/v1/social/add", {"name": [lone]}, token=token)),
                    queue(server, lone + "ab").get("error"), queue(server, lone + "ab", "ranked").get("error"),
                    call(server, "POST", "/v1/profile", {"name": lone + "ab"})[0]]
        check("text that is not Unicode (review SEC-7: a lone surrogate) is answered 400 bad-request, never a closed "
              "connection; the queues say 'Bad queue request.'",
              odd_text == [(400, "bad-request")] * 4 + ["Bad queue request."] * 2 + [400],
              str(odd_text))
        real_search, mark = server.social.search, len(lines)

        def faulty(player, q):
            raise ValueError("a text that must not be logged: " + q)

        server.social.search = faulty
        try:
            fault = call(server, "POST", "/v1/social/search", {"q": "hidden words"}, token=token)
        finally:
            server.social.search = real_search
        noted = logged("account_fault", mark)
        del lines[mark:]            # the fault line is this test's own: "no fault was logged" is about the others
        check("a fault inside an account request is answered 500 (code fault) and logged by its type only",
              fault == (500, {"error": "Server fault.", "code": "fault"}) and len(noted) == 1 and
              noted[0].get("error") == "ValueError" and "hidden" not in json.dumps(noted), f"{fault} {noted}")
        del ACCOUNT_LOOPBACK_SAID[:]
        mark = len(lines)
        for _ in range(2):
            with urllib.request.urlopen(urllib.request.Request(
                    f"http://127.0.0.1:{server.server_port}/v1/account/enter", b'{"name": "Gus"}',
                    {"Content-Type": "application/json"}, method="POST"), timeout=20) as response:
                response.read()
        check("deploy check (review SEC-8): account requests from loopback without X-Forwarded-For are said once in "
              "the log (behind such a proxy every player is one address); the limits stay on",
              len(logged("account_loopback", mark)) == 1)
        taken = [code_of(register(server, name)) for name in ("orla", "ORLA", "OrLa", " Orla ")]
        check("register: a registered name is taken, in upper or lower case (409 taken)", taken == [(409, "taken")] * 4, str(taken))
        answers = [enter(server, "Orla"), enter(server, "Orla", "wrong horse 1"), enter(server, "orLA", "correct horse 1"),
                   enter(server, "Gus", "some password")]
        check("enter: a registered name without its password or with a wrong one is 401 password; with it 200, "
              "registered true, a token, and the name as it was registered; a password for a name that has none is 401",
              [code_of(answer) for answer in answers] == [(401, "password"), (401, "password"), (200, None),
                                                          (401, "password")] and
              answers[2][1].get("name") == "Orla" and answers[2][1].get("registered") is True and
              answers[2][1].get("token") not in (None, token), str([code_of(answer) for answer in answers]))
        in_address = call(server, "GET", "/v1/social/friends?token=" + urllib.parse.quote(token))
        in_header = call(server, "GET", "/v1/social/friends", token=token)
        check("a token is read from the Authorization header only, never from the address",
              code_of(in_address) == (401, "signin") and in_header[0] == 200, f"{in_address} {in_header}")
        shared["orla"] = token

    def look_alike_guests():
        server = shared["server"]
        for name in ("Illidan", "Ava", "Mern", "Tobi"):
            assert register(server, name)[0] == 201, name
        same = ("AVA", "aVa", "ILLIDAN", "TOBI")
        entered = [code_of(enter(server, name)) for name in same]
        casual = [queue(server, name).get("code") for name in same]
        ranked = [queue(server, name, "ranked").get("code") for name in same]
        keyed = [queue(server, name, "ranked", key=key_of(300 + n)).get("code") for n, name in enumerate(same)]
        exact = [code_of(enter(server, "ava")), code_of(enter(server, "AVA", pw("Ava")))]
        check("exact names are protected: a registered name in upper or lower case needs "
              "its password: enter 401 password, both queues 'guarded', with a key or without; the account signs in",
              entered == [(401, "password")] * len(same) and casual == ranked == keyed == ["guarded"] * len(same) and
              exact == [(401, "password"), (200, None)], f"{entered} {casual} {ranked} {keyed} {exact}")
        alikes = ("lllidan", "IIIidan", "I11idan", "Ill\u0456dan", "\u0406llidan", "Av\u0430", "\uff21\uff56\uff41",
                  "T0bi", "Mem", "\u0391va", "A.v.a", "Ava\u200b", "i l l i d a n", "Ava!")
        plain = [name for name in alikes if name.isascii() and name.isalnum()]
        entered = [enter(server, name) for name in plain]
        signs = [code_of(enter(server, name)) for name in alikes if name not in plain]
        casual = [queue(server, name).get("t") for name in alikes]
        ranked = [queue(server, name, "ranked").get("t") for name in alikes]
        keyed = [queue(server, name, "ranked", key=key_of(320 + n)).get("t") for n, name in enumerate(alikes)]
        rows = sql(server, "SELECT COUNT(*) FROM players WHERE name_key IN ('lllidan', 'i11idan', 't0bi', 'mem')")
        own = register(server, "T0bi")
        check("look-alike names are allowed (the owner, 2026-12-24 night): a name that only looks like a registered "
              "one (1/i/l, 0/o, rn/m, Cyrillic, Greek and fullwidth letters, a sign or space more) is a guest name of its own: enter 200 not "
              "registered (400 when it has other signs than a new name may have), both queues take it, with a key or without, it gets its own ladder row, and it can be "
              "registered beside the other",
              entered == [(200, {"name": name, "registered": False}) for name in plain] and
              signs == [(400, "bad-name")] * (len(alikes) - len(plain)) and
              casual == ranked == keyed == ["queued"] * len(alikes) and rows == [(4,)] and own[0] == 201 and
              sql(server, "SELECT COUNT(*) FROM account WHERE id_key IN ('tobi', 't0bi')") == [(2,)],
              f"{entered} {casual} {ranked} {keyed} {rows} {own[0]}")
        others = ("\u00dcnal", "Avalon", "Mona", "\u0412\u0430\u0441\u044f", "Guest", "Player 2", "Moms", "adm1n", "M0D")
        free = [queue(server, name).get("t") for name in others]
        words = [queue(server, name).get("t") for name in ("Admin", "ad-min", "Server", "M.O.D", "System")]
        check("no word is kept back, and other alphabets are as free", free == ["queued"] * len(others) and
              words == ["queued"] * 5 and enter(server, "Admin")[0] == 200, f"{free} {words}")

    def non_ascii_names():
        """Review C1: an old ranked name with letters that are not ASCII is not taken by its ASCII letters. And
        what a new name may hold (the owner, 2026-12-26: "only allow a-z, 0-9, and letters with accents")."""
        data = folder()
        first, second = "\u00dcnal", "Zo\u00eb Bee"
        ids = old_file(data, (first, second, "Admin"), {first: 1400, second: 1300})
        server = start(data)
        taken = [register(server, "Nal"), register(server, "ZoBee"), register(server, "Unal")]
        rows = sql(server, "SELECT id, name FROM players WHERE id IN (?, ?) ORDER BY id", ids[first], ids[second])
        new_rows = sql(server, "SELECT COUNT(*) FROM account a WHERE a.player NOT IN (?, ?)", ids[first], ids[second])
        old_app = queue(server, first, "ranked", key=key_of(1))
        casual = queue(server, first)
        guest = [enter(server, first), queue(server, second, "ranked")]
        word = queue(server, "Admin", "ranked", key=key_of(3))
        check("names of before that are not ASCII (review C1): registering their ASCII letters makes a NEW row; the old "
              "row keeps its name and rating, its key and a guest still play under it in both queues, until it is "
              "registered itself: on its own row",
              [answer[0] for answer in taken] == [201, 201, 201] and rows == [(ids[first], first), (ids[second], second)]
              and new_rows == [(3,)] and (old_app.get("t"), old_app.get("rating")) == ("queued", 1400) and
              casual.get("t") == "queued" and guest[0] == (200, {"name": first, "registered": False}) and
              (guest[1].get("t"), guest[1].get("rating")) == ("queued", 1300) and
              register(server, first)[0] == 201 and word.get("t") == "queued" and
              sql(server, "SELECT player FROM account WHERE player = ?", ids[first]) == [(ids[first],)],
              f"{[answer[0] for answer in taken]} {rows} {new_rows} {old_app} {casual} {guest} {word}")
        odd = ("a", "7", "admin", "Guest", "Zo\u00eb", "\u00d1and\u00fa", "\u0141ukasz", "Bj\u00f8rn", "\u0218tefan", "Nguy\u1ec5n",
               "\u0130zmir", "\u00e9" * 20, "\u01e7\u01eb\u0233")
        made = [register(server, name) for name in odd]
        back = [enter(server, name.upper(), pw(name)) for name in odd]
        bare = [code_of(enter(server, name)) for name in odd]
        queued = [queue(server, name).get("code") for name in odd]
        played = [queue(server, "x", "ranked", token=answer[1].get("token")).get("t") for answer in made]
        again = [code_of(register(server, name)) for name in odd]
        keys = sql(server, "SELECT COUNT(*), COUNT(DISTINCT id_key) FROM account")
        check("a name of a-z, 0-9 and letters with accents can be registered (one letter, words of the server too): 201 as "
              "typed; it signs in, is refused without its password in enter and the queue, plays ranked by its token, and "
              "nobody can register it again",
              [answer[0] for answer in made] == [201] * len(odd) and [answer[1].get("name") for answer in made] == list(odd)
              and [answer[1].get("name") for answer in back] == list(odd) and bare == [(401, "password")] * len(odd) and
              queued == ["guarded"] * len(odd) and played == ["queued"] * len(odd) and again == [(409, "taken")] * len(odd)
              and keys[0][0] == keys[0][1], f"{[answer[0] for answer in made]} {back} {bare} {queued} {played} {again} {keys}")
        token = made[0][1]["token"]
        found = [call(server, "POST", "/v1/social/search", {"q": q}, token=token)[1].get("names")
                 for q in ("ZO\u00cb", "\u00f1AN", "\u00dcNAL")]
        asked = [call(server, "POST", "/v1/social/add", {"name": name}, token=token)[0] for name in odd[4:12]]
        apart = code_of(register(server, "Zoe\u0308")), enter(server, "Rene\u0301")
        found.append(call(server, "POST", "/v1/social/search", {"q": "Zoe\u0308"}, token=token)[1].get("names"))
        check("letters with accents: the search finds them in upper or lower case, a friend request reaches the name, and a "
              "letter typed as letter and accent apart is the same letter",
              found == [["Zo\u00eb"], ["\u00d1and\u00fa"], [first], ["Zo\u00eb"]] and asked == [200] * 8 and
              apart == ((409, "taken"), (200, {"name": "Ren\u00e9", "registered": False})), f"{found} {asked} {apart}")
        late = "Ava\u200b"
        late = queue(server, late, "ranked").get("t"), code_of(enter(server, late)), code_of(register(server, late))
        check("a row the queue makes today for a name with other signs is no name of before: it plays, and can be neither "
              "entered nor registered", late == ("queued", (400, "bad-name"), (400, "bad-name")), str(late))
        kept = enter(server, second)[0], register(server, second)[0], enter(server, second.upper(), pw(second))[0]
        check("a ladder name of before with a space in it can still be entered, registered and signed in",
              kept == (200, 201, 200), str(kept))
        stop(server)

    def password_limits():
        server, token = shared["server"], shared["orla"]
        accounts = server.accounts
        hashes = []
        real = accounts.hash_password

        def counted(password, salt, params):
            hashes.append(1)
            return real(password, salt, params)

        accounts.hash_password = counted
        try:
            here, there = address(), address()
            wrong = [code_of(enter(server, "Orla", f"guess number {n}", here)) for n in range(5)]
            count = len(hashes)
            locked = code_of(enter(server, "Orla", "correct horse 1", here))
            unhashed = len(hashes) == count
            elsewhere = enter(server, "Orla", "correct horse 1", there)[0]
            check("guessing: 5 wrong passwords for a name from one address, then 429 from that address without a hash "
                  "being worked out; the owner signs in from another address and tokens keep working",
                  wrong == [(401, "password")] * 5 and locked == (429, "limit") and unhashed and elsewhere == 200 and
                  call(server, "GET", "/v1/social/friends", token=token)[0] == 200, f"{wrong} {locked} {unhashed} {elsewhere}")
            for name in ("Pax", "Quin", "Rolf", "Sven", "Tova"):
                assert register(server, name)[0] == 201, name
            here = address()
            spread = [code_of(enter(server, name, f"guess {n}", here)) for name in ("Pax", "Quin", "Rolf", "Sven")
                      for n in range(5)]
            count = len(hashes)
            capped = code_of(enter(server, "Tova", pw("Tova"), here))
            check("guessing: 20 wrong passwords from one address over any names, then 429 for that address",
                  spread == [(401, "password")] * 20 and capped == (429, "limit") and len(hashes) == count,
                  f"{spread[-2:]} {capped}")
            tova = enter(server, "Tova", pw("Tova"))[1].get("token")
            many = [code_of(enter(server, "Tova", f"guess {n}", where)) for where in [address() for _ in range(10)]
                    for n in range(5)]
            name_capped = code_of(enter(server, "Tova", pw("Tova")))
            check("locking the owner out: 50 wrong passwords for one name from many addresses, then 429 for the name "
                  "for the hour; the owner's token keeps working",
                  many == [(401, "password")] * 50 and name_capped == (429, "limit") and
                  call(server, "GET", "/v1/social/friends", token=tova)[0] == 200, f"{many[-2:]} {name_capped}")
            assert register(server, "Burst")[0] == 201
            here, answers, again, guard = address(), [], [], threading.Lock()
            count = len(hashes)

            def guess(n):
                # 40 connections at once are more than the listen queue of a slow machine takes: the system then
                # resets one before the server has seen it. That guess has no answer and is sent again; whatever
                # the server did see is in `hashes`, which holds every password that was looked at.
                deadline = time.monotonic() + 60
                while True:
                    try:
                        answer = enter(server, "Burst", f"guess at once {n}", here)[0]
                        break
                    except OSError as error:
                        if time.monotonic() > deadline:
                            answer = repr(error)
                            break
                        again.append(n)
                        time.sleep(0.05)
                with guard:
                    answers.append(answer)

            threads = [threading.Thread(target=guess, args=(n,)) for n in range(40)]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join(90)
            tried = [answer for answer in answers if answer != 429]
            check("guessing at the same time (review SEC-3): 40 wrong passwords sent at once for one name from one "
                  "address: at most 5 are looked at, the others are 429; the count is made before the hash",
                  len(answers) == 40 and all(type(answer) is int for answer in answers) and
                  len(tried) <= 5 and 1 <= len(hashes) - count <= 5 and
                  code_of(enter(server, "Burst", pw("Burst"), here)) == (429, "limit") and
                  enter(server, "Burst", pw("Burst"))[0] == 200,
                  f"{sorted(answers, key=str)} {len(hashes) - count}, sent again: {len(again)}")
            count = len(hashes) - 51
            long_one = code_of(enter(server, "Sven", "x" * 5000))
            check("a password over 128 characters is wrong without a hash", long_one == (401, "password") and
                  len(hashes) == count + 51, f"{long_one} {len(hashes) - count}")
        finally:
            del accounts.hash_password
        accounts.hash_wait = 0.2
        for _ in range(ACCOUNT_HASHES_AT_ONCE):
            accounts.hashing.acquire()
        try:
            busy = [code_of(enter(server, "Quin", pw("Quin"))), code_of(register(server, "Busyname"))]
        finally:
            for _ in range(ACCOUNT_HASHES_AT_ONCE):
                accounts.hashing.release()
            accounts.hash_wait = ACCOUNT_HASH_WAIT_SECONDS
        check("hash flooding: 2 hashes at a time; another one waits, then 503 busy; afterwards it works",
              busy == [(503, "busy")] * 2 and enter(server, "Quin", pw("Quin"))[0] == 200, str(busy))
        here = address()
        made = [register(server, f"Squat{n}", where=here)[0] for n in range(4)]
        check("squatting: one address registers 3 names an hour, then 429", made == [201, 201, 201, 429], str(made))
        accounts.limit["calls"] = (5, 60)
        here = address()
        flood = [enter(server, "Gus", where=here)[0] for _ in range(6)]
        accounts.limit["calls"] = (0, 60)
        check("floods: the requests of one address are limited too (429)", flood == [200] * 5 + [429], str(flood))

    def sessions():
        server = shared["server"]
        accounts = server.accounts
        tokens = [enter(server, "Pax", pw("Pax"))[1].get("token") for _ in range(9)]
        alive = [call(server, "GET", "/v1/social/friends", token=token)[0] for token in tokens]
        pax = sql(server, "SELECT player FROM account WHERE id_key = 'pax'")[0][0]
        check("tokens: 8 for one account; a ninth ends the one used longest ago",
              alive == [401] + [200] * 8 and sql(server, "SELECT COUNT(*) FROM session WHERE player = ?", pax) == [(8,)],
              str(alive))
        token = tokens[-1]
        try:
            accounts.now = lambda: time.time() + 29 * 86400
            used = call(server, "GET", "/v1/social/friends", token=token)[0]
            accounts.now = lambda: time.time() + 58 * 86400
            slid = call(server, "GET", "/v1/social/friends", token=token)[0]
            accounts.now = lambda: time.time() + 89 * 86400
            ended = code_of(call(server, "GET", "/v1/social/friends", token=token))
        finally:
            accounts.now = time.time
        check("tokens: good for 30 days after the last use, then 401 signin",
              (used, slid) == (200, 200) and ended == (401, "signin") and
              code_of(call(server, "GET", "/v1/social/friends", token=token)) == (401, "signin"), f"{used} {slid} {ended}")
        quin = enter(server, "Quin", pw("Quin"))[1]["token"]
        out = [call(server, "POST", "/v1/account/signout", token=quin), call(server, "GET", "/v1/social/friends", token=quin),
               call(server, "POST", "/v1/account/signout", {}, token=quin), call(server, "POST", "/v1/account/signout", {})]
        check("sign-out (with a body or without one): the token is deleted on the server (401 signin after); signing out "
              "twice answers the same; without a token it is 401 signin",
              [code_of(answer) for answer in out] == [(200, None), (401, "signin"), (200, None), (401, "signin")] and
              sql(server, "SELECT COUNT(*) FROM session WHERE token_hash = ?",
                  hashlib.sha256(quin.encode()).hexdigest()) == [(0,)], str(out))
        first = enter(server, "Rolf", pw("Rolf"))[1]["token"]
        second = enter(server, "Rolf", pw("Rolf"))[1]["token"]
        new_password = "a new one, number 9"
        secrets_used.append(new_password)

        def change(old, new, token):
            return call(server, "POST", "/v1/account/password", {"old": old, "new": new}, token=token)

        tries = [code_of(change(pw("Rolf"), new_password, None)), code_of(change("not it at all", new_password, first)),
                 code_of(change(pw("Rolf"), "4chr", first))]
        done = change(pw("Rolf"), new_password, first)
        fresh = done[1].get("token")
        secrets_used.append(fresh or "")
        after = [call(server, "GET", "/v1/social/friends", token=token)[0] for token in (first, second, fresh)]
        check("password change: needs the token and the old password (401 signin, 401 password, 400 bad-password); it "
              "ends every token of the account and returns one new one; the old password is wrong from then on",
              tries == [(401, "signin"), (401, "password"), (400, "bad-password")] and done[0] == 200 and
              after == [401, 401, 200] and enter(server, "Rolf", pw("Rolf"))[0] == 401 and
              enter(server, "Rolf", new_password)[0] == 200, f"{tries} {done[0]} {after}")

    def queues():
        server, token = shared["server"], shared["orla"]
        orla = sql(server, "SELECT player FROM account WHERE id_key = 'orla'")[0][0]
        casual, client = queue(server, "Somebody else", token=token, keep=True)
        there = waiting(server)
        client.close()
        settle(server)
        ranked, client = queue(server, "Whoever", "ranked", token=token, key="not a key", keep=True)
        there_ranked = waiting(server)
        client.close()
        settle(server)
        check("queue: with a token the account's name is used, whatever was typed; ranked needs no key and plays on "
              "the account's row", casual.get("t") == "queued" and there == [("Orla", None)] and
              (ranked.get("t"), ranked.get("rating")) == ("queued", 1000) and there_ranked == [("Orla", orla)],
              f"{casual} {there} {ranked} {there_ranked}")
        bad_token = queue(server, "Orla", token="x" * 43)
        none = queue(server, "Orla", token=None)
        typed = [queue(server, name, mode, **more) for name, mode, more in (
            ("Orla", "casual", {}), ("oRLa", "casual", {}), ("Orla", "ranked", {"key": key_of(7)}),
            ("ORLA", "ranked", {}))]
        check("queue: a token that is not good answers an error with code signin; a registered name without the token "
              "is refused in both queues, with a key or without",
              bad_token.get("code") == "signin" and none.get("code") == "signin" and
              [answer.get("error") for answer in typed] == [ACCOUNT_GUARDED] * 4 and
              all(answer.get("code") == "guarded" for answer in typed), f"{bad_token} {typed}")
        first, client = queue(server, "Gus", "ranked", keep=True)
        waiting(server)
        twin = queue(server, "gus", "ranked", keep=True)
        twin[1].close()
        client.close()
        settle(server)
        old = queue(server, "Newold", "ranked", key=key_of(9))
        check("queue: a guest plays ranked without a key (OWNER'S CALL 7); two apps that type one guest name: the second "
              "is told it searches already; a key that is no key is 'Bad queue request.'; a key of an app of before "
              "is as before",
              (first.get("t"), first.get("rating")) == ("queued", 1000) and "already" in twin[0].get("error", "") and
              queue(server, "Gus", "ranked", key="zz").get("error") == "Bad queue request." and
              old.get("t") == "queued" and sql(server, "SELECT key_hash FROM players WHERE name = 'Newold'") ==
              [(hashlib.sha256(key_of(9).encode()).hexdigest(),)], f"{first} {twin[0]} {old}")

    # 4. Friends.

    def friends_lists():
        server = shared["server"]
        social = server.social
        tokens = shared["tokens"] = {}
        for name in ("Ann", "Ben", "Cy", "Dee", "Eve", "Or", "Forgotten", "Dorn", "Zork"):
            made = register(server, name)
            assert made[0] == 201, (name, made)
            tokens[name] = made[1]["token"]
        queue(server, "Orbit", "ranked")        # a guest's ladder row: never found, never added

        def ask(who, action, name=None, **body):
            if action == "friends":
                return call(server, "GET", "/v1/social/friends", token=tokens.get(who))
            return call(server, "POST", "/v1/social/" + action, {"name": name, **body} if name is not None else body,
                        token=tokens.get(who))

        def lists(who):
            reply = ask(who, "friends")[1]
            return ([entry["name"] for entry in reply.get("friends", [])], reply.get("requests_in"),
                    reply.get("requests_out"))

        shared["ask"], shared["lists"] = ask, lists
        unsigned = [code_of(ask(None, action, "Ann")) for action in
                    ("friends", "add", "accept", "decline", "remove", "block", "unblock")]
        unsigned.append(code_of(call(server, "POST", "/v1/social/search", {"q": "or"})))
        unknown = [call(server, "POST", "/v1/social/nothing", {}, token=tokens["Ann"])[0],
                   call(server, "GET", "/v1/social/add", token=tokens["Ann"])[0],
                   call(server, "POST", "/v1/account/nothing", {})[0]]
        check("friends: every /v1/social call needs the token (401 signin); a guest has none", unsigned ==
              [(401, "signin")] * 8 and unknown == [404, 404, 404], f"{unsigned} {unknown}")
        found = ask("Ann", "search", q="or")[1]
        upper = ask("Ann", "search", q=" OR ")[1]
        social.search_results = 2
        capped = ask("Ann", "search", q="or")[1]
        social.search_results = SOCIAL_SEARCH_RESULTS
        short = [code_of(ask("Ann", "search", q=q)) for q in ("o", "x" * 21, "", None, " a ")]
        check("search: registered names that contain the text, whatever the case ('or' finds Or and Forgotten): the "
              "name itself first, then those that start with it, then the rest; no guest; at least 2 letters (400 "
              "bad-query); at most 20 names, 'more' says there are others; never the asker",
              found == {"names": ["Or", "Orla", "Dorn", "Forgotten", "Zork"], "more": False} and upper == found and
              capped == {"names": ["Or", "Orla"], "more": True} and short == [(400, "bad-query")] * 5 and
              ask("Ann", "search", q="ann")[1] == {"names": [], "more": False}, f"{found} {capped} {short}")
        social.limit["searches"] = SOCIAL_LIMITS["searches"]
        many = [ask("Eve", "search", q="zz")[0] for _ in range(31)]
        social.limit["searches"] = (0, 60)
        check("search: 30 a minute for one account, then 429", many == [200] * 30 + [429], str(many[-3:]))
        socks = shared["socks"] = {name: live(server, tokens[name]) for name in ("Ann", "Ben", "Cy", "Dee", "Eve")}
        check("live: a socket whose first message is its token gets ok and the account's name",
              all(sock.ok and sock.ok.get("name") == name for name, sock in socks.items()))
        first = ask("Ann", "add", "ben")
        told = socks["Ben"].take("request", 2)
        again = ask("Ann", "add", "Ben")
        state = (lists("Ann"), lists("Ben"))
        check("add: a request, the other one is told (request, from); nobody is a friend before it is accepted",
              first == (200, {}) and again == (200, {}) and told and told.get("from") == "Ann" and
              state == (([], [], ["Ben"]), ([], ["Ann"], [])), f"{first} {told} {state}")
        nothing = code_of(ask("Cy", "accept", "Ann"))
        accepted = ask("Ben", "accept", "ANN")
        changed = socks["Ann"].take("changed", 2)
        state = (lists("Ann"), lists("Ben"))
        check("accept: both have the other in their list, the one who asked is told (changed); accepting what nobody "
              "asked is 404 no-request", nothing == (404, "no-request") and accepted == (200, {}) and changed and
              state == ((["Ben"], [], []), (["Ann"], [], [])), f"{nothing} {accepted} {state}")
        ask("Ann", "add", "Cy"), ask("Cy", "add", "Ann")
        crossed = (lists("Ann")[0], lists("Cy"))
        ask("Dee", "add", "Ann")
        declined = ask("Ann", "decline", "Dee")
        after_decline = (lists("Ann"), lists("Dee"))
        socks["Ann"].gather(0.3)
        pest = [ask("Dee", "add", "Ann") for _ in range(3)]
        unasked = quiet(socks["Ann"], "request", 0.4) and (lists("Ann"), lists("Dee")) == after_decline
        ask("Dee", "add", "Cy")
        cancelled = ask("Dee", "remove", "Cy")
        after_cancel = (lists("Ann"), lists("Dee"))
        again = (ask("Dee", "add", "Cy"), socks["Cy"].take("request", 2), ask("Dee", "remove", "Cy"))
        check("a declined request is kept as a decision (review SEC-4): the same account asking again is answered as "
              "usual, and nothing reaches the one who declined; a request taken back by its sender can be sent again",
              pest == [(200, {})] * 3 and unasked and again[0] == (200, {}) and again[1] and
              sql(server, "SELECT state FROM friend f JOIN account a ON a.player = f.a JOIN account b ON b.player = f.b "
                          "WHERE 'ann' IN (a.id_key, b.id_key) AND 'dee' IN (a.id_key, b.id_key)") == [("declined",)],
              f"{pest} {unasked} {again}")
        check("two requests that cross make a friendship; a declined request is gone for both; Remove takes a request back",
              crossed == (["Ben", "Cy"], (["Ann"], [], [])) and declined == (200, {}) and cancelled == (200, {}) and
              after_decline == after_cancel == ((["Ben", "Cy"], [], []), ([], [], [])),
              f"{crossed} {after_decline} {after_cancel}")
        ask("Ann", "add", "Dee"), ask("Dee", "accept", "Ann")     # the one who declined may ask
        socks["Dee"].gather(0.3)
        made_after = (lists("Ann")[0], lists("Dee")[0])
        removed = ask("Ann", "remove", "Dee")
        told = socks["Dee"].take("changed", 2)
        state = (lists("Ann")[0], lists("Dee")[0])
        socks["Ann"].gather(0.3)
        ask("Dee", "add", "Ann")
        check("a removed friend cannot ask again at once either; the one who declined or removed can ask the other",
              made_after == (["Ben", "Cy", "Dee"], ["Ann"]) and quiet(socks["Ann"], "request", 0.4) and
              lists("Ann")[1] == [], f"{made_after}")

        def aged(seconds):
            """The Ann-Dee row's time put this long ago; then Dee asks. Whether Ann was told."""
            stamp = time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(time.time() - seconds))
            with server.ladder.lock:
                changed = server.ladder.accounts.execute(
                    "UPDATE friend SET at = ? WHERE state = 'declined' AND a IN (SELECT player FROM account WHERE "
                    "id_key IN ('ann', 'dee')) AND b IN (SELECT player FROM account WHERE id_key IN ('ann', 'dee'))",
                    (stamp,)).rowcount
                server.ladder.accounts.commit()
            socks["Ann"].gather(0.2)
            answer = ask("Dee", "add", "Ann")
            return changed, answer, socks["Ann"].take("request", 0.6 if seconds < SOCIAL_DECLINED_SECONDS else 2)

        day = 24 * 3600
        young = aged(10 * day - 120)
        old_enough = aged(10 * day + 120)
        waiting_now = lists("Ann")[1]
        ask("Ann", "decline", "Dee")
        socks["Ann"].gather(0.2), socks["Dee"].gather(0.2)
        check("the quiet time is 10 days (the owner, 2026-12-24 night): 2 minutes short of 10 days after the remove a "
              "new request is still dropped (answered 200); 2 minutes past 10 days it reaches the other one",
              young[0] == 1 and young[1] == (200, {}) and young[2] is None and old_enough[0] == 1 and
              old_enough[1] == (200, {}) and old_enough[2] and old_enough[2].get("from") == "Dee" and
              waiting_now == ["Dee"] and lists("Ann")[1] == [], f"{young} {old_enough} {waiting_now}")
        check("remove: the owner's 'removes from both': each is off the other's list, and the other one is told",
              removed == (200, {}) and told and state == (["Ben", "Cy"], []), f"{removed} {state}")
        others = [code_of(ask("Ann", "add", name)) for name in ("Gus", "Orbit", "Nobody here", "Ann", None)]
        check("add: a guest's name or an unknown one is 404 no-account (guests cannot have friends or be added); "
              "one's own name is 400", others == [(404, "no-account")] * 3 + [(400, "self"), (404, "no-account")],
              str(others))
        social.friends_max = 2
        ask("Eve", "add", "Ann")
        full = code_of(ask("Ann", "accept", "Eve"))
        full_add = code_of(ask("Ann", "add", "Dee"))
        social.friends_max = SOCIAL_FRIENDS_MAX
        ask("Ann", "decline", "Eve")
        social.requests_out_max = 1
        out = [code_of(ask("Eve", "add", name)) for name in ("Ben", "Cy")]
        social.requests_out_max = SOCIAL_REQUESTS_OUT_MAX
        ask("Eve", "remove", "Ben")
        social.limit["adds"] = (2, 3600)
        social.limits.clear(("adds", sql(server, "SELECT player FROM account WHERE id_key = 'eve'")[0][0]))
        hourly = [ask("Eve", "add", "Zork")[0] for _ in range(3)]
        social.limit["adds"] = (0, 3600)
        ask("Eve", "remove", "Zork")
        check("limits: a full friends list (200) and a full list of open requests (20) answer 409 full; 20 adds an hour, "
              "then 429", full == (409, "full") and full_add == (409, "full") and out == [(200, None), (409, "full")] and
              hourly == [200, 200, 429], f"{full} {full_add} {out} {hourly}")
        social.limit["friends"] = SOCIAL_LIMITS["friends"]
        social.limits.clear(("friends", sql(server, "SELECT player FROM account WHERE id_key = 'eve'")[0][0]))
        refreshes = [ask("Eve", "friends")[0] for _ in range(13)]
        social.limit["friends"] = (0, 60)
        check("friends: 12 lists a minute for one account, then 429", refreshes == [200] * 12 + [429], str(refreshes[-2:]))
        ask("Ann", "add", "Dee"), ask("Dee", "accept", "Ann")
        ask("Ben", "add", "Cy"), ask("Cy", "accept", "Ben")
        for sock in socks.values():
            sock.gather(0.2)

    def live_sockets():
        server, tokens, socks = shared["server"], shared["tokens"], shared["socks"]
        social = server.social
        port = server.server_port
        social.auth_seconds = 0.4
        silent = FeedTestSocket(port, "/v1/social/live", address())
        silent.gather(1.2)
        wrong_first = FeedTestSocket(port, "/v1/social/live", address())
        wrong_first.send({"t": "ping"})
        refused = wrong_first.take("error", 2) or {}
        wrong_first.gather(1.2)
        bad = live(server, "x" * 43)
        bad.gather(1.2)
        check("live: no token within the time (5 s) closes the socket; a first message that is not auth, or a token "
              "that is not good, gets an error with code signin and is closed",
              silent.closed and refused.get("code") == "signin" and wrong_first.closed and bad.ok is None and bad.closed,
              f"{silent.closed} {refused} {wrong_first.closed} {bad.closed}")
        social.auth_seconds = 3.0
        here = address()
        held = [FeedTestSocket(port, "/v1/social/live", here) for _ in range(4)]
        try:
            FeedTestSocket(port, "/v1/social/live", here)
            fifth = 101
        except RuntimeError as error:
            fifth = int(str(error).split()[-1])
        elsewhere = FeedTestSocket(port, "/v1/social/live", address())
        for sock in (*held, elsewhere):
            sock.close()
        deadline = time.monotonic() + 3
        while social.unauthed and time.monotonic() < deadline:
            time.sleep(0.02)
        freed = not social.unauthed
        again = FeedTestSocket(port, "/v1/social/live", here)
        again.close()
        social.auth_seconds = SOCIAL_AUTH_SECONDS
        check("live: 4 sockets of one address that have not signed in yet, the fifth is refused (429); another address "
              "is not; closed ones count no longer", fifth == 429 and elsewhere.status == 101 and freed and
              again.status == 101, f"{fifth} {freed} {social.unauthed}")
        eve = socks["Eve"]
        eve.send({"t": "ping"})
        pong = eve.take("pong", 2)
        second = live(server, tokens["Eve"])
        eve.gather(0.6)
        with social.lock:
            count = [len(group) for group in social.sockets.values()]
        check("live: ping gets pong; a new socket with the same token takes the old one's place",
              pong is not None and second.ok and eve.closed and count == [1] * 5, f"{pong} {eve.closed} {count}")
        socks["Eve"] = second
        big = live(server, tokens["Eve"])
        second.gather(0.3)
        big.send({"t": "ping", "pad": "x" * 3000})
        big.gather(0.8)
        social.limit["messages"] = SOCIAL_LIMITS["messages"]
        fast = live(server, tokens["Eve"])
        for _ in range(21):
            fast.send({"t": "ping"})
        got = fast.gather(1.0)
        social.limit["messages"] = (0, 10)
        check("live: a message over 2 KiB closes the socket; so do more than 20 messages in 10 s (error, code rate)",
              big.ok and big.closed and fast.closed and [m.get("t") for m in got].count("pong") == 20 and
              got[-1].get("code") == "rate", f"{big.closed} {fast.closed} {[m.get('t') for m in got][-3:]}")
        socks["Eve"] = live(server, tokens["Eve"])
        # Who is online, and where.
        ask = shared["ask"]
        socks["Ben"].send({"t": "state", "s": "match", "room": "listedroom"})
        socks["Cy"].send({"t": "state", "s": "room", "room": "hiddenroom"})
        socks["Dee"].close()
        time.sleep(0.4)
        server.rooms.watch_listable = lambda room, now: room == "listedroom"
        try:
            reply = ask("Ann", "friends")[1]
        finally:
            del server.rooms.watch_listable
        with server.rooms.lock:
            watch_id = server.rooms.watch_names.pop("listedroom", None)
            server.rooms.watch_ids.pop(watch_id, None)
        rows = {entry["name"]: entry for entry in reply.get("friends", [])}
        check("friends: each friend's state is what its own app says (offline without a socket, idle, room, match); "
              "watch_id only of a game that is in the public list",
              rows == {"Ben": {"name": "Ben", "state": "match", "avatar": 0, "watch_id": watch_id},
                       "Cy": {"name": "Cy", "state": "room", "avatar": 0},
                       "Dee": {"name": "Dee", "state": "offline", "avatar": 0}} and watch_id,
              str(rows))
        socks["Ben"].send({"t": "state", "s": "idle"})
        socks["Cy"].send({"t": "state", "s": "bogus"})
        socks["Cy"].send({"t": "state", "s": "idle", "room": "x"})
        socks["Dee"] = live(server, tokens["Dee"])
        time.sleep(0.3)
        states = {entry["name"]: entry for entry in ask("Ann", "friends")[1]["friends"]}
        check("friends: back to idle, with no room and no watch_id", states == {
            name: {"name": name, "state": "idle", "avatar": 0} for name in ("Ben", "Cy", "Dee")}, str(states))

    def invitations():
        server, tokens, socks = shared["server"], shared["tokens"], shared["socks"]
        social, ask = server.social, shared["ask"]
        ann, ben, cy, dee, eve = (socks[name] for name in ("Ann", "Ben", "Cy", "Dee", "Eve"))
        codes = ["AbC123x9", "Zz99Yy88", "Kq7Kq7Kq7", "Wm42Wm42", "Late0000"]
        secrets_used.extend(codes)

        def clean():
            deadline = time.monotonic() + 3
            while (social.invites or social.popups) and time.monotonic() < deadline:
                time.sleep(0.05)
            for sock in socks.values():
                sock.gather(0.05)
            return not social.invites and not social.popups

        def invite(sock, names, **more):
            """{name: r} of the results that come at once, and the invitation's id."""
            sock.send({"t": "invite", "to": names, **more})
            found, invite_id = {}, None
            for _ in names:
                message = sock.take("result", 2)
                if message:
                    found[message["to"]], invite_id = message["r"], message["id"]
            return found, invite_id

        social.invite_seconds = 1.0
        # One friend, by a double click.
        sent, number = invite(ann, ["Ben"])
        asked = ben.take("invited", 2) or {}
        ben.send({"t": "answer", "id": number, "accept": True})
        accepted = ann.take("result", 2) or {}
        ann.send({"t": "host-code", "id": number, "code": codes[0]})
        join = ben.take("join", 2)
        check("invitation: the friend is asked (invited: id, from, watch, seconds) and the inviter told 'sent'; on Accept "
              "the inviter is told and sends its host code, which the server passes to the friend (join: id, code, watch)",
              sent == {"Ben": "sent"} and asked == {
                  "t": "invited", "id": number, "from": "Ann", "watch": False, "seconds": 1} and
                  SOCIAL_INVITE_SECONDS == 60 and
              (accepted.get("to"), accepted.get("r")) == ("Ben", "accepted") and
              join == {"t": "join", "id": number, "code": codes[0], "watch": False} and quiet(cy, "join", 0.3) and
              quiet(eve, "join", 0.1), f"{sent} {asked} {accepted} {join}")
        clean()
        # The Host button: up to 3 friends into one room.
        sent, number = invite(ann, ["Ben", "cy", "Dee"])
        popups = [sock.take("invited", 2) for sock in (ben, cy, dee)]
        ben.send({"t": "answer", "id": number, "accept": True})
        cy.send({"t": "answer", "id": number, "accept": False})
        answers = {}
        for _ in range(3):
            message = ann.take("result", 3)
            if message:
                answers[message["to"]] = message["r"]
        ann.send({"t": "host-code", "id": number, "code": codes[1]})
        join = ben.take("join", 2) or {}
        dee.send({"t": "answer", "id": number, "accept": True})
        check("invitation: 1 to 3 friends at once; each answers alone: accepted, declined, or timeout when the time "
              "(60 s) passed; the host code reaches only those who accepted, and an answer that is late does nothing",
              sent == {"Ben": "sent", "cy": "sent", "Dee": "sent"} and all(popups) and
              answers == {"Ben": "accepted", "cy": "declined", "Dee": "timeout"} and join.get("code") == codes[1] and
              quiet(cy, "join", 0.3) and quiet(dee, "join", 0.3) and quiet(ann, "result", 0.2), f"{sent} {answers} {join}")
        clean()
        bad = []
        for names in (["Ben", "Cy", "Dee", "Eve"], [], "Ben", [5], ["x" * 65]):
            ann.send({"t": "invite", "to": names})
            bad.append((ann.take("error", 2) or {}).get("code"))
        check("invitation: more than 3 names, none, or no list is an error and nobody is asked",
              bad == ["bad-request"] * 5 and quiet(ben, "invited", 0.3), str(bad))
        # Who cannot be asked.
        ben.send({"t": "state", "s": "match", "room": "someroom"})
        time.sleep(0.2)
        busy, _ = invite(ann, ["Ben"])
        none_asked = quiet(ben, "invited", 0.3)
        ben.send({"t": "state", "s": "room"})
        time.sleep(0.2)
        in_room, number = invite(ann, ["Ben"])
        ben.take("invited", 2)
        ben.send({"t": "answer", "id": number, "accept": False})
        ann.take("result", 2)
        ben.send({"t": "state", "s": "idle"})
        check("invitation: a friend who is in a match is not asked and the inviter is told in-match (the app shows "
              "'<player> is already in a match.'); a friend who is only in a room is asked",
              busy == {"Ben": "in-match"} and none_asked and in_room == {"Ben": "sent"}, f"{busy} {in_room}")
        clean()
        dee.close()
        time.sleep(0.3)
        nobody = {**invite(ann, ["Dee", "Eve", "Nobody here"])[0], **invite(ann, ["Ann", "Gus"])[0]}
        dee = socks["Dee"] = live(server, tokens["Dee"])
        twice, number = invite(ann, ["Ben", "ben"])
        ben.take("invited", 2)
        ben.send({"t": "answer", "id": number, "accept": False})
        check("invitation: a friend who is not online, somebody who is no friend, an unknown name, a guest and oneself "
              "all answer offline; a name given twice is asked once", nobody == {
                  "Dee": "offline", "Eve": "offline", "Nobody here": "offline", "Ann": "offline", "Gus": "offline"} and
              twice == {"Ben": "sent", "ben": "offline"} and quiet(eve, "invited", 0.2), f"{nobody} {twice}")
        clean()
        # Popup spam.
        first, number = invite(ann, ["Ben"])
        ben.take("invited", 2)
        other, _ = invite(cy, ["Ben"])
        second_popup = quiet(ben, "invited", 0.3)
        ben.send({"t": "answer", "id": number, "accept": False})
        check("popup spam: a friend with an invitation open is busy for everybody else", first == {"Ben": "sent"} and
              other == {"Ben": "busy"} and second_popup, f"{first} {other}")
        clean()
        ids = {name: sql(server, "SELECT player FROM account WHERE id_key = ?", name.lower())[0][0] for name in socks}
        social.limit["pair"] = SOCIAL_LIMITS["pair"]
        social.limits.clear(("pair", ids["Ann"], ids["Ben"]))
        pair = []
        for _ in range(4):
            sent, number = invite(ann, ["Ben"])
            pair.append(sent.get("Ben"))
            if ben.take("invited", 0.5):
                ben.send({"t": "answer", "id": number, "accept": False})
                ann.take("result", 2)
        social.limit["pair"] = (0, 300)
        social.limit["invites"] = SOCIAL_LIMITS["invites"]
        social.limits.clear(("invites", ids["Ann"]))
        rate = []
        for _ in range(7):
            ann.send({"t": "invite", "to": ["Nobody here"]})
            message = ann.read(2) or {}
            rate.append(message.get("r") or message.get("code"))
        social.limit["invites"] = (0, 60)
        check("popup spam: 3 invitations to one friend in 5 minutes, then busy; 6 invitations a minute, then an error "
              "(code rate)", pair == ["sent", "sent", "sent", "busy"] and rate == ["offline"] * 6 + ["rate"],
              f"{pair} {rate}")
        clean()
        # The host code: whose it is, what it looks like, and who gets it.
        sent, number = invite(ann, ["Ben"])
        ben.take("invited", 2)
        ben.send({"t": "answer", "id": number, "accept": True})
        ann.take("result", 2)
        theft = []
        for sock in (eve, ben, cy):
            sock.send({"t": "host-code", "id": number, "code": codes[4]})
            theft.append((sock.take("error", 2) or {}).get("code"))
        no_join = quiet(ben, "join", 0.3)
        shapes = []
        for code in ("ab", "abc-def1", "x" * 17, "", None, 12345):
            ann.send({"t": "host-code", "id": number, "code": code})
            shapes.append((ann.take("error", 2) or {}).get("code"))
        still_none = quiet(ben, "join", 0.3)
        ann.send({"t": "host-code", "id": number, "code": codes[2]})
        join = ben.take("join", 2) or {}
        check("host code: only the inviter's socket may send it (anybody else's is refused and reaches nobody); it is "
              "4 to 16 letters and digits; then it reaches the friend who accepted",
              theft == ["bad-code"] * 3 and no_join and shapes == ["bad-code"] * 6 and still_none and
              join.get("code") == codes[2], f"{theft} {shapes} {join}")
        clean()
        # The inviter is in a room already: the code goes at once; with 4 players the friend is asked to watch.
        sent, number = invite(ann, ["Ben"], watch=True)
        asked = ben.take("invited", 2) or {}
        ann.send({"t": "host-code", "id": number, "code": codes[3]})
        early = quiet(ben, "join", 0.3)
        ben.send({"t": "answer", "id": number, "accept": True})
        join = ben.take("join", 2)
        check("in a room already: the inviter's code is kept and goes to the friend at once on Accept, not before; "
              "watch (the room has 4 players) is told in the question and with the code",
              asked.get("watch") is True and early and join == {"t": "join", "id": number, "code": codes[3], "watch": True},
              f"{asked} {early} {join}")
        clean()
        # Two friends accept: the host's app gives its code after each of them.
        social.invite_seconds = 5.0
        sent, number = invite(ann, ["Ben", "Cy"])
        joins = []
        for sock in (ben, cy):
            sock.take("invited", 2)
            sock.send({"t": "answer", "id": number, "accept": True})
            ann.take("result", 2)
            ann.send({"t": "host-code", "id": number, "code": codes[3]})
            joins.append((sock.take("join", 2) or {}).get("code"))
        over = clean()
        ann.send({"t": "host-code", "id": number, "code": codes[3]})
        same = quiet(ann, "error", 0.4) and quiet(ben, "join", 0.1) and quiet(cy, "join", 0.1)
        ann.send({"t": "host-code", "id": number, "code": codes[4]})
        other = (ann.take("error", 2) or {}).get("code")
        sent, number = invite(ann, ["Ben"])
        ben.take("invited", 2)
        ann.send({"t": "host-code", "id": number, "code": codes[3]})
        ann.send({"t": "host-code", "id": number, "code": codes[4]})
        other = (other, (ann.take("error", 2) or {}).get("code"))
        ben.send({"t": "answer", "id": number, "accept": False})
        ann.take("result", 2)
        social.invite_seconds = 1.0
        check("host code: the same one again (the app gives it for each friend who accepts) is no error and sends no "
              "second join, also when everybody has answered; another code for that invitation is refused",
              joins == [codes[3]] * 2 and over and same and other == ("bad-code", "bad-code"),
              f"{joins} {over} {same} {other}")
        clean()
        social.code_wait = 0.5
        sent, number = invite(ann, ["Ben"])
        ben.take("invited", 2)
        ben.send({"t": "answer", "id": number, "accept": True})
        ann.take("result", 2)
        time.sleep(1.0)
        ann.send({"t": "host-code", "id": number, "code": codes[4]})
        late = (ann.take("error", 2) or {}).get("code")
        no_late_join = quiet(ben, "join", 0.3)
        social.code_wait = SOCIAL_CODE_WAIT_SECONDS
        social.code_keep, social.invite_seconds = 0.5, 5.0
        sent, number = invite(ann, ["Ben"])
        ben.take("invited", 2)
        ann.send({"t": "host-code", "id": number, "code": codes[4]})
        time.sleep(1.0)
        ben.send({"t": "answer", "id": number, "accept": True})
        stale = quiet(ben, "join", 0.4) and quiet(ann, "result", 0.1)
        social.code_keep, social.invite_seconds = SOCIAL_CODE_KEEP_SECONDS, 1.0
        check("host code: none within the time (20 s) after the first Accept and the invitation is over ('could not "
              "host'); a code is kept for its time (60 s) and given to nobody after it",
              late == "bad-code" and no_late_join and stale, f"{late} {no_late_join} {stale}")
        clean()
        # Sockets that go.
        sent, number = invite(ann, ["Ben"])
        ben.take("invited", 2)
        ann.close()
        time.sleep(0.4)
        ben.send({"t": "answer", "id": number, "accept": True})
        gone = quiet(ben, "join", 0.4) and clean()
        ann = socks["Ann"] = live(server, tokens["Ann"])
        sent, number = invite(ann, ["Cy"])
        cy.take("invited", 2)
        cy.close()
        left = ann.take("result", 2) or {}
        cy = socks["Cy"] = live(server, tokens["Cy"])
        check("invitation: the inviter's socket closes and the invitation is over; the asked friend's socket closes "
              "and the inviter is told offline", gone and (left.get("to"), left.get("r")) == ("Cy", "offline") and clean(),
              f"{gone} {left}")
        # A block: nothing of the blocked account reaches the blocker, and it is not told.
        blocked = shared["ask"]("Ben", "block", "Ann")
        told = ann.take("changed", 2)
        lists = shared["lists"]
        after = (lists("Ann")[0], lists("Ben")[0])
        asked_again = ask("Ann", "add", "Ben")
        unasked = quiet(ben, "request", 0.3) and lists("Ben")[1] == [] and lists("Ann")[2] == []
        hidden = ask("Ann", "search", q="ben")[1]
        offline, _ = invite(ann, ["Ben"])
        unblocked = ask("Ben", "unblock", "Ann")
        ask("Ann", "add", "Ben")
        request = ben.take("request", 2)
        ask("Ben", "accept", "Ann")
        check("block (server only): the friendship goes for both; the blocked account's request is answered as usual and "
              "reaches nobody, its search does not find the name, its invitation says offline; after the unblock a "
              "request arrives again", blocked == (200, {}) and told and after == (["Cy", "Dee"], ["Cy"]) and
              asked_again == (200, {}) and unasked and hidden == {"names": [], "more": False} and
              offline == {"Ben": "offline"} and unblocked == (200, {}) and request and "Ben" in lists("Ann")[0],
              f"{after} {asked_again} {unasked} {hidden} {offline} {bool(request)}")
        # Signing out, or changing the password, closes the account's live sockets.
        call(server, "POST", "/v1/account/signout", {}, token=tokens["Eve"])
        out = eve.take("error", 2) or {}
        eve.gather(1.5)
        call(server, "POST", "/v1/account/password", {"old": pw("Dee"), "new": pw("Dee again")}, token=tokens["Dee"])
        secrets_used.append(pw("Dee again"))
        changed = dee.take("error", 2) or {}
        dee.gather(1.5)
        with social.lock:
            online = sorted(social.sockets)
        check("token theft: sign-out and a password change close the account's live sockets (error, code signin)",
              out.get("code") == "signin" and eve.closed and changed.get("code") == "signin" and dee.closed and
              online == sorted(ids[name] for name in ("Ann", "Ben", "Cy")), f"{out} {changed} {online}")
        for sock in socks.values():
            sock.close()

    # 5. "Disallow Spectators" at the rooms themselves (the feed's black-box test P38 has the rest).

    def unlisted_rooms():
        server = shared["server"]
        rooms = server.rooms
        two = [{"seat": 0, "name": "Una"}, {"seat": 1, "name": "Vic"}]
        status, reply = rooms.friends_open({"players": two, "private": True, "unlisted": True}, "203.0.113.90")
        _, old = rooms.friends_open({"players": two, "private": True}, "203.0.113.90")
        with rooms.lock:
            now = time.monotonic()
            new_room = (rooms.matches[reply["room"]]["link_only"], rooms.feed_fed(reply["room"]),
                        rooms.feed_unlisted(reply["room"]), rooms.watch_allowed(reply["room"]),
                        rooms.watch_listable(reply["room"], now))
            old_room = (rooms.matches[old["room"]]["link_only"], rooms.feed_fed(old["room"]),
                        rooms.feed_unlisted(old["room"]), rooms.watch_allowed(old["room"]))
        tickets = [call(server, "POST", "/api/multiplayer/ticket", {"watch": code})[0] for code in (reply["room"], old["room"])]
        for code in (reply["room"], old["room"]):
            rooms.friends_close(code, "the self-test is done with it")
        check("Disallow Spectators, With Friends: 'unlisted' wins over 'private': the room is fed and watchable by its "
              "code, never listable, its replays link-only (OWNER'S CALL 10: as a private room's today); 'private' "
              "alone is as before", status == 200 and reply.get("unlisted") is True and
              new_room == (True, True, True, True, False) and old_room == (True, False, False, False) and
              tickets == [200, 403] and "unlisted" not in old, f"{new_room} {old_room} {tickets}")

    def seat_names():
        server, tokens = shared["server"], shared["tokens"]
        rooms = server.rooms
        typed = [{"seat": 0, "name": "Ann"}, {"seat": 1, "name": "ben"}, {"seat": 2, "name": "Orla"},
                 {"seat": 3, "name": "Un\u0430"}]

        def seated(token, players=typed):
            status, reply = call(server, "POST", "/v1/friends/open", {"players": players, "private": False}, token=token)
            with rooms.lock:
                names = [rooms.matches[reply["room"]]["players"].get(f"seat{seat}") for seat in range(len(players))]
            return reply["room"], names

        assert register(server, "Una")[0] == 201
        room, host = seated(tokens["Ann"])
        _, nobody = seated(None)
        _, bad = seated("x" * 43)
        _, plain = seated(None, [{"seat": 0, "name": "Wren"}, {"seat": 1, "name": "\u00dcnal"}])
        # The seats said again through the room's socket follow the same rule.
        with rooms.lock:
            again = rooms.friends_shown({0: "Ann", 1: "Cy", 2: "Zork"}, rooms.friends[room]["host"])
        for code in list(rooms.friends):
            rooms.friends_close(code, "the self-test is done with it")
        check("With Friends seats (review SEC-2): the host's launcher types the names, so a registered name is shown as "
              "typed only for the host's own account (its token) and that account's friends; any other registered name "
              "is shown with a leading ~ in the roster, the Spectate row and the replay; without a token every "
              "registered name is marked; other names, look-alikes of registered ones too (Un + Cyrillic a beside Una), "
              "are as typed",
              host == ["Ann", "ben", "~Orla", "Un\u0430"] and nobody == ["~Ann", "~ben", "~Orla", "Un\u0430"] and
              bad == nobody and plain == ["Wren", "\u00dcnal"] and again == {0: "Ann", 1: "Cy", 2: "~Zork"},
              f"{host} {nobody} {bad} {plain} {again}")

    # 6. Avatars: the number of a picture, kept with the account.

    def avatars():
        data = folder()
        server = start(data)
        made = {}
        for name in ("Ava", "Bo", "Cal", "Dot"):
            status, reply = register(server, name)
            assert status == 201, (name, status, reply)
            made[name] = reply["token"]
        new_reply = dict(reply)

        def put(who, value):
            return call(server, "POST", "/v1/account/avatar", {"avatar": value}, token=made.get(who))

        first = enter(server, "Ava", pw("Ava"))
        good = [put("Ava", value) for value in (0, 78, 999, 22)]
        bad = [code_of(put("Ava", value)) for value in (-1, 79, 998, 1000, "5", 5.0, True, None, [5])]
        bad.append(code_of(call(server, "POST", "/v1/account/avatar", {}, token=made["Ava"])))
        unsigned = [code_of(put(None, 5)),
                    code_of(call(server, "POST", "/v1/account/avatar", {"avatar": 5}, token="x" * 43))]
        kept_row = sql(server, "SELECT a.avatar FROM account a JOIN players p ON p.id = a.player WHERE p.name = 'Ava'")
        again = enter(server, "Ava", pw("Ava"))
        guest = enter(server, "Guesty")
        check("avatar: POST /v1/account/avatar keeps the number with the account (0 to 78 and 999; anything else, a "
              "text, a fraction or true is 400 bad-avatar and changes nothing); it needs the token (401 signin); the "
              "registered sign-in reply carries it; a guest's reply and the register reply are as before",
              first[0] == 200 and first[1].get("avatar") == 0 and
              good == [(200, {"avatar": value}) for value in (0, 78, 999, 22)] and bad == [(400, "bad-avatar")] * 10 and
              unsigned == [(401, "signin")] * 2 and kept_row == [(22,)] and again[0] == 200 and
              again[1].get("avatar") == 22 and set(again[1]) == {"name", "registered", "token", "avatar"} and
              guest == (200, {"name": "Guesty", "registered": False}) and set(new_reply) == {"name", "token"},
              f"{first[0]} {good} {bad} {unsigned} {kept_row} {again[0]} {guest} {sorted(new_reply)}")

        def social(who, action, name):
            return call(server, "POST", "/v1/social/" + action, {"name": name}, token=made[who])[0]

        steps = [social("Ava", "add", "Bo"), social("Bo", "accept", "Ava"), social("Cal", "add", "Ava"),
                 social("Ava", "add", "Dot"), put("Bo", 30)[0], put("Cal", 41)[0], put("Dot", 999)[0]]
        mine = call(server, "GET", "/v1/social/friends", token=made["Ava"])
        theirs = call(server, "GET", "/v1/social/friends", token=made["Bo"])
        check("avatar: the friends list carries each friend's number, the caller's own at the top, and the numbers "
              "of those who asked or were asked in request_avatars; the two request lists stay plain names",
              steps == [200] * 7 and mine == (200, {
                  "friends": [{"name": "Bo", "state": "offline", "avatar": 30}], "requests_in": ["Cal"],
                  "requests_out": ["Dot"], "avatar": 22, "request_avatars": {"Cal": 41, "Dot": 999}}) and
              theirs == (200, {"friends": [{"name": "Ava", "state": "offline", "avatar": 22}], "requests_in": [],
                               "requests_out": [], "avatar": 30, "request_avatars": {}}), f"{steps} {mine} {theirs}")
        # The ladder answer carries the avatar too; the web page does not show it.
        ladder = server.ladder
        with ladder.lock:
            db = ladder.current()
            for name in ("Ava", "Bo"):
                player = sql(server, "SELECT id FROM players WHERE name = ?", name)[0][0]
                db.execute("INSERT INTO ratings (player, name, rating, wins) VALUES (?, ?, 1200, 1)", (player, name))
            db.commit()

        def on_ladder():
            return {row["name"]: row["avatar"] for row in call(server, "GET", "/v1/ladder")[1]["players"]}

        shown = [on_ladder(), put("Ava", 78)[0], on_ladder()]
        with urllib.request.urlopen(f"http://127.0.0.1:{server.server_port}/ladder", timeout=3) as reply:
            page = reply.read().decode()
        check("avatar: GET /v1/ladder carries each player's number as it is now; the web page has none",
              shown == [{"Ava": 22, "Bo": 30}, 200, {"Ava": 78, "Bo": 30}] and "Ava" in page and "avatar" not in page,
              str(shown))
        # A file from before avatars: the account table as the server of before made it, every row kept.
        stop(server)
        fields = "player, id_key, salt, hash, params, registered, pw_changed, old_key_hash"
        db = sqlite3.connect(os.path.join(data, "subspace-accounts.db"))
        try:
            before = db.execute(f"SELECT {fields} FROM account ORDER BY player").fetchall()
            db.execute("ALTER TABLE account RENAME TO account_with_avatar")
            db.execute(ACCOUNT_SCHEMA[0])
            db.execute(f"INSERT INTO account ({fields}) SELECT {fields} FROM account_with_avatar")
            db.execute("DROP TABLE account_with_avatar")
            db.commit()
            old_columns = [row[1] for row in db.execute("PRAGMA table_info(account)")]
        finally:
            db.close()
        # The copy cannot be made: nothing is changed, and the server does not start.
        original, mark = Accounts.copy_checked, len(lines)

        def no_copy(self, source, digest, target):
            raise OSError("the self-test's fault")

        Accounts.copy_checked = no_copy
        try:
            Server(("127.0.0.1", self_test_port()), data, sweep_seconds=3600)
            started = True
        except OSError:
            started = False
        finally:
            Accounts.copy_checked = original
        db = sqlite3.connect(os.path.join(data, "subspace-accounts.db"))
        try:
            untouched = [row[1] for row in db.execute("PRAGMA table_info(account)")] == old_columns and \
                db.execute(f"SELECT {fields} FROM account ORDER BY player").fetchall() == before
        finally:
            db.close()
        check("avatar: when the copy before the avatar column cannot be made, the file stays as it was and the server "
              "does not start (accounts_failed says why)", not started and untouched and
              len(logged("accounts_failed", mark)) == 1, f"{started} {untouched}")
        mark = len(lines)
        server = start(data)
        copies = [name for name in os.listdir(data) if ".before-avatars-" in name]
        db = sqlite3.connect(os.path.join(data, copies[0])) if len(copies) == 1 else None
        try:
            copy_columns = [row[1] for row in db.execute("PRAGMA table_info(account)")] if db else None
            copy_rows = db.execute(f"SELECT {fields} FROM account ORDER BY player").fetchall() if db else None
            copy_friends = db.execute("SELECT COUNT(*) FROM friend").fetchone()[0] if db else 0
        finally:
            if db:
                db.close()
        said_copy = (logged("accounts_avatar_column", mark) or [{}])[0].get("backup")
        check("avatar: before the column is added the accounts file is copied beside it "
              "(subspace-accounts.db.before-avatars-<utc>); the copy has the columns, the accounts and the friends of "
              "before, and the log names it", len(copies) == 1 and copy_columns == old_columns and copy_rows == before and
              copy_friends == 3 and said_copy == copies[0] and
              not [name for name in os.listdir(data) if name.endswith(".tmp")],
              f"{copies} {copy_columns} {copy_rows == before} {copy_friends} {said_copy}")
        columns = [row[1] for row in sql(server, "PRAGMA table_info(account)")]
        after = sql(server, f"SELECT {fields} FROM account ORDER BY player")
        zeros = sql(server, "SELECT DISTINCT avatar FROM account")
        said = len(logged("accounts_avatar_column", mark))
        old_token = call(server, "GET", "/v1/social/friends", token=made["Ava"])
        signed = enter(server, "Ava", pw("Ava"))
        chosen = call(server, "POST", "/v1/account/avatar", {"avatar": 7}, token=signed[1].get("token"))
        stop(server)
        mark = len(lines)
        server = start(data)
        said_again = len(logged("accounts_avatar_column", mark)) + \
            len([name for name in os.listdir(data) if ".before-avatars-" in name]) - 1
        kept_row = sql(server, "SELECT a.avatar FROM account a JOIN players p ON p.id = a.player WHERE p.name = 'Ava'")
        check("avatar: a file from before avatars gets the column at the next start, once (accounts_avatar_column); "
              "no other column and no row changes, every avatar is 0, the tokens and passwords of before still "
              "work, and a chosen number is kept over a restart",
              len(before) == 4 and "avatar" not in old_columns and columns == old_columns + ["avatar"] and
              after == before and zeros == [(0,)] and said == 1 and said_again == 0 and old_token[0] == 200 and
              old_token[1].get("avatar") == 0 and old_token[1]["friends"] == [
                  {"name": "Bo", "state": "offline", "avatar": 0}] and signed[0] == 200 and
              signed[1].get("avatar") == 0 and chosen == (200, {"avatar": 7}) and kept_row == [(7,)],
              f"{old_columns} {columns} {after == before} {zeros} {said} {said_again} {old_token} {signed[0]} "
              f"{chosen} {kept_row}")
        stop(server)

    # 7. Chat from friend to friend: passed on by the live socket, kept nowhere.

    said = []

    def chats():
        server = start(folder())
        social = server.social
        made = {}
        for name in ("Ada", "Bee", "Cog", "Dov"):
            status, reply = register(server, name)
            assert status == 201, (name, status, reply)
            made[name] = reply["token"]

        def ask(who, action, name):
            return call(server, "POST", "/v1/social/" + action, {"name": name}, token=made[who])[0]

        def chat_live(token, mark=1):
            client = FeedTestSocket(server.server_port, "/v1/social/live", address())
            client.send({"t": "auth", "token": token, **({} if mark is None else {"chat": mark})})
            client.ok = client.take("ok", 3)
            return client

        numbers = [0]

        def say(sock, to, text):
            """What the sender is answered for this line."""
            numbers[0] += 1
            if isinstance(text, str) and len(text) > 3:
                said.append(text)
            sock.sock.sendall(masked_frame({"t": "chat", "n": numbers[0], "to": to, "text": text}, escaped=False))
            reply = sock.take("chat-result", 3) or {}
            return reply.get("r") if reply.get("n") == numbers[0] else f"wrong answer {reply}"

        for name in ("Bee", "Cog"):
            assert ask("Ada", "add", name) == 200 and ask(name, "accept", "Ada") == 200
        ada, bee = chat_live(made["Ada"]), chat_live(made["Bee"])
        dov = chat_live(made["Dov"])
        first = say(ada, "bee", "hello from ada")
        got = bee.take("chat", 2)
        back = say(bee, "Ada", "hello from bee")
        got_back = ada.take("chat", 2)
        check("chat: a line goes to the friend with the sender's name, both ways; the sender is told sent; the ok of "
              "the live socket says that the server has chat",
              ada.ok == {"t": "ok", "name": "Ada", "chat": 1} and first == back == "sent" and
              got == {"t": "chat", "from": "Ada", "text": "hello from ada"} and
              got_back == {"t": "chat", "from": "Bee", "text": "hello from bee"}, f"{ada.ok} {first} {got} {back} {got_back}")
        emoji = "\U0001f600" * 200
        long_one = say(ada, "Bee", emoji)
        long_got = bee.take("chat", 2) or {}
        size = len(json.dumps({"t": "chat", "from": "Ada", "text": emoji}, ensure_ascii=False).encode())
        bad = [say(ada, "Bee", text) for text in ("x" * 201, "", "  \u200b\n ", None, 5, ["x"])]
        marked = say(ada, "Bee", "a\nb\u202ec <b>&amp;</b> \"q\"\\")
        marked_got = bee.take("chat", 2) or {}
        check("chat: 200 emoji arrive as they are and under the 2048 bytes an app takes; 201 characters, no text and "
              "a line of invisible characters are bad and reach nobody; control characters become spaces, direction "
              "marks go, everything else (<b>, quotes) is passed on as typed",
              long_one == "sent" and long_got.get("text") == emoji and size < 2048 and bad == ["bad"] * 6 and
              marked == "sent" and marked_got.get("text") == "a bc <b>&amp;</b> \"q\"\\" and quiet(bee, "chat", 0.2),
              f"{long_one} {size} {bad} {marked} {marked_got}")
        nobody = [say(dov, "Ada", "a stranger's line"), say(ada, "Dov", "to a stranger"), say(ada, "Nobody here", "text"),
                  say(ada, "Ada", "to myself"), say(ada, None, "text"), say(ada, "Cog", "cog is away")]
        for shape in ({"n": "1"}, {"n": True}, {"n": -1}, {"n": 2 ** 32}, {}):
            ada.send({"t": "chat", "to": "Bee", "text": "no number", **shape})
        check("chat: friends only, looked up by the server; a stranger, an unknown name, oneself and a friend who is "
              "not online all answer offline and nothing arrives; a line without a usable number is dropped",
              nobody == ["offline"] * 6 and quiet(ada, "chat", 0.3) and quiet(dov, "chat", 0.1) and
              quiet(bee, "chat", 0.1) and quiet(ada, "chat-result", 0.1), str(nobody))
        # A game of any kind on the friend's PC.
        bee.send({"t": "state", "s": "match"})
        time.sleep(0.2)
        in_match = say(ada, "Bee", "during a match")
        arrives = bee.take("chat", 2)
        bee.send({"t": "state", "s": "idle", "game": True})
        time.sleep(0.2)
        in_replay = say(ada, "Bee", "during a replay")
        arrives_too = bee.take("chat", 2)
        listed = call(server, "GET", "/v1/social/friends", token=made["Ada"])[1]["friends"][0]
        bee.send({"t": "state", "s": "idle"})
        time.sleep(0.2)
        after = say(ada, "Bee", "after the game")
        bee.take("chat", 2)
        check("chat: to a friend in a game (a match; or a replay or a watched game, which his app says beside the "
              "state) the line is passed on and the sender is told in-game; after it sent again; a replay does not "
              "make the friend 'in a match' in the list",
              in_match == in_replay == "in-game" and arrives and arrives_too and after == "sent" and
              listed == {"name": "Bee", "state": "idle", "avatar": 0}, f"{in_match} {in_replay} {after} {listed}")
        # A friend whose app holds all the lines it can.
        bee.send({"t": "state", "s": "match", "full": True})
        time.sleep(0.2)
        too_many = [say(ada, "Bee", "one line too many"), say(ada, "Bee", "and another")]
        none_came = quiet(bee, "chat", 0.3)
        bee_two = chat_live(enter(server, "Bee", pw("Bee"))[1]["token"])
        other_app = say(ada, "Bee", "to the app that has room")
        other_got = (bee_two.take("chat", 2) or {}).get("text"), quiet(bee, "chat", 0.2)
        bee_two.sock.close()
        bee.send({"t": "state", "s": "match", "full": "yes"})
        time.sleep(0.5)
        room_again = say(ada, "Bee", "there is room again")
        room_got = (bee.take("chat", 2) or {}).get("text")
        bee.send({"t": "state", "s": "idle"})
        time.sleep(0.2)
        check("chat: to a friend whose app said that it can hold no more lines nothing is passed on and the sender is "
              "told full; another app of that friend that has room still gets it; with room again it goes on as before",
              too_many == ["full"] * 2 and none_came and other_app == "in-game" and
              other_got == ("to the app that has room", True) and room_again == "in-game" and
              room_got == "there is room again", f"{too_many} {none_came} {other_app} {other_got} {room_again} {room_got}")
        # Apps of before.
        cog = chat_live(made["Cog"], None)
        old_app = say(ada, "Cog", "to an old app")
        old_quiet = quiet(cog, "chat", 0.3)
        with_token = enter(server, "Cog", pw("Cog"))[1]["token"]
        cog_new = chat_live(with_token)
        both = say(ada, "Cog", "to the new app of two")
        both_got = (cog_new.take("chat", 2) or {}).get("text"), quiet(cog, "chat", 0.3)
        check("chat: an app of before is sent no chat line and the sender is told old-app; of two apps of one account "
              "the one that knows chat gets it", old_app == "old-app" and old_quiet and both == "sent" and
              both_got == ("to the new app of two", True), f"{old_app} {old_quiet} {both} {both_got}")
        # Limits.
        ids = {name: sql(server, "SELECT player FROM account WHERE id_key = ?", name.lower())[0][0] for name in made}
        social.limit["chats"] = SOCIAL_LIMITS["chats"]
        social.limits.clear(("chats", ids["Ada"]))
        rate = [say(ada, "Bee" if turn % 2 else "Cog", f"line {turn}") for turn in range(14)]
        arrived = [bool(bee.take("chat", 1)) for _ in range(6)]
        extra = quiet(bee, "chat", 0.3)
        social.limit["chats"] = (0, 10)
        social.limit["chats_in"] = (3, 10)
        social.limits.clear(("chats_in", ids["Ada"]))
        cog_new.gather(0.3)
        crowd = [say(bee, "Ada", "one"), say(cog_new, "Ada", "two"), say(bee, "Ada", "three"), say(cog_new, "Ada", "four")]
        came = [bool(ada.take("chat", 1)) for _ in range(3)] + [ada.take("chat", 0.3)]
        social.limit["chats_in"] = (0, 10)
        check("chat limits: 12 lines in 10 s of one account, to all friends together, then limit; 30 in 10 s to one "
              "account from everybody together (here 3), then busy; a line over a limit arrives nowhere",
              SOCIAL_LIMITS["chats"] == (12, 10) and SOCIAL_LIMITS["chats_in"] == (30, 10) and
              rate == ["sent"] * 12 + ["limit"] * 2 and arrived == [True] * 6 and extra and
              crowd == ["sent"] * 3 + ["busy"] and came == [True, True, True, None], f"{rate} {arrived} {extra} {crowd} {came}")
        # Remove and block, in the middle of a talk.
        removed = ask("Bee", "remove", "Ada")
        ended = [say(ada, "Bee", "after the remove"), say(bee, "Ada", "from who removed")]
        blocked = ask("Cog", "block", "Ada")
        ended.append(say(ada, "Cog", "after the block"))
        check("chat: a remove and a block end it at once, both ways; the answer is offline, so neither is told",
              removed == blocked == 200 and ended == ["offline"] * 3 and quiet(bee, "chat", 0.2) and
              quiet(cog_new, "chat", 0.2), f"{removed} {blocked} {ended}")
        with server.ladder.lock:
            server.ladder.accounts.commit()
        raw = b""
        for base, _, names in os.walk(server.ladder.folder):
            for name in names:
                with open(os.path.join(base, name), "rb") as file:
                    raw += file.read()
        text = "\n".join(lines)
        found = [value for value in said if value in text or value.encode() in raw]
        chat_lines = logged("social_chat")
        check("chat: no line is in a log line or in any file of the server; the log has the sender's id and the "
              "outcome only", len(said) > 20 and not found and chat_lines and
              all(set(line) <= {"ev", "player", "result", "skipped_before"} for line in chat_lines),
              f"{len(said)} {found} {chat_lines[:1]}")
        stop(server)

    def nothing_leaked():
        server = shared["server"]
        with server.ladder.lock:
            server.ladder.accounts.commit()
        raw = b""
        for name in os.listdir(server.ladder.folder):
            if name.startswith("subspace-accounts.db"):
                with open(os.path.join(server.ladder.folder, name), "rb") as file:
                    raw += file.read()
        used = [value for value in secrets_used if value]
        text = "\n".join(lines)
        in_log = [value[:4] + "..." for value in used if value in text]
        in_file = [value[:4] + "..." for value in used if value.encode() in raw]
        faults = [line for line in lines if json.loads(line).get("ev") in ("social_fault", "account_fault")]
        check("nothing leaks: no password, token or host code of these tests is in a log line or in the accounts file; "
              "no fault was logged", len(used) > 40 and not in_log and not in_file and not faults and len(lines) > 50,
              f"{len(used)} {in_log} {in_file} {faults[:2]}")

    log = kept
    try:
        part("names and limits", names_and_limits)
        part("migration", migration)
        part("migration fails", migration_fails)
        part("names that are not ASCII", non_ascii_names)
        part("accounts", accounts_calls)
        part("exact names and look-alikes", look_alike_guests)
        part("password limits", password_limits)
        part("sessions", sessions)
        part("queues", queues)
        part("friends", friends_lists)
        part("live sockets", live_sockets)
        part("invitations", invitations)
        part("unlisted rooms", unlisted_rooms)
        part("seat names", seat_names)
        part("avatars", avatars)
        part("chats", chats)
        part("nothing leaked", nothing_leaked)
    finally:
        log = plain
        for server in list(servers):
            try:
                stop(server)
            except Exception:
                pass
        for data in folders:
            try:
                data.cleanup()
            except OSError:
                pass
    failed = [name for name, passed in results if not passed]
    assert not failed, failed
    print(f"PASS: accounts and friends, {len(results)} checks: names (exact ones protected, look-alikes allowed), the first start's copy and new "
          "tables with no ladder row changed, the app of before as today, going back, register, enter, password "
          f"change, sign-out (scrypt n=2^15 took {shared.get('scrypt_seconds', 0):.2f} s), tokens, every limit, both "
          "queues, friends lists, search, the live socket, invitations and host codes, blocks, Disallow Spectators, avatars, chat, "
          "and no password, token or host code in a log line or in the file")


def self_test_port():
    """A loopback port that is free for TCP and for UDP (Windows keeps ranges of UDP ports for itself)."""
    for _ in range(200):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as tcp, \
                socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
            try:
                tcp.bind(("127.0.0.1", 20000 + secrets.randbelow(28000)))
                udp.bind(("127.0.0.1", tcp.getsockname()[1]))
                return tcp.getsockname()[1]
            except OSError:
                continue
    raise OSError("no port is free for both TCP and UDP")


XXH3_KNOWN = ((0, "2d06800538d394c2"), (1, "05087bbed866d0de"), (3, "cbf04051b1cfdcb7"), (4, "27c8ae6b3a541384"),
              (8, "ae13769980b4e0b4"), (9, "91eb32de147aec54"), (16, "4189bdfb3faa2033"), (17, "60dc220812819671"),
              (62, "834af12c9e7ba4fe"), (128, "bd0c219e7f6df9cb"), (129, "e8042108919589c4"), (240, "660f61602fc87b7b"),
              (241, "e76ead552ee1869d"), (1024, "60ca9fff3f48fa26"), (1025, "048a06ddc5ae8dd1"), (5000, "83e37b8c28f3a842"))


def watcher_self_test():
    """The shared sending thread: a watcher that stops reading holds up nobody, and gets every byte
    in order once it reads again; one closed with a drain gets all that was queued."""
    # Values of .NET's System.IO.Hashing.XxHash3 over these bytes, one for each way through the function.
    for size, wanted in XXH3_KNOWN:
        assert f"{xxh3(bytes((i * 197 + size * 31 + (i >> 5)) & 255 for i in range(size))):016x}" == wanted, size

    def pair():
        with socket.create_server(("127.0.0.1", 0)) as listener:
            far = socket.create_connection(listener.getsockname(), timeout=10)
            near = listener.accept()[0]
        near.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 16384)
        failed = []
        watcher = Watcher(near, "room", lambda room, which, reason: failed.append(reason))
        watcher.start()
        return watcher, far, failed

    stuck, stuck_far, stuck_failed = pair()
    good, good_far, good_failed = pair()
    blocks = [struct.pack("!I", number) * 5000 for number in range(300)]        # 6 MB, under the 16 MiB limit
    longest = 0
    for block in blocks:
        begun = time.monotonic()
        assert stuck.push(block) and good.push(block[:40])
        longest = max(longest, time.monotonic() - begun)
        time.sleep(0.005)
    want, got, begun = b"".join(block[:40] for block in blocks), b"", time.monotonic()
    while len(got) < len(want):
        got += good_far.recv(65536)
    took = time.monotonic() - begun
    assert got == want and took < 10 and longest < 10 and good.sends < 40, (took, longest, good.sends)
    with stuck.cond:
        assert stuck.slow and stuck.pending_bytes > 1000000, stuck.pending_bytes
    stuck.close(drain=True)
    want, got = b"".join(blocks), bytearray()
    while True:
        data = stuck_far.recv(1 << 20)
        if not data:
            break
        got += data
    assert bytes(got) == want and not stuck_failed and not good_failed, (len(got), stuck_failed)
    good.limit = 1000
    assert good.push(b"x" * 1000) and not good.push(b"x" * 1001)       # over its limit: the caller removes it
    good_far.close()
    good.close()
    stuck_far.close()
    print("PASS: watcher sending: one shared thread, a watcher that does not read holds up nobody and loses nothing")


def feed_only_self_test(only=""):
    data = tempfile.TemporaryDirectory()
    server = Server(("127.0.0.1", self_test_port()), data.name, sweep_seconds=3600)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        feed_self_test(server, f"http://127.0.0.1:{server.server_port}", only)
    finally:
        server.shutdown()
        server.server_close()
        server.ladder.db.close()
        server.ladder.accounts.close()
        if server.replays:
            server.replays.close()
        data.cleanup()


def self_test():
    assert elo(1000, 1, 1000) == 1040 and elo(1000, 0, 1000) == 1000
    assert elo(1200, 0, 1800) == 1199 and elo(1800, 1, 1200) == 1801 and elo(1200.7, 1, 1800) == 1248
    assert round(elo(1200, 1, 1200)) == 1225 and round(elo(1400, 0, 1400)) == 1380
    assert [season_of(datetime.date(*d)) for d in ((2026, 11, 30), (2026, 12, 1), (2027, 2, 28), (2027, 3, 1),
                                                     (2027, 6, 1), (2027, 9, 1))] == [
        "fall-2026", "winter-2026", "winter-2026", "spring-2027", "summer-2027", "fall-2027"]
    data = tempfile.TemporaryDirectory()
    clock = {"now": datetime.datetime(2026, 12, 2, 12)}
    server = Server(("127.0.0.1", self_test_port()), data.name, lambda: clock["now"], sweep_seconds=3600)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    site = f"http://127.0.0.1:{server.server_port}"
    try:
        first = TestClient(site, "/v1/queue")
        second = TestClient(site, "/v1/queue")
        other = TestClient(site, "/v1/queue")
        first.send({"t": "queue", "name": "Alice", "version": "Subspace-1.0.7", "max_ping": 120})
        ids = {"Alice": first.receive("queued")["player"]}
        assert first.receive("searching")
        other.send({"t": "queue", "name": "Old", "version": "Subspace-1.0.6", "max_ping": 120})
        assert other.receive("queued")
        second.send({"t": "queue", "name": "Bob", "version": "Subspace-1.0.7", "max_ping": 120})
        ids["Bob"] = second.receive("queued")["player"]
        probes = {name: client.receive("probe") for client, name in ((first, "Alice"), (second, "Bob"))}
        sockets = {}
        for name in probes:
            sockets[name], server_ms = run_probe(site, probes[name], ids[name])
            assert server_ms is not None
        peers = {name: client.receive("peer") for client, name in ((first, "Alice"), (second, "Bob"))}
        assert peers["Alice"]["port"] == sockets["Bob"].getsockname()[1]
        first.send({"t": "probe-result", "id": probes["Alice"]["id"], "ping": 3, "server": 1})
        second.send({"t": "probe-result", "id": probes["Bob"]["id"], "ping": 4, "server": 1})
        matches = {name: client.receive("match") for client, name in ((first, "Alice"), (second, "Bob"))}
        assert matches["Alice"]["host"] and not matches["Bob"]["host"]
        assert matches["Alice"]["room"] == matches["Bob"]["room"] and matches["Alice"]["opponent"] == "Bob"
        room = matches["Alice"]["room"]
        assert 6 <= len(room) <= 12

        def ticket(player, room_code=room):
            request = urllib.request.Request(site + "/api/multiplayer/ticket", json.dumps(
                {"dev": "subspace", "room": room_code, "player_id": player, "name": "x"}).encode(),
                {"Content-Type": "application/json"})
            try:
                with urllib.request.urlopen(request, timeout=3) as response:
                    return json.load(response)
            except urllib.error.HTTPError as error:
                return {"status": error.code}

        assert ticket("nobody")["status"] == 403
        assert ticket(matches["Alice"]["player"], "otherroom")["status"] == 403
        host_ticket = ticket(matches["Alice"]["player"])["ticket"]
        join_ticket = ticket(matches["Bob"]["player"])["ticket"]
        host = TestClient(site, f"/room/{room}?ticket={urllib.parse.quote(host_ticket)}")
        welcome = host.receive("welcome")
        assert welcome["players"][0]["name"] == "Alice" and welcome["participants"][0]["slot"] == 0
        joiner = TestClient(site, f"/room/{room}?ticket={urllib.parse.quote(join_ticket)}")
        welcome = joiner.receive("welcome")
        assert [p["name"] for p in welcome["players"]] == ["Alice", "Bob"]
        assert [p["slot"] for p in welcome["participants"]] == [0, 1]
        joined = host.receive("join")
        assert joined["player"]["id"] == matches["Bob"]["player"]
        joiner.send({"t": "msg", "d": {"k": "p", "c": 5}})
        assert host.receive("msg")["d"]["c"] == 5
        host.send({"t": "msg", "to": matches["Bob"]["player"], "d": {"k": "kf", "id": "a"}})
        assert joiner.receive("msg")["d"]["id"] == "a"
        host.send({"t": "ping", "at": 7})
        assert host.receive("pong")["at"] == 7
        store = f"{site}/api/orca/keyframes/{room}/cap1"
        put = urllib.request.Request(store, b"keyframe", {"Authorization": "Ticket " + host_ticket}, method="PUT")
        with urllib.request.urlopen(put, timeout=3) as response:
            assert json.load(response)["size"] == 8
        get = urllib.request.Request(store, headers={"Authorization": "Ticket " + join_ticket})
        with urllib.request.urlopen(get, timeout=3) as response:
            assert response.read() == b"keyframe"
        bad = urllib.request.Request(store, headers={"Authorization": "Ticket nope"})
        try:
            urllib.request.urlopen(bad, timeout=3)
            raise AssertionError("bad keyframe ticket accepted")
        except urllib.error.HTTPError as error:
            assert error.code == 403
        joiner.close()
        away = host.receive("away")
        assert away["player"]["id"] == matches["Bob"]["player"]
        joiner = TestClient(site, f"/room/{room}?ticket={urllib.parse.quote(join_ticket)}")
        assert joiner.receive("welcome")
        assert host.receive("back")["player"]["id"] == matches["Bob"]["player"]

        third = TestClient(site, "/v1/queue")
        fourth = TestClient(site, "/v1/queue")
        third.send({"t": "queue", "name": "Carol", "version": "Subspace-1.0.6", "max_ping": 60})
        third.receive("queued")
        probe = {"Old": other.receive("probe")}
        probe["Carol"] = third.receive("probe")
        other.send({"t": "probe-result", "id": probe["Old"]["id"], "ping": 90, "server": 40})
        third.send({"t": "probe-result", "id": probe["Carol"]["id"], "ping": 95, "server": 40})
        assert other.receive("declined")["reason"] == "too_far"
        assert third.receive("declined")["reason"] == "too_far"
        fourth.send({"t": "queue", "name": "Dan", "version": "Subspace-1.0.6", "max_ping": 200})
        fourth.receive("queued")
        probe_old = other.receive("probe")
        probe_dan = fourth.receive("probe")
        assert probe_old["id"] == probe_dan["id"]
        other.send({"t": "probe-result", "id": probe_old["id"], "ping": None, "server": 30})
        fourth.send({"t": "probe-result", "id": probe_dan["id"], "ping": None, "server": 40})
        assert other.receive("match")["opponent"] == "Dan"
        assert fourth.receive("match")["opponent"] == "Old"
        third.send({"t": "cancel"})
        time.sleep(0.2)
        with server.matchmaker.lock:
            assert not server.matchmaker.waiting
        trio = {name: TestClient(site, "/v1/queue") for name in ("Ann", "Ben", "Cid")}
        duo = TestClient(site, "/v1/queue")
        duo.send({"t": "queue", "name": "Duo", "version": "Subspace-1.0.7", "max_ping": 300})
        duo.receive("queued")
        trio_ids = {}
        for name, client in trio.items():
            client.send({"t": "queue", "name": name, "version": "Subspace-1.0.7", "max_ping": 300, "players": 3})
            queued = client.receive("queued")
            assert queued["players"] == 3
            # "queued" is sent just before the player joins the list: the next one waits for the join.
            client.receive("searching")
            trio_ids[name] = queued["player"]
        assert trio["Ben"].receive("found")["count"] == 1
        trio_probes = {name: client.receive("probe") for name, client in trio.items()}
        assert len({p["id"] for p in trio_probes.values()}) == 1
        for name, client in trio.items():
            run_probe(site, trio_probes[name], trio_ids[name])[0].close()
            client.send({"t": "probe-result", "id": trio_probes[name]["id"], "ping": None,
                         "server": {"Ann": 20, "Ben": 30, "Cid": 40}[name]})
        trio_matches = {name: client.receive("match") for name, client in trio.items()}
        assert len({m["room"] for m in trio_matches.values()}) == 1
        assert [m["host"] for m in trio_matches.values()] == [True, False, False]
        assert trio_matches["Ann"]["opponents"] == ["Ben", "Cid"] and trio_matches["Cid"]["players"] == 3
        assert trio_matches["Ann"]["ping"] == 70
        trio_room = trio_matches["Ann"]["room"]
        assert ticket(trio_matches["Cid"]["player"], trio_room)["ticket"]
        with server.matchmaker.lock:
            assert [entry.name for entry in server.matchmaker.waiting] == ["Duo"]
        for client in (*trio.values(), duo):
            client.close()
        for client in (first, second, other, third, fourth, host, joiner):
            client.close()
        feed_self_test(server, site)
        ranked_self_test(server, site)
        replay_self_test(server, site)
        ladder_used_self_test()
        accounts_self_test()
        print("PASS: version-matched pairing, direct and server ping checks, declines, cancel, "
              "tickets, room roster names and slots, relay, keyframes, away/back, ranked accounts, "
              "rating windows, set verdicts, Elo, forfeits, test-build sets, ladder")
    finally:
        server.shutdown()
        server.server_close()
        server.ladder.db.close()
        server.ladder.accounts.close()
        if server.replays:
            server.replays.close()
        data.cleanup()


def main():
    parser = argparse.ArgumentParser(description="Subspace matchmaking and room server.")
    parser.add_argument("--listen", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--data", default=".")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--replay-dir", default=os.environ.get("SUBSPACE_REPLAY_DIR"),
                        help="folder for replay files (its own volume in production); default <data>/replays")
    parser.add_argument("--replay-reserve-bytes", type=int, default=REPLAY_RESERVE,
                        help="uploads are refused when the replay volume has less free space than this")
    parser.add_argument("--replay-cap-bytes", type=int, default=0,
                        help="uploads are refused when the stored replays pass this size; 0 = no cap")
    parser.add_argument("--replay-uploads-per-minute", type=int, default=REPLAY_UPLOADS_PER_MINUTE)
    parser.add_argument("--replay-room-attempts-per-minute", type=int, default=REPLAY_ROOM_ATTEMPTS_PER_MINUTE,
                        help="replay PUTs one room may make in a minute, whatever their answer; 0 = no limit")
    parser.add_argument("--replay-gets-per-minute", type=int, default=REPLAY_GETS_PER_MINUTE,
                        help="replay searches, pages and downloads one address may make in a minute, and, "
                             "counted apart, its saves of replays that are saved already; 0 = no limit")
    parser.add_argument("--replay-search-ms", type=float, default=REPLAY_SEARCH_SECONDS * 1000,
                        help="a replay search is stopped (503) after this long")
    parser.add_argument("--replay-unsaved-seconds", type=int, default=REPLAY_UNSAVED_SECONDS,
                        help="tests only: how long an unsaved replay is kept")
    parser.add_argument("--replay-grace-seconds", type=float, default=REPLAY_GRACE_SECONDS,
                        help="a closed room's players may still upload that room's replays for this long "
                             "(the game that was cut short when the room went); kept in memory only; 0 = no grace")
    parser.add_argument("--replay-saves-per-minute", type=int, default=REPLAY_SAVES_PER_MINUTE,
                        help="saves (POST .../save) of replays that are not saved yet one address may make in a "
                             "minute; a save of a replay that is saved already never counts; 0 = no limit")
    parser.add_argument("--replay-saves-per-hour", type=int, default=REPLAY_SAVES_PER_HOUR,
                        help="replays that may be newly saved in an hour, all addresses together (429 beyond "
                             "it); a brake on mass saving, not a limit per account; 0 = no limit")
    parser.add_argument("--test-room", action="append", default=[], metavar="SPEC",
                        help="tests only: a room that is there from the start, e.g. a With Friends room "
                             "(mode private) or one whose replays are link-only; SPEC is "
                             "CODE:MODE:ID=NAME,ID=NAME with :link-only after it or not")
    parser.add_argument("--test-room-join-seconds", type=float,
                        help="tests only: a room nobody has joined closes after this long (default 120)")
    parser.add_argument("--replay-public-origin", default=os.environ.get("SUBSPACE_REPLAY_ORIGIN"),
                        help="start of a replay's link, e.g. https://example.org; default: the request's Host")
    parser.add_argument("--replay-id-alphabet", default=REPLAY_ID_ALPHABET,
                        help="tests only: the characters replay ids are made of (one character: one id)")
    parser.add_argument("--sweep-seconds", type=float, default=15, help="tests only: time between sweeps")
    parser.add_argument("--feed-set", default=os.environ.get("SUBSPACE_FEED_SET", ""), metavar="NAME=VALUE,...",
                        help="the live feed's settings: accept=0 switches the feed off (no room is fed); "
                             "tests only: its times in seconds (pick, pick_most, hello_wait, stall, rest_wait, "
                             "lone_wait, struggle_gap, end_hold, quiet, quiet_legacy, away, standby_fresh, tick, "
                             "end_wait, linger) and cap, total_cap, opens")
    parser.add_argument("--watchers-max", type=int, default=WATCHERS_DEFAULT, metavar="N",
                        help="watchers of the whole server at one time (503 beyond it); 0 = no limit")
    parser.add_argument("--feed-only", action="store_true", help="with --self-test: only the live feed's tests")
    parser.add_argument("--only", default="", metavar="NAMES",
                        help="with --self-test --feed-only: only the scenarios whose name holds one of these words, "
                             "e.g. P4,P5")
    parser.add_argument("--account-set", default="", metavar="NAME=VALUE,...",
                        help="tests only, never on the live server: the limits of accounts and friends as "
                             "MOST/SECONDS (calls, fails_name_address, fails_address, fails_name, registers, "
                             "friends, searches, adds, invites, pair, messages; 0 = no limit), scrypt_n, and "
                             "friends_max, requests_out_max, requests_in_max, search_results, invite_seconds, "
                             "code_wait, code_keep, auth_seconds, idle_seconds, unauthed_max")
    parser.add_argument("--accounts-only", action="store_true",
                        help="with --self-test: only the tests of accounts and friends")
    args = parser.parse_args()
    if args.self_test:
        if args.accounts_only:
            return accounts_self_test()
        return feed_only_self_test(args.only) if args.feed_only or args.only else self_test()
    os.makedirs(args.data, exist_ok=True)
    if args.test_room_join_seconds is not None:
        global MATCH_JOIN_SECONDS
        MATCH_JOIN_SECONDS = args.test_room_join_seconds
    test_rooms = []
    for spec in args.test_room:
        fields = spec.split(":")
        players = [tuple(player.split("=", 1)) for player in fields[2].split(",")] if len(fields) in (3, 4) else []
        if (len(players) < 2 or any(len(player) != 2 for player in players) or
                not WATCH_ROOM_PATTERN.fullmatch(fields[0]) or fields[3:] not in ([], ["link-only"])):
            parser.error(f"--test-room {spec!r} is not CODE:MODE:ID=NAME,ID=NAME[:link-only]")
        test_rooms.append((fields[0], fields[1], players, len(fields) == 4))
    server = Server((args.listen, args.port), args.data, replay_dir=args.replay_dir, test_rooms=test_rooms,
                    replay_options={"unsaved_seconds": args.replay_unsaved_seconds,
                                    "reserve": args.replay_reserve_bytes, "cap": args.replay_cap_bytes,
                                    "per_minute": args.replay_uploads_per_minute,
                                    "room_attempts": args.replay_room_attempts_per_minute,
                                    "gets_per_minute": args.replay_gets_per_minute,
                                    "search_seconds": args.replay_search_ms / 1000,
                                    "saves_per_minute": args.replay_saves_per_minute,
                                    "saves_per_hour": args.replay_saves_per_hour,
                                    "origin": args.replay_public_origin or None,
                                    "id_alphabet": args.replay_id_alphabet},
                    sweep_seconds=args.sweep_seconds, replay_grace=args.replay_grace_seconds)
    try:
        server.rooms.feed_settings(args.feed_set)
    except ValueError as error:
        parser.error(f"--feed-set: {error}")
    server.rooms.watchers_max = max(0, args.watchers_max)
    if args.account_set:
        if not server.accounts:
            parser.error("--account-set: this server runs without accounts")
        try:
            account_settings(server.accounts, server.social, args.account_set)
        except ValueError as error:
            parser.error(f"--account-set: {error}")
        log("account_settings", set=args.account_set, why="tests only: the limits are not the live server's")
    log("accounts", on=bool(server.accounts), scrypt=server.accounts.params_text() if server.accounts else None)
    log("feed_settings", watchers_max=server.rooms.watchers_max, accept=server.rooms.feed_accept, protocol=FEED_PROTOCOL, times=server.rooms.feed_times,
        cap=server.rooms.feed_cap, total_cap=server.rooms.feed_total_cap, opens=server.rooms.feed_opens_per_minute,
        modes=list(QUEUE_MODES))
    log("listening", address=args.listen, port=server.server_port)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
