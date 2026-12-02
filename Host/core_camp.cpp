// x64 host, core mode (S3; s3-store): the camp item icons.
//
// The game process keeps only each icon's identity: it sends the mounts the
// game's texture manager lists (CampIconMounts) and one request per icon
// (CampIconRequest serial, name), for the whole inventory catalogue. The
// host's icon worker decodes the icon from those archives with the game
// process's own decode (camp_icon_decode.h) and answers its canvas and alpha
// fact through Control::camp_icon_answers.
//
// Every requested icon keeps one GPU home for its world epoch, so a cell
// never waits for a decode while the camp scrolls. The home is not the
// game's canvas (1024 or 2048 square, mostly transparent padding around a
// 512 or 1024 image shown at 70-240 pixels): it is the canvas rectangle that
// holds the icon's alpha, reduced by a power of two to about the size the
// screen shows and stored with its mip chain. The game side keeps the canvas
// contract; the host maps each camp packet's canvas coordinates into the
// home (scene_ui::Packet::run, core_camp_icon_home). A draw that shows a
// home larger than its texels asks for a finer one (core_camp_icon_density).
//
// When the game binds an icon to a native texture surface (CampIconBind:
// serial, surface, asset name) the home becomes that surface's entry in the
// host Renderer's surface table. The binding carries the name, so a home is
// decoded by name whenever its request serial is gone (a retired world) or
// its GPU home was lost.
#include "renderer.h"
#include "camp_icon_decode.h"
#include "scene_core_types.h"
#include "x64_remote_protocol.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace remote {
void host_log(const char* format, ...);
extern x64remote::Control* g_control; // remote_host.cpp
}

