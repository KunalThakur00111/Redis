// Checks the Redis-sized limits: values far over the old 64 KiB limit, commands with
// far more than the old 1024 arguments, that a huge command is parsed in linear time,
// that big values survive a crash, a background rewrite and a restart from the
// snapshot, that absurd lengths are still rejected at once, and that a client sending
// a big value slowly does not hold up other clients.
#include "test_support.h"

#include "../src/protocol/resp_parser.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

// Every byte value, including \0, \r and \n, so binary data is checked too.
std::string binary_value(std::size_t size, unsigned seed) {
    std::string value(size, '\0');
    unsigned state = seed;
    for(char& ch : value){
        state = state * 1103515245u + 12345u;
        ch = static_cast<char>(state >> 16);
    }
    return value;
}

std::string bulk(const std::string& value) {
    return "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
}

// A request with any number of arguments (test::request takes a fixed list).
std::string request(const std::vector<std::string>& arguments) {
    std::string result = "*" + std::to_string(arguments.size()) + "\r\n";
    for(const auto& argument : arguments) result += bulk(argument);
    return result;
}

std::string read_line(int fd) {
    std::string line;
    char ch;
    while(line.size() < 2 || line.compare(line.size() - 2, 2, "\r\n") != 0){
        ssize_t count = recv(fd, &ch, 1, 0);
        if(count < 0 && errno == EINTR) continue;
        if(count <= 0) throw std::runtime_error("connection closed before reply line");
        line.push_back(ch);
    }
    return line;
}

// Send a request on an open connection and read its reply: one line, or a bulk string.
std::string call(int fd, const std::string& payload) {
    test::send_all(fd, payload);
    std::string reply = read_line(fd);
    if(reply[0] == '$' && reply != "$-1\r\n")
        reply += test::read_exact(fd, std::stoul(reply.substr(1)) + 2);
    return reply;
}

std::string get(int fd, const std::string& key, std::size_t value_size) {
    test::send_all(fd, test::request({"GET", key}));
    const std::string header = read_line(fd);
    if(header == "$-1\r\n") return header;
    TEST_CHECK(header == "$" + std::to_string(value_size) + "\r\n");
    std::string value = test::read_exact(fd, value_size + 2);
    TEST_CHECK(value.substr(value_size) == "\r\n");
    value.resize(value_size);
    return value;
}

void check_persisted(std::uint16_t port, const std::string& big, const std::string& big2) {
    test::Fd connection = test::connect_to(port, 30);
    TEST_CHECK(get(connection.get(), "big", big.size()) == big);
    TEST_CHECK(get(connection.get(), "big2", big2.size()) == big2);
    TEST_CHECK(call(connection.get(), test::request({"LLEN", "biglist"})) == ":200000\r\n");
    TEST_CHECK(call(connection.get(), test::request({"LINDEX", "biglist", "123456"})) ==
               "$12\r\nitem-0123456\r\n");
}

std::string item(int i) {
    std::string digits = std::to_string(i);
    return "item-" + std::string(7 - digits.size(), '0') + digits;// always 12 bytes
}

// RPUSH key item(0) ... item(count - 1), built directly (a vector of a million strings
// would only slow the test down).
std::string rpush_items(const std::string& key, int count) {
    std::string payload = "*" + std::to_string(count + 2) + "\r\n$5\r\nRPUSH\r\n" + bulk(key);
    payload.reserve(payload.size() + static_cast<std::size_t>(count) * 19);
    for(int i = 0; i < count; i++) payload += "$12\r\n" + item(i) + "\r\n";
    return payload;
}

