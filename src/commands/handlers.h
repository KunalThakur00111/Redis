#pragma once

// Every command handler, defined in the command files and listed in the command table
// (command_handler.cpp).

#include <string>
#include <vector>

#include "../storage/database.h"

namespace commands {

std::string ping_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string echo_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string set_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string mset_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string get_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string del_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string exists_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string dbsize_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string mget_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string expire_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string pttl_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string ttl_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string persist_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string pexpire_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string expireat_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string pexpireat_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string pexpiretime_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string expiretime_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string getdel_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string incr_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string decr_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string incrby_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string decrby_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string lpush_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string lrange_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string rpush_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string pop_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string llen_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string lindex_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hset_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hget_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hdel_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hlen_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string sadd_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string srem_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string sismember_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string scard_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string smembers_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string append_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string strlen_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string getrange_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string setrange_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string getset_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string getex_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string setnx_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string setex_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string msetnx_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string incrbyfloat_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string lcs_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string pushx_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string lset_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string ltrim_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string lrem_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string linsert_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string lmove_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string rpoplpush_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string lmpop_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string lpos_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hsetnx_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hmset_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hmget_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hgetall_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hexists_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hstrlen_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hincrby_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hincrbyfloat_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hgetdel_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hrandfield_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string hscan_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string smismember_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string smove_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string spop_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string srandmember_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string set_operation_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string set_store_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string sintercard_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string sscan_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zadd_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zrem_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zcard_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zscore_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zmscore_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zcount_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zrank_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zrange_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zremrange_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zpop_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zmpop_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zrandmember_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zscan_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string zset_operation_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string setbit_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string getbit_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string bitcount_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string bitpos_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string bitop_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string bitfield_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string pfadd_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string pfcount_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string pfmerge_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string geoadd_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string geopos_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string geodist_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string geohash_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string georadius_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string type_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string keys_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string scan_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string randomkey_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string rename_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string renamenx_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string copy_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);
std::string flush_command(const std::string& name, const std::vector<std::string>& arguments, storage::Database& database);

}  // namespace commands
