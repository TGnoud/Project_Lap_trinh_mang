# DEMO — Kịch bản trình bày, ma trận bằng chứng và nghiệm thu (IT4062)

Tài liệu này phục vụ buổi trình bày và nghiệm thu đồ án **ứng dụng quản lý danh mục địa điểm** (`place_server` và `place_cli`) theo [PLAN.md](PLAN.md) (§5, §6, §7, §10). Hướng dẫn cài đặt, biên dịch từ clean checkout và xử lý sự cố xem tại [RUNBOOK.md](RUNBOOK.md); nhật ký từng task xem tại [PROGRESS.md](PROGRESS.md).

---

## 1. Mục tiêu & Checklist nghiệm thu M4

Toàn bộ điều kiện hoàn thành mốc **M4** (cuối tuần 4):

- [x] **Chức năng & rubric**: Đạt đủ **15/15** tiêu chí `R01`–`R15` (**20/20 điểm**), phủ toàn bộ **21** lệnh giao thức `C01`–`C21`.
- [x] **Bộ kiểm thử CTest**: **39/39 PASS** (gồm **15** unit test C, **17** TCP integration/contract/E2E test Python, **6** config/help/startup test, và **1** load metrics + smoke test Python).
- [x] **Line coverage toàn bộ `src/`**: **>90%** — đo tại `build/final-cov` đạt **92,16%** (`5.029/5.457` dòng, đủ **33/33** tệp `.c` dưới `src/`, function **100,0%** `365/365`, branch **77,6%** `3.456/4.456`), đạt ngưỡng `check_coverage_inventory.py`.
- [x] **ASan/UBSan**: **15/15** unit test C PASS (`build/final-asan`, `3,14` giây), **0** memory leak và **0** undefined behavior.
- [x] **Đo tải TCP thật (`Release`, `seed=4062`)**: Cả 3 profile **`baseline`** (20/50 clients), **`gate`** (100 clients/180s), **`stress`** (200 clients/180s + recovery 20 clients/30s) đều đạt **`PASS`** với tổng **3.037.290** request thành công **100,00%**, **0** crash/lỗi/timeout/rò FD.

---

## 2. Kịch bản Demo từng bước (bám `PLAN.md` §10)

> **Chuẩn bị trước khi demo**: Thực hiện trên **Linux / WSL2 Ubuntu**, đã biên dịch `build/release` và `build/debug` theo [RUNBOOK.md](RUNBOOK.md) (§2). Đặt tệp DB demo tại `/tmp/demo_places.db` (filesystem Linux cục bộ, không dùng `/mnt/c`).

Xóa DB cũ nếu chạy lại buổi demo:

```bash
rm -f /tmp/demo_places.db /tmp/demo_places.db-wal /tmp/demo_places.db-shm
```

### Phần A — Khởi động sạch, framing TCP split/gộp và đa kết nối

1. **Terminal 0 (Server)** — khởi động sạch trên cổng `9000` với DB tạm:

   ```bash
   ./build/release/place_server --host 127.0.0.1 --port 9000 --db /tmp/demo_places.db
   ```

   Kết quả mong đợi:

   ```text
   Listening on 127.0.0.1:9000
   ```

2. **Terminal 1 (Kiểm nhanh `PING`)** — chế độ mặc định không `--interactive`:

   ```bash
   ./build/release/place_cli --host 127.0.0.1 --port 9000
   ```

   Kết quả mong đợi:

   ```text
   Connected to 127.0.0.1:9000
   PING OK 2026-...Z
   ```

3. **Minh chứng framing TCP split/gộp, nhiều client đồng thời và giới hạn socket** (chạy nhanh bằng CTest trên `build/debug`):

   ```bash
   ctest --test-dir build/debug -R '^(frame\.tcp|transport\.poll\.tcp|tcp\.resilience)$' --output-on-failure
   ```

   - `frame.tcp`: tách/gộp byte frame 4 byte big-endian + JSON UTF-8, EOF giữa frame, length sai (`0`/`65537`).
   - `transport.poll.tcp`: nhiều socket đồng thời bằng `poll()`, client chậm, half-close, timeout và trần 256 kết nối.
   - `tcp.resilience`: gửi mảnh 3 byte/lần, gộp 3 frame trong một lần ghi, `RX_TIMEOUT_MS` (`10s`), `AUTH_IDLE_TIMEOUT_MS` (`15s`), client đọc chậm cạnh client nhanh, ngắt đột ngột `TCP RST`, kiểm `/proc/<pid>/fd` về đúng `baseline` và phục hồi sau restart.

