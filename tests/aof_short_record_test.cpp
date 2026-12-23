// Checks that LPUSH/RPUSH/LPOP/RPOP/HSET/HDEL/SADD/SREM on an existing key (with or
// without an expiry) are logged as the command itself (a few bytes, not the whole value),
// that every expiry is logged as one "DEL key", and that a restart still rebuilds exactly
// the same data: keys that must stay expired, keys that must survive, and their deadlines.
#include "test_support.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

// RPUSH key e0 e1 ... (count elements) as one request.
std::string rpush_many(const std::string& key, int first, int count) {
    std::string payload = "*" + std::to_string(count + 2) + "\r\n$5\r\nRPUSH\r\n$" +
                          std::to_string(key.size()) + "\r\n" + key + "\r\n";
    for(int i = first; i < first + count; i++){
        const std::string element = "element-" + std::to_string(i);
        payload += "$" + std::to_string(element.size()) + "\r\n" + element + "\r\n";
    }
    return payload;
}

// How many times "DEL key" appears in the AOF file.
int count_deletions(const std::string& aof_path, const std::string& key) {
    std::ifstream file(aof_path, std::ios::binary);
    const std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::string needle = "$3\r\nDEL\r\n$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
    int count = 0;
    for(auto at = data.find(needle); at != std::string::npos; at = data.find(needle, at + 1)) count++;
    return count;
}

