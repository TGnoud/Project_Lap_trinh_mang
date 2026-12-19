# RUNBOOK — Hướng dẫn biên dịch, chạy, kiểm thử và đo tải (IT4062)

Tài liệu này hướng dẫn chạy ứng dụng quản lý danh mục địa điểm (`place_server` và `place_cli`) từ clean checkout trên **Linux / Ubuntu (hoặc WSL2 Ubuntu)** bằng các lệnh có thể sao chép trực tiếp. Chi tiết thiết kế, giao thức và ma trận rubric xem tại [PLAN.md](PLAN.md); lịch sử kiểm chứng từng task xem tại [PROGRESS.md](PROGRESS.md).

---

## 1. Tổng quan & Yêu cầu môi trường

Ứng dụng gồm một server TCP đơn tiến trình dùng `poll()` non-blocking kèm hai worker hữu hạn (một worker nghiệp vụ, một worker đăng ký/đăng nhập) và một CLI tương tác. Toàn bộ mã nguồn C biên dịch theo chuẩn `gnu11` trên Linux/POSIX (`CMakeLists.txt` chặn biên dịch ngoài Linux).

### Thành phần bắt buộc

- **Hệ điều hành**: Linux / Ubuntu 22.04+ hoặc WSL2 Ubuntu.
- **Toolchain & thư viện**:
  - GCC (cùng phiên bản với `gcov` khi đo coverage)
  - CMake `>= 3.22`
  - Python 3 (dùng cho test TCP/contract/E2E, kiểm coverage và chạy bài đo tải)
  - `gcovr`
  - `libjson-c-dev`
  - `libsqlite3-dev`
  - `libssl-dev` (OpenSSL `Crypto` cho PBKDF2-HMAC-SHA256 và token)

### Cài đặt trên Ubuntu sạch

```bash
sudo apt update && sudo apt install -y build-essential cmake python3 gcovr libjson-c-dev libsqlite3-dev libssl-dev
```

Kiểm tra nhanh phiên bản:

```bash
gcc --version
gcov --version
cmake --version
python3 --version
gcovr --version
```

> **Lưu ý trên WSL2**: Đặt tệp cơ sở dữ liệu SQLite (và thư mục build nếu muốn nhanh hơn) trên **filesystem Linux cục bộ** như `/tmp` hoặc `$HOME`, **không đặt dưới `/mnt/c`**. SQLite ở chế độ WAL chạy trên 9P/DrvFS (`/mnt/c`) có thể giảm hiệu năng I/O mạnh và gặp lỗi khóa tệp (`DB_BUSY` hoặc lỗi locking).

---

## 2. Biên dịch từ clean checkout

Cấu hình chi tiết nằm tại [CMakeLists.txt](CMakeLists.txt). Có 4 cấu hình build tách biệt:

### 2.1. Bản Debug kèm bộ test (`build/debug`)

```bash
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build/debug
```