### Phần B — Tài khoản, hai phiên của Alice, CAS Conflict, Sync Tombstone & Offline Stale

Mở **2 terminal** chạy CLI tương tác cho Alice (`--sync-ms 5000` để đồng bộ định kỳ mỗi 5 giây):

```bash
# Chạy ở cả Terminal 1 và Terminal 2
./build/release/place_cli --host 127.0.0.1 --port 9000 --interactive --sync-ms 5000
```

1. **Terminal 1 (Alice phiên 1)** — đăng ký, đăng nhập và tạo địa điểm (`version=1`):

   ```text
   register alice alice-pass-123
   login alice alice-pass-123
   create Quan Ca Phe A | 12 Hai Ba Trung | COFFEE | Tang 2
   ```

   Ghi lại `<alice_id>` từ `LOGIN_OK user_id=<alice_id>` và `<place_id>` từ `CREATE_OK PLACE <place_id> v1 ...`.

2. **Terminal 2 (Alice phiên 2)** — đăng nhập độc lập, xem cache đã sync và cập nhật địa điểm lên `version=2`:

   ```text
   login alice alice-pass-123
   list
   update <place_id> 1 note=Tang 3
   ```

   Kết quả: `UPDATE_OK PLACE <place_id> v2 [COFFEE] [OWN] ... | note=Tang 3`.

3. **Terminal 1 (CAS Conflict)** — cố tình sửa bằng phiên bản cũ `1`:

   ```text
   update <place_id> 1 note=Ghi de nham
   ```

   Kết quả mong đợi (không ghi đè tự động, tự tải bản mới v2 về cache):

   ```text
   SERVER_ERROR CONFLICT current_version=2: ...
   CONFLICT_RELOAD fetching latest <place_id> (no automatic overwrite)
   CONFLICT_LATEST PLACE <place_id> v2 [COFFEE] [OWN] ... | note=Tang 3
   ```

4. **Đồng bộ tombstone khi xóa**:
   - **Terminal 2**: `delete <place_id> 2` → nhận `DELETE_OK place_id=<place_id> version=3 ...`.
   - **Terminal 1**: gõ `sync` (hoặc đợi `5` giây để tự đồng bộ) rồi gõ `list` → thấy mục `<place_id>` đã biến mất khỏi cache RAM (`LIST_END count=0 ...`).

5. **Offline / Stale & phục hồi phiên (`AUTH.RESUME`)**:
   - Tạo thêm 1 địa điểm ở Terminal 1 để có dữ liệu trong cache:

     ```text
     create Tiem Banh B | 45 Tran Phu | FOOD | Banh mi
     ```

   - **Terminal 0**: nhấn `Ctrl+C` để dừng sạch server (`SIGINT`).
   - **Terminal 1**: chạy `sync` (hoặc đợi mất kết nối), server đóng socket và CLI in:

     ```text
     OFFLINE: connection lost (...); cache marked STALE (read-only)
     ```

   - **Terminal 1**: kiểm tra đọc cache stale vẫn hoạt động nhưng mọi lệnh ghi bị chặn:

     ```text
     list
     get <place_id_2>
     create Tiem C | 99 Ly Thuong Kiet | FOOD
     ```

     Kết quả: `list` hiển thị `[OFFLINE/STALE] Reading cached places ...` và nhãn `[STALE]`; `create` bị chặn với `OFFLINE: write command blocked (create)`.
   - **Terminal 0**: khởi động lại server với cùng DB `/tmp/demo_places.db`:

     ```bash
     ./build/release/place_server --host 127.0.0.1 --port 9000 --db /tmp/demo_places.db
     ```

   - **Terminal 1**: gõ `reconnect` → nhận `RECONNECTED 127.0.0.1:9000`, tự gửi `AUTH.RESUME` (`RESUME_OK ...`) và tự kéo `SYNC.PULL` xóa cờ stale.

### Phần C — Kết bạn hai chiều, Tag khi Bob offline, Push tự động trước lệnh list, Reconnect trước ACK & Restart sau ACK

