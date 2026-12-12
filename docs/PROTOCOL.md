# Giao thức client–server

## Frame TCP

- Header 8 byte theo thứ tự `type:u8`, `length:u16`, `request_id:u32`, `status:u8`. Body dài `length` byte, tối đa 4096 byte. Số nhiều byte dùng big-endian.
- Request có `request_id != 0` và `status = 0`. Response giữ nguyên `request_id`. Thông báo đẩy có `request_id = 0` và `status = 0`.
- `Name` gồm `len:u8` và 1–32 byte tên, không chứa NUL.

Khi client đóng chiều gửi TCP, server xử lý các khung đã nhận đủ và bỏ qua khung cuối nếu còn thiếu dữ liệu. Khi phát hiện EOF, server cho người chơi rời phòng ngay và gửi nốt dữ liệu đang chờ trước khi đóng socket. Phiên vẫn có giới hạn chờ 15 giây kể từ khung hoàn chỉnh gần nhất.

## Phiên và phòng chờ

Server nhận tối đa 64 phiên đồng thời. Mỗi phiên có bộ đệm gửi 8208 byte, đủ cho hai khung lớn nhất. Server vẫn đọc khi đang chờ gửi nếu bộ đệm còn chỗ cho một khung tối đa. Nếu không thể xếp thêm thông báo, server đóng phiên đó.

| Type | Hướng | Body |
|---|---|---|
| `0x01 MSG_LOGIN_REQ` | C→S | Tên thô 1–32 byte, không chứa NUL |
| `0x02 MSG_ROOM_LIST_REQ` | C→S | Rỗng |
| `0x03 MSG_ROOM_LIST_RESP` | S→C | `count:u16`, `rooms:RoomInfo[count]` |
| `0x04 MSG_CREATE_ROOM_REQ` | C→S | `room_name:Name`, `max_players:u8` (5–12) |
| `0x05 MSG_JOIN_ROOM_REQ` | C→S | `room_id:u32` |
| `0x06 MSG_LEAVE_ROOM_REQ` | C→S | Rỗng |
| `0x07 MSG_ROOM_UPDATE` | S→phòng | `room_id:u32`, `host_id:u32`, `count:u8`, `players:PlayerEntry[count]`, thêm 6 byte như `MSG_ROOM_SETTINGS_REQ` nếu đã đặt thời lượng |
| `0x10 MSG_INVITE_REQ` | C→S | `target_user:Name` |
| `0x11 MSG_INVITE_NOTIF` | S→C | `room_id:u32`, `host_name:Name` |
| `0x12 MSG_KICK_REQ` | C→S | `target_user_id:u32` |
| `0x13 MSG_KICK_NOTIF` | S→C | `reason:u8` (1 = chủ phòng loại) |
| `0x14 MSG_START_GAME_REQ` | C→S | Rỗng |
| `0x15 MSG_ROOM_SETTINGS_REQ` | C→S | `night_sec:u16`, `discuss_sec:u16`, `vote_sec:u16` |
| `0x16 MSG_DEBUG_SKIP_REQ` | C→S | Rỗng; lệnh client `skip` |

Server chỉ bật debug khi chạy `./build/server [bind-ipv4] --debug`.
Request skip yêu cầu đăng nhập, ở trong phòng, là Chủ phòng và ván đang chạy.
Body không rỗng trả `ERR_INVALID_PAYLOAD`, chưa đăng nhập trả `ERR_UNAUTHENTICATED`,
debug tắt/không có quyền trả `ERR_UNAUTHORIZED`, không có ván đang chạy trả
`ERR_WRONG_PHASE`. Mỗi request chốt đúng một pha bằng luật timeout hiện có;
deadline pha mới tính từ thời điểm xử lý request. `MSG_RESPONSE` đi trước push event.

`RoomInfo` gồm `room_id:u32`, `room_name:Name`, `player_count:u8`, `max_players:u8`.

`PlayerEntry` gồm `player_id:u32`, `username:Name`.

## Ván chơi

