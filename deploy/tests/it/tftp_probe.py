# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Which interfaces a TFTP request (UDP 69) arrives on, through the host's firewall.

Run as root in a network namespace of its own (deploy/tests/it_tftp_mesh_only.sh runs it in
a container). For each interface named on the command line it makes a tun
device of that name, gives it an IPv4 and an IPv6 address, and writes into it
a read request for a file, as a peer on that link would send it, over IPv4 and
over IPv6, to port 69 and to port 70. A socket bound to every address on each
port, as in.tftpd binds, collects what the kernel delivers.

Prints one line per probe: "<interface> <v4|v6> <port> arrived|dropped".
"""

import fcntl
import ipaddress
import os
import socket
import struct
import subprocess
import sys
import time

TUNSETIFF = 0x400454CA
IFF_TUN = 0x0001
IFF_NO_PI = 0x1000
PORTS = (69, 70)


def checksum(data):
    if len(data) % 2:
        data += b"\0"
    total = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return ~total & 0xFFFF


def udp(sport, dport, payload, pseudo):
    length = 8 + len(payload)
    header = struct.pack("!HHHH", sport, dport, length, 0)
    csum = checksum(pseudo + header + payload) or 0xFFFF
    return struct.pack("!HHHH", sport, dport, length, csum) + payload


def ipv4_packet(src, dst, dport, payload):
    s, d = ipaddress.IPv4Address(src).packed, ipaddress.IPv4Address(dst).packed
    pseudo = s + d + struct.pack("!BBH", 0, socket.IPPROTO_UDP, 8 + len(payload))
    body = udp(40000, dport, payload, pseudo)
    header = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(body), 1, 0, 64, socket.IPPROTO_UDP, 0, s, d)
    header = header[:10] + struct.pack("!H", checksum(header)) + header[12:]
    return header + body


def ipv6_packet(src, dst, dport, payload):
    s, d = ipaddress.IPv6Address(src).packed, ipaddress.IPv6Address(dst).packed
    pseudo = s + d + struct.pack("!I3xB", 8 + len(payload), socket.IPPROTO_UDP)
    body = udp(40000, dport, payload, pseudo)
    return struct.pack("!IHBB16s16s", 6 << 28, len(body), socket.IPPROTO_UDP, 64, s, d) + body


def make_tun(name, index):
    fd = os.open("/dev/net/tun", os.O_RDWR)
    fcntl.ioctl(fd, TUNSETIFF, struct.pack("16sH", name.encode(), IFF_TUN | IFF_NO_PI))
    v4, v6 = "10.69.%d.1" % index, "fd69:%x::1" % index
    for cmd in (
        ["ip", "addr", "add", v4 + "/24", "dev", name],
        ["ip", "-6", "addr", "add", v6 + "/64", "dev", name, "nodad"],
        ["ip", "link", "set", name, "up"],
    ):
        subprocess.run(cmd, check=True)
    return fd, v4, v6


def main(names):
    sockets = {}
    for port in PORTS:
        s = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
        s.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
        s.bind(("::", port))
        s.setblocking(False)
        sockets[port] = s
    tuns = {name: make_tun(name, i + 1) for i, name in enumerate(names)}
    time.sleep(0.5)
    sent = []
    for name, (fd, v4, v6) in tuns.items():
        peer4, peer6 = v4[:-1] + "2", v6[:-1] + "2"
        for port in PORTS:
            for family, build, src, dst in (("v4", ipv4_packet, peer4, v4), ("v6", ipv6_packet, peer6, v6)):
                tag = "%s %s %d" % (name, family, port)
                # A read request whose file name is the probe's tag, so what arrives says where it came from.
                rrq = b"\0\x01" + tag.encode() + b"\0octet\0"
                os.write(fd, build(src, dst, port, rrq))
                sent.append(tag)
    time.sleep(1.0)
    arrived = set()
    for s in sockets.values():
        while True:
            try:
                data, _ = s.recvfrom(2048)
            except BlockingIOError:
                break
            arrived.add(data[2:].split(b"\0")[0].decode())
    for tag in sent:
        print(tag, "arrived" if tag in arrived else "dropped")


if __name__ == "__main__":
    main(sys.argv[1:])