1. **Terminal 3 (Bob)** — mở CLI tương tác, đăng ký và đăng nhập:

   ```bash
   ./build/release/place_cli --host 127.0.0.1 --port 9000 --interactive --sync-ms 5000
   ```

   ```text
   register bob bob-pass-123
   login bob bob-pass-123
   ```

   Ghi lại `<bob_id>` từ `LOGIN_OK user_id=<bob_id>`.

2. **Kết bạn hai chiều**:
   - **Terminal 1 (Alice)**: `friend-add bob` → `FRIEND_REQUEST_OK id=<req_id> sender=alice recipient=bob status=PENDING`.
   - **Terminal 3 (Bob)**: `friend-requests INCOMING` → thấy lời mời `<req_id>`.
   - **Terminal 3 (Bob)**: `friend-respond <req_id> ACCEPT` → `FRIEND_RESPOND_OK id=<req_id> ... status=ACCEPTED`.
   - Cả **Terminal 1** và **Terminal 3** gõ `friends` → xác nhận danh sách đối xứng (`alice` thấy `bob`, `bob` thấy `alice`).

3. **Tag khi Bob đang offline**:
   - **Terminal 3 (Bob)**: gõ `logout` → nhận `LOGOUT_OK` (phiên bị thu hồi, socket đóng).
   - **Terminal 1 (Alice)**: tạo địa điểm mới rồi tag Bob:

     ```text
     create Rap Chieu Phim C | 10 Nguyen Trai | CINEMA | IMAX
     tag <cinema_place_id> 1 <bob_id>
     ```

     Kết quả: `SHARE_TAGGED share_id=<share_id> event_id=<share_id> recipient_id=<bob_id> source_version=1` và `TAG_OK count=1`.

4. **Push tự động ngay sau login (chưa gọi `inbox` / `list`)**:
   - **Terminal 3 (Bob)**: đăng nhập lại (không gọi `inbox` hay `list`):

     ```text
     login bob bob-pass-123
     list
     ```

   - Ngay sau `LOGIN_OK`, server chủ động đẩy frame event và CLI tự gửi `INBOX.ACK` (mà **không** tự thêm vào `list`):

     ```text
     EVENT TAGGED_PLACE id=<share_id> data={"share_id":<share_id>,"shared_by":"alice","place_name":"Rap Chieu Phim C"}
     ACK_OK event_id=<share_id>
     ```

     Lệnh `list` của Bob vẫn trả `LIST_END count=0` vì `ACK` không tự tạo bản sao cá nhân.

5. **Dẫn chứng kịch bản mất ACK → reconnect nhận lại cùng `event_id` và ACK timeout 15 giây**:

   ```bash
   ctest --test-dir build/debug -R '^(inbox_push\.tcp|cli\.e2e_w3)$' --output-on-failure
   ```

   - `inbox_push.tcp`: kiểm push tự động sau `AUTH.LOGIN`/`AUTH.RESUME`, đóng socket khi chưa ACK để reconnect nhận lại đúng `event_id`, server đóng socket sau **15 giây** không ACK, race login/tag và response xen event.
   - `cli.e2e_w3`: chạy luồng E2E hoàn chỉnh qua binary `place_server` và `place_cli` thật.

6. **Restart server sau khi đã ACK**:
   - **Terminal 0**: nhấn `Ctrl+C`, sau đó khởi động lại `./build/release/place_server --host 127.0.0.1 --port 9000 --db /tmp/demo_places.db`.
   - **Terminal 3 (Bob)**: gõ `reconnect` → không bị đẩy trùng event `<share_id>` đã ACK.
   - **Terminal 3 (Bob)**: gõ `inbox` → vẫn xem được mục `share_id=<share_id> event_id=<share_id> shared_by=alice acked=<UTC> ...`.

### Phần D — Lưu bản sao `SHARED`, sửa độc lập, hủy bạn chặn tag mới & Tra cứu Audit không lộ secret

1. **Chủ động lưu bản sao `SHARED` và sửa độc lập**:
   - **Terminal 3 (Bob)**: lưu bản sao từ `<share_id>`:

     ```text
     save <share_id>
     ```

     Kết quả: `SAVE_OK PLACE <copy_id> v1 [CINEMA] [SHARED by alice] Rap Chieu Phim C | 10 Nguyen Trai | note=IMAX`.
   - **Terminal 1 (Alice)** sửa bản gốc: `update <cinema_place_id> 1 note=Ban goc da sua`.
   - **Terminal 3 (Bob)** sửa bản sao độc lập: `update <copy_id> 1 note=Ghi chu rieng cua Bob` → `UPDATE_OK PLACE <copy_id> v2 [CINEMA] [SHARED by alice] ... | note=Ghi chu rieng cua Bob`. Hai bản hoàn toàn độc lập, nguồn `SHARED by alice` giữ bất biến.

