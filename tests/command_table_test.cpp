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
    std::string expected;// its reply; "positive" means a positive integer, "same" means the
    //                      same reply as just before the crash (for random commands: SPOP)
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
            for(char ch : name) TEST_CHECK(std::isupper(static_cast<unsigned char>(ch)) || ch == '_');// BITFIELD_RO
            TEST_CHECK(command.arity != 0 && command.handler != nullptr);
            TEST_CHECK(commands::find_command(name) == &command);
            if(command.first_key > 0) TEST_CHECK(command.key_step > 0);
            // a write command has keys, or is logged as it is (all_keys, e.g. FLUSHALL)
            if(command.flags & commands::write) TEST_CHECK(command.first_key > 0 || (command.flags & commands::all_keys));
            if(command.flags & commands::short_aof) TEST_CHECK(command.flags & commands::write);
            if(command.flags & commands::all_keys) TEST_CHECK((command.flags & commands::write) && command.first_key == 0);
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
            {"UNLINK", {{{"SET", "k:unlink", "v"}}, {"UNLINK", "k:unlink"}, {"EXISTS", "k:unlink"}, ":0\r\n"}},
            {"RENAME", {{{"SET", "k:rename", "v"}, {"PEXPIREAT", "k:rename", "4102444800000"}},
                        {"RENAME", "k:rename", "k:renamed"}, {"PEXPIRETIME", "k:renamed"}, ":4102444800000\r\n"}},
            {"RENAMENX", {{{"SET", "k:renamenx", "v"}}, {"RENAMENX", "k:renamenx", "k:renamednx"},
                          {"GET", "k:renamednx"}, "$1\r\nv\r\n"}},
            {"COPY", {{{"RPUSH", "k:copy", "a", "b"}}, {"COPY", "k:copy", "k:copied"},
                      {"LRANGE", "k:copied", "0", "-1"}, "*2\r\n$1\r\na\r\n$1\r\nb\r\n"}},
            // strings
            {"APPEND", {{{"SET", "k:append", "a"}}, {"APPEND", "k:append", "b"}, {"GET", "k:append"}, "$2\r\nab\r\n"}},
            {"SETRANGE", {{{"SET", "k:setrange", "hello"}}, {"SETRANGE", "k:setrange", "1", "EY"},
                          {"GET", "k:setrange"}, "$5\r\nhEYlo\r\n"}},
            {"GETSET", {{{"SET", "k:getset", "old"}}, {"GETSET", "k:getset", "v"}, {"GET", "k:getset"}, "$1\r\nv\r\n"}},
            {"GETEX", {{{"SET", "k:getex", "v"}}, {"GETEX", "k:getex", "EXAT", "4102444800"},
                       {"EXPIRETIME", "k:getex"}, ":4102444800\r\n"}},
            {"SETNX", {{}, {"SETNX", "k:setnx", "v"}, {"GET", "k:setnx"}, "$1\r\nv\r\n"}},
            {"SETEX", {{}, {"SETEX", "k:setex", "1000", "v"}, {"TTL", "k:setex"}, "positive"}},
            {"PSETEX", {{}, {"PSETEX", "k:psetex", "1000000", "v"}, {"PTTL", "k:psetex"}, "positive"}},
            {"MSETNX", {{}, {"MSETNX", "k:msetnx1", "a", "k:msetnx2", "b"}, {"MGET", "k:msetnx1", "k:msetnx2"},
                        "*2\r\n$1\r\na\r\n$1\r\nb\r\n"}},
            {"INCRBYFLOAT", {{{"SET", "k:incrbyfloat", "1.5"}}, {"INCRBYFLOAT", "k:incrbyfloat", "0.25"},
                             {"GET", "k:incrbyfloat"}, "$4\r\n1.75\r\n"}},
            // lists
            {"LPUSHX", {{{"RPUSH", "k:lpushx", "x"}}, {"LPUSHX", "k:lpushx", "a"}, {"LRANGE", "k:lpushx", "0", "-1"},
                        "*2\r\n$1\r\na\r\n$1\r\nx\r\n"}},
            {"RPUSHX", {{{"RPUSH", "k:rpushx", "x"}}, {"RPUSHX", "k:rpushx", "a"}, {"LRANGE", "k:rpushx", "0", "-1"},
                        "*2\r\n$1\r\nx\r\n$1\r\na\r\n"}},
            {"LSET", {{{"RPUSH", "k:lset", "a", "b"}}, {"LSET", "k:lset", "-1", "z"}, {"LRANGE", "k:lset", "0", "-1"},
                      "*2\r\n$1\r\na\r\n$1\r\nz\r\n"}},
            {"LTRIM", {{{"RPUSH", "k:ltrim", "a", "b", "c"}}, {"LTRIM", "k:ltrim", "1", "1"},
                       {"LRANGE", "k:ltrim", "0", "-1"}, "*1\r\n$1\r\nb\r\n"}},
            {"LREM", {{{"RPUSH", "k:lrem", "a", "b", "a"}}, {"LREM", "k:lrem", "0", "a"},
                      {"LRANGE", "k:lrem", "0", "-1"}, "*1\r\n$1\r\nb\r\n"}},
            {"LINSERT", {{{"RPUSH", "k:linsert", "a", "c"}}, {"LINSERT", "k:linsert", "AFTER", "a", "b"},
                         {"LRANGE", "k:linsert", "0", "-1"}, "*3\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n"}},
            {"LMOVE", {{{"RPUSH", "k:lmove", "a", "b"}}, {"LMOVE", "k:lmove", "k:lmoved", "LEFT", "RIGHT"},
                       {"LRANGE", "k:lmoved", "0", "-1"}, "*1\r\n$1\r\na\r\n"}},
            {"RPOPLPUSH", {{{"RPUSH", "k:rpoplpush", "a", "b"}}, {"RPOPLPUSH", "k:rpoplpush", "k:rpoplpush"},
                           {"LRANGE", "k:rpoplpush", "0", "-1"}, "*2\r\n$1\r\nb\r\n$1\r\na\r\n"}},
            {"LMPOP", {{{"RPUSH", "k:lmpop", "a", "b", "c"}}, {"LMPOP", "2", "k:lmpop-none", "k:lmpop", "RIGHT", "COUNT", "2"},
                       {"LRANGE", "k:lmpop", "0", "-1"}, "*1\r\n$1\r\na\r\n"}},
            // hashes
            {"HSETNX", {{}, {"HSETNX", "k:hsetnx", "f", "v"}, {"HGET", "k:hsetnx", "f"}, "$1\r\nv\r\n"}},
            {"HMSET", {{}, {"HMSET", "k:hmset", "f", "v", "g", "w"}, {"HLEN", "k:hmset"}, ":2\r\n"}},
            {"HINCRBY", {{{"HSET", "k:hincrby", "n", "5"}}, {"HINCRBY", "k:hincrby", "n", "-7"},
                         {"HGET", "k:hincrby", "n"}, "$2\r\n-2\r\n"}},
            {"HINCRBYFLOAT", {{{"HSET", "k:hincrbyfloat", "n", "1"}}, {"HINCRBYFLOAT", "k:hincrbyfloat", "n", "0.5"},
                              {"HGET", "k:hincrbyfloat", "n"}, "$3\r\n1.5\r\n"}},
            {"HGETDEL", {{{"HSET", "k:hgetdel", "f", "v", "g", "w"}}, {"HGETDEL", "k:hgetdel", "FIELDS", "1", "f"},
                         {"HLEN", "k:hgetdel"}, ":1\r\n"}},
            // sets
            {"SMOVE", {{{"SADD", "k:smove", "a", "b"}}, {"SMOVE", "k:smove", "k:smoved", "a"},
                       {"SMEMBERS", "k:smoved"}, "*1\r\n$1\r\na\r\n"}},
            {"SPOP", {{{"SADD", "k:spop", "a", "b", "c", "d", "e"}}, {"SPOP", "k:spop", "2"},
                      {"SMISMEMBER", "k:spop", "a", "b", "c", "d", "e"}, "same"}},// which 3 are left, in a fixed order
            {"SINTERSTORE", {{{"SADD", "k:si1", "a", "b"}, {"SADD", "k:si2", "b", "c"}},
                             {"SINTERSTORE", "k:sinter", "k:si1", "k:si2"}, {"SMEMBERS", "k:sinter"}, "*1\r\n$1\r\nb\r\n"}},
            {"SUNIONSTORE", {{{"SADD", "k:su1", "a"}, {"SADD", "k:su2", "a"}},
                             {"SUNIONSTORE", "k:sunion", "k:su1", "k:su2"}, {"SMEMBERS", "k:sunion"}, "*1\r\n$1\r\na\r\n"}},
            {"SDIFFSTORE", {{{"SADD", "k:sd1", "a", "b"}, {"SADD", "k:sd2", "b"}},
                            {"SDIFFSTORE", "k:sdiff", "k:sd1", "k:sd2"}, {"SMEMBERS", "k:sdiff"}, "*1\r\n$1\r\na\r\n"}},
            // bitmaps
            {"SETBIT", {{}, {"SETBIT", "k:setbit", "1", "1"}, {"GET", "k:setbit"}, "$1\r\n@\r\n"}},
            {"BITOP", {{{"SET", "k:bitop1", "ab"}, {"SET", "k:bitop2", "c"}}, {"BITOP", "OR", "k:bitop", "k:bitop1", "k:bitop2"},
                       {"GET", "k:bitop"}, "$2\r\ncb\r\n"}},
            {"BITFIELD", {{{"SET", "k:bitfield", "a"}}, {"BITFIELD", "k:bitfield", "INCRBY", "u8", "0", "1", "SET", "i8", "#1", "-1"},
                          {"GET", "k:bitfield"}, "$2\r\nb\xff\r\n"}},
            // HyperLogLog
            {"PFADD", {{}, {"PFADD", "k:pfadd", "a", "b", "c"}, {"PFCOUNT", "k:pfadd"}, ":3\r\n"}},
            {"PFMERGE", {{{"PFADD", "k:pf1", "a", "b"}, {"PFADD", "k:pf2", "b", "c", "d"}}, {"PFMERGE", "k:pfmerge", "k:pf1", "k:pf2"},
                         {"PFCOUNT", "k:pfmerge"}, ":4\r\n"}},
            // geo
            {"GEOADD", {{}, {"GEOADD", "k:geo", "13.361389", "38.115556", "Palermo"}, {"GEOHASH", "k:geo", "Palermo"},
                        "*1\r\n$11\r\nsqc8b49rny0\r\n"}},
            {"GEOSEARCHSTORE", {{{"GEOADD", "k:geosrc", "13.361389", "38.115556", "Palermo", "15.087269", "37.502669", "Catania"}},
                                {"GEOSEARCHSTORE", "k:geodst", "k:geosrc", "FROMLONLAT", "15", "37", "BYRADIUS", "100", "km"},
                                {"ZRANGE", "k:geodst", "0", "-1"}, "*1\r\n$7\r\nCatania\r\n"}},
            // sorted sets
            {"ZADD", {{}, {"ZADD", "k:zadd", "1.5", "a", "-inf", "b"}, {"ZRANGE", "k:zadd", "0", "-1", "WITHSCORES"},
                      "*4\r\n$1\r\nb\r\n$4\r\n-inf\r\n$1\r\na\r\n$3\r\n1.5\r\n"}},
            {"ZINCRBY", {{{"ZADD", "k:zincrby", "1", "a"}}, {"ZINCRBY", "k:zincrby", "0.1", "a"},
                         {"ZSCORE", "k:zincrby", "a"}, "$3\r\n1.1\r\n"}},
            {"ZREM", {{{"ZADD", "k:zrem", "1", "a", "2", "b"}}, {"ZREM", "k:zrem", "a"}, {"ZCARD", "k:zrem"}, ":1\r\n"}},
            {"ZRANGESTORE", {{{"ZADD", "k:zsrc", "1", "a", "2", "b", "3", "c"}}, {"ZRANGESTORE", "k:zdst", "k:zsrc", "(1", "+inf", "BYSCORE"},
                             {"ZRANGE", "k:zdst", "0", "-1"}, "*2\r\n$1\r\nb\r\n$1\r\nc\r\n"}},
            {"ZREMRANGEBYRANK", {{{"ZADD", "k:zrrr", "1", "a", "2", "b", "3", "c"}}, {"ZREMRANGEBYRANK", "k:zrrr", "0", "1"},
                                 {"ZRANGE", "k:zrrr", "0", "-1"}, "*1\r\n$1\r\nc\r\n"}},
            {"ZREMRANGEBYSCORE", {{{"ZADD", "k:zrrs", "1", "a", "2", "b", "3", "c"}}, {"ZREMRANGEBYSCORE", "k:zrrs", "(1", "2"},
                                  {"ZRANGE", "k:zrrs", "0", "-1"}, "*2\r\n$1\r\na\r\n$1\r\nc\r\n"}},
            {"ZREMRANGEBYLEX", {{{"ZADD", "k:zrrl", "0", "a", "0", "b", "0", "c"}}, {"ZREMRANGEBYLEX", "k:zrrl", "[b", "+"},
                                {"ZRANGE", "k:zrrl", "0", "-1"}, "*1\r\n$1\r\na\r\n"}},
            {"ZPOPMIN", {{{"ZADD", "k:zpopmin", "1", "a", "2", "b"}}, {"ZPOPMIN", "k:zpopmin"}, {"ZRANGE", "k:zpopmin", "0", "-1"},
                         "*1\r\n$1\r\nb\r\n"}},
            {"ZPOPMAX", {{{"ZADD", "k:zpopmax", "1", "a", "2", "b"}}, {"ZPOPMAX", "k:zpopmax", "2"}, {"EXISTS", "k:zpopmax"}, ":0\r\n"}},
            {"ZMPOP", {{{"ZADD", "k:zmpop", "1", "a", "2", "b"}}, {"ZMPOP", "2", "k:zmpop-none", "k:zmpop", "MAX"},
                       {"ZRANGE", "k:zmpop", "0", "-1"}, "*1\r\n$1\r\na\r\n"}},
            {"ZUNIONSTORE", {{{"ZADD", "k:zu1", "1", "a"}, {"SADD", "k:zu2", "a", "b"}},
                             {"ZUNIONSTORE", "k:zunion", "2", "k:zu1", "k:zu2", "WEIGHTS", "2", "3"},
                             {"ZRANGE", "k:zunion", "0", "-1", "WITHSCORES"}, "*4\r\n$1\r\nb\r\n$1\r\n3\r\n$1\r\na\r\n$1\r\n5\r\n"}},
            {"ZINTERSTORE", {{{"ZADD", "k:zi1", "1", "a", "2", "b"}, {"ZADD", "k:zi2", "5", "b"}},
                             {"ZINTERSTORE", "k:zinter", "2", "k:zi1", "k:zi2", "AGGREGATE", "MAX"},
                             {"ZRANGE", "k:zinter", "0", "-1", "WITHSCORES"}, "*2\r\n$1\r\nb\r\n$1\r\n5\r\n"}},
            {"ZDIFFSTORE", {{{"ZADD", "k:zd1", "1", "a", "2", "b"}, {"ZADD", "k:zd2", "5", "b"}},
                            {"ZDIFFSTORE", "k:zdiff", "2", "k:zd1", "k:zd2"}, {"ZRANGE", "k:zdiff", "0", "-1", "WITHSCORES"},
                            "*2\r\n$1\r\na\r\n$1\r\n1\r\n"}},
            // all_keys commands run on their own server below (they would wipe the others);
            // "k:after" is written after them, so DBSIZE 1 means: flushed, and later writes kept
            {"FLUSHALL", {{{"SET", "k:before", "v"}}, {"FLUSHALL"}, {"DBSIZE"}, ":1\r\n"}},
            {"FLUSHDB", {{{"SET", "k:before", "v"}}, {"FLUSHDB", "SYNC"}, {"DBSIZE"}, ":1\r\n"}},
        };
        auto changes_all_keys = [](const std::string& name){
            return (commands::find_command(name)->flags & commands::all_keys) != 0;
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
        std::map<std::string, std::string> before_crash;// check replies of the "same" examples
        options.insert(options.end(), argv + 2, argv + argc);
        {
            test::Server server(argv[1], options);
            for(const auto& [name, example] : examples){
                if(changes_all_keys(name)) continue;
                for(const auto& step : example.setup) TEST_CHECK(send(server.port(), step)[0] != '-');
                TEST_CHECK(send(server.port(), example.command)[0] != '-');
            }
            for(const auto& [name, example] : examples){
                if(example.expected == "same") before_crash[name] = send(server.port(), example.check);
            }
            server.stop();// SIGKILL: only the AOF can bring the changes back
        }
        {
            test::Server server(argv[1], options);
            for(const auto& [name, example] : examples){
                if(changes_all_keys(name)) continue;
                const std::string reply = send(server.port(), example.check);
                const bool restored = example.expected == "same" ? reply == before_crash[name]
                                                                 : matches(reply, example.expected);
                if(!restored){
                    std::cerr << name << " was not restored: got " << reply << '\n';
                    return 1;
                }
            }
        }
        // 4. all_keys commands, each on a fresh server: setup, the command, one more write,
        //    crash, restart.
        for(const auto& [name, example] : examples){
            if(!changes_all_keys(name)) continue;
            test::TemporaryDirectory own_directory;
            std::vector<std::string> own_options{"--aof", own_directory.path() + "/data.aof"};
            own_options.insert(own_options.end(), argv + 2, argv + argc);
            {
                test::Server server(argv[1], own_options);
                for(const auto& step : example.setup) TEST_CHECK(send(server.port(), step)[0] != '-');
                TEST_CHECK(send(server.port(), example.command)[0] != '-');
                TEST_CHECK(send(server.port(), {"SET", "k:after", "v"}) == "+OK\r\n");
                server.stop();
            }
            test::Server server(argv[1], own_options);
            const std::string reply = send(server.port(), example.check);
            if(!matches(reply, example.expected) || send(server.port(), {"GET", "k:after"}) != "$1\r\nv\r\n"){
                std::cerr << name << " was not restored: got " << reply << '\n';
                return 1;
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
