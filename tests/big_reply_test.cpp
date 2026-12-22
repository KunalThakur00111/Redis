// Checks that a reply bigger than the 128 KiB output threshold arrives complete (alone,
// pipelined, and after the client half-closes), and that a client which stops reading is
// paused instead of making the server buffer every reply it asked for.
#include "test_support.h"

#include <sys/socket.h>

#include <chrono>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int items = 20000;

std::string item(int i) {
    std::string digits = std::to_string(i);
    return "item-" + std::string(5 - digits.size(), '0') + digits;// always 10 bytes
}

// RPUSH big item(first) ... item(first + count - 1)
std::string rpush_many(int first, int count) {
    std::string payload = "*" + std::to_string(count + 2) + "\r\n$5\r\nRPUSH\r\n$3\r\nbig\r\n";
    for(int i = first; i < first + count; i++) payload += "$10\r\n" + item(i) + "\r\n";
    return payload;
}

// The server's resident memory in KiB, from /proc/<pid>/status.
long resident_kib(pid_t pid) {
    std::ifstream status("/proc/" + std::to_string(pid) + "/status");
    std::string line;
    while(std::getline(status, line)){
        if(line.rfind("VmRSS:", 0) == 0) return std::stol(line.substr(6));
    }
    throw std::runtime_error("VmRSS not found");
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        TEST_CHECK(argc >= 2);
        std::vector<std::string> options(argv + 2, argv + argc);
        test::Server server(argv[1], options);

        for(int i = 0; i < items; i += 500){
            TEST_CHECK(test::exchange(server.port(), rpush_many(i, 500)) ==
                       ":" + std::to_string(i + 500) + "\r\n");
        }
        std::string expected = "*" + std::to_string(items) + "\r\n";
        for(int i = 0; i < items; i++) expected += "$10\r\n" + item(i) + "\r\n";
        TEST_CHECK(expected.size() > 128 * 1024);// about 340 KB
        const std::string lrange = test::request({"LRANGE", "big", "0", "-1"});

        // 1. One big reply. (exchange() half-closes, so the server has read EOF already.)
        TEST_CHECK(test::exchange(server.port(), lrange) == expected);

        // 2. 30 big replies pipelined on an open connection, then the connection still works.
        constexpr int pipelined = 30;
        std::string requests;
        for(int i = 0; i < pipelined; i++) requests += lrange;
        {
            test::Fd connection = test::connect_to(server.port());
            test::send_all(connection.get(), requests);
            for(int i = 0; i < pipelined; i++){
                TEST_CHECK(test::read_exact(connection.get(), expected.size()) == expected);
            }
            test::send_all(connection.get(), test::request({"PING"}));
            TEST_CHECK(test::read_exact(connection.get(), 7) == "+PONG\r\n");
        }

        // 3. The same, but the client half-closes first: every reply must still come.
        TEST_CHECK(test::exchange(server.port(), requests).size() == pipelined * expected.size());

        // 4. A client asks for 300 big replies (about 100 MB) and reads nothing.
        constexpr int unread = 300;
        const long memory_before = resident_kib(server.pid());
        test::Fd slow = test::connect_to(server.port(), 5);
        std::string many;
        for(int i = 0; i < unread; i++) many += lrange;
        test::send_all(slow.get(), many);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));

        // Paused, not buffering 100 MB; other clients are served meanwhile.
        const long growth_kib = resident_kib(server.pid()) - memory_before;
        TEST_CHECK(growth_kib < 32 * 1024);
        TEST_CHECK(test::exchange_request(server.port(), {"PING"}) == "+PONG\r\n");

        // When it finally reads, it gets every reply, complete and in order.
        for(int i = 0; i < unread; i++){
            TEST_CHECK(test::read_exact(slow.get(), expected.size()) == expected);
        }
        test::send_all(slow.get(), test::request({"PING"}));
        TEST_CHECK(test::read_exact(slow.get(), 7) == "+PONG\r\n");

        std::cout << "Big reply test passed (memory growth while paused: "
                  << growth_kib << " KiB)\n";
        return 0;
    } catch(const std::exception& error){
        std::cerr << error.what() << '\n';
        return 1;
    }
}
