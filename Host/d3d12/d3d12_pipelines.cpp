// Pipelines built ahead on workers through a pipeline library; see d3d12_pipelines.h.
#include "d3d12_pipelines.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <vector>
#include <fstream>
#include <iterator>

namespace d3d12 {

namespace {
// a VS-PS (or DS-PS) linkage mismatch (debug layer ERROR 666/660)
// goes to the driver unchecked without the debug layer. The stages'
// signatures from their shader containers (DXIL ISG1/OSG1, DXBC ISGN/OSGN):
// every user-semantic pixel input must be an output of the stage before it
// at the same register. Read once per pipeline build, on its worker.
struct SignatureElement { std::string name; std::uint32_t index = 0, system = 0, reg = 0, stream = 0; std::uint8_t read = 0xff; };
bool read_signature(const D3D12_SHADER_BYTECODE& code, bool output, std::vector<SignatureElement>& out) {
    out.clear();
    const auto* bytes = static_cast<const std::uint8_t*>(code.pShaderBytecode);
    const std::size_t size = code.BytecodeLength;
    const auto u32 = [&](std::size_t at, std::uint32_t& value) { if (at + 4 > size) return false; std::memcpy(&value, bytes + at, 4); return true; };
    std::uint32_t fourcc = 0, parts = 0;
    if (!bytes || !u32(0, fourcc) || fourcc != 0x43425844u /*DXBC*/ || !u32(28, parts) || parts > 64) return false;
    for (std::uint32_t p = 0; p < parts; ++p) {
        std::uint32_t offset = 0, kind = 0, part_size = 0;
        if (!u32(32 + 4 * std::size_t(p), offset) || !u32(offset, kind) || !u32(offset + 4, part_size)) return false;
        const bool v1 = kind == (output ? 0x3147534Fu /*OSG1*/ : 0x31475349u /*ISG1*/);
        const bool v0 = kind == (output ? 0x4E47534Fu /*OSGN*/ : 0x4E475349u /*ISGN*/);
        if (!v1 && !v0) continue;
        const std::size_t data = offset + 8;
        std::uint32_t count = 0, first = 0;
        if (!u32(data, count) || !u32(data + 4, first) || count > 64) return false;
        const std::size_t stride = v1 ? 32 : 24;
        for (std::uint32_t e = 0; e < count; ++e) {
            const std::size_t at = data + first + stride * e;
            SignatureElement element;
            std::uint32_t name = 0;
            if (v1) {
                if (!u32(at, element.stream) || !u32(at + 4, name) || !u32(at + 8, element.index) || !u32(at + 12, element.system) ||
                    !u32(at + 20, element.reg)) return false;
            } else if (!u32(at, name) || !u32(at + 4, element.index) || !u32(at + 8, element.system) || !u32(at + 16, element.reg)) {
                return false;
            }
            // The components the stage reads (an input's read mask), after the register and the declared mask.
            const std::size_t used = at + (v1 ? 25 : 21);
            element.read = used < size ? bytes[used] : 0xffu;
            for (std::size_t c = data + name; c < size && c < data + part_size && bytes[c]; ++c) element.name += char(std::tolower(bytes[c]));
            out.push_back(std::move(element));
        }
        return true;
    }
    return false;  // no such part: nothing to compare
}
// Empty when the pair links (or a signature cannot be read); else the first mismatch.
std::string linkage_mismatch(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
    if (!desc.PS.pShaderBytecode || !desc.PS.BytecodeLength) return {};
    const D3D12_SHADER_BYTECODE& before = desc.DS.pShaderBytecode ? desc.DS : desc.GS.pShaderBytecode ? desc.GS : desc.VS;
    std::vector<SignatureElement> outputs, inputs;
    if (!read_signature(before, true, outputs) || !read_signature(desc.PS, false, inputs)) return {};
    for (const auto& input : inputs) {
        if (input.system != 0 || input.name.empty() || input.name.rfind("sv_", 0) == 0) continue;  // system values
        if (!input.read) continue;  // declared and never read: nothing to link
        const SignatureElement* match = nullptr;
        for (const auto& output : outputs)
            if (output.stream == 0 && output.name == input.name && output.index == input.index) { match = &output; break; }
        char text[160];
        if (!match) {
            std::snprintf(text, sizeof(text), "the pixel stage reads %s%u, which the stage before it does not write", input.name.c_str(), input.index);
            return text;
        }
        if (match->reg != input.reg) {
            std::snprintf(text, sizeof(text), "%s%u is register %u in the stage before the pixel stage and %u in the pixel stage",
                          input.name.c_str(), input.index, match->reg, input.reg);
            return text;
        }
    }
    return {};
}
}  // namespace

Pipelines::~Pipelines() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    work_ready_.notify_all();
    for (auto& worker : workers_) worker.join();
}