### 2.2. Bản Release cho demo / đo tải (`build/release`)

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build/release
```

### 2.3. Bản Coverage (`build/coverage-$RUN_ID`)

Đặt `RUN_ID` mới cho mỗi lượt đo để tránh lẫn dữ liệu `.gcda`:

```bash
RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)"
cmake -S . -B "build/coverage-$RUN_ID" -DCMAKE_BUILD_TYPE=Debug -DENABLE_COVERAGE=ON -DBUILD_TESTING=ON
cmake --build "build/coverage-$RUN_ID"
```

### 2.4. Bản ASan/UBSan (`build/asan`)

```bash
cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON -DBUILD_TESTING=ON
cmake --build build/asan
```

> **Quan trọng**: Theo [CMakeLists.txt](CMakeLists.txt), **không bật đồng thời** `-DENABLE_COVERAGE=ON` và `-DENABLE_SANITIZERS=ON` trong cùng một thư mục build (CMake sẽ báo lỗi `FATAL_ERROR`). Ngoài ra, `ENABLE_COVERAGE=ON` yêu cầu trình biên dịch GCC và `gcov` cùng phiên bản.

---

## 3. Chạy Server và CLI

Các cờ dòng lệnh được định nghĩa tại [src/config.h](src/config.h) và [src/config.c](src/config.c).

### 3.1. Cờ dòng lệnh `place_server`

```text
Usage: place_server [--host HOST] [--port PORT] [--db PATH] [--check-config] [--help]
```

| Cờ | Mặc định | Mô tả |
|---|---|---|
| `--host HOST` | `127.0.0.1` | Địa chỉ IP/hostname để bind. |
| `--port PORT` | `9000` | Cổng TCP (`0`–`65535`). Đặt `0` để hệ điều hành tự cấp cổng trống; server in `Listening on <host>:<port>` ra `stdout`. |
| `--db PATH` | `places.db` | Đường dẫn tệp SQLite. Nên dùng `/tmp/...` hoặc `$HOME/...` trên WSL2. Migration `migrations/001_init.sql` tự chạy trước khi `listen()`. |
| `--check-config` | tắt | In `host=... port=... db=...` và thoát ngay (`0` nếu hợp lệ). |
| `--help` | tắt | In cú pháp sử dụng và thoát. |

Khởi động server (dùng bản `release` cho demo hoặc `debug` khi gỡ lỗi):

```bash
./build/release/place_server --host 127.0.0.1 --port 9000 --db /tmp/places.db
```

Kiểm tra cấu hình trước khi chạy:

```bash
./build/release/place_server --check-config --port 0 --db /tmp/places.db
```

### 3.2. Cờ dòng lệnh `place_cli`

```text
Usage: place_cli [--host HOST] [--port PORT] [--interactive] [--sync-ms MS] [--check-config] [--help]
```

| Cờ | Mặc định | Mô tả |
|---|---|---|
| `--host HOST` | `127.0.0.1` | Địa chỉ server cần kết nối. |
| `--port PORT` | `9000` | Cổng server (`1`–`65535`; không chấp nhận `0`). |
| `--interactive` | tắt | Chạy phiên tương tác qua `poll()` ghép `stdin` và socket, có cache RAM và tự động sync. |
| `--sync-ms MS` | `5000` | Chu kỳ tự động kéo `SYNC.PULL` khi online (`100`–`60000` ms). |
| `--check-config` | tắt | In `host=... port=...` và thoát ngay (`0` nếu hợp lệ). |
| `--help` | tắt | In cú pháp sử dụng và thoát. |

Kiểm tra nhanh server còn sống bằng lệnh `PING` (chế độ mặc định khi **không** truyền `--interactive`, timeout 5 giây):

```bash
./build/release/place_cli --host 127.0.0.1 --port 9000
```

Kết quả mong đợi:

```text
Connected to 127.0.0.1:9000
PING OK 2026-...Z
```

Chạy CLI tương tác:

```bash
./build/release/place_cli --host 127.0.0.1 --port 9000 --interactive --sync-ms 5000
```

### 3.3. Lệnh tương tác trong `place_cli --interactive`

Danh sách lệnh theo [src/client/session.c](src/client/session.c). Dòng trống và dòng bắt đầu bằng `#` được bỏ qua. Khi mất kết nối, lệnh ghi bị chặn; `list` và `get` đọc cache RAM hiện có kèm nhãn `[OFFLINE/STALE]`.

#### Xác thực & tài khoản

| Lệnh | Cú pháp | Ghi chú |
|---|---|---|
| `register` | `register <username> <password>` | Đăng ký tài khoản (username ASCII thường 3–32 ký tự, mật khẩu 8–128 byte). |
| `login` | `login <username> <password>` | Đăng nhập, lưu token trong RAM, kích hoạt sync và nhận push chưa ACK. |
| `resume` | `resume` | Gắn lại phiên từ token đang giữ trong RAM. |
| `logout` | `logout` | Thu hồi phiên hiện tại, xóa cache RAM và đóng socket. |
| `me` | `me` | Xem thông tin tài khoản hiện tại (`ACCOUNT.ME`). |

#### Địa điểm & đồng bộ

| Lệnh | Cú pháp | Ghi chú |
|---|---|---|
| `sync` | `sync` | Kéo thay đổi mới (`SYNC.PULL`) theo cursor hiện tại. |
| `list` | `list [category] [OWN\|SHARED]` hoặc `list [OWN\|SHARED]` | Liệt kê từ cache RAM theo user (category: `FOOD`, `COFFEE`, `CINEMA`, `FASHION`, `OTHER`). |
| `get` | `get <place_id>` | Đọc chi tiết theo UUID; khi offline đọc từ cache RAM (stale). |
| `create` | `create [--id UUID] <name> \| <address> \| <category> [\| <note>]` | Tạo địa điểm mới; có thể chỉ định UUID để thử lại idempotent. |
| `update` | `update <place_id> <expected_version> <field>=<value> [\| ...]` | Sửa có kiểm tra CAS; gặp `CONFLICT` sẽ tự tải bản mới, không ghi đè. |
| `delete` | `delete <place_id> <expected_version>` | Xóa mềm (tombstone) có kiểm tra CAS. |

#### Bạn bè

