"""Client phase, heartbeat and room state over TCP."""

import re
import socket
import struct
import time
from contextlib import ExitStack

from client_admin import expect_ping, open_fake, send_pong
from lobby import command, frame, launch, recv_frame, wait_output


def test_clock_and_room_state():
    with ExitStack() as stack:
        client, peer = open_fake(stack, sync=False, ip="127.0.0.4")
        first_ping = expect_ping(peer)
        room = struct.pack("!II", 7, 101)
        alice = struct.pack("!I", 101) + b"\x05alice"
        bob = struct.pack("!I", 102) + b"\x03bob"
        peer.sendall(frame(7, 0, room + b"\x02" + alice + bob))
        wait_output(client, b"You are the host")

        clock_offset = 300_000
        server_now = time.monotonic_ns() // 1_000_000 + clock_offset
        deadline = server_now + 2200
        peer.sendall(frame(0x20, 0, b"\x02") +
                     frame(0x30, 0, struct.pack("!BHQ", 2, 90, deadline)))
        wait_output(client, b"Living players may use chat <text>")
        command(client, "status")
        wait_output(client, b"Time left: synchronizing")
        # An outstanding command can coexist with a clock reply and a push.
        command(client, "chat hello")
        assert recv_frame(peer) == (0x37, 3, 0, b"\x00hello")
        send_pong(peer, first_ping, server_now)
        peer.sendall(frame(0xFF, 3))
        wait_output(client, b"Chat sent")
        command(client, "status")
        status = wait_output(client, b"Players alive:")
        assert re.search(rb"Phase: Day discussion \| Time left: [23] seconds", status), status
        time.sleep(2.5)
        command(client, "status")
        status = wait_output(client, b"Players alive:")
        assert b"Phase: Day discussion | Time left: 0 seconds" in status, status

        peer.sendall(frame(7, 0, room + b"\x01" + alice))
        wait_output(client, b"You are the host")
        command(client, "status")
        wait_output(client, b"Players alive: alice\n")
        command(client, "leave")
        assert recv_frame(peer) == (0x06, 4, 0, b"")
        peer.sendall(frame(0xFF, 4))
        wait_output(client, b"Left room; returned to lobby")
        command(client, "status")
        wait_output(client, b"You are in the lobby")

        command(client, "list")
        assert recv_frame(peer) == (0x02, 5, 0, b"")
        peer.settimeout(7)
        second_ping = expect_ping(peer)
        assert second_ping[1] - first_ping[1] >= 4900
        send_pong(peer, second_ping, time.monotonic_ns() // 1_000_000 + clock_offset)
        peer.sendall(frame(0x03, 5, b"\x00\x00"))
        wait_output(client, b"Rooms: 0")
        peer.shutdown(socket.SHUT_RDWR)
        wait_output(client, b"Disconnected from server")
        assert client.wait(timeout=4) != 0
    print("PASS: client clock offset, zero without phase change, room state and EOF")


def test_silent_server():
    with ExitStack() as stack:
        client, peer = open_fake(stack, sync=False, ip="127.0.0.4")
        peer.settimeout(7)
        pings = [expect_ping(peer) for _ in range(3)]
        assert len({request_id for request_id, _ in pings}) == 3
        wait_output(client, b"Disconnected from server (heartbeat timed out)", timeout=8)
        assert client.wait(timeout=4) != 0
    print("PASS: an open connection with no PONG times out")


def test_five_clients():
    with ExitStack() as stack:
        address = "127.0.0.3"
        server = launch(stack, "./build/server", address)
        wait_output(server, b"Listening on ")
        names = ["alice", "bob", "carol", "dave", "eve"]
        clients = []
        for name in names:
            client = launch(stack, "./build/client", address, name)
            wait_output(client, b"> ")
            clients.append(client)
        host = clients[0]
        command(host, "create village 5")
        wait_output(host, b"You are the host")
        for player_id, client in enumerate(clients[1:], start=2):
            command(client, "join 1")
            wait_output(client, b"You are a member")
            wait_output(host, f"  {player_id} {names[player_id - 1]}\n".encode())

        command(host, "start")
        roles = {}
        clocks = []
        unavailable_clocks = 0
        for player_id, client in enumerate(clients, start=1):
            output = wait_output(client, b"Use act <player_id>")
            role = re.search(rb"Game started\. Your role is (\w+)", output).group(1)
            if role != b"Villager":
                roles[role] = player_id
            command(client, "status")
            output = wait_output(client, b"Players alive: alice bob carol dave eve\n")
            clock = re.search(rb"Time left: (\d+) seconds", output)
            if clock is None:
                assert b"Time left: unavailable" in output, output
                unavailable_clocks += 1
            else:
                clocks.append(int(clock.group(1)))
        assert unavailable_clocks in (0, len(clients))
        if clocks:
            assert 0 < min(clocks) <= max(clocks) <= 30 and max(clocks) - min(clocks) <= 1

        seer, wolf, guard = (roles[role] for role in (b"Seer", b"Werewolf", b"Guard"))
        command(clients[seer - 1], f"act {wolf}")
        wait_output(clients[seer - 1], b"is a werewolf")
        command(clients[wolf - 1], f"act {guard}")
        wait_output(clients[wolf - 1], b"Night action accepted")
        command(clients[guard - 1], f"act {guard}")
        for client in clients:
            output = wait_output(client, b"Living players may use chat <text>")
            assert b"Night result: nobody died" in output, output
        command(host, "chat hello village")
        for client in clients:
            wait_output(client, b"[Village] alice: hello village")
        for client in clients:
            wait_output(client, b"Living players may use vote <player_id|0>", timeout=98)

        for player_id, client in enumerate(clients, start=1):
            command(client, f"vote {0 if player_id == wolf else wolf}")
            wait_output(client, b"Vote accepted")
        command(host, "status")
        wait_output(host, b"Phase: Day vote | Time left:")
        for client in clients:
            output = wait_output(client, b"Game over: village wins", timeout=38)
            assert f"Day result: {names[wolf - 1]} was executed".encode() in output, output

        command(host, "start")
        for client in clients:
            wait_output(client, b"Use act <player_id>")
        server.terminate()
        for client in clients:
            wait_output(client, b"Disconnected from server")
            assert client.wait(timeout=4) != 0
    clock_status = "clock unavailable on all clients" if unavailable_clocks else "clients agree on the clock"
    print(f"PASS: five clients finish a game, restart and report server shutdown ({clock_status})")


if __name__ == "__main__":
    test_clock_and_room_state()
    test_silent_server()
    test_five_clients()
