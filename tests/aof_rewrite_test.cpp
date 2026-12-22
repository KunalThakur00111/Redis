// Checks that a background snapshot also shrinks the AOF, and that the data survives
// a crash afterwards, through both recovery paths:
//   fast path: snapshot + the AOF records after its checkpoint
//   slow path: no snapshot, so the whole (rewritten) AOF is replayed
#include "test_support.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

namespace {

// Send many commands on one connection, in chunks that stay under the server's
// 128 KiB input-buffer limit, and return how many replies matched `expected`.
int pipeline(std::uint16_t port, const std::string& command, int count,
             const std::string& expected_prefix) {
    int matched = 0;
    for(int done = 0; done < count; done += 500){
        std::string payload;
        const int batch = std::min(500, count - done);
        for(int i = 0; i < batch; i++) payload += command;
        const std::string replies = test::exchange(port, payload);
        std::size_t position = 0;
        while((position = replies.find(expected_prefix, position)) != std::string::npos){
            matched++;
            position += expected_prefix.size();
        }
    }
    return matched;
}

// Run the same reads against a restarted server and check every data type.
void check_data(std::uint16_t port, int expected_counter) {
    const std::string digits = std::to_string(expected_counter);
    TEST_CHECK(test::exchange_request(port, {"GET", "counter"}) ==
               "$" + std::to_string(digits.size()) + "\r\n" + digits + "\r\n");
    TEST_CHECK(test::exchange_request(port, {"LLEN", "list"}) == ":1500\r\n");
    // RPUSH in the rewrite must keep the order: first pushed element stays first.
    TEST_CHECK(test::exchange_request(port, {"LINDEX", "list", "0"}) == "$1\r\nx\r\n");
    TEST_CHECK(test::exchange_request(port, {"HGET", "hash", "field"}) == "$5\r\nvalue\r\n");
    TEST_CHECK(test::exchange_request(port, {"SISMEMBER", "set", "member"}) == ":1\r\n");
    // The expiry must survive as an absolute time, so the TTL is still positive.
    const std::string ttl = test::exchange_request(port, {"TTL", "expiring"});
    TEST_CHECK(ttl.size() > 1 && ttl[0] == ':' && ttl[1] != '-' && ttl != ":0\r\n");
    TEST_CHECK(test::exchange_request(port, {"GET", "after"}) == "$4\r\nlate\r\n");
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        TEST_CHECK(argc >= 2);
        test::TemporaryDirectory directory;
        const std::string aof_path = directory.path() + "/data.aof";
        const std::string snapshot_path = aof_path + ".snapshot";
        std::vector<std::string> options{"--aof", aof_path, "--save", "1:1"};
        options.insert(options.end(), argv + 2, argv + argc);

        int counter = 0;
        {
            test::Server server(argv[1], options);

            // 3000 INCRs on one key: 3000 AOF records, but only 1 key of real state.
            counter += pipeline(server.port(), test::request({"INCR", "counter"}), 3000, ":");
            TEST_CHECK(counter == 3000);
            TEST_CHECK(pipeline(server.port(), test::request({"RPUSH", "list", "x"}), 1500,
                                ":") == 1500);
            TEST_CHECK(test::exchange_request(server.port(), {"HSET", "hash", "field", "value"}) ==
                       ":1\r\n");
            TEST_CHECK(test::exchange_request(server.port(), {"SADD", "set", "member"}) == ":1\r\n");
            TEST_CHECK(test::exchange_request(server.port(),
                                              {"SET", "expiring", "v", "EX", "1000"}) == "+OK\r\n");

            const auto size_before = std::filesystem::file_size(aof_path);

            // Keep writing while we wait, so some INCRs land while the child is
            // working. Those must be copied into the new AOF by the parent.
            bool shrunk = false;
            for(int attempt = 0; attempt < 200 && !shrunk; attempt++){
                counter += pipeline(server.port(), test::request({"INCR", "counter"}), 20, ":");
                shrunk = std::filesystem::exists(snapshot_path) &&
                         std::filesystem::file_size(aof_path) < size_before / 2;
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            TEST_CHECK(shrunk);
            TEST_CHECK(!std::filesystem::exists(aof_path + ".rewrite.tmp"));
            TEST_CHECK(!std::filesystem::exists(aof_path + ".snapshot.next"));

            // A write after the switch must go to the new file.
            TEST_CHECK(test::exchange_request(server.port(), {"SET", "after", "late"}) == "+OK\r\n");
            counter += pipeline(server.port(), test::request({"INCR", "counter"}), 10, ":");

            server.stop();// SIGKILL: no shutdown snapshot, like a crash
        }

        // Fast path: snapshot + AOF tail.
        {
            test::Server server(argv[1], options);
            check_data(server.port(), counter);
            server.stop();
        }

        // Slow path: without the snapshot, the rewritten AOF alone must rebuild everything.
        std::filesystem::remove(snapshot_path);
        {
            test::Server server(argv[1], options);
            check_data(server.port(), counter);
        }

        std::cout << "AOF rewrite test passed\n";
        return 0;
    } catch(const std::exception& error){
        std::cerr << error.what() << '\n';
        return 1;
    }
}
