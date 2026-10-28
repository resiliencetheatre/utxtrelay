#!/usr/bin/env python3
"""Real relay/connector integration; only loopback and temporary Unix sockets."""
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
BIN = Path(os.environ.get('UTXTRELAY_TEST_BIN_DIR', ROOT))

class UI:
    def __init__(self, path, epoch=0, event=0):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.sock.settimeout(4)
        self.sock.connect(str(path))
        self.request = 0
        self.events = []
        self.sock.sendall(f'UX1 0 {epoch} {event} RESUME\n'.encode())

    def send(self, kind, body=''):
        self.request += 1
        self.sock.sendall(f'UX1 {self.request} 0 0 {kind}\n{body}'.encode())
        return self.request

    def until(self, kind, request=None, contains=''):
        end = time.monotonic() + 5
        while time.monotonic() < end:
            data = self.sock.recv(2048).decode()
            assert data, 'unexpected disconnect'
            header, body = data.split('\n', 1)
            magic, req, epoch, event, typ = header.split()
            assert magic == 'UX1'
            record = (typ, int(req), int(epoch), int(event), body)
            self.events.append(record)
            if typ == kind and (request is None or int(req) == request) and contains in body:
                return record
        raise AssertionError(f'missing {kind}: {self.events}')

    def command(self, kind, body='', result='OK'):
        req = self.send(kind, body)
        return self.until(result, req)

    def close(self):
        self.sock.close()

class ConnectorTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='utxtrelay-test-')
        self.addCleanup(self.tmp.cleanup)
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.bind(('127.0.0.1', 0))
        self.port = str(probe.getsockname()[1]); probe.close()
        self.processes = []
        self.uis = []
        self.addCleanup(self.cleanup)
        self.start('utxtrelay-server', '-l', '127.0.0.1', '-p', self.port)
        time.sleep(.04)
        self.a, self.aproc = self.connector('alice')
        self.b, self.bproc = self.connector('bob')

    def cleanup(self):
        for ui in self.uis: ui.close()
        for p in reversed(self.processes):
            if p.poll() is None: p.terminate()
            try: p.wait(timeout=5)
            except subprocess.TimeoutExpired: p.kill(); p.wait()
            if p.returncode not in (0, -15):
                raise AssertionError(f'process failed: {p.args}: {p.returncode}')

    def start(self, binary, *args):
        p = subprocess.Popen([str(BIN / binary), *args], stdout=subprocess.DEVNULL)
        self.processes.append(p)
        return p

    def connector(self, name):
        path = Path(self.tmp.name) / (name + '.sock')
        p = self.start('utxtrelay-console-client', '-s', '127.0.0.1', '-p', self.port,
                       '-n', name, '-r', 'test', '--socket', str(path))
        for _ in range(200):
            if path.exists(): break
            self.assertIsNone(p.poll())
            time.sleep(.01)
        ui = UI(path); self.uis.append(ui)
        ui.until('STATE', contains='relay responding')
        return ui, p

    def reconnect(self, name, epoch=0, event=0):
        time.sleep(.15)
        ui = UI(Path(self.tmp.name) / (name + '.sock'), epoch, event)
        self.uis.append(ui)
        return ui

    def test_room_direct_encryption_and_limits(self):
        self.a.command('SEND', 'Hello äöå')
        self.b.until('CHAT', contains='alice: Hello äöå')
        self.a.command('DIRECT', 'bob\nprivate route')
        self.b.until('CHAT', contains='direct] alice: private route')
        self.a.command('SEND', 'ä' * 451, 'ERROR')
        self.a.command('SECRET', 'correct horse battery staple')
        self.b.command('SECRET', 'correct horse battery staple')
        self.a.command('SEND', 'encrypted äöå')
        self.b.until('CHAT', contains='[encrypted] alice: encrypted äöå')
        self.a.command('SEND', 'a' * 900, 'ERROR')
        self.b.command('SECRET', 'wrong secret')
        self.a.command('SEND', 'cannot read this')
        self.b.until('CHAT', contains='unable to decrypt')
        self.a.command('SECRET', '')
        self.a.command('SEND', 'a' * 900)
        self.b.until('CHAT', contains='[clear] alice: ' + 'a' * 900)
        self.a.command('DIRECT', 'missing\nhello')
        self.a.until('NOTICE', contains='target not found')

    def test_reconnect_never_replays_messages(self):
        self.a.command('SEND', 'first')
        first = self.b.until('CHAT', contains='first')
        self.b.close()
        time.sleep(.15)
        for i in range(105): self.a.command('SEND', f'backlog {i}')
        self.b = self.reconnect('bob', first[2], first[3])
        self.b.until('STATE')
        self.a.command('SEND', 'live after reconnect')
        self.b.until('CHAT', contains='live after reconnect')
        chats = [e for e in self.b.events if e[0] == 'CHAT']
        self.assertEqual(len(chats), 1)
        self.assertFalse(any(e[0] == 'GAP' for e in self.b.events))
        self.b.close()
        self.b = self.reconnect('bob')
        self.b.until('STATE')
        self.a.command('SEND', 'fresh UI live message')
        self.b.until('CHAT', contains='fresh UI live message')
        self.assertEqual(len([e for e in self.b.events if e[0] == 'CHAT']), 1)

    def test_malformed_disconnect_and_restart(self):
        self.a.sock.sendall(b'UX1 invalid\n')
        # Drain any state queued before the malformed request.
        while self.a.sock.recv(2048): pass
        self.a.close()
        self.a = self.reconnect('alice')
        self.a.until('STATE')
        self.a.sock.sendall(b'x' * 3000)
        while self.a.sock.recv(2048): pass
        self.aproc.terminate(); self.aproc.wait(timeout=5)
        self.a.close()
        self.a, self.aproc = self.connector('alice')
        self.a.command('SEND', 'after restart')
        self.b.until('CHAT', contains='after restart')

    def test_offline_and_secret_not_in_history(self):
        self.a.command('SECRET', 'do not show me')
        self.a.close()
        self.a = self.reconnect('alice')
        self.a.until('STATE')
        self.assertFalse(any('do not show me' in e[4] for e in self.a.events))
        self.processes[0].terminate(); self.processes[0].wait(timeout=5)
        # An explicit query makes the connected UDP socket observe ICMP refusal.
        self.a.command('WHO')
        time.sleep(.2)
        self.a.command('SEND', 'offline message', 'ERROR')

if __name__ == '__main__': unittest.main()