| Lệnh | Cú pháp | Ghi chú |
|---|---|---|
| `friend-add` | `friend-add <username>` | Gửi lời mời kết bạn. |
| `friend-requests` | `friend-requests <INCOMING\|OUTGOING> [after_id] [limit]` | Xem lời mời đến/đi có phân trang. |
| `friend-respond` | `friend-respond <friend_request_id> <ACCEPT\|REJECT>` | Chấp nhận hoặc từ chối (chỉ recipient). |
| `friend-remove` | `friend-remove <friend_user_id>` | Hủy kết bạn hai chiều. |
| `friends` | `friends [after_id] [limit]` | Liệt kê bạn bè hiện tại có phân trang. |

#### Chia sẻ, inbox & push

| Lệnh | Cú pháp | Ghi chú |
|---|---|---|
| `tag` | `tag <place_id> <expected_version> <recipient_id> [...]` | Tag 1–20 bạn hiện tại trong một transaction (sai một người sẽ rollback cả batch). |
| `inbox` | `inbox [unacked] [after_id] [limit]` | Xem các mục được tag (`unacked` lọc mục chưa ACK). |
| `ack` | `ack <event_id>` | Gửi `INBOX.ACK` (idempotent). CLI cũng tự ACK sau khi lưu event push vào RAM. |
| `save` | `save <share_id>` | Lưu bản sao `SHARED` kèm `shared_by` vào danh sách cá nhân. |

#### Kết nối & tiện ích

| Lệnh | Cú pháp | Ghi chú |
|---|---|---|
| `ping` | `ping` | Gửi lệnh `PING` trên kết nối hiện tại. |
| `status` | `status` | In trạng thái `online`, `auth`, `user_id`, `stale`, `cursor`, `cached`. |
| `reconnect` | `reconnect` | Mở lại TCP tới server và tự gửi `AUTH.RESUME` nếu còn token trong RAM. |
| `help` | `help` | In danh sách lệnh tương tác. |
| `quit` / `exit` | `quit` | Thoát CLI sạch và xóa dữ liệu nhạy cảm trong bộ nhớ. |

### 3.4. Dừng sạch Server

Server bắt cả `SIGTERM` và `SIGINT` (`src/transport/poll_server.c`): ngừng `accept()`, hoàn tất/hủy worker, đóng toàn bộ socket, đóng hai kết nối SQLite và trả mã thoát `0`. Không dùng `kill -9` khi cần flush bộ đếm coverage hoặc đảm bảo checkpoint sạch.

```bash
# Nếu chạy ở foreground: nhấn Ctrl+C (SIGINT)
# Nếu chạy ở background (với PID đã lưu):
kill -TERM "$SERVER_PID"
wait "$SERVER_PID"
```

---

## 4. Chạy bộ kiểm thử CTest (M1–M4) & Đo Coverage (>90%)

### 4.1. Chạy CTest theo toàn bộ hoặc theo mốc

```bash
# Toàn bộ CTest (bản Debug)
ctest --test-dir build/debug --no-tests=error --output-on-failure

# Chỉ unit test C
ctest --test-dir build/debug -L unit --no-tests=error --output-on-failure

# Theo milestone (PLAN.md §8)
ctest --test-dir build/debug -L w1 --no-tests=error --output-on-failure        # M1 (cuối W1)
ctest --test-dir build/debug -L 'w[12]' --no-tests=error --output-on-failure    # M2 (cuối W2)
ctest --test-dir build/debug -L 'w[123]' --no-tests=error --output-on-failure   # M3 (cuối W3)
```

Mọi test Python (`tests/tcp/*.py`, `tests/load/test_metrics.py`) đều nhận đường dẫn binary từ đúng thư mục CMake build hiện tại và tạo DB tạm riêng.

### 4.2. Đo line coverage toàn bộ `src/` (>90%)

Dùng bản build coverage đã tạo ở mục 2.3 (giữ nguyên biến `RUN_ID` từ bước configure/build):

```bash
ctest --test-dir "build/coverage-$RUN_ID" --no-tests=error --output-on-failure
gcovr -r . "build/coverage-$RUN_ID" --filter 'src/' --no-markers --txt --print-summary --json "build/coverage-$RUN_ID/coverage.json"
python3 scripts/check_coverage_inventory.py "build/coverage-$RUN_ID/coverage.json"
```

Script [scripts/check_coverage_inventory.py](scripts/check_coverage_inventory.py) sẽ kiểm tra hai điều kiện bắt buộc:
1. Báo cáo có đủ **33/33** tệp `.c` sản xuất dưới `src/` (không thiếu module hay entrypoint nào).
2. Tổng tỷ lệ **line coverage > 90%**.

