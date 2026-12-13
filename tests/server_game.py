import os
import signal
import socket
import struct
import time
from collections import Counter
from contextlib import ExitStack

from lobby import ADDRESS, expect_room_members, frame, launch, login_peer, ping, recv_frame, wait_output


def request(peer, kind, request_id, body=b"", status=0):
    peer.sendall(frame(kind, request_id, body))
    response = recv_frame(peer)
    assert response == (0xFF, request_id, status, b""), response


def expect_reveal(peer, ids, roles, connected):
    body = bytes([len(connected)]) + b"".join(
        struct.pack("!IB", ids[i], roles[i]) for i in connected)
    assert recv_frame(peer) == (0x21, 0, 0, body)


def maintain_connections(peers, phase_deadline):
    # Ngừng PING trước khi chuyển pha để tránh nhận thông báo pha thay cho PONG.
    while phase_deadline - time.monotonic_ns() // 1_000_000 > 8000:
        time.sleep(5)
        for peer in peers:
            ping(peer)


def open_five_player_match(stack, prefix, address=ADDRESS):
    names = [prefix + str(i).encode() for i in range(5)]
    peers = [login_peer(stack, name, address) for name in names]
    host = peers[0]
    request(host, 0x04, 2, bytes([len(prefix)]) + prefix + b"\x05")
    room_id, _ = expect_room_members(host, names[:1])
    for joined, peer in enumerate(peers[1:], start=2):
        request(peer, 0x05, 2, struct.pack("!I", room_id))
        for member in peers[:joined]:
            _, players = expect_room_members(member, names[:joined])
    request(host, 0x14, 3)
    roles = []
    for peer in peers:
        kind, request_id, status, body = recv_frame(peer)
        assert (kind, request_id, status) == (0x20, 0, 0)
        roles.append(body[0])
        if body[0] == 1:
            assert recv_frame(peer)[0] == 0x22
        kind, request_id, status, body = recv_frame(peer)
        assert (kind, request_id, status) == (0x30, 0, 0)
        assert struct.unpack("!BHQ", body)[:2] == (1, 30)
    return room_id, names, peers, [players[name] for name in names], roles


def disconnect_together(server, *peers, last_frames=()):
    server.send_signal(signal.SIGSTOP)
    try:
        _, status = os.waitpid(server.pid, os.WUNTRACED)
        assert os.WIFSTOPPED(status)
        for peer, data in zip(peers, last_frames):
            peer.sendall(data)
        for peer in peers:
            peer.shutdown(socket.SHUT_WR)
    finally:
        server.send_signal(signal.SIGCONT)


def test_winner_on_simultaneous_disconnects():
    ping = frame(0xF0, 4, struct.pack("!QQ", 123, 0))
    for tails in ((), (ping[:1],), (ping,), (ping, frame(0x06, 5))):
        with ExitStack() as stack:
            server = launch(stack, "./build/server")
            wait_output(server, b"Listening on ")
            _, names, peers, _, roles = open_five_player_match(stack, b"end")
            wolf = peers[roles.index(1)]
            villager, a, b, survivor = [p for p in peers if p != wolf]
            disconnect_together(server, a, b)
            remaining = [name for name, p in zip(names, peers) if p not in (a, b)]
            for peer in (wolf, villager, survivor):
                expect_room_members(peer, remaining)

            # Còn một Sói và hai người phe Dân. Nếu chỉ gỡ Dân trước, Sói sẽ thắng nhầm.
            disconnect_together(server, wolf, villager, last_frames=tails)
            expect_room_members(survivor, [names[peers.index(survivor)]])
            assert recv_frame(survivor) == (0x38, 0, 0, b"\x01")
            if tails and tails[0] == ping:
                kind, request_id, status, body = recv_frame(wolf)
                assert (kind, request_id, status) == (0xF1, 4, 0)
                assert body[:8] == struct.pack("!Q", 123)
    print("PASS: final PING or incomplete header does not change the winner")


