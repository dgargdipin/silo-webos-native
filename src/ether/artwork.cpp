#include "ether/artwork.hpp"

#include <algorithm>
#include <array>
#include <csetjmp>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <jpeglib.h>
#include <png.h>
#include <sstream>
#include <utility>
#include <vector>
#ifdef __linux__
#include <sys/resource.h>
#endif

namespace ether {
namespace {

constexpr size_t kBudget = 64 * 1024 * 1024;
constexpr size_t kMaxEntries = 320;
constexpr size_t kMaxEncoded = 4 * 1024 * 1024;
constexpr uint64_t kDiskBudgetBytes = 128ULL * 1024 * 1024;
constexpr size_t kDiskMaxFiles = 1500;

bool sane(unsigned w, unsigned h) {
    return w && h && w <= 4096 && h <= 4096 && uint64_t(w) * h <= 9'000'000;
}

uint64_t fnv1a64(std::string_view data) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : data) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

bool validImageMagic(std::string_view bytes) {
    if (bytes.size() < 8) return false;
    if (bytes.starts_with("\xff\xd8")) return true;
    return bytes.starts_with("\x89PNG\r\n\x1a\n");
}

struct Jpeg {
    jpeg_decompress_struct decoder{};
    jpeg_error_mgr errors{};
    std::jmp_buf failure;
    ~Jpeg() { jpeg_destroy_decompress(&decoder); }
};

std::shared_ptr<const ui::Image> buildHeroFrost(const ui::Image& art) {
    constexpr int w = 48, h = 27;
    auto image = std::make_shared<ui::Image>();
    image->width = w;
    image->height = h;
    image->rgba.resize(size_t(w) * h * 4, 255);
    const bool hasRgba =
        art.width > 0 && art.height > 0 && art.rgba.size() == size_t(art.width) * art.height * 4;
    const bool hasRgb =
        !hasRgba && art.width > 0 && art.height > 0 &&
        art.rgb.size() == size_t(art.width) * art.height * 3;
    if (!hasRgba && !hasRgb) return image;
    const uint8_t* src = hasRgba ? art.rgba.data() : art.rgb.data();
    const int stride = hasRgba ? 4 : 3;
    std::array<int, w * h * 3> samples{};
    for (int y = 0; y < 4 * h; ++y) {
        const int iy = (2 * y + 1) * art.height / (8 * h);
        for (int x = 0; x < 4 * w; ++x) {
            const int ix = (2 * x + 1) * art.width / (8 * w);
            const size_t srcIdx = (size_t(iy) * art.width + ix) * stride;
            const size_t dstIdx = 3 * size_t((y / 4) * w + (x / 4));
            samples[dstIdx + 0] += src[srcIdx + 0];
            samples[dstIdx + 1] += src[srcIdx + 1];
            samples[dstIdx + 2] += src[srcIdx + 2];
        }
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t outIdx = (size_t(y) * w + x) * 4;
            for (int c = 0; c < 3; ++c) {
                int sum = 0;
                for (int j = -1; j <= 1; ++j) {
                    const int row = std::clamp(y + j, 0, h - 1) * w;
                    for (int i = -1; i <= 1; ++i)
                        sum += samples[3 * (row + std::clamp(x + i, 0, w - 1)) + c] *
                               (i == 0 ? 2 : 1) * (j == 0 ? 2 : 1);
                }
                image->rgba[outIdx + c] = static_cast<uint8_t>(sum / 256);
            }
            image->rgba[outIdx + 3] = 255;
        }
    }
    return image;
}

