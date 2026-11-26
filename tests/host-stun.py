#!/usr/bin/env python3
"""Exercise Binding interoperability, malformed datagrams and a real UDP listener."""
import importlib.util
from pathlib import Path
import socket
import struct
import subprocess
import sys
import unittest
import zlib

SERVER = Path(__file__).resolve().parents[1] / 'src/host/stun-server.py'
spec = importlib.util.spec_from_file_location('stun_server', SERVER)
stun = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stun)
TRANSACTION = bytes.fromhex('b7e7a701bc34d686fa87dfae')


def request(body=b''):
    return bytes.fromhex('0001') + struct.pack('!H', len(body)) + bytes.fromhex('2112a442') + TRANSACTION + body


class BindingTests(unittest.TestCase):
    def check_response(self, response):
        self.assertEqual(response[8:20], TRANSACTION)
        self.assertEqual(struct.unpack_from('!H', response, 2)[0], len(response) - 20)
        self.assertEqual(response[-8:-4], bytes.fromhex('80280004'))
        self.assertEqual(struct.unpack('!I', response[-4:])[0], zlib.crc32(response[:-8]) ^ 0x5354554E)

    def test_observed_source_and_transaction(self):
        response = stun.binding_response(request(), ('192.0.2.1', 32853))
        self.check_response(response)
        self.assertEqual(response[:2], bytes.fromhex('0101'))
        # RFC 5769's XOR-MAPPED-ADDRESS example for 192.0.2.1:32853.
        self.assertEqual(response[20:32], bytes.fromhex('002000080001a147e112a643'))

    def test_optional_attributes_and_valid_fingerprint(self):
        packet = request(bytes.fromhex('8022000374657300') + bytes.fromhex('8028000400000000'))
        packet = packet[:-4] + struct.pack('!I', zlib.crc32(packet[:-8]) ^ 0x5354554E)
        self.check_response(stun.binding_response(packet, ('198.51.100.3', 60001)))

    def test_unknown_required_attribute_returns_420(self):
        response = stun.binding_response(request(bytes.fromhex('12340000')), ('127.0.0.1', 12345))
        self.check_response(response)
        self.assertEqual(response[:2], bytes.fromhex('0111'))
        self.assertEqual(response[24:28], bytes.fromhex('00000414'))
        self.assertIn(bytes.fromhex('000a000212340000'), response)

    def test_malformed_and_non_binding_are_ignored(self):
        valid = request()
        packets = [b'', valid[:19], valid + b'\0', valid[:4] + bytes(4) + valid[8:],
                   b'\x01\x01' + valid[2:], b'\x00\x03' + valid[2:],
                   request(bytes.fromhex('8022000574657300')),
                   request(bytes.fromhex('8028000400000000')),
                   request(bytes.fromhex('80280000')),
                   request(bytes.fromhex('802800040000000080220000')),
                   request(b'\0' * 2048)]
        for packet in packets:
            with self.subTest(packet=packet[:24]):
                self.assertIsNone(stun.binding_response(packet, ('127.0.0.1', 12345)))

    def test_udp_listener_uses_client_socket(self):
        process = subprocess.Popen([sys.executable, str(SERVER), '--listen', '127.0.0.1', '--port', '0'],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            line = process.stdout.readline()
            self.assertIn('STUN Binding listening on 127.0.0.1:', line)
            port = int(line.rsplit(':', 1)[1])
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
                client.bind(('127.0.0.1', 0))
                client.settimeout(2)
                client.sendto(request(), ('127.0.0.1', port))
                response, source = client.recvfrom(1024)
                self.check_response(response)
                self.assertEqual(source, ('127.0.0.1', port))
                self.assertEqual(struct.unpack_from('!H', response, 26)[0] ^ 0x2112, client.getsockname()[1])
        finally:
            process.terminate()
            process.communicate(timeout=5)


if __name__ == '__main__':
    unittest.main()
