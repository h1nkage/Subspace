#!/usr/bin/env python3
import argparse
import base64
import datetime
import hashlib
import html
import json
import math
import os
import re
import secrets
import socket
import sqlite3
import struct
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOM_SIZE = 4
PROBE_SECONDS = 8
AVOID_SECONDS = 90
MATCH_JOIN_SECONDS = 120
ROOM_IDLE_SECONDS = 600
NAME_PATTERN = re.compile(r"[^\x00-\x1f\x7f]{1,24}")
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
FORMER_NAMES_SHOWN = 10


def frame(payload):
    data = json.dumps(payload).encode()
    if len(data) < 126:
        header = bytes([0x81, len(data)])
    elif len(data) < 65536:
        header = bytes([0x81, 126]) + struct.pack("!H", len(data))
    else:
        header = bytes([0x81, 127]) + struct.pack("!Q", len(data))
    return header + data


def masked_frame(payload):
    data = json.dumps(payload).encode()
    mask = secrets.token_bytes(4)
    if len(data) < 126:
        header = bytes([0x81, 0x80 | len(data)])
    elif len(data) < 65536:
        header = bytes([0x81, 0x80 | 126]) + struct.pack("!H", len(data))
    else:
        header = bytes([0x81, 0x80 | 127]) + struct.pack("!Q", len(data))
    return header + mask + bytes(byte ^ mask[index % 4] for index, byte in enumerate(data))


def read_frame(stream):
    while True:
        header = stream.read(2)
        if len(header) != 2:
            raise EOFError
        opcode, size = header[0] & 15, header[1] & 127
        if size == 126:
            size = struct.unpack("!H", stream.read(2))[0]
        elif size == 127:
            size = struct.unpack("!Q", stream.read(8))[0]
        if size > 1024 * 1024:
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


def formerly_text(names):
    if not names:
        return ""
    if len(names) > FORMER_NAMES_SHOWN:
        return f"Formerly: {names[0]} ... {names[-1]}"
    return "Formerly: " + ", ".join(names)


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
                    self.accounts.commit()
                player_id = row[0]
            else:
                player_id = self.accounts.execute(
                    "INSERT INTO players (key_hash, name, name_key, created) VALUES (?, ?, ?, ?)",
                    (key_hash, name, name_key, now_text())).lastrowid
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
            former = {}
            for player, name in db.execute("SELECT player, name FROM former_names ORDER BY id"):
                former.setdefault(player, []).append(name)
        return [{"rank": i + 1, "name": r[0], "rating": round(r[1]), "elo": round(r[1]), "gxe": gxe(r[4], r[5]),
                 "glicko": {"r": round(r[4]), "rd": round(r[5])}, "wins": r[2], "losses": r[3],
                 "formerly": former.get(r[6], [])}
                for i, r in enumerate(rows)]

def ladder_row(player):
    title = ""
    if player["formerly"]:
        title = ' title="' + html.escape(formerly_text(player["formerly"]), quote=True) + '"'
    return (f'<tr><td class="rank">{player["rank"]}</td><td class="name"{title}>{html.escape(player["name"])}</td>'
            f'<td>{player["elo"]}</td><td>{player["gxe"]:.1f}%</td>'
            f'<td>{player["glicko"]["r"]} &plusmn; {player["glicko"]["rd"]}</td></tr>')


def ladder_page(season, players):
    rows = "".join(ladder_row(p) for p in players)
    if not rows:
        rows = "<tr><td colspan=\"5\" class=\"empty\">No sets have been played yet for this season--YOU could be the first!</td></tr>"
    title = html.escape(season.replace("-", " ").title())
    return f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Subspace Ladder</title>