bool readJpeg(Jpeg& state, std::string_view bytes, int limit, ui::Image& out) {
    auto& d = state.decoder;
    d.err = jpeg_std_error(&state.errors);
    state.errors.error_exit = [](j_common_ptr c) {
        std::longjmp(static_cast<Jpeg*>(c->client_data)->failure, 1);
    };
    state.errors.output_message = [](j_common_ptr) {};
    d.client_data = &state;
    if (setjmp(state.failure)) return false;
    jpeg_create_decompress(&d);
    jpeg_mem_src(&d, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
    if (jpeg_read_header(&d, TRUE) != JPEG_HEADER_OK || !sane(d.image_width, d.image_height))
        return false;
#ifdef JCS_EXT_RGBA
    d.out_color_space = JCS_EXT_RGBA;
#else
    d.out_color_space = JCS_RGB;
#endif
    d.scale_num = 1;
    d.scale_denom = 1;
    while (d.scale_denom < 8 && std::max(d.image_width, d.image_height) > limit * d.scale_denom)
        d.scale_denom *= 2;
    // For 1920px hero backdrops, use libjpeg-turbo's fast 5/8 IDCT downscale
    // (1200x675 RGBA = 3.2 MB instead of 8.3 MB) — 2.56x faster decode & GPU
    // upload with identical crispness under the OLED vignette.
    if (limit >= 1600 && d.scale_denom == 1 && d.image_width >= 1600) {
        d.scale_num = 5;
        d.scale_denom = 8;
    }
    if (!jpeg_start_decompress(&d)) return false;
    out.width = d.output_width;
    out.height = d.output_height;
    if (d.output_components == 4) {
        out.rgba.resize(size_t(out.width) * out.height * 4);
        while (d.output_scanline < d.output_height) {
            JSAMPROW row = out.rgba.data() + size_t(d.output_scanline) * out.width * 4;
            if (jpeg_read_scanlines(&d, &row, 1) != 1) return false;
        }
    } else if (d.output_components == 3) {
        std::vector<uint8_t> rowBuf(size_t(out.width) * 3);
        out.rgba.resize(size_t(out.width) * out.height * 4);
        while (d.output_scanline < d.output_height) {
            const size_t y = d.output_scanline;
            JSAMPROW row = rowBuf.data();
            if (jpeg_read_scanlines(&d, &row, 1) != 1) return false;
            uint8_t* dst = out.rgba.data() + y * out.width * 4;
            for (int x = 0; x < out.width; ++x) {
                dst[x * 4 + 0] = rowBuf[x * 3 + 0];
                dst[x * 4 + 1] = rowBuf[x * 3 + 1];
                dst[x * 4 + 2] = rowBuf[x * 3 + 2];
                dst[x * 4 + 3] = 255;
            }
        }
    } else {
        return false;
    }
    return jpeg_finish_decompress(&d) && state.errors.num_warnings == 0;
}

} // namespace

std::string artworkPath(const EtherSettings& settings, std::string_view ticket, bool hero) {
    if (ticket.empty() || ticket.size() > 1024) return {};
    constexpr std::string_view endpoint = "/api/v2/images/";
    if (!ticket.starts_with(endpoint)) {
        const auto scheme = settings.baseUrl.find("://");
        if (scheme == std::string::npos) return {};
        const auto path = settings.baseUrl.find('/', scheme + 3);
        if (path == std::string::npos) return {};
        std::string_view prefix = std::string_view(settings.baseUrl).substr(path);
        while (prefix.ends_with('/')) prefix.remove_suffix(1);
        if (!ticket.starts_with(prefix)) return {};
        ticket.remove_prefix(prefix.size());
        if (!ticket.starts_with(endpoint)) return {};
    }
    ticket.remove_prefix(endpoint.size());
    if (const auto q = ticket.find('?'); q != ticket.npos) {
        const auto query = ticket.substr(q);
        if (!query.starts_with("?w=") || query.size() <= 3 ||
            query.substr(3).find_first_not_of("0123456789") != query.npos)
            return {};
        ticket = ticket.substr(0, q);
    }
    if (ticket.empty() || ticket == "." || ticket == ".." ||
        ticket.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.~") != ticket.npos)
        return {};
    return std::string(endpoint) + std::string(ticket) + (hero ? "?w=1920" : "?w=500");
}

std::shared_ptr<const ui::Image> decodeArtwork(std::string_view bytes, bool hero) {
    if (bytes.size() < 8 || bytes.size() > kMaxEncoded) return {};
    auto out = std::make_shared<ui::Image>();
    if (bytes.starts_with("\xff\xd8")) {
        Jpeg decoder;
        if (!readJpeg(decoder, bytes, hero ? 1920 : 768, *out)) return {};
    } else {
        png_image p{};
        p.version = PNG_IMAGE_VERSION;
        if (!png_image_begin_read_from_memory(&p, bytes.data(), bytes.size())) return {};
        const unsigned limit = hero ? 1920 : 1024;
        if (!sane(p.width, p.height) || std::max(p.width, p.height) > limit) {
            png_image_free(&p);
            return {};
        }
        p.format = PNG_FORMAT_RGB;
        out->width = p.width;
        out->height = p.height;
        out->rgb.assign(PNG_IMAGE_SIZE(p), 0);
        const png_color background{11, 12, 16};
        if (!png_image_finish_read(&p, &background, out->rgb.data(), 0, nullptr)) return {};
    }
    if (hero) out->frost = buildHeroFrost(*out);
    return out;
}

Artwork::Artwork() {
    workers_.reserve(kWorkerCount);
    activeWorkers_.store(static_cast<int>(kWorkerCount));
    for (std::size_t i = 0; i < kWorkerCount; ++i) {
        workers_.emplace_back([this] { run(); });
    }
}

Artwork::~Artwork() {
    stop();
    for (auto& w : workers_) {
        if (w.joinable()) w.join();
    }
}

void Artwork::stop() {
    std::shared_ptr<std::stop_source> oldCancel;
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
        cancelGen_.fetch_add(1);
        oldCancel = cancelSource_;
    }
    if (oldCancel) oldCancel->request_stop();
    cv_.notify_all();
}