bool Pipelines::open(ID3D12Device* device, const std::wstring& path, unsigned workers, std::string& note, std::string& reason,
                     std::atomic<std::uint64_t>* startup_progress) {
    device_ = device;
    path_ = path;
    startup_progress_ = startup_progress;
    ComPtr<ID3D12Device1>& device1 = device1_;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&device1));
    if (FAILED(hr)) { reason = hresult_text("QueryInterface(ID3D12Device1) for the pipeline library", hr); return false; }
    {
        std::ifstream in(path, std::ios::binary);
        if (in) library_bytes_.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (!library_bytes_.empty()) {
        hr = device1->CreatePipelineLibrary(library_bytes_.data(), library_bytes_.size(), IID_PPV_ARGS(&library_));
        if (FAILED(hr)) {
            // Another driver, adapter or a damaged file: start empty and rewrite it.
            note = hresult_text("the saved pipeline library could not be used; CreatePipelineLibrary", hr) +
                   (hr == D3D12_ERROR_DRIVER_VERSION_MISMATCH ? " (driver changed)"
                    : hr == D3D12_ERROR_ADAPTER_NOT_FOUND     ? " (adapter changed)"
                                                              : "") +
                   "; starting an empty library";
            library_bytes_.clear();
            dirty_ = true;
        }
    }
    if (!library_) {
        hr = device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library_));
        if (FAILED(hr)) { reason = hresult_text("CreatePipelineLibrary (empty)", hr); return false; }
    }
    workers = (std::max)(1u, workers);
    for (unsigned i = 0; i < workers; ++i) workers_.emplace_back([this] { work(); });
    return true;
}

std::uint32_t Pipelines::enqueue(std::unique_ptr<Entry> entry) {
    std::uint32_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (std::uint32_t i = 0; i < entries_.size(); ++i)
            if (entries_[i]->name == entry->name) return i;
        id = static_cast<std::uint32_t>(entries_.size());
        entries_.push_back(std::move(entry));
        queue_.push_back(id);
        ++outstanding_;
        publish_startup_progress();
    }
    work_ready_.notify_one();
    return id;
}

std::uint32_t Pipelines::request(const std::wstring& name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
    auto entry = std::make_unique<Entry>();
    entry->name = name;
    entry->graphics = desc;
    return enqueue(std::move(entry));
}

std::uint32_t Pipelines::request(const std::wstring& name, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc) {
    auto entry = std::make_unique<Entry>();
    entry->name = name;
    entry->compute = true;
    entry->compute_desc = desc;
    return enqueue(std::move(entry));
}

void Pipelines::work() {
    for (;;) {
        Entry* entry = nullptr;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            work_ready_.wait(lock, [this] { return stop_ || !queue_.empty(); });
            if (stop_) return;
            entry = entries_[queue_.front()].get();
            queue_.pop_front();
        }
        build(*entry);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            entry->done = true;
            --outstanding_;
            publish_startup_progress();
        }
        work_done_.notify_all();
    }
}