### 4.3. Chạy unit test dưới ASan/UBSan

Dùng bản build sanitizer đã tạo ở mục 2.4:

```bash
ctest --test-dir build/asan -L unit --no-tests=error --output-on-failure
```

---

## 5. Chạy bài đo tải TCP thật (`tests/load/run.py`)

Dùng **bản `Release`** (`build/release/place_server`) và seed cố định `4062` (250 tài khoản × 30 địa điểm chia đều 5 nhóm, tạo trên thư mục tạm `/tmp` để tránh `/mnt/c`). Workload giữ phân phối 45% `PLACE.LIST`, 20% `PLACE.GET`, 10% `PLACE.CREATE`, 10% `PLACE.UPDATE`, 5% `PLACE.DELETE`, 10% `SYNC.PULL`, timeout nghiệp vụ 2 giây.

### 5.1. Danh sách profile

| Profile | Quy mô & thời gian đo | Ngưỡng đánh giá (`tests/load/metrics.py`) |
|---|---|---|
| `smoke` | 10 users, 5 clients (warm-up 1.5s, đo 2.5s) — kiểm nhanh runner | Success `>= 99%`, p95 `<= 500 ms` |
| `baseline` | 20 rồi 50 clients (warm-up 30s, đo 60s mỗi mức) | Success `>= 99%`, p95 `<= 500 ms` |
| `gate` | **100 clients** (warm-up 30s, đo **180s**) | **Success `>= 99%`, p95 `<= 500 ms`, throughput `>= 100` OK req/s** |
| `stress` | 200 clients (warm-up 30s, đo 180s) + recovery 20 clients (30s) | Giai đoạn chính không crash/mất commit/rò fd; recovery đạt success `>= 99%` và p95 `<= 500 ms` |

### 5.2. Lệnh chạy

Kiểm nhanh bằng `smoke`:

```bash
python3 tests/load/run.py --server build/release/place_server --seed 4062 --profile smoke --output reports/load/smoke
```

Chạy đủ 3 profile nghiệm thu:

```bash
for profile in baseline gate stress; do
  python3 tests/load/run.py --server build/release/place_server --seed 4062 --profile "$profile" --output "reports/load/$profile"
done
```

Có thể ghi đè thời lượng bằng `--warmup-sec` và `--measure-sec` khi gỡ lỗi cục bộ (không dùng khi lưu báo cáo nghiệm thu).

### 5.3. Tệp báo cáo đầu ra & tiêu chí `PASS` / `FAIL` / `INVALID`

Mỗi lần chạy tạo thư mục mới `reports/load/<profile>/<run_id>/` (với `<run_id>` dạng `<UTC>-<profile>`) gồm đúng **4 tệp**:

1. `requests.jsonl` — log từng request trong cửa sổ đo (`ts_rel_s`, `stage`, `client_id`, `command`, `request_id`, `ok`, `status`, `error_code`, `latency_ms`).
2. `resources.csv` — mẫu tài nguyên `/proc` mỗi giây (`server_cpu_pct`, `server_rss_kb`, `server_fds`, `gen_cpu_pct`, `loop_lag_ms`).
3. `summary.json` — thông tin môi trường (lệnh chạy, seed, OS/kernel, CPU/RAM, filesystem, toolchain, `build_config`, `git_revision`), metric từng stage và kết luận.
4. `report.md` — bảng tổng hợp Markdown kèm lý do lỗi (nếu có).

Tiêu chí kết luận từ [tests/load/metrics.py](tests/load/metrics.py):

- **`INVALID`**: bộ phát tải bão hòa (`gen_cpu_pct >= 95%` và `loop_lag_ms >= 250 ms` trong 3 mẫu liên tiếp). Cần chạy lại trên máy ít tải hơn.
- **`FAIL`**: server crash/thoát khác 0, lỗi toàn vẹn DB (`PRAGMA integrity_check` / `foreign_key_check` / lệch place hoặc tombstone), số fd không về trong ngưỡng `baseline + 2` sau 30 giây, không có request đo được, hoặc không đạt ngưỡng của profile.
- **`PASS`**: không bị `INVALID` và thỏa toàn bộ điều kiện chung + điều kiện riêng của profile.

---

## 6. Xử lý sự cố thường gặp (Troubleshooting)

