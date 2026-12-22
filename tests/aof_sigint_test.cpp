// Check that SIGINT and SIGTERM exit cleanly (exit code 0, shutdown snapshot saved) and
// that AOF data survives an immediate restart.
#include "test_support.h"

#include <filesystem>
#include <iostream>

int main(int argc, char* argv[]) {
    try {
        TEST_CHECK(argc >= 2);
        test::TemporaryDirectory directory;
        std::string aof_path = directory.path() + "/data.aof";
        std::vector<std::string> options{"--aof", aof_path};
        options.insert(options.end(), argv + 2, argv + argc);

        {
            test::Server server(argv[1], options);
            TEST_CHECK(test::exchange_request(server.port(), {"SET", "name", "Kunal"}) ==
                       "+OK\r\n");
            server.interrupt();
        }
        TEST_CHECK(std::filesystem::exists(aof_path + ".snapshot"));
        std::filesystem::remove(aof_path + ".snapshot");
        {
            test::Server server(argv[1], options);
            TEST_CHECK(test::exchange_request(server.port(), {"GET", "name"}) ==
                       "$5\r\nKunal\r\n");
            TEST_CHECK(test::exchange_request(server.port(), {"RPUSH", "list", "a", "b"}) ==
                       ":2\r\n");
            server.terminate();// SIGTERM, as sent by kill or systemctl stop
        }
        TEST_CHECK(std::filesystem::exists(aof_path + ".snapshot"));
        {
            test::Server server(argv[1], options);
            TEST_CHECK(test::exchange_request(server.port(), {"GET", "name"}) ==
                       "$5\r\nKunal\r\n");
            TEST_CHECK(test::exchange_request(server.port(), {"LRANGE", "list", "0", "-1"}) ==
                       "*2\r\n$1\r\na\r\n$1\r\nb\r\n");
        }
        std::cout << "AOF SIGINT/SIGTERM restart test passed\n";
        return 0;
    } catch(const std::exception& error){
        std::cerr << error.what() << '\n';
        return 1;
    }
}
