#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "../storage/database.h"

namespace commands {

// What the rest of the server needs to know about a command, kept in ONE place
// (the table in command_handler.cpp) instead of in separate lists.
enum Flags : unsigned {
    write     = 1u << 0,// changes data, so the AOF logs it (later also: replicas refuse it,
    //                     MULTI queues it, replication sends it)
    short_aof = 1u << 1,// the AOF logs the command itself instead of the key's whole value
    //                     (see Aof::note_before_command())
};

// name is the upper-case command name, so one function can serve several commands
// (LPOP and RPOP) and error replies can name the command.
using Handler = std::string (*)(const std::string& name,
                                const std::vector<std::string>& arguments,
                                storage::Database& database);

struct Command {
    std::string_view name;// upper case, e.g. "LPUSH"
    int arity;// Redis's rule: 3 = exactly 3 arguments (the name included), -3 = at least 3
    unsigned flags;// Flags above, combined with |
    // Where the keys are, Redis's rule: arguments first_key..last_key, every key_step-th.
    // last_key -1 means "up to the last argument". 0, 0, 0 means no keys.
    // e.g. GET 1, 1, 1   DEL 1, -1, 1   MSET 1, -1, 2 (keys, not their values)
    int first_key;
    int last_key;
    int key_step;
    Handler handler;
};

// The command with this upper-case name, or nullptr. One hash lookup.
const Command* find_command(std::string_view name);

// The keys a command call touches, from first_key / last_key / key_step.
std::vector<std::string> command_keys(const Command& command,
                                      const std::vector<std::string>& arguments);

// Every command in the table (used by the command-table test).
std::span<const Command> all_commands();

}  // namespace commands
