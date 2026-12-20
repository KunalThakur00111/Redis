#include "test_support.h"
#include "../src/persistence/snapshot.h"
#include "../src/storage/database.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>

int main(int argc, char* argv[]) {
    try {
        TEST_CHECK(argc >= 2);
        test::TemporaryDirectory directory;
        const std::string aof_path = directory.path() + "/data.aof";
        const std::string snapshot_path = aof_path + ".snapshot";
        std::vector<std::string> options{"--aof", aof_path, "--save", "1:2"};
        options.insert(options.end(), argv + 2, argv + argc);

        {
            test::Server server(argv[1], options);
            TEST_CHECK(test::exchange_request(server.port(), {"SET", "first", "one"}) ==
                       "+OK\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(1200));
            TEST_CHECK(!std::filesystem::exists(snapshot_path));

            TEST_CHECK(test::exchange_request(server.port(), {"SET", "second", "two"}) ==
                       "+OK\r\n");
            bool saved = false;
            for(int attempt = 0; attempt < 100; attempt++){
                if(std::filesystem::exists(snapshot_path)){
                    saved = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            TEST_CHECK(saved);
            TEST_CHECK(test::exchange_request(server.port(), {"GET", "first"}) ==
                       "$3\r\none\r\n");
            TEST_CHECK(test::exchange_request(server.port(), {"SET", "later", "three"}) ==
                       "+OK\r\n");
            server.stop();
        }

        std::ifstream snapshot_file(snapshot_path, std::ios::binary);
        TEST_CHECK(static_cast<bool>(snapshot_file));
        const std::string snapshot_bytes(
            std::istreambuf_iterator<char>{snapshot_file},
            std::istreambuf_iterator<char>{});
        TEST_CHECK(!snapshot_file.bad());
        storage::Database restored;
        std::uint64_t offset = 0;
        std::string error;
        TEST_CHECK(persistence::decode_snapshot(snapshot_bytes, restored, offset, error));
        TEST_CHECK(restored.values.count("first") == 1);
        TEST_CHECK(restored.values.count("second") == 1);
        TEST_CHECK(restored.values.count("later") == 0);
        TEST_CHECK(offset < std::filesystem::file_size(aof_path));

        {
            std::fstream log(aof_path, std::ios::binary | std::ios::in | std::ios::out);
            TEST_CHECK(static_cast<bool>(log));
            for(int byte = 0; byte < 8; byte++) log.put(static_cast<char>(0xff));
            TEST_CHECK(static_cast<bool>(log));
        }

        {
            test::Server server(argv[1], options);
            TEST_CHECK(test::exchange_request(server.port(), {"GET", "first"}) ==
                       "$3\r\none\r\n");
            TEST_CHECK(test::exchange_request(server.port(), {"GET", "second"}) ==
                       "$3\r\ntwo\r\n");
            TEST_CHECK(test::exchange_request(server.port(), {"GET", "later"}) ==
                       "$5\r\nthree\r\n");
        }

        std::cout << "Runtime snapshot test passed\n";
        return 0;
    } catch(const std::exception& error){
        std::cerr << error.what() << '\n';
        return 1;
    }
}
