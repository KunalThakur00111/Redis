#include "server.h"

#include "../commands/command_handler.h"
#include "../persistence/aof.h"
#include "../persistence/snapshot.h"
#include "../protocol/resp_parser.h"
#include "../storage/database.h"

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <string>
#include <system_error>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/wait.h>// waitpid() and WIFEXITED, to check on the snapshot child process
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace net {
namespace {

// As in Redis (client-query-buffer-limit): enough for one command with a 512 MiB value.
// Memory is used only as bytes arrive, so a client that just announces a big value
// costs nothing.
constexpr std::size_t max_pending_input = 1024 * 1024 * 1024;
// Bytes per recv(). With at most four reads per event, a client gets 256 KiB per round,
// so a big value arrives in few rounds while other clients still get their turn.
constexpr std::size_t read_chunk_size = 64 * 1024;
/*
Not a hard limit: a reply of any size is always queued in full. Once a client's
queued output reaches this size, the server pauses that client (Client::input_paused):
it runs none of its further requests and stops reading its socket until the output
drains below this size again. So a client that reads slowly or never holds at most
about this much plus one reply, and TCP itself makes it slow down its sending.
It is 64 MiB, not smaller, because a client that sends a whole pipeline before reading
any reply must not get stuck: while its replies are paused it cannot finish sending.
Up to 64 MiB of replies are buffered for it, as real Redis would (which has no limit).
*/
constexpr std::size_t max_pending_output = 64 * 1024 * 1024;

static_assert(std::atomic<bool>::is_always_lock_free,
              "SIGINT shutdown needs a lock-free atomic flag");

std::atomic<bool> stop_requested{false};// handles ctrl+c 

void request_stop(int) {// when ctrl+c enters, kernels runs this function immediately
    stop_requested.store(true, std::memory_order_relaxed);
}

struct Client {
    int socket;
    std::string input;
    std::string output;
    bool read_closed = false;// client have nothing to send, in that case this is used( after clearing output buffer, close socket)
    bool closed_after_reply = false;// client send the invalid arguments, after replying close this socket
    std::uint32_t watched_events = EPOLLIN;
    bool awaiting_flush = false;// got new replies this round; they may only be sent after the
    //                             AOF records of this round are flushed (see send_after_flush())
    bool input_paused = false;// output reached max_pending_output: run no more requests and read
    //                           nothing until it drains below that (the event handler resumes it)
    protocol::ParseProgress parse_progress{};// how far the incomplete request in `input` is parsed
    // Last, so the positional Client{socket, {}, {}, false, false, EPOLLIN} below is unchanged.
    std::size_t output_sent = 0;// bytes at the front of output already sent (see send_pending())
};

/*
recv() for a client. Normally into `buffer` (the caller appends it to client.input).
But while a big argument is arriving (see ParseProgress::big_argument), straight into
that argument, which already has room for all of it: a 1 MB SET was otherwise copied
from `buffer`, again each time client.input grew, and again out of client.input. Then
`direct` is true and the bytes are already in place. `asked` is how much recv() was
asked for.
*/
ssize_t receive_input(Client& client, char* buffer, std::size_t buffer_size,
                      std::size_t& asked, bool& direct) {
    protocol::ParseProgress& progress = client.parse_progress;
    direct = progress.big_length > 0 && progress.big_argument.size() < progress.big_length + 2;
    if (!direct) {
        asked = buffer_size;
        return recv(client.socket, buffer, buffer_size, 0);
    }
    const std::size_t have = progress.big_argument.size();
    // At most 4 MiB per recv(), so a huge argument's buffer grows as data arrives.
    asked = std::min<std::size_t>(progress.big_length + 2 - have, 4 * 1024 * 1024);
    ssize_t received = -1;
    progress.big_argument.resize_and_overwrite(have + asked, [&](char* data, std::size_t) {
        received = recv(client.socket, data + have, asked, 0);
        return have + (received > 0 ? static_cast<std::size_t>(received) : 0);
    });
    return received;
}

// Queued output not sent yet: output minus the part send_pending() already sent.
std::size_t pending_output(const Client& client) {
    return client.output.size() - client.output_sent;
}

// Put a socket in nonblocking mode so accept/recv/send never wait for data.
bool make_nonblocking(int socket) {
    int flags = fcntl(socket, F_GETFL, 0);// to change the property of open descriptor
    // conceptually it's signature is  ==>  int fcntl(int fd, int operation,...)

    // F_GETFL means get file status flag
    // F_SETFL means set file status flag

    return flags >= 0 && fcntl(socket, F_SETFL, flags | O_NONBLOCK /* this just sets the new flag of non blocking while keeping other flags too, that's why OR*/) == 0; 
    // 0 on success and -1 on failure that's why ==0 check
}

bool enable_tcp_nodelay(int socket) {// it turns nagle algorithm off( small/tiny packets do not have to wait to make big enough size for transfer)
    int enabled = 1;
    return setsockopt(socket, IPPROTO_TCP, TCP_NODELAY,
                      &enabled, sizeof(enabled)) == 0;
}

// EAGAIN and EWOULDBLOCK mean the socket can be retried later.
bool would_block() {// means nothing more right now.
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

// Parse every complete request currently buffered and queue its reply.
bool process_input(Client& client, storage::Database& database,
                   persistence::Aof& aof, bool& aof_failed) {
    // Bytes of finished requests; erased once at the end, not after every request, since
    // with 64 KiB reads the buffer can hold thousands of small pipelined requests.
    std::size_t consumed = 0;
    while (true) {
        if (pending_output(client) >= max_pending_output) {// see max_pending_output
            client.input_paused = true;
            client.input.erase(0, consumed);
            return true;
        }
        auto request = protocol::parse_request(client.input, consumed, client.parse_progress);
        if (request.status == protocol::ParseStatus::incomplete) {
            client.input.erase(0, consumed);
            return true;
        }

        if (request.status == protocol::ParseStatus::invalid) {
            std::string replyy = "-ERR Protocol error: " + request.error + "\r\n";
            client.output += replyy;
            client.closed_after_reply = true;
            return true;// if we return false, then that will immideatly remove this client, that's why return true
        }
        if (request.arguments.empty()) {// an empty inline line runs nothing (see parse_inline())
            consumed += request.consumed;
            continue;
        }

        aof.note_before_command(request.arguments, database);// see Aof::note_before_command()
        std::string reply = commands::execute_command(request.arguments, database);
        std::string aof_error;
        if(!aof.append_after_command(request.arguments, reply, database, aof_error)){
            std::cerr << aof_error << '\n';
            aof_failed = true;
            return false;
        }

        if (client.output.empty()) client.output = std::move(reply);// no copy (see send_pending())
        else client.output += reply;
        consumed += request.consumed;
    }
}

// At most this much output is sent to one client per event (Redis: NET_MAX_WRITES_PER_EVENT),
// so a client reading a huge reply quickly cannot keep the other clients waiting.
constexpr std::size_t max_send_per_event = 1024 * 1024;

/*
Send queued output until it is all sent, the kernel's socket buffer is full, or
max_send_per_event bytes went out. Sent bytes are not erased after every send(): that
moved the whole rest of a big reply to the front each time (a 1 MB reply sent in 200 KB
pieces copied 2 MB for nothing). output_sent marks them instead; the buffer is emptied
once everything is sent, or compacted once the sent part is at least half of it, so a
client whose output never fully drains still does not grow it without limit.
*/
bool send_pending(Client& client) {
    std::size_t sent_now = 0;
    ssize_t sent = 1;
    while (client.output_sent < client.output.size() && sent_now < max_send_per_event) {
        sent = send(client.socket, client.output.data() + client.output_sent,
                    client.output.size() - client.output_sent, MSG_NOSIGNAL);
        if (sent > 0) {
            client.output_sent += static_cast<std::size_t>(sent);
            sent_now += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && errno == EINTR) continue;
        break;
    }
    if (client.output_sent == client.output.size()) {
        client.output.clear();
        client.output_sent = 0;
    } else if (client.output_sent * 2 >= client.output.size()) {
        client.output.erase(0, client.output_sent);
        client.output_sent = 0;
    }
    if (sent > 0 || (sent < 0 && would_block())) {
        return true;
    }
    if (sent == 0) {
        std::cerr << "Send returned zero for nonempty output\n";
    } 
    else {
        std::cerr << "Send failed: " << errno << '\n';
    }
    return false;
}

// Watch for writes only while a reply is queued, and stop watching reads after EOF.
bool update_client_events(int epoll_fd, Client& client) {
    std::uint32_t wanted = (client.read_closed || client.closed_after_reply || client.input_paused) ? 0U : static_cast<std::uint32_t>(EPOLLIN);
    
    // A paused client also waits for EPOLLOUT: the next one after its output has
    // drained lets the event handler resume it, even if the output is already empty.
    if (!client.output.empty() || client.input_paused) {
        wanted |= EPOLLOUT;
    }

    if (wanted == client.watched_events) {
        return true;
    }

    if(wanted == 0){
        if(epoll_ctl(epoll_fd, EPOLL_CTL_DEL, client.socket, nullptr) < 0){
            std::cerr << "Epoll client pause failed: " << errno << '\n';
            return false;
        }
        client.watched_events = 0;
        return true;
    }

    epoll_event event{};
    event.events = wanted;
    event.data.fd = client.socket;// if it was removed during a pause, ADD registers it again
    if (epoll_ctl(epoll_fd, client.watched_events == 0 ? EPOLL_CTL_ADD : EPOLL_CTL_MOD/*for modification*/, client.socket, &event) < 0) {
        std::cerr << "Epoll client update failed: " << errno << '\n';
        return false;
    }
    client.watched_events = wanted;
    return true;
}

/*
Called at the end of an event-loop round, after Aof::flush_pending(), for every
client that got new replies in that round. Returns true if the client must be removed.

Two things happen here:
  1. The replies were held back during the round, because the AOF records behind them
     were only in memory. Now they are in the file, so the replies may go out.
  2. We send them right away instead of waiting for the next epoll_wait() to report
     EPOLLOUT. The socket is almost always writable, so this usually empties the
     output buffer at once, and update_client_events() never needs to add EPOLLOUT.
     That saves two epoll_ctl() calls and one loop round per request.
*/
bool send_after_flush(int epoll_fd, Client& client) {
    client.awaiting_flush = false;
    if(!send_pending(client)) return true;
    if((client.read_closed || client.closed_after_reply) && client.output.empty() &&
       !client.input_paused) return true;// a paused client still has requests to run
    return !update_client_events(epoll_fd, client);// EPOLLOUT only if the kernel buffer was full
}

// Close all client sockets when the event loop stops.
void close_clients(const std::unordered_map<int, Client>& clients) {
    for (const auto& entry : clients) {
        close(entry.first);
    }
}

// At most this many accept() calls per event-loop round (Redis: MAX_ACCEPTS_PER_CALL).
// With only 16, thousands of clients connecting at once can overflow the kernel's queue
// of waiting connections; a client whose connection is dropped there retries after 1-3 s.
constexpr int max_accepts_per_round = 1000;
constexpr std::size_t max_pending_connections = 1024;// at most 1024 newly assigned sockets waiting in one worker's connection inbox
//                                                       (more than one round's accepts, so none is refused)
constexpr std::size_t max_batch_reply = 64 * 1024;// a batch's replies move to client.output once this big,
//                                                  so up to 64 MiB of replies are never held twice in memory
constexpr std::size_t max_commands_per_batch = 64;// process up to 64 commands before removing consumed input.

bool notify_eventfd(int fd) {// to wake eventfd
    const std::uint64_t one = 1;
    while(true){
        ssize_t written = write(fd, &one, sizeof(one));
        if(written == static_cast<ssize_t>(sizeof(one))) return true;
        if(written < 0 && errno == EINTR) continue;
        return written < 0 && errno == EAGAIN;
    }
}

bool drain_eventfd(int fd) {
    std::uint64_t count;
    while(true){
        ssize_t received = read(fd, &count, sizeof(count));
        if(received == static_cast<ssize_t>(sizeof(count))) continue;
        if(received < 0 && errno == EINTR) continue;
        return received < 0 && errno == EAGAIN;
    }
}

struct DirectExecution {// every worker share this
    storage::Database& database;
    persistence::Aof& aof;
    std::mutex mutex;
    std::atomic<bool> failed{false};// a worker raise when something fatal happens( aof write failure or epoll failure )
};

/*
Periodic snapshots that also shrink the AOF (like Redis BGSAVE + BGREWRITEAOF).

Earlier, encode_snapshot() ran here while holding the database mutex, so every
client waited until the whole database was encoded (about 1.6 s for 1M keys).
Now we fork() instead:

  1. Parent, under the lock: remember where the AOF ends (rewrite_start_), then
     fork(). fork() copies only the page table, not the data, so this pause takes
     milliseconds. Then unlock: clients continue right away.
  2. Child: its memory is a copy-on-write view frozen at the fork moment. It writes
     a new, small AOF that rebuilds that state, and the matching snapshot
     (persistence::write_rewrite_files), then exits.
  3. Parent, later, in poll(): waitpid(WNOHANG) tells us the child has finished.
     Without the lock, Aof::copy_rewrite_tail() appends most of the records written
     since the fork (see catch_up()). Then, under the lock, Aof::finish_rewrite()
     appends the last few and swaps the new AOF and snapshot into place.
*/
class RuntimeSnapshots {
    std::string path_;// final snapshot file: <aof>.snapshot
    std::string aof_path_;// the live AOF file
    std::string rewrite_path_;// the child's new AOF, before it is renamed over aof_path_
    std::string next_snapshot_path_;// the child's new snapshot, before it is renamed over path_
    storage::Database& database_;
    persistence::Aof& aof_;
    const std::vector<SnapshotRule>& rules_;
    pid_t child_ = -1;// process id of the running child, or -1 when none is running
    std::uint64_t rewrite_start_ = 0;// AOF offset at fork time: records after it are copied by the parent
    std::uint64_t saved_records_ = 0;
    std::uint64_t captured_records_ = 0;
    std::chrono::steady_clock::time_point last_snapshot_ =
        std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point captured_at_{};// fork time; becomes last_snapshot_ on success
    std::chrono::steady_clock::time_point retry_after_{};
    bool catching_up_ = false;// the child succeeded; the tail is being copied (see catch_up())
    int catch_up_steps_ = 0;

    // finish_rewrite() copies at most this much under the lock (about 1 ms here); more
    // is copied first by catch_up() without it.
    static constexpr std::uint64_t max_locked_tail = 1024 * 1024;
    // With one I/O thread every copy pauses the clients anyway, so copy at most this much
    // per loop turn; after max_catch_up_steps turns, finish even if more arrived meanwhile.
    static constexpr std::uint64_t single_thread_step = 4 * 1024 * 1024;
    static constexpr int max_catch_up_steps = 64;

    void remove_partial_files() {
        unlink(rewrite_path_.c_str());
        unlink(next_snapshot_path_.c_str());
    }

    // Check on the child. wait = false: return at once if it is still running
    // (WNOHANG). wait = true: block until it exits (used at shutdown).
    // Returns false only for a fatal AOF error, which stops the server.
    bool collect(bool wait, std::mutex* execution_mutex, std::string& error) {
        if(catching_up_) return catch_up(wait, execution_mutex, error);
        if(child_ < 0) return true;

        int status = 0;
        pid_t result;
        do {
            result = waitpid(child_, &status, wait ? 0 : WNOHANG);
        } while(result < 0 && errno == EINTR);
        if(result == 0) return true;// still running; check again on the next loop turn
        child_ = -1;// it has exited, and waitpid() has removed its process-table entry

        const bool child_ok = result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if(!child_ok){
            std::cerr << "Background snapshot child failed\n";
            remove_partial_files();
            retry_after_ = std::chrono::steady_clock::now() + std::chrono::minutes(1);
            return true;// the old AOF and old snapshot are untouched, so nothing is lost
        }

        catching_up_ = true;
        catch_up_steps_ = 0;
        return catch_up(wait, execution_mutex, error);
    }

    /*
    Copy the AOF records written since the fork onto the child's new AOF, then switch
    files. Copying 10 MB of tail under the lock paused every client for 20-30 ms, so:
    while more than max_locked_tail is left, copy it WITHOUT the lock (the clients keep
    running: with I/O workers, this thread is not one of them). Records appended
    meanwhile are picked up by the next pass. When little is left, finish under the
    lock. With one I/O thread (no mutex), copy one step per loop turn instead, so the
    pause is split into small ones. all = true (shutdown): finish now.
    */
    bool catch_up(bool all, std::mutex* execution_mutex, std::string& error) {
        while(!all && catch_up_steps_ < max_catch_up_steps){
            std::uint64_t end = 0;
            {
                // Under the lock: buffered records are written first, so end is final.
                std::unique_lock<std::mutex> lock;
                if(execution_mutex) lock = std::unique_lock<std::mutex>(*execution_mutex);
                if(!aof_.flush_pending(error) || !aof_.current_offset(end, error)) return false;
            }
            if(end - rewrite_start_ <= max_locked_tail) break;
            if(!execution_mutex) end = std::min(end, rewrite_start_ + single_thread_step);
            if(!aof_.copy_rewrite_tail(rewrite_path_, rewrite_start_, end, error)){
                // Like a failed child: drop the partial files and keep the old AOF.
                std::cerr << error << '\n';
                error.clear();
                remove_partial_files();
                catching_up_ = false;
                retry_after_ = std::chrono::steady_clock::now() + std::chrono::minutes(1);
                return true;
            }
            catch_up_steps_++;
            if(!execution_mutex) return true;// continue on the next loop turn
        }

        // The lock keeps workers from appending while the tail is copied and the file switched.
        std::unique_lock<std::mutex> lock;
        if(execution_mutex) lock = std::unique_lock<std::mutex>(*execution_mutex);
        if(!aof_.finish_rewrite(aof_path_, rewrite_path_, rewrite_start_,
                                next_snapshot_path_, path_, error)) return false;

        catching_up_ = false;
        saved_records_ = captured_records_;
        last_snapshot_ = captured_at_;// the data is from fork time, so time the next snapshot from then
        return true;
    }

public:
    RuntimeSnapshots(const std::string& aof_path, storage::Database& database,
                     persistence::Aof& aof, const std::vector<SnapshotRule>& rules)
        : path_(aof_path.empty() ? "" : aof_path + ".snapshot"),
          aof_path_(aof_path),
          rewrite_path_(aof_path + ".rewrite.tmp"),
          next_snapshot_path_(aof_path + ".snapshot.next"),
          database_(database), aof_(aof), rules_(rules) {}

    ~RuntimeSnapshots() {
        std::string ignored_error;
        finish(nullptr, ignored_error);
    }

    bool poll(std::mutex* execution_mutex, std::string& error) {
        if(!collect(false, execution_mutex, error)) return false;
        if(path_.empty() || child_ >= 0 || catching_up_) return true;// no AOF, or a child is already working (or its snapshot is still being finished)

        const auto now = std::chrono::steady_clock::now();
        if(now < retry_after_) return true;

        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            now - last_snapshot_).count();

        bool time_ready = false;

        for(const SnapshotRule& rule : rules_){
            if(elapsed >= static_cast<std::int64_t>(rule.seconds)) time_ready = true;
        }
        
        if(!time_ready) return true;

        std::unique_lock<std::mutex> lock;

        if(execution_mutex) lock = std::unique_lock<std::mutex>(*execution_mutex);

        const std::uint64_t records = aof_.appended_records();
        bool due = false;

        for(const SnapshotRule& rule : rules_){
            if(elapsed >= static_cast<std::int64_t>(rule.seconds) &&
               records - saved_records_ >= rule.changes) due = true;
        }

        if(!due) return true;

        // Records still buffered in memory are part of the database the child will see,
        // so write them first: then the file offset below really marks "everything before
        // the fork".
        if(!aof_.flush_pending(error)) return false;

        // Everything up to this offset will be inside the child's files; records
        // appended after it are copied over by the parent in finish_rewrite().
        if(!aof_.current_offset(rewrite_start_, error)) return false;

        /*
        fork() returns twice: 0 in the child, the child's pid in the parent.
        We hold the database lock here, so no worker is halfway through changing a
        map: the child's frozen copy is consistent.
        Only this thread exists in the child. Other threads' locks may be copied in a
        locked state with no owner, so the child must not touch them (the AOF sync
        mutex, std::cerr). It only reads the database and writes its own files.
        */
        const pid_t pid = fork();
        if(pid == 0){
            std::string child_error;
            const bool ok = persistence::write_rewrite_files(
                database_, rewrite_path_, next_snapshot_path_, child_error);
            if(!ok){
                // write() to stderr directly instead of std::cerr (see the note above).
                const std::string message = child_error + "\n";
                const ssize_t ignored = write(STDERR_FILENO, message.data(), message.size());
                (void)ignored;
            }
            // _exit(), not exit() or return: skip destructors and atexit handlers, which
            // belong to the parent (they would join threads that do not exist here).
            _exit(ok ? 0 : 1);
        }
        if(pid < 0){
            std::cerr << "Snapshot fork failed: " << errno << '\n';
            retry_after_ = std::chrono::steady_clock::now() + std::chrono::minutes(1);
            return true;
        }

        child_ = pid;
        captured_records_ = records;
        captured_at_ = now;
        return true;// lock is released here; clients continue while the child works
    }

    // Wait for a running child and finish its rewrite. Call only after workers stopped.
    bool finish(std::mutex* execution_mutex, std::string& error) {
        return collect(true, execution_mutex, error);
    }
};

// After assignment, only this worker thread reads or changes its client sockets.
class IoWorker {
    DirectExecution& direct_execution_;
    int epoll_fd_ = -1;// this worker's own epoll watcher
    int wake_fd_ = -1;// this worker's own main-to-worker bell
    std::thread thread_;// the OS thread running this worker
    std::mutex inbox_mutex_;// protects its connection inbox
    std::deque<int> connections_;// new socket assigned by main
    std::unordered_map<int, Client> clients_;// it's currently owned client records
    std::vector<int> waiting_clients_;// sockets with replies held until this round's AOF flush

    void remove_client(int socket) {
        epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, socket, nullptr);
        close(socket);
        clients_.erase(socket);
    }

    bool process_input(Client& client) {
        while(!client.closed_after_reply){
            std::size_t consumed = 0;
            std::size_t commands_this_batch = 0;
            std::string reply;
            /*
            Taken before the batch's first command and held until the batch ends, instead
            of once per command: a client that pipelines 16 commands made the workers pass
            the lock back and forth 16 times. Measured with redis-benchmark -P 16 on 2 CPUs
            (3 threads): see the report. The batch is bounded (max_commands_per_batch).
            */
            std::unique_lock<std::mutex> lock(direct_execution_.mutex, std::defer_lock);

            // stop at max_pending_output: the client is then paused (see input_paused below)
            while(commands_this_batch < max_commands_per_batch && reply.size() < max_batch_reply &&
                  pending_output(client) + reply.size() < max_pending_output){
                auto parsed = protocol::parse_request(client.input, consumed, client.parse_progress);
                if(parsed.status == protocol::ParseStatus::incomplete) break;

                if(parsed.status == protocol::ParseStatus::invalid){
                    reply += "-ERR Protocol error: " + parsed.error + "\r\n";
                    client.output += reply;
                    client.input.clear();
                    client.closed_after_reply = true;
                    return true;
                }
                if(parsed.arguments.empty()){// an empty inline line runs nothing (see parse_inline())
                    consumed += parsed.consumed;
                    continue;
                }

                std::string aof_error;
                std::string command_reply;
                {
                    if(!lock.owns_lock()) lock.lock();
                    direct_execution_.aof.note_before_command(// see Aof::note_before_command()
                        parsed.arguments, direct_execution_.database);
                    command_reply = commands::execute_command(
                        parsed.arguments, direct_execution_.database);

                    if(!direct_execution_.aof.append_after_command(
                            parsed.arguments, command_reply,
                            direct_execution_.database, aof_error)){

                        std::cerr << aof_error << '\n';
                        
                        direct_execution_.failed.store(true, std::memory_order_relaxed);
                        stop_requested.store(true, std::memory_order_relaxed);
                        return false;
                    }
                }

                if(reply.empty()) reply = std::move(command_reply);// a big reply is not copied again
                else reply += command_reply;
                consumed += parsed.consumed;
                commands_this_batch++;
            }
            if(lock.owns_lock()) lock.unlock();

            if(consumed == 0) break;
            if(client.output.empty()) client.output = std::move(reply);// no copy (see send_pending())
            else client.output += reply;
            client.input.erase(0, consumed);
        }
        client.input_paused = pending_output(client) >= max_pending_output;// see max_pending_output
        return true;
    }

    bool handle_client_event(int socket, std::uint32_t events) {
        auto it = clients_.find(socket);
        if(it == clients_.end()) return true;
        Client& client = it->second;
        bool remove = (events & EPOLLERR) != 0;
        const std::size_t output_before = client.output.size();// to notice new replies below

        // Paused earlier (see max_pending_output) and its output has drained since: run
        // the requests that are already buffered, then read again as usual.
        if(!remove && client.input_paused && pending_output(client) < max_pending_output){
            client.input_paused = false;
            if(!process_input(client)) remove = true;
        }

        if(!remove && !client.read_closed && !client.input_paused &&
           !client.closed_after_reply && (events & (EPOLLIN | EPOLLHUP)) != 0){

            int reads_this_turn = 0;
            while(reads_this_turn < 4){

                char buffer[read_chunk_size];
                std::size_t asked = 0;
                bool direct = false;// see receive_input()
                ssize_t received = receive_input(client, buffer, sizeof(buffer), asked, direct);

                if(received > 0){
                    std::size_t count = static_cast<std::size_t>(received);
                    if(!direct && count > max_pending_input - client.input.size()){
                        std::cerr << "Client input buffer limit reached\n";
                        remove = true;
                        break;
                    }

                    if(!direct) client.input.append(buffer, count);
                    if(!process_input(client)){
                        remove = true;
                        break;
                    }

                    if(client.closed_after_reply || client.input_paused) break;
                    // Fewer bytes than asked for: the socket is empty now, so another recv()
                    // would only return EAGAIN. Level triggering reports it again if more arrives.
                    if(count < asked) break;
                } 
                else if(received == 0){
                    client.read_closed = true;
                    break;
                } 
                else if(would_block() || errno == EINTR){
                    break;
                } 
                else {
                    std::cerr << "Receive failed: " << errno << '\n';
                    remove = true;
                    break;
                }
                reads_this_turn++;
            }
        }

        // New replies this round: hold them (and everything queued before them, to keep
        // the order) until the end of the round, when flush_and_send() writes the AOF first.
        if(!remove && client.output.size() > output_before && !client.awaiting_flush){
            client.awaiting_flush = true;
            waiting_clients_.push_back(socket);
        }

        if(!remove && !client.awaiting_flush && (events & EPOLLOUT) != 0) remove = !send_pending(client);

        if((client.read_closed || client.closed_after_reply) &&
           client.output.empty() && !client.input_paused) remove = true;

        // A waiting client is sent to and re-registered in flush_and_send(); doing it here
        // too would add EPOLLOUT now and remove it again a moment later.
        if(!remove && !client.awaiting_flush) remove = !update_client_events(epoll_fd_, client);

        if(remove) remove_client(socket);

        return !direct_execution_.failed.load(std::memory_order_relaxed);
    }

    /*
    End of an event-loop round: one AOF flush for all the commands this worker ran in
    the round, then send the replies that were waiting for it.
    The flush takes the database lock because Aof::pending_ is shared by all workers.
    If another worker already flushed our records, pending_ is simply empty: those
    records are in the file, so our replies are safe to send either way.
    */
    bool flush_and_send() {
        if(waiting_clients_.empty()) return true;

        if(direct_execution_.aof.enabled()){
            std::string aof_error;
            std::lock_guard<std::mutex> lock(direct_execution_.mutex);
            if(!direct_execution_.aof.flush_pending(aof_error)){
                std::cerr << aof_error << '\n';
                direct_execution_.failed.store(true, std::memory_order_relaxed);
                stop_requested.store(true, std::memory_order_relaxed);
                return false;
            }
        }

        for(int socket : waiting_clients_){
            auto it = clients_.find(socket);
            if(it == clients_.end()) continue;// removed later in the same round
            if(send_after_flush(epoll_fd_, it->second)) remove_client(socket);
        }
        waiting_clients_.clear();
        return true;
    }

    bool process_inbox() {// main has send something to this worker
        std::deque<int> connections;
        {
            std::lock_guard<std::mutex> lock(inbox_mutex_);
            connections.swap(connections_);// swap moves pending connections into the local deque.
            //                      damn!! this makes the locked section very short
        }

        for(int socket : connections){
            epoll_event event{};
            event.events = EPOLLIN;
            event.data.fd = socket;
            if(epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, socket, &event) < 0){
                std::cerr << "Epoll client registration failed: " << errno << '\n';
                close(socket);
                continue;
            }
            clients_.emplace(socket, Client{socket, {}, {}, false, false, EPOLLIN});
        }
        return true;
    }

    void run() {
        std::array<epoll_event, 128> ready_events{};

        while(!stop_requested.load(std::memory_order_relaxed)){

            int ready = epoll_wait(epoll_fd_, ready_events.data(),
                                   static_cast<int>(ready_events.size()), 100);

            if(ready < 0){
                if(errno == EINTR) continue;
                std::cerr << "I/O worker epoll wait failed: " << errno << '\n';
                direct_execution_.failed.store(true, std::memory_order_relaxed);
                stop_requested.store(true, std::memory_order_relaxed);
                break;
            }

            for(int i = 0; i < ready; i++){
                if(stop_requested.load(std::memory_order_relaxed)) break;

                int socket = ready_events[static_cast<std::size_t>(i)].data.fd;

                if(socket == wake_fd_){// main puts a connection in its inbox
                    if(!drain_eventfd(wake_fd_) || !process_inbox()){
                        direct_execution_.failed.store(true, std::memory_order_relaxed);
                        stop_requested.store(true, std::memory_order_relaxed);
                        break;
                    }
                } 

                else if(!handle_client_event(socket, ready_events[static_cast<std::size_t>(i)].events)){
                    break;
                }
            }

            // Every ready client of this round has been handled: flush the AOF once and
            // send the replies that waited for it.
            if(!flush_and_send()) break;

            if(stop_requested.load(std::memory_order_relaxed)) break;
        }

        for(const auto& entry : clients_) close(entry.first);
        clients_.clear();
    }

public:
    IoWorker(DirectExecution& direct_execution)
        : direct_execution_(direct_execution) {}

    ~IoWorker() {
        if(thread_.joinable()) thread_.join();
        for(int socket : connections_) close(socket);
        if(wake_fd_ >= 0) close(wake_fd_);
        if(epoll_fd_ >= 0) close(epoll_fd_);
    }

    bool start() {
        epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
        wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);// eventfd is a bell that wakes the thread after work is put in its queue.
        if(epoll_fd_ < 0 || wake_fd_ < 0){
            std::cerr << "I/O worker setup failed: " << errno << '\n';
            return false;
        }
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.fd = wake_fd_;
        if(epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &event) < 0){
            std::cerr << "I/O worker wake registration failed: " << errno << '\n';
            return false;
        }
        try {
            thread_ = std::thread(&IoWorker::run, this);
        } 
        catch(const std::system_error& failure){
            std::cerr << "I/O worker start failed: " << failure.what() << '\n';
            return false;
        }
        return true;
    }

    bool add_connection(int socket) {
        bool wake = false;
        {

            std::lock_guard<std::mutex> lock(inbox_mutex_);

            if(connections_.size() == max_pending_connections) return false;
            wake = connections_.empty();
            connections_.push_back(socket);

        }
        if(wake && !notify_eventfd(wake_fd_)){
            direct_execution_.failed.store(true, std::memory_order_relaxed);
            stop_requested.store(true, std::memory_order_relaxed);
        }
        return true;
    }

    void wake() { notify_eventfd(wake_fd_); }
    void join() { if(thread_.joinable()) thread_.join(); }
};

