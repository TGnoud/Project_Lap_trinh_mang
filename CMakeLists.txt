cmake_minimum_required(VERSION 3.22)
project(it4062_places LANGUAGES C)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Build this project on Linux or WSL2 Ubuntu.")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

include(CTest)
option(ENABLE_COVERAGE "Collect GCC/gcov coverage" OFF)
option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

if(ENABLE_COVERAGE AND ENABLE_SANITIZERS)
    message(FATAL_ERROR "Collect coverage and run sanitizers in separate builds.")
endif()

add_library(place_build_options INTERFACE)
target_compile_options(place_build_options INTERFACE -Wall -Wextra -Wpedantic)

if(ENABLE_COVERAGE)
    if(NOT CMAKE_C_COMPILER_ID STREQUAL "GNU")
        message(FATAL_ERROR "ENABLE_COVERAGE requires GCC and the matching gcov version.")
    endif()
    target_compile_options(place_build_options INTERFACE --coverage -O0 -g)
    target_link_options(place_build_options INTERFACE --coverage)
elseif(ENABLE_SANITIZERS)
    target_compile_options(place_build_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(place_build_options INTERFACE -fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)
find_package(json-c CONFIG REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)

add_library(place_common STATIC
    src/common/secure_zero.c
    src/common/types.c)
target_include_directories(place_common PUBLIC src)
target_link_libraries(place_common PUBLIC place_build_options)

add_library(place_frame STATIC src/protocol/frame.c)
target_include_directories(place_frame PUBLIC src)
target_link_libraries(place_frame PUBLIC place_build_options place_common PRIVATE json-c::json-c)

add_library(place_dispatcher STATIC src/protocol/dispatcher.c)
target_include_directories(place_dispatcher PUBLIC src)
target_link_libraries(place_dispatcher PUBLIC place_build_options place_frame json-c::json-c)

add_library(place_protocol STATIC
    src/protocol/account.c
    src/protocol/place.c
    src/protocol/friend.c
    src/protocol/share.c)
target_include_directories(place_protocol PUBLIC src)
target_link_libraries(place_protocol PUBLIC place_dispatcher place_common json-c::json-c)

add_library(place_config STATIC src/config.c)
target_include_directories(place_config PUBLIC src)
target_link_libraries(place_config PUBLIC place_build_options)

add_library(place_transport STATIC
    src/transport/tcp.c
    src/transport/frame_io.c
    src/transport/connection.c
    src/transport/poll_server.c
    src/transport/worker.c)
target_include_directories(place_transport PUBLIC src)
target_link_libraries(place_transport PUBLIC place_build_options place_frame place_common Threads::Threads)

add_library(place_repository STATIC
    src/repository/db.c src/repository/account.c src/repository/session.c src/repository/place.c
    src/repository/friend.c src/repository/share.c)
target_include_directories(place_repository PUBLIC src)
target_compile_definitions(place_repository PUBLIC
    PLACES_MIGRATIONS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/migrations")
target_link_libraries(place_repository PUBLIC place_build_options place_common SQLite::SQLite3)

add_library(place_service STATIC
    src/service/audit.c src/service/account.c src/service/session.c src/service/auth_rate.c
    src/service/place.c src/service/friend.c src/service/share.c)
target_include_directories(place_service PUBLIC src)
target_link_libraries(place_service PUBLIC place_repository OpenSSL::Crypto)

add_library(place_server_dispatch STATIC src/server/account_dispatch.c)
target_include_directories(place_server_dispatch PUBLIC src)
target_link_libraries(place_server_dispatch PUBLIC place_service place_protocol place_transport)

add_executable(place_server src/server/main.c)
target_link_libraries(place_server PRIVATE place_config place_server_dispatch)

add_library(place_client STATIC
    src/client/cache.c
    src/client/protocol.c
    src/client/session.c)
target_include_directories(place_client PUBLIC src)
target_link_libraries(place_client PUBLIC place_transport json-c::json-c OpenSSL::Crypto)

add_executable(place_cli src/client/main.c)
target_link_libraries(place_cli PRIVATE place_config place_client)

if(BUILD_TESTING)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)

    add_executable(place_echo_test_server tests/tcp/echo_server.c)
    target_link_libraries(place_echo_test_server PRIVATE place_config place_transport)

    add_executable(place_config_test tests/unit/config_test.c)
    target_link_libraries(place_config_test PRIVATE place_config)
    add_test(NAME config.unit COMMAND place_config_test)
    set_tests_properties(config.unit PROPERTIES LABELS "w1;unit")

    add_test(NAME config.server COMMAND place_server --check-config --port 0 --db sample.db)
    set_tests_properties(config.server PROPERTIES LABELS w1
        PASS_REGULAR_EXPRESSION "host=127[.]0[.]0[.]1 port=0 db=sample[.]db")
    add_test(NAME config.cli COMMAND place_cli --check-config --host localhost --port 8080)
    set_tests_properties(config.cli PROPERTIES LABELS w1
        PASS_REGULAR_EXPRESSION "host=localhost port=8080")

    add_test(NAME config.server_help COMMAND place_server --help)
    add_test(NAME config.cli_help COMMAND place_cli --help)
    set_tests_properties(config.server_help config.cli_help PROPERTIES LABELS w1)

    add_test(NAME config.invalid_cli COMMAND place_cli --check-config --port 0)
    set_tests_properties(config.invalid_cli PROPERTIES LABELS w1 WILL_FAIL TRUE)

    add_executable(place_transport_test tests/unit/tcp_test.c)
    target_link_libraries(place_transport_test PRIVATE place_transport)
    target_link_options(place_transport_test PRIVATE -Wl,--wrap=poll)
    add_test(NAME transport.unit COMMAND place_transport_test)
    set_tests_properties(transport.unit PROPERTIES LABELS "w1;unit" TIMEOUT 10)

    add_executable(place_connection_test tests/unit/connection_test.c)
    target_link_libraries(place_connection_test PRIVATE place_transport)
    target_link_options(place_connection_test PRIVATE -Wl,--wrap=recv -Wl,--wrap=send)
    add_test(NAME transport.poll.unit COMMAND place_connection_test)
    set_tests_properties(transport.poll.unit PROPERTIES LABELS "w1;unit" TIMEOUT 10)

    add_test(NAME transport.demo COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/socket_demo.py"
        "$<TARGET_FILE:place_server>" "$<TARGET_FILE:place_cli>")
    set_tests_properties(transport.demo PROPERTIES LABELS w1 TIMEOUT 20)

    add_executable(place_frame_test tests/unit/frame_test.c)
    target_link_libraries(place_frame_test PRIVATE place_frame)
    add_test(NAME frame.unit COMMAND place_frame_test)
    set_tests_properties(frame.unit PROPERTIES LABELS "w1;unit")

    add_test(NAME frame.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/framing_cases.py" tcp
        "$<TARGET_FILE:place_server>")
    add_test(NAME frame.contract COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/framing_cases.py" contract
        "$<TARGET_FILE:place_echo_test_server>")
    set_tests_properties(frame.tcp frame.contract PROPERTIES LABELS w1 TIMEOUT 30)

    add_test(NAME transport.poll.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/poll_cases.py"
        "$<TARGET_FILE:place_server>" "$<TARGET_FILE:place_echo_test_server>")
    set_tests_properties(transport.poll.tcp PROPERTIES LABELS w1 TIMEOUT 60)

    add_executable(place_worker_test tests/unit/worker_test.c)
    target_link_libraries(place_worker_test PRIVATE place_transport)
    add_test(NAME worker.unit COMMAND place_worker_test)
    set_tests_properties(worker.unit PROPERTIES LABELS "w1;unit" TIMEOUT 10)

    add_executable(place_dispatcher_test tests/unit/dispatcher_test.c)
    target_link_libraries(place_dispatcher_test PRIVATE place_dispatcher)
    target_compile_options(place_dispatcher_test PRIVATE -UNDEBUG)
    target_link_options(place_dispatcher_test PRIVATE -Wl,--wrap=time)
    add_test(NAME dispatcher.unit COMMAND place_dispatcher_test)
    set_tests_properties(dispatcher.unit PROPERTIES LABELS "w1;unit" TIMEOUT 10)

    add_test(NAME ping.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/ping_cases.py"
        "$<TARGET_FILE:place_server>" "$<TARGET_FILE:place_cli>")
    set_tests_properties(ping.tcp PROPERTIES LABELS w1 TIMEOUT 30)

    add_executable(place_db_test tests/unit/db_test.c)
    target_link_libraries(place_db_test PRIVATE place_repository)
    add_test(NAME db.unit COMMAND place_db_test)
    set_tests_properties(db.unit PROPERTIES LABELS "w1;unit" TIMEOUT 10)

    add_executable(place_account_test tests/unit/account_test.c)
    target_link_libraries(place_account_test PRIVATE place_server_dispatch)
    target_link_options(place_account_test PRIVATE -Wl,--wrap=RAND_bytes)
    add_test(NAME account.unit COMMAND place_account_test)
    set_tests_properties(account.unit PROPERTIES LABELS "w2;unit" TIMEOUT 15)

    add_test(NAME account.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/account_cases.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(account.tcp PROPERTIES LABELS w2 TIMEOUT 45)

    add_executable(place_session_test tests/unit/session_test.c)
    target_link_libraries(place_session_test PRIVATE place_service place_transport)
    target_link_options(place_session_test PRIVATE -Wl,--wrap=RAND_bytes)
    add_test(NAME session.unit COMMAND place_session_test)
    set_tests_properties(session.unit PROPERTIES LABELS "w2;unit" TIMEOUT 15)

    add_test(NAME session.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/session_cases.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(session.tcp PROPERTIES LABELS w2 TIMEOUT 120)

    add_executable(place_place_test tests/unit/place_test.c)
    target_link_libraries(place_place_test PRIVATE place_service place_protocol)
    add_test(NAME place.unit COMMAND place_place_test)
    set_tests_properties(place.unit PROPERTIES LABELS "w2;unit" TIMEOUT 15)

    add_test(NAME place.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/place_cases.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(place.tcp PROPERTIES LABELS w2 TIMEOUT 30)

    add_test(NAME sync.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/sync_cases.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(sync.tcp PROPERTIES LABELS w2 TIMEOUT 30)

    add_executable(place_cli_test tests/unit/cli_test.c)
    target_link_libraries(place_cli_test PRIVATE place_client)
    target_link_options(place_cli_test PRIVATE -Wl,--wrap=RAND_bytes)
    add_test(NAME cli.unit COMMAND place_cli_test)
    set_tests_properties(cli.unit PROPERTIES LABELS "w2;unit" TIMEOUT 15)

    add_test(NAME cli.e2e COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/e2e_cli_cases.py"
        "$<TARGET_FILE:place_server>" "$<TARGET_FILE:place_cli>")
    set_tests_properties(cli.e2e PROPERTIES LABELS w2 TIMEOUT 60)

    add_executable(place_friend_test tests/unit/friend_test.c)
    target_link_libraries(place_friend_test PRIVATE place_service place_protocol)
    add_test(NAME friend.unit COMMAND place_friend_test)
    set_tests_properties(friend.unit PROPERTIES LABELS "w3;unit" TIMEOUT 15)

    add_test(NAME friend.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/friend_cases.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(friend.tcp PROPERTIES LABELS w3 TIMEOUT 30)

    add_executable(place_share_test tests/unit/share_test.c)
    target_link_libraries(place_share_test PRIVATE place_service place_protocol)
    add_test(NAME share.unit COMMAND place_share_test)
    set_tests_properties(share.unit PROPERTIES LABELS "w3;unit" TIMEOUT 15)

    add_test(NAME share.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/share_cases.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(share.tcp PROPERTIES LABELS w3 TIMEOUT 30)

    add_test(NAME inbox_push.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/inbox_push_cases.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(inbox_push.tcp PROPERTIES LABELS w3 TIMEOUT 60)

    add_executable(place_audit_test tests/unit/audit_test.c)
    target_link_libraries(place_audit_test PRIVATE place_service)
    target_compile_options(place_audit_test PRIVATE -UNDEBUG)
    target_link_options(place_audit_test PRIVATE -Wl,--wrap=time)
    add_test(NAME audit.unit COMMAND place_audit_test)
    set_tests_properties(audit.unit PROPERTIES LABELS "w3;unit" TIMEOUT 15)

    add_test(NAME audit.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/audit_cases.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(audit.tcp PROPERTIES LABELS w3 TIMEOUT 45)

    add_test(NAME contract.tcp COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/contract_cases.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(contract.tcp PROPERTIES LABELS w3 TIMEOUT 45)

    add_test(NAME cli.e2e_w3 COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/e2e_w3_cases.py"
        "$<TARGET_FILE:place_server>" "$<TARGET_FILE:place_cli>")
    set_tests_properties(cli.e2e_w3 PROPERTIES LABELS w3 TIMEOUT 60)

    add_executable(place_error_paths_test tests/unit/error_paths_test.c)
    target_link_libraries(place_error_paths_test PRIVATE place_service)
    target_compile_options(place_error_paths_test PRIVATE -UNDEBUG)
    target_link_options(place_error_paths_test PRIVATE -Wl,--wrap=time)
    add_test(NAME errors.unit COMMAND place_error_paths_test)
    set_tests_properties(errors.unit PROPERTIES LABELS "w4;unit" TIMEOUT 15)

    add_test(NAME config.server_bad_db COMMAND place_server --port 0 --db /tmp)
    set_tests_properties(config.server_bad_db PROPERTIES LABELS w4 WILL_FAIL TRUE TIMEOUT 10)

    add_test(NAME tcp.resilience COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp/resilience_cases.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(tcp.resilience PROPERTIES LABELS w4 TIMEOUT 60)

    add_test(NAME load.metrics COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/load/test_metrics.py" "$<TARGET_FILE:place_server>")
    set_tests_properties(load.metrics PROPERTIES LABELS w4 TIMEOUT 45)
endif()
