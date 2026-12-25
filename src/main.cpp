#include "net/server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sched.h>
#include <sys/prctl.h>

#include <charconv>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string_view>
#include <system_error>
#include <string>
#include <vector>

/*
The default number of I/O threads, from the CPUs this process may run on
(sched_getaffinity, so "taskset -c 0,1" counts as 2):
  1 CPU:    1 (one loop, no lock). Two workers on one CPU keep pausing each other,
            and those waits became the slowest 1% of requests (measured: p99 3.1 ms
            with 3 threads, 0.36 ms with 1).
  2-4 CPUs: 3 (the accepting thread and 2 workers). On 2 CPUs this measured 43-53% more
            requests per second than 1 thread. With 1,000+ clients its p99 was about the
            same or lower; with 50 clients it was 20% higher (0.47 ms instead of 0.39).
            --io-threads 1 is the choice for the lowest tail with few clients.
  5+ CPUs:  4 (3 workers).
Never 2: that is one worker plus a thread that only accepts, and it measured the same as
1 thread or slower in every test. --io-threads N still chooses any number from 1 to 16.
*/
int default_io_threads() {
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    if(sched_getaffinity(0, sizeof(cpus), &cpus) != 0) return 1;
    const int count = CPU_COUNT(&cpus);
    if(count <= 1) return 1;
    return count <= 4 ? 3 : 4;
}

int main(int argc, char* argv[]) {
    /*
    Transparent huge pages off for this process, as Redis does (its disable-thp option).
    With them on, the first touch of each new 2 MB region zeroes all of it at once:
    measured while adding 3 million keys, about 30 pauses of 2-4 ms right after the
    keyspace table grew, and 1 with them off. They also make every write after a
    snapshot's fork() copy 2 MB instead of 4 KB. If prctl() fails, nothing else changes.
    */
    prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0);

    std::uint16_t port = 6379;
    std::string aof_path;
    bool port_seen = false;
    bool aof_seen = false;
    bool fsync_seen = false;
    bool io_threads_seen = false;
    bool save_seen = false;
    bool bind_seen = false;
    std::string bind_address = "127.0.0.1";// this machine only; --bind 0.0.0.0 for every interface
    bool sync_every_second = true;
    int io_threads = default_io_threads();
    std::vector<net::SnapshotRule> snapshot_rules{{3600, 1}, {300, 100}, {60, 10000}};

    // Accept --port and --aof in either order, once each.
    for(int i = 1; i < argc; i += 2){
        if(i + 1 >= argc) break;
        const std::string_view option(argv[i]);

        if(option == "--port" && !port_seen){
            const std::string_view text(argv[i + 1]);
            unsigned int requested_port = 0;
            const auto result = std::from_chars(
                text.data(), text.data() + text.size(), requested_port);
            if(result.ec != std::errc{} ||
               result.ptr != text.data() + text.size() ||
               requested_port < 1 || requested_port > 65535) break;
            port = static_cast<std::uint16_t>(requested_port);
            port_seen = true;
        } else if(option == "--aof" && !aof_seen && argv[i + 1][0] != '\0'){
            aof_path = argv[i + 1];
            aof_seen = true;
        } else if(option == "--aof-fsync" && !fsync_seen){
            const std::string_view policy(argv[i + 1]);
            if(policy != "always" && policy != "everysec") break;
            sync_every_second = policy == "everysec";
            fsync_seen = true;
        } else if(option == "--io-threads" && !io_threads_seen){
            const std::string_view text(argv[i + 1]);
            int requested_threads = 0;
            const auto result = std::from_chars(
                text.data(), text.data() + text.size(), requested_threads);
            if(result.ec != std::errc{} ||
               result.ptr != text.data() + text.size() ||
               requested_threads < 1 || requested_threads > 16) break;
            io_threads = requested_threads;
            io_threads_seen = true;
        } else if(option == "--bind" && !bind_seen){
            // An IPv4 address such as 127.0.0.1 or 0.0.0.0; inet_pton() returns 1 if it is valid.
            in_addr parsed{};
            if(inet_pton(AF_INET, argv[i + 1], &parsed) != 1) break;
            bind_address = argv[i + 1];
            bind_seen = true;
        } else if(option == "--save"){
            const std::string_view text(argv[i + 1]);
            const std::size_t separator = text.find(':');
            if(separator == std::string_view::npos) break;
            std::uint64_t seconds = 0;
            std::uint64_t changes = 0;
            const auto seconds_result = std::from_chars(
                text.data(), text.data() + separator, seconds);
            const auto changes_result = std::from_chars(
                text.data() + separator + 1, text.data() + text.size(), changes);
            if(seconds_result.ec != std::errc{} ||
               seconds_result.ptr != text.data() + separator ||
               changes_result.ec != std::errc{} ||
               changes_result.ptr != text.data() + text.size() ||
               seconds == 0 || seconds > static_cast<std::uint64_t>(
                   std::numeric_limits<std::int64_t>::max()) || changes == 0) break;
            if(!save_seen) snapshot_rules.clear();
            snapshot_rules.push_back({seconds, changes});
            save_seen = true;
        } else {
            break;
        }

        if(i + 2 == argc){
            if(fsync_seen && !aof_seen) break;
            if(save_seen && !aof_seen) break;
            return net::run_server(port, aof_path, sync_every_second,
                                   io_threads, snapshot_rules, bind_address);
        }
    }

    if(argc == 1) return net::run_server(port, aof_path, sync_every_second, io_threads);
    std::cerr << "Usage: " << argv[0]
              << " [--port 1-65535] [--aof path] [--aof-fsync always|everysec]"
              << " [--io-threads 1-16] [--save seconds:changes]... [--bind IPv4 address]\n";
    return 1;
}