namespace owned {
namespace {

// A decode nobody collected is dropped after this long; a failed one is not
// asked for again sooner.
constexpr std::uint64_t kIdleMs = 5000;
// A home wanted by a binding is decoded only while its cell keeps drawing.
constexpr std::uint64_t kWantedMs = 1000;
constexpr std::uint64_t kSweepMs = 500;
// Transparent home texels kept around the icon's alpha for filtering.
constexpr unsigned kBorderTexels = 2;

// One icon home: the canvas rectangle [x0,x1) x [y0,y1) reduced by `factor`,
// with its mip chain. D3D11: the texture. D3D12: `image` names the home and
// `levels` holds its chain until the Renderer uploads it on the replay
// thread at the first binding; then the image holds the texture.
// A home that may hold a D3D12 texture is only ever destroyed on the replay
// thread (the backend's release lists are not synchronised).
struct Home {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> srv;
    std::shared_ptr<SurfaceImage> image;
    std::shared_ptr<std::vector<std::vector<std::uint32_t>>> levels;
    std::uint8_t full = 0; // axes kept whole (1 u, 2 v): a packet repeats the canvas there
    std::uint32_t canvas = 0; // 0: the decode failed
    bool opaque = false;
    std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    std::uint32_t factor = 1, width = 0, height = 0;
    std::uint32_t basis = 0;      // the display size (pixels) the factor was chosen for
    std::uint64_t bytes = 0;      // all levels
    std::uint64_t generation = 0; // the surface generation a binding wanted it for
    std::uint64_t at = 0;         // GetTickCount64 when decoded
    explicit operator bool() const noexcept { return texture || image; }
};

struct HostIcon {
    std::string name;
    std::uint64_t epoch = 0;
    std::uint64_t mounts_revision = 0; // the mounts its request was made under
    bool done = false, opaque = false;
    std::uint32_t canvas = 0; // 0 when done: failed
    Home home;
};

std::uint32_t average(std::uint64_t sum, std::uint64_t count) noexcept {
    return count ? std::uint32_t((sum + count / 2) / count) : 0u;
}

// BGRA texels of one block, colour weighted by alpha (a transparent texel's
// colour never bleeds into the icon's edge).
struct Block {
    std::uint64_t a = 0, r = 0, g = 0, b = 0, plain_r = 0, plain_g = 0, plain_b = 0, count = 0;
    void add(std::uint32_t texel) noexcept {
        const std::uint64_t alpha = texel >> 24;
        const std::uint64_t red = (texel >> 16) & 255u, green = (texel >> 8) & 255u, blue = texel & 255u;
        a += alpha; r += red * alpha; g += green * alpha; b += blue * alpha;
        plain_r += red; plain_g += green; plain_b += blue; ++count;
    }
    std::uint32_t value() const noexcept {
        const std::uint32_t alpha = average(a, count);
        if (!a) return (average(plain_r, count) << 16) | (average(plain_g, count) << 8) | average(plain_b, count);
        return (alpha << 24) | (average(r, a) << 16) | (average(g, a) << 8) | average(b, a);
    }
};

// The home of a decoded canvas (32-bit BGRA, canvas x canvas): its alpha
// bounds with a border, reduced so the larger side keeps at least `basis`
// texels (or by `factor` when given), and every further level. `full` keeps
// an axis whole. Throws on allocation failure.
void reduce_canvas(const SurfaceImage& image, std::uint32_t basis, std::uint32_t factor, std::uint8_t full, Home& home,
                   std::vector<std::vector<std::uint32_t>>& levels) {
    const std::uint32_t canvas = image.width;
    const auto* texels = reinterpret_cast<const std::uint32_t*>(image.pixels.data());
    std::uint32_t left = canvas, top = canvas, right = 0, bottom = 0;
    for (std::uint32_t y = 0; y < canvas; ++y) {
        const auto* row = texels + std::size_t(y) * canvas;
        std::uint32_t first = 0;
        while (first < canvas && !(row[first] >> 24)) ++first;
        if (first == canvas) continue;
        std::uint32_t last = canvas - 1;
        while (!(row[last] >> 24)) --last;
        left = (std::min)(left, first); right = (std::max)(right, last + 1);
        top = (std::min)(top, y); bottom = y + 1;
    }
    if (right <= left) { left = top = 0; right = bottom = 1; } // nothing visible: one transparent texel
    if (!factor) {
        factor = 1;
        const std::uint32_t side = (std::max)(right - left, bottom - top);
        // No display size yet: the full rectangle (decoded again once it is known).
        while (basis && factor * 2 <= canvas && side / (factor * 2) >= basis) factor *= 2;
    }
    factor = (std::min)(factor, canvas);
    const std::uint32_t border = kBorderTexels * factor;
    home.x0 = (left > border ? left - border : 0) / factor * factor;
    home.y0 = (top > border ? top - border : 0) / factor * factor;
    home.x1 = (std::min)(canvas, (right + border + factor - 1) / factor * factor);
    home.y1 = (std::min)(canvas, (bottom + border + factor - 1) / factor * factor);
    if (full & 1u) { home.x0 = 0; home.x1 = canvas; }
    if (full & 2u) { home.y0 = 0; home.y1 = canvas; }
    home.factor = factor; home.canvas = canvas; home.basis = basis; home.full = full;
    home.width = (home.x1 - home.x0) / factor; home.height = (home.y1 - home.y0) / factor;
    levels.clear();
    levels.emplace_back(std::size_t(home.width) * home.height);
    for (std::uint32_t y = 0; y < home.height; ++y)
        for (std::uint32_t x = 0; x < home.width; ++x) {
            Block block;
            for (std::uint32_t v = 0; v < factor; ++v) {
                const auto* row = texels + std::size_t(home.y0 + y * factor + v) * canvas + home.x0 + x * factor;
                for (std::uint32_t u = 0; u < factor; ++u) block.add(row[u]);
            }
            levels[0][std::size_t(y) * home.width + x] = block.value();
        }
    home.bytes = std::uint64_t(home.width) * home.height * 4u;
    for (std::uint32_t width = home.width, height = home.height; width > 1 || height > 1;) {
        const std::uint32_t next_width = (std::max)(1u, width / 2), next_height = (std::max)(1u, height / 2);
        std::vector<std::uint32_t> next(std::size_t(next_width) * next_height);
        const auto& previous = levels.back();
        for (std::uint32_t y = 0; y < next_height; ++y)
            for (std::uint32_t x = 0; x < next_width; ++x) {
                Block block;
                for (std::uint32_t v = 0; v < 2; ++v)
                    for (std::uint32_t u = 0; u < 2; ++u)
                        block.add(previous[std::size_t((std::min)(y * 2 + v, height - 1)) * width + (std::min)(x * 2 + u, width - 1)]);
                next[std::size_t(y) * next_width + x] = block.value();
            }
        levels.push_back(std::move(next));
        width = next_width; height = next_height;
        home.bytes += std::uint64_t(width) * height * 4u;
    }
}

HRESULT create_home_texture(ID3D11Device* device, const std::vector<std::vector<std::uint32_t>>& levels, Home& home) {
    if (!device) return E_INVALIDARG;
    D3D11_TEXTURE2D_DESC description{};
    description.Width = home.width; description.Height = home.height;
    description.MipLevels = UINT(levels.size()); description.ArraySize = description.SampleDesc.Count = 1;
    description.Format = DXGI_FORMAT_B8G8R8A8_UNORM; description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<D3D11_SUBRESOURCE_DATA> initial(levels.size());
    for (std::size_t level = 0; level < levels.size(); ++level) {
        const UINT width = (std::max)(1u, home.width >> level);
        initial[level] = {levels[level].data(), width * 4u, 0};
    }
    HRESULT hr = device->CreateTexture2D(&description, initial.data(), &home.texture);
    if (SUCCEEDED(hr)) hr = device->CreateShaderResourceView(home.texture.Get(), nullptr, &home.srv);
    if (FAILED(hr)) { home.texture.Reset(); home.srv.Reset(); }
    return hr;
}

class HostIcons {
    struct Wanted { std::uint64_t generation = 0; std::string name; std::uint32_t factor = 0; std::uint8_t full = 0; std::uint64_t at = 0; };
    std::mutex mutex_;
    std::condition_variable wake_;
    std::map<std::uint64_t, HostIcon> icons_;
    // The finished icons the last camp-using world requested, by name: a
    // request of a later world for the same name under the same mounts takes
    // one (its home included) instead of decoding it again. Replaced when a
    // world that requested icons ends, so only what two consecutive
    // camp-using worlds used is kept.
    std::map<std::string, HostIcon> kept_;
    std::deque<std::uint64_t> queue_;
    std::vector<std::uint64_t> priority_;
    // Bound surfaces that need a home of their own (a retired request, a
    // finer scale), and those homes until the replay thread installs them.
    std::unordered_map<std::uint64_t, Wanted> wanted_;
    std::unordered_map<std::uint64_t, Home> homes_;
    std::vector<Home> retired_; // replaced by the worker; the replay thread destroys them (sweep)
    std::uint64_t decoding_surface_ = 0, decoding_generation_ = 0;
    ResourceStoreConfig mounts_;
    bool high_resolution_ = false;
    std::uint64_t mounts_revision_ = 0;
    ComPtr<ID3D11Device> device_;
    bool cpu_only_ = false; // D3D12 backend: the Renderer uploads the home
    std::thread worker_;
    bool stopping_ = false;
    std::uint64_t epoch_ = 0; // replay thread only; the worker never accesses it
    std::atomic<std::uint32_t> basis_{0}; // display size in pixels a new home is reduced for
    std::mutex answer_mutex_; // the worker and the replay thread both answer