<style>
body {{ font-family: Verdana, Helvetica, Arial, sans-serif; font-size: 14px; background: #f4f4f4; color: #222; margin: 0; padding: 24px 12px; }}
main {{ max-width: 640px; margin: 0 auto; }}
h1 {{ font-size: 22px; margin: 0 0 4px; }}
p.season {{ margin: 0 0 16px; color: #555; }}
table {{ width: 100%; border-collapse: collapse; background: #fff; border: 1px solid #aaa; }}
th, td {{ padding: 4px 8px; border-bottom: 1px solid #ddd; text-align: left; }}
th {{ background: #e3e9f1; border-bottom: 1px solid #aaa; }}
td.rank {{ text-align: right; color: #555; width: 2em; }}
td.name {{ font-weight: bold; }}
td.name[title] {{ cursor: help; text-decoration: underline dotted #999; }}
td.empty {{ text-align: center; color: #555; padding: 16px; }}
tr:hover td {{ background: #f0f4fa; }}
</style>
</head>
<body>
<main>
<h1>Subspace Ranked Ladder</h1>
<p class="season">{title} Season{f" &middot; top {len(players)}" if players else ""}</p>
<table>
<tr><th></th><th>Name</th><th>Elo</th><th>GXE</th><th>Glicko-1</th></tr>
{rows}
</table>
</main>
</body>
</html>
"""


def room_code():
    return "".join(secrets.choice("abcdefghijklmnopqrstuvwxyz0123456789") for _ in range(10))


def log(event, **fields):
    print(json.dumps({"at": time.strftime("%H:%M:%S"), "ev": event, **fields}), flush=True)


class Rooms:
    def __init__(self, ladder):
        self.ladder = ladder
        self.lock = threading.RLock()
        self.matches = {}
        self.tickets = {}
        self.members = {}
        self.sockets = {}
        self.away = set()
        self.captures = {}
        self.touched = {}
        self.leave_wait = LEAVE_REPORT_WAIT

    def add_match(self, room, host, joiner, mode="casual", ladder_ids=None, others=(), trial_ratings=None):
        seated = [host, joiner, *others]
        with self.lock:
            self.matches[room] = {"players": {player: name for player, name in seated},
                                  "slots": {player: slot for slot, (player, _) in enumerate(seated)},
                                  "created": time.monotonic(),
                                  "mode": mode, "ladder": ladder_ids or {}, "set": None, "sets": 0,
                                  "trial": trial_ratings}
            self.touched[room] = time.monotonic()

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
                    return self.final(room, message["winner"], "games")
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

    def final(self, room, winner, disposition, draw=False, reason=None):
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
                    return self.final(room, winner, "games")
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
                return self.final(room, claim["winner"], "games")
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
            token = secrets.token_urlsafe(24)
            self.tickets[token] = (room, player)
            self.touched[room] = time.monotonic()
            return token

    def ticket(self, token, room=None):
        with self.lock:
            owner = self.tickets.get(token)
            if not owner or (room is not None and owner[0] != room):
                return None
            return owner

    def name(self, room, player):
        match = self.matches.get(room)
        return match["players"].get(player, player) if match else player

    def roster(self, room, local, kind="welcome", changed=None, away=False):
        members = sorted((seat, name) for (code, name), seat in self.members.items() if code == room)
        ranked = self.mode(room) == "ranked"
        match = self.matches.get(room)
        current = match["set"] if match else None
        extra = {"matchId": current["id"]} if current and not current["done"] else {}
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
                connected = any(code == room for code, _ in self.sockets)
                match = self.matches.get(room)
                stale_match = (match and not connected and
                               not any(code == room for code, _ in self.members) and
                               now - match["created"] > MATCH_JOIN_SECONDS)
                idle = not connected and now - self.touched[room] > ROOM_IDLE_SECONDS
                if stale_match or idle:
                    self.matches.pop(room, None)
                    self.touched.pop(room, None)
                    for key in [key for key in self.members if key[0] == room]:
                        self.members.pop(key, None)
                    self.away = {key for key in self.away if key[0] != room}
                    for key in [key for key in self.captures if key[0] == room]:
                        self.captures.pop(key, None)
                    for token in [token for token, owner in self.tickets.items() if owner[0] == room]:
                        self.tickets.pop(token, None)
                    log("room_closed", room=room)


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
                return False
            entry = next((p for p in probe.players if p.id == player), None)
            if not entry:
                return False
            probe.endpoints[entry.id] = address
            if len(probe.players) == 2 and len(probe.endpoints) == 2 and not probe.peers_sent:
                probe.peers_sent = True
                first, second = probe.players
                first.connection.send({"t": "peer", "id": probe.id, "host": probe.endpoints[second.id][0],
                                       "port": probe.endpoints[second.id][1]})
                second.connection.send({"t": "peer", "id": probe.id, "host": probe.endpoints[first.id][0],
                                        "port": probe.endpoints[first.id][1]})
            return True

    def result(self, entry, message):
        with self.lock:
            probe = entry.probe
            if not probe or probe.id != message.get("id") or probe.id not in self.probes:
                return
            ping = message.get("ping")
            server = message.get("server")
            probe.results[entry.id] = (ping if isinstance(ping, int) and 0 <= ping < 10000 else None,
                                       server if isinstance(server, int) and 0 <= server < 10000 else None)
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
        log("probe_end", probe=probe.id, ping=measured, how=how, limit=limit, accepted=accepted)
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


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, data=".", clock=utc_now):
        self.ladder = Ladder(data, clock)
        self.rooms = Rooms(self.ladder)
        self.matchmaker = Matchmaker(self.rooms)
        super().__init__(address, Handler)
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        udp.bind((address[0], self.server_port))
        self.matchmaker.udp = udp
        self.matchmaker.udp_port = udp.getsockname()[1]
        threading.Thread(target=self.matchmaker.serve_udp, args=(udp,), daemon=True).start()
        threading.Thread(target=self.sweep, daemon=True).start()
        threading.Thread(target=self.matchmaker.repair, daemon=True).start()

    def sweep(self):
        while True:
            time.sleep(15)
            self.rooms.sweep()
            try:
                self.ladder.decay_due()
            except sqlite3.Error as error:
                log("decay_failed", error=str(error))

    def server_close(self):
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

    def reply_html(self, text, status=200):
        data = text.encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def body(self):
        count = int(self.headers.get("Content-Length", 0))
        if count > 16384:
            return None
        try:
            value = json.loads(self.rfile.read(count))
        except ValueError:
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

    def do_POST(self):
        if self.path == "/v1/profile":
            body = self.body() or {}
            key = str(body.get("key", ""))
            if not KEY_PATTERN.fullmatch(key):
                return self.reply({"error": "bad request"}, 400)
            return self.reply(self.server.ladder.record_of(key))
        if self.path != "/api/multiplayer/ticket":
            return self.reply({}, 404)
        body = self.body()
        if not body:
            return self.reply({"error": "bad request"}, 400)
        token = self.server.rooms.mint(str(body.get("room", "")), str(body.get("player_id", "")))
        if not token:
            return self.reply({"error": "This match is over or was never made"}, 403)
        proxied = self.client_address[0] in ("127.0.0.1", "::1")
        scheme = "https" if proxied and self.headers.get("X-Forwarded-Proto") == "https" else "http"
        self.reply({"url": scheme + "://" + self.headers.get("Host", ""), "ticket": token,
                    "direct": True, "ice": ICE_SERVERS})

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path)
        if path.path == "/v1/queue":
            return self.queue()
        if path.path.startswith("/api/orca/keyframes/"):
            return self.keyframe("get")
        if path.path.startswith("/room/"):
            return self.room(path.path[len("/room/"):],
                             urllib.parse.parse_qs(path.query).get("ticket", [""])[0])
        if path.path == "/v1/ladder":
            return self.reply({"season": self.server.ladder.season, "players": self.server.ladder.top()})
        if path.path in ("/", "/ladder"):
            players = self.server.ladder.top()
            return self.reply_html(ladder_page(self.server.ladder.season, players))
        if path.path == "/v1/status":
            with self.server.matchmaker.lock:
                waiting = len(self.server.matchmaker.waiting)
            return self.reply({"waiting": waiting})
        return self.reply({}, 404)

    def do_PUT(self):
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
                    version = str(message.get("version", ""))
                    max_ping = message.get("max_ping")
                    mode = message.get("mode", "casual")
                    key = str(message.get("key", ""))
                    players = message.get("players", 2)
                    if not isinstance(players, int) or not 2 <= players <= ROOM_SIZE or mode == "ranked":
                        players = 2
                    if (not NAME_PATTERN.fullmatch(name) or not VERSION_PATTERN.fullmatch(version) or
                            not isinstance(max_ping, int) or not 20 <= max_ping <= 500 or
                            mode not in ("casual", "ranked") or
                            (mode == "ranked" and not KEY_PATTERN.fullmatch(key))):
                        connection.send({"t": "error", "error": "Bad queue request."})
                        break
                    profile = None
                    if mode == "ranked":
                        profile, problem = self.server.ladder.claim(key, name)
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
        connection = self.upgrade()
        if not connection:
            return
        departed = False
        with rooms.lock:
            returning = (room, player) in rooms.sockets or (room, player) in rooms.away
            old = rooms.sockets.get((room, player))
            if old:
                old.close()
            rooms.away.discard((room, player))
            rooms.sockets[(room, player)] = connection
            rooms.touched[room] = time.monotonic()
            rooms.player_back(room, player)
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
            connection.close()
            log("room_leave", room=room, player=rooms.name(room, player), departed=departed)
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
    page = urllib.request.urlopen(site + "/ladder", timeout=3).read().decode()
    assert "Glicko-1" in page and "1500 &plusmn; 117" in page and "50.0%" in page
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
    assert formerly_text([]) == "" and formerly_text(["a", "b"]) == "Formerly: a, b"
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
    assert formerly_text([str(n) for n in range(10)]) == "Formerly: " + ", ".join(str(n) for n in range(10))
    assert formerly_text([str(n) for n in range(11)]) == "Formerly: 0 ... 10"
    ladder.claim(key_a, "hinkpink")
    ladder.claim(key_a, "HinkPink")
    ladder.claim(key_a, "en <cage>")
    ladder.claim(key_a, "en <cage>")
    entry = [p for p in ladder.top() if p["name"] == "en <cage>"][0]
    assert entry["formerly"] == ["Alice", "HinkPink"]
    page = urllib.request.urlopen(site + "/ladder", timeout=3).read().decode()
    assert 'title="Formerly: Alice, HinkPink">en &lt;cage&gt;</td>' in page


def self_test():
    assert elo(1000, 1, 1000) == 1040 and elo(1000, 0, 1000) == 1000
    assert elo(1200, 0, 1800) == 1199 and elo(1800, 1, 1200) == 1801 and elo(1200.7, 1, 1800) == 1248
    assert round(elo(1200, 1, 1200)) == 1225 and round(elo(1400, 0, 1400)) == 1380
    assert [season_of(datetime.date(*d)) for d in ((2026, 11, 30), (2026, 12, 1), (2027, 2, 28), (2027, 3, 1),
                                                     (2027, 6, 1), (2027, 9, 1))] == [
        "fall-2026", "winter-2026", "winter-2026", "spring-2027", "summer-2027", "fall-2027"]
    data = tempfile.TemporaryDirectory()
    clock = {"now": datetime.datetime(2026, 12, 2, 12)}
    server = Server(("127.0.0.1", 0), data.name, lambda: clock["now"])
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
        ranked_self_test(server, site)
        print("PASS: version-matched pairing, direct and server ping checks, declines, cancel, "
              "tickets, room roster names and slots, relay, keyframes, away/back, ranked accounts, "
              "rating windows, set verdicts, Elo, forfeits, test-build sets, ladder")
    finally:
        server.shutdown()
        server.server_close()
        server.ladder.db.close()
        server.ladder.accounts.close()
        data.cleanup()


def main():
    parser = argparse.ArgumentParser(description="Subspace matchmaking and room server.")
    parser.add_argument("--listen", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--data", default=".")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    os.makedirs(args.data, exist_ok=True)
    server = Server((args.listen, args.port), args.data)
    log("listening", address=args.listen, port=server.server_port)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
