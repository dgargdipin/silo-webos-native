#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include "ether/session.hpp"
#include "ui/paint.hpp"

namespace ether {

// Only issued Ether image tickets are accepted. Never send credentials to a
// host supplied by a catalogue card.
std::string artworkPath(const EtherSettings&, std::string_view ticket, bool hero);
std::shared_ptr<const ui::Image> decodeArtwork(std::string_view bytes, bool hero);

class Artwork {
public:
    Artwork();
    ~Artwork();
    void configure(EtherSettings settings, Transport transport);
    void beginFrame();
    std::shared_ptr<const ui::Image> lookup(std::string_view ticket, bool hero);
    void endFrame();
    void stop();
    bool stopped() const { return stopped_.load(); }

private:
    struct Entry {
        std::shared_ptr<const ui::Image> image;
        uint64_t used = 0;
        std::chrono::steady_clock::time_point retry{};
    };
    struct Job {
        std::string path;
        bool hero;
        bool operator==(const Job&) const = default;
    };
    void run();
    void evict();
    EtherSettings settings_;
    Transport transport_;
    uint64_t generation_ = 0, frame_ = 0;
    std::size_t bytes_ = 0;
    std::map<std::string, Entry, std::less<>> cache_;
    std::deque<Job> visible_, queue_;
    std::optional<Job> active_;
    std::stop_source cancel_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool closing_ = false;
    std::atomic<bool> stopped_{false};
    std::thread worker_;
};
} // namespace ether