    void retire_previous_world_locked(std::uint64_t epoch) {
        if (epoch == epoch_) return;
        const auto previous = epoch_;
        epoch_ = epoch;
        // The previous world's requests end here; its finished icons are kept
        // by name for the next world (kept_), older ones go with their homes.
        // Bindings hold their own references and names. A retired in-flight
        // decode discards its result at the serial-membership check below.
        // Epochs pass here without camp requests (the menu, a load): the
        // icons of the last world that opened the camp stay kept until a
        // world that requested icons replaces them.
        std::map<std::string, HostIcon> kept;
        bool previous_requested = false;
        for (auto icon = icons_.begin(); icon != icons_.end();) {
            if (icon->second.epoch == epoch) { ++icon; continue; }
            auto& value = icon->second;
            previous_requested = previous_requested || (previous && value.epoch == previous);
            if (previous && value.epoch == previous && value.done && value.canvas &&
                value.mounts_revision == mounts_revision_) {
                try { kept.emplace(value.name, std::move(value)); } catch (...) {}
            }
            icon = icons_.erase(icon);
        }
        if (previous_requested) kept_ = std::move(kept);
        queue_.erase(std::remove_if(queue_.begin(), queue_.end(), [&](std::uint64_t queued) {
            return icons_.find(queued) == icons_.end();
        }), queue_.end());
        priority_.clear();
    }

    void answer(std::uint64_t serial, std::uint32_t canvas, bool opaque) noexcept {
        auto* control = remote::g_control;
        if (!control) return;
        std::lock_guard lock(answer_mutex_);
        const long written = control->camp_icon_answers_written;
        auto& slot = control->camp_icon_answers[static_cast<std::uint32_t>(written) % x64remote::kCampIconAnswers];
        slot.serial = serial; slot.canvas = canvas; slot.opaque = opaque ? 1u : 0u;
        MemoryBarrier();
        InterlockedIncrement(&control->camp_icon_answers_written);
    }

