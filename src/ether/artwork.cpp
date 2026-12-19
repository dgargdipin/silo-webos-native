#include "ether/artwork.hpp"

#include <algorithm>
#include <csetjmp>
#include <jpeglib.h>
#include <png.h>

namespace ether {
namespace {
constexpr size_t kBudget = 16 * 1024 * 1024;
constexpr size_t kMaxEntries = 64;
constexpr size_t kMaxEncoded = 4 * 1024 * 1024;

bool sane(unsigned w, unsigned h) {
    return w && h && w <= 4096 && h <= 4096 && uint64_t(w) * h <= 9'000'000;
}

// libjpeg uses longjmp on corrupt input. Keep all mutable state in the
// caller, and no destructors between setjmp and the libjpeg calls.
struct Jpeg {
    jpeg_decompress_struct decoder{};
    jpeg_error_mgr errors{};
    std::jmp_buf failure;
    ~Jpeg() { jpeg_destroy_decompress(&decoder); }
};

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
    d.out_color_space = JCS_RGB;
    d.scale_num = 1;
    d.scale_denom = 1;
    while (d.scale_denom < 8 && std::max(d.image_width, d.image_height) > limit * d.scale_denom)
        d.scale_denom *= 2;
    if (!jpeg_start_decompress(&d) || d.output_components != 3) return false;
    out.width = d.output_width;
    out.height = d.output_height;
    out.rgb.resize(out.width * out.height * 3);
    while (d.output_scanline < d.output_height) {
        JSAMPROW row = out.rgb.data() + d.output_scanline * out.width * 3;
        if (jpeg_read_scanlines(&d, &row, 1) != 1) return false;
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
            query.substr(3).find_first_not_of("0123456789") != query.npos) return {};
        ticket = ticket.substr(0, q);
    }
    if (ticket.empty() || ticket == "." || ticket == ".." ||
        ticket.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.~") != ticket.npos)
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
        if (!sane(p.width, p.height) || std::max(p.width,p.height) > limit) {
            png_image_free(&p);
            return {};
        }
        p.format = PNG_FORMAT_RGB;
        out->width = p.width;
        out->height = p.height;
        out->rgb.assign(PNG_IMAGE_SIZE(p), 0);
        const png_color background{18,18,22};
        if (!png_image_finish_read(&p, &background, out->rgb.data(), 0, nullptr)) return {};
    }
    return out;
}

Artwork::Artwork() : worker_([this] { run(); }) {}
Artwork::~Artwork() {
    stop();
    worker_.join();
}
void Artwork::stop() {
    std::lock_guard lock(mutex_);
    closing_ = true;
    cancel_.request_stop();
    cv_.notify_one();
}
void Artwork::configure(EtherSettings settings, Transport transport) {
    std::lock_guard lock(mutex_);
    ++generation_;
    cancel_.request_stop();
    cache_.clear();
    queue_.clear();
    visible_.clear();
    bytes_ = 0;
    settings_ = std::move(settings);
    transport_ = std::move(transport);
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
    if (visible_.size() < 24 && std::find(visible_.begin(), visible_.end(), job) == visible_.end())
        visible_.push_back(std::move(job));
    return {};
}
void Artwork::endFrame() {
    std::lock_guard lock(mutex_);
    if (active_ && std::find(visible_.begin(), visible_.end(), *active_) == visible_.end())
        cancel_.request_stop();
    queue_.clear();
    for (auto& job : visible_)
        if (active_ != job && (!cache_.contains(job.path) || !cache_.at(job.path).image))
            queue_.push_back(std::move(job));
    if (!queue_.empty()) cv_.notify_one();
}
void Artwork::evict() {
    while (bytes_ > kBudget || cache_.size() > kMaxEntries) {
        const auto victim = std::min_element(cache_.begin(), cache_.end(),
            [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
        if (victim->second.image) bytes_ -= victim->second.image->rgb.size();
        cache_.erase(victim);
    }
}
void Artwork::run() {
    std::unique_lock lock(mutex_);
    for (;;) {
        cv_.wait(lock, [this] { return closing_ || !queue_.empty(); });
        if (closing_) break;
        Job job = std::move(queue_.front());
        queue_.pop_front();
        active_ = job;
        cancel_ = std::stop_source{};
        auto token = cancel_.get_token();
        const auto generation = generation_;
        auto transport = transport_;
        auto settings = settings_;
        lock.unlock();
        EtherSession session(std::move(transport), std::move(settings));
        const auto response = session.getJson(job.path, {{"Accept","image/jpeg, image/png"}}, token);
        auto image = response.ok() && response.status == 200 && !token.stop_requested()
                         ? decodeArtwork(response.body, job.hero) : nullptr;
        lock.lock();
        active_.reset();
        if (generation != generation_ || token.stop_requested()) continue;
        if (image) bytes_ += image->rgb.size();
        cache_[job.path] = {std::move(image), frame_,
                            std::chrono::steady_clock::now() + std::chrono::seconds(30)};
        evict();
    }
    stopped_.store(true);
}
} // namespace ether