def test_room_update_precedes_game_over_on_multiple_disconnects():
    with ExitStack() as stack:
        server = launch(stack, "./build/server")
        wait_output(server, b"Listening on ")
        _, _, other_peers, other_ids, other_roles = open_five_player_match(stack, b"other")
        for attempt in range(24):
            with ExitStack() as room_stack:
                prefix = f"end{attempt}-".encode()
                room_id, names, peers, _, roles = open_five_player_match(room_stack, prefix)
                wolf = roles.index(1)
                if wolf == len(peers) - 1:
                    continue
                second = wolf + 1
                disconnect_together(server, peers[wolf], peers[second])
                survivors = [i for i in range(len(peers)) if i not in (wolf, second)]
                remaining_names = [names[i] for i in survivors]
                for i in survivors:
                    assert expect_room_members(peers[i], remaining_names)[0] == room_id
                    assert recv_frame(peers[i]) == (0x38, 0, 0, b"\x01")
                    assert expect_room_members(peers[i], remaining_names)[0] == room_id
                request(peers[survivors[0]], 0x14, 10, status=0x0A)
                seer = other_roles.index(3)
                wolf_id = other_ids[other_roles.index(1)]
                request(other_peers[seer], 0x31, 10, struct.pack("!I", wolf_id))
                assert recv_frame(other_peers[seer]) == (0x32, 0, 0, struct.pack("!IB", wolf_id, 1))
                break
        else:
            raise AssertionError("Expected a wolf in an earlier connection slot")
    print("PASS: room update precedes GAME_OVER on simultaneous EOF; other room still plays")


def test_night_excludes_target_disconnected_in_same_poll():
    with ExitStack() as stack:
        server = launch(stack, "./build/server")
        wait_output(server, b"Listening on ")
        for attempt in range(24):
            with ExitStack() as room_stack:
                prefix = f"night{attempt}-".encode()
                room_id, names, peers, ids, roles = open_five_player_match(room_stack, prefix)
                wolf, seer, guard = [roles.index(role) for role in (1, 3, 4)]
                villagers = [i for i, role in enumerate(roles) if role == 2]
                target = max(villagers)
                if target < guard:
                    continue
                replacement = min(villagers)
                request(peers[wolf], 0x31, 10, struct.pack("!I", ids[target]))
                request(peers[seer], 0x31, 10, struct.pack("!I", ids[wolf]))
                assert recv_frame(peers[seer]) == (0x32, 0, 0, struct.pack("!IB", ids[wolf], 1))
                disconnect_together(server, peers[guard], peers[target])
                survivors = [i for i in range(len(peers)) if i not in (guard, target)]
                remaining_names = [names[i] for i in survivors]
                for i in survivors:
                    assert expect_room_members(peers[i], remaining_names)[0] == room_id
                request(peers[wolf], 0x31, 11, struct.pack("!I", ids[target]), status=0x04)
                request(peers[wolf], 0x31, 12, struct.pack("!I", ids[replacement]))
                for i in survivors:
                    assert recv_frame(peers[i]) == (0x34, 0, 0, struct.pack("!I", ids[replacement]))
                    if i == replacement:
                        expect_reveal(peers[i], ids, roles, survivors)
                    assert recv_frame(peers[i]) == (0x38, 0, 0, b"\x02")
                    expect_room_members(peers[i], remaining_names)
                break
        else:
            raise AssertionError("Expected the guard before a villager in connection order")
    print("PASS: NIGHT waits for the wolf to replace a target disconnected in the same poll")


