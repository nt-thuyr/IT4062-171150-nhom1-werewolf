# Werewolf

Trò chơi Ma Sói qua TCP, viết bằng C cho Linux. Bản hiện tại hỗ trợ đăng nhập, xem danh sách, tạo và vào phòng chờ.

## Cấu trúc dự án

- `src/` chứa mã nguồn server, client và phần giao thức dùng chung.
  - `src/client/main.c` kết nối và đăng nhập; `lobby.c` xử lý lệnh và cập nhật phòng chờ.
  - `src/server/session.c` quản lý phiên và I/O; `lobby.c` quản lý phòng và thành viên.
- `include/` chứa header dùng chung; `include/client/` và `include/server/` chứa header riêng của từng phía.
- `docs/` chứa [kế hoạch và phân công](docs/PLAN.md), [ghi chú triển khai](docs/DEVELOPMENT.md) và [giao thức và triển khai server phòng chờ](docs/PROTOCOL.md).

## Cài đặt

Trong máy ảo Ubuntu hoặc Debian, cài công cụ và clone repo.

```bash
sudo apt update
sudo apt install git build-essential libncurses-dev
git clone https://github.com/nt-thuyr/werewolf.git
cd werewolf
make
```

## Chạy thử

Chạy server trong terminal thứ nhất.

```bash
./build/server
```

Trong terminal thứ hai, mở cùng thư mục dự án rồi chạy client.

```bash
./build/client 127.0.0.1 alice
```

Client tự mở giao diện TUI bằng ncurses khi stdin/stdout là terminal tương tác.
Khi chạy qua pipe hoặc bộ kiểm thử, client tự quay về chế độ dòng lệnh thuần để
giữ output ổn định. TUI cần cửa sổ tối thiểu 70 cột × 20 dòng; có thể thay đổi
kích thước terminal trong lúc chạy.
Trong TUI, dùng **↑/↓** để cuộn log và **End** để về thông báo mới nhất;
**PgUp/PgDn** vẫn chuyển trang danh sách người chơi. Log giữ tối đa 128 dòng;
khi đang xem log cũ, thông báo mới không tự kéo màn hình xuống.

Mở terminal thứ ba và chạy `./build/client 127.0.0.1 bob`. Sau khi cả hai đăng nhập, nhập `create LangSoi 5` ở Alice. Ở Bob, nhập `list`, thử `join 9999` nếu ID này chưa tồn tại, rồi nhập `join <ID phòng vừa hiện>`. Để yên terminal Alice khi Bob tham gia. Cả hai client tự hiển thị cùng ID phòng, ID Chủ phòng và danh sách thành viên.

Dùng `Ctrl+D` tại dấu nhắc để đóng client và `Ctrl+C` để dừng server. Để chạy lại kiểm thử tích hợp trên Linux, dừng server đang chạy thử rồi chạy `make` và `python3 tests/lobby.py` từ gốc repository.

## Performance/load test

Chạy trên Linux/WSL, dừng server đang dùng cổng `127.0.0.1:5555`, rồi chạy:

```bash
make
python3 tests/performance.py --clients 60 --requests 100
```

Script tự khởi động và dừng server; chỉ dùng Python standard library để đăng nhập
và gửi PING/PONG. `--clients` mặc định 50 (1–64), `--requests` mặc định 100 PING/client.
`connected` đếm client đăng nhập thành công. Throughput tính trên tổng thời gian
kết nối, đăng nhập và PING; latency chỉ đo từng PING round trip. P95 dùng nearest rank.
Số đo phụ thuộc máy, không quyết định pass/fail; lỗi giao thức/kết nối/timeout hoặc
server chết làm script thoát khác 0. `Ctrl+C` cũng dừng server do script tạo.

## Code coverage (Linux/WSL)

Chạy `make coverage` để build với `-O0 -g --coverage`, chạy toàn bộ test C/Python
và báo cáo line/branch coverage của `src/` bằng `gcov -b`. Kết quả nằm trong
`build/coverage/`; branch coverage tính nhánh được đi qua ít nhất một lần và gộp
các bản sao cùng source giữa các binary. `build/coverage/uncovered.txt` liệt kê
dòng/nhánh chưa chạy. Không chạy server/test khác đồng thời.
Target xóa binary coverage sau khi chạy để `make` thường build lại bình thường.
Dùng `make coverage-clean` để xóa dữ liệu coverage; chỉ cần GCC/gcov và Python standard library.