| Type | Hướng | Body |
|---|---|---|
| `0x20 MSG_ROLE_ASSIGN` | S→người nhận vai | `role_id:u8` (1 Sói, 2 Dân, 3 Tiên tri, 4 Bảo vệ) |
| `0x21 MSG_ROLE_REVEAL` | S→người vừa chết | `count:u8`, entries gồm `player_id:u32`, `role:u8` |
| `0x22 MSG_WOLF_TEAM_INFO` | S→Sói | `count:u8`, `wolf_ids:u32[count]` |
| `0x30 MSG_PHASE_CHANGE` | S→phòng | `phase:u8`, `duration_sec:u16`, `deadline_ms:u64` (monotonic của server) |
| `0x31 MSG_NIGHT_ACTION_REQ` | C→S | `target_id:u32` |
| `0x32 MSG_SEER_RESULT` | S→Tiên tri | `target_id:u32`, `is_werewolf:u8` (0 hoặc 1) |
| `0x33 MSG_WOLF_TARGET_UPDATE` | S→Sói sống | `wolf_id:u32`, `target_id:u32` |
| `0x34 MSG_NIGHT_RESULT` | S→phòng | `killed_id:u32` (0 = không ai chết) |
| `0x35 MSG_DAY_VOTE_REQ` | C→S | `target_id:u32` (0 = phiếu trắng) |
| `0x36 MSG_DAY_RESULT` | S→phòng | `executed_id:u32` (0 = không ai bị treo) |
| `0x37 MSG_CHAT_MSG` | C→S | `scope:u8`, `message:bytes` |
| `0x38 MSG_GAME_OVER` | S→phòng | `winner:u8` (0 hủy, 1 Dân, 2 Sói), `summary:bytes` |
| `0x39 MSG_CHAT_NOTIF` | S→C | `scope:u8`, `from_id:u32`, `message:bytes` |

`phase` nhận 1 (Đêm), 2 (Thảo luận), 3 (Bỏ phiếu). `scope` nhận 0 (Làng), 1 (Sói), 2 (Người chết).

Người chết còn kết nối dùng `chat <text>` vào scope 2 ở mọi pha khi ván chạy;
chỉ người chết còn kết nối nhận, kể cả người gửi. Họ vẫn đọc chat làng nhưng
không gửi chat làng/Sói, hành động đêm hoặc phiếu. Sau GAME_OVER không nhận chat mới.

Sau một cái chết do đêm hoặc bỏ phiếu, thứ tự là NIGHT_RESULT/DAY_RESULT,
ROLE_REVEAL riêng cho người vừa chết, rồi PHASE_CHANGE/GAME_OVER. Snapshot
gồm tất cả thành viên còn kết nối (sống và chết, kể cả người nhận), không gồm
người rời/ngắt kết nối. Không reveal vì rời ván, không gửi lại cho người chết cũ.
Count từ 1–12; body đúng `1 + 5 * count` byte, ID không trùng và role từ 1–4.
Client chỉ lưu snapshot hợp lệ khi biết mình đã chết; ván mới xóa snapshot cũ.

`message` dài 1–512 byte, `summary` dài 0–256 byte. Hai trường chiếm phần body còn lại và không chứa NUL.

Khi một người rời ván, `ROOM_UPDATE` đi trước các sự kiện ván phát sinh.

Mỗi phiên được gửi tối đa 5 tin chat thành công trong 1000 ms liên tiếp. Tin vượt giới hạn nhận `ERR_RATE_LIMITED` (0x0B) và không được phát cho người khác.

Nếu pha đã hết hạn khi server xử lý `LEAVE_ROOM_REQ` hoặc phát hiện mất kết nối, server chốt pha trước. Nếu hạn của phiên hoặc khung dở đến trước hạn pha, server gỡ phiên trước khi chốt pha. Khi hai hạn trùng nhau, server ưu tiên chốt pha.

Khi nhiều phiên trong cùng phòng đã được đánh dấu đóng, server gỡ cả nhóm và gửi `ROOM_UPDATE` với danh sách thành viên và Chủ phòng còn lại. Lõi game cập nhật tất cả người rời trước khi xét thắng hoặc kiểm tra đủ lượt đêm. Nếu ván kết thúc do lượt dọn này, các thành viên còn lại nhận `ROOM_UPDATE`, `GAME_OVER`, rồi `ROOM_UPDATE` khi phòng về chờ.

## Heartbeat và phản hồi chung

| Type | Hướng | Body |
|---|---|---|
| `0xF0 MSG_PING` | C→S | `client_send_ms:u64` (monotonic của client), `server_now_ms:u64` bằng 0 |
| `0xF1 MSG_PONG` | S→C | `client_send_ms:u64` giữ nguyên, `server_now_ms:u64` (monotonic của server) |
| `0xFF MSG_RESPONSE` | S→C | Rỗng, kết quả nằm trong `status` |

Client gửi `MSG_PING` ngay sau khi đăng nhập và mỗi 5 giây. `MSG_PONG` giữ nguyên `request_id` và `client_send_ms`. Server đóng phiên sau 15 giây không nhận đủ một khung, tính từ lúc chấp nhận kết nối hoặc lúc nhận xong khung gần nhất. Khung nhận dở vẫn có hạn riêng 10 giây tính từ byte đầu. Server chờ đến hạn gần nhất của phiên hoặc pha và dọn phiên im lặng theo cùng đường xử lý mất kết nối.

Mã `status` định nghĩa trong [include/protocol.h](../include/protocol.h).
