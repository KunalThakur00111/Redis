# Redis-compatible server (in progress)

A Linux-only C++17 in-memory server. It accepts RESP arrays of bulk
strings over TCP and currently supports `PING`, `ECHO`, `SET`, `MSET`, `GET`, `DEL`,
`EXISTS`, `DBSIZE`, `MGET`, `EXPIRE`, `PEXPIRE`, `EXPIREAT`, `PEXPIREAT`,
`TTL`, `PTTL`, `PERSIST`, `EXPIRETIME`, `PEXPIRETIME`, `GETDEL`, `INCR`, `DECR`,
`INCRBY`, `DECRBY`, `LPUSH`, `RPUSH`, `LPOP`, `RPOP`, `LRANGE`, `LLEN`,
`LINDEX`, `HSET`, `HGET`, `HDEL`, `HLEN`, `SADD`, `SREM`, `SISMEMBER`,
`SCARD`, `SMEMBERS`, `TYPE`, `KEYS`, `SCAN` (`MATCH`, `COUNT`, `TYPE`),
`RANDOMKEY`, `TOUCH`, `UNLINK`, `RENAME`, `RENAMENX`, `COPY`, `FLUSHALL`, and
`FLUSHDB`. There is one database (number 0), so `COPY ... DB n` accepts only 0.
`SET` supports `NX`, `XX`, `GET`, `KEEPTTL`, `EX`, `PX`, `EXAT`, and `PXAT`, in any
order.
Strings also have `APPEND`, `STRLEN`, `GETRANGE`, `SUBSTR`, `SETRANGE`, `GETSET`,
`GETEX`, `SETNX`, `SETEX`, `PSETEX`, `MSETNX`, `INCRBYFLOAT`, and `LCS`; lists
`LPUSHX`, `RPUSHX`, `LSET`, `LTRIM`, `LREM`, `LINSERT`, `LMOVE`, `RPOPLPUSH`,
`LMPOP`, and `LPOS`; hashes `HSETNX`, `HMSET`, `HMGET`, `HGETALL`, `HKEYS`, `HVALS`,
`HEXISTS`, `HSTRLEN`, `HINCRBY`, `HINCRBYFLOAT`, `HGETDEL`, `HRANDFIELD`, and
`HSCAN`; sets `SMISMEMBER`, `SMOVE`, `SPOP`, `SRANDMEMBER`, `SINTER`, `SUNION`,
`SDIFF`, `SINTERSTORE`, `SUNIONSTORE`, `SDIFFSTORE`, `SINTERCARD`, and `SSCAN`.
Bitmaps work on strings, as in Redis: `SETBIT`, `GETBIT`, `BITCOUNT` and `BITPOS`
(byte or `BIT` ranges), `BITOP` (`AND`, `OR`, `XOR`, `NOT`, `DIFF`, `DIFF1`, `ANDOR`,
`ONE`), and `BITFIELD` / `BITFIELD_RO` (`GET`, `SET`, `INCRBY`, `OVERFLOW WRAP|SAT|FAIL`).
HyperLogLog has `PFADD`, `PFCOUNT` and `PFMERGE`, in Redis's own byte format (sparse and
dense, `src/storage/hyperloglog.h`), so counts are exactly Redis's and a HyperLogLog
copied from Redis with `GET` / `SET` works here.
Geo commands keep positions in sorted sets, as in Redis: `GEOADD` (`NX`, `XX`, `CH`),
`GEOPOS`, `GEODIST`, `GEOHASH`, `GEOSEARCH`, `GEOSEARCHSTORE`, `GEORADIUS`,
`GEORADIUSBYMEMBER` (with `STORE` / `STOREDIST`), and their `_RO` forms
(`src/storage/geohash.h`). Results, distances and their order match Redis's.
Sorted sets have `ZADD` (`NX`, `XX`, `GT`, `LT`, `CH`, `INCR`), `ZINCRBY`, `ZREM`,
`ZCARD`, `ZSCORE`, `ZMSCORE`, `ZCOUNT`, `ZLEXCOUNT`, `ZRANK`, `ZREVRANK`, `ZRANGE`
(`BYSCORE`, `BYLEX`, `REV`, `LIMIT`, `WITHSCORES`), `ZRANGESTORE`, `ZREVRANGE`,
`ZRANGEBYSCORE`, `ZREVRANGEBYSCORE`, `ZRANGEBYLEX`, `ZREVRANGEBYLEX`,
`ZREMRANGEBYRANK`, `ZREMRANGEBYSCORE`, `ZREMRANGEBYLEX`, `ZPOPMIN`, `ZPOPMAX`,
`ZMPOP`, `ZRANDMEMBER`, `ZSCAN`, `ZUNION`, `ZINTER`, `ZDIFF`, `ZINTERCARD`,
`ZUNIONSTORE`, `ZINTERSTORE`, and `ZDIFFSTORE`. They are a skiplist plus a hash
table, as in Redis (`src/storage/sorted_set.h`), and scores print exactly as Redis
prints them (`src/storage/grisu.h`). A score of -0 is stored as 0, as Redis's
compact encoding for small sorted sets does.
`HSCAN`, `SSCAN` and `ZSCAN` return every match in one reply (cursor 0), which Redis
also does for small hashes and sets. The blocking commands (`BLPOP`, `BZPOPMIN`...) and
hash field expiry (`HEXPIRE`...) are not implemented yet.
`tests/differential_fuzz.py` compares random commands with a real Redis; configure
with `-DREDIS_REFERENCE=/path/to/redis-server` to run it as a ctest.
Data is shared between clients. By default it disappears when the process exits;
the optional append-only log described below restores it on restart.

