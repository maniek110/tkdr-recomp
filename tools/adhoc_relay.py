#!/usr/bin/env python3
"""Tiny UDP relay for tkdr-recomp's emulated PSP ad-hoc networking.

It groups clients by their ad-hoc group name and forwards their datagrams to
the other members of the same group. It only relays packets in memory: no game
data is stored, nothing is logged about packet contents.

    python3 tools/adhoc_relay.py [port]          (default 24242)

Clients (the game) are configured with ms0/tkdr-net.cfg:  relay=<host>:<port>

Wire format (little endian):
  client -> relay  REGISTER : "TKDR" 01 group[8] mac[6] pad[2]
  client -> relay  DATA     : "TKDR" 02 group[8] dst[6] payload...   (dst ff* = everyone else)
  relay -> client  MEMBERS  : "TKDR" 81 group[8] count u16 mac[6]*count
  relay -> client  DATA     : "TKDR" 82 src[6] payload...
"""
import socket
import struct
import sys
import time

MAGIC = b"TKDR"
T_REGISTER, T_DATA = 1, 2
T_MEMBERS, T_DATA_OUT = 0x81, 0x82
PEER_TIMEOUT = 4.0     # seconds without REGISTER before a member is dropped
BCAST = b"\xff" * 6


class Relay:
    def __init__(self, port):
        self.port = port
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("0.0.0.0", port))
        self.groups = {}  # group(bytes) -> {mac(bytes): [addr, last_seen]}

    def members_packet(self, group):
        g = self.groups[group]
        return MAGIC + struct.pack("<B8sH", T_MEMBERS, group, len(g)) + b"".join(g.keys())

    def send_members(self, group):
        pkt = self.members_packet(group)
        for mac, (addr, _) in self.groups.get(group, {}).items():
            self.sock.sendto(pkt, addr)

    def expire(self):
        now = time.monotonic()
        for group in list(self.groups):
            g = self.groups[group]
            gone = [m for m, (_, t) in g.items() if now - t > PEER_TIMEOUT]
            for m in gone:
                del g[m]
                print(f"{time.strftime('%H:%M:%S')} group {group!r}: {m.hex(':')} left", flush=True)
            if gone:
                self.send_members(group)
            if not g:
                del self.groups[group]

    def handle(self, data, addr):
        if len(data) < 6 or data[:4] != MAGIC:
            return
        t = data[4]
        if t == T_REGISTER and len(data) >= 21:
            group, mac = data[5:13], data[13:19]
            g = self.groups.setdefault(group, {})
            new = mac not in g
            g[mac] = [addr, time.monotonic()]
            if new:
                print(f"{time.strftime('%H:%M:%S')} group {group!r}: {mac.hex(':')} joined ({len(g)} member(s))", flush=True)
                self.send_members(group)
            else:
                self.sock.sendto(self.members_packet(group), addr)
        elif t == T_DATA and len(data) >= 19:
            group, dst, payload = data[5:13], data[13:19], data[19:]
            g = self.groups.get(group)
            if not g:
                return
            now = time.monotonic()
            # the sender's mac is the one registered at this address
            src = None
            for mac, (a, ts) in g.items():
                if a == addr:
                    src = mac
                    break
            if src is None:
                return
            out = MAGIC + bytes([T_DATA_OUT]) + src + payload
            for mac, (a, ts) in g.items():
                if mac == src or now - ts > PEER_TIMEOUT:
                    continue
                if dst == BCAST or dst == mac:
                    self.sock.sendto(out, a)

    def run(self):
        self.sock.settimeout(0.25)
        print(f"tkdr ad-hoc relay listening on UDP {self.port}", flush=True)
        while True:
            try:
                data, addr = self.sock.recvfrom(65536)
                self.handle(data, addr)
            except socket.timeout:
                pass
            except OSError as e:
                print("relay:", e, flush=True)
            self.expire()


if __name__ == "__main__":
    Relay(int(sys.argv[1]) if len(sys.argv) > 1 else 24242).run()