    void run() noexcept {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        ResourceStore store;
        ResourceFailure opening;
        bool opened = false;
        std::uint64_t revision = 0;
        for (;;) {
            std::uint64_t serial = 0, surface = 0, generation = 0;
            std::uint32_t factor = 0, basis = 0;
            std::uint8_t full = 0;
            std::string name;
            ResourceStoreConfig mounts;
            bool high_resolution = false, reopen = false, again = false;
            ComPtr<ID3D11Device> device;
            bool cpu_only = false;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [&] { return stopping_ || !queue_.empty() || !wanted_.empty(); });
                if (stopping_) return;
                // The display size as of this decode (read after the wait:
                // a resize while idle queues the homes and wakes the worker).
                basis = basis_.load(std::memory_order_relaxed);
                // A bound cell that draws goes first (the one wanted last);
                // one that stopped drawing is forgotten.
                const auto now = GetTickCount64();
                auto newest = wanted_.end();
                for (auto wanted = wanted_.begin(); wanted != wanted_.end();) {
                    if (now > wanted->second.at + kWantedMs) { wanted = wanted_.erase(wanted); continue; }
                    if (newest == wanted_.end() || wanted->second.at > newest->second.at) newest = wanted;
                    ++wanted;
                }
                if (newest != wanted_.end()) {
                    surface = decoding_surface_ = newest->first;
                    generation = decoding_generation_ = newest->second.generation;
                    factor = newest->second.factor; full = newest->second.full;
                    name = std::move(newest->second.name);
                    wanted_.erase(newest);
                } else {
                    if (queue_.empty()) continue;
                    // The icons the camp shows now first, then request order.
                    auto next = queue_.end();
                    for (const auto shown : priority_) {
                        next = std::find(queue_.begin(), queue_.end(), shown);
                        if (next != queue_.end()) break;
                    }
                    if (next == queue_.end()) next = queue_.begin();
                    serial = *next;
                    queue_.erase(next);
                    const auto found = icons_.find(serial);
                    if (found == icons_.end()) continue;
                    // A finished icon is queued again when the display size changed.
                    again = found->second.done;
                    if (again && (!found->second.canvas || found->second.home.basis == basis)) continue;
                    name = found->second.name;
                }
                // A cell the camp shows now decodes at normal priority (the
                // placeholder pop), background requests below it.
                const bool shown = surface || std::find(priority_.begin(), priority_.end(), serial) != priority_.end();
                SetThreadPriority(GetCurrentThread(), shown ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL);
                high_resolution = high_resolution_;
                device = device_;
                cpu_only = cpu_only_;
                if (revision != mounts_revision_) { reopen = true; mounts = mounts_; revision = mounts_revision_; }
            }
            if (reopen) {
                store = ResourceStore();
                opening = {};
                try { opened = store.open(mounts, opening); }
                catch (...) { opened = false; opening.message = "owned icon resource scope allocation failed"; }
            }
            Home result;
            std::string error;
            try {
                SurfaceImage image;
                OwnedVisualSurface description;
                bool placeholder = false;
                // Only the icon's mip level its home needs is converted (a
                // 2048 canvas for a cell of ~240 display pixels was 16x the work).
                unsigned level = 0;
                if (!opened) error = opening.message;
                else error = decode_camp_icon(store, name, high_resolution, image, description, &placeholder,
                                              factor ? 0u : basis, factor, &level);
                if (placeholder && serial && !again)
                    remote::host_log("core: camp icon %s is in no mounted archive: the game's white canvas", name.c_str());
                if (error.empty()) {
                    std::vector<std::vector<std::uint32_t>> levels;
                    reduce_canvas(image, basis, factor ? (std::max)(1u, factor >> level) : 0u, full, result, levels);
                    if (level) {
                        // The home in the game's full canvas texels, as bindings and requests read it.
                        result.x0 <<= level; result.y0 <<= level; result.x1 <<= level; result.y1 <<= level;
                        result.factor <<= level; result.canvas <<= level;
                    }
                    result.opaque = description.alpha_fully_opaque;
                    if (cpu_only) {
                        // The same alpha-weighted chain as D3D11, uploaded
                        // whole by the Renderer (core_upload_camp_home).
                        auto home = std::make_shared<SurfaceImage>();
                        home->width = result.width; home->height = result.height; home->pitch = LONG(result.width * 4u);
                        home->format = image.format;
                        home->static_mip_hint = true; home->world_mip_use = true; // a full chain, as upload_d3d12 expects of it
                        result.image = std::move(home);
                        result.levels = std::make_shared<std::vector<std::vector<std::uint32_t>>>(std::move(levels));
                    } else if (FAILED(create_home_texture(device.Get(), levels, result)))
                        error = "owned icon GPU creation failed";
                }
            } catch (...) { error = "owned icon decode allocation failed"; }
            if (!error.empty()) {
                result = {};
                if (!again) remote::host_log("core: camp icon %s omitted: %s", name.c_str(), error.c_str());
            }
            result.at = GetTickCount64();
            if (surface) {
                // A failed home is kept too (canvas 0): its binding waits
                // before it asks again instead of decoding every frame.
                result.generation = generation;
                std::lock_guard lock(mutex_);
                decoding_surface_ = 0;
                homes_[surface] = std::move(result);
                continue;
            }
            const auto canvas = result.canvas;
            const auto opaque = result.opaque;
            {
                std::lock_guard lock(mutex_);
                const auto found = icons_.find(serial);
                if (found == icons_.end()) continue;
                auto& icon = found->second;
                if (again && !result) continue; // the old home stays
                // The replaced home may hold the last reference to a D3D12
                // texture: the replay thread destroys it.
                if (icon.home) retired_.push_back(std::move(icon.home));
                icon.home = std::move(result);
                // The display size changed while this decoded: once more.
                if (icon.home && icon.home.basis != basis_.load(std::memory_order_relaxed) &&
                    std::find(queue_.begin(), queue_.end(), serial) == queue_.end()) queue_.push_back(serial);
                if (again) continue;
                icon.done = true; icon.canvas = canvas; icon.opaque = opaque;
            }
            answer(serial, canvas, opaque);
        }
    }

public:
    void world_epoch(std::uint64_t epoch) {
        if (!epoch || epoch == epoch_) return;
        std::lock_guard lock(mutex_);
        retire_previous_world_locked(epoch);
    }
    void set_mounts(ResourceStoreConfig mounts, bool high_resolution, ID3D11Device* device, bool cpu_only) {
        {
            std::lock_guard lock(mutex_);
            cpu_only_ = cpu_only;
            mounts_ = std::move(mounts);
            high_resolution_ = high_resolution;
            device_ = device;
            ++mounts_revision_;
        }
        if (!worker_.joinable()) worker_ = std::thread([this] { run(); });
    }
    // Replay thread: the display size changed; every finished home is
    // decoded again for it (the old one stays until its replacement lands).
    void set_basis(std::uint32_t basis) {
        if (basis_.exchange(basis, std::memory_order_relaxed) == basis) return;
        std::lock_guard lock(mutex_);
        for (const auto& [serial, icon] : icons_)
            if (icon.done && icon.canvas && icon.home.basis != basis &&
                std::find(queue_.begin(), queue_.end(), serial) == queue_.end()) queue_.push_back(serial);
        wake_.notify_all();
    }
    void request(std::uint64_t serial, std::uint64_t epoch, std::string name) {
        bool done = false, opaque = false;
        std::uint32_t canvas = 0;
        {
            std::lock_guard lock(mutex_);
            retire_previous_world_locked(epoch);
            auto [where, inserted] = icons_.try_emplace(serial);
            auto& icon = where->second;
            const auto kept = inserted ? kept_.find(name) : kept_.end();
            if (kept != kept_.end() && kept->second.mounts_revision == mounts_revision_) {
                icon = std::move(kept->second);
                kept_.erase(kept);
                icon.epoch = epoch;
                done = true; canvas = icon.canvas; opaque = icon.opaque;
                // Reduced for another display size: decoded again for this one (set_basis).
                if (icon.home.basis != basis_.load(std::memory_order_relaxed)) { queue_.push_back(serial); wake_.notify_all(); }
            } else if (inserted) {
                icon.name = std::move(name);
                icon.epoch = epoch;
                icon.mounts_revision = mounts_revision_;
                queue_.push_back(serial);
                wake_.notify_all();
            } else if (icon.done) {
                done = true; canvas = icon.canvas; opaque = icon.opaque;
            }
        }
        if (done) answer(serial, canvas, opaque);
    }
    void prioritize(std::vector<std::uint64_t> serials) {
        std::lock_guard lock(mutex_);
        priority_ = std::move(serials);
        wake_.notify_all();
    }
    // Replay thread: a home for a bound surface. A decode made for the
    // surface itself first; else its request's home (shared), unless a finer
    // `factor` or whole axes (`full`) are wanted or `current` already is
    // that home's display size; else, when the request is gone or the
    // surface needs its own home, the worker is asked for it by name (again
    // on every frame that draws the surface, so the worker knows the cell
    // still draws). False while there is none; `failed` when its decode
    // failed (the host log names why).
    bool acquire(std::uint64_t serial, std::uint64_t surface, std::uint64_t generation, const std::string& name,
                 std::uint32_t factor, std::uint8_t full, std::uint32_t current, Home& home, bool& failed) {
        failed = false;
        if (name.empty()) return false;
        Home stale; // another generation's decode: released after the lock
        std::lock_guard lock(mutex_);
        const auto decoded = homes_.find(surface);
        if (decoded != homes_.end()) {
            const bool matches = decoded->second.generation == generation;
            (matches ? home : stale) = std::move(decoded->second);
            homes_.erase(decoded);
            if (matches) { failed = !home; return !failed; }
        }
        const auto icon = icons_.find(serial);
        const bool requested = icon != icons_.end() && icon->second.name == name;
        if (requested && !factor && !full) {
            // Its own request's home, or none yet (the request is queued).
            if (!icon->second.home || icon->second.home.basis == current) return false;
            home = icon->second.home;
            return true;
        }
        if (decoding_surface_ == surface && decoding_generation_ == generation) return false;
        const auto [wanted, inserted] = wanted_.try_emplace(surface);
        wanted->second.generation = generation;
        wanted->second.name = name;
        wanted->second.factor = factor; wanted->second.full = full;
        wanted->second.at = GetTickCount64();
        if (inserted) wake_.notify_all();
        return false;
    }
    // Replay thread: a binding retired; nothing is decoded or kept for it.
    void forget(std::uint64_t surface) {
        Home dropped; // released after the lock
        std::lock_guard lock(mutex_);
        wanted_.erase(surface);
        const auto decoded = homes_.find(surface);
        if (decoded != homes_.end()) { dropped = std::move(decoded->second); homes_.erase(decoded); }
    }
    struct Totals { std::uint32_t requests = 0, homes = 0, queued = 0; std::uint64_t gpu_bytes = 0, cpu_bytes = 0; };
    // Replay thread, each sweep: destroys the homes the worker replaced,
    // drops the decodes nobody collected and counts what the requests hold.
    Totals sweep(std::uint64_t now) {
        Totals totals;
        std::vector<Home> dropped; // released after the lock, on this thread
        std::lock_guard lock(mutex_);
        dropped.swap(retired_);
        for (auto home = homes_.begin(); home != homes_.end();) {
            if (now > home->second.at + kIdleMs) {
                dropped.push_back(std::move(home->second)); home = homes_.erase(home);
            } else ++home;
        }
        totals.requests = std::uint32_t(icons_.size());
        totals.queued = std::uint32_t(queue_.size() + wanted_.size()) + (decoding_surface_ ? 1u : 0u);
        for (const auto& [serial, icon] : icons_) {
            if (!icon.home) continue;
            ++totals.homes;
            // D3D12: the chain's bytes until the first binding uploads them.
            if (icon.home.image && !icon.home.image->d3d12) totals.cpu_bytes += icon.home.bytes;
            else totals.gpu_bytes += icon.home.bytes;
        }
        return totals;
    }
    void stop() noexcept {
        { std::lock_guard lock(mutex_); stopping_ = true; wake_.notify_all(); }
        if (worker_.joinable()) worker_.join();
        std::lock_guard lock(mutex_);
        // kept_ too: its homes hold D3D12 textures, and the static's
        // own destructor would release them at process exit, after the core.
        icons_.clear(); kept_.clear(); queue_.clear(); priority_.clear(); wanted_.clear(); homes_.clear(); retired_.clear();
        device_.Reset();
        decoding_surface_ = 0;
        stopping_ = false;
    }
    ~HostIcons() { stop(); }
} g_icons;

