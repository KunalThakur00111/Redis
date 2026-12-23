#include "command_handler.h"
#include "command_table.h"
#include "glob_match.h"
#include "handlers.h"
#include "helpers.h"

namespace commands {

/*
Every command, with the same facts Redis keeps about it (see command_table.h).
Mark a command that changes data as write: the AOF then logs it automatically, and the
command-table test checks that it survives a restart.
*/
const Command command_table[] = {
//   name            arity  flags               first last step  handler
    {"PING",           -1,  0,                   0,  0,  0,  ping_command},
    {"ECHO",            2,  0,                   0,  0,  0,  echo_command},
    {"SET",            -3,  write,               1,  1,  1,  set_command},
    {"MSET",           -3,  write,               1, -1,  2,  mset_command},
    {"GET",             2,  0,                   1,  1,  1,  get_command},
    {"DEL",            -2,  write,               1, -1,  1,  del_command},
    {"EXISTS",         -2,  0,                   1, -1,  1,  exists_command},
    {"DBSIZE",          1,  0,                   0,  0,  0,  dbsize_command},
    {"MGET",           -2,  0,                   1, -1,  1,  mget_command},
    {"EXPIRE",         -3,  write,               1,  1,  1,  expire_command},
    {"PTTL",            2,  0,                   1,  1,  1,  pttl_command},
    {"TTL",             2,  0,                   1,  1,  1,  ttl_command},
    {"PERSIST",         2,  write | verbatim_aof, 1,  1,  1,  persist_command},
    {"PEXPIRE",        -3,  write,               1,  1,  1,  pexpire_command},
    {"EXPIREAT",       -3,  write,               1,  1,  1,  expireat_command},
    {"PEXPIREAT",      -3,  write,               1,  1,  1,  pexpireat_command},
    {"PEXPIRETIME",     2,  0,                   1,  1,  1,  pexpiretime_command},
    {"EXPIRETIME",      2,  0,                   1,  1,  1,  expiretime_command},
    {"GETDEL",          2,  write,               1,  1,  1,  getdel_command},
    {"INCR",            2,  write,               1,  1,  1,  incr_command},
    {"DECR",            2,  write,               1,  1,  1,  decr_command},
    {"INCRBY",          3,  write,               1,  1,  1,  incrby_command},
    {"DECRBY",          3,  write,               1,  1,  1,  decrby_command},
    {"LPUSH",          -3,  write | short_aof,   1,  1,  1,  lpush_command},
    {"LRANGE",          4,  0,                   1,  1,  1,  lrange_command},
    {"RPUSH",          -3,  write | short_aof,   1,  1,  1,  rpush_command},
    {"LPOP",           -2,  write | short_aof,   1,  1,  1,  pop_command},
    {"RPOP",           -2,  write | short_aof,   1,  1,  1,  pop_command},
    {"LLEN",            2,  0,                   1,  1,  1,  llen_command},
    {"LINDEX",          3,  0,                   1,  1,  1,  lindex_command},
    {"HSET",           -4,  write | short_aof,   1,  1,  1,  hset_command},
    {"HGET",            3,  0,                   1,  1,  1,  hget_command},
    {"HDEL",           -3,  write | short_aof,   1,  1,  1,  hdel_command},
    {"HLEN",            2,  0,                   1,  1,  1,  hlen_command},
    {"SADD",           -3,  write | short_aof,   1,  1,  1,  sadd_command},
    {"SREM",           -3,  write | short_aof,   1,  1,  1,  srem_command},
    {"SISMEMBER",       3,  0,                   1,  1,  1,  sismember_command},
    {"SCARD",           2,  0,                   1,  1,  1,  scard_command},
    {"SMEMBERS",        2,  0,                   1,  1,  1,  smembers_command},
    {"TYPE",            2,  0,                   1,  1,  1,  type_command},
    {"KEYS",            2,  0,                   0,  0,  0,  keys_command},
    {"SCAN",           -2,  0,                   0,  0,  0,  scan_command},
    {"RANDOMKEY",       1,  0,                   0,  0,  0,  randomkey_command},
    {"TOUCH",          -2,  0,                   1, -1,  1,  exists_command},// same count as EXISTS
    {"UNLINK",         -2,  write,               1, -1,  1,  del_command},// DEL; never lazy here
    {"RENAME",          3,  write | short_aof,   1,  2,  1,  rename_command},
    {"RENAMENX",        3,  write | short_aof,   1,  2,  1,  renamenx_command},
    {"COPY",           -3,  write | short_aof,   1,  2,  1,  copy_command},
    {"FLUSHALL",       -1,  write | all_keys,    0,  0,  0,  flush_command},
    {"FLUSHDB",        -1,  write | all_keys,    0,  0,  0,  flush_command},
    // strings
    {"APPEND",          3,  write | verbatim_aof, 1,  1,  1,  append_command},
    {"STRLEN",          2,  0,                   1,  1,  1,  strlen_command},
    {"GETRANGE",        4,  0,                   1,  1,  1,  getrange_command},
    {"SUBSTR",          4,  0,                   1,  1,  1,  getrange_command},// old name of GETRANGE
    {"SETRANGE",        4,  write | verbatim_aof, 1,  1,  1,  setrange_command},
    {"GETSET",          3,  write,               1,  1,  1,  getset_command},
    {"GETEX",          -2,  write,               1,  1,  1,  getex_command},
    {"SETNX",           3,  write,               1,  1,  1,  setnx_command},
    {"SETEX",           4,  write,               1,  1,  1,  setex_command},
    {"PSETEX",          4,  write,               1,  1,  1,  setex_command},
    {"MSETNX",         -3,  write,               1, -1,  2,  msetnx_command},
    {"INCRBYFLOAT",     3,  write,               1,  1,  1,  incrbyfloat_command},
    {"LCS",            -3,  0,                   1,  2,  1,  lcs_command},
    // bitmaps (on strings)
    {"SETBIT",          4,  write | verbatim_aof, 1,  1,  1,  setbit_command},
    {"GETBIT",          3,  0,                   1,  1,  1,  getbit_command},
    {"BITCOUNT",       -2,  0,                   1,  1,  1,  bitcount_command},
    {"BITPOS",         -3,  0,                   1,  1,  1,  bitpos_command},
    {"BITOP",          -4,  write | verbatim_aof, 2, -1,  1,  bitop_command},
    {"BITFIELD",       -2,  write | verbatim_aof, 1,  1,  1,  bitfield_command},
    {"BITFIELD_RO",    -2,  0,                   1,  1,  1,  bitfield_command},
    // HyperLogLog (on strings)
    {"PFADD",          -2,  write | verbatim_aof, 1,  1,  1,  pfadd_command},
    {"PFCOUNT",        -2,  0,                   1, -1,  1,  pfcount_command},// may log itself, see there
    {"PFMERGE",        -2,  write | verbatim_aof, 1, -1,  1,  pfmerge_command},
    // geo (on sorted sets)
    {"GEOADD",         -5,  write | verbatim_aof, 1,  1,  1,  geoadd_command},
    {"GEOPOS",         -2,  0,                   1,  1,  1,  geopos_command},
    {"GEODIST",        -4,  0,                   1,  1,  1,  geodist_command},
    {"GEOHASH",        -2,  0,                   1,  1,  1,  geohash_command},
    {"GEOSEARCH",      -7,  0,                   1,  1,  1,  georadius_command},
    {"GEOSEARCHSTORE", -8,  write | verbatim_aof, 1,  2,  1,  georadius_command},
    {"GEORADIUS",      -6,  0,                   1,  1,  1,  georadius_command},// STORE logs itself
    {"GEORADIUS_RO",   -6,  0,                   1,  1,  1,  georadius_command},
    {"GEORADIUSBYMEMBER", -5, 0,                 1,  1,  1,  georadius_command},// STORE logs itself
    {"GEORADIUSBYMEMBER_RO", -5, 0,              1,  1,  1,  georadius_command},
    // lists
    {"LPUSHX",         -3,  write | verbatim_aof, 1,  1,  1,  pushx_command},
    {"RPUSHX",         -3,  write | verbatim_aof, 1,  1,  1,  pushx_command},
    {"LSET",            4,  write | verbatim_aof, 1,  1,  1,  lset_command},
    {"LTRIM",           4,  write | verbatim_aof, 1,  1,  1,  ltrim_command},
    {"LREM",            4,  write | verbatim_aof, 1,  1,  1,  lrem_command},
    {"LINSERT",         5,  write | verbatim_aof, 1,  1,  1,  linsert_command},
    {"LMOVE",           5,  write | verbatim_aof, 1,  2,  1,  lmove_command},
    {"RPOPLPUSH",       3,  write | verbatim_aof, 1,  2,  1,  rpoplpush_command},
    {"LMPOP",          -4,  write | verbatim_aof, 2, -1,  1,  lmpop_command, 1},
    {"LPOS",           -3,  0,                   1,  1,  1,  lpos_command},
    // hashes
    {"HSETNX",          4,  write | verbatim_aof, 1,  1,  1,  hsetnx_command},
    {"HMSET",          -4,  write | verbatim_aof, 1,  1,  1,  hmset_command},
    {"HMGET",          -3,  0,                   1,  1,  1,  hmget_command},
    {"HGETALL",         2,  0,                   1,  1,  1,  hgetall_command},
    {"HKEYS",           2,  0,                   1,  1,  1,  hgetall_command},
    {"HVALS",           2,  0,                   1,  1,  1,  hgetall_command},
    {"HEXISTS",         3,  0,                   1,  1,  1,  hexists_command},
    {"HSTRLEN",         3,  0,                   1,  1,  1,  hstrlen_command},
    {"HINCRBY",         4,  write | verbatim_aof, 1,  1,  1,  hincrby_command},
    {"HINCRBYFLOAT",    4,  write | verbatim_aof, 1,  1,  1,  hincrbyfloat_command},
    {"HGETDEL",        -5,  write | verbatim_aof, 1,  1,  1,  hgetdel_command},
    {"HRANDFIELD",     -2,  0,                   1,  1,  1,  hrandfield_command},
    {"HSCAN",          -3,  0,                   1,  1,  1,  hscan_command},
    // sets
    {"SMISMEMBER",     -3,  0,                   1,  1,  1,  smismember_command},
    {"SMOVE",           4,  write | verbatim_aof, 1,  2,  1,  smove_command},
    {"SPOP",           -2,  write,               1,  1,  1,  spop_command},// logged as SREM
    {"SRANDMEMBER",    -2,  0,                   1,  1,  1,  srandmember_command},
    {"SINTER",         -2,  0,                   1, -1,  1,  set_operation_command},
    {"SUNION",         -2,  0,                   1, -1,  1,  set_operation_command},
    {"SDIFF",          -2,  0,                   1, -1,  1,  set_operation_command},
    {"SINTERSTORE",    -3,  write | verbatim_aof, 1, -1,  1,  set_store_command},
    {"SUNIONSTORE",    -3,  write | verbatim_aof, 1, -1,  1,  set_store_command},
    {"SDIFFSTORE",     -3,  write | verbatim_aof, 1, -1,  1,  set_store_command},
    {"SINTERCARD",     -3,  0,                   2, -1,  1,  sintercard_command, 1},
    {"SSCAN",          -3,  0,                   1,  1,  1,  sscan_command},
    // sorted sets
    {"ZADD",           -4,  write | verbatim_aof, 1,  1,  1,  zadd_command},
    {"ZINCRBY",         4,  write | verbatim_aof, 1,  1,  1,  zadd_command},
    {"ZREM",           -3,  write | verbatim_aof, 1,  1,  1,  zrem_command},
    {"ZCARD",           2,  0,                   1,  1,  1,  zcard_command},
    {"ZSCORE",          3,  0,                   1,  1,  1,  zscore_command},
    {"ZMSCORE",        -3,  0,                   1,  1,  1,  zmscore_command},
    {"ZCOUNT",          4,  0,                   1,  1,  1,  zcount_command},
    {"ZLEXCOUNT",       4,  0,                   1,  1,  1,  zcount_command},
    {"ZRANK",          -3,  0,                   1,  1,  1,  zrank_command},
    {"ZREVRANK",       -3,  0,                   1,  1,  1,  zrank_command},
    {"ZRANGE",         -4,  0,                   1,  1,  1,  zrange_command},
    {"ZREVRANGE",      -4,  0,                   1,  1,  1,  zrange_command},
    {"ZRANGEBYSCORE",  -4,  0,                   1,  1,  1,  zrange_command},
    {"ZREVRANGEBYSCORE", -4, 0,                  1,  1,  1,  zrange_command},
    {"ZRANGEBYLEX",    -4,  0,                   1,  1,  1,  zrange_command},
    {"ZREVRANGEBYLEX", -4,  0,                   1,  1,  1,  zrange_command},
    {"ZRANGESTORE",    -5,  write | verbatim_aof, 1,  2,  1,  zrange_command},
    {"ZREMRANGEBYRANK", 4,  write | verbatim_aof, 1,  1,  1,  zremrange_command},
    {"ZREMRANGEBYSCORE", 4, write | verbatim_aof, 1,  1,  1,  zremrange_command},
    {"ZREMRANGEBYLEX",  4,  write | verbatim_aof, 1,  1,  1,  zremrange_command},
    {"ZPOPMIN",        -2,  write | verbatim_aof, 1,  1,  1,  zpop_command},
    {"ZPOPMAX",        -2,  write | verbatim_aof, 1,  1,  1,  zpop_command},
    {"ZMPOP",          -4,  write | verbatim_aof, 2, -1,  1,  zmpop_command, 1},
    {"ZRANDMEMBER",    -2,  0,                   1,  1,  1,  zrandmember_command},
    {"ZSCAN",          -3,  0,                   1,  1,  1,  zscan_command},
    {"ZUNION",         -3,  0,                   2, -1,  1,  zset_operation_command, 1},
    {"ZINTER",         -3,  0,                   2, -1,  1,  zset_operation_command, 1},
    {"ZDIFF",          -3,  0,                   2, -1,  1,  zset_operation_command, 1},
    {"ZINTERCARD",     -3,  0,                   2, -1,  1,  zset_operation_command, 1},
    // the STORE forms only write their destination, which is all the AOF needs to know
    {"ZUNIONSTORE",    -4,  write | verbatim_aof, 1,  1,  1,  zset_operation_command},
    {"ZINTERSTORE",    -4,  write | verbatim_aof, 1,  1,  1,  zset_operation_command},
    {"ZDIFFSTORE",     -4,  write | verbatim_aof, 1,  1,  1,  zset_operation_command},
};

const Command* find_command(std::string_view name) {
    // Built once, on first use (thread-safe for a function-local static).
    static const std::unordered_map<std::string_view, const Command*> by_name = [] {
        std::unordered_map<std::string_view, const Command*> map;
        for (const Command& command : command_table) map.emplace(command.name, &command);
        return map;
    }();
    const auto found = by_name.find(name);
    return found == by_name.end() ? nullptr : found->second;
}

std::vector<std::string> command_keys(const Command& command, const std::vector<std::string>& arguments) {
    std::vector<std::string> keys;
    if (command.numkeys_index > 0) {// "numkeys key [key ...]"
        const std::size_t at = static_cast<std::size_t>(command.numkeys_index);
        std::size_t key_count = 0;
        if (at >= arguments.size()) return keys;
        const std::string& text = arguments[at];
        if (std::from_chars(text.data(), text.data() + text.size(), key_count).ec != std::errc{}) return keys;
        for (std::size_t i = at + 1; i <= at + key_count && i < arguments.size(); i++) keys.push_back(arguments[i]);
        return keys;
    }
    if (command.first_key <= 0) return keys;
    const std::size_t last = command.last_key < 0 ? arguments.size() - 1
                                                  : static_cast<std::size_t>(command.last_key);
    for (std::size_t i = static_cast<std::size_t>(command.first_key);
         i <= last && i < arguments.size(); i += static_cast<std::size_t>(command.key_step)) {
        keys.push_back(arguments[i]);
    }
    return keys;
}

std::span<const Command> all_commands() {
    return command_table;
}

std::string execute_command(const std::vector<std::string>& arguments,
                            storage::Database& database) {
    if (arguments.empty()) {
        return "-ERR empty command\r\n";
    }

    const std::string name = uppercase_ascii(arguments[0]);

    const Command* command = find_command(name);
    if (command == nullptr) return "-ERR unknown command\r\n";
    // Redis checks the argument count from the table before running the command.
    const auto count = static_cast<int>(std::min<std::size_t>(arguments.size(), 1u << 30));
    if ((command->arity > 0 && count != command->arity) || (command->arity < 0 && count < -command->arity)) {
        return wrong_argument_count(name);
    }
    return command->handler(name, arguments, database);
}
}  // namespace commands
