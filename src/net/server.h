#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace net {
    struct SnapshotRule {
        std::uint64_t seconds;
        std::uint64_t changes;
    };

    int run_server(std::uint16_t port, const std::string& aof_path = "",
                   bool sync_every_second = true, int io_threads = 4,
                   const std::vector<SnapshotRule>& snapshot_rules =
                       {{3600, 1}, {300, 100}, {60, 10000}});
}
