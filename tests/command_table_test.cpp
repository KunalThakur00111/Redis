// Checks the command table itself, and that EVERY command marked write survives a crash
// and restart. A new write command must get an example below, or this test fails: that
// is how "forgot to persist it" is caught.
#include "../src/commands/command_table.h"
#include "test_support.h"

#include <cctype>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

struct Example {
    std::vector<std::vector<std::string>> setup;// run before the command
    std::vector<std::string> command;// the write command itself
    std::vector<std::string> check;// run after the restart
    std::string expected;// its reply; "positive" means a positive integer
};

std::string send(std::uint16_t port, const std::vector<std::string>& arguments) {
    std::string payload = "*" + std::to_string(arguments.size()) + "\r\n";
    for(const auto& argument : arguments){
        payload += "$" + std::to_string(argument.size()) + "\r\n" + argument + "\r\n";
    }
    return test::exchange(port, payload);
}

bool matches(const std::string& reply, const std::string& expected) {
    if(expected != "positive") return reply == expected;
    return reply.size() > 3 && reply[0] == ':' && reply[1] >= '1' && reply[1] <= '9';
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        TEST_CHECK(argc >= 2);

        // 1. The table itself.
        std::set<std::string> names;
        for(const commands::Command& command : commands::all_commands()){
            const std::string name(command.name);
            TEST_CHECK(!name.empty() && names.insert(name).second);// unique
            for(char ch : name) TEST_CHECK(std::isupper(static_cast<unsigned char>(ch)));
            TEST_CHECK(command.arity != 0 && command.handler != nullptr);
            TEST_CHECK(commands::find_command(name) == &command);
            if(command.first_key > 0) TEST_CHECK(command.key_step > 0);
            if(command.flags & commands::write) TEST_CHECK(command.first_key > 0);
            if(command.flags & commands::short_aof) TEST_CHECK(command.flags & commands::write);
        }
        TEST_CHECK(commands::find_command("NOSUCHCOMMAND") == nullptr);

        // 2. One example per write command.
        const std::map<std::string, Example> examples{
            {"SET", {{}, {"SET", "k:set", "v"}, {"GET", "k:set"}, "$1\r\nv\r\n"}},
            {"MSET", {{}, {"MSET", "k:m1", "a", "k:m2", "b"}, {"MGET", "k:m1", "k:m2"},
                      "*2\r\n$1\r\na\r\n$1\r\nb\r\n"}},
            {"DEL", {{{"SET", "k:del", "v"}}, {"DEL", "k:del"}, {"EXISTS", "k:del"}, ":0\r\n"}},
            {"EXPIRE", {{{"SET", "k:expire", "v"}}, {"EXPIRE", "k:expire", "100000"},
                        {"TTL", "k:expire"}, "positive"}},
            {"PEXPIRE", {{{"SET", "k:pexpire", "v"}}, {"PEXPIRE", "k:pexpire", "100000000"},
                         {"PTTL", "k:pexpire"}, "positive"}},
            {"EXPIREAT", {{{"SET", "k:expireat", "v"}}, {"EXPIREAT", "k:expireat", "4102444800"},
                          {"EXPIRETIME", "k:expireat"}, ":4102444800\r\n"}},
            {"PEXPIREAT", {{{"SET", "k:pexpireat", "v"}}, {"PEXPIREAT", "k:pexpireat", "4102444800000"},
                           {"PEXPIRETIME", "k:pexpireat"}, ":4102444800000\r\n"}},
            {"PERSIST", {{{"SET", "k:persist", "v", "PX", "100000000"}}, {"PERSIST", "k:persist"},
                         {"TTL", "k:persist"}, ":-1\r\n"}},
            {"GETDEL", {{{"SET", "k:getdel", "v"}}, {"GETDEL", "k:getdel"}, {"EXISTS", "k:getdel"}, ":0\r\n"}},
            {"INCR", {{}, {"INCR", "k:incr"}, {"GET", "k:incr"}, "$1\r\n1\r\n"}},
            {"DECR", {{}, {"DECR", "k:decr"}, {"GET", "k:decr"}, "$2\r\n-1\r\n"}},
            {"INCRBY", {{}, {"INCRBY", "k:incrby", "5"}, {"GET", "k:incrby"}, "$1\r\n5\r\n"}},
            {"DECRBY", {{}, {"DECRBY", "k:decrby", "5"}, {"GET", "k:decrby"}, "$2\r\n-5\r\n"}},
            {"LPUSH", {{{"RPUSH", "k:lpush", "x"}}, {"LPUSH", "k:lpush", "a", "b"},
                       {"LRANGE", "k:lpush", "0", "-1"}, "*3\r\n$1\r\nb\r\n$1\r\na\r\n$1\r\nx\r\n"}},
            {"RPUSH", {{{"RPUSH", "k:rpush", "x"}}, {"RPUSH", "k:rpush", "a", "b"},
                       {"LRANGE", "k:rpush", "0", "-1"}, "*3\r\n$1\r\nx\r\n$1\r\na\r\n$1\r\nb\r\n"}},
            {"LPOP", {{{"RPUSH", "k:lpop", "a", "b"}}, {"LPOP", "k:lpop"},
                      {"LRANGE", "k:lpop", "0", "-1"}, "*1\r\n$1\r\nb\r\n"}},
            {"RPOP", {{{"RPUSH", "k:rpop", "a", "b"}}, {"RPOP", "k:rpop"},
                      {"LRANGE", "k:rpop", "0", "-1"}, "*1\r\n$1\r\na\r\n"}},
            {"HSET", {{{"HSET", "k:hset", "old", "1"}}, {"HSET", "k:hset", "f", "v"},
                      {"HGET", "k:hset", "f"}, "$1\r\nv\r\n"}},
            {"HDEL", {{{"HSET", "k:hdel", "f", "v", "g", "w"}}, {"HDEL", "k:hdel", "f"},
                      {"HLEN", "k:hdel"}, ":1\r\n"}},
            {"SADD", {{{"SADD", "k:sadd", "old"}}, {"SADD", "k:sadd", "a"},
                      {"SISMEMBER", "k:sadd", "a"}, ":1\r\n"}},
            {"SREM", {{{"SADD", "k:srem", "a", "b"}}, {"SREM", "k:srem", "a"},
                      {"SCARD", "k:srem"}, ":1\r\n"}},
        };
        for(const commands::Command& command : commands::all_commands()){
            if(!(command.flags & commands::write)) continue;
            if(examples.count(std::string(command.name)) == 0){
                std::cerr << "write command " << command.name
                          << " has no example in command_table_test.cpp\n";
                return 1;
            }
        }

        // 3. Run them all, crash, restart, check every change is still there.
        test::TemporaryDirectory directory;
        std::vector<std::string> options{"--aof", directory.path() + "/data.aof"};
        options.insert(options.end(), argv + 2, argv + argc);
        {
            test::Server server(argv[1], options);
            for(const auto& [name, example] : examples){
                for(const auto& step : example.setup) TEST_CHECK(send(server.port(), step)[0] != '-');
                TEST_CHECK(send(server.port(), example.command)[0] != '-');
            }
            server.stop();// SIGKILL: only the AOF can bring the changes back
        }
        {
            test::Server server(argv[1], options);
            for(const auto& [name, example] : examples){
                const std::string reply = send(server.port(), example.check);
                if(!matches(reply, example.expected)){
                    std::cerr << name << " was not restored: got " << reply << '\n';
                    return 1;
                }
            }
        }
        std::cout << "Command table test passed (" << names.size() << " commands, "
                  << examples.size() << " write commands survived a restart)\n";
        return 0;
    } catch(const std::exception& error){
        std::cerr << error.what() << '\n';
        return 1;
    }
}