## Compatibility target

Redis Open Source 8.2.9. Implement and compare RESP2 behavior first.

The three-month roadmap and interview guide are kept locally rather than in Git.

## Architecture

```text
TCP client
   │ RESP bytes
   ▼
net/server.cpp                 epoll loop, client input/output, socket I/O
   │ complete request                   ▲ encoded reply
   ▼                                    │
protocol/resp_parser.cpp       commands/command_handler.cpp
                                │                  │
                                ▼                  ▼
                       storage/database.h   protocol/resp_writer.cpp
```

The server uses Linux POSIX sockets and level-triggered `epoll` loops.
Accepted client sockets use `TCP_NODELAY` to avoid delayed small replies when
large pipelined requests arrive in pieces.
The parser, writer, commands, and database do not use socket types.
By default, the server picks its I/O threads from the CPUs it may run on: one
for 1 CPU, three for 2-4 CPUs, and four for more. With N > 1, the main thread
accepts connections and N - 1 workers each own an epoll loop and their assigned
client sockets.
Workers parse requests, execute commands, and send replies. One shared mutex
protects the database and AOF append, so commands execute one at a time and
each worker preserves reply order for its clients. The main thread runs active
expiry under the same mutex. The optional every-second AOF sync worker is
separate from the I/O workers. Use `--io-threads 1` to run the original single
epoll loop; `--io-threads N` supports 1 through 16 total I/O threads.

Each client has input and output byte buffers. A complete command is parsed,
run against the one shared database, and encoded into the output buffer.
Incomplete commands stay in the input buffer. Replies are sent only when the
socket is writable; a client that has finished sending can still receive its
queued replies before the connection closes.

## Build and run on Linux

CMake configuration and tests are included in the repository. A fresh clone
needs CMake 3.16 or newer and a C++17 compiler to build the server.

