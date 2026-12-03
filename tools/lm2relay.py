#!/usr/bin/env python3
"""LM2 Recomp lobby and relay server: ScareScraper online, with anyone (Play online) or with friends (a room name).

Run it on a computer every player can reach (a rented server, or a PC with its UDP port forwarded):

    python lm2relay.py [--port 41940]

Players reach it two ways:
  - Settings > Online > Play online (the game's built-in server address): everyone is in one public room, and
    Find Players and the game's Local Play list show every game hosted there.
  - Settings > Online > Relay server (this computer's address) and the same Room name: a private room.

It hands each player's messages to the other players in the same room, so no one needs a port forward and no one sees
another player's address. A host sends its game's info here every 2 s, and a player's search is answered from those,
so a search in a big room isn't sent to everyone. Nothing is stored; a player silent for 30 seconds is forgotten.
Python 3, standard library only.

Messages (UDP):
  player -> server: "LM2R", version 1, room length, room (ASCII, at most 31), u32 to, the message
                    to: 0 every other player in the room (a search), 0xFFFFFFFF only a sign of life,
                    0x0FFFFFFE the host's game info for the room's list (not passed on), else that player's id
  server -> player: "LM2R", version 1, 0, u32 the sender's id, the message
The message is the game's own ("LM2L", version, type, ...): type 1 a search, 2 a game's info.
"""
import argparse
import socket
import struct
import time

FORGET_AFTER = 30.0     # a player silent this long is gone
GAME_FOR = 6.0          # a host's game info is shown this long after it last sent it
MAX_ROOMS = 1000
MAX_PLAYERS = 4000      # in all rooms together
MAX_IN_ROOM = 2000
MAX_GAMES_SHOWN = 64    # answers to one search
SMALL_ROOM = 64         # up to this many, everything sent to "every player" reaches every player (older versions)
RATE = 400.0            # messages a second per player (ScareScraper in play: about 150)
BURST = 800.0
MAX_MESSAGE = 0x10000 + 64
LOBBY = 0x0FFFFFFE
ALIVE = 0xFFFFFFFF
LAST_ID = 0x0FFFFF00    # (player ids stay below LOBBY)

M_SCAN, M_ADVERTISE = 1, 2
GAME_INFO_SIZE = 12 + 0x480


class Player:
    __slots__ = ("id", "room", "seen", "tokens", "game", "game_at", "hosts_here")

    def __init__(self, pid, room, now):
        self.id, self.room, self.seen = pid, room, now
        self.tokens, self.game, self.game_at, self.hosts_here = BURST, None, 0.0, False


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", type=int, default=41940, help="UDP port to listen on (default 41940)")
    ap.add_argument("--quiet", action="store_true", help="don't print players joining and leaving")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", args.port))
    sock.settimeout(1.0)
    print(f"LM2 Recomp lobby and relay on UDP port {args.port}", flush=True)

    rooms = {}       # room -> {address: Player}
    players = {}     # address -> Player
    next_id = 1
    last_sweep = time.monotonic()
    last_count = None

    def say(text):
        if not args.quiet:
            print(time.strftime("%H:%M:%S"), text, flush=True)

    def send(data, addr):
        try:
            sock.sendto(data, addr)
        except OSError:
            pass

    def leave(addr):
        p = players.pop(addr)
        room = rooms.get(p.room)
        if room is not None:
            room.pop(addr, None)
            if not room:
                del rooms[p.room]
        return p

    while True:
        try:
            data, addr = sock.recvfrom(70000)
        except socket.timeout:
            data = None
        except OSError:  # (Windows: a player's port closed)
            continue
        now = time.monotonic()
        if now - last_sweep > 5:
            last_sweep = now
            for a in [a for a, p in players.items() if now - p.seen > FORGET_AFTER]:
                p = leave(a)
                say(f"room {p.room!r}: player {p.id} gone")
            count = (len(players), sum(1 for p in players.values() if p.game and now - p.game_at < GAME_FOR))
            if count != last_count:
                last_count = count
                say(f"{count[0]} player(s) online, {count[1]} game(s) open")
        if not data or len(data) < 10 or len(data) > MAX_MESSAGE or data[:4] != b"LM2R" or data[4] != 1:
            continue
        rl = data[5]
        if rl > 31 or len(data) < 10 + rl:
            continue
        room_name = data[6:6 + rl].decode("ascii", "replace")
        (to,) = struct.unpack_from("<I", data, 6 + rl)
        msg = data[10 + rl:]

        me = players.get(addr)
        if me is not None and me.room != room_name:  # (moved to another room: starts over there)
            leave(addr)
            me = None
        if me is None:
            room = rooms.get(room_name)
            if room is None and len(rooms) >= MAX_ROOMS:
                continue
            if len(players) >= MAX_PLAYERS or (room is not None and len(room) >= MAX_IN_ROOM):
                continue
            if room is None:
                room = rooms[room_name] = {}
            me = players[addr] = room[addr] = Player(next_id, room_name, now)
            next_id = next_id % LAST_ID + 1
            say(f"room {room_name!r}: player {me.id}")
        room = rooms[room_name]
        me.tokens = min(BURST, me.tokens + (now - me.seen) * RATE)
        me.seen = now
        if me.tokens < 1:
            continue  # (too many messages: dropped)
        me.tokens -= 1
        if to == ALIVE or not msg:
            continue
        if to == LOBBY:  # a host's game info for the room's list
            if len(msg) == GAME_INFO_SIZE and msg[:4] == b"LM2L" and msg[5] == M_ADVERTISE:
                me.game, me.game_at, me.hosts_here = msg, now, True
            continue
        out = b"LM2R\x01\x00" + struct.pack("<I", me.id) + msg
        if to != 0:
            for a, p in room.items():
                if p.id == to:
                    if a != addr:
                        send(out, a)
                    break
            continue
        # To every other player: a search is answered here by the games whose hosts send their info here; the rest
        # (older versions) get it themselves, in a small room.
        is_search = len(msg) >= 12 and msg[:4] == b"LM2L" and msg[5] == M_SCAN
        shown = 0
        for a, p in room.items():
            if a == addr:
                continue
            if is_search and p.hosts_here:
                if p.game and now - p.game_at < GAME_FOR and shown < MAX_GAMES_SHOWN:
                    send(b"LM2R\x01\x00" + struct.pack("<I", p.id) + p.game, addr)
                    shown += 1
            elif len(room) <= SMALL_ROOM:
                send(out, a)


if __name__ == "__main__":
    main()