def test_play_and_restart():
    with ExitStack() as stack:
        server = launch(stack, "./build/server")
        wait_output(server, b"Listening on ")
        names = [b"alice", b"bob", b"carol", b"dave", b"eve"]
        host, *others = peers = [login_peer(stack, name) for name in names]
        guest = login_peer(stack, b"guest")
        request(guest, 0x14, 2, status=0x02)
        request(host, 0x04, 2, b"\x07village\x06")
        room_id, players = expect_room_members(host, names[:1])
        room_body = struct.pack("!I", room_id)

        for count, peer in enumerate(others, start=2):
            if count == 5:
                request(others[0], 0x14, 3, status=0x02)
                request(host, 0x14, 3, status=0x0A)
            request(peer, 0x05, 2, room_body)
            for member in peers[:count]:
                _, players = expect_room_members(member, names[:count])

        request(host, 0x14, 4, b"\x00", status=0x08)
        request(host, 0x14, 5)
        roles = []
        wolves = []
        deadlines = set()
        for peer in peers:
            header = recv_frame(peer)
            assert header[:3] == (0x20, 0, 0) and len(header[3]) == 1, header
            role = header[3][0]
            roles.append(role)
            if role == 1:
                wolves.append(recv_frame(peer))
            kind, request_id, status, body = recv_frame(peer)
            assert (kind, request_id, status) == (0x30, 0, 0)
            phase, duration, deadline = struct.unpack("!BHQ", body)
            assert (phase, duration) == (1, 30)
            deadlines.add(deadline)

        assert Counter(roles) == {1: 1, 2: 2, 3: 1, 4: 1}, roles
        assert len(deadlines) == 1
        assert 0 < min(deadlines) - time.monotonic_ns() // 1_000_000 <= 30_000
        wolf_index = roles.index(1)
        wolf_id = players[names[wolf_index]]
        assert wolves == [(0x22, 0, 0, struct.pack("!BI", 1, wolf_id))]
        request(host, 0x14, 6, status=0x07)
        request(guest, 0x05, 3, room_body, status=0x07)
        request(host, 0x10, 7, b"\x05guest", status=0x07)
        request(host, 0x12, 8, struct.pack("!I", players[names[1]]), status=0x07)

        seer = peers[roles.index(3)]
        guard_index = roles.index(4)
        guard_id = players[names[guard_index]]
        request(seer, 0x31, 10, struct.pack("!I", wolf_id))
        assert recv_frame(seer) == (0x32, 0, 0, struct.pack("!IB", wolf_id, 1))
        request(peers[wolf_index], 0x31, 10, struct.pack("!I", guard_id))
        request(peers[guard_index], 0x31, 10, struct.pack("!I", guard_id))
        for peer in peers:
            assert recv_frame(peer) == (0x34, 0, 0, b"\x00" * 4)
            kind, request_id, status, body = recv_frame(peer)
            assert (kind, request_id, status) == (0x30, 0, 0)
            phase, duration, discussion_deadline = struct.unpack("!BHQ", body)
            assert (phase, duration) == (2, 90)

        request(host, 0x37, 11, b"\x00hello")
        chat = b"\x00" + struct.pack("!I", players[names[0]]) + b"hello"
        for peer in peers:
            assert recv_frame(peer) == (0x39, 0, 0, chat)
            peer.settimeout(98)
        maintain_connections(peers + [guest], discussion_deadline)
        for peer in peers:
            kind, request_id, status, body = recv_frame(peer)
            assert (kind, request_id, status) == (0x30, 0, 0)
            phase, duration, vote_deadline = struct.unpack("!BHQ", body)
            assert (phase, duration) == (3, 30)
            peer.settimeout(38)

        leaver = next(i for i in range(1, len(peers)) if i != wolf_index)
        supporter = next(i for i in range(len(peers)) if i not in (wolf_index, leaver))
        decoy = players[names[supporter]]
        for i, peer in enumerate(peers):
            target_id = 0
            if i in (leaver, supporter):
                target_id = wolf_id
            elif i == wolf_index:
                target_id = decoy
            request(peer, 0x35, 12, struct.pack("!I", target_id))

        maintain_connections(peers + [guest], vote_deadline)
        # Lệnh rời được gửi trước hạn nhưng server chỉ xử lý sau khi hết giờ bỏ phiếu.
        server.send_signal(signal.SIGSTOP)
        try:
            _, status = os.waitpid(server.pid, os.WUNTRACED)
            assert os.WIFSTOPPED(status)
            remaining = vote_deadline - time.monotonic_ns() // 1_000_000
            assert remaining > 0
            peers[leaver].sendall(frame(0x06, 13))
            time.sleep((remaining + 10) / 1000)
        finally:
            server.send_signal(signal.SIGCONT)

        for peer in peers:
            assert recv_frame(peer) == (0x36, 0, 0, struct.pack("!I", wolf_id))
            if peer is peers[wolf_index]:
                expect_reveal(peer, [players[name] for name in names], roles, range(5))
            assert recv_frame(peer) == (0x38, 0, 0, b"\x01")
            expect_room_members(peer, names)
        assert recv_frame(peers[leaver]) == (0xFF, 13, 0, b"")
        remaining_names = names[:leaver] + names[leaver + 1:]
        remaining_peers = peers[:leaver] + peers[leaver + 1:]
        for peer in remaining_peers:
            expect_room_members(peer, remaining_names)
        request(guest, 0x05, 4, room_body)
        for peer in remaining_peers + [guest]:
            expect_room_members(peer, remaining_names + [b"guest"])
        request(host, 0x14, 14)
        assert recv_frame(host)[:3] == (0x20, 0, 0)
    print("PASS: complete match and restart; LEAVE processed after the deadline cannot change the vote")