// The main thread accepts clients.
int run_threaded_loop(int listener, int epoll_fd, storage::Database& database,
                      persistence::Aof& aof, std::uint16_t port, int io_threads,
                      const std::string& aof_path,
                      const std::vector<SnapshotRule>& snapshot_rules,
                      const std::string& bind_address) {

    DirectExecution direct_execution{database, aof, {}};
    RuntimeSnapshots snapshots(aof_path, database, aof, snapshot_rules);

    std::vector<std::unique_ptr<IoWorker>> workers;
    workers.reserve(static_cast<std::size_t>(io_threads - 1));// one is main thread so that's why (io_threads - 1)
    bool started = true;
    for(int i = 1; i < io_threads; i++){
        auto worker = std::make_unique<IoWorker>(direct_execution);
        if(!worker->start()){
            started = false;
            break;
        }
        workers.push_back(std::move(worker));
    }

    if(!started){
        stop_requested.store(true, std::memory_order_relaxed);
        for(auto& worker : workers) worker->wake();
        for(auto& worker : workers) worker->join();
        return 1;
    }

    int exit_status = 0;
    std::size_t next_worker = 0;
    std::array<epoll_event, 128> ready_events{};
    std::cout << "Listening on " << bind_address << ':' << port << " with " << io_threads
              << " I/O threads (including acceptor)\n";

    while(!stop_requested.load(std::memory_order_relaxed)){

        int ready = epoll_wait(epoll_fd, ready_events.data(),
                               static_cast<int>(ready_events.size()), 100);

        if(ready < 0){
            if(errno == EINTR) continue;
            std::cerr << "Epoll wait failed: " << errno << '\n';
            exit_status = 1;
            break;
        }

        if(direct_execution.failed.load(std::memory_order_relaxed)){
            exit_status = 1;
            break;
        }

        std::string aof_error;
        if(!aof.check_sync_error(aof_error)){
            std::cerr << aof_error << '\n';
            exit_status = 1;
            break;
        }

        std::string snapshot_error;
        if(!snapshots.poll(&direct_execution.mutex, snapshot_error)){
            std::cerr << snapshot_error << '\n';
            exit_status = 1;
            break;
        }

        for(int i = 0; i < ready; i++){
            
            if(stop_requested.load(std::memory_order_relaxed)) break;

            int socket = ready_events[static_cast<std::size_t>(i)].data.fd;

            if(socket != listener) continue;
            int accepted = 0;
            while(accepted < max_accepts_per_round){
                int connection = accept(listener, nullptr, nullptr);
                if(connection < 0){
                    if(!would_block() && errno != EINTR)
                        std::cerr << "Accept failed: " << errno << '\n';
                    break;
                }
                accepted++;
                if(!make_nonblocking(connection) || !enable_tcp_nodelay(connection)){
                    close(connection);
                    continue;
                }

                IoWorker& worker = *workers[next_worker];
                next_worker = (next_worker + 1) % workers.size();
                if(!worker.add_connection(connection)) close(connection);
            }
        }

        if(exit_status != 0 || stop_requested.load(std::memory_order_relaxed)) break;

        if(direct_execution.failed.load(std::memory_order_relaxed)){
            exit_status = 1;
            break;
        }

        std::lock_guard<std::mutex> lock(direct_execution.mutex);
        database.expire_some(20);
        std::string expire_error;
        if(!direct_execution.aof.append_expired(database, expire_error)){// "DEL key" for each expired key
            std::cerr << expire_error << '\n';
            exit_status = 1;
            break;
        }
    }

    stop_requested.store(true, std::memory_order_relaxed);
    for(auto& worker : workers) worker->wake();
    for(auto& worker : workers) worker->join();
    {
        // Workers have stopped, so no lock is needed while the child's rewrite is finished.
        std::string snapshot_error;
        if(!snapshots.finish(nullptr, snapshot_error)){
            std::cerr << snapshot_error << '\n';
            exit_status = 1;
        }
    }

    if(direct_execution.failed.load(std::memory_order_relaxed)) exit_status = 1;
    return exit_status;
}