// Replay thread: the game surface each icon is bound to. The binding is the
// reference (surface, generation, asset name); `resident` while a home is in
// the Renderer's surface table, with the canvas rectangle that home holds.
struct Bind {
    std::uint64_t serial = 0, generation = 0;
    std::string name;
    bool resident = false, own = false; // own: decoded for this surface, not its request's home
    scene_ui::CampIconHome home{};
    std::uint32_t factor = 0, basis = 0, width = 0, height = 0;
    std::uint32_t finer = 0;    // a factor a draw asked for (it showed the home larger than its texels)
    std::uint8_t full = 0, kept = 0; // axes a packet repeats the canvas on; axes the home keeps whole
    std::uint64_t bytes = 0;
    float texels = 0, low = 0;  // measured home texels per target pixel: half / 95% of the pixel area reach it (accounting line)
    std::uint64_t retry = 0;    // a failed decode is not asked for again before this
    std::vector<std::uint64_t> measured; // draws (geometry and transform) already measured on this home
};
std::unordered_map<std::uint64_t, Bind> g_binds;
std::uint32_t g_basis = 0;
std::uint64_t g_swept = 0;

// Installs a home for the bound surface (its first, or one that replaces a
// home of another display size or a coarser factor). False when there is
// none to install now; the binding keeps what it has.
bool install(Renderer& renderer, std::uint64_t id, Bind& bind) {
    const auto now = GetTickCount64();
    if (bind.retry > now) return false;
    Home home;
    bool failed = false;
    const std::uint32_t finer = bind.resident && bind.finer && bind.finer < bind.factor ? bind.finer : 0u;
    // Whole axes come with the factor the surface already draws at.
    const std::uint32_t factor = finer ? finer : bind.full && bind.resident ? bind.factor : 0u;
    if (!g_icons.acquire(bind.serial, id, bind.generation, bind.name, factor, bind.full, bind.resident ? bind.basis : ~0u, home, failed)) {
        if (failed) {
            bind.retry = now + kIdleMs;
            // A surface waiting for whole axes draws nothing meanwhile: name it.
            static bool logged = false;
            if ((bind.full & ~bind.kept) && !logged) {
                logged = true;
                remote::host_log("core: camp icon %s: its whole-axis home could not be decoded; its packets stay undrawn (retried every %u s)",
                    bind.name.c_str(), unsigned(kIdleMs / 1000));
            }
        }
        return false;
    }
    auto image = std::make_shared<SurfaceImage>();
    if (home.image) {
        // D3D12 backend: the first binding uploads the home's whole chain
        // (here, on the replay thread) and every later one takes the same
        // texture. Resident only once the texture exists.
        *image = *home.image;
        image->id = id; image->generation = bind.generation;
        image->published_generation = image->generation;
        image->visual_source = true; image->mip_source_used = true;
        image->cpu_released = true;
        if (image->d3d12) {
            image->uploaded_generation = image->generation;
            image->uploaded_shape = surface_upload_shape(*image);
        } else {
            if (!home.levels || FAILED(renderer.core_upload_camp_home(*image, *home.levels)) || !image->d3d12) {
                bind.retry = now + kIdleMs; return false;
            }
            home.image->d3d12 = image->d3d12; home.image->texture_serial = image->texture_serial;
            home.image->cpu_released = true;
            std::vector<std::vector<std::uint32_t>>().swap(*home.levels); // the texture is the only copy now
        }
    } else {
        image->id = id; image->generation = bind.generation;
        image->width = home.width; image->height = home.height; image->pitch = LONG(home.width * 4u);
        image->format.dwSize = sizeof(DDPIXELFORMAT);
        image->format.dwFlags = DDPF_RGB | DDPF_ALPHAPIXELS;
        image->format.dwRGBBitCount = 32; image->format.dwRBitMask = 0x00ff0000;
        image->format.dwGBitMask = 0x0000ff00; image->format.dwBBitMask = 0x000000ff;
        image->format.dwRGBAlphaBitMask = 0xff000000;
        image->texture = home.texture; image->srv = home.srv;
        image->uploaded_generation = image->generation;
        image->uploaded_shape = surface_upload_shape(*image);
        image->published_generation = image->generation;
        image->cpu_released = true; image->visual_source = true; image->mip_source_used = true;
    }
    // The previous home's table entry and owned-texture alias go first.
    if (bind.resident) renderer.core_release_camp_homes({id});
    renderer.core_adopt_surface(std::move(image));
    bind.resident = true; bind.own = home.generation != 0;
    bind.home.opaque = home.opaque;
    bind.home.border_u = home.x0 != 0 || home.x1 != home.canvas;
    bind.home.border_v = home.y0 != 0 || home.y1 != home.canvas;
    bind.home.u0 = float(home.x0) / float(home.canvas); bind.home.v0 = float(home.y0) / float(home.canvas);
    bind.home.su = float(home.canvas) / float(home.x1 - home.x0); bind.home.sv = float(home.canvas) / float(home.y1 - home.y0);
    bind.factor = home.factor; bind.basis = home.basis; bind.kept = home.full;
    bind.width = home.width; bind.height = home.height; bind.bytes = home.bytes; bind.texels = bind.low = 0;
    bind.measured.clear();
    if (bind.finer >= bind.factor) bind.finer = 0;
    return true;
}

} // namespace

