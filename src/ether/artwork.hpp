#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "ether/session.hpp"
#include "ui/paint.hpp"

namespace ether {

// Only issued Ether image tickets are accepted. Never send credentials to a
// host supplied by a catalogue card.
std::string artworkPath(const EtherSettings&, std::string_view ticket, bool hero);
std::shared_ptr<const ui::Image> decodeArtwork(std::string_view bytes, bool hero);

// High-throughput Stremio-grade artwork engine:
//   - 6 parallel worker threads for burst shelf loading (no serial bottleneck)
//   - Bounded persistent disk cache (64 MiB / 512 files, hashed safe names)
//   - Bounded 48 MiB / 192-entry RAM LRU cache for instant scroll-back
class Artwork {
public:
    static constexpr std::size_t kWorkerCount = 4;
    static constexpr std::size_t kMaxPrefetch = 64;

    Artwork();
    ~Artwork();
    void configure(EtherSettings settings, Transport transport);
    void setCacheDirectory(std::string dir);
    void beginFrame();
    std::shared_ptr<const ui::Image> lookup(std::string_view ticket, bool hero);
    // Low-priority background prefetch for off-screen cards & adjacent heroes.
    // Never preempts visible on-screen artwork in `queue_`.
    void prefetch(std::string_view ticket, bool hero);
    void clearPrefetch();
    void endFrame();
    void stop();
    bool stopped() const { return activeWorkers_.load() == 0; }
    std::uint64_t revision() const { return revision_.load(std::memory_order_acquire); }

private:
    struct Entry {
        std::shared_ptr<const ui::Image> image;
        uint64_t used = 0;
        std::chrono::steady_clock::time_point retry{};
    };
    struct Job {
        std::string path;
        bool hero = false;
        bool operator==(const Job&) const = default;
    };
    void run();
    void evict();
    std::string diskPathFor(std::string_view serverId, std::string_view path) const;
    std::string readDisk(const std::string& file) const;
    void writeDisk(const std::string& file, std::string_view bytes);
    void pruneDiskIfNeeded();

    EtherSettings settings_;
    Transport transport_;
    std::string cacheDir_;
    uint64_t generation_ = 0;
    uint64_t frame_ = 0;
    std::size_t bytes_ = 0;
    std::map<std::string, Entry, std::less<>> cache_;
    std::deque<Job> visible_;
    std::deque<Job> queue_;
    std::deque<Job> prefetchQueue_;
    std::set<std::string> inFlight_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool closing_ = false;
    std::atomic<int> activeWorkers_{0};
    std::atomic<std::uint64_t> cancelGen_{0};
    std::atomic<std::uint64_t> revision_{0};
    std::atomic<std::size_t> diskWrites_{0};
    std::shared_ptr<std::stop_source> cancelSource_{std::make_shared<std::stop_source>()};
    std::vector<std::thread> workers_;
};

} // namespace ether