// The server answers PING on a new connection within half a second.
bool answers_ping(std::uint16_t port) {
    test::Fd other = test::connect_to(port, 1);
    const auto started = std::chrono::steady_clock::now();
    const bool pong = call(other.get(), test::request({"PING"})) == "+PONG\r\n";
    return pong && std::chrono::steady_clock::now() - started < std::chrono::milliseconds(500);
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        TEST_CHECK(argc >= 2);
        const std::vector<std::string> extra(argv + 2, argv + argc);
        test::TemporaryDirectory directory;
        const std::string aof_path = directory.path() + "/data.aof";
        std::vector<std::string> options{"--aof", aof_path, "--save", "1:1"};
        options.insert(options.end(), extra.begin(), extra.end());

        const std::string big = binary_value(10 * 1024 * 1024, 1);// 10 MiB
        const std::string big2 = binary_value(5 * 1024 * 1024 + 7, 2);
        {
            test::Server server(argv[1], options);
            test::Fd connection = test::connect_to(server.port(), 30);
            const int fd = connection.get();

            // 1. A 10 MiB binary value, and one just over the old 64 KiB limit.
            TEST_CHECK(call(fd, test::request({"SET", "big", big})) == "+OK\r\n");
            TEST_CHECK(get(fd, "big", big.size()) == big);
            const std::string just_over = binary_value(64 * 1024 + 1, 3);
            TEST_CHECK(call(fd, test::request({"SET", "just-over", just_over})) == "+OK\r\n");
            TEST_CHECK(get(fd, "just-over", just_over.size()) == just_over);

            // 2. Many arguments: MSET with 5000 keys (10001 arguments), RPUSH with 200000.
            std::vector<std::string> mset{"MSET"};
            for(int i = 0; i < 5000; i++){
                mset.push_back("m" + std::to_string(i));
                mset.push_back("v" + std::to_string(i));
            }
            TEST_CHECK(call(fd, request(mset)) == "+OK\r\n");
            TEST_CHECK(call(fd, test::request({"GET", "m4999"})) == "$5\r\nv4999\r\n");
            TEST_CHECK(call(fd, test::request({"DBSIZE"})) == ":5002\r\n");
            TEST_CHECK(call(fd, rpush_items("biglist", 200000)) == ":200000\r\n");

            // 3. Linear parsing: one RPUSH of a million elements (about 19 MB) arrives in
            //    hundreds of pieces. Re-parsing from the start after each piece took minutes.
            const auto started = std::chrono::steady_clock::now();
            TEST_CHECK(call(fd, rpush_items("million", 1000000)) == ":1000000\r\n");
            const double seconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - started).count();
            std::cout << "RPUSH of 1,000,000 elements took " << seconds << " s\n";
            TEST_CHECK(seconds < 10);
            TEST_CHECK(call(fd, test::request({"DEL", "million"})) == ":1\r\n");

            // 4. Absurd or too-big lengths are rejected at once, without waiting for data.
            const std::vector<std::pair<std::string, std::string>> bad{
                {"*1\r\n$99999999999\r\n", "-ERR Protocol error: Bulk string too large\r\n"},
                {"*1\r\n$" + std::to_string(protocol::max_bulk_length + 1) + "\r\n",
                 "-ERR Protocol error: Bulk string too large\r\n"},
                {"*99999999999\r\n", "-ERR Protocol error: Too many arguments\r\n"},
                {"*" + std::to_string(protocol::max_arguments + 1) + "\r\n",
                 "-ERR Protocol error: Too many arguments\r\n"},
                {"*1\r\n$12x", "-ERR Protocol error: invalid bulk length\r\n"},// no "\r\n" needed
            };
            for(const auto& [payload, reply] : bad){
                test::Fd bad_connection = test::connect_to(server.port(), 5);
                test::send_all(bad_connection.get(), payload);// no shutdown(): no EOF sent
                TEST_CHECK(test::read_to_eof(bad_connection.get()) == reply);
            }
            // The largest allowed length is accepted and simply waits for its bytes.
            test::Fd waiting = test::connect_to(server.port(), 1);
            test::send_all(waiting.get(), "*2\r\n$3\r\nGET\r\n$" +
                                          std::to_string(protocol::max_bulk_length) + "\r\n");
            char byte;
            TEST_CHECK(recv(waiting.get(), &byte, 1, 0) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
            TEST_CHECK(answers_ping(server.port()));

            // 5. A slow sender: half of a big SET, then a pause. Others are still served,
            //    and the SET completes once the rest arrives.
            const std::string slow = test::request({"SET", "big2", big2});
            test::Fd slow_connection = test::connect_to(server.port(), 30);
            test::send_all(slow_connection.get(), std::string_view(slow).substr(0, slow.size() / 2));
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            TEST_CHECK(answers_ping(server.port()));
            TEST_CHECK(call(fd, test::request({"EXISTS", "big2"})) == ":0\r\n");
            TEST_CHECK(call(slow_connection.get(), slow.substr(slow.size() / 2)) == "+OK\r\n");

            server.stop();// SIGKILL: a crash, so only the AOF has the data
        }

        // 6. Big values survive: AOF replay after a crash, a background snapshot + AOF
        //    rewrite, a restart from that snapshot, a clean shutdown, and finally a replay
        //    of the whole rewritten AOF without any snapshot.
        const std::string snapshot_path = aof_path + ".snapshot";
        {
            test::Server server(argv[1], options);
            check_persisted(server.port(), big, big2);
            const auto before = std::filesystem::exists(snapshot_path) ?
                std::filesystem::last_write_time(snapshot_path) : std::filesystem::file_time_type{};
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            TEST_CHECK(test::exchange_request(server.port(), {"SET", "touch", "1"}) == "+OK\r\n");
            bool rewritten = false;
            for(int attempt = 0; attempt < 200 && !rewritten; attempt++){
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                rewritten = std::filesystem::exists(snapshot_path) &&
                            std::filesystem::last_write_time(snapshot_path) > before &&
                            !std::filesystem::exists(aof_path + ".snapshot.next");
            }
            TEST_CHECK(rewritten);
            server.stop();
        }
        {
            test::Server server(argv[1], options);// snapshot + the AOF after its checkpoint
            check_persisted(server.port(), big, big2);
            server.interrupt();// clean shutdown: writes a final snapshot
        }
        {
            test::Server server(argv[1], options);
            check_persisted(server.port(), big, big2);
            server.interrupt();
        }
        std::filesystem::remove(snapshot_path);
        {
            test::Server server(argv[1], options);// the whole rewritten AOF is replayed
            check_persisted(server.port(), big, big2);
        }

        std::cout << "Big values test passed\n";
        return 0;
    } catch(const std::exception& error){
        std::cerr << error.what() << '\n';
        return 1;
    }
}