2. **Hủy bạn chặn tag mới**:
   - **Terminal 1 (Alice)**:

     ```text
     friend-remove <bob_id>
     tag <cinema_place_id> 2 <bob_id>
     ```

     Kết quả: `FRIEND_REMOVE_OK friend_user_id=<bob_id>`, sau đó lệnh `tag` bị từ chối với `SERVER_ERROR NOT_FRIENDS: ...`.

3. **Xóa bản sao và thử `save` lại trả `GONE`**:
   - **Terminal 3 (Bob)**:

     ```text
     delete <copy_id> 2
     save <share_id>
     ```

     Kết quả: `DELETE_OK ...`, sau đó `save <share_id>` trả `SERVER_ERROR GONE: ...`.

4. **Tra cứu `activity_log` theo `request_id`, xác nhận UTC/kết quả, không có `PING` và không lộ secret**:

   Nếu đã cài tiện ích `sqlite3`:

   ```bash
   sqlite3 -header -column /tmp/demo_places.db \
     "SELECT id, created_at, user_id, request_id, connection_id, action, result_code FROM activity_log ORDER BY id DESC LIMIT 20;"
   ```

   Hoặc dùng Python `sqlite3` (luôn có sẵn trên Ubuntu):

   ```bash
   python3 -c 'import sqlite3; c=sqlite3.connect("/tmp/demo_places.db"); print(*c.execute("SELECT id,created_at,user_id,request_id,connection_id,action,result_code FROM activity_log ORDER BY id DESC LIMIT 20"), sep="\n")'
   ```

   Kiểm nhanh không có `PING` và không lộ mật khẩu/token/hash trong bảng audit:

   ```bash
   python3 -c 'import sqlite3; c=sqlite3.connect("/tmp/demo_places.db"); rows=list(c.execute("SELECT action, request_id FROM activity_log")); print("ping_rows=", sum(a=="PING" for a,_ in rows)); print("secret_hits=", sum(("pass-123" in (r or "")) for _,r in rows)); print("total_audit_rows=", len(rows))'
   ```

   Kết quả mong đợi: `ping_rows= 0`, `secret_hits= 0`, các dòng đều có timestamp UTC RFC3339, `user_id` (khi biết), `request_id` (ví dụ `c1`, `c2`, ... do CLI sinh), `connection_id`, `action` thuộc allowlist `C02`–`C21` và `result_code`. Dẫn chứng kiểm tự động đầy đủ:

   ```bash
   ctest --test-dir build/debug -R '^(audit\.unit|audit\.tcp|contract\.tcp)$' --output-on-failure
   ```

---

## 3. Ma trận bằng chứng nghiệm thu đầy đủ R01–R15 (20/20 điểm)

Toàn bộ tên mục CTest khớp trực tiếp với [CMakeLists.txt](CMakeLists.txt).

