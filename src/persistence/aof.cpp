#include "aof.h"

#include "../commands/command_handler.h"
#include "../commands/command_table.h"// which commands write, and where their keys are
#include "../protocol/resp_parser.h"
#include "../storage/database.h"
#include "../storage/overloaded.h"// one case per value type, checked by the compiler
#include "snapshot.h"// write_rewrite_files() encodes the snapshot that matches the rewritten AOF

#include <algorithm>// std::min, used when copying the AOF tail in chunks
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <initializer_list>
#include <limits>
#include <string>
#include <system_error>
#include <thread>
#include <sys/stat.h>// fstat(), the file size when replaying
#include <sys/types.h>
#include <unistd.h>
#include <vector>
#include <variant>

namespace persistence {
namespace {

// Must hold a command with a 512 MiB value (the parser's max_bulk_length) and more.
constexpr std::uint64_t max_record_size = 1024 * 1024 * 1024;

std::string uppercase_ascii(std::string text) {
    for(char& ch : text){
        if(ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    }
    return text;
}

void append_command(std::string& output, std::initializer_list<std::string> arguments) {
    output += "*" + std::to_string(arguments.size()) + "\r\n";
    for(const auto& argument : arguments){
        output += "$" + std::to_string(argument.size()) + "\r\n";
        output += argument;
        output += "\r\n";
    }
}

std::string checkpoint_record(std::string_view checksum_bytes) {
    std::string marker = "MRSNAP:";
    marker.append(checksum_bytes);
    std::string record;
    append_command(record, {"PING", marker});
    return record;
}

std::size_t checkpoint_frame_size() {
    return 8 + checkpoint_record(std::string(4, '\0')).size();
}

std::vector<std::string> affected_keys(const std::vector<std::string>& arguments) {
    if(arguments.empty()) return {};
    // The command table says which commands write and where their keys are, so a new
    // write command is logged as soon as it is marked write there.
    const commands::Command* command = commands::find_command(uppercase_ascii(arguments[0]));
    if(command == nullptr || !(command->flags & commands::write)) return {};
    return commands::command_keys(*command, arguments);
}

std::string snapshot_keys(const std::vector<std::string>& keys, storage::Database& database) {
    std::string output;
    for(const auto& key : keys){
        // DEL first makes replay an assignment of the final state, not a repeat
        // of a conditional command or a relative TTL calculation.
        append_command(output, {"DEL", key});
        auto found = database.find_live(key);
        if(found == database.values.end()) continue;

        const auto& entry = found->second;
        // One case per value type; a type without a case does not compile (see overloaded.h).
        storage::visit_value(storage::overloaded{
            [&](const std::string& value){
                append_command(output, {"SET", key, value});
            },
            [&](const std::deque<std::string>& list){
                for(const auto& element : list) append_command(output, {"RPUSH", key, element});
            },
            [&](const storage::Hash& hash){
                for(const auto& field : hash) append_command(output, {"HSET", key, field.first, field.second});
            },
            [&](const storage::Set& set){
                for(const auto& member : set) append_command(output, {"SADD", key, member});
            },
            [&](const storage::SortedSet& zset){
                // format_score() prints exactly the same double back (see grisu.h)
                for(const auto* node = zset.first(); node; node = node->next()){
                    append_command(output, {"ZADD", key, storage::format_score(node->score), node->member});
                }
            },
        }, entry.value);
        if(entry.expires_at_ms){
            append_command(output, {"PEXPIREAT", key, std::to_string(*entry.expires_at_ms)});
        }
    }
    return output;
}

bool write_all(int fd, const char* data, std::size_t size, std::string& error) {
    std::size_t written = 0;
    while(written < size){
        const ssize_t result = write(fd, data + written, size - written);
        if(result > 0){
            written += static_cast<std::size_t>(result);
        } 
        else if(result < 0 && errno == EINTR){
            continue;
        } 
        else if(result == 0){
            error = "AOF write returned zero";
            return false;
        } 
        else {
            error = "AOF write failed: " + std::string(std::strerror(errno));
            return false;
        }
    }
    return true;
}

int sync_file(int fd) {
    int result;
    do {
        result = fdatasync(fd);
    } while(result < 0 && errno == EINTR);
    return result;
}

ssize_t read_up_to(int fd, char* data, std::size_t size) {
    std::size_t received = 0;
    while(received < size){
        const ssize_t result = read(fd, data + received, size - received);
        if(result > 0){
            received += static_cast<std::size_t>(result);
        } 
        else if(result == 0){
            break;
        } 
        else if(errno != EINTR){
            return -1;
        }
    }
    return static_cast<ssize_t>(received);
}

void encode_length(char header[8], std::uint64_t length) {
    for(int i = 0; i < 8; i++){
        header[i] = static_cast<char>(length & 0xff);
        length >>= 8;
    }
}

std::uint64_t decode_length(const char header[8]) {
    std::uint64_t length = 0;
    for(int i = 7; i >= 0; i--){
        length = (length << 8) | static_cast<unsigned char>(header[i]);
    }
    return length;
}

bool checkpoint_matches(int fd, std::uint64_t offset, std::string_view checksum_bytes) {

    const std::string expected = checkpoint_record(checksum_bytes);

    const std::size_t frame_size = sizeof(std::uint64_t) + expected.size();
    if(offset < frame_size) return false;

    if(lseek(fd, static_cast<off_t>(offset - frame_size), SEEK_SET) < 0) return false;
    char header[8];

    if(read_up_to(fd, header, sizeof(header)) != static_cast<ssize_t>(sizeof(header)) ||
       decode_length(header) != expected.size()) return false;

    std::string actual(expected.size(), '\0');
    return read_up_to(fd, actual.data(), actual.size()) ==
               static_cast<ssize_t>(actual.size()) && actual == expected;
}

bool replay_record(const std::string& record, storage::Database& database,
                   std::string& error) {

    if(record.empty()){

        error = "AOF contains an empty record";
        return false;
    }
    
    std::size_t offset = 0;
    while(offset < record.size()){
        // Parse in place from offset. The old record.substr(offset) copied the rest of the
        // record for every command, which is O(n^2) for a record with many commands. The
        // rewritten AOF puts many commands in one record, so that copy would make restarts slow.
        auto parsed = protocol::parse_request(record, offset);
        // record[offset] != '*': the parser also accepts inline commands, which the AOF never has.
        if(parsed.status != protocol::ParseStatus::complete || record[offset] != '*'){
            error = "AOF contains an invalid request";
            return false;
        }
        const std::string reply = commands::execute_command(parsed.arguments, database);
        if(reply.empty() || reply[0] == '-'){
            error = "AOF replay command failed";
            return false;
        }
        offset += parsed.consumed;
    }
    return true;
}

// ---- AOF shrinking helpers ----

// Like append_command(), but for a command whose argument count is only known at
// run time (for example RPUSH key e1 e2 ... eN while rewriting a list).
void append_command_vector(std::string& output, const std::vector<std::string>& arguments) {
    output += "*" + std::to_string(arguments.size()) + "\r\n";
    for(const auto& argument : arguments){
        output += "$" + std::to_string(argument.size()) + "\r\n";
        output += argument;
        output += "\r\n";
    }
}

/*
Container writes whose result depends only on the key's value before the command, so
replaying the command itself on that same value gives the same result. (SET and INCR are
left out: their whole-value record is already about as small as the command.)
They are marked short_aof in the command table.
*/
bool logs_as_command(const std::string& name) {
    const commands::Command* command = commands::find_command(name);
    return command != nullptr && (command->flags & commands::short_aof);
}

// "DEL key" for every key that expired since the last record (see Database::expired_keys),
// and empties that list.
std::string take_expired_deletions(storage::Database& database) {
    std::string output;
    for(const auto& key : database.expired_keys) append_command(output, {"DEL", key});
    database.expired_keys.clear();
    return output;
}

// A big list, hash or set is rewritten as several commands of at most this many
// arguments each, so no single command (or replay step) gets huge.
constexpr std::size_t max_rewrite_arguments = 1000;

// A record is replayed as one unit, and must stay under max_record_size (1 GiB). We
// close the current record once it passes 1 MiB, so even a huge key becomes many
// moderate records instead of one giant one.
constexpr std::size_t rewrite_record_target = 1024 * 1024;

// Collects records in memory and writes them to the file in large chunks, so the
// child makes a few big write() calls instead of one per key.
struct RewriteWriter {
    int fd;
    std::string buffer;// framed records waiting to be written
    std::string record;// commands of the record being built (not framed yet)
    std::uint64_t bytes_written = 0;// file size so far; becomes the checkpoint position

    // Frame the current record as [8-byte length][commands], the same format
    // append_after_command() uses, and queue it.
    bool close_record(std::string& error) {
        if(record.empty()) return true;
        char header[8];
        encode_length(header, record.size());
        buffer.append(header, sizeof(header));
        buffer += record;
        bytes_written += sizeof(header) + record.size();
        record.clear();
        if(buffer.size() >= rewrite_record_target) return flush(error);
        return true;
    }

    // Call after each command: starts a new record once this one is big enough.
    bool command_added(std::string& error) {
        if(record.size() >= rewrite_record_target) return close_record(error);
        return true;
    }

    bool flush(std::string& error) {
        if(!write_all(fd, buffer.data(), buffer.size(), error)) return false;
        buffer.clear();
        return true;
    }
};

// Emit the commands that recreate one key, e.g. for a list ["a","b"] with an expiry:
//   DEL k, RPUSH k a b, PEXPIREAT k <ms>
// DEL first is not needed in a fresh file, but keeps the record correct even if it is
// replayed on top of existing data, the same reason snapshot_keys() starts with DEL.
bool rewrite_key(RewriteWriter& writer, const std::string& key, const storage::Entry& entry,
                 std::string& error) {
                    
    append_command(writer.record, {"DEL", key});

    // Adds "NAME key" and then the elements, at most max_rewrite_arguments per command.
    // per_item is 1 for list/set members and 2 for hash field+value pairs.
    auto emit_batches = [&](const char* name, const std::vector<std::string>& items,
                            std::size_t per_item) -> bool {
        std::vector<std::string> arguments{name, key};
        for(std::size_t i = 0; i < items.size(); i++){
            arguments.push_back(items[i]);
            // only cut the command on an item boundary, never between a field and its value
            const bool item_done = (i + 1) % per_item == 0;
            if(item_done && arguments.size() >= max_rewrite_arguments){
                append_command_vector(writer.record, arguments);
                if(!writer.command_added(error)) return false;
                arguments.resize(2);// keep NAME and key for the next batch
            }
        }
        if(arguments.size() > 2){
            append_command_vector(writer.record, arguments);
            if(!writer.command_added(error)) return false;
        }
        return true;
    };

    // One case per value type; a type without a case does not compile (see overloaded.h).
    const bool emitted = storage::visit_value(storage::overloaded{
        [&](const std::string& value){
            append_command(writer.record, {"SET", key, value});
            return true;
        },
        [&](const std::deque<std::string>& list){
            // RPUSH keeps the original order: element 0 is pushed first, so it ends up at the head.
            return emit_batches("RPUSH", std::vector<std::string>(list.begin(), list.end()), 1);
        },
        [&](const storage::Hash& hash){
            std::vector<std::string> pairs;
            pairs.reserve(hash.size() * 2);
            for(const auto& field : hash){
                pairs.push_back(field.first);
                pairs.push_back(field.second);
            }
            return emit_batches("HSET", pairs, 2);
        },
        [&](const storage::Set& set){
            return emit_batches("SADD", std::vector<std::string>(set.begin(), set.end()), 1);
        },
        [&](const storage::SortedSet& zset){
            std::vector<std::string> pairs;// score, member, score, member...
            pairs.reserve(zset.size() * 2);
            for(const auto* node = zset.first(); node; node = node->next()){
                pairs.push_back(storage::format_score(node->score));
                pairs.push_back(node->member);
            }
            return emit_batches("ZADD", pairs, 2);
        },
    }, entry.value);
    if(!emitted) return false;

    if(entry.expires_at_ms){
        // An absolute time, so replaying it later still expires the key at the same moment.
        append_command(writer.record, {"PEXPIREAT", key, std::to_string(*entry.expires_at_ms)});
    }
    // One record per key (or several for a very big key, via command_added()).
    return writer.close_record(error);
}

// Make a rename() inside a directory survive a power cut: rename() changes the
// directory, and only fsync() on the directory itself persists that change.
bool sync_parent_directory(const std::string& path, std::string& error) {
    const std::size_t slash = path.find_last_of('/');
    const std::string directory = slash == std::string::npos ? "." :
                                  slash == 0 ? "/" : path.substr(0, slash);

    const int directory_fd = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if(directory_fd < 0){
        error = "AOF directory open failed: " + std::string(std::strerror(errno));
        return false;
    }
    const int result = fsync(directory_fd);
    const int saved_errno = errno;
    close(directory_fd);
    if(result < 0){
        error = "AOF directory sync failed: " + std::string(std::strerror(saved_errno));
        return false;
    }
    return true;
}

}  // namespace

Aof::~Aof() {
    if(sync_thread_.joinable()){
        std::string ignored_error;
        stop_and_sync(ignored_error);
    }
    if(fd_ >= 0 && !pending_.empty()){// last chance for buffered records (always mode has no sync thread)
        std::string ignored_error;
        flush_pending(ignored_error);
    }
    if(fd_ >= 0) close(fd_);
}

bool Aof::stop_and_sync(std::string& error) {
    // Buffered records must reach the file before the final sync below. All workers
    // have stopped by now, so no lock is needed. On failure we still stop and join the
    // sync thread below: destroying a std::thread that was never joined calls std::terminate.
    std::string flush_error;
    const bool flushed = fd_ < 0 || flush_pending(flush_error);
    if(sync_thread_.joinable()){
        {
            std::lock_guard<std::mutex> lock(sync_mutex_);
            stop_sync_ = true;
        }
        sync_cv_.notify_one();
        sync_thread_.join();
    }
    if(!flushed){
        error = flush_error;
        return false;
    }
    return check_sync_error(error);
}

bool Aof::open_and_replay(const std::string& path, storage::Database& database,
                          std::string& error, std::uint64_t snapshot_offset,
                          std::string_view snapshot_checksum) {

    if(path.empty()) return true;

    fd_ = open(path.c_str(), O_RDWR | O_CLOEXEC |
               (snapshot_checksum.empty() ? O_CREAT : 0), 0600);
               
    if(fd_ < 0){
        error = "AOF open failed: " + std::string(std::strerror(errno));
        return false;
    }

    off_t complete_end = 0;
    if(!snapshot_checksum.empty()){
        const off_t end = lseek(fd_, 0, SEEK_END);
        if(end < 0){
            error = "AOF seek failed: " + std::string(std::strerror(errno));
            return false;
        }
        if(snapshot_offset > static_cast<std::uint64_t>(end)){
            error = "AOF ends before the snapshot checkpoint";
            return false;
        }
        if(snapshot_checksum.size() == 4 && snapshot_offset > 0 &&
           checkpoint_matches(fd_, snapshot_offset, snapshot_checksum)){
            complete_end = static_cast<off_t>(snapshot_offset);
        } 
        else {
            database = storage::Database{};// if not matches, then it clears the database
        }
        if(lseek(fd_, complete_end, SEEK_SET) < 0){// it set the position at the exact complete_end position from the start of file
            error = "AOF seek failed: " + std::string(std::strerror(errno));
            return false;
        }
    }

    // Replay applies the file exactly as written: no key expires until it is done.
    struct LoadingGuard {
        storage::Database& database;
        ~LoadingGuard(){ database.loading = false; }
    } loading_guard{database};
    database.loading = true;

    // Records can be up to 1 GiB, so a length is checked against what the file really
    // holds before that much memory is allocated for it (a torn or damaged tail).
    struct stat file_info{};
    if(fstat(fd_, &file_info) < 0){
        error = "AOF stat failed: " + std::string(std::strerror(errno));
        return false;
    }
    const std::uint64_t file_size = static_cast<std::uint64_t>(file_info.st_size);

    while(true){
        char header[8];
        const ssize_t header_size = read_up_to(fd_, header, sizeof(header));
        if(header_size < 0){
            error = "AOF read failed: " + std::string(std::strerror(errno));
            return false;
        }
        if(header_size == 0) break;
        if(header_size != static_cast<ssize_t>(sizeof(header))){
            if(ftruncate(fd_, complete_end) < 0){// cutting off everything after complete_end
                error = "AOF truncation failed: " + std::string(std::strerror(errno));
                return false;
            }
            break;
        }

        const std::uint64_t length = decode_length(header);
        if(length == 0 || length > max_record_size){
            error = "AOF record length is invalid";
            return false;
        }

        if(length > file_size - static_cast<std::uint64_t>(complete_end) - sizeof(header)){
            // the record is cut off: drop it, like a short read below
            if(ftruncate(fd_, complete_end) < 0){
                error = "AOF truncation failed: " + std::string(std::strerror(errno));
                return false;
            }
            break;
        }

        std::string record(static_cast<std::size_t>(length), '\0');
        const ssize_t record_size = read_up_to(fd_, record.data(), record.size());
        if(record_size < 0){
            error = "AOF read failed: " + std::string(std::strerror(errno));
            return false;
        }
        if(record_size != static_cast<ssize_t>(record.size())){
            if(ftruncate(fd_, complete_end) < 0){
                error = "AOF truncation failed: " + std::string(std::strerror(errno));
                return false;
            }
            break;
        }
        if(!replay_record(record, database, error)) return false;
        complete_end += static_cast<off_t>(sizeof(header) + record.size());
    }

    if(lseek(fd_, 0, SEEK_END) < 0){// puts the file position excatly at the end, ready for future writes 
        error = "AOF seek failed: " + std::string(std::strerror(errno));
        return false;
    }

    if(sync_policy_ == SyncPolicy::every_second){
        try {
            sync_thread_ = std::thread(&Aof::sync_loop, this);// 'this' tells run this function on this particular AOF object.
        } 
        catch(const std::system_error& failure) {
            error = "AOF sync worker failed: " + std::string(failure.what());
            return false;
        }
    }
    return true;
}

void Aof::note_before_command(const std::vector<std::string>& arguments,
                              const storage::Database& database) {
    log_as_command_ = false;
    if(fd_ < 0 || arguments.size() < 2 || !logs_as_command(uppercase_ascii(arguments[0]))) return;

    /*
    A key that exists now gets the short record, with or without an expiry. This is
    safe because replay never expires a key (Database::loading) and every expiry is
    logged as "DEL key" when it happens (Database::expired_keys): replay then reaches
    this command with exactly the value that was in memory.
    If the key's deadline passes during this very command, the command first deletes
    it ("DEL key" is logged first), then creates a new key: replay does the same.
    A new key keeps the whole-value record: it is small anyway.
    */
    log_as_command_ = database.values.find(arguments[1]) != database.values.end();
}

bool Aof::append_after_command(const std::vector<std::string>& arguments,
                               const std::string& reply, storage::Database& database,
                               std::string& error) {

    const bool log_as_command = log_as_command_;
    log_as_command_ = false;// it only applies to the command that note_before_command() saw
    // Commands to log in place of this one (SPOP -> SREM, see Database::log_instead).
    const auto log_instead = std::move(database.log_instead);
    database.log_instead.clear();

    // Keys that expired during this command (even a GET) come first, in the same record:
    // in memory they were deleted before this command changed anything.
    std::string record = take_expired_deletions(database);

    if(!check_sync_error(error)) return false;
    if(fd_ < 0) return true;
    const bool changed = !reply.empty() && reply[0] != '-';
    const auto keys = changed ? affected_keys(arguments) : std::vector<std::string>{};

    // FLUSHALL and FLUSHDB have no keys to snapshot: they are logged as they are. So are
    // verbatim_aof commands (LSET, SINTERSTORE, ...): replaying them gives the same result.
    bool logged_as_is = false;
    if(!log_instead.empty()){// even after an error reply: see PFADD on a corrupted value
        for(const auto& instead : log_instead){
            if(!instead.empty()) append_command_vector(record, instead);// empty: log nothing
        }
        logged_as_is = true;
    } else if(changed && !arguments.empty()){
        const commands::Command* command = commands::find_command(uppercase_ascii(arguments[0]));
        if(command != nullptr && (command->flags & (commands::all_keys | commands::verbatim_aof))){
            append_command_vector(record, arguments);
            logged_as_is = true;
        }
    }

    if(keys.empty() || logged_as_is){
        // nothing more to log
    } else if(log_as_command){
        append_command_vector(record, arguments);// e.g. LPUSH k x: a few bytes, not the whole list
    } else {
        record += snapshot_keys(keys, database);
        database.expired_keys.clear();// snapshot_keys() already starts each key with DEL
    }
    if(record.empty()) return true;
    if(record.size() > max_record_size){
        error = "AOF record exceeds the 1 GiB limit";
        return false;
    }
    char header[8];
    encode_length(header, record.size());

    /*
    Buffer the record instead of writing it now. Before this change every write
    command made its own write() system call (and in always mode its own fdatasync)
    while holding the database lock, so all other clients waited for the kernel.
    Now 50 SETs in one event-loop round cost 50 string appends here and ONE write()
    (plus at most one fdatasync) in flush_pending(). The write()/sync code that was
    here moved there unchanged.
    */
    pending_.append(header, sizeof(header));
    pending_ += record;
    appended_records_++;
    return true;
}

bool Aof::append_expired(storage::Database& database, std::string& error) {
    const std::string record = take_expired_deletions(database);
    if(!check_sync_error(error)) return false;
    if(fd_ < 0 || record.empty()) return true;
    if(record.size() > max_record_size){
        error = "AOF record exceeds the 1 GiB limit";
        return false;
    }
    char header[8];
    encode_length(header, record.size());
    // Buffered like a command's record; the next flush_pending() writes it. If the
    // server crashes before that, replay keeps the key and it simply expires again.
    pending_.append(header, sizeof(header));
    pending_ += record;
    appended_records_++;
    return true;
}

bool Aof::flush_pending(std::string& error) {
    if(pending_.empty()) return check_sync_error(error);

    // One system call for every record buffered since the last flush.
    if(!write_all(fd_, pending_.data(), pending_.size(), error)) return false;
    pending_.clear();// clear() keeps the capacity, so the next round reuses the memory

    if(sync_policy_ == SyncPolicy::every_second){
        {
            std::lock_guard<std::mutex> lock(sync_mutex_);
            if(!dirty_){
                next_sync_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            }
            dirty_ = true;
            write_generation_++;
        }// here '}' unlocks the lock 
        // notify once per flush now, not once per command
        sync_cv_.notify_one();// wakes the condition variable 
        return check_sync_error(error);
    }

    // always: one fdatasync covers every record of this round. This is "group commit":
    // the guarantee is the same (no reply before its record is on disk), but the cost of
    // the slow disk flush is shared by all the commands in the batch.
    if(sync_file(fd_) < 0){
        error = "AOF sync failed: " + std::string(std::strerror(errno));
        return false;
    }
    return true;
}

bool Aof::current_offset(std::uint64_t& offset, std::string& error) const {// it returns the file's current position
    if(fd_ < 0){
        error = "AOF is not open";
        return false;
    }

    // 2nd argument of lseek tells move x bytes(here 0) from the 3rd argument position (which is current here).
    const off_t position = lseek(fd_, 0, SEEK_CUR);// where is the current position..
    if(position < 0){
        error = "AOF position failed: " + std::string(std::strerror(errno));
        return false;
    }
    
    offset = static_cast<std::uint64_t>(position);
    return true;
}

bool Aof::next_snapshot_offset(std::uint64_t& offset, std::string& error) const {
    std::uint64_t current;
    if(!current_offset(current, error)) return false;
    const std::size_t frame_size = checkpoint_frame_size();
    if(current > std::numeric_limits<std::uint64_t>::max() - frame_size){
        error = "AOF snapshot checkpoint exceeds the offset limit";
        return false;
    }
    offset = current + frame_size;
    return true;
}

bool Aof::append_snapshot_checkpoint(std::string_view snapshot,
                                     std::uint64_t expected_offset, std::string& error) {
    if(snapshot.size() < 4){
        error = "Snapshot checksum is missing";
        return false;
    }
    std::uint64_t next_offset;
    if(!next_snapshot_offset(next_offset, error)) return false;
    if(next_offset != expected_offset){
        error = "AOF changed during snapshot capture";
        return false;
    }
    const std::string record = checkpoint_record(snapshot.substr(snapshot.size() - 4));
    char header[8];
    encode_length(header, record.size());
    if(!write_all(fd_, header, sizeof(header), error) ||
       !write_all(fd_, record.data(), record.size(), error)) return false;
    if(sync_file(fd_) < 0){
        error = "AOF checkpoint sync failed: " + std::string(std::strerror(errno));
        return false;
    }
    return true;
}

bool Aof::check_sync_error(std::string& error) {
    std::lock_guard<std::mutex> lock(sync_mutex_);
    if(!sync_error_.empty()){
        error = sync_error_;
        return false;
    }
    return true;
}

void Aof::sync_loop() {
    std::unique_lock<std::mutex> lock(sync_mutex_);// we use unique lock becuase function needs to unlock and lock later.
    //                                                unique lock provide manual locking and unlocking
    while(true){
        if(!dirty_){
            if(stop_sync_) return;
            sync_cv_.wait(lock, [this]{ return dirty_ || stop_sync_; }/*lamdda function*/);// put the worker to sleep
            //                                                                                and this wait() function unlocks the sync mutex
            //                                                                                and on return reaquire the lock
            continue;
        }
        if(!stop_sync_ && std::chrono::steady_clock::now() < next_sync_){
            sync_cv_.wait_until(lock, next_sync_);
            continue;
        }

        const std::uint64_t syncing_generation = write_generation_;
        lock.unlock();
        const int result = sync_file(fd_);
        const int sync_errno = errno;
        lock.lock();
        if(result < 0){ 
            sync_error_ = "AOF sync failed: " +
                          std::error_code(sync_errno, std::generic_category()).message();
            return;
        }
        if(write_generation_ == syncing_generation){// checks if inbetween the syncing, is there any records to sync has come or not
            dirty_ = false;
        } else {
            next_sync_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
    }
}

/*
Close fd on a short-lived background thread (like Redis's bio_close_file). When fd is
the last reference to a file that has lost its name (the old AOF and the old snapshot,
replaced by rename()), close() frees all its data: for the 215 MB AOF of 1M keys that
took 10-20 ms, while finish_rewrite() holds the database lock. -1 is ignored.
*/
void close_in_background(int fd) {
    if(fd < 0) return;
    std::thread([fd] { close(fd); }).detach();
}

bool Aof::copy_rewrite_tail(const std::string& rewrite_path, std::uint64_t& position,
                            std::uint64_t end, std::string& error) const {
    // O_APPEND: the bytes go after the child's records and any earlier copied part.
    const int new_fd = open(rewrite_path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
    if(new_fd < 0){
        error = "AOF rewrite open failed: " + std::string(std::strerror(errno));
        return false;
    }
    std::string chunk(64 * 1024, '\0');
    while(position < end){
        const std::size_t wanted = static_cast<std::size_t>(
            std::min<std::uint64_t>(chunk.size(), end - position));
        const ssize_t received = pread(fd_, chunk.data(), wanted, static_cast<off_t>(position));
        if(received < 0 && errno == EINTR) continue;
        if(received <= 0){
            error = "AOF tail read failed";
            close(new_fd);
            return false;
        }
        if(!write_all(new_fd, chunk.data(), static_cast<std::size_t>(received), error)){
            close(new_fd);
            return false;
        }
        position += static_cast<std::uint64_t>(received);
    }
    // Synced here, outside the lock, so the sync in finish_rewrite() has little left to do.
    if(sync_file(new_fd) < 0){
        error = "AOF rewrite sync failed: " + std::string(std::strerror(errno));
        close(new_fd);
        return false;
    }
    if(close(new_fd) < 0){
        error = "AOF rewrite close failed: " + std::string(std::strerror(errno));
        return false;
    }
    return true;
}

bool Aof::finish_rewrite(const std::string& aof_path, const std::string& rewrite_path,
                         std::uint64_t rewrite_start,
                         const std::string& next_snapshot_path,
                         const std::string& snapshot_path, std::string& error) {
    /*
    Why the tail copy is needed: the child's file only knows the database as it was
    at fork time (AOF offset rewrite_start). While the child worked, clients kept
    writing, and those records went to the OLD file after rewrite_start. If we
    switched files without copying them, those writes would be lost.

    The caller holds the database lock, so no new record can be appended while we
    copy and switch: the old file's end is final for the duration of this call.
    */
    // Buffered records belong to the old file's tail too: write them first so the
    // copy below includes them.
    if(!flush_pending(error)) return false;
    std::uint64_t old_end;
    if(!current_offset(old_end, error)) return false;
    if(rewrite_start > old_end){
        error = "AOF rewrite start is past the end of the AOF";
        return false;
    }

    // Open the new file before renaming it. If opening failed after the rename, the
    // name would already point to the new file while fd_ still wrote to the old one.
    const int new_fd = open(rewrite_path.c_str(), O_RDWR | O_CLOEXEC);
    if(new_fd < 0){
        error = "AOF rewrite open failed: " + std::string(std::strerror(errno));
        return false;
    }
    
    if(lseek(new_fd, 0, SEEK_END) < 0){
        error = "AOF rewrite seek failed: " + std::string(std::strerror(errno));
        close(new_fd);
        return false;
    }

    // Copy the tail [rewrite_start, old_end) in 64 KiB chunks. pread() reads at an
    // explicit offset, so it does not move fd_'s write position.
    std::string chunk(64 * 1024, '\0');
    std::uint64_t position = rewrite_start;
    while(position < old_end){
        const std::size_t wanted = static_cast<std::size_t>(
            std::min<std::uint64_t>(chunk.size(), old_end - position));
        const ssize_t received = pread(fd_, chunk.data(), wanted, static_cast<off_t>(position));
        if(received < 0 && errno == EINTR) continue;
        if(received <= 0){
            error = "AOF tail read failed";
            close(new_fd);
            return false;
        }
        if(!write_all(new_fd, chunk.data(), static_cast<std::size_t>(received), error)){
            close(new_fd);
            return false;
        }
        position += static_cast<std::uint64_t>(received);
    }

    // The new file must be fully on disk BEFORE its name replaces the old file.
    if(sync_file(new_fd) < 0){
        error = "AOF rewrite sync failed: " + std::string(std::strerror(errno));
        close(new_fd);
        return false;
    }

    /*
    Order of the two renames (this is what makes a crash at any moment safe):
      1. AOF first. The new AOF is self-contained (it starts with commands that rebuild
         every key), so on its own it can recover everything. If we crash right after
         this rename, startup finds the OLD snapshot, its checkpoint does not match the
         new AOF, and open_and_replay() falls back to replaying the whole new AOF.
      2. Snapshot second. Now the fast path works again: load the snapshot, then
         replay only the records after its checkpoint.
    The other order would be unsafe: a new snapshot with the old AOF could point at
    an offset that means something else in the old file.
    */
    if(rename(rewrite_path.c_str(), aof_path.c_str()) < 0){
        error = "AOF rewrite rename failed: " + std::string(std::strerror(errno));
        close(new_fd);
        return false;
    }
    if(!sync_parent_directory(aof_path, error)){
        close(new_fd);
        return false;
    }

    /*
    Switch fd_ to the new file. dup2(new_fd, fd_) makes the descriptor NUMBER fd_
    refer to the new file, in one atomic step. We keep the same number on purpose:
    the every-second sync thread reads fd_ without holding our database lock, so it
    always sees a valid descriptor (old file before this line, new file after). The
    old file has already lost its name, and the kernel frees it once the last
    descriptor to it closes, which dup2() does here.
    */
    const int old_file = dup(fd_);// keeps the old file open, so dup2() does not free it here
    if(dup2(new_fd, fd_) < 0){
        error = "AOF descriptor switch failed: " + std::string(std::strerror(errno));
        if(old_file >= 0) close(old_file);
        close(new_fd);
        return false;
    }
    close_in_background(old_file);
    close(new_fd);// fd_ now refers to the same open file; this extra number is not needed
    if(lseek(fd_, 0, SEEK_END) < 0){// future appends continue after the copied tail
        error = "AOF seek failed: " + std::string(std::strerror(errno));
        return false;
    }

    // Step 2 of the order above. If this fails, recovery is still correct (slow path),
    // so the AOF switch stays done.
    // Same for the old snapshot: open it first (-1 if there is none yet), so rename()
    // does not free it, then close it in the background.
    const int old_snapshot = open(snapshot_path.c_str(), O_RDONLY | O_CLOEXEC);
    if(rename(next_snapshot_path.c_str(), snapshot_path.c_str()) < 0){
        error = "Snapshot rename failed: " + std::string(std::strerror(errno));
        if(old_snapshot >= 0) close(old_snapshot);
        return false;
    }
    close_in_background(old_snapshot);
    return sync_parent_directory(snapshot_path, error);
}

bool write_rewrite_files(const storage::Database& database, const std::string& rewrite_path,
                         const std::string& next_snapshot_path, std::string& error) {
    // O_TRUNC: a leftover file from an earlier failed rewrite is simply overwritten.
    const int fd = open(rewrite_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if(fd < 0){
        error = "AOF rewrite create failed: " + std::string(std::strerror(errno));
        return false;
    }
    RewriteWriter writer{fd, {}, {}};

    // Part 1: commands that rebuild every key. Like Redis, a key that has expired but
    // was not deleted yet is kept, with its deadline: records after the fork may
    // still change it, and its "DEL key" comes later in the AOF tail.
    for(const auto& item : database.values){
        if(!rewrite_key(writer, item.first, item.second, error)){
            close(fd);
            return false;
        }
    }

    /*
    Part 2: the checkpoint record that pairs this file with its snapshot. The
    snapshot stores "the AOF offset right after my checkpoint", and the checkpoint
    stores the snapshot's checksum. The checkpoint frame has a fixed size, so we
    know that offset before encoding: base size + checkpoint frame size.
    */
    const std::uint64_t snapshot_offset = writer.bytes_written + checkpoint_frame_size();
    const std::string snapshot = encode_snapshot(database, snapshot_offset);
    const std::string checkpoint = checkpoint_record(
        std::string_view(snapshot).substr(snapshot.size() - 4));// last 4 bytes = checksum
    writer.record = checkpoint;
    if(!writer.close_record(error) || !writer.flush(error)){
        close(fd);
        return false;
    }
    if(sync_file(fd) < 0){
        error = "AOF rewrite sync failed: " + std::string(std::strerror(errno));
        close(fd);
        return false;
    }
    if(close(fd) < 0){
        error = "AOF rewrite close failed: " + std::string(std::strerror(errno));
        return false;
    }

    // The snapshot goes to a staging name; the parent renames it into place only
    // after the new AOF is in place (see the order in finish_rewrite()).
    return save_snapshot_file(next_snapshot_path, snapshot, error);
}

}  // namespace persistence
