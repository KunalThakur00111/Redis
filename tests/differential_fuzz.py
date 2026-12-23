#!/usr/bin/env python3
"""
Differential fuzz test: sends the same random commands to this server and to a real
Redis, and requires the same replies. Then it crashes this server (SIGKILL), restarts it
from its AOF (and snapshot), and requires the same data as the real Redis still holds,
which checks that every write command is persisted correctly.

    python3 tests/differential_fuzz.py ./build/redis-server path/to/real/redis-server \
        [--commands 20000] [--seed 1] [--save]   # --save: background snapshots + rewrites

Replies whose order is unspecified (SMEMBERS, HGETALL, ...) are compared sorted, random
replies (SRANDMEMBER, HRANDFIELD) only by size, and positive TTLs only by sign.
"""
import argparse
import os
import random
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time


def encode(arguments):
    out = [b"*%d\r\n" % len(arguments)]
    for argument in arguments:
        data = argument if isinstance(argument, bytes) else str(argument).encode()
        out.append(b"$%d\r\n%s\r\n" % (len(data), data))
    return b"".join(out)


class Connection:
    def __init__(self, port):
        self.socket = socket.create_connection(("127.0.0.1", port))
        self.socket.settimeout(10)
        self.buffer = b""

    def _line(self):
        while b"\r\n" not in self.buffer:
            data = self.socket.recv(65536)
            if not data:
                raise ConnectionError("connection closed")
            self.buffer += data
        line, self.buffer = self.buffer.split(b"\r\n", 1)
        return line

    def _exact(self, size):
        while len(self.buffer) < size:
            data = self.socket.recv(65536)
            if not data:
                raise ConnectionError("connection closed")
            self.buffer += data
        data, self.buffer = self.buffer[:size], self.buffer[size:]
        return data

    def reply(self):
        line = self._line()
        kind, rest = line[:1], line[1:]
        if kind == b"+":
            return ("status", rest)
        if kind == b"-":
            return ("error", rest)
        if kind == b":":
            return int(rest)
        if kind == b"$":
            size = int(rest)
            if size < 0:
                return None
            data = self._exact(size + 2)
            return data[:-2]
        if kind == b"*":
            size = int(rest)
            if size < 0:
                return ("null-array",)
            return [self.reply() for _ in range(size)]
        raise ValueError("bad reply %r" % line)

    def call(self, *arguments):
        self.socket.sendall(encode(arguments))
        return self.reply()