def test_idle_night():
    with ExitStack() as stack:
        server = launch(stack, "./build/server")
        wait_output(server, b"Listening on ")
        names = [b"alice", b"bob", b"carol", b"dave", b"eve"]
        peers = [login_peer(stack, name) for name in names]
        host = peers[0]
        request(host, 0x04, 2, b"\x07village\x05")
        room_id, _ = expect_room_members(host, names[:1])
        for count, peer in enumerate(peers[1:], start=2):
            request(peer, 0x05, 2, struct.pack("!I", room_id))
            for member in peers[:count]:
                expect_room_members(member, names[:count])
        request(host, 0x14, 3)
        roles = []
        for peer in peers:
            role = recv_frame(peer)[3][0]
            roles.append(role)
            if role == 1:
                assert recv_frame(peer)[0] == 0x22
            kind, request_id, status, body = recv_frame(peer)
            assert (kind, request_id, status) == (0x30, 0, 0)
            phase, duration, night_deadline = struct.unpack("!BHQ", body)
            assert (phase, duration) == (1, 30)
            peer.settimeout(38)

        maintain_connections(peers, night_deadline)
        for peer in peers:
            assert recv_frame(peer) == (0x34, 0, 0, b"\x00" * 4)
            kind, request_id, status, body = recv_frame(peer)
            assert (kind, request_id, status) == (0x30, 0, 0)
            assert struct.unpack("!BHQ", body)[:2] == (2, 90)

        leaver_index = next(i for i in range(1, len(peers)) if roles[i] != 1)
        leaver = peers.pop(leaver_index)
        names.pop(leaver_index)
        request(leaver, 0x06, 3)
        for peer in peers:
            expect_room_members(peer, names)
        leaver.sendall(frame(0x02, 4))
        kind, request_id, status, _ = recv_frame(leaver)
        assert (kind, request_id, status) == (0x03, 4, 0)
        leaver.shutdown(socket.SHUT_WR)
        assert leaver.recv(1) == b""

        host.close()
        for peer in peers[1:]:
            expect_room_members(peer, names[1:])
    print("PASS: idle night deadline, voluntary leave and lobby host transfer on EOF")


def test_start_after_disconnect(address="127.0.0.1", tail=b""):
    with ExitStack() as stack:
        server = launch(stack, "./build/server", address)
        wait_output(server, b"Listening on ")
        names = [b"alice", b"bob", b"carol", b"dave", b"eve"]
        peers = [login_peer(stack, name) for name in names]
        host = peers[0]
        request(host, 0x04, 2, b"\x07village\x05")
        room_id, _ = expect_room_members(host, names[:1])
        for count, peer in enumerate(peers[1:], start=2):
            request(peer, 0x05, 2, struct.pack("!I", room_id))
            for member in peers[:count]:
                expect_room_members(member, names[:count])

        server.send_signal(signal.SIGSTOP)
        try:
            _, status = os.waitpid(server.pid, os.WUNTRACED)
            assert os.WIFSTOPPED(status)
            host.sendall(frame(0x14, 3))
            if tail:
                peers[-1].sendall(tail)
            peers[-1].shutdown(socket.SHUT_WR)
        finally:
            server.send_signal(signal.SIGCONT)

        expect_room_members(host, names[:-1])
        assert recv_frame(host) == (0xFF, 3, 0x0A, b"")
        if tail == frame(0xF0, 4, struct.pack("!QQ", 123, 0)):
            kind, request_id, status, body = recv_frame(peers[-1])
            assert (kind, request_id, status) == (0xF1, 4, 0)
            assert body[:8] == struct.pack("!Q", 123)
        assert peers[-1].recv(1) == b""
    print("PASS: START excludes a departing member, final bytes:", len(tail))


if __name__ == "__main__":
    test_winner_on_simultaneous_disconnects()
    test_room_update_precedes_game_over_on_multiple_disconnects()
    test_night_excludes_target_disconnected_in_same_poll()
    test_start_after_disconnect()
    test_start_after_disconnect(tail=b"\xf0")
    test_start_after_disconnect(tail=frame(0xF0, 4, struct.pack("!QQ", 123, 0)))
    test_play_and_restart()
    test_idle_night()