From this repository's root:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
./build/redis-server
# Or use a different port:
./build/redis-server --port 6380
# Or keep data in a log across restarts:
./build/redis-server --port 6380 --aof build/data.aof
# Or sync pending log writes approximately once per second:
./build/redis-server --port 6380 --aof build/data.aof --aof-fsync everysec
# Or override the automatic snapshot rules for a short local test:
./build/redis-server --port 6380 --aof build/data.aof --save 1:2
# Or use the single-thread comparison mode:
./build/redis-server --port 6380 --io-threads 1
```

By default the server listens on `127.0.0.1:6379`, meaning only programs on this
machine can connect. `--port` accepts a number from 1 to 65535.
To accept clients on other devices, add `--bind 0.0.0.0` (every IPv4 network
interface) or `--bind` with one of this machine's addresses; those clients then use
this Linux machine's network IP address. The server currently has no authentication,
so only do that on a network you trust. Ctrl+C (SIGINT) and
`kill` (SIGTERM) both exit through cleanup and attempt to sync pending AOF
writes before the process exits.
If the selected port is already occupied, stop the process using that port
before starting this one.

## Optional persistence

Pass `--aof path` to replay an existing log at startup and record later writes.
The parent directory must exist. The log stores length-framed RESP commands
describing each affected key's resulting value and absolute expiry deadline.
An incomplete final record is discarded on restart. This is a custom format,
not a Redis-compatible AOF file.

The default `--aof-fsync everysec` acknowledges after writing the record
and syncs pending writes approximately once per second in a background thread.
It reduces per-write latency but can lose recent acknowledged writes after an
operating-system crash or power failure. `--aof-fsync always` calls `fdatasync`
before acknowledging each logged write. Records are buffered in memory and
written with one `write()` (and, with `always`, one `fdatasync`) per event-loop
round; replies from that round are held until then and sent right after, so no
write is acknowledged before it is in the file. A background sync can still delay a
concurrent write to the same file. The log records a whole affected key after
a write. Old records are compacted by each runtime snapshot (below), but a
large value is still logged whole on every write to it.
With `--aof`, the server writes a snapshot to `<aof path>.snapshot` on a clean
shutdown and while running after 1 hour with 1 logged write, 5 minutes with
100 logged writes, or 1 minute with 10,000 logged writes. Each `--save`
`seconds:changes` option replaces the default rules; repeat it to set multiple
rules. Only one runtime snapshot is written at a time. The server `fork()`s a
child process, which sees a copy-on-write view of the database frozen at that
moment, so the command-execution mutex is held only for the `fork()` call. The
child writes a new, smaller AOF (`<aof path>.rewrite.tmp`) that rebuilds every
live key, followed by a checkpoint, plus the matching snapshot
(`<aof path>.snapshot.next`). When it exits, the server appends the records
logged since the fork, renames the new AOF over the old one, and then renames
the snapshot into place. The new AOF can recover everything on its own, so a
crash between the two renames is safe. A failed background save is reported and
retried after at least one minute; leftover temporary files are deleted at startup. Startup loads a valid snapshot, verifies its checkpoint
record in the AOF, and replays only later records. If the snapshot is missing,
invalid, or its checkpoint record does not match, startup replays the full AOF.
Startup fails if the AOF ends before a valid snapshot's saved checkpoint. The change thresholds count successfully appended AOF
records, including any no-op command logged as a resulting key state.
Future mutating commands must be added to the persistence command list. The log
has no checksum, so corruption inside an otherwise valid record may go undetected.

In another terminal, if `redis-cli` is installed:

```sh
redis-cli -h 127.0.0.1 -p 6379 PING
redis-cli -h 127.0.0.1 -p 6379 SET name Kunal
redis-cli -h 127.0.0.1 -p 6379 MSET city Delhi language C++
redis-cli -h 127.0.0.1 -p 6379 MGET name missing name
```

To run the parser and real TCP tests:

```sh
ctest --test-dir build --output-on-failure
```

The TCP tests start their own servers on temporary ports. The test clients are
C++ executables built by CMake; Python is not required for CTest.
The suite also runs socket, AOF restart, SIGINT, and concurrent-client tests
with four I/O threads. For pipelined PING, GET, SET, and INCR comparisons, run
`./build/io-threads-bench ./build/redis-server`; it reports throughput,
pipeline round-trip latency, and main-thread CPU use. Pass an optional value
size in bytes, such as `./build/io-threads-bench ./build/redis-server 8`,
and optionally a command name, such as
`./build/io-threads-bench ./build/redis-server 128 SET`.
To scan latency for every implemented command with 128-byte keys and values,
run `./build/command-latency-bench ./build/redis-server 128`. It compares one
and four I/O threads and reports p50, p95, p99, and the number of pipelines
taking at least 20 ms for each command and for all commands combined.
For single-command round trips, run
`./build/command-latency-bench ./build/redis-server 128 1 400`.
Results depend on the machine and workload.

## Optional comparison with Redis 8.2.9

The differential PING test compares raw RESP2 replies from this server and
Redis Open Source 8.2.9. The reference source and binaries live under the
ignored `build/reference/` directory. To prepare the reference server on Linux:

```sh
mkdir -p build/reference
curl -fL https://download.redis.io/releases/redis-8.2.9.tar.gz -o build/reference/redis-8.2.9.tar.gz
echo '531b314e5557ad76d941f605b3e3162ac61dc141f37c407e1f91fcfe17ea8c30  build/reference/redis-8.2.9.tar.gz' | sha256sum -c -
tar -xzf build/reference/redis-8.2.9.tar.gz -C build/reference
make -C build/reference/redis-8.2.9 -j2
```

After building this server with CMake, run:

```sh
./build/differential-ping-test ./build/redis-server build/reference/redis-8.2.9/src/redis-server
```

The differential test is separate from the default `ctest` suite because a
fresh clone does not contain the reference Redis binary.

## Learning checkpoints

1. Read `src/main.cpp`: it starts the server.
2. Read `src/net/server.cpp`: follow accept → receive → parse → execute → send.
3. Read `src/protocol/resp_parser.cpp`: it waits for a whole RESP command and
   records exactly how many bytes were consumed.
4. Read `src/commands/command_handler.cpp`: command names become ASCII
   uppercase, while keys and values keep their original bytes. The table there
   lists every command; each handler is in the file for its type
   (`keys.cpp`, `strings.cpp`, `lists.cpp`, ..., `geo.cpp`), and what they
   share is in `helpers.h`.
5. Read `src/protocol/resp_writer.cpp`: `MGET` forms an array from already
   encoded bulk strings and null bulk strings.
6. Run `ctest`, then try the `redis-cli` commands above.

The parser allows up to 1,048,576 arguments and a 512 MiB bulk string, as Redis
does. Each client has a 1 GiB pending-input limit, enough for one maximum bulk
string plus RESP framing; memory is used only as bytes arrive. An incomplete
request is not re-parsed when more bytes come: the parser continues where it
stopped (`ParseProgress`), so a huge command is parsed in linear time. Replies of any size are queued in full; once a client's queued
output reaches 64 MiB, the server pauses that client (runs none of its further
requests and stops reading it) until the output drains. The server closes a
client that exceeds the input limit or sends invalid RESP. The loop accepts at most 16 connections
and performs at most four successful reads per client event before handling
other ready events. Parallel command execution and full Redis compatibility
are future steps.
