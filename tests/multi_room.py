"""Chạy từ thư mục dự án: python3 tests/multi_room.py --rooms 4"""

import argparse
import struct
import time
from contextlib import ExitStack

from lobby import frame, launch, recv_frame, wait_output
from server_game import expect_reveal, open_five_player_match, request


def test_multi_room(room_count=2):
    with ExitStack() as stack:
        # Dùng địa chỉ riêng để có thể chạy song song với server demo.
        address = ("127.0.0.3", 5555)
        server = launch(stack, "./build/server", address[0], "--debug")
        wait_output(server, b"Listening on ")

        # Mỗi phòng có 5 người. Khi hàm trả về, cả 5 đã nhận vai và vào đêm.
        rooms = {}
        for number in range(room_count):
            name = f"room{number}-".encode()
            room_id, _, players, _, _ = open_five_player_match(stack, name, address)
            rooms[room_id] = players

        # Gửi hết lệnh trước khi chờ phản hồi để các phòng cùng có việc cần xử lý.
        started = time.perf_counter()
        for players in rooms.values():
            host = players[0]
            host.sendall(frame(0x16, 4))  # MSG_DEBUG_SKIP_REQ, request_id = 4

        for room_id, players in rooms.items():
            for index, player in enumerate(players):
                context = f"Phòng {room_id}, người chơi {index + 1}"
                try:
                    if index == 0:
                        assert recv_frame(player) == (0xFF, 4, 0, b""), f"{context}: skip thất bại"

                    # Chưa ai hành động nên kết quả đêm có ID người chết bằng 0.
                    assert recv_frame(player) == (0x34, 0, 0, bytes(4)), f"{context}: sai kết quả đêm"
                    kind, request_id, status, body = recv_frame(player)
                    assert (kind, request_id, status) == (0x30, 0, 0), f"{context}: thiếu thông báo đổi pha"
                    phase, _, _ = struct.unpack("!BHQ", body)
                    assert phase == 2, f"{context}: chưa vào pha thảo luận"
                except (OSError, EOFError) as error:
                    raise AssertionError(f"{context}: lỗi nhận dữ liệu: {error}") from error

        elapsed_ms = (time.perf_counter() - started) * 1000
        print(f"PASS: {room_count} phòng, {room_count * 5} người chơi đều nhận đúng kết quả đêm.")
        print(f"Từ lúc gửi skip đến khi đọc đủ thông báo chuyển pha: {elapsed_ms:.1f} ms")


def test_room_isolation():
    with ExitStack() as stack:
        address = ("127.0.0.3", 5555)
        server = launch(stack, "./build/server", address[0], "--debug")
        wait_output(server, b"Listening on ")
        _, _, players_a, ids_a, roles_a = open_five_player_match(stack, b"A-", address)
        _, _, players_b, ids_b, roles_b = open_five_player_match(stack, b"B-", address)

        # Sói cắn một Dân làng. Bảo vệ chưa chọn ai khi chủ phòng A chốt đêm.
        wolf_a = players_a[roles_a.index(1)]
        victim = roles_a.index(2)
        victim_body = struct.pack("!I", ids_a[victim])
        request(wolf_a, 0x31, 4, victim_body)
        request(players_a[0], 0x16, 5)
        for index, player in enumerate(players_a):
            assert recv_frame(player) == (0x34, 0, 0, victim_body), "A: sai ID người chết"
            if index == victim:
                expect_reveal(player, ids_a, roles_a, range(len(players_a)))
            kind, request_id, status, body = recv_frame(player)
            assert (kind, request_id, status) == (0x30, 0, 0), "A: thiếu thông báo đổi pha"
            phase, _, _ = struct.unpack("!BHQ", body)
            assert phase == 2, "A: chưa vào pha thảo luận"

        # Ở phòng B, Tiên tri vẫn phải soi được Sói sau khi A đã sang ngày.
        seer = players_b[roles_b.index(3)]
        wolf_id = ids_b[roles_b.index(1)]
        request(seer, 0x31, 4, struct.pack("!I", wolf_id))
        expected = struct.pack("!IB", wolf_id, 1)
        assert recv_frame(seer) == (0x32, 0, 0, expected), "B: sai kết quả soi Sói"
        print(f"PASS: Sói A cắn chết Dân làng #{ids_a[victim]}, A sang ngày, Tiên tri B vẫn soi đúng Sói.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rooms", type=int, default=2, help="Số phòng, mỗi phòng 5 người")
    args = parser.parse_args()
    if not 2 <= args.rooms <= 12:
        parser.error("Chọn từ 2 đến 12 phòng (server hỗ trợ 64 kết nối).")
    test_multi_room(args.rooms)
    test_room_isolation()
