// Checks the generic key commands (TYPE, KEYS, SCAN, RANDOMKEY, TOUCH, UNLINK, RENAME,
// RENAMENX, COPY, FLUSHALL, FLUSHDB): replies, word for word as Redis 8.2.9 gives them,
// glob patterns, SCAN's guarantee while keys are added and removed, expired keys, and
// the AOF records of RENAME, COPY and FLUSHALL.
// Set REDIS_REFERENCE=/path/to/real/redis-server to also run the reply script and the
// glob patterns against real Redis and require the same answers.
#include "test_support.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace {

std::string request(const std::vector<std::string>& arguments) {
    std::string result = "*" + std::to_string(arguments.size()) + "\r\n";
    for(const auto& argument : arguments){
        result += "$" + std::to_string(argument.size()) + "\r\n" + argument + "\r\n";
    }
    return result;
}

std::string read_line(int fd) {
    std::string line;
    while(line.size() < 2 || line.compare(line.size() - 2, 2, "\r\n") != 0) line += test::read_exact(fd, 1);
    return line;
}

// One complete RESP reply, raw (arrays included).
std::string read_reply(int fd) {
    std::string reply = read_line(fd);
    if(reply[0] == '$' && reply != "$-1\r\n") reply += test::read_exact(fd, std::stoul(reply.substr(1)) + 2);
    if(reply[0] == '*'){
        const long count = std::stol(reply.substr(1));
        for(long i = 0; i < count; i++) reply += read_reply(fd);
    }
    return reply;
}

struct Client {
    test::Fd connection;
    explicit Client(std::uint16_t port) : connection(test::connect_to(port, 10)) {}
    std::string operator()(const std::vector<std::string>& arguments) {
        test::send_all(connection.get(), request(arguments));
        return read_reply(connection.get());
    }
};

// The bulk strings of a flat array reply, e.g. KEYS. Sorted: key order is unspecified.
std::vector<std::string> strings_of(const std::string& reply, std::size_t& position) {
    std::vector<std::string> result;
    const std::size_t line_end = reply.find("\r\n", position);
    const long count = std::stol(reply.substr(position + 1, line_end - position - 1));
    position = line_end + 2;
    for(long i = 0; i < count; i++){
        const std::size_t length_end = reply.find("\r\n", position);
        const std::size_t length = std::stoul(reply.substr(position + 1, length_end - position - 1));
        result.push_back(reply.substr(length_end + 2, length));
        position = length_end + 2 + length + 2;
    }
    return result;
}

std::vector<std::string> sorted_keys(const std::string& reply) {
    std::size_t position = 0;
    auto keys = strings_of(reply, position);
    std::sort(keys.begin(), keys.end());
    return keys;
}

// SCAN reply -> cursor and keys.
std::pair<std::string, std::vector<std::string>> scan_reply(const std::string& reply) {
    TEST_CHECK(reply.rfind("*2\r\n$", 0) == 0);
    std::size_t position = 4;
    const std::size_t length_end = reply.find("\r\n", position);
    const std::size_t length = std::stoul(reply.substr(position + 1, length_end - position - 1));
    std::string cursor = reply.substr(length_end + 2, length);
    position = length_end + 2 + length + 2;
    return {cursor, strings_of(reply, position)};
}

std::string join(const std::vector<std::string>& items) {
    std::string result;
    for(const auto& item : items) result += item + " ";
    return result;
}