void Artwork::setCacheDirectory(std::string dir) {
    std::lock_guard lock(mutex_);
    cacheDir_ = std::move(dir);
    if (!cacheDir_.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(cacheDir_, ec);
    }
}

void Artwork::configure(EtherSettings settings, Transport transport) {
    std::shared_ptr<std::stop_source> oldCancel;
    {
        std::lock_guard lock(mutex_);
        ++generation_;
        cancelGen_.fetch_add(1);
        oldCancel = std::exchange(cancelSource_, std::make_shared<std::stop_source>());
        cache_.clear();
        queue_.clear();
        prefetchQueue_.clear();
        visible_.clear();
        inFlight_.clear();
        bytes_ = 0;
        settings_ = std::move(settings);
        transport_ = std::move(transport);
    }
    if (oldCancel) oldCancel->request_stop();
}

void Artwork::beginFrame() {
    std::lock_guard lock(mutex_);
    ++frame_;
    visible_.clear();
}

std::shared_ptr<const ui::Image> Artwork::lookup(std::string_view ticket, bool hero) {
    if (ticket.empty()) return {};
    std::lock_guard lock(mutex_);
    if (closing_ || !transport_ || settings_.token.empty()) return {};
    Job job{artworkPath(settings_, ticket, hero), hero};
    if (job.path.empty()) return {};
    if (auto it = cache_.find(job.path); it != cache_.end()) {
        auto& e = it->second;
        e.used = frame_;
        if (e.image || std::chrono::steady_clock::now() < e.retry) return e.image;
    }
    if (visible_.size() < 32 && std::find(visible_.begin(), visible_.end(), job) == visible_.end())
        visible_.push_back(std::move(job));
    return {};
}

void Artwork::prefetch(std::string_view ticket, bool hero) {
    if (ticket.empty()) return;
    std::lock_guard lock(mutex_);
    if (closing_ || !transport_ || settings_.token.empty()) return;
    if (prefetchQueue_.size() >= kMaxPrefetch) return;
    Job job{artworkPath(settings_, ticket, hero), hero};
    if (job.path.empty()) return;
    if (inFlight_.contains(job.path)) return;
    if (const auto it = cache_.find(job.path); it != cache_.end()) {
        if (it->second.image || std::chrono::steady_clock::now() < it->second.retry) return;
    }
    if (std::find(queue_.begin(), queue_.end(), job) != queue_.end()) return;
    if (std::find(prefetchQueue_.begin(), prefetchQueue_.end(), job) != prefetchQueue_.end()) return;
    prefetchQueue_.push_back(std::move(job));
    cv_.notify_one();
}

void Artwork::clearPrefetch() {
    std::lock_guard lock(mutex_);
    prefetchQueue_.clear();
}

void Artwork::endFrame() {
    std::lock_guard lock(mutex_);
    queue_.clear();
    for (auto& job : visible_) {
        if (inFlight_.contains(job.path)) continue;
        const auto it = cache_.find(job.path);
        if (it == cache_.end() ||
            (!it->second.image && std::chrono::steady_clock::now() >= it->second.retry)) {
            queue_.push_back(std::move(job));
        }
    }
    if (!queue_.empty()) cv_.notify_all();
}

void Artwork::evict() {
    while (bytes_ > kBudget || cache_.size() > kMaxEntries) {
        const auto victim = std::min_element(
            cache_.begin(), cache_.end(),
            [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
        if (victim->second.image)
            bytes_ -= victim->second.image->rgba.size() + victim->second.image->rgb.size();
        cache_.erase(victim);
    }
}

std::string Artwork::diskPathFor(std::string_view serverId, std::string_view path) const {
    if (cacheDir_.empty()) return {};
    std::string key;
    key.reserve(serverId.size() + 1 + path.size());
    key.append(serverId);
    key.push_back('|');
    key.append(path);
    const uint64_t h1 = fnv1a64(key);
    key.push_back('!');
    const uint64_t h2 = fnv1a64(key);
    char name[40];
    std::snprintf(name, sizeof(name), "%016llx%016llx.img",
                  static_cast<unsigned long long>(h1),
                  static_cast<unsigned long long>(h2));
    return cacheDir_ + "/" + name;
}

std::string Artwork::readDisk(const std::string& file) const {
    if (file.empty()) return {};
    std::error_code ec;
    const auto sz = std::filesystem::file_size(file, ec);
    if (ec || sz < 8 || sz > kMaxEncoded) return {};
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    std::string out(static_cast<std::size_t>(sz), '\0');
    in.read(out.data(), static_cast<std::streamsize>(sz));
    if (!in || !validImageMagic(out)) return {};
    return out;
}

void Artwork::writeDisk(const std::string& file, std::string_view bytes) {
    if (file.empty() || !validImageMagic(bytes) || bytes.size() > kMaxEncoded) return;
    const std::string tmp = file + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out) return;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, file, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return;
    }
    if ((diskWrites_.fetch_add(1) & 31) == 0) pruneDiskIfNeeded();
}