bool save_shutdown_snapshot(const std::string& aof_path, storage::Database& database,
                            persistence::Aof& aof, std::string& error) {

    // aof_path: the user’s AOF filename, such as build/data.aof.                            
    if(aof_path.empty()) return true;// if the server started without --aof, this steps does nothing. it return success becuase there
    //                                  is no AOF and this optional snapshot operation is not enabled.

    std::uint64_t aof_offset;
    if(!aof.next_snapshot_offset(aof_offset, error)) return false;
    
    const std::string data = persistence::encode_snapshot(database, aof_offset);
    if(!aof.append_snapshot_checkpoint(data, aof_offset, error)) return false;
    return persistence::save_snapshot_file(aof_path + ".snapshot", data, error);
}

}  // namespace

int run_server(std::uint16_t port, const std::string& aof_path,
               bool sync_every_second, int io_threads,
               const std::vector<SnapshotRule>& snapshot_rules,
               const std::string& bind_address) {

    storage::Database database;
    persistence::Aof aof(sync_every_second ? persistence::SyncPolicy::every_second
                                            : persistence::SyncPolicy::always);


    stop_requested.store(false, std::memory_order_relaxed);
    struct sigaction interrupt_action{};
    interrupt_action.sa_handler = request_stop;// We are giving Linux the function to call for SIGINT.

    if(sigemptyset(&interrupt_action.sa_mask) < 0 ||
       sigaction(SIGINT, &interrupt_action, nullptr) < 0){// tells linux when this process recieves ctrl + c, call request_stop. 
        std::cerr << "SIGINT handler setup failed: " << errno << '\n';
        return 1;
    }
    // SIGTERM is what kill, systemctl stop and docker stop send: shut down the same
    // clean way as Ctrl+C (sync the AOF, save the shutdown snapshot), as Redis does.
    if(sigaction(SIGTERM, &interrupt_action, nullptr) < 0){
        std::cerr << "SIGTERM handler setup failed: " << errno << '\n';
        return 1;
    }

    std::string aof_error;
    std::string snapshot_data;
    std::uint64_t snapshot_offset = 0;
    if(!aof_path.empty()){
        // A crash while a snapshot child was working can leave its unfinished files.
        // They are never needed for recovery: until finish_rewrite() renames them,
        // the old AOF and old snapshot are still complete. So delete them.
        unlink((aof_path + ".rewrite.tmp").c_str());
        unlink((aof_path + ".snapshot.next").c_str());

        bool snapshot_found = false;
        if(!persistence::load_snapshot_file(aof_path + ".snapshot", snapshot_data,
                                            snapshot_found, aof_error)){
            std::cerr << aof_error << '\n';
            return 1;
        }
        if(snapshot_found){
            storage::Database restored;
            if(persistence::decode_snapshot(snapshot_data, restored,
                                             snapshot_offset, aof_error)){
                database = std::move(restored);
            } 
            else {
                std::cerr << "Snapshot ignored: " << aof_error << '\n';
                snapshot_data.clear();
            }
        }
    }

    const std::string snapshot_checksum = snapshot_data.empty() ? "" :
        snapshot_data.substr(snapshot_data.size() - 4);// the final four bytes of a valid snapshot are it's checksum

    if(!aof.open_and_replay(aof_path, database, aof_error,
                            snapshot_offset, snapshot_checksum)){
        std::cerr << aof_error << '\n';
        return 1;
    }
    database.keep_arguments = aof.enabled();// see Database::keep_arguments

    if(stop_requested.load(std::memory_order_relaxed)) return 0;

    // Create the TCP socket that accepts new clients.
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        std::cerr << "Socket creation failed: " << errno << '\n';
        return 1;
    }
    // Allow a quick restart after a previous server instance exits.
    int reuse_address = 1;
    if (setsockopt(listener, SOL_SOCKET/* it means this is on socket level*/, SO_REUSEADDR, &reuse_address,
                   sizeof(reuse_address)) < 0) {
        std::cerr << "SO_REUSEADDR failed: " << errno << '\n';
        close(listener);
        return 1;
    }

    // Accept IPv4 connections on bind_address only: 127.0.0.1 (the default) is this
    // machine only, 0.0.0.0 is every local network interface. inet_pton() turns the
    // text "a.b.c.d" into the 4-byte address (returns 1 on success).
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (inet_pton(AF_INET, bind_address.c_str(), &address.sin_addr) != 1) {
        std::cerr << "Invalid bind address: " << bind_address << '\n';
        close(listener);
        return 1;
    }

    if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 ||
        listen(listener, SOMAXCONN) < 0 || !make_nonblocking(listener)) {
        std::cerr << "Listener setup failed: " << errno << '\n';
        close(listener);
        return 1;
    }

    // Create the kernel event watcher; its descriptor must be closed on shutdown.
    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd < 0) {
        std::cerr << "Epoll creation failed: " << errno << '\n';
        close(listener);
        return 1;
    }

    // Ask epoll to report when the listener has a connection ready to accept.
    epoll_event listener_event{};
    listener_event.events = EPOLLIN; // Report when accept() can receive a connection. and it is bitmap
    listener_event.data.fd = listener; // Identify this socket in epoll_wait() results.
    // Add the listener to this epoll instance with the event mask above.
    if (epoll_ctl(epoll_fd/*which epoll instance to change*/, EPOLL_CTL_ADD/*for adding the events*/, listener/*which descriptor to add*/, &listener_event/*what kind of that socket is*/) < 0) {
        std::cerr << "Epoll listener registration failed: " << errno << '\n';
        close(epoll_fd);
        close(listener);
        return 1;
    }

    if(io_threads > 1){
        int exit_status = run_threaded_loop(listener, epoll_fd, database, aof,
                                             port, io_threads, aof_path,
                                             snapshot_rules, bind_address);
        close(epoll_fd);
        close(listener);
        if(!aof.stop_and_sync(aof_error)){
            std::cerr << aof_error << '\n';
            exit_status = 1;
        }
        if(exit_status == 0 && !save_shutdown_snapshot(aof_path, database, aof, aof_error)){
            std::cerr << aof_error << '\n';
            exit_status = 1;
        }
        return exit_status;
    }

    std::unordered_map<int, Client> clients;
    std::vector<int> waiting_clients;// sockets with replies held until this round's AOF flush
    RuntimeSnapshots snapshots(aof_path, database, aof, snapshot_rules);
    int exit_status = 0;
    bool aof_failed = false;
    std::cout << "Listening on " << bind_address << ':' << port << '\n';

    // One epoll_wait() returns readiness for both the listener and clients.
    std::array<epoll_event, 128> ready_events{};
    while (!stop_requested.load(std::memory_order_relaxed)) {
        int ready = epoll_wait(
                    epoll_fd, 
                    ready_events.data(),// a pointer where linux write the data on return; and it is overwrite on every iteration.
                    static_cast<int>(ready_events.size()),// max size of data return
                    100// its argument is a timeout in milliseconds.
                );
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::cerr << "Epoll wait failed: " << errno << '\n';
            exit_status = 1;
            break;
        }
        if(!aof.check_sync_error(aof_error)){
            std::cerr << aof_error << '\n';
            exit_status = 1;
            break;
        }

        std::string snapshot_error;
        if(!snapshots.poll(nullptr, snapshot_error)){
            std::cerr << snapshot_error << '\n';
            exit_status = 1;
            break;
        }

        for (int i = 0; i < ready; i++) {
            if(stop_requested.load(std::memory_order_relaxed)) break;

            if(aof_failed) break;

            const epoll_event& ready_event = ready_events[static_cast<std::size_t>(i)];
            int socket = ready_event.data.fd;

            if (socket == listener) {
                // Level triggering reports the listener again if max_accepts_per_round
                // accepts leave work.
                int accepted = 0;
                while (accepted < max_accepts_per_round) {
                    int connection = accept(listener, nullptr, nullptr);
                    if (connection < 0) {
                        if (!would_block() && errno != EINTR) {
                            std::cerr << "Accept failed: " << errno << '\n';
                        }
                        break;
                    }
                    accepted++;

                    if (!make_nonblocking(connection) || !enable_tcp_nodelay(connection)) {
                        close(connection);
                        continue;
                    }

                    // The new socket needs its own registration for read events.
                    epoll_event client_event{};
                    client_event.events = EPOLLIN;
                    client_event.data.fd = connection;
                    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, connection,
                                  &client_event) < 0) {
                        std::cerr << "Epoll client registration failed: " << errno << '\n';
                        close(connection);
                        continue;
                    }
                    clients.emplace(connection, Client{connection, {}, {}, false,false,EPOLLIN});
                }
                continue;
            }

            auto it = clients.find(socket);
            if (it == clients.end()) {
                continue;
            }
            Client& client = it->second;
            bool remove = (ready_event.events & EPOLLERR) != 0;
            const std::size_t output_before = client.output.size();// to notice new replies below

            // Same as in IoWorker::handle_client_event(): resume a paused client once
            // its output has drained.
            if (!remove && client.input_paused && pending_output(client) < max_pending_output) {
                client.input_paused = false;
                if (!process_input(client, database, aof, aof_failed)) remove = true;
            }

            if (!remove && !client.read_closed && !client.input_paused &&
                (ready_event.events & (EPOLLIN | EPOLLHUP)) != 0 && !client.closed_after_reply) {
                // At most four successful reads per event so other clients get time.
                int reads_this_turn = 0;
                while (reads_this_turn < 4) {
                    char buffer[read_chunk_size];
                    std::size_t asked = 0;
                    bool direct = false;// see receive_input()
                    ssize_t received = receive_input(client, buffer, sizeof(buffer), asked, direct);
                    if (received > 0) {
                        auto count = static_cast<std::size_t>(received);
                        if (!direct && count > max_pending_input - client.input.size()) {
                            std::cerr << "Client input buffer limit reached\n";
                            remove = true;
                            break;
                        }
                        if (!direct) client.input.append(buffer, count);
                        if (!process_input(client, database, aof, aof_failed)) {
                            remove = true;
                            break;
                        }
                        if(client.closed_after_reply || client.input_paused) break;
                        if (count < asked) break;// the socket is empty (see IoWorker::handle_client_event())
                    } 
                    else if (received == 0) {
                        client.read_closed = true;
                        break;
                    } 
                    else if (would_block() || errno == EINTR) {
                        break;
                    } 
                    else {
                        std::cerr << "Receive failed: " << errno << '\n';
                        remove = true;
                        break;
                    }
                    reads_this_turn++;
                }
            }

            // Same as in IoWorker::handle_client_event(): new replies wait for the AOF
            // flush at the end of this round.
            if (!remove && client.output.size() > output_before && !client.awaiting_flush) {
                client.awaiting_flush = true;
                waiting_clients.push_back(socket);
            }
            if (!remove && !client.awaiting_flush && (ready_event.events & EPOLLOUT) != 0) {
                remove = !send_pending(client);
            }
            if (client.read_closed && client.output.empty() && !client.input_paused) {
                remove = true;
            }
            if(client.closed_after_reply && client.output.empty()){
                remove = true;
            }
            if (!remove && !client.awaiting_flush) {
                remove = !update_client_events(epoll_fd, client);
            }
            if (remove) {
                // Remove the registration before closing and forgetting the client.
                epoll_ctl(epoll_fd, EPOLL_CTL_DEL, client.socket, nullptr);
                close(client.socket);
                clients.erase(it);
            }
        }

        // End of the round: one AOF write (and at most one fdatasync) for every command
        // of this round, then the held replies go out. No lock: this mode has one thread.
        if(!aof_failed && aof.enabled() && !waiting_clients.empty() &&
           !aof.flush_pending(aof_error)){
            std::cerr << aof_error << '\n';
            aof_failed = true;
        }
        if(!aof_failed){
            for(int socket : waiting_clients){
                auto waiting = clients.find(socket);
                if(waiting == clients.end()) continue;// removed earlier in this round
                if(send_after_flush(epoll_fd, waiting->second)){
                    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, socket, nullptr);
                    close(socket);
                    clients.erase(waiting);
                }
            }
        }
        waiting_clients.clear();

        if(aof_failed){
            exit_status = 1;
            break;
        }
        database.expire_some(20);
        if(!aof.append_expired(database, aof_error)){// "DEL key" for each expired key
            std::cerr << aof_error << '\n';
            exit_status = 1;
            break;
        }
    }
    
    close_clients(clients);
    close(epoll_fd);
    close(listener);
    {
        std::string snapshot_error;
        if(!snapshots.finish(nullptr, snapshot_error)){
            std::cerr << snapshot_error << '\n';
            exit_status = 1;
        }
    }
    if(!aof.stop_and_sync(aof_error)){
        std::cerr << aof_error << '\n';
        exit_status = 1;
    }
    if(exit_status == 0 && !save_shutdown_snapshot(aof_path, database, aof, aof_error)){
        std::cerr << aof_error << '\n';
        exit_status = 1;
    }
    return exit_status;
}

}  // namespace net


/*

about eventfd:-
Why is a bell necessary? Main can be asleep inside epoll wait , waiting for network activity. A worker adding an
item to a normal Ct* deque does not automatically wake Linux's epoll wait . Writing to an eventfd does,
because main registered that descriptor with epoll.

*/