bool positive(const std::string& integer_reply) {
    return integer_reply.size() > 3 && integer_reply[0] == ':' && integer_reply[1] != '-' &&
           integer_reply[1] != '0';
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        TEST_CHECK(argc >= 2);
        test::TemporaryDirectory directory;
        const std::string aof_path = directory.path() + "/data.aof";
        std::vector<std::string> options{"--aof", aof_path};
        options.insert(options.end(), argv + 2, argv + argc);
        std::string keep_deadline;// PEXPIRETIME of "keep" before the restart

        {
            test::Server server(argv[1], options);
            auto exchange = [&](std::initializer_list<std::string_view> args){
                return test::exchange_request(server.port(), args);
            };

            // A 2,000-element list, a 500-field hash and a 500-member set.
            TEST_CHECK(test::exchange(server.port(), rpush_many("list", 0, 1000)) == ":1000\r\n");
            TEST_CHECK(test::exchange(server.port(), rpush_many("list", 1000, 1000)) == ":2000\r\n");
            for(int i = 0; i < 500; i++){
                const std::string n = std::to_string(i);
                TEST_CHECK(exchange({"HSET", "hash", "field-" + n, "value-" + n}) == ":1\r\n");
                TEST_CHECK(exchange({"SADD", "set", "member-" + n}) == ":1\r\n");
            }

            // The hash and the set get an expiry: their writes must stay short too.
            TEST_CHECK(exchange({"PEXPIRE", "hash", "600000"}) == ":1\r\n");
            TEST_CHECK(exchange({"PEXPIRE", "set", "600000"}) == ":1\r\n");

            // 100 writes to each big key. With whole-value records the list alone would
            // add about 100 × 30 KB = 3 MB; as commands the 400 records stay small.
            const auto size_before = std::filesystem::file_size(aof_path);
            for(int i = 0; i < 100; i++){
                const std::string n = std::to_string(i);
                TEST_CHECK(exchange({"LPUSH", "list", "new-" + n}) == ":" + std::to_string(2001 + i) + "\r\n");
                TEST_CHECK(exchange({"HSET", "hash", "field-" + n, "changed-" + n}) == ":0\r\n");
                TEST_CHECK(exchange({"SADD", "set", "added-" + n}) == ":1\r\n");
                TEST_CHECK(exchange({"SREM", "set", "member-" + n}) == ":1\r\n");
            }
            TEST_CHECK(exchange({"RPOP", "list"}) == "$12\r\nelement-1999\r\n");
            TEST_CHECK(exchange({"LPOP", "list", "2"}) == "*2\r\n$6\r\nnew-99\r\n$6\r\nnew-98\r\n");
            TEST_CHECK(exchange({"HDEL", "hash", "field-499"}) == ":1\r\n");
            const auto growth = std::filesystem::file_size(aof_path) - size_before;
            TEST_CHECK(growth < 100 * 4 * 120);

            // Changing the deadline of a big key logs one short command (PEXPIREAT with the
            // absolute deadline, PERSIST, or DEL if the deadline already passed), not its
            // whole value: the 2,000-element list is about 40 KB, a 100 KB string too.
            TEST_CHECK(exchange({"SET", "big", std::string(100000, 'x')}) == "+OK\r\n");
            TEST_CHECK(exchange({"RPUSH", "doomed", "a"}) == ":1\r\n");
            const auto size_before_deadlines = std::filesystem::file_size(aof_path);
            TEST_CHECK(exchange({"EXPIRE", "list", "600"}) == ":1\r\n");
            TEST_CHECK(exchange({"PEXPIRE", "list", "600000"}) == ":1\r\n");
            TEST_CHECK(exchange({"PERSIST", "list"}) == ":1\r\n");
            TEST_CHECK(exchange({"PERSIST", "list"}) == ":0\r\n");
            TEST_CHECK(exchange({"EXPIREAT", "list", "4102444800"}) == ":1\r\n");
            TEST_CHECK(exchange({"PEXPIREAT", "list", "4102444800123"}) == ":1\r\n");
            TEST_CHECK(exchange({"EXPIRE", "missing", "600"}) == ":0\r\n");
            TEST_CHECK(exchange({"GETEX", "big", "EX", "600"}).size() > 100000);
            TEST_CHECK(exchange({"GETEX", "big", "PERSIST"}).size() > 100000);
            TEST_CHECK(exchange({"GETEX", "big"}).size() > 100000);
            TEST_CHECK(exchange({"GETEX", "big", "PXAT", "4102444800456"}).size() > 100000);
            TEST_CHECK(exchange({"GETEX", "missing", "EX", "600"}) == "$-1\r\n");
            TEST_CHECK(exchange({"EXPIRE", "doomed", "-1"}) == ":1\r\n");// deletes it
            TEST_CHECK(exchange({"PING"}) == "+PONG\r\n");// one more round, so the AOF is written
            TEST_CHECK(std::filesystem::file_size(aof_path) - size_before_deadlines < 14 * 80);

            // Pushed to after its expiry was set, then the server stops before the key
            // expires, so no "DEL short" is logged. The restart is after the deadline:
            // replay keeps the key, then it expires as usual and must not come back.
            TEST_CHECK(exchange({"RPUSH", "short", "a"}) == ":1\r\n");
            TEST_CHECK(exchange({"PEXPIRE", "short", "300"}) == ":1\r\n");
            TEST_CHECK(exchange({"RPUSH", "short", "b"}) == ":2\r\n");

            // Restart before the deadline: the new item is there, same deadline.
            TEST_CHECK(exchange({"RPUSH", "keep", "a"}) == ":1\r\n");
            TEST_CHECK(exchange({"PEXPIRE", "keep", "600000"}) == ":1\r\n");
            keep_deadline = exchange({"PEXPIRETIME", "keep"});
            TEST_CHECK(exchange({"LPUSH", "keep", "mango"}) == ":2\r\n");

            // The expiry is removed in between: the key survives the old deadline.
            TEST_CHECK(exchange({"RPUSH", "persisted", "a"}) == ":1\r\n");
            TEST_CHECK(exchange({"PEXPIRE", "persisted", "300"}) == ":1\r\n");
            TEST_CHECK(exchange({"RPUSH", "persisted", "b"}) == ":2\r\n");
            TEST_CHECK(exchange({"PERSIST", "persisted"}) == ":1\r\n");
            TEST_CHECK(exchange({"RPUSH", "persisted", "c"}) == ":3\r\n");

            // The expiry is moved later in between: the key survives the old deadline.
            TEST_CHECK(exchange({"RPUSH", "extended", "a"}) == ":1\r\n");
            TEST_CHECK(exchange({"PEXPIRE", "extended", "300"}) == ":1\r\n");
            TEST_CHECK(exchange({"RPUSH", "extended", "b"}) == ":2\r\n");
            TEST_CHECK(exchange({"PEXPIRE", "extended", "600000"}) == ":1\r\n");
            TEST_CHECK(exchange({"RPUSH", "extended", "c"}) == ":3\r\n");

            // A pop empties a key that had an expiry; the next push makes a new key
            // without one.
            TEST_CHECK(exchange({"RPUSH", "popped", "a"}) == ":1\r\n");
            TEST_CHECK(exchange({"PEXPIRE", "popped", "600000"}) == ":1\r\n");
            TEST_CHECK(exchange({"LPOP", "popped"}) == "$1\r\na\r\n");
            TEST_CHECK(exchange({"RPUSH", "popped", "z"}) == ":1\r\n");

            // Keys whose deadline passes while the server runs.
            TEST_CHECK(exchange({"RPUSH", "fruits", "cherry"}) == ":1\r\n");
            TEST_CHECK(exchange({"PEXPIRE", "fruits", "100"}) == ":1\r\n");
            TEST_CHECK(exchange({"SET", "read", "v", "PX", "100"}) == "+OK\r\n");
            TEST_CHECK(exchange({"SET", "swept", "v", "PX", "100"}) == "+OK\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            // The old list expired: this push must make a NEW list [mango] without an
            // expiry (the expiry's "DEL fruits" is logged before this push).
            TEST_CHECK(exchange({"LPUSH", "fruits", "mango"}) == ":1\r\n");
            TEST_CHECK(exchange({"GET", "read"}) == "$-1\r\n");
            // "swept" is never touched: the background sweep deletes it.
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            TEST_CHECK(exchange({"PING"}) == "+PONG\r\n");// one more round, so the AOF is written
            // Each SET record starts with one DEL; each expiry adds exactly one more.
            TEST_CHECK(count_deletions(aof_path, "read") == 2);
            TEST_CHECK(count_deletions(aof_path, "swept") == 2);

            server.stop();// SIGKILL: no shutdown snapshot, the AOF alone must rebuild everything
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));

        {
            test::Server server(argv[1], options);
            auto exchange = [&](std::initializer_list<std::string_view> args){
                return test::exchange_request(server.port(), args);
            };
            TEST_CHECK(exchange({"LLEN", "list"}) == ":2097\r\n");
            TEST_CHECK(exchange({"PEXPIRETIME", "list"}) == ":4102444800123\r\n");
            TEST_CHECK(exchange({"STRLEN", "big"}) == ":100000\r\n");
            TEST_CHECK(exchange({"PEXPIRETIME", "big"}) == ":4102444800456\r\n");
            TEST_CHECK(exchange({"EXISTS", "doomed"}) == ":0\r\n");
            TEST_CHECK(exchange({"LINDEX", "list", "0"}) == "$6\r\nnew-97\r\n");
            TEST_CHECK(exchange({"LINDEX", "list", "-1"}) == "$12\r\nelement-1998\r\n");
            TEST_CHECK(exchange({"HLEN", "hash"}) == ":499\r\n");
            TEST_CHECK(exchange({"HGET", "hash", "field-7"}) == "$9\r\nchanged-7\r\n");
            TEST_CHECK(exchange({"HGET", "hash", "field-300"}) == "$9\r\nvalue-300\r\n");
            TEST_CHECK(exchange({"SCARD", "set"}) == ":500\r\n");
            TEST_CHECK(exchange({"SISMEMBER", "set", "member-5"}) == ":0\r\n");
            TEST_CHECK(exchange({"SISMEMBER", "set", "added-5"}) == ":1\r\n");
            TEST_CHECK(positive(exchange({"PTTL", "hash"})));
            TEST_CHECK(positive(exchange({"PTTL", "set"})));
            TEST_CHECK(exchange({"EXISTS", "short"}) == ":0\r\n");
            TEST_CHECK(exchange({"LRANGE", "keep", "0", "-1"}) == "*2\r\n$5\r\nmango\r\n$1\r\na\r\n");
            TEST_CHECK(exchange({"PEXPIRETIME", "keep"}) == keep_deadline);
            TEST_CHECK(exchange({"LRANGE", "persisted", "0", "-1"}) ==
                       "*3\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n");
            TEST_CHECK(exchange({"PTTL", "persisted"}) == ":-1\r\n");
            TEST_CHECK(exchange({"LRANGE", "extended", "0", "-1"}) ==
                       "*3\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n");
            TEST_CHECK(positive(exchange({"PTTL", "extended"})));
            TEST_CHECK(exchange({"LRANGE", "popped", "0", "-1"}) == "*1\r\n$1\r\nz\r\n");
            TEST_CHECK(exchange({"PTTL", "popped"}) == ":-1\r\n");
            TEST_CHECK(exchange({"LRANGE", "fruits", "0", "-1"}) == "*1\r\n$5\r\nmango\r\n");
            TEST_CHECK(exchange({"PTTL", "fruits"}) == ":-1\r\n");
            TEST_CHECK(exchange({"EXISTS", "read"}) == ":0\r\n");
            TEST_CHECK(exchange({"EXISTS", "swept"}) == ":0\r\n");
        }

        std::cout << "AOF short record test passed\n";
        return 0;
    } catch(const std::exception& error){
        std::cerr << error.what() << '\n';
        return 1;
    }
}
