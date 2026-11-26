#!/usr/bin/env python3
"""Anonymous IPv4 STUN Binding for a QEMU user's reachable LAN address."""
import argparse
import ipaddress
import socket
import struct
import zlib

COOKIE = 0x2112A442
FINGERPRINT = 0x8028


def attribute(kind, value):
    return struct.pack('!HH', kind, len(value)) + value + bytes(-len(value) % 4)


def binding_response(packet, peer):
    """Answer Binding requests only; the mapped address always comes from recvfrom."""
    if not 20 <= len(packet) <= 2048:
        return None
    kind, length, cookie = struct.unpack_from('!HHI', packet)
    if kind != 1 or cookie != COOKIE or length % 4 or len(packet) != 20 + length:
        return None
    unknown = set()
    offset = 20
    while offset < len(packet):
        if offset + 4 > len(packet):
            return None
        key, size = struct.unpack_from('!HH', packet, offset)
        end = offset + 4 + size
        padded_end = end + (-size % 4)
        if padded_end > len(packet):
            return None
        if key == FINGERPRINT:
            if size != 4 or padded_end != len(packet):
                return None
            expected = zlib.crc32(packet[:offset]) ^ 0x5354554E
            if struct.unpack_from('!I', packet, offset + 4)[0] != expected:
                return None
        elif key < 0x8000:
            unknown.add(key)
        offset = padded_end
    if unknown:
        kind = 0x0111
        body = attribute(0x0009, b'\0\0\x04\x14Unknown Attribute')
        body += attribute(0x000A, b''.join(struct.pack('!H', key) for key in sorted(unknown)))
    else:
        kind = 0x0101
        address = bytes(a ^ b for a, b in zip(socket.inet_aton(peer[0]), struct.pack('!I', COOKIE)))
        body = attribute(0x0020, struct.pack('!BBH', 0, 1, peer[1] ^ (COOKIE >> 16)) + address)
    response = struct.pack('!HHI', kind, len(body) + 8, COOKIE) + packet[8:20] + body
    return response + attribute(FINGERPRINT, struct.pack('!I', zlib.crc32(response) ^ 0x5354554E))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--listen', required=True, type=ipaddress.IPv4Address)
    parser.add_argument('--port', default=3478, type=int)
    args = parser.parse_args()
    if not 0 <= args.port <= 65535:
        parser.error('--port must be between 0 and 65535')
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as listener:
        listener.bind((str(args.listen), args.port))
        address, port = listener.getsockname()
        print(f'STUN Binding listening on {address}:{port}', flush=True)
        while True:
            packet, peer = listener.recvfrom(65535)
            response = binding_response(packet, peer)
            if response is not None:
                try:
                    listener.sendto(response, peer)
                except OSError:
                    # A vanished client or transient ICMP error must not stop discovery.
                    continue


if __name__ == '__main__':
    main()