namespace scene_core {

void core_camp_world_epoch(std::uint64_t epoch) { g_icons.world_epoch(epoch); }

// Each engine frame: the display size the homes are reduced for (the largest
// item slot of the camp layout, 200/3 of its 600 units, in output pixels),
// and every kSweepMs the uncollected decodes and the accounting line.
void core_camp_frame(Renderer& renderer) {
    const std::uint32_t output = renderer.core_output_height();
    const std::uint32_t basis = output >= 480u ? (output + 8u) / 9u : g_basis; // not a minimised or unset output
    if (basis != g_basis) { g_basis = basis; g_icons.set_basis(basis); }
    const auto now = GetTickCount64();
    if (now < g_swept + kSweepMs) return;
    g_swept = now;
    const auto totals = g_icons.sweep(now);
    // A binding is resident only with its texture made (D3D12: uploaded), so
    // these are GPU bytes on both backends. A shared home is also in the
    // requests' gpu figure; an own home is not.
    std::uint32_t bound = 0, own = 0, finest = 0, measured = 0;
    std::uint64_t own_bytes = 0, shared_bytes = 0;
    float least = 0, most = 0, low_least = 0, low_most = 0;
    for (const auto& [id, bind] : g_binds) {
        if (!bind.resident) continue;
        ++bound;
        if (bind.own) { ++own; own_bytes += bind.bytes; } else shared_bytes += bind.bytes;
        if (bind.factor == 1) ++finest;
        if (bind.texels > 0) {
            least = measured ? (std::min)(least, bind.texels) : bind.texels;
            most = measured ? (std::max)(most, bind.texels) : bind.texels;
            low_least = measured ? (std::min)(low_least, bind.low) : bind.low;
            low_most = measured ? (std::max)(low_most, bind.low) : bind.low;
            ++measured;
        }
    }
    // One line when the numbers settle (nothing queued) and differ from the last.
    static std::uint64_t logged = 0;
    const std::uint64_t value = totals.gpu_bytes + totals.cpu_bytes + own_bytes + (std::uint64_t(totals.requests) << 44) + (std::uint64_t(bound) << 54);
    if (totals.queued || value == logged || !totals.requests) return;
    logged = value;
    // request_gpu: request homes with a texture (D3D12: uploaded at a first
    // binding). request_waiting: D3D12 chains in host memory, never bound
    // yet. bound_shared_gpu is part of request_gpu (of this or a retired
    // world); bound_own_gpu is on top. texels_per_px: home texels per
    // target pixel that half of each bound icon's pixel area reaches (below
    // 0.9 asks for a finer home); low_5pct: what 95% of the area reaches
    // (the coarsely drawn parts of the unwrap; it asks for nothing).
    remote::host_log("core: camp icon homes: requests=%u homes=%u request_gpu=%.1f MiB request_waiting=%.1f MiB "
        "bound=%u bound_shared_gpu=%.1f MiB bound_own=%u bound_own_gpu=%.1f MiB full_size=%u texels_per_px=%.2f..%.2f low_5pct=%.2f..%.2f (%u measured) display=%u px",
        totals.requests, totals.homes, double(totals.gpu_bytes) / 1048576.0, double(totals.cpu_bytes) / 1048576.0,
        bound, double(shared_bytes) / 1048576.0, own, double(own_bytes) / 1048576.0, finest,
        double(least), double(most), double(low_least), double(low_most), measured, g_basis);
}

// The game retired the binding's native texture (RetireCampTexture).
void core_camp_retire(std::uint64_t id, std::uint64_t generation) {
    const auto found = g_binds.find(id);
    if (found == g_binds.end() || found->second.generation != generation) return;
    g_binds.erase(found);
    g_icons.forget(id);
}

void CampIconMounts::run(Renderer& renderer) { g_icons.set_mounts(std::move(mounts), high_resolution, renderer.resource_device(), renderer.d3d12_backend()); }
void CampIconRequest::run(Renderer&) { g_icons.request(serial, world_epoch, std::move(name)); }
void CampIconPriority::run(Renderer&) { g_icons.prioritize(std::move(serials)); }
void CampIconBind::run(Renderer& renderer) {
    g_icons.forget(id); // a decode wanted for the surface's previous binding
    if (g_binds.count(id)) renderer.core_release_camp_homes({id});
    g_binds[id] = Bind{serial, generation, std::move(name)};
}

// The surface resolver missed (id, generation): 2 when it is a camp icon
// binding (never a game surface write; its home is lost or not installed,
// and the next packet that draws it installs one), 0 when it is no camp icon.
int core_camp_resolve(Renderer&, std::uint64_t id, std::uint64_t generation) {
    const auto found = g_binds.find(id);
    if (found == g_binds.end() || found->second.generation != generation) return 0;
    found->second.resident = false;
    return 2;
}

void core_camp_stop() noexcept { g_icons.stop(); g_binds.clear(); }

} // namespace scene_core

