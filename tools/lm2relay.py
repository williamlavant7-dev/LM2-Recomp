#!/usr/bin/env python3
"""LM2 Recomp relay server: ScareScraper online for players whose routers can't take incoming connections.

Run it on any computer every player can reach (a rented server, or a PC with its UDP port forwarded), then each
player sets Settings > Online > Relay server to this computer's address and types the same Room name:

    python lm2relay.py [--port 41940]

It only hands each player's messages to the other players in the same room. Nothing is stored; a player silent for
30 seconds is forgotten. Python 3, standard library only.

Messages (UDP):
  player -> relay: "LM2R", version 1, room length, room (ASCII, at most 31), u32 to (0: every other player in the room,
                   0xFFFFFFFF: only a sign of life, else that player's id), the message
  relay -> player: "LM2R", version 1, 0, u32 the sender's id, the message
"""
import argparse
import socket
import struct
import time

FORGET_AFTER = 30.0
MAX_ROOMS = 1000
MAX_PLAYERS = 16  # per room


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", type=int, default=41940, help="UDP port to listen on (default 41940)")
    ap.add_argument("--quiet", action="store_true", help="don't print players joining and leaving")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", args.port))
    sock.settimeout(1.0)
    print(f"LM2 Recomp relay on UDP port {args.port}", flush=True)

    rooms = {}       # room -> {address: [id, last seen]}
    next_id = 1
    last_sweep = time.monotonic()

    def say(text):
        if not args.quiet:
            print(time.strftime("%H:%M:%S"), text, flush=True)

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
            for room in list(rooms):
                players = rooms[room]
                for a in [a for a, p in players.items() if now - p[1] > FORGET_AFTER]:
                    say(f"room {room!r}: player {players[a][0]} gone")
                    del players[a]
                if not players:
                    del rooms[room]
        if not data or len(data) < 10 or data[:4] != b"LM2R" or data[4] != 1:
            continue
        rl = data[5]
        if rl > 31 or len(data) < 10 + rl:
            continue
        room = data[6:6 + rl].decode("ascii", "replace")
        (to,) = struct.unpack_from("<I", data, 6 + rl)
        msg = data[10 + rl:]
        players = rooms.get(room)
        if players is None:
            if len(rooms) >= MAX_ROOMS:
                continue
            players = rooms[room] = {}
        me = players.get(addr)
        if me is None:
            if len(players) >= MAX_PLAYERS:
                continue
            me = players[addr] = [next_id, now]
            next_id = next_id % 0x0FFFFFFF + 1
            say(f"room {room!r}: player {me[0]} from {addr[0]}:{addr[1]}")
        me[1] = now
        if to == 0xFFFFFFFF or not msg:
            continue
        out = b"LM2R\x01\x00" + struct.pack("<I", me[0]) + msg
        for a, p in players.items():
            if a != addr and (to == 0 or p[0] == to):
                try:
                    sock.sendto(out, a)
                except OSError:
                    pass


if __name__ == "__main__":
    main()