// Load from the library, else create and store. Loads, creates and stores
// run on every worker at once (library_mutex_ shared); only a save's snapshot
// holds the library alone.
void Pipelines::build(Entry& entry) {
    LARGE_INTEGER frequency{}, begin{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&begin);
    const auto elapsed = [&] {
        LARGE_INTEGER end{};
        QueryPerformanceCounter(&end);
        entry.milliseconds = double(end.QuadPart - begin.QuadPart) * 1000.0 / double(frequency.QuadPart);
    };
    const auto now = [&] {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return double(t.QuadPart) * 1000.0 / double(frequency.QuadPart);
    };
    const auto record = [&](Timing& timing, double milliseconds) {
        std::lock_guard<std::mutex> lock(timing_mutex_);
        timing.add(milliseconds, entry.name);
    };
    ComPtr<ID3D12PipelineState> pipeline;
    HRESULT hr;
    // a pair whose signatures do not link is refused before the
    // library or the driver sees it; its draws are omitted and named.
    if (!entry.compute) {
        const std::string mismatch = linkage_mismatch(entry.graphics);
        if (!mismatch.empty()) {
            entry.error = "refused: its shader stages do not link (" + mismatch + ")";
            elapsed();
            return;
        }
    }
    {
        const double waiting = now();
        std::shared_lock<std::shared_mutex> lock(library_mutex_);
        const double loading = now();
        hr = entry.compute ? library_->LoadComputePipeline(entry.name.c_str(), &entry.compute_desc, IID_PPV_ARGS(&pipeline))
                           : library_->LoadGraphicsPipeline(entry.name.c_str(), &entry.graphics, IID_PPV_ARGS(&pipeline));
        record(lock_timing_, loading - waiting);
        record(SUCCEEDED(hr) ? load_timing_ : miss_timing_, now() - loading);
        if (SUCCEEDED(hr)) {
            entry.pipeline = pipeline;
            entry.stored = true;  // save() lists it from here on
        }
    }
    if (SUCCEEDED(hr)) {
        ++loaded_;
        elapsed();
        return;
    }
    // E_INVALIDARG: not in the library, or stored with another description.
    const double creating = now();
    hr = entry.compute ? device_->CreateComputePipelineState(&entry.compute_desc, IID_PPV_ARGS(&pipeline))
                       : device_->CreateGraphicsPipelineState(&entry.graphics, IID_PPV_ARGS(&pipeline));
    record(create_timing_, now() - creating);
    if (FAILED(hr)) {
        char name[160];
        WideCharToMultiByte(CP_UTF8, 0, entry.name.c_str(), -1, name, sizeof(name), nullptr, nullptr);
        entry.error = hresult_text(entry.compute ? "CreateComputePipelineState" : "CreateGraphicsPipelineState", hr) +
                      " for " + name;
        elapsed();
        return;
    }
    pipeline->SetName(entry.name.c_str());
    entry.pipeline = pipeline;
    ++created_;
    elapsed();
    // Also kept in the loaded library: save() falls back to writing that one
    // when the driver refuses a pipeline for the new library.
    std::shared_lock<std::shared_mutex> lock(library_mutex_);
    (void)library_->StorePipeline(entry.name.c_str(), pipeline.Get());
    entry.stored = true;
    dirty_.store(true);
}

std::string Pipelines::timing() const {
    const auto narrow = [](const std::wstring& name) {
        char text[96]{};
        WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, text, sizeof(text) - 1, nullptr, nullptr);
        return std::string(text);
    };
    std::lock_guard<std::mutex> lock(timing_mutex_);
    char text[768];
    std::snprintf(text, sizeof(text),
                  "library file %zu KB; loaded %u in %.1f ms (slowest %.1f ms: %s); not in it %u, %.1f ms asking; "
                  "%.1f ms waiting for the library lock (a save's snapshot); created %u in %.1f ms (slowest %.1f ms: %s)",
                  library_bytes_.size() / 1024, load_timing_.count, load_timing_.total, load_timing_.slowest,
                  narrow(load_timing_.slowest_name).c_str(), miss_timing_.count, miss_timing_.total, lock_timing_.total,
                  create_timing_.count, create_timing_.total, create_timing_.slowest, narrow(create_timing_.slowest_name).c_str());
    return text;
}

double Pipelines::milliseconds(std::uint32_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return id < entries_.size() && entries_[id]->done ? entries_[id]->milliseconds : 0.0;
}

ID3D12PipelineState* Pipelines::get(std::uint32_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return id < entries_.size() && entries_[id]->done ? entries_[id]->pipeline.Get() : nullptr;
}

std::string Pipelines::failure(std::uint32_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return id < entries_.size() && entries_[id]->done ? entries_[id]->error : std::string();
}

void Pipelines::wait_all() {
    std::unique_lock<std::mutex> lock(mutex_);
    work_done_.wait(lock, [this] { return outstanding_ == 0; });
}

