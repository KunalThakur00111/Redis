cmake_minimum_required(VERSION 3.16)
project(redis_learning_server LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "This server currently supports Linux only")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(redis-server
    src/main.cpp
    src/net/server.cpp
    src/persistence/aof.cpp
    src/persistence/snapshot.cpp
    src/protocol/resp_parser.cpp
    src/protocol/resp_writer.cpp
    src/commands/command_handler.cpp
    src/commands/helpers.cpp
    src/commands/keys.cpp
    src/commands/strings.cpp
    src/commands/lists.cpp
    src/commands/hashes.cpp
    src/commands/sets.cpp
    src/commands/sorted_sets.cpp
    src/commands/bitmaps.cpp
    src/commands/hyperloglog.cpp
    src/commands/geo.cpp
    src/commands/glob_match.cpp
)
target_compile_options(redis-server PRIVATE -Wall -Wextra -Wpedantic)
find_package(Threads REQUIRED)
target_link_libraries(redis-server PRIVATE Threads::Threads)

include(CTest)
if(BUILD_TESTING)
    add_executable(resp-parser-test
        tests/resp_parser_test.cpp
        src/protocol/resp_parser.cpp
    )
    target_compile_options(resp-parser-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME resp-parser COMMAND resp-parser-test)

    add_executable(sorted-set-test tests/sorted_set_test.cpp)# the skiplist against a simple model
    target_compile_options(sorted-set-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME sorted-set COMMAND sorted-set-test)

    add_executable(key-table-test tests/key_table_test.cpp)# the keyspace table against std::unordered_map
    target_compile_options(key-table-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME key-table COMMAND key-table-test)

    add_executable(snapshot-test
        tests/snapshot_test.cpp
        src/persistence/snapshot.cpp
    )
    target_compile_options(snapshot-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME snapshot COMMAND snapshot-test)

    add_executable(aof-sync-test
        tests/aof_sync_test.cpp
        src/persistence/aof.cpp
        src/persistence/snapshot.cpp # aof.cpp's AOF rewrite encodes and saves a snapshot
        src/protocol/resp_parser.cpp
        src/protocol/resp_writer.cpp
        src/commands/command_handler.cpp
        src/commands/helpers.cpp
        src/commands/keys.cpp
        src/commands/strings.cpp
        src/commands/lists.cpp
        src/commands/hashes.cpp
        src/commands/sets.cpp
        src/commands/sorted_sets.cpp
        src/commands/bitmaps.cpp
        src/commands/hyperloglog.cpp
        src/commands/geo.cpp
        src/commands/glob_match.cpp
    )
    target_compile_options(aof-sync-test PRIVATE -Wall -Wextra -Wpedantic)
    target_link_libraries(aof-sync-test PRIVATE Threads::Threads)
    target_link_options(aof-sync-test PRIVATE -Wl,--wrap=fdatasync)
    add_test(NAME aof-sync COMMAND aof-sync-test)

    add_executable(command-table-test# every write command must survive a restart
        tests/command_table_test.cpp
        src/commands/command_handler.cpp
        src/commands/helpers.cpp
        src/commands/keys.cpp
        src/commands/strings.cpp
        src/commands/lists.cpp
        src/commands/hashes.cpp
        src/commands/sets.cpp
        src/commands/sorted_sets.cpp
        src/commands/bitmaps.cpp
        src/commands/hyperloglog.cpp
        src/commands/geo.cpp
        src/commands/glob_match.cpp
        src/protocol/resp_writer.cpp
    )
    target_compile_options(command-table-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME command-table COMMAND command-table-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME command-table-single-thread
        COMMAND command-table-test $<TARGET_FILE:redis-server> --io-threads 1)

    add_executable(socket-commands-test tests/socket_commands_test.cpp)
    add_executable(aof-restart-test
        tests/aof_restart_test.cpp
        src/persistence/snapshot.cpp
    )
    add_executable(aof-sigint-test tests/aof_sigint_test.cpp)
    add_executable(runtime-snapshot-test
        tests/runtime_snapshot_test.cpp
        src/persistence/snapshot.cpp
    )
    add_executable(io-threads-test tests/io_threads_test.cpp)
    add_executable(aof-rewrite-test tests/aof_rewrite_test.cpp)# background snapshot shrinks the AOF
    add_executable(aof-short-record-test tests/aof_short_record_test.cpp)# container writes logged as commands
    add_executable(big-reply-test tests/big_reply_test.cpp)# replies bigger than the output threshold
    add_executable(expiry-sweep-test tests/expiry_sweep_test.cpp)# many keys expiring at once
    add_executable(big-values-test tests/big_values_test.cpp)# Redis-sized values and commands
    add_executable(generic-keys-test tests/generic_keys_test.cpp)# TYPE, KEYS, SCAN, RENAME, COPY, FLUSHALL...
    add_executable(differential-ping-test tests/differential_ping_test.cpp)
    add_executable(io-threads-bench benchmarks/io_threads.cpp)
    add_executable(command-latency-bench benchmarks/command_latency.cpp)
    foreach(target socket-commands-test aof-restart-test aof-sigint-test runtime-snapshot-test io-threads-test aof-rewrite-test
                   aof-short-record-test big-reply-test expiry-sweep-test big-values-test generic-keys-test differential-ping-test io-threads-bench command-latency-bench)
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        target_link_libraries(${target} PRIVATE Threads::Threads)
    endforeach()

    add_test(NAME socket-commands
        COMMAND socket-commands-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME socket-commands-single-thread
        COMMAND socket-commands-test $<TARGET_FILE:redis-server> --io-threads 1)
    add_test(NAME aof-restart
        COMMAND aof-restart-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME aof-restart-everysec
        COMMAND aof-restart-test $<TARGET_FILE:redis-server> --aof-fsync everysec --io-threads 4)
    add_test(NAME aof-restart-always
        COMMAND aof-restart-test $<TARGET_FILE:redis-server> --aof-fsync always --io-threads 4)
    add_test(NAME aof-sigint
        COMMAND aof-sigint-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME runtime-snapshot
        COMMAND runtime-snapshot-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME runtime-snapshot-single-thread
        COMMAND runtime-snapshot-test $<TARGET_FILE:redis-server> --io-threads 1)
    add_test(NAME runtime-snapshot-always
        COMMAND runtime-snapshot-test $<TARGET_FILE:redis-server> --aof-fsync always --io-threads 4)
    add_test(NAME aof-restart-single-thread
        COMMAND aof-restart-test $<TARGET_FILE:redis-server> --io-threads 1)
    add_test(NAME aof-sigint-single-thread
        COMMAND aof-sigint-test $<TARGET_FILE:redis-server> --io-threads 1)
    add_test(NAME io-threads
        COMMAND io-threads-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME aof-rewrite
        COMMAND aof-rewrite-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME aof-rewrite-single-thread
        COMMAND aof-rewrite-test $<TARGET_FILE:redis-server> --io-threads 1)
    add_test(NAME aof-rewrite-always
        COMMAND aof-rewrite-test $<TARGET_FILE:redis-server> --aof-fsync always --io-threads 4)
    add_test(NAME aof-short-record
        COMMAND aof-short-record-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME aof-short-record-single-thread
        COMMAND aof-short-record-test $<TARGET_FILE:redis-server> --io-threads 1)
    add_test(NAME big-reply
        COMMAND big-reply-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME big-reply-single-thread
        COMMAND big-reply-test $<TARGET_FILE:redis-server> --io-threads 1)
    add_test(NAME expiry-sweep
        COMMAND expiry-sweep-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME expiry-sweep-single-thread
        COMMAND expiry-sweep-test $<TARGET_FILE:redis-server> --io-threads 1)
    add_test(NAME big-values
        COMMAND big-values-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME big-values-single-thread
        COMMAND big-values-test $<TARGET_FILE:redis-server> --io-threads 1)
    add_test(NAME generic-keys
        COMMAND generic-keys-test $<TARGET_FILE:redis-server> --io-threads 4)
    add_test(NAME generic-keys-single-thread
        COMMAND generic-keys-test $<TARGET_FILE:redis-server> --io-threads 1)
    # Random commands compared with a real Redis, then crash + restart checks. Only when
    # configured with -DREDIS_REFERENCE=/path/to/real/redis-server.
    if(REDIS_REFERENCE)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME differential-fuzz
            COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/differential_fuzz.py
                    $<TARGET_FILE:redis-server> ${REDIS_REFERENCE} --commands 20000 --restart-every 1000)
    endif()
endif()
