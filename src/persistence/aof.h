#pragma once

#include <chrono>
#include <condition_variable>// Condition variables are synchronization primitives in C++ that allow
//                              threads to wait for a specific condition to become true before continuing execution
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace storage { struct Database; }

namespace persistence {

enum class SyncPolicy {
    always,
    every_second
};

class Aof {
    private:
        int fd_ = -1;
        SyncPolicy sync_policy_;
        bool dirty_ = false;// dirty_ means record have been written since the last successfull sync
        std::chrono::steady_clock::time_point next_sync_;// stores when the next sync should happen
        std::uint64_t write_generation_ = 0;// a counter increased after each complete AOF record is written. it identifies weather
        //                                     new record arrives during the sync
        std::uint64_t appended_records_ = 0;
        std::string pending_;// framed records appended by commands but not yet written to fd_.
        //                      flush_pending() writes them all with one write() call.
        bool log_as_command_ = false;// set by note_before_command(): the next record may be the
        //                              command itself instead of the key's whole value

        std::mutex sync_mutex_;// protect the field shared by event loop and worker
        std::condition_variable sync_cv_;// let the worker sleep and lets a write or shutdown wake it
        std::thread sync_thread_;// the worker thread itself
        bool stop_sync_ = false;// Tells the worker that normal Aof destruction has begun.
        std::string sync_error_;// An error from the worker that the event loop must notice.

        void sync_loop();

    public:
        explicit Aof(SyncPolicy sync_policy = SyncPolicy::every_second)
            : sync_policy_(sync_policy) {}

        ~Aof();
        Aof(const Aof&) = delete;
        Aof& operator=(const Aof&) = delete;

        bool open_and_replay(const std::string& path, storage::Database& database,
                            std::string& error, std::uint64_t snapshot_offset = 0,
                            std::string_view snapshot_checksum = {});
                            
        // Call just BEFORE executing a command (under the same lock as the
        // append_after_command() that follows). For LPUSH, RPUSH, LPOP, RPOP, HSET, HDEL,
        // SADD and SREM on a key that exists (with or without an expiry), the record is
        // then the command itself (a few bytes) instead of the key's whole value.
        void note_before_command(const std::vector<std::string>& arguments,
                                 const storage::Database& database);

        bool append_after_command(const std::vector<std::string>& arguments,
                                const std::string& reply, storage::Database& database,
                                std::string& error);

        // Logs "DEL key" for keys that expired outside a command (expire_some()).
        // Call under the same lock, right after the deletion.
        bool append_expired(storage::Database& database, std::string& error);

        bool current_offset(std::uint64_t& offset, std::string& error) const;
        std::uint64_t appended_records() const { return appended_records_; }
        bool next_snapshot_offset(std::uint64_t& offset, std::string& error) const;

        bool append_snapshot_checkpoint(std::string_view snapshot,
                                        std::uint64_t expected_offset, std::string& error);

        bool check_sync_error(std::string& error);
        bool stop_and_sync(std::string& error);

        // true when the server was started with --aof (only then is there anything to flush).
        bool enabled() const { return fd_ >= 0; }

        /*
        Write every buffered record with one write() call, then apply the sync policy
        once: fdatasync now (always), or wake the sync thread (everysec).
        The event loop calls this once per round, BEFORE sending the replies produced
        in that round, so a client never sees "+OK" for a write that is not in the file
        yet. Callers must hold the database lock (in threaded mode), like for appends.
        */
       
        bool flush_pending(std::string& error);

        // AOF shrinking, step 3 (runs in the parent, under the database lock, after
        // the forked child succeeded). The child already wrote rewrite_path: a small
        // AOF that rebuilds the database as it was at fork time. This copies the
        // records the parent appended since then (old file bytes from rewrite_start
        // to the end) onto that file, renames it over aof_path, and makes fd_ point
        // at it. Then it renames next_snapshot_path over snapshot_path.
        bool finish_rewrite(const std::string& aof_path, const std::string& rewrite_path,
                            std::uint64_t rewrite_start,
                            const std::string& next_snapshot_path,
                            const std::string& snapshot_path, std::string& error);

        // Before finish_rewrite(): append the old file's bytes [position, end) to
        // rewrite_path, fdatasync it, and move position to end. Needs no lock: those
        // bytes are already written and never change, and only finish_rewrite() (on this
        // same thread) switches fd_. Most of the tail is copied this way while clients
        // keep running, so finish_rewrite() has only the last few records left to copy.
        bool copy_rewrite_tail(const std::string& rewrite_path, std::uint64_t& position,
                               std::uint64_t end, std::string& error) const;

};

// AOF shrinking, step 2 (runs in the forked child). Writes rewrite_path as a new,
// self-contained AOF: the commands that rebuild every live key, then a snapshot
// checkpoint record. It also saves the matching snapshot to next_snapshot_path,
// whose AOF offset points just after that checkpoint. The child's memory is a
// frozen copy-on-write view of the parent's database at fork time, so nothing
// changes while this reads it and no lock is needed.
bool write_rewrite_files(const storage::Database& database, const std::string& rewrite_path,
                         const std::string& next_snapshot_path, std::string& error);

}  // namespace persistence
