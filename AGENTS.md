# AGENTS.md — Quy tắc làm việc (IT4062 — Thực hành Lập trình mạng)

Tệp này quy định các nguyên tắc bắt buộc mà AI agent phải tuân thủ trong dự án học phần **IT4062 — Thực hành Lập trình mạng** (ngôn ngữ C trên môi trường Linux/POSIX).

---

## Phần I — Nguyên tắc chung & Kỹ thuật Lập trình mạng

### 1. Bảo toàn tài nguyên gốc & thay đổi của người dùng

- `1-Chap1/` đến `4-Chap4/` là code mẫu môn học; `0-Docs/` và `1-Docs/` là tài liệu tham chiếu.
- **Không sửa đè** các bài mẫu, tài liệu tham chiếu và các thay đổi có sẵn của người dùng trừ khi được yêu cầu trực tiếp.
- Giữ binary, DB thử nghiệm và dữ liệu đo thô ngoài Git.

### 2. Luôn đọc codebase mẫu liên quan trước khi viết code

Trước khi thiết kế hoặc viết mã, **bắt buộc phải đọc trước các tệp mẫu tương ứng** trong repository để nắm đúng phong cách, cấu trúc và cách gọi hàm đã học:

| Yêu cầu / Chủ đề | Thư mục / tệp cần đọc trước |
|---|---|
| Chuỗi, file, thư mục (`scandir`, `stat`), `malloc`, `argc/argv`, bảng lệnh | `1-Chap1/` (`lab03`..`lab13`, `ex1`..`ex7`, đặc biệt `lab04`, `lab05`, `lab08`, `lab10`) |
| TCP cơ bản (Client/Server), Telnet, phân giải tên miền DNS | `2-Chap2/tcp_server.c`, `tcp_client.c`, `telnet_server.c`, `domain2ip.c` |
| UDP (`sendto`/`recvfrom`), truyền file / danh sách, chờ có hạn | `2-Chap2/udp_sender.c`, `udp_receiver.c`, `music_server.c`, `music_client.c`, `3-Chap3/udp_client.c` |
| Thứ tự byte mạng, truyền/ghi dở giữ offset | `3-Chap3/bt1_tuan3.c`, `3-Chap3/bt2_tuan3.c` |
| Non-blocking I/O (`ioctl`/`fcntl`) & Looping Server | `3-Chap3/L1-NonBlocking/non_blocking_server.c`, `3-Chap3/L2-LoopingServer/html.c` |
| Đa tiến trình (`fork`, `SIGCHLD`, `waitpid`, pipe IPC) | `3-Chap3/L3-MultiProcessing/forking_server.c`, `preforking_server.c`, `4-Chap4/L3-MultiProcessing/chatroom_ipc_server.c` |
| Đa luồng (`pthread`, `pthread_mutex`, đồng bộ, chatroom) | `3-Chap3/L4-MultiThreading/pthread_server.c`, `pthread_chatroom.c`, `4-Chap4/L4-MultiThreading/ban_ve.c` |
| Vào/ra trộn (`select`, `poll`, ghép `stdin`/socket) | `3-Chap3/L5-IOMultiPlexing/select_server.c`, `select_client.c`, `4-Chap4/chat_room_server.c` |
| Giao thức ứng dụng tự định nghĩa, server push & HTTP cơ bản | `4-Chap4/chat_server.c`, `4-Chap4/simple_http_server.c`, `4-Chap4/pthread_chatroom.c` |

- Chỉ đọc các tệp liên quan đến yêu cầu hiện tại, không cần đọc toàn bộ repo.
- Nếu bài làm có sẵn file khung (starter code) hoặc file dữ liệu mẫu, phải đọc kỹ toàn bộ trước khi chỉnh sửa.
- Dùng lại code mẫu môn học khi đáp ứng yêu cầu; ghi chú nguồn và chỉ bổ sung phần mẫu chưa có hoặc sửa phần mẫu chưa đáp ứng điều kiện. Quản lý socket bằng `int fd` và lời gọi `close()` trực tiếp.

### 3. Ưu tiên dùng các hàm, thư viện và mẫu đã học trong bài lab