ID3D12PipelineState* Pipelines::wait(std::uint32_t id) {
    Entry* entry = nullptr;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (id >= entries_.size()) return nullptr;
        entry = entries_[id].get();
        if (entry->done) return entry->pipeline.Get();
        const auto queued = std::find(queue_.begin(), queue_.end(), id);
        if (queued == queue_.end()) {
            // A worker is building it: wait for that one.
            work_done_.wait(lock, [entry] { return entry->done; });
            return entry->pipeline.Get();
        }
        queue_.erase(queued);  // still queued: built here, now
    }
    build(*entry);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entry->done = true;
        --outstanding_;
        publish_startup_progress();
    }
    work_done_.notify_all();
    return entry->pipeline.Get();
}

void Pipelines::publish_startup_progress() {
    if (startup_progress_) {
        const std::uint64_t total = entries_.size();
        startup_progress_->store(((total - outstanding_) << 32) | total, std::memory_order_relaxed);
    }
}

void Pipelines::end_startup_progress() {
    std::lock_guard<std::mutex> lock(mutex_);
    startup_progress_ = nullptr;
}

std::uint32_t Pipelines::requested() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::uint32_t>(entries_.size());
}

bool Pipelines::idle() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return outstanding_ == 0;
}

bool Pipelines::save(std::string& reason, bool* written) {
    if (written) *written = false;
    std::lock_guard<std::mutex> saving(save_mutex_);
    // The pipelines to write and the cleared dirty flag in one step, under
    // both locks: a worker sets its entry's pipeline and stored before
    // it releases its shared hold of library_mutex_, and this snapshot holds it
    // alone, so every pipeline in library_ by now is in this list, and one
    // stored after it sets dirty_ again for the next save.
    std::vector<std::pair<const wchar_t*, ID3D12PipelineState*>> ready;  // entries_ never shrink: the pointers stay valid
    {
        std::unique_lock<std::shared_mutex> library(library_mutex_);
        if (!dirty_ || !device1_ || !library_) return true;  // unchanged: the file already holds them
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : entries_)
            if ((entry->done || entry->stored) && entry->pipeline) ready.emplace_back(entry->name.c_str(), entry->pipeline.Get());
        dirty_ = false;
    }
    // The new library, its serialisation and the file without the locks:
    // workers keep loading and storing, and a draw's synchronous build never
    // waits for this write (0.4-0.7 s on a GTX 1070 Ti).
    const auto fail = [&](std::string why) {
        reason = std::move(why);
        dirty_ = true;  // the next save tries again (atomic: no lock, which a cold load could hold for seconds)
        return false;
    };
    ComPtr<ID3D12PipelineLibrary> fresh;
    HRESULT hr = device1_->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&fresh));
    if (FAILED(hr)) return fail(hresult_text("CreatePipelineLibrary (to save)", hr));
    std::uint32_t refused = 0;
    for (const auto& pipeline : ready)
        if (FAILED(fresh->StorePipeline(pipeline.first, pipeline.second))) ++refused;
    // A refused pipeline would be missing from the new library: write the
    // loaded library instead (the file's pipelines plus this session's new
    // ones), so the file never loses a pipeline in use.
    std::vector<char> bytes;
    if (refused) {
        std::unique_lock<std::shared_mutex> library(library_mutex_);
        bytes.resize(library_->GetSerializedSize());
        hr = library_->Serialize(bytes.data(), bytes.size());
    } else {
        bytes.resize(fresh->GetSerializedSize());
        hr = fresh->Serialize(bytes.data(), bytes.size());
    }
    if (FAILED(hr)) return fail(hresult_text("ID3D12PipelineLibrary::Serialize", hr));
    const std::wstring temporary = path_ + L".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out) return fail("cannot write the pipeline library file");
    }
    if (!MoveFileExW(temporary.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING))
        return fail(hresult_text("MoveFileEx (pipeline library)", HRESULT_FROM_WIN32(GetLastError())));
    if (written) *written = true;
    saved_count_ = static_cast<std::uint32_t>(ready.size());  // in either library
    save_refused_ = refused;
    saved_bytes_ = bytes.size();
    return true;
}

} // namespace d3d12