| Triệu chứng | Nguyên nhân | Cách khắc phục |
|---|---|---|
| `bind: Address already in use` | Cổng mặc định `9000` đang bị tiến trình khác giữ. | Tìm tiến trình bằng `ss -ltnp 'sport = :9000'` rồi dừng tiến trình cũ, hoặc khởi động với `--port 0` (server tự chọn cổng trống và in `Listening on ...`) hoặc cổng khác như `--port 9001`. |
| Mở DB chậm bất thường hoặc lỗi khóa / `DB_BUSY` trên WSL2 | Tệp SQLite đặt dưới `/mnt/c` (DrvFS). | Chuyển `--db` sang `/tmp/places.db` hoặc `$HOME/places.db`. Nếu server báo `DB_BUSY` do contention ngắn (`SQLITE_BUSY` timeout 100 ms ở worker), kiểm tra không còn tiến trình `place_server` khác đang mở cùng DB và thử lại request. |
| Server thoát ngay với mã lỗi khi khởi động | Đường dẫn `--db` trỏ tới thư mục (ví dụ `/tmp`) hoặc thư mục cha không tồn tại / không có quyền ghi. | Chỉ định đường dẫn tệp hợp lệ, ví dụ `--db /tmp/places.db`. Kiểm tra trước bằng `--check-config`. |
| `SESSION_EXPIRED` hoặc `SESSION_REVOKED` | Token vượt TTL tuyệt đối 24 giờ hoặc phiên đã bị `AUTH.LOGOUT`. | Đăng nhập lại bằng `login <username> <password>`. CLI sẽ tự xóa cache/token cũ khi nhận hai mã lỗi này. |
| `RATE_LIMITED` khi đăng nhập/đăng ký | Quá **5** lần xác thực sai mỗi username hoặc **20** lần sai mỗi IP trong cửa sổ **60 giây** (`src/service/auth_rate.h`). | Đợi hết cửa sổ 60 giây rồi thử lại đúng mật khẩu. |
| `LOCAL_TIMEOUT` hoặc mất kết nối đột ngột trên kết nối nhàn rỗi | Vượt deadline server: frame RX chưa xong sau `10s`, TX đứng `15s`, socket chưa xác thực nhàn rỗi `15s`, hoặc event push chưa ACK sau `15s` (`src/transport/connection.h`). | Dùng `reconnect` trong CLI để nối lại và tự `AUTH.RESUME`. Với `place_cli` không tương tác, chạy lại lệnh để gửi `PING` mới. |
| `CONFLICT` khi `update` / `delete` / `tag` | Phiên khác đã tăng `version` của địa điểm. | Không ghi đè tự động: CLI sẽ tự gửi `PLACE.GET` để tải bản mới. Kiểm tra version mới bằng `get <place_id>` hoặc `list`, rồi chủ động chạy lại lệnh với `expected_version` đúng. |
| `UNKNOWN_OUTCOME` sau timeout khi ghi (`create`/`update`/`delete`) | Đã gửi request nhưng mất phản hồi trước khi biết server đã commit hay chưa. | Sau khi `reconnect`, chạy `get <place_id>` hoặc `sync` để xác minh trạng thái thật trên server trước khi thử lại (với `create`, giữ nguyên `--id UUID` để tránh trùng). |

---

## 7. Giới hạn bản lab & Lưu ý bảo mật

Theo phạm vi tại [PLAN.md](PLAN.md) (§1 và §9):

- **Giao thức TCP plaintext**: bản lab **chưa có TLS**. Mặc định bind `127.0.0.1` và chỉ sử dụng trên **localhost hoặc mạng lab tin cậy** với tài khoản thử nghiệm; không mở trực tiếp ra Internet hoặc dùng cho dữ liệu thật (khi triển khai Internet cần bọc TLS có xác minh chứng chỉ/hostname).
- **Tính năng ngoài phạm vi bản lab**: không có GUI, bản đồ, chức năng đổi mật khẩu và **không hỗ trợ ghi offline** (khi offline, CLI chỉ cho đọc cache RAM còn trong cùng tiến trình và đánh dấu stale).
- **Dữ liệu lịch sử**: bảng `change_log` và tombstone (`deleted_at`) được **giữ nguyên** (chưa có compaction/dọn rác định kỳ) trong phạm vi học phần.
- **Bảo vệ dữ liệu nhạy cảm & vệ sinh Git**: server/CLI không ghi password, token hay payload xác thực vào `activity_log` hoặc log ứng dụng; `place_cli` xóa sạch bộ đệm nhạy cảm bằng `OPENSSL_cleanse` khi đóng. **Không đưa vào Git** các tệp binary, cơ sở dữ liệu (`*.db`, `*.db-wal`, `*.db-shm`), secret, thư mục `build/`, báo cáo/dữ liệu đo thô (`reports/`, `coverage.json`, `*.gcda`, `*.gcno`) và thư mục tài liệu nội bộ `docs/` (đã cấu hình trong [.gitignore](.gitignore)).