- **Ưu tiên tối đa** các hàm hệ thống và thư viện chuẩn C đã xuất hiện trong bài lab:
  - **Socket cơ bản**: `socket`, `bind`, `listen`, `accept`, `connect`, `send`, `recv`, `sendto`, `recvfrom`, `close`, `setsockopt` (`SO_REUSEADDR`).
  - **Địa chỉ & DNS**: `struct sockaddr_in`, `htons`, `htonl`, `ntohs`, `INADDR_ANY`, `inet_addr`, `inet_ntoa`, `inet_ntop`, `getaddrinfo`, `freeaddrinfo`.
  - **Mô hình Server**:
    - Non-blocking: `ioctl(fd, FIONBIO, &mode)` (hoặc `fcntl` khi dùng với `poll()`).
    - Đa tiến trình: `fork`, `signal(SIGCHLD, ...)`, `waitpid(-1, NULL, WNOHANG)`.
    - Đa luồng: `pthread_create`, `pthread_detach`, `pthread_mutex_lock`, `pthread_mutex_unlock`.
    - I/O Multiplexing: `select`, `FD_ZERO`, `FD_SET`, `FD_ISSET`, `FD_CLR` và `poll` (dùng trong kiến trúc đồ án).
  - **Chuỗi, File, Thư mục, Hệ thống**: `fgets`, `sscanf`, `snprintf`, `sprintf`, `strstr`, `strcmp`, `strncmp`, `strtok_r`, `strcspn`, `memset`, `memcpy`, `fopen`, `fread`, `fwrite`, `fclose`, `scandir`, `system`.
- **Hạn chế đưa vào API/thư viện lạ** (như `epoll`, `libevent`, `libcurl`, C++ STL, hoặc framework ngoài) ngoài các thư viện đã thống nhất cho dự án (`json-c`, `sqlite3`, `OpenSSL::Crypto`), nếu các hàm trong bài lab đã giải quyết tốt yêu cầu.
- Chỉ dùng hàm/thư viện mới khi yêu cầu dự án bắt buộc hoặc bài toán không thể xử lý gọn bằng hàm cũ; khi đó phải giải thích ngắn gọn lý do sử dụng.

### 4. Checklist tránh lỗi kinh điển Lập trình mạng (bắt buộc)

Dù tham khảo code mẫu trong lab, **không được sao chép lại các bug tiềm ẩn trong lab**. Luôn đảm bảo:

1. **Tái sử dụng cổng ngay lập tức**: Dùng `setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt))` trước `bind()` để tránh lỗi `Address already in use` khi chạy test liên tục.
2. **Khởi tạo bộ nhớ & kiểm tra lỗi syscall**:
   - Dùng `memset(&addr, 0, sizeof(addr))` trước khi gán trường của `struct sockaddr_in`.
   - Kiểm tra giá trị trả về của `socket`, `bind`, `listen`, `accept`, `connect`, `fopen` và các syscall liên quan.
   - Kiểm tra `recv()` / `recvfrom()` trả về `<= 0` để phát hiện client ngắt kết nối hoặc lỗi, đóng socket và thoát vòng lặp / xóa khỏi danh sách (tránh vòng lặp vô hạn).
3. **Xử lý chuỗi nhận từ mạng an toàn**:
   - Luôn đọc tối đa `sizeof(buf) - 1` byte và gán `buf[n] = '\0'` trước khi dùng hàm chuỗi (`strcmp`, `strstr`, `sscanf`, `printf`).
   - Cắt `\r` và `\n` cuối dòng đúng cách (kiểm tra độ dài `> 0` trước khi truy cập `buf[len - 1]` để tránh truy cập ngoài mảng khi chuỗi rỗng).
4. **An toàn cho từng mô hình đồng thời**:
   - **`pthread`**: Cấp phát riêng `int *cfd = malloc(sizeof(int))` (hoặc truyền an toàn) khi gọi `pthread_create` và `free(cfd)` trong thread — **không** truyền `&client_socket` dùng chung trong vòng `while`. Bảo vệ dữ liệu dùng chung (danh sách client, biến đếm) bằng `pthread_mutex_t`.
   - **`select` / `poll`**: Khi client ngắt kết nối, phải `close()` **và xóa `fd` đó khỏi mảng client** để không đưa `fd` đã đóng vào `FD_SET` / `pollfd` ở vòng lặp sau; đồng thời cập nhật lại `max_fd` (với `select`).
   - **`fork`**: Đóng `listener` trong tiến trình con, đóng `client_fd` trong tiến trình cha, và đăng ký `SIGCHLD` gọi `while (waitpid(-1, NULL, WNOHANG) > 0);` để tránh tiến trình zombie.
5. **TCP là luồng byte (stream)**:
   - Không giả định 1 lần `recv()` nhận đủ toàn bộ thông điệp và 1 lần `send()` gửi hết toàn bộ buffer.
   - Đọc lặp đến khi gặp dấu kết thúc (`\n`, `\r\n\r\n`) hoặc đủ số byte (`Content-Length` / framing length), giữ offset khi gửi dở và giới hạn kích thước bộ đệm mỗi kết nối.

### 5. Môi trường Linux/POSIX & Chuẩn biên dịch