void Artwork::pruneDiskIfNeeded() {
    namespace fs = std::filesystem;
    if (cacheDir_.empty()) return;
    std::error_code ec;
    struct Item {
        fs::path path;
        uint64_t size;
        fs::file_time_type mtime;
    };
    std::vector<Item> items;
    uint64_t total = 0;
    for (const auto& e : fs::directory_iterator(cacheDir_, ec)) {
        if (!e.is_regular_file(ec)) continue;
        if (e.path().extension() != ".img") continue;
        const uint64_t sz = e.file_size(ec);
        if (ec) continue;
        total += sz;
        items.push_back({e.path(), sz, e.last_write_time(ec)});
    }
    if (total <= kDiskBudgetBytes && items.size() <= kDiskMaxFiles) return;
    std::sort(items.begin(), items.end(),
              [](const Item& a, const Item& b) { return a.mtime < b.mtime; });
    std::size_t idx = 0;
    while (idx < items.size() &&
           (total > kDiskBudgetBytes || items.size() - idx > kDiskMaxFiles)) {
        fs::remove(items[idx].path, ec);
        total = total > items[idx].size ? total - items[idx].size : 0;
        ++idx;
    }
}

void Artwork::run() {
#ifdef __linux__
    // Background JPEG decode & TLS fetches must never preempt the 60 Hz UI
    // thread or webOS Wayland compositor on a 4-core TV SoC.
    setpriority(PRIO_PROCESS, 0, 10);
#endif
    for (;;) {
        Job job;
        uint64_t generation = 0;
        uint64_t myCancel = 0;
        std::shared_ptr<std::stop_source> cancelSource;
        Transport transport;
        EtherSettings settings;
        std::string diskFile;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] {
                return closing_ || !queue_.empty() || !prefetchQueue_.empty();
            });
            if (closing_) break;
            if (!queue_.empty()) {
                job = std::move(queue_.front());
                queue_.pop_front();
            } else {
                job = std::move(prefetchQueue_.front());
                prefetchQueue_.pop_front();
            }
            if (inFlight_.contains(job.path)) continue;
            inFlight_.insert(job.path);
            generation = generation_;
            myCancel = cancelGen_.load();
            cancelSource = cancelSource_;
            transport = transport_;
            settings = settings_;
            diskFile = diskPathFor(settings.serverId.empty() ? settings.baseUrl : settings.serverId,
                                   job.path);
        }

        // 1. Check persistent flash cache first (< 1 ms, zero network!).
        std::shared_ptr<const ui::Image> image;
        if (!diskFile.empty()) {
            const std::string cached = readDisk(diskFile);
            if (!cached.empty()) image = decodeArtwork(cached, job.hero);
        }

        // 2. Miss: fetch over network in parallel across 6 workers and persist.
        const std::stop_token cancelToken =
            cancelSource ? cancelSource->get_token() : std::stop_token{};
        if (!image && cancelGen_.load() == myCancel && !cancelToken.stop_requested()) {
            EtherSession session(std::move(transport), std::move(settings));
            const auto response =
                session.getJson(job.path, {{"Accept", "image/jpeg, image/png"}}, cancelToken);
            if (response.ok() && response.status == 200 && cancelGen_.load() == myCancel &&
                !cancelToken.stop_requested()) {
                image = decodeArtwork(response.body, job.hero);
                if (image && !diskFile.empty()) writeDisk(diskFile, response.body);
            }
        }

        std::lock_guard lock(mutex_);
        inFlight_.erase(job.path);
        if (generation != generation_ || cancelGen_.load() != myCancel) continue;
        if (image) bytes_ += image->rgba.size() + image->rgb.size();
        cache_[job.path] = {std::move(image), frame_,
                            std::chrono::steady_clock::now() + std::chrono::seconds(30)};
        evict();
        revision_.fetch_add(1, std::memory_order_release);
    }
    activeWorkers_.fetch_sub(1);
}

} // namespace ether