// Command, reply as Redis 8.2.9 gives it (checked with REDIS_REFERENCE).
const std::vector<std::pair<std::vector<std::string>, std::string>> script{
    {{"SET", "s", "v"}, "+OK\r\n"},
    {{"RPUSH", "l", "a"}, ":1\r\n"},
    {{"HSET", "h", "f", "v"}, ":1\r\n"},
    {{"SADD", "st", "m"}, ":1\r\n"},
    {{"TYPE", "s"}, "+string\r\n"},
    {{"TYPE", "l"}, "+list\r\n"},
    {{"TYPE", "h"}, "+hash\r\n"},
    {{"TYPE", "st"}, "+set\r\n"},
    {{"type", "nope"}, "+none\r\n"},
    {{"TYPE"}, "-ERR wrong number of arguments for 'type' command\r\n"},
    {{"TYPE", "a", "b"}, "-ERR wrong number of arguments for 'type' command\r\n"},
    {{"KEYS"}, "-ERR wrong number of arguments for 'keys' command\r\n"},
    {{"KEYS", "s"}, "*1\r\n$1\r\ns\r\n"},
    {{"RENAME", "nope", "x"}, "-ERR no such key\r\n"},
    {{"RENAME", "s", "s"}, "+OK\r\n"},
    {{"RENAME", "s", "s2"}, "+OK\r\n"},
    {{"GET", "s2"}, "$1\r\nv\r\n"},
    {{"EXISTS", "s"}, ":0\r\n"},
    {{"RENAMENX", "s2", "s2"}, ":0\r\n"},
    {{"RENAMENX", "s2", "l"}, ":0\r\n"},
    {{"RENAMENX", "s2", "s"}, ":1\r\n"},
    {{"RENAMENX", "nope", "x"}, "-ERR no such key\r\n"},
    {{"RENAME", "a"}, "-ERR wrong number of arguments for 'rename' command\r\n"},
    {{"RENAME", "s", "l"}, "+OK\r\n"},// replaces a key of another type
    {{"TYPE", "l"}, "+string\r\n"},
    {{"RENAME", "l", "s"}, "+OK\r\n"},
    {{"SET", "ttl", "v", "EX", "1000"}, "+OK\r\n"},
    {{"RENAME", "ttl", "ttl2"}, "+OK\r\n"},
    {{"TTL", "ttl2"}, ":1000\r\n"},// the deadline moves with the value
    {{"COPY", "s", "s"}, "-ERR source and destination objects are the same\r\n"},
    {{"COPY", "nope", "x"}, ":0\r\n"},
    {{"COPY", "s", "c1"}, ":1\r\n"},
    {{"COPY", "s", "c1"}, ":0\r\n"},
    {{"COPY", "s", "c1", "REPLACE"}, ":1\r\n"},
    {{"COPY", "s", "c1", "DB", "0"}, ":0\r\n"},
    {{"COPY", "s", "c1", "DB", "99"}, "-ERR DB index is out of range\r\n"},
    {{"COPY", "s", "c1", "DB", "x"}, "-ERR value is not an integer or out of range\r\n"},
    {{"COPY", "s", "c1", "FOO"}, "-ERR syntax error\r\n"},
    {{"COPY", "s", "c1", "DB"}, "-ERR syntax error\r\n"},
    {{"COPY", "s", "c1", "replace", "REPLACE"}, ":1\r\n"},
    {{"COPY", "h", "h2"}, ":1\r\n"},
    {{"HSET", "h2", "g", "w"}, ":1\r\n"},// a real copy: changing it leaves the original alone
    {{"HLEN", "h"}, ":1\r\n"},
    {{"HLEN", "h2"}, ":2\r\n"},
    {{"COPY", "ttl2", "ttl3"}, ":1\r\n"},
    {{"TTL", "ttl3"}, ":1000\r\n"},
    {{"COPY"}, "-ERR wrong number of arguments for 'copy' command\r\n"},
    {{"UNLINK", "c1", "nope"}, ":1\r\n"},
    {{"UNLINK"}, "-ERR wrong number of arguments for 'unlink' command\r\n"},
    {{"TOUCH", "s", "st", "nope"}, ":2\r\n"},
    {{"TOUCH"}, "-ERR wrong number of arguments for 'touch' command\r\n"},
    {{"SCAN", "x"}, "-ERR invalid cursor\r\n"},
    {{"SCAN", "-1"}, "-ERR invalid cursor\r\n"},
    {{"SCAN", "18446744073709551616"}, "-ERR invalid cursor\r\n"},
    {{"SCAN", "0", "COUNT", "0"}, "-ERR syntax error\r\n"},
    {{"SCAN", "0", "COUNT", "-1"}, "-ERR syntax error\r\n"},
    {{"SCAN", "0", "COUNT", "x"}, "-ERR value is not an integer or out of range\r\n"},
    {{"SCAN", "0", "COUNT"}, "-ERR syntax error\r\n"},
    {{"SCAN", "0", "MATCH"}, "-ERR syntax error\r\n"},
    {{"SCAN", "0", "FOO", "bar"}, "-ERR syntax error\r\n"},
    {{"SCAN", "0", "TYPE", "foo"}, "*2\r\n$1\r\n0\r\n*0\r\n"},
    {{"SCAN", "0", "TYPE", "LIST", "COUNT", "100"}, "*2\r\n$1\r\n0\r\n*0\r\n"},
    {{"SCAN", "0", "MATCH", "s?", "count", "100", "TYPE", "set"}, "*2\r\n$1\r\n0\r\n*1\r\n$2\r\nst\r\n"},
    {{"SCAN"}, "-ERR wrong number of arguments for 'scan' command\r\n"},
    {{"RANDOMKEY", "x"}, "-ERR wrong number of arguments for 'randomkey' command\r\n"},
    {{"FLUSHDB", "FOO"}, "-ERR syntax error\r\n"},
    {{"FLUSHDB", "ASYNC", "SYNC"}, "-ERR syntax error\r\n"},
    {{"FLUSHALL", "ASYNC", "x"}, "-ERR syntax error\r\n"},
    {{"FLUSHALL", "sync"}, "+OK\r\n"},
    {{"RANDOMKEY"}, "$-1\r\n"},
    {{"KEYS", "*"}, "*0\r\n"},
    {{"DBSIZE"}, ":0\r\n"},
    {{"SCAN", "0"}, "*2\r\n$1\r\n0\r\n*0\r\n"},
    {{"SET", "x", "1"}, "+OK\r\n"},
    {{"FLUSHDB"}, "+OK\r\n"},
    {{"EXISTS", "x"}, ":0\r\n"},
};

