# The lobby server (Play online)

**Play online** (Settings > Online) sends ScareScraper's Local Play through one server everyone can reach: the lobby
server, `tools/lm2relay.py` (shipped as `files\relay\lm2relay.py`). It keeps the list of games that are open, answers
the players' searches with it, and passes each player's messages to the others in their game. Players never see
each other's addresses and need no router setup.

The game reaches the server at `LM2_PUBLIC_SERVER` in `runtime/services/ldn.c`. A player can point their copy at
another server with `public_server = <address>` in `lm2recomp.ini` (or `LARECOMP_LDN_PUBLIC` for test runs).

## What it needs

- A computer that is always on, with a public IPv4 address and UDP port **41940** open. The smallest rented Linux
  server is plenty (1 CPU, 512 MB to 1 GB of memory): a game of four sends about 150 small messages a second through
  it.
- Python 3 (any recent version; standard library only).

## Setting one up (a rented Linux server)

1. Rent the smallest Linux server (Ubuntu or Debian) from any provider, and note its public IPv4 address.
2. In the provider's firewall settings for the server, allow **UDP** port **41940** in.
3. Log in to it (`ssh root@<address>`), then:

   ```sh
   apt-get update && apt-get install -y python3
   useradd --system --no-create-home lm2lobby
   mkdir -p /opt/lm2lobby
   ```

   and copy `lm2relay.py` there from your PC (it's in the release's `files\relay` folder), in PowerShell:
   `scp lm2relay.py root@<address>:/opt/lm2lobby/`

4. Make it start by itself and restart if it stops: save this as `/etc/systemd/system/lm2lobby.service`:

   ```ini
   [Unit]
   Description=LM2 Recomp lobby server
   After=network-online.target

   [Service]
   User=lm2lobby
   ExecStart=/usr/bin/python3 /opt/lm2lobby/lm2relay.py --port 41940
   Restart=always

   [Install]
   WantedBy=multi-user.target
   ```

   then `systemctl enable --now lm2lobby`. `journalctl -u lm2lobby -f` shows players arriving and leaving.
5. If the server runs its own firewall (`ufw`): `ufw allow 41940/udp`.
6. Put the address in `LM2_PUBLIC_SERVER` (`"<address>"`, or a host name that points at it) and build a release.

Changing servers later: point a host name at the new one, or release a version with the new address.

## Limits

Built in (`tools/lm2relay.py`): 4000 players and 1000 rooms at once, 2000 in one room, 400 messages a second per
player, and at most 64 games in the answer to one search. A player silent for 30 seconds is forgotten; a game stays
listed 6 seconds after its host last sent its info.