| ID & Tiêu chí | Điểm | Module nguồn `src/` | Lệnh giao thức | Test ID & mục CTest cụ thể | Trạng thái |
|---|---:|---|---|---|---|
| **R01** Xử lý truyền dòng | 1 | `protocol/frame.c`, `transport/frame_io.c`, `transport/tcp.c` | Khung v1 (4-byte BE + JSON UTF-8) | `TCP-01`, `U-01`, `CT-01` — `frame.unit`, `frame.tcp`, `frame.contract`, `transport.unit`, `transport.demo` | Đạt |
| **R02** I/O socket server | 2 | `transport/connection.c`, `transport/poll_server.c`, `transport/worker.c` | `C01` (`PING`) + đa kết nối | `TCP-02`, `U-02`, `U-03` — `transport.poll.unit`, `transport.poll.tcp`, `worker.unit`, `dispatcher.unit`, `ping.tcp`, `tcp.resilience` | Đạt |
| **R03** Đăng ký/quản lý tài khoản | 2 | `service/account.c`, `repository/account.c`, `protocol/account.c`, `server/account_dispatch.c` | `C02` (`AUTH.REGISTER`), `C06` (`ACCOUNT.ME`) | `AUTH-01`, `U-05` — `account.unit`, `account.tcp`, `contract.tcp` | Đạt |
| **R04** Đăng nhập/quản lý phiên | 2 | `service/session.c`, `service/auth_rate.c`, `repository/session.c`, `protocol/account.c` | `C03` (`AUTH.LOGIN`), `C04` (`AUTH.RESUME`), `C05` (`AUTH.LOGOUT`) | `AUTH-02`, `U-05`, `E2E-02` — `session.unit`, `session.tcp`, `cli.e2e`, `contract.tcp` | Đạt |
| **R05** Lấy danh sách địa điểm | 1 | `service/place.c`, `repository/place.c`, `protocol/place.c` | `C07` (`PLACE.LIST`), `C08` (`PLACE.GET`) | `PLACE-01`, `ACL-01`, `U-06` — `place.unit`, `place.tcp`, `contract.tcp` | Đạt |
| **R06** Lưu địa điểm | 2 | `service/place.c`, `repository/place.c`, `service/share.c`, `repository/share.c` | `C09` (`PLACE.CREATE`), `C21` (`SHARE.SAVE`) | `PLACE-02` (phần `OWN` & `SHARED`), `U-06`, `U-07` — `place.unit`, `place.tcp`, `share.unit`, `inbox_push.tcp`, `cli.e2e_w3`, `contract.tcp` | Đạt |
| **R07** Sửa địa điểm | 1 | `service/place.c`, `repository/place.c`, `protocol/place.c`, `client/session.c` | `C10` (`PLACE.UPDATE`) | `PLACE-03`, `U-06`, `U-09`, `E2E-02` — `place.unit`, `place.tcp`, `cli.unit`, `cli.e2e`, `contract.tcp` | Đạt |
| **R08** Xóa địa điểm | 1 | `service/place.c`, `repository/place.c`, `protocol/place.c`, `client/cache.c` | `C11` (`PLACE.DELETE`), `C12` (`SYNC.PULL`) | `PLACE-04`, `SYNC-01`, `U-06`, `E2E-02` — `place.unit`, `place.tcp`, `sync.tcp`, `cli.e2e`, `contract.tcp` | Đạt |
| **R09** Gửi lời mời kết bạn | 1 | `service/friend.c`, `repository/friend.c`, `protocol/friend.c` | `C13` (`FRIEND.REQUEST`), `C14` (`FRIEND.REQUESTS`) | `FR-01`, `U-07` — `friend.unit`, `friend.tcp`, `contract.tcp` | Đạt |
| **R10** Chấp nhận/từ chối | 1 | `service/friend.c`, `repository/friend.c`, `protocol/friend.c` | `C15` (`FRIEND.RESPOND`) | `FR-02`, `U-07` — `friend.unit`, `friend.tcp`, `cli.e2e_w3`, `contract.tcp` | Đạt |
| **R11** Hủy kết bạn | 1 | `service/friend.c`, `repository/friend.c`, `service/share.c` | `C16` (`FRIEND.REMOVE`) | `FR-03`, `U-07`, `E2E-01` — `friend.unit`, `friend.tcp`, `share.tcp`, `cli.e2e_w3`, `contract.tcp` | Đạt |
| **R12** Hiển thị danh sách bạn | 1 | `service/friend.c`, `repository/friend.c`, `client/session.c` | `C17` (`FRIEND.LIST`) | `FR-04`, `U-07`, `U-09` — `friend.unit`, `friend.tcp`, `cli.unit`, `cli.e2e_w3`, `contract.tcp` | Đạt |
| **R13** Tag bạn bè | 2 | `service/share.c`, `repository/share.c`, `protocol/share.c` | `C18` (`SHARE.TAG`) | `SH-01`, `U-07` — `share.unit`, `share.tcp`, `cli.e2e_w3`, `contract.tcp` | Đạt |
| **R14** Nhận danh sách được tag | 1 | `transport/poll_server.c`, `transport/connection.c`, `service/share.c`, `client/session.c`, `client/cache.c` | `C19` (`INBOX.LIST`), `C20` (`INBOX.ACK`), Event `TAGGED_PLACE` | `SH-02`, `CT-03`, `E2E-01` — `share.unit`, `connection.unit` (`transport.poll.unit`), `worker.unit`, `cli.unit`, `inbox_push.tcp`, `cli.e2e_w3`, `contract.tcp` | Đạt |
| **R15** Ghi log hoạt động | 1 | `service/audit.c`, `repository/account.c`, `server/account_dispatch.c` | Allowlist `C02`–`C21` (loại trừ `C01` `PING`) | `LOG-01`, `U-08` — `audit.unit`, `audit.tcp`, `errors.unit`, `contract.tcp` | Đạt |
| **Tổng** | **20** | **33 tệp `.c` dưới `src/`** | **21/21 lệnh `C01`–`C21`** | **39/39 mục CTest PASS** | **Đạt** |