// Keys and patterns for the glob test, odd cases included.
const std::vector<std::string> glob_keys{
    "hello", "hallo", "hbllo", "hxllo", "hllo", "heeeello", "h*llo", "h[a]llo", "h\\llo",
    "x", "abc", "a-c", "]", "^", "[", "foo:1", "foo:22", "foo:333", "bar", "-"};
const std::vector<std::string> glob_patterns{
    "h?llo", "h*llo", "h[ae]llo", "h[^e]llo", "h[a-b]llo", "h[b-a]llo", "h\\*llo", "*", "x",
    "foo:?", "foo:*", "foo:[0-9][0-9]", "*o*", "a[-]c", "a[b-]c", "[]]", "[^]]", "[\\]]",
    "h[", "h[a", "[", "\\", "a\\", "h\\\\llo", "*[", "**", "?", "???", "[a-c]*", "*:1",
    "[^a-z]*", "h[^]llo", "[x-]", "*l*l*o"};

bool exists_file_text(const std::string& path, const std::string& text) {
    test::Fd file(open(path.c_str(), O_RDONLY));
    std::string content;
    char buffer[65536];
    ssize_t count;
    while((count = read(file.get(), buffer, sizeof(buffer))) > 0) content.append(buffer, static_cast<std::size_t>(count));
    return content.find(text) != std::string::npos;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        TEST_CHECK(argc >= 2);
        std::vector<std::string> extra(argv + 2, argv + argc);
        test::TemporaryDirectory directory;
        const std::string aof_path = directory.path() + "/data.aof";
        std::vector<std::string> options{"--aof", aof_path};
        options.insert(options.end(), extra.begin(), extra.end());
        const char* reference_path = std::getenv("REDIS_REFERENCE");
        std::unique_ptr<test::Server> reference;
        if(reference_path != nullptr && *reference_path != '\0'){
            reference = std::make_unique<test::Server>(reference_path, std::vector<std::string>{
                "--bind", "127.0.0.1", "--save", "", "--appendonly", "no"});
        }

        test::Server server(argv[1], options);
        Client ours(server.port());

        // 1. The reply script.
        std::unique_ptr<Client> real;
        if(reference) real = std::make_unique<Client>(reference->port());
        for(const auto& [command, expected] : script){
            const std::string reply = ours(command);
            if(reply != expected){
                std::cerr << join(command) << "-> " << reply << "(expected " << expected << ")\n";
                return 1;
            }
            if(real){
                const std::string real_reply = (*real)(command);
                if(real_reply != expected){
                    std::cerr << "real Redis: " << join(command) << "-> " << real_reply << '\n';
                    return 1;
                }
            }
        }
        // The one intended difference: this server has only database 0.
        TEST_CHECK(ours({"SET", "s", "v"}) == "+OK\r\n");
        TEST_CHECK(ours({"COPY", "s", "c", "DB", "1"}) == "-ERR DB index is out of range\r\n");
        TEST_CHECK(ours({"FLUSHALL"}) == "+OK\r\n");

        // 2. Glob patterns: fixed answers, and real Redis's answers when available.
        for(const auto& key : glob_keys) TEST_CHECK(ours({"SET", key, "v"}) == "+OK\r\n");
        if(real){
            TEST_CHECK((*real)({"FLUSHALL"}) == "+OK\r\n");
            for(const auto& key : glob_keys) TEST_CHECK((*real)({"SET", key, "v"}) == "+OK\r\n");
        }
        const std::vector<std::pair<std::string, std::string>> fixed{
            {"h?llo", "h*llo h\\llo hallo hbllo hello hxllo "},
            {"h[ae]llo", "hallo hello "},
            {"h[^e]llo", "h*llo h\\llo hallo hbllo hxllo "},
            {"h[b-a]llo", "hallo hbllo "},
            {"h\\*llo", "h*llo "},
            {"foo:[0-9][0-9]", "foo:22 "},
        };
        for(const auto& [pattern, expected] : fixed){
            const std::string got = join(sorted_keys(ours({"KEYS", pattern})));
            if(got != expected){
                std::cerr << "KEYS " << pattern << " -> " << got << "(expected " << expected << ")\n";
                return 1;
            }
        }
        for(const auto& pattern : glob_patterns){
            const auto keys = sorted_keys(ours({"KEYS", pattern}));
            // SCAN MATCH must agree with KEYS
            std::vector<std::string> scanned;
            std::string cursor = "0";
            do {
                auto [next, found] = scan_reply(ours({"SCAN", cursor, "MATCH", pattern, "COUNT", "3"}));
                scanned.insert(scanned.end(), found.begin(), found.end());
                cursor = next;
            } while(cursor != "0");
            std::sort(scanned.begin(), scanned.end());
            TEST_CHECK(scanned == keys);
            if(real){
                const auto real_keys = sorted_keys((*real)({"KEYS", pattern}));
                if(real_keys != keys){
                    std::cerr << "KEYS " << pattern << ": ours " << join(keys) << "| real " << join(real_keys) << '\n';
                    return 1;
                }
            }
        }
        TEST_CHECK(ours({"FLUSHALL"}) == "+OK\r\n");

        // 3. SCAN's guarantee: 20000 keys; between SCAN calls, delete some and add many
        //    (the map grows several times). Every key present the whole time is returned.
        std::set<std::string> stable;
        std::vector<std::string> deletable;
        {
            std::string payload;
            for(int i = 0; i < 20000; i++){
                const std::string key = "orig:" + std::to_string(i);
                payload += request({"SET", key, "v"});
                if(i % 4 == 0) deletable.push_back(key);// a quarter may be deleted during the walk
                else stable.insert(key);
            }
            test::send_all(ours.connection.get(), payload);
            for(int i = 0; i < 20000; i++) TEST_CHECK(read_reply(ours.connection.get()) == "+OK\r\n");
        }
        std::mt19937 random(7);
        std::shuffle(deletable.begin(), deletable.end(), random);
        std::set<std::string> returned;
        std::string cursor = "0";
        int calls = 0;
        int added = 0;
        do {
            auto [next, found] = scan_reply(ours({"SCAN", cursor, "COUNT", "50"}));
            returned.insert(found.begin(), found.end());
            cursor = next;
            for(int i = 0; i < 10 && !deletable.empty(); i++){
                TEST_CHECK(ours({"DEL", deletable.back()}) == ":1\r\n");
                deletable.pop_back();
            }
            for(int i = 0; i < 60; i++) TEST_CHECK(ours({"SET", "new:" + std::to_string(added++), "v"}) == "+OK\r\n");
            calls++;
        } while(cursor != "0" && calls < 100000);
        TEST_CHECK(cursor == "0");
        for(const auto& key : stable){
            if(returned.count(key) == 0){
                std::cerr << "SCAN skipped " << key << " (" << calls << " calls)\n";
                return 1;
            }
        }
        std::cout << "SCAN returned all " << stable.size() << " stable keys in " << calls
                  << " calls while " << added << " keys were added\n";
        // Without changes in between, a walk returns every key exactly once.
        {
            std::vector<std::string> walk;
            cursor = "0";
            do {
                auto [next, found] = scan_reply(ours({"SCAN", cursor, "COUNT", "1000"}));
                walk.insert(walk.end(), found.begin(), found.end());
                cursor = next;
            } while(cursor != "0");
            std::sort(walk.begin(), walk.end());
            TEST_CHECK(std::adjacent_find(walk.begin(), walk.end()) == walk.end());
            TEST_CHECK(walk == sorted_keys(ours({"KEYS", "*"})));
            TEST_CHECK(ours({"DBSIZE"}) == ":" + std::to_string(walk.size()) + "\r\n");
        }

        // 4. RANDOMKEY returns live keys and, over many calls, more than one of them.
        TEST_CHECK(ours({"FLUSHALL"}) == "+OK\r\n");
        TEST_CHECK(ours({"MSET", "r1", "v", "r2", "v", "r3", "v"}) == "+OK\r\n");
        std::set<std::string> random_keys;
        for(int i = 0; i < 200; i++) random_keys.insert(ours({"RANDOMKEY"}));
        TEST_CHECK((random_keys == std::set<std::string>{"$2\r\nr1\r\n", "$2\r\nr2\r\n", "$2\r\nr3\r\n"}));

        // 5. Expired keys (not deleted yet) are invisible to every new command.
        TEST_CHECK(ours({"FLUSHALL"}) == "+OK\r\n");
        TEST_CHECK(ours({"SET", "live", "v"}) == "+OK\r\n");
        for(int i = 0; i < 50; i++) TEST_CHECK(ours({"SET", "gone:" + std::to_string(i), "v", "PX", "30"}) == "+OK\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        TEST_CHECK(ours({"KEYS", "*"}) == "*1\r\n$4\r\nlive\r\n");
        TEST_CHECK(scan_reply(ours({"SCAN", "0", "COUNT", "1000"})).second == std::vector<std::string>{"live"});
        for(int i = 0; i < 20; i++) TEST_CHECK(ours({"RANDOMKEY"}) == "$4\r\nlive\r\n");
        TEST_CHECK(ours({"TYPE", "gone:1"}) == "+none\r\n");
        TEST_CHECK(ours({"RENAME", "gone:2", "x"}) == "-ERR no such key\r\n");
        TEST_CHECK(ours({"COPY", "gone:3", "x"}) == ":0\r\n");
        TEST_CHECK(ours({"EXISTS", "x"}) == ":0\r\n");

        // 6. AOF: RENAME and COPY of a big list are logged as the short command, not the
        //    whole list; FLUSHALL is logged as it is. Everything survives a crash.
        TEST_CHECK(ours({"FLUSHALL"}) == "+OK\r\n");
        {
            std::vector<std::string> push{"RPUSH", "big"};
            for(int i = 0; i < 20000; i++) push.push_back("element-" + std::to_string(i));
            TEST_CHECK(ours(push) == ":20000\r\n");
        }
        TEST_CHECK(ours({"SET", "doomed", "v"}) == "+OK\r\n");
        const auto size_before = std::filesystem::file_size(aof_path);
        TEST_CHECK(ours({"RENAME", "big", "big2"}) == "+OK\r\n");
        TEST_CHECK(ours({"COPY", "big2", "big3"}) == ":1\r\n");
        TEST_CHECK(ours({"PING"}) == "+PONG\r\n");// the records above are written by now
        const auto growth = std::filesystem::file_size(aof_path) - size_before;
        std::cout << "RENAME + COPY of a 20000-element list added " << growth << " bytes to the AOF\n";
        TEST_CHECK(growth < 200);
        TEST_CHECK(exists_file_text(aof_path, "FLUSHALL"));
        TEST_CHECK(ours({"FLUSHDB"}) == "+OK\r\n");
        TEST_CHECK(ours({"COPY", "nothing", "x"}) == ":0\r\n");
        TEST_CHECK(ours({"SET", "kept", "v", "EX", "1000"}) == "+OK\r\n");
        TEST_CHECK(ours({"COPY", "kept", "kept2"}) == ":1\r\n");
        TEST_CHECK(ours({"RENAME", "kept2", "kept3"}) == "+OK\r\n");
        server.stop();// crash

        test::Server restarted(argv[1], options);
        Client after(restarted.port());
        TEST_CHECK(join(sorted_keys(after({"KEYS", "*"}))) == "kept kept3 ");
        const std::string ttl = after({"TTL", "kept3"});// the deadline was copied and renamed too
        TEST_CHECK(ttl[0] == ':' && std::stol(ttl.substr(1)) > 900 && std::stol(ttl.substr(1)) <= 1000);
        TEST_CHECK(scan_reply(after({"SCAN", "0", "COUNT", "10"})).second.size() == 2);

        std::cout << "Generic keys test passed" << (real ? " (replies match real Redis)" : "") << '\n';
        return 0;
    } catch(const std::exception& error){
        std::cerr << error.what() << '\n';
        return 1;
    }
}
