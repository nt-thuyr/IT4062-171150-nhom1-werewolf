"""Exercise the real ncurses client through a pseudo-terminal (no UI mocks)."""

import fcntl
import os
import pty
import re
import selectors
import signal
import socket
import struct
import subprocess
import termios
import time
from contextlib import ExitStack

from client_admin import expect_ping, send_pong
from lobby import frame, recv_frame, stop


def resize(fd, rows, columns):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, columns, 0, 0))


def wait_text(fd, marker):
    output = bytearray()
    deadline = time.monotonic() + 4
    with selectors.DefaultSelector() as selector:
        selector.register(fd, selectors.EVENT_READ)
        while marker not in re.sub(rb"\x1b\[[0-?]*[ -/]*[@-~]", b"", output):
            remaining = deadline - time.monotonic()
            assert remaining > 0 and selector.select(remaining), (marker, bytes(output)[-2000:])
            output.extend(os.read(fd, 8192))
    return bytes(output)


def test_terminal_commands_and_private_events():
    with ExitStack() as stack:
        listener = stack.enter_context(socket.create_server(("127.0.0.6", 5555)))
        listener.settimeout(4)
        master, slave = pty.openpty()
        stack.callback(os.close, master)
        stack.callback(os.close, slave)
        resize(slave, 30, 120)
        client = stack.enter_context(subprocess.Popen(
            ["./build/client", "127.0.0.6", "alice"], stdin=slave, stdout=slave,
            stderr=slave, env={**os.environ, "TERM": "xterm", "LC_ALL": "C.UTF-8"}))
        stack.callback(stop, client)
        peer, _ = listener.accept()
        stack.enter_context(peer)
        peer.settimeout(4)
        assert recv_frame(peer) == (1, 1, 0, b"alice")
        peer.sendall(frame(0xFF, 1))
        send_pong(peer, expect_ping(peer))
        wait_text(master, b"WEREWOLF")
        os.write(master, b"help\n")
        wait_text(master, b"Room settings:")

        room = struct.pack("!IIB", 7, 1, 2)
        room += struct.pack("!I", 1) + b"\x05alice"
        room += struct.pack("!I", 2) + b"\x03bob"
        deadline = time.monotonic_ns() // 1_000_000 + 30000
        peer.sendall(frame(7, 0, room) + frame(0x20, 0, b"\x01") +
                     frame(0x22, 0, struct.pack("!BI", 1, 1)) +
                     frame(0x30, 0, struct.pack("!BHQ", 1, 30, deadline)))
        wait_text(master, b"Phase changed to Night")
        # Edit a multibyte character before sending: the request must contain no residue.
        os.write(master, "chat wolfé".encode() + b"\x7f\n")
        kind, request_id, status, body = recv_frame(peer)
        assert (kind, status, body) == (0x37, 0, b"\x01wolf")
        peer.sendall(frame(0xFF, request_id) + frame(0x39, 0, b"\x01" + struct.pack("!I", 1) + b"wolf"))
        wait_text(master, b"alice: wolf")

        peer.sendall(frame(0x34, 0, struct.pack("!I", 1)) +
                     frame(0x21, 0, b"\x02" + struct.pack("!IBIB", 1, 1, 2, 2)) +
                     frame(0x30, 0, struct.pack("!BHQ", 2, 30, deadline)))
        wait_text(master, b"Role reveal: bob")
        os.write(master, b"chat ghost\n")
        kind, request_id, status, body = recv_frame(peer)
        assert (kind, status, body) == (0x37, 0, b"\x02ghost")
        peer.sendall(frame(0xFF, request_id) + frame(0x39, 0, b"\x02" + struct.pack("!I", 1) + b"ghost"))
        wait_text(master, b"[Dead] alice: ghost")
        os.write(master, b"vote 2\n")
        wait_text(master, b"Dead players can only observe")
        resize(slave, 12, 50)
        client.send_signal(signal.SIGWINCH)
        wait_text(master, b"Terminal too small")
        resize(slave, 30, 120)
        client.send_signal(signal.SIGWINCH)
        wait_text(master, b"WEREWOLF")
        peer.sendall(frame(0x38, 0, b"\x02"))
        wait_text(master, b"werewolves win")
        os.write(master, b"\x04")
        assert client.wait(timeout=4) == 0
    print("PASS: TUI input editing, wolf/dead chat, reveal, dead vote rejection, resize and exit")


if __name__ == "__main__":
    test_terminal_commands_and_private_events()