namespace scene_ui {
int core_camp_icon_home(Renderer& renderer, std::uint64_t id, std::uint64_t generation, CampIconHome& home) noexcept {
    if (g_binds.empty()) return 0;
    const auto found = g_binds.find(id);
    if (found == g_binds.end() || found->second.generation != generation) return 0;
    auto& bind = found->second;
    if (!bind.resident || bind.basis != g_basis || (bind.finer && bind.finer < bind.factor) || (bind.full & ~bind.kept))
        try { (void)install(renderer, id, bind); } catch (...) {}
    if (!bind.resident) return 2;
    home = bind.home;
    return 1;
}
bool core_camp_icon_unmapped(std::uint64_t id, std::uint64_t generation) noexcept {
    if (g_binds.empty()) return false;
    const auto found = g_binds.find(id);
    if (found == g_binds.end() || found->second.generation != generation) return false;
    static bool logged = false;
    if (!logged) {
        logged = true;
        remote::host_log("core: camp icon %s is sampled by a draw frame packet, which has no coordinate mapping: that packet is not drawn", found->second.name.c_str());
    }
    return true;
}
void core_camp_icon_outside(std::uint64_t id, std::uint64_t generation, bool u, bool v) noexcept {
    const auto found = g_binds.find(id);
    if (found == g_binds.end() || found->second.generation != generation) return;
    const std::uint8_t full = std::uint8_t((u ? 1u : 0u) | (v ? 2u : 0u));
    if (!(full & ~found->second.full)) return;
    found->second.full |= full;
    static bool logged = false;
    if (!logged) {
        logged = true;
        remote::host_log("core: camp icon %s draws canvas coordinates outside 0..1 (u=%d v=%d): not drawn until its home keeps that axis whole",
            found->second.name.c_str(), int(u), int(v));
    }
}
bool core_camp_icon_texels(std::uint64_t id, std::uint64_t generation, std::uint64_t use, float& width, float& height) noexcept {
    const auto found = g_binds.find(id);
    if (found == g_binds.end() || found->second.generation != generation || !found->second.resident) return false;
    // The measure walks every triangle: once per draw that differs. A draw
    // whose transform changes every frame (a dragged item) starts the list
    // over when it is full; the home's least density is kept either way.
    auto& measured = found->second.measured;
    if (std::find(measured.begin(), measured.end(), use) != measured.end()) return false;
    try { if (measured.size() >= 32) measured.clear(); measured.push_back(use); } catch (...) { return false; }
    width = float(found->second.width); height = float(found->second.height);
    return true;
}
void core_camp_icon_density(std::uint64_t id, std::uint64_t generation, float texels, float low) noexcept {
    if (!(texels > 0)) return;
    const auto found = g_binds.find(id);
    if (found == g_binds.end() || found->second.generation != generation) return;
    auto& bind = found->second;
    if (!bind.resident) return;
    if (!(bind.texels > 0) || texels < bind.texels) { bind.texels = texels; bind.low = low; } // the largest use of this home
    if (bind.factor <= 1) return;
    // Home texels per target pixel along the most magnified direction, as
    // half of the draw's pixel area has it; below 0.9 the icon is shown
    // magnified: the coarsest factor that gives at least one texel.
    if (!(texels < .9f)) return;
    std::uint32_t factor = bind.factor;
    while (factor > 1 && texels * float(bind.factor) / float(factor) < 1.f) factor /= 2;
    if (factor < bind.factor && (!bind.finer || factor < bind.finer)) bind.finer = factor;
}
} // namespace scene_ui

} // namespace owned