---

## 4. Tổng hợp bằng chứng kiểm thử, Coverage & Đo tải TCP

### 4.1. Bộ CTest 39/39 (theo milestone `M1`–`M4` và loại kiểm thử)

Phân bố khớp trực tiếp với [CMakeLists.txt](CMakeLists.txt) (đã chạy trên clean checkout ở `D27`, **39/39 PASS**, `93,27` giây):

| Milestone / Nhãn | Tổng | Unit C | TCP / Contract / E2E Python | Config / Help / Startup | Load metrics + smoke |
|---|---:|---:|---:|---:|---:|
| **M1** (`w1`) | 17 | 7 (`config`, `transport`, `transport.poll`, `frame`, `worker`, `dispatcher`, `db`) | 5 (`transport.demo`, `frame.tcp`, `frame.contract`, `transport.poll.tcp`, `ping.tcp`) | 5 (`config.server`, `config.cli`, `config.server_help`, `config.cli_help`, `config.invalid_cli`) | 0 |
| **M2** (`w2`) | 9 | 4 (`account`, `session`, `place`, `cli`) | 5 (`account.tcp`, `session.tcp`, `place.tcp`, `sync.tcp`, `cli.e2e`) | 0 | 0 |
| **M3** (`w3`) | 9 | 3 (`friend`, `share`, `audit`) | 6 (`friend.tcp`, `share.tcp`, `inbox_push.tcp`, `audit.tcp`, `contract.tcp`, `cli.e2e_w3`) | 0 | 0 |
| **M4** (`w4`) | 4 | 1 (`errors`) | 1 (`tcp.resilience`) | 1 (`config.server_bad_db`) | 1 (`load.metrics`) |
| **Tổng** | **39** | **15** | **17** | **6** | **1** |

### 4.2. Coverage (`gcovr`) & ASan/UBSan

- **Line coverage (`build/final-cov`)**: **92,16%** (`5.029/5.457` dòng thực thi) — vượt ngưỡng yêu cầu **>90%**.
- **Function coverage**: **100,0%** (`365/365` hàm).
- **Branch coverage** (tham khảo): **77,6%** (`3.456/4.456` nhánh).
- **Kiểm kiểm kê tệp (`scripts/check_coverage_inventory.py`)**: Đủ **33/33** tệp `.c` sản xuất dưới `src/` (gồm cả `main.c`, worker và CLI).
- **ASan/UBSan (`build/final-asan`)**: **15/15** unit test C PASS (`3,14` giây), **0** memory leak, **0** undefined behavior.

### 4.3. Đo tải TCP thật trên bản `Release` (`seed=4062`)

- **Môi trường đo**: Ubuntu WSL2 (`Linux 6.6.87.2-microsoft-standard-WSL2 x86_64`), CPU `12th Gen Intel(R) Core(TM) i7-12700H` (20 cores), RAM `7.990.436 KiB`, DB SQLite trên `/tmp` (`ext4`), GCC `15.2.0`, Python `3.14.4`, `build_config=Release`, workload 45% `LIST` / 20% `GET` / 10% `CREATE` / 10% `UPDATE` / 5% `DELETE` / 10% `SYNC`, seed `4062` (250 user × 30 địa điểm chia đều 5 nhóm).