- Toàn bộ mã nguồn phải tương thích với **Linux / Ubuntu (WSL2)** theo chuẩn POSIX (không dùng `winsock2.h` hay API chỉ có trên Windows/macOS).
- Biên dịch bằng GCC chế độ `gnu11`, đảm bảo sạch cảnh báo với:
  ```bash
  gcc -std=gnu11 -Wall -Wextra -g <file>.c -o <output>
  ```
  (Thêm `-pthread` nếu dùng `pthread`, thêm `-lm` nếu dùng `math.h`; với đồ án dùng thêm CMake/CTest).
- Nếu có môi trường chạy lệnh, biên dịch và kiểm tra ngay sau khi viết xong để đảm bảo không lỗi cú pháp và không warning. Báo rõ lệnh đã chạy, kết quả thực tế và các bước chưa chạy (nếu có).

---

## Phần II — Quy tắc cho Đồ án ứng dụng (`src/`, `tests/`, `migrations/`)

### 1. Phạm vi & Cấu trúc

- Đọc `PLAN.md` và ma trận R01–R15 trước khi sửa ứng dụng. Làm đúng theo milestone được yêu cầu.
- Viết mã ứng dụng bằng C trong `src/`, test trong `tests/` và migration trong `migrations/`.
- Dùng Linux hoặc WSL2 Ubuntu, GCC `gnu11` và CMake/CTest. Unit test viết bằng C; Python dùng cho test TCP, báo cáo và đo tải.
- Với đề xuất mới vượt phạm vi task hoặc thay đổi cách đã thống nhất, giải thích vì sao đề xuất đó tốt hơn cho đồ án, hỏi người dùng và chờ xác nhận trước khi áp dụng.

### 2. Theo dõi trạng thái task (`PROGRESS.md`)

- Với mỗi task, trước khi bắt đầu triển khai, thêm một dòng `IN_PROGRESS` vào [PROGRESS.md](PROGRESS.md) với mã task và phạm vi dự kiến.
- Sau khi triển khai và kiểm tra, thêm dòng mới cùng mã với trạng thái `DONE`, hoặc `BLOCKED` nếu còn trở ngại.
- Ghi kết quả thực tế, kiểm tra đã chạy hoặc lý do chưa chạy, và việc còn lại nếu có. **Giữ cả dòng trước và sau** để theo dõi lịch sử.

### 3. Tài liệu phản biện (`docs/phan-bien/`)

- Trước khi đánh dấu `DONE`, tạo hoặc cập nhật `docs/phan-bien/<mã-task>.md`, dùng dấu `-` thay cho `/` trong tên tệp, như [D01-W1.md](docs/phan-bien/D01-W1.md).
- Dẫn link tệp phản biện trong dòng kết quả của `PROGRESS.md`.
- Viết bằng tiếng Việt để người làm đồ án có thể tự trình bày: mục đích, tệp cần đọc, luồng mã, lý do các quyết định chính, cách demo và kết quả kiểm tra thực tế.
- Thêm câu hỏi phản biện sát với mã và ghi rõ giới hạn của phần đã làm. Với task chỉ sửa tài liệu, giải thích phần thay đổi và cách kiểm tương ứng.

### 4. Kiến trúc & Quy tắc triển khai đồ án

- Dùng TCP POSIX trực tiếp và `poll()` non-blocking.
- Giữ framing 4 byte big-endian và JSON UTF-8 tối đa 64 KiB. Dùng `json-c` từ task triển khai JSON.
- Tách rõ các tầng: `transport`, `framing`, `dispatcher`, `service` và `repository`.
- Vòng `poll()` sở hữu socket. Đưa SQLite và băm mật khẩu sang worker hữu hạn. Kiểm lỗi syscall, giữ offset khi gửi dở và giới hạn bộ đệm mỗi kết nối.
- Lấy danh tính từ phiên server. Kiểm owner và friendship trước khi thay đổi. Ghi mutation và change-log hoặc inbox trong cùng transaction khi có liên quan.
- Giữ push tự động sau login, ACK idempotent và nguồn `SHARED/shared_by`. Client chỉ thay đổi dữ liệu khi online.
- Giữ password, token và payload xác thực ngoài log.
- Ưu tiên CLI và các yêu cầu chấm điểm. Giới hạn bản TCP plaintext ở localhost hoặc lab tin cậy.

### 5. Kiểm chứng đồ án

- Viết unit test cho module production thay đổi. Dùng TCP thật và DB tạm để kiểm giao thức, quyền, restart và push.
- Chạy CTest và xác minh line coverage toàn ứng dụng **>90%** bằng `gcovr` và script kiểm báo cáo trên Linux/WSL.
- Có một bài đo tải TCP tái lập được với nhiều mức kết nối đồng thời.
- Báo lệnh, kết quả thực tế và giới hạn đã xác minh. Ghi rõ test, coverage hoặc benchmark chưa chạy.
