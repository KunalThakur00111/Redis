// Checks that the background sweep removes many expired keys quickly even when no client
// touches them, that every one is logged as exactly one "DEL key", and that they stay gone
// after a crash and restart.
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

constexpr int expiring = 20000;

int count_occurrences(const std::string& data, const std::string& needle) {
    int count = 0;
    for(auto at = data.find(needle); at != std::string::npos; at = data.find(needle, at + 1)) count++;
    return count;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        TEST_CHECK(argc >= 2);
        test::TemporaryDirectory directory;
        const std::string aof_path = directory.path() + "/data.aof";
        std::vector<std::string> options{"--aof", aof_path};
        options.insert(options.end(), argv + 2, argv + argc);

        {
            test::Server server(argv[1], options);
            std::string requests;
            for(int i = 0; i < expiring; i++){
                requests += test::request({"SET", "session:" + std::to_string(i), "v", "PX", "100"});
            }
            std::string expected_replies;
            for(int i = 0; i < expiring; i++) expected_replies += "+OK\r\n";
            TEST_CHECK(test::exchange(server.port(), requests) == expected_replies);
            TEST_CHECK(test::exchange_request(server.port(), {"SET", "keep", "v"}) == "+OK\r\n");
            TEST_CHECK(test::exchange_request(server.port(), {"SET", "later", "v", "PX", "600000"}) ==
                       "+OK\r\n");

            // Nobody touches the expiring keys: only the sweep can remove them. At 16 keys
            // per round (the old sweep) this took about 2 minutes on an idle server.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
            std::string size;
            // up to 10 s after the deadline: an unoptimized (Debug) server sweeps more slowly
            for(int attempt = 0; attempt < 200; attempt++){
                std::this_thread::sleep_until(deadline + std::chrono::milliseconds(50 * attempt));
                size = test::exchange_request(server.port(), {"DBSIZE"});
                if(size == ":2\r\n") break;
            }
            TEST_CHECK(size == ":2\r\n");

            // Each SET ... PX record starts with one DEL; each expiry adds exactly one more.
            std::ifstream file(aof_path, std::ios::binary);
            const std::string aof((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            TEST_CHECK(count_occurrences(aof, "$3\r\nDEL\r\n") == 2 * expiring + 2);

            server.stop();// SIGKILL, like a crash
        }
        {
            // The logged DELs keep them gone: the count is right at once, without waiting
            // for another sweep.
            test::Server server(argv[1], options);
            TEST_CHECK(test::exchange_request(server.port(), {"DBSIZE"}) == ":2\r\n");
            TEST_CHECK(test::exchange_request(server.port(), {"GET", "keep"}) == "$1\r\nv\r\n");
            TEST_CHECK(test::exchange_request(server.port(), {"EXISTS", "session:7"}) == ":0\r\n");
        }

        std::cout << "Expiry sweep test passed\n";
        return 0;
    } catch(const std::exception& error){
        std::cerr << error.what() << '\n';
        return 1;
    }
}