def start(binary, port, arguments):
    process = subprocess.Popen([binary, "--port", str(port)] + arguments,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(200):
        try:
            return process, Connection(port)
        except OSError:
            time.sleep(0.02)
    process.kill()
    raise RuntimeError("%s did not start" % binary)


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


KEYS = ["k%d" % i for i in range(8)]
# Lex ranges (ZRANGEBYLEX...) are only defined when all members have the same score, so
# they get their own keys, which only ever hold score-0 members (or a string, or nothing).
LEX_KEYS = ["lex0", "lex1", "lex2", "lexstring", "lexmissing"]
ITEMS = ["a", "b", "c", "d", "e", "1", "2", "10", "-3", "x y", "", "\x00z"]
NUMBERS = ["0", "1", "-1", "2", "5", "-5", "100", "3.5", "-2.25", "1e3", "abc", "", "+1", "01",
           "9223372036854775807", "-9223372036854775808", "inf", "nan", " 1"]
SCORES = ["0", "1", "-1", "2", "2.5", "-3.5", "10", "1e3", "inf", "-inf", "+inf", "-0", "0x10", "abc", "nan", "",
          " 1", "1e400", ".5", "5.", "1.000001", "0.1", "-2.25"]
RANGE_ENDS = ["-inf", "+inf", "inf", "0", "1", "(1", "2", "(2", "2.5", "(-1", "-5", "10", "(", "", "abc", "nan", "+1",
              "1e400", "(inf", " 1", "0x1"]
LEX_ENDS = ["-", "+", "[a", "(a", "[c", "(c", "[e", "[", "(", "a", "+x", "[1", "(\x00z"]
UNORDERED = {"SMEMBERS", "SINTER", "SUNION", "SDIFF", "HGETALL", "HKEYS", "HVALS", "KEYS",
             "SPOP", "HSCAN", "SSCAN", "ZSCAN"}
RANDOM = {"SRANDMEMBER", "HRANDFIELD", "ZRANDMEMBER"}
TTL_LIKE = {"TTL", "PTTL", "EXPIRETIME", "PEXPIRETIME"}


def key():
    return random.choice(KEYS)


BIG = False  # --big: also many distinct members, so containers grow past Redis's compact encodings


def item():
    if BIG and random.random() < 0.7:
        return "m%03d" % random.randint(0, 600)
    return random.choice(ITEMS)


def number():
    return random.choice(NUMBERS) if random.random() < 0.3 else str(random.randint(-6, 6))


def some(generate, low=1, high=4):
    return [generate() for _ in range(random.randint(low, high))]


def future_seconds():
    return str(int(time.time()) + random.randint(1000, 100000))


def bit_offset(field=False):
    """A bit offset: mostly small, sometimes far (the string grows), sometimes invalid."""
    roll = random.random()
    if roll < 0.75:
        return str(random.randint(0, 40))
    if roll < 0.85:
        return str(random.randint(0, 3000))
    if field and roll < 0.92:
        return "#%d" % random.randint(0, 6)
    return random.choice(["-1", "x", "", "+1", "01", "4294967296", "9223372036854775807", "#", "#-1", "1.5"])


def bit_range():
    """BITCOUNT / BITPOS start, end and unit, in any combination Redis parses."""
    ends = lambda: str(random.randint(-20, 20)) if random.random() < 0.85 else random.choice(
        ["-9223372036854775808", "9223372036854775807", "x", "100000"])
    return random.choice([[], [ends()], [ends(), ends()], [ends(), ends(), random.choice(["BIT", "byte", "BYTE", "bit", "x"])]])


def bitfield_type():
    return random.choice(["u1", "u2", "u4", "u7", "u8", "i1", "i3", "i8", "i16", "u16", "i32", "u63", "i64", "u64",
                          "i0", "i65", "x8", "u", "", "i08", "u8\x00x"])


def bitfield_operation():
    kind = random.choice(["GET", "SET", "INCRBY", "OVERFLOW", "get", "incrby"])
    if kind.upper() == "OVERFLOW":
        return [kind, random.choice(["WRAP", "SAT", "FAIL", "fail", "sat", "x"])]
    operation = [kind, bitfield_type(), bit_offset(field=True)]
    if kind.upper() != "GET":
        operation.append(random.choice(["0", "1", "-1", "127", "128", "255", "256", "-128", "-129", "100000",
                                        "9223372036854775807", "-9223372036854775808", "x", str(random.randint(-300, 300))]))
    return operation


GEO_KEYS = ["geo0", "geo1", "geo2"]


def geo_key():
    return random.choice(GEO_KEYS) if random.random() < 0.8 else key()


def coordinate(limit):
    """A longitude (limit 180) or latitude (limit 85.05112878): often on a coarse grid, so
    many members share a position or a distance (ties must sort as in Redis)."""
    roll = random.random()
    if roll < 0.5:
        return str(random.randint(-4, 4) * random.choice([0.5, 1, 10]))
    if roll < 0.9:
        return "%.6f" % random.uniform(-limit, limit)
    return random.choice([str(limit), str(-limit), "180.0001", "85.06", "-85.05112878", "inf", "x", "", "1e400", "0x10"])


def geo_shape():
    distance = lambda: random.choice(["0", "1", "100", "500", "1000", "5000", "20000", "-1", "x", "1.5"])
    unit = lambda: random.choice(["m", "km", "KM", "ft", "mi", "yd"])
    origin = random.choice([["FROMMEMBER", item()], ["FROMLONLAT", coordinate(180), coordinate(85.05112878)],
                            ["FROMLONLAT", "0", "0"]])
    shape = random.choice([["BYRADIUS", distance(), unit()], ["BYBOX", distance(), distance(), unit()]])
    return origin + shape


def geo_options(store):
    options = [random.choice(["WITHDIST", "WITHHASH", "WITHCOORD", "withdist", "ASC", "DESC", "ANY"]) for _ in range(random.randint(0, 3))]
    if random.random() < 0.5:
        options += ["COUNT", random.choice(["1", "2", "3", "10", "0", "-1", "x"])]
    if store and random.random() < 0.3:
        options += [random.choice(["STORE", "STOREDIST"]), geo_key()]
    random.shuffle(options)
    return options


# Command generators. Each returns a list of arguments.
GENERATORS = {
    "SET": lambda: ["SET", key(), item()] + random.choice(
        [[], ["NX"], ["XX"], ["GET"], ["KEEPTTL"], ["EX", "1000"], ["PX", "100000"], ["EXAT", future_seconds()],
         ["GET", "XX"], ["NX", "GET"], ["EX", "0"], ["EX", "abc"], ["KEEPTTL", "EX", "5"], ["NX", "XX"], ["FOO"],
         ["EX"], ["PXAT", "1"]]),
    "GET": lambda: ["GET", key()],
    "APPEND": lambda: ["APPEND", key(), item()],
    "STRLEN": lambda: ["STRLEN", key()],
    "GETRANGE": lambda: [random.choice(["GETRANGE", "SUBSTR"]), key(), number(), number()],
    "SETRANGE": lambda: ["SETRANGE", key(), random.choice(["0", "1", "3", "-1", "x", "7"]), item()],
    "GETSET": lambda: ["GETSET", key(), item()],
    "GETEX": lambda: ["GETEX", key()] + random.choice(
        [[], ["PERSIST"], ["EX", "1000"], ["PX", "50000"], ["EXAT", future_seconds()], ["EX", "-1"], ["PERSIST", "EX", "1"],
         ["FOO"], ["EXAT", "1"]]),
    "SETNX": lambda: ["SETNX", key(), item()],
    "SETEX": lambda: [random.choice(["SETEX", "PSETEX"]), key(), random.choice(["1000", "0", "-1", "x", "100000"]), item()],
    "MSETNX": lambda: ["MSETNX"] + sum(([key(), item()] for _ in range(random.randint(1, 3))), []) +
                      (["odd"] if random.random() < 0.1 else []),
    "MSET": lambda: ["MSET"] + sum(([key(), item()] for _ in range(random.randint(1, 3))), []),
    "INCR": lambda: [random.choice(["INCR", "DECR"]), key()],
    "INCRBY": lambda: [random.choice(["INCRBY", "DECRBY"]), key(), number()],
    "INCRBYFLOAT": lambda: ["INCRBYFLOAT", key(), number()],
    "LCS": lambda: ["LCS", key(), key()] + random.choice(
        [[], ["LEN"], ["IDX"], ["IDX", "WITHMATCHLEN"], ["IDX", "MINMATCHLEN", "2"], ["LEN", "IDX"], ["FOO"],
         ["IDX", "MINMATCHLEN", "x"]]),
    "LPUSH": lambda: [random.choice(["LPUSH", "RPUSH"]), key()] + some(item),
    "PUSHX": lambda: [random.choice(["LPUSHX", "RPUSHX"]), key()] + some(item),
    "POP": lambda: [random.choice(["LPOP", "RPOP"]), key()] + random.choice([[], ["2"], ["0"], ["-1"]]),
    "LRANGE": lambda: ["LRANGE", key(), number(), number()],
    "LLEN": lambda: ["LLEN", key()],
    "LINDEX": lambda: ["LINDEX", key(), number()],
    # small indexes only: real Redis cuts LSET's index to 32 bits, so LSET k -9223372036854775808 x
    # sets element 0 there (a Redis bug this server does not copy; it replies "index out of range")
    "LSET": lambda: ["LSET", key(), random.choice(["0", "1", "-1", "2", "-3", "5", "x", "1.5"]), item()],
    "LTRIM": lambda: ["LTRIM", key(), number(), number()],
    "LREM": lambda: ["LREM", key(), number(), item()],
    "LINSERT": lambda: ["LINSERT", key(), random.choice(["BEFORE", "AFTER", "after", "MIDDLE"]), item(), item()],
    "LMOVE": lambda: ["LMOVE", key(), key(), random.choice(["LEFT", "RIGHT", "UP"]), random.choice(["LEFT", "right"])],
    "RPOPLPUSH": lambda: ["RPOPLPUSH", key(), key()],
    "LMPOP": lambda: (lambda keys: ["LMPOP", random.choice([str(len(keys)), "0", "x", str(len(keys) + 3)])] + keys +
                      [random.choice(["LEFT", "RIGHT", "MIDDLE"])] +
                      random.choice([[], ["COUNT", "2"], ["COUNT", "0"], ["COUNT"]]))(some(key, 1, 3)),
    "LPOS": lambda: ["LPOS", key(), item()] + random.choice(
        [[], ["RANK", "-1"], ["RANK", "2"], ["COUNT", "0"], ["COUNT", "2", "RANK", "-2"], ["MAXLEN", "3"], ["RANK", "0"],
         ["COUNT", "-1"], ["MAXLEN", "-1"], ["FOO"]]),
    "HSET": lambda: ["HSET", key()] + sum(([item(), item()] for _ in range(random.randint(1, 3))), []),
    "HMSET": lambda: ["HMSET", key()] + sum(([item(), item()] for _ in range(random.randint(1, 3))), []),
    "HSETNX": lambda: ["HSETNX", key(), item(), item()],
    "HGET": lambda: ["HGET", key(), item()],
    "HMGET": lambda: ["HMGET", key()] + some(item),
    "HDEL": lambda: ["HDEL", key()] + some(item),
    "HLEN": lambda: ["HLEN", key()],
    "HGETALL": lambda: [random.choice(["HGETALL", "HKEYS", "HVALS"]), key()],
    "HEXISTS": lambda: ["HEXISTS", key(), item()],
    "HSTRLEN": lambda: ["HSTRLEN", key(), item()],
    "HINCRBY": lambda: ["HINCRBY", key(), item(), number()],
    "HINCRBYFLOAT": lambda: ["HINCRBYFLOAT", key(), item(), number()],
    "HGETDEL": lambda: (lambda fields: ["HGETDEL", key(), random.choice(["FIELDS", "FIELDS", "fields", "F"]),
                                        random.choice([str(len(fields)), "0", str(len(fields) + 1), "x"])] + fields)(some(item)),
    "HRANDFIELD": lambda: ["HRANDFIELD", key()] + random.choice(
        [[], ["2"], ["-3"], ["0"], ["100"], ["2", "WITHVALUES"], ["-2", "withvalues"], ["1", "FOO"], ["x"]]),
    "HSCAN": lambda: ["HSCAN", key(), random.choice(["0", "0", "x"])] + random.choice(
        [[], ["MATCH", "*"], ["MATCH", "[a-c]"], ["COUNT", "100"], ["NOVALUES"], ["COUNT", "0"], ["FOO"]]),
    "SADD": lambda: [random.choice(["SADD", "SREM"]), key()] + some(item),
    "SISMEMBER": lambda: ["SISMEMBER", key(), item()],
    "SMISMEMBER": lambda: ["SMISMEMBER", key()] + some(item),
    "SCARD": lambda: [random.choice(["SCARD", "SMEMBERS"]), key()],
    "SMOVE": lambda: ["SMOVE", key(), key(), item()],
    "SPOP": lambda: ["SPOP", key()] + random.choice([["1000"], ["0"], ["-1"], ["x"], ["1", "2"]]),
    "SRANDMEMBER": lambda: ["SRANDMEMBER", key()] + random.choice([[], ["2"], ["-5"], ["0"], ["100"], ["x"], ["1", "2"]]),
    "SETOP": lambda: [random.choice(["SINTER", "SUNION", "SDIFF"])] + some(key, 1, 3),
    "SETSTORE": lambda: [random.choice(["SINTERSTORE", "SUNIONSTORE", "SDIFFSTORE"]), key()] + some(key, 1, 3),
    "SINTERCARD": lambda: (lambda keys: ["SINTERCARD", random.choice([str(len(keys)), "0", str(len(keys) + 2), "x"])] + keys +
                           random.choice([[], ["LIMIT", "1"], ["LIMIT", "0"], ["LIMIT", "-1"], ["FOO"]]))(some(key, 1, 3)),
    "SSCAN": lambda: ["SSCAN", key(), random.choice(["0", "0", "-1"])] + random.choice(
        [[], ["MATCH", "?"], ["COUNT", "5"], ["NOVALUES"], ["MATCH"]]),
    "DEL": lambda: [random.choice(["DEL", "UNLINK", "EXISTS", "TOUCH"])] + some(key),
    "TYPE": lambda: ["TYPE", key()],
    "EXPIRE": lambda: [random.choice(["EXPIRE", "PEXPIRE"]), key(), random.choice(["1000", "100000", "-1"])],
    "EXPIREAT": lambda: ["EXPIREAT", key(), random.choice([future_seconds(), "1"])],
    "PERSIST": lambda: ["PERSIST", key()],
    "TTL": lambda: [random.choice(sorted(TTL_LIKE)), key()],
    "RENAME": lambda: [random.choice(["RENAME", "RENAMENX"]), key(), key()],
    "COPY": lambda: ["COPY", key(), key()] + random.choice([[], ["REPLACE"]]),
    "GETDEL": lambda: ["GETDEL", key()],
    "ARITY": lambda: random.choice([["APPEND", "k1"], ["LSET", "k1", "0"], ["HGETDEL", "k1", "FIELDS"], ["SMOVE", "a", "b"],
                                    ["LCS", "k1"], ["GETEX"], ["HMSET", "k1", "f"], ["SINTERCARD", "1"]]),
    "FLUSH": lambda: [random.choice(["FLUSHALL", "FLUSHDB"])],
    # sorted sets
    "ZADD": lambda: ["ZADD", key()] + random.sample(["NX", "XX", "GT", "LT", "CH", "INCR", "nx", "ch"], random.choice([0, 0, 0, 1, 1, 2])) +
                    sum(([random.choice(SCORES) if random.random() < 0.3 else str(random.randint(-5, 5)), item()]
                         for _ in range(random.randint(1, 3))), []) + (["x"] if random.random() < 0.05 else []),
    "ZINCRBY": lambda: ["ZINCRBY", key(), random.choice(SCORES) if random.random() < 0.3 else str(random.randint(-5, 5)), item()],
    "ZREM": lambda: ["ZREM", key()] + some(item),
    "ZCARD": lambda: [random.choice(["ZCARD", "ZSCORE", "ZRANK", "ZREVRANK"]), key()] + ([] if random.random() < 0.2 else [item()]) +
                     (random.choice([["WITHSCORE"], ["withscore"], ["x"], ["WITHSCORE", "x"]]) if random.random() < 0.2 else []),
    "ZMSCORE": lambda: ["ZMSCORE", key()] + some(item),
    "ZCOUNT": lambda: ["ZCOUNT", key(), random.choice(RANGE_ENDS), random.choice(RANGE_ENDS)],
    "ZLEXCOUNT": lambda: ["ZLEXCOUNT", random.choice(LEX_KEYS), random.choice(LEX_ENDS), random.choice(LEX_ENDS)],
    "LEXADD": lambda: ["ZADD", random.choice(LEX_KEYS[:3])] + sum((["0", item()] for _ in range(random.randint(1, 30 if BIG else 3))), []),
    "LEXSTRING": lambda: ["SET", "lexstring", item()],
    "LEXREM": lambda: [random.choice(["ZREM", "ZSCORE", "ZRANK"]), random.choice(LEX_KEYS[:3]), item()],
    "ZRANGE_OPTS": lambda: (lambda kind: [random.choice(["ZRANGE", "ZRANGE", "ZRANGESTORE"])] +
                            ([(random.choice(LEX_KEYS[:3]) if kind == 2 else key())] if random.random() < 0.4 else []) +
                            [random.choice(LEX_KEYS) if kind == 2 else key()] +
                            ([number(), number()] if kind == 0 else [random.choice(RANGE_ENDS), random.choice(RANGE_ENDS)] if kind == 1
                             else [random.choice(LEX_ENDS), random.choice(LEX_ENDS)]) +
                            sum(random.sample([[["BYSCORE"], ["BYLEX"]][min(kind, 2) - 1] if kind else [], ["REV"], ["WITHSCORES"],
                                               ["LIMIT", random.choice(["0", "1", "-1", "2", "x"]), random.choice(["1", "2", "-1", "0", "-5"])],
                                               ["LIMIT"], ["BYSCORE"]], random.choice([1, 2, 2, 3, 3])), []))(random.randint(0, 2)),
    "ZOLDRANGE": lambda: (lambda name: [name, random.choice(LEX_KEYS) if "LEX" in name else key()] +
                          ([number(), number()] if name == "ZREVRANGE" else
                           [random.choice(RANGE_ENDS), random.choice(RANGE_ENDS)] if "SCORE" in name else
                           [random.choice(LEX_ENDS), random.choice(LEX_ENDS)]) +
                          random.choice([[], ["WITHSCORES"], ["LIMIT", "0", "2"], ["LIMIT", "1", "-1"], ["REV"], ["BYSCORE"], ["LIMIT", "1"]]))(
        random.choice(["ZREVRANGE", "ZRANGEBYSCORE", "ZREVRANGEBYSCORE", "ZRANGEBYLEX", "ZREVRANGEBYLEX"])),
    "ZREMRANGE": lambda: (lambda name: [name, random.choice(LEX_KEYS) if "LEX" in name else key()] +
                          ([number(), number()] if name == "ZREMRANGEBYRANK" else
                           [random.choice(RANGE_ENDS), random.choice(RANGE_ENDS)] if "SCORE" in name else
                           [random.choice(LEX_ENDS), random.choice(LEX_ENDS)]))(
        random.choice(["ZREMRANGEBYRANK", "ZREMRANGEBYSCORE", "ZREMRANGEBYLEX"])),
    "ZPOP": lambda: [random.choice(["ZPOPMIN", "ZPOPMAX"]), key()] + random.choice([[], ["2"], ["0"], ["-1"], ["x"], ["100"], ["1", "2"]]),
    "ZMPOP": lambda: (lambda keys: ["ZMPOP", random.choice([str(len(keys)), "0", "x", str(len(keys) + 3)])] + keys +
                      [random.choice(["MIN", "MAX", "max", "MIDDLE"])] +
                      random.choice([[], ["COUNT", "2"], ["COUNT", "0"], ["COUNT"], ["COUNT", "100"]]))(some(key, 1, 3)),
    "ZRANDMEMBER": lambda: ["ZRANDMEMBER", key()] + random.choice(
        [[], ["2"], ["-3"], ["0"], ["100"], ["2", "WITHSCORES"], ["-2", "withscores"], ["1", "FOO"], ["x"]]),
    "ZSCAN": lambda: ["ZSCAN", key(), random.choice(["0", "0", "x"])] + random.choice(
        [[], ["MATCH", "*"], ["MATCH", "[a-c]"], ["COUNT", "100"], ["NOVALUES"], ["COUNT", "0"], ["FOO"]]),
    "ZSETOP": lambda: (lambda name, keys: [name] + ([key()] if name.endswith("STORE") else []) +
                       [random.choice([str(len(keys))] * 6 + ["0", "x", str(len(keys) + 2)])] + keys +
                       sum(random.sample([["WEIGHTS"] + [random.choice(["1", "2", "-1", "0", "0.5", "inf", "x"]) for _ in keys],
                                          ["AGGREGATE", random.choice(["SUM", "MIN", "max", "avg"])], ["WITHSCORES"],
                                          ["LIMIT", random.choice(["0", "1", "-1"])], ["FOO"]],
                                         random.choice([0, 0, 1, 1, 2])), []))(
        random.choice(["ZUNION", "ZINTER", "ZDIFF", "ZINTERCARD", "ZUNIONSTORE", "ZINTERSTORE", "ZDIFFSTORE"]), some(key, 1, 3)),
    "SETBIT": lambda: ["SETBIT", key(), bit_offset(), random.choice(["0", "1", "1", "2", "-1", "x", "01"])],
    "GETBIT": lambda: ["GETBIT", key(), bit_offset()],
    "BITCOUNT": lambda: ["BITCOUNT", key()] + bit_range(),
    "BITPOS": lambda: ["BITPOS", key(), random.choice(["0", "1", "1", "0", "2", "x"])] + bit_range()
                      + random.choice([[], [], [], ["x"]]),
    "BITOP": lambda: ["BITOP", random.choice(["AND", "or", "XOR", "NOT", "DIFF", "DIFF1", "ANDOR", "ONE", "NAND"]), key()]
                     + some(key, 1, 3),
    "BITFIELD": lambda: [random.choice(["BITFIELD", "BITFIELD", "BITFIELD_RO"]), key()]
                        + sum((bitfield_operation() for _ in range(random.randint(0, 4))), []),
    "PFADD": lambda: ["PFADD", key()] + some(lambda: item() if random.random() < 0.5 else "p%d" % random.randint(0, 5000), 0, 6)
                     + ["p%d" % random.randint(0, 5000) for _ in range(random.choice([0, 0, 0, 300, 3000]))],
    "PFCOUNT": lambda: ["PFCOUNT"] + some(key, 1, 3),
    "PFMERGE": lambda: ["PFMERGE", key()] + some(key, 0, 3),
    "GEOADD": lambda: ["GEOADD", geo_key()] + random.choice([[], [], ["NX"], ["XX"], ["CH"], ["NX", "XX"], ["GT"]])
                      + sum(([coordinate(180), coordinate(85.05112878), item()] for _ in range(random.randint(1, 6))), []),
    "GEOPOS": lambda: [random.choice(["GEOPOS", "GEOHASH"]), geo_key()] + some(item, 0, 3),
    "GEODIST": lambda: ["GEODIST", geo_key(), item(), item()] + random.choice([[], ["km"], ["MI"], ["ft"], ["x"], ["m", "m"]]),
    "GEOSEARCH": lambda: ["GEOSEARCH", geo_key()] + geo_shape() + geo_options(False),
    "GEOSEARCHSTORE": lambda: ["GEOSEARCHSTORE", geo_key(), geo_key()] + geo_shape() + geo_options(False)
                              + random.choice([[], ["STOREDIST"]]),
    "GEORADIUS": lambda: [random.choice(["GEORADIUS", "GEORADIUS_RO"]), geo_key(), coordinate(180), coordinate(85.05112878),
                          random.choice(["1", "500", "5000", "-1", "x"]), random.choice(["km", "m", "mi"])] + geo_options(True),
    "GEORADIUSBYMEMBER": lambda: [random.choice(["GEORADIUSBYMEMBER", "GEORADIUSBYMEMBER_RO"]), geo_key(), item(),
                                  random.choice(["1", "500", "5000", "-1", "x"]), random.choice(["km", "m", "mi"])] + geo_options(True),
}
WEIGHTS = {name: 1 for name in GENERATORS}
for name in ("SETBIT", "BITFIELD", "PFADD", "GEOADD"):
    WEIGHTS[name] = 2
WEIGHTS["FLUSH"] = 0.02


def without_negative_zero(reply):
    """Redis prints a score of -0 as "0" in small sorted sets but "-0" in big ones (its two
    encodings differ); this server always stores 0. --big runs compare them as equal."""
    if isinstance(reply, list):
        return [without_negative_zero(part) for part in reply]
    return b"0" if reply == b"-0" else reply


def normalize(command, reply):
    if BIG:
        reply = without_negative_zero(reply)
    name = command[0].upper()
    if name in RANDOM:
        if isinstance(reply, list):
            return ("random-array", len(reply))
        if isinstance(reply, bytes):
            return "random-bulk"
    if name in UNORDERED and isinstance(reply, list):
        if name in ("HSCAN", "SSCAN", "ZSCAN"):
            items = reply[1]
            if name != "SSCAN" and "NOVALUES" not in [a.upper() for a in command]:
                items = sorted(zip(items[0::2], items[1::2]))
            else:
                items = sorted(items)
            return ["cursor", items]
        if name == "HGETALL":
            return sorted(zip(reply[0::2], reply[1::2]))
        return sorted(reply, key=repr)
    if name in TTL_LIKE and isinstance(reply, int) and reply > 0:
        return "positive"
    return reply


def finish_scan(connection, command, reply):
    """This server answers HSCAN / SSCAN / ZSCAN in one reply (cursor 0); Redis does that
    only for small containers. For a big one, follow Redis's cursor to the end and merge
    the pages (an element may come twice in a Redis scan)."""
    name = command[0].upper()
    if name not in ("HSCAN", "SSCAN", "ZSCAN") or not isinstance(reply, list) or reply[0] == b"0":
        return reply
    paired = name != "SSCAN" and "NOVALUES" not in [a.upper() for a in command]
    seen = {}
    while True:
        items = reply[1]
        groups = zip(items[0::2], items[1::2]) if paired else ((item, None) for item in items)
        for element, value in groups:
            seen[element] = value
        if reply[0] == b"0":
            break
        reply = connection.call(command[0], command[1], reply[0], *command[3:])
    merged = []
    for element, value in seen.items():
        merged += [element, value] if paired else [element]
    return [b"0", merged]


def dump(connection):
    """Everything in the database, in a comparable form."""
    data = {}
    for name in sorted(connection.call("KEYS", "*")):
        kind = connection.call("TYPE", name)[1]
        if kind == b"string":
            value = connection.call("GET", name)
        elif kind == b"list":
            value = connection.call("LRANGE", name, "0", "-1")
        elif kind == b"hash":
            value = normalize(["HGETALL"], connection.call("HGETALL", name))
        elif kind == b"set":
            value = sorted(connection.call("SMEMBERS", name))
        elif kind == b"zset":
            value = normalize(["ZRANGE"], connection.call("ZRANGE", name, "0", "-1", "WITHSCORES"))
        else:
            value = kind
        expiry = connection.call("PEXPIRETIME", name)
        data[name] = (kind, value, "expires" if expiry > 0 else expiry)
    return data


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("ours")
    parser.add_argument("redis")
    parser.add_argument("--commands", type=int, default=20000)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--save", action="store_true", help="background snapshots + AOF rewrites during the run")
    parser.add_argument("--io-threads", default=None)
    parser.add_argument("--big", action="store_true",
                        help="many distinct members: sorted sets, hashes and sets grow to hundreds of elements")
    parser.add_argument("--restart-every", type=int, default=0,
                        help="also crash, restart and compare the data every N commands")
    arguments = parser.parse_args()
    random.seed(arguments.seed)
    global BIG
    BIG = arguments.big
    if BIG:
        GENERATORS["ZADDMANY"] = lambda: ["ZADD", key()] + sum(([str(random.randint(-50, 50) / random.choice([1, 2, 4])), item()]
                                                                 for _ in range(100)), [])
        WEIGHTS["ZADDMANY"] = 4

    directory = tempfile.mkdtemp(prefix="redis-fuzz-")
    our_options = ["--aof", os.path.join(directory, "data.aof")]
    if arguments.save:
        our_options += ["--save", "1:1"]
    if arguments.io_threads:
        our_options += ["--io-threads", arguments.io_threads]
    ours_process, ours = start(arguments.ours, free_port(), our_options)
    real_process, real = start(arguments.redis, free_port(),
                               ["--bind", "127.0.0.1", "--save", "", "--appendonly", "no"])
    names = list(GENERATORS)
    weights = [WEIGHTS[name] for name in names]
    failures = 0
    restarts = 0

    def crash_and_compare(when):
        nonlocal ours_process, ours, failures, restarts
        expected = dump(real)
        if dump(ours) != expected:
            print("data differs %s, before the restart" % when)
            failures += 1
        ours_process.send_signal(signal.SIGKILL)
        ours_process.wait()
        ours_process, ours = start(arguments.ours, free_port(), our_options)
        restarts += 1
        restored = dump(ours)
        if restored != expected:
            failures += 1
            print("data differs %s, after a crash + restart from the AOF:" % when)
            for name in sorted(set(restored) | set(expected)):
                if restored.get(name) != expected.get(name):
                    print("  %r ours %r real %r" % (name, restored.get(name), expected.get(name)))
        return len(expected)

    try:
        for step in range(arguments.commands):
            if arguments.restart_every and step and step % arguments.restart_every == 0 and failures == 0:
                crash_and_compare("at step %d" % step)
            command = GENERATORS[random.choices(names, weights)[0]]()
            try:
                our_reply = normalize(command, ours.call(*command))
            except ConnectionError:
                print("step %d: this server closed the connection (crashed?) on %r" % (step, command))
                raise
            real_reply = normalize(command, finish_scan(real, command, real.call(*command)))
            if our_reply != real_reply:
                failures += 1
                print("step %d: %r\n  ours: %r\n  real: %r" % (step, command, our_reply, real_reply))
                if failures >= 20:
                    break
                # resynchronise the two databases so one difference is reported once
                real.call("FLUSHALL")
                ours.call("FLUSHALL")
        if failures == 0:
            keys = crash_and_compare("at the end")
            if failures == 0:
                print("after %d crash + restarts: all data identical to real Redis (%d keys at the end)" % (restarts, keys))
    finally:
        ours_process.kill()
        real_process.kill()
        ours_process.wait()
        real_process.wait()
        shutil.rmtree(directory, ignore_errors=True)
    print("%d commands, %d differences" % (arguments.commands, failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
