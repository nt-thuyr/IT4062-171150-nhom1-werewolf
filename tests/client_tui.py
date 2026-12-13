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

        def service_heartbeat():
            with selectors.DefaultSelector() as selector:
                selector.register(peer, selectors.EVENT_READ)
                while selector.select(0):
                    send_pong(peer, expect_ping(peer))

        def receive_request():
            packet = recv_frame(peer)
            while packet[0] == 0xF0:
                _, ping_id, status, body = packet
                sent_ms, server_ms = struct.unpack("!QQ", body)
                assert status == 0 and server_ms == 0
                send_pong(peer, (ping_id, sent_ms))
                packet = recv_frame(peer)
            return packet

        def snapshot():
            service_heartbeat()
            # A small/normal resize forces a complete repaint, rather than ncurses deltas.
            resize(slave, 12, 50)
            client.send_signal(signal.SIGWINCH)
            os.write(master, b"\x00")  # Wake get_wch even when the game clock is idle.
            wait_text(master, b"Terminal too small")
            resize(slave, 30, 120)
            client.send_signal(signal.SIGWINCH)
            os.write(master, b"\x00")
            output = wait_text(master, b"COMMAND")
            output.decode("utf-8", errors="strict")
            service_heartbeat()
            return output

        def village(text):
            return frame(0x39, 0, b"\x00" + struct.pack("!I", 2) + text.encode())

        peer.sendall(b"".join(village(f"HISTORY{i:03d}") for i in range(30)))
        wait_text(master, b"HISTORY029")
        # Application-mode arrows; a request after the keys synchronizes processing.
        os.write(master, b"\x1bOA" * 5 + b"chat sync\n")
        kind, pending_id, status, body = receive_request()
        assert (kind, status, body) == (0x37, 0, b"\x02sync")
        peer.sendall(frame(0xFF, pending_id))
        output = snapshot()
        assert b"HISTORY015" in output and b"HISTORY024" in output, output
        assert b"HISTORY029" not in output, output
        peer.sendall(village("NEW-WHILE-SCROLLED"))
        time.sleep(0.05)
        output = snapshot()
        assert b"HISTORY015" in output and b"HISTORY024" in output, output
        assert b"NEW-WHILE-SCROLLED" not in output, output
        os.write(master, b"\x1bOB")
        time.sleep(0.05)
        output = snapshot()
        assert b"HISTORY016" in output and b"HISTORY025" in output, output
        os.write(master, b"\x1bOF")  # End returns to the newest logs.
        time.sleep(0.05)
        assert b"NEW-WHILE-SCROLLED" in snapshot()
        # 5 columns for "bob: ", then 100 ASCII columns: the accent must fit whole.
        peer.sendall(village("x" * 100 + "ệZ"))
        time.sleep(0.05)
        output = snapshot()
        assert "ệ".encode() in output and "ệZ".encode() not in output, output
        os.write(master, "chat Tiếng Việt界".encode() + b"\x7f\n")
        kind, request_id, status, body = receive_request()
        assert (kind, status, body) == (0x37, 0, b"\x02" + "Tiếng Việt".encode())
        peer.sendall(frame(0xFF, request_id))
        wait_text(master, b"Chat sent")

        peer.sendall(b"".join(village(f"CAP{i:03d}") for i in range(140)))
        wait_text(master, b"CAP139")
        os.write(master, b"\x1bOA" * 200)
        time.sleep(0.05)
        output = snapshot()
        assert b"CAP012" in output and b"CAP021" in output, output
        assert b"CAP011" not in output, output
        os.write(master, b"\x1bOF")
        time.sleep(0.05)
        assert b"CAP139" in snapshot()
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
        room = struct.pack("!IIB", 7, 1, 12)
        for player_id in range(1, 13):
            name = "alice" if player_id == 1 else f"p{player_id:02d}"
            encoded = name.encode()
            room += struct.pack("!IB", player_id, len(encoded)) + encoded
        deadline = time.monotonic_ns() // 1_000_000 + 30000
        peer.sendall(frame(7, 0, room) + frame(0x20, 0, b"\x02") +
                     frame(0x30, 0, struct.pack("!BHQ", 1, 30, deadline)))
        wait_text(master, b"Phase changed to Night")
        os.write(master, b"\x1b[6~")
        time.sleep(0.05)
        output = snapshot()
        assert b"9-12 of 12" in output and b"p12" in output, output
        os.write(master, b"\x1b[5~")
        time.sleep(0.05)
        assert b"1-8 of 12" in snapshot()
        os.write(master, b"\x04")
        assert client.wait(timeout=4) == 0
    print("PASS: TUI chat/reveal, log scrolling/overflow, UTF-8 clipping/editing, resize and exit")


if __name__ == "__main__":
    test_terminal_commands_and_private_events()