| Profile / Stage | Run ID | Clients | Thời lượng | Thành công | OK req/s | p50 (ms) | p95 (ms) | p99 (ms) | RSS max (KiB) | FD base→peak→final | DB | Kết quả |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---|---|
| `baseline-20` | `20261219T181708Z-baseline` | 20 | 60s | 358.238/358.238 (100,00%) | 5.970,6 | 3,28 | 4,41 | 4,98 | 11.360 | 13→33→13 | OK | **PASS** |
| `baseline-50` | `20261219T181708Z-baseline` | 50 | 60s | 356.109/356.109 (100,00%) | 5.935,1 | 8,31 | 10,29 | 11,50 | 11.520 | 13→63→13 | OK | **PASS** |
| `gate-100` | `20261219T182125Z-gate` | 100 | 180s | 1.017.643/1.017.643 (100,00%) | 5.653,6 | 17,50 | 20,97 | 23,03 | 11.680 | 13→113→13 | OK | **PASS** |
| `stress-200` | `20261219T182539Z-stress` | 200 | 180s | 1.125.495/1.125.495 (100,00%) | 6.252,7 | 31,95 | 37,32 | 39,69 | 11.840 | 13→213→13 | OK | **PASS** |
| `stress-200-recovery-20` | `20261219T182539Z-stress` | 20 | 30s | 179.805/179.805 (100,00%) | 5.993,4 | 3,26 | 4,39 | 4,96 | 11.840 | 13→33→13 | OK | **PASS** |

- **Đối chiếu ngưỡng `PLAN.md` §7**: `gate-100` đạt **5.653,6 req/s** (ngưỡng `>= 100`), **p95 = 20,97 ms** (ngưỡng `<= 500 ms`), **100,00%** (ngưỡng `>= 99%`). Sau `stress-200`, pha phục hồi `recovery-20` quay về đúng độ trễ `baseline-20` (`3,26 ms` p50 / `4,39 ms` p95) và FD trở lại đúng `13` (`0` rò FD).
- **Dữ liệu đo thô (lưu cục bộ ngoài Git)**:
  - `reports/load/baseline/20261219T181708Z-baseline/`
  - `reports/load/gate/20261219T182125Z-gate/`
  - `reports/load/stress/20261219T182539Z-stress/`
  - Mỗi thư mục chứa đủ `requests.jsonl`, `resources.csv`, `summary.json`, `report.md`.
- **Tái lập bài đo**:

  ```bash
  cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
  cmake --build build/release
  for profile in baseline gate stress; do
    python3 tests/load/run.py --server build/release/place_server --seed 4062 --profile "$profile" --output "reports/load/$profile"
  done
  ```

  Chi tiết tùy chọn, kiểm định `INVALID`/`FAIL`/`PASS` xem tại [RUNBOOK.md](RUNBOOK.md) (§5).

---

## 5. Giới hạn triển khai & Danh mục bàn giao

### 5.1. Giới hạn bản lab

Tóm tắt từ [RUNBOOK.md](RUNBOOK.md) (§7) và [PLAN.md](PLAN.md) (§1, §9):

- Giao thức TCP **plaintext** (chưa có TLS): mặc định bind `127.0.0.1`, chỉ dùng trên localhost hoặc mạng lab tin cậy với tài khoản thử nghiệm.
- Ngoài phạm vi bản lab: không có GUI, bản đồ, đổi mật khẩu, **không hỗ trợ ghi offline** (chỉ đọc cache RAM còn trong tiến trình, gắn nhãn `[OFFLINE/STALE]`).
- Bảng `change_log` và tombstone (`deleted_at`) được giữ nguyên (chưa có compaction) trong phạm vi học phần.
- Không lưu password, token, hash hoặc raw auth JSON vào log; giữ `build/`, `*.db*`, `reports/` và `docs/` ngoài Git.

### 5.2. Danh mục bàn giao trong repository

```text
CMakeLists.txt                   # Cấu hình build Linux/gnu11, target 5 tầng, 39 mục CTest
migrations/001_init.sql          # Lược đồ SQLite 8 bảng, index và PRAGMA user_version
src/                             # 33 tệp .c sản xuất (common, transport, protocol, service, repository, server, client)
scripts/check_coverage_inventory.py  # Kiểm kê đủ 33/33 tệp nguồn & gate line coverage >90%
tests/unit/                      # 15 unit test C
tests/tcp/                       # 17 TCP integration/contract/E2E test Python (+ echo_server.c)
tests/load/                      # Runner đo tải TCP asyncio, metrics và load.metrics
PLAN.md                          # Kế hoạch, kiến trúc, giao thức v1, rubric R01–R15 và checklist
PROGRESS.md                      # Nhật ký lịch sử toàn bộ các task D01–D28
RUNBOOK.md                       # Hướng dẫn biên dịch, vận hành CLI/server, CTest/coverage/tải và giới hạn
DEMO.md                          # Kịch bản demo, ma trận bằng chứng và tổng hợp nghiệm thu
```
