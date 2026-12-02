// Native D3D12 backend core; see d3d12_core.h.
#include "d3d12_core.h"
#include "../../Source/gpu_adapter.h"
#include "d3d12_memory.h"

#include <psapi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace remote { void host_log(const char* format, ...); }
extern "C" { extern const UINT D3D12SDKVersion; }  // Host/host.cpp: the Agility SDK the host asks for

namespace d3d12 {

std::string hresult_text(const char* call, HRESULT hr) {
    const char* name = "";
    switch (hr) {
    case DXGI_ERROR_DEVICE_REMOVED: name = " DXGI_ERROR_DEVICE_REMOVED"; break;
    case DXGI_ERROR_DEVICE_HUNG: name = " DXGI_ERROR_DEVICE_HUNG"; break;
    case DXGI_ERROR_DEVICE_RESET: name = " DXGI_ERROR_DEVICE_RESET"; break;
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: name = " DXGI_ERROR_DRIVER_INTERNAL_ERROR"; break;
    case DXGI_ERROR_INVALID_CALL: name = " DXGI_ERROR_INVALID_CALL"; break;
    case DXGI_ERROR_UNSUPPORTED: name = " DXGI_ERROR_UNSUPPORTED"; break;
    case E_OUTOFMEMORY: name = " E_OUTOFMEMORY"; break;
    case E_INVALIDARG: name = " E_INVALIDARG"; break;
    default: break;
    }
    char text[256];
    std::snprintf(text, sizeof(text), "%s failed (0x%08lX%s)", call, static_cast<unsigned long>(hr), name);
    return text;
}

// ---- DescriptorHeap ----------------------------------------------------------------

bool DescriptorHeap::create(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, std::uint32_t persistent,
                            std::uint32_t transient, std::string& reason) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = type;
    // A table of the D3D11 register model spans up to 128 descriptors from
    // its first: the padding keeps a table starting anywhere in the ring
    // inside the heap (its unwritten tail is volatile and never read).
    desc.NumDescriptors = persistent + transient + (transient ? kD3D11ResourceSlots : 0u);
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    const HRESULT hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap_));
    if (FAILED(hr)) {
        reason = hresult_text(type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? "CreateDescriptorHeap (samplers)"
                                                                          : "CreateDescriptorHeap (CBV/SRV/UAV)", hr);
        return false;
    }
    track_memory(device, heap_.Get(), MemoryKind::descriptors);
    cpu_ = heap_->GetCPUDescriptorHandleForHeapStart();
    gpu_ = heap_->GetGPUDescriptorHandleForHeapStart();
    stride_ = device->GetDescriptorHandleIncrementSize(type);
    if (persistent) {
        desc.NumDescriptors = persistent;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        const HRESULT staging_hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&persistent_heap_));
        if (FAILED(staging_hr)) { reason = hresult_text("CreateDescriptorHeap (persistent CPU views)", staging_hr); return false; }
        persistent_cpu_ = persistent_heap_->GetCPUDescriptorHandleForHeapStart();
    }
    persistent_ = persistent;
    transient_ = transient;
    type_ = type;
    return true;
}

bool DescriptorHeap::grow(ID3D12Device* device, std::uint32_t persistent, std::uint32_t transient,
                          ComPtr<ID3D12DescriptorHeap>& previous, std::string& reason) {
    if (persistent < persistent_) persistent = persistent_;
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = type_;
    desc.NumDescriptors = persistent + transient + kD3D11ResourceSlots;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> heap;
    const HRESULT hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
    if (FAILED(hr)) { reason = hresult_text("CreateDescriptorHeap (larger CBV/SRV/UAV ring)", hr); return false; }
    track_memory(device, heap.Get(), MemoryKind::descriptors);
    // Shader-visible descriptors cannot be a copy source. Keep the same
    // persistent indices using the CPU-readable views that authored them.
    ComPtr<ID3D12DescriptorHeap> persistent_heap;
    if (persistent > persistent_) {
        desc.NumDescriptors = persistent;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        const HRESULT staging_hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&persistent_heap));
        if (FAILED(staging_hr)) { reason = hresult_text("CreateDescriptorHeap (larger persistent CPU views)", staging_hr); return false; }
        const auto destination = persistent_heap->GetCPUDescriptorHandleForHeapStart();
        if (next_unused_) device->CopyDescriptorsSimple(next_unused_, destination, persistent_cpu_, type_);
    }
    const auto source = persistent_heap ? persistent_heap->GetCPUDescriptorHandleForHeapStart() : persistent_cpu_;
    if (next_unused_) device->CopyDescriptorsSimple(next_unused_, heap->GetCPUDescriptorHandleForHeapStart(), source, type_);
    if (persistent_heap) { persistent_heap_ = std::move(persistent_heap); persistent_cpu_ = source; }
    try { previous_.push_back({heap_, cpu_, persistent_, 0}); } catch (...) {
        reason = "descriptor heap growth: replaced-heap list allocation"; return false;
    }
    previous = std::move(heap_);
    heap_ = std::move(heap);
    cpu_ = heap_->GetCPUDescriptorHandleForHeapStart();
    gpu_ = heap_->GetGPUDescriptorHandleForHeapStart();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        persistent_ = persistent;
    }
    // The old ring's ranges stay in the old heap with the frames using them.
    transient_ = transient;
    head_ = used_ = frame_taken_ = 0;
    frames_.clear();
    return true;
}

bool StagingDescriptors::create(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, std::string& reason) {
    device_ = device;
    type_ = type;
    stride_ = device->GetDescriptorHandleIncrementSize(type);
    if (!allocate().ptr) { reason = "CreateDescriptorHeap (staging descriptors) failed"; return false; }
    free_.clear();
    const auto start = blocks_.front()->GetCPUDescriptorHandleForHeapStart();
    for (std::uint32_t index = kBlock; index-- > 0;) free_.push_back({start.ptr + std::size_t(index) * stride_});
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE StagingDescriptors::allocate() noexcept try {
    if (free_.empty()) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = type_;
        desc.NumDescriptors = kBlock;
        ComPtr<ID3D12DescriptorHeap> heap;
        if (FAILED(device_->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)))) return {};
        const auto start = heap->GetCPUDescriptorHandleForHeapStart();
        blocks_.push_back(std::move(heap));
        free_.reserve(free_.size() + kBlock);
        for (std::uint32_t index = kBlock; index-- > 0;) free_.push_back({start.ptr + std::size_t(index) * stride_});
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE handle = free_.back();
    free_.pop_back();
    ++epoch_;
    return handle;
} catch (...) {
    return {};
}

void StagingDescriptors::free(D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept try {
    if (handle.ptr) { free_.push_back(handle); ++epoch_; }
} catch (...) {
}

bool Core::grow_views(std::uint32_t persistent, std::uint32_t transient, std::string& reason) {
    ComPtr<ID3D12DescriptorHeap> previous;
    if (!views_.grow(device_.Get(), persistent, transient, previous, reason)) return false;
    release_later(previous);
    return true;
}

std::uint32_t DescriptorHeap::persistent_used() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return next_unused_ - std::uint32_t(free_.size());  // pending frees are still read by frames in flight
}

std::uint32_t DescriptorHeap::allocate() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!free_.empty()) {
        const std::uint32_t index = free_.back();
        free_.pop_back();
        return index;
    }
    return next_unused_ < persistent_ ? next_unused_++ : UINT32_MAX;
}

std::uint32_t DescriptorHeap::allocate_block(std::uint32_t count) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!count || next_unused_ + count > persistent_) return UINT32_MAX;
    const std::uint32_t first = next_unused_;
    next_unused_ += count;
    return first;
}

void DescriptorHeap::free(std::uint32_t index, std::uint64_t fence_value) noexcept try {
    if (index >= persistent_) return;
    std::lock_guard<std::mutex> lock(mutex_);
    pending_free_.emplace_back(fence_value, index);
} catch (...) {
    // Losing one index to an allocation failure is harmless.
}

std::uint32_t DescriptorHeap::transient(std::uint32_t count) noexcept {
    if (!count || count > transient_) return UINT32_MAX;
    std::uint32_t start = head_, skipped = 0;
    if (start + count > transient_) {  // ranges are contiguous: skip the ring's end
        skipped = transient_ - start;
        start = 0;
    }
    if (used_ + skipped + count > transient_) return UINT32_MAX;
    used_ += skipped + count;
    frame_taken_ += skipped + count;
    head_ = start + count == transient_ ? 0 : start + count;
    return persistent_ + start;
}

void DescriptorHeap::end_frame(std::uint64_t fence_value) noexcept try {
    for (auto& old : previous_) if (!old.fence) old.fence = fence_value;
    frames_.emplace_back(fence_value, frame_taken_);
    frame_taken_ = 0;
} catch (...) {
}

void DescriptorHeap::retire(std::uint64_t completed) noexcept try {
    previous_.erase(std::remove_if(previous_.begin(), previous_.end(),
                                   [completed](const Replaced& old) { return old.fence && old.fence <= completed; }),
                    previous_.end());
    while (!frames_.empty() && frames_.front().first <= completed) {
        used_ -= frames_.front().second;
        frames_.pop_front();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    while (!pending_free_.empty() && pending_free_.front().first <= completed) {
        free_.push_back(pending_free_.front().second);
        pending_free_.pop_front();
    }
} catch (...) {
}

// ---- Core --------------------------------------------------------------------------

namespace {
// The cores between create() and their destructor (the executor's and the bring-up's).
std::atomic<const Core*> g_live_cores[4];
}

bool Core::alive(const Core* core) noexcept {
    if (!core) return false;
    for (const auto& live : g_live_cores)
        if (live.load(std::memory_order_acquire) == core) return true;
    return false;
}

Core::~Core() {
    for (auto& live : g_live_cores) {
        const Core* self = this;
        live.compare_exchange_strong(self, nullptr);
    }
    if (queue_ && idle_fence_) wait_idle();
    releases_.clear();
    if (fence_event_) CloseHandle(fence_event_);
    if (idle_event_) CloseHandle(idle_event_);
}

namespace {

bool create_root_signature(ID3D12Device* device, ComPtr<ID3D12RootSignature>& root, std::string& reason) {
    D3D12_ROOT_PARAMETER1 parameters[kRootSlotCount]{};
    parameters[kRootConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[kRootConstants].Constants = {0, 1, kRootConstantCount};
    for (UINT slot : {UINT(kRootFrame), UINT(kRootPass), UINT(kRootDraw)}) {
        parameters[slot].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        // Ring data is written before the list executes and not changed after.
        parameters[slot].Descriptor = {slot, 1, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE};
    }
    // Space 0: the D3D11 register model (see RootSlot).
    parameters[kRootD3D11Constants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[kRootD3D11Constants].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE};
    constexpr auto volatile_views = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
    const D3D12_DESCRIPTOR_RANGE1 ranges[4] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, kD3D11ConstantTableSlots, 1, 0, volatile_views, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kD3D11ResourceSlots, 0, 0, volatile_views, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kD3D11UnorderedSlots, 0, 0, volatile_views, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kD3D11SamplerSlots, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0},
    };
    for (UINT i = 0; i < 4; ++i) {
        auto& table = parameters[kRootD3D11ConstantTable + i];
        table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.DescriptorTable = {1, &ranges[i]};
    }
    // u0 space3: the GPU report buffer the native programs write runaway loops
    // and dead bindless indices to (always bound; zero unless the switch is on).
    parameters[kRootGpuReport].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[kRootGpuReport].Descriptor = {0, 3, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    // t0/t1 space4: the b0 and b1 blocks again, as raw views (native_shader.h:
    // its b0/b1 constant-buffer reads came back with other draws' values).
    for (UINT slot : {UINT(kRootD3D11RawConstants), UINT(kRootD3D11RawLighting)}) {
        parameters[slot].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        parameters[slot].Descriptor = {slot - kRootD3D11RawConstants, 4, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    }
    for (auto& parameter : parameters) parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // The fixed point/linear x clamp/wrap set (plan 2.3); anisotropic samplers
    // follow a setting and live in the sampler heap.
    D3D12_STATIC_SAMPLER_DESC samplers[4]{};
    const D3D12_FILTER filters[4] = {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_FILTER_MIN_MAG_MIP_POINT,
                                     D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_FILTER_MIN_MAG_MIP_LINEAR};
    for (UINT i = 0; i < 4; ++i) {
        const D3D12_TEXTURE_ADDRESS_MODE address = (i & 1) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[i].Filter = filters[i];
        samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = address;
        samplers[i].MaxAnisotropy = 1;
        samplers[i].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[i].ShaderRegister = i;  // s0 point clamp, s1 point wrap, s2 linear clamp, s3 linear wrap
        samplers[i].RegisterSpace = 1;
        samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1.NumParameters = kRootSlotCount;
    desc.Desc_1_1.pParameters = parameters;
    desc.Desc_1_1.NumStaticSamplers = 4;
    desc.Desc_1_1.pStaticSamplers = samplers;
    desc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                          D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                          D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> blob, errors;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&desc, &blob, &errors);
    // A device from a device factory (Windows' own runtime after the bundled
    // one failed, Core::create) serializes through its own configuration.
    ComPtr<ID3D12DeviceConfiguration> configuration;
    if (FAILED(hr) && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&configuration)))) {
        blob.Reset();
        errors.Reset();
        hr = configuration->SerializeVersionedRootSignature(&desc, &blob, &errors);
    }
    if (FAILED(hr)) {
        reason = hresult_text("D3D12SerializeVersionedRootSignature", hr);
        if (errors) reason += std::string(": ") + static_cast<const char*>(errors->GetBufferPointer());
        return false;
    }
    hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    if (FAILED(hr)) { reason = hresult_text("CreateRootSignature", hr); return false; }
    root->SetName(L"eid3d11 global root signature");
    return true;
}

// Windows' own D3D12 runtime (System32\D3D12Core.dll): its SDK version from
// its exported D3D12SDKVersion (the redistributable documentation's way to
// name a core's version), read from an image mapping that runs none of its
// code. 0 when the file or the export is missing.
UINT inbox_d3d12_sdk_version() noexcept {
    wchar_t path[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (!length || length > MAX_PATH - 20) return 0;
    wcscat_s(path, L"\\D3D12Core.dll");
    const HMODULE module = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!module) return 0;
    const auto* base = reinterpret_cast<const BYTE*>(reinterpret_cast<ULONG_PTR>(module) & ~ULONG_PTR(3));
    UINT version = 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (dos->e_magic == IMAGE_DOS_SIGNATURE && nt->Signature == IMAGE_NT_SIGNATURE &&
        nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (directory.VirtualAddress && directory.Size) {
            const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + directory.VirtualAddress);
            const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
            const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
            const auto* functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
            for (DWORD i = 0; i < exports->NumberOfNames; ++i)
                if (std::strcmp(reinterpret_cast<const char*>(base + names[i]), "D3D12SDKVersion") == 0) {
                    version = *reinterpret_cast<const UINT*>(base + functions[ordinals[i]]);
                    break;
                }
        }
    }
    FreeLibrary(module);
    return version;
}

// ID3D12DeviceFactory as the D3D12 runtimes ship it (Agility SDK headers,
// IID 61f307d3): CreateDevice takes the feature level. The Windows SDK
// 10.0.22621 header this host compiles with still declares the preview
// interface (another IID, no feature level), which current runtimes do not serve.
MIDL_INTERFACE("61f307d3-d34e-4e7c-8374-3ba4de23cccb")
D3D12DeviceFactoryShipped : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE InitializeFromGlobalState() = 0;
    virtual HRESULT STDMETHODCALLTYPE ApplyToGlobalState() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetFlags(D3D12_DEVICE_FACTORY_FLAGS flags) = 0;
    virtual D3D12_DEVICE_FACTORY_FLAGS STDMETHODCALLTYPE GetFlags() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConfigurationInterface(REFCLSID clsid, REFIID iid, void** ppv) = 0;
    virtual HRESULT STDMETHODCALLTYPE EnableExperimentalFeatures(UINT count, const IID* iids, void* configurations, UINT* sizes) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID riid, void** device) = 0;
};

// The device from Windows' own runtime through a device factory, asked for
// with that runtime's own SDK version (the redistributable rule: a version no
// newer than Windows' own runs Windows' own runtime, so the path is not read).
// On failure step names the call.
HRESULT create_inbox_device(IDXGIAdapter1* adapter, UINT version, ComPtr<ID3D12Device>& device, std::string& step) {
    ComPtr<ID3D12SDKConfiguration1> configuration;
    HRESULT hr = D3D12GetInterface(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(&configuration));
    if (FAILED(hr)) { step = "D3D12GetInterface(CLSID_D3D12SDKConfiguration, ID3D12SDKConfiguration1)"; return hr; }
    ComPtr<D3D12DeviceFactoryShipped> factory;
    if (FAILED(hr = configuration->CreateDeviceFactory(version, ".\\", IID_PPV_ARGS(&factory)))) {
        step = "ID3D12SDKConfiguration1::CreateDeviceFactory";
        return hr;
    }
    if (FAILED(hr = factory->CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        step = "ID3D12DeviceFactory::CreateDevice (feature level 11_0)";
        return hr;
    }
    return S_OK;
}

} // namespace

bool Core::create(bool debug_layer, std::string& reason, bool gpu_validation) {
    if (!alive(this))
        for (auto& live : g_live_cores) {
            const Core* empty = nullptr;
            if (live.compare_exchange_strong(empty, this)) break;
        }
    const auto fail = [&](std::string text) {
        reason = std::move(text);
        list_.Reset();
        for (auto& frame : frames_) frame.allocator.Reset();
        root_.Reset();
        fence_.Reset();
        idle_fence_.Reset();
        queue_.Reset();
        device_.Reset();
        return false;
    };
    HRESULT hr = S_OK;
    // A debug layer that cannot start never costs the D3D12 backend (#348:
    // a player's PC has no Graphics Tools): the device is made without it.
    debug_active_ = false;
    debug_note_.clear();
    // The explicit Agility route: a player's PC (Windows build 28000,
    // no Graphics Tools) returned DXGI_ERROR_SDK_COMPONENT_MISSING from
    // D3D12GetDebugInterface with the bundled d3d12SDKLayers.dll beside
    // D3D12Core. Then a device factory for the bundled runtime's folder takes
    // the debug layer as its configuration and makes the device itself.
    ComPtr<D3D12DeviceFactoryShipped> debug_factory;
    if (debug_layer) {
        ComPtr<ID3D12Debug> debug;
        if (FAILED(hr = D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
            const std::string plain = hresult_text("D3D12GetDebugInterface", hr);
            ComPtr<ID3D12SDKConfiguration1> configuration;
            HRESULT step = D3D12GetInterface(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(&configuration));
            if (SUCCEEDED(step)) step = configuration->CreateDeviceFactory(D3D12SDKVersion, ".\\D3D12\\", IID_PPV_ARGS(&debug_factory));
            if (SUCCEEDED(step)) step = debug_factory->GetConfigurationInterface(CLSID_D3D12Debug, IID_PPV_ARGS(&debug));
            if (FAILED(step)) {
                debug_factory.Reset();
                debug_note_ = plain + "; the device factory route (SDK " + std::to_string(D3D12SDKVersion) + ", .\\D3D12\\): " +
                              hresult_text("CreateDeviceFactory / GetConfigurationInterface(CLSID_D3D12Debug)", step) + ": the debug layer is off";
                debug_layer = false;
            } else {
                debug_note_ = plain + "; the debug layer comes through the device factory route (SDK " + std::to_string(D3D12SDKVersion) +
                              ", .\\D3D12\\)";
            }
        }
        if (debug_layer) {
            debug->EnableDebugLayer();
            debug_active_ = true;
            // GPU-based validation too: resource states and descriptors as the GPU reads them.
            ComPtr<ID3D12Debug1> debug1;
            if (gpu_validation && SUCCEEDED(debug.As(&debug1))) debug1->SetEnableGPUBasedValidation(TRUE);
        }
    }
    // DRED (a runtime feature, no Graphics Tools needed): breadcrumbs and
    // page fault data so a removal names the GPU operation. Costs some CPU a
    // command; the bring-up keeps it on, M3 measures whether it stays.
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred))) ||
        (debug_factory && SUCCEEDED(debug_factory->GetConfigurationInterface(CLSID_D3D12DeviceRemovedExtendedData, IID_PPV_ARGS(&dred))))) {
        dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        // Breadcrumb contexts: the frame list's pass markers (Executor::marker).
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> dred1;
        if (SUCCEEDED(dred.As(&dred1))) dred1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    }
    // The DXGI debug factory needs dxgidebug.dll (Graphics Tools only): without
    // it (DXGI_ERROR_SDK_COMPONENT_MISSING, 0x887A002D, which refused the whole
    // backend) the plain factory; the D3D12 debug layer stays on.
    hr = CreateDXGIFactory2(debug_layer ? DXGI_CREATE_FACTORY_DEBUG : 0, IID_PPV_ARGS(&factory_));
    if (FAILED(hr) && debug_layer) {
        debug_note_ += (debug_note_.empty() ? "" : "; ") + hresult_text("CreateDXGIFactory2 (DXGI debug)", hr) + ": DXGI without its debug layer";
        hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_));
    }
    if (FAILED(hr)) return fail(hresult_text("CreateDXGIFactory2", hr));
    // Hybrid laptops: the high-performance GPU, the same choice as the D3D11
    // device (Source/gpu_adapter.h); without a GPU preference, adapter 0.
    // The host's D3D11 adapter-query device, created first, logs the reason;
    // "d3d12: device <name>" names this one.
    const gpu_adapter::Choice gpu = gpu_adapter::choose();
    if (gpu.adapter) adapter_ = gpu.adapter;
    else if (FAILED(hr = factory_->EnumAdapters1(0, &adapter_))) return fail(hresult_text("IDXGIFactory::EnumAdapters1(0)", hr));
    DXGI_ADAPTER_DESC1 adapter{};
    adapter_->GetDesc1(&adapter);
    adapter_name_ = adapter.Description;
    if (adapter.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) return fail("the chosen adapter is a software adapter; D3D12 mode needs a GPU");
    runtime_note_.clear();
    // The debug layer's device factory (the explicit route above) makes the
    // device when it holds the layer; it fails over as the plain call does.
    if (debug_factory) hr = debug_factory->CreateDevice(adapter_.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_));
    if (debug_factory && FAILED(hr)) {
        debug_note_ += "; " + hresult_text("ID3D12DeviceFactory::CreateDevice (debug layer route)", hr) + ": the plain device, without the layer";
        debug_active_ = false; device_.Reset();
    }
    if ((!debug_factory || FAILED(hr)) && FAILED(hr = D3D12CreateDevice(adapter_.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_)))) {
        // The process's runtime refused (e.g. 0x887E0003 D3D12_ERROR_INVALID_REDIST:
        // the bundled D3D12\D3D12Core.dll is missing or does not match): Windows'
        // own runtime through a device factory before D3D12 is refused.
        const std::string bundled = hresult_text("D3D12CreateDevice (feature level 11_0)", hr);
        const UINT inbox = inbox_d3d12_sdk_version();
        if (!inbox) return fail(bundled + "; Windows' own runtime: System32\\D3D12Core.dll or its D3D12SDKVersion not found");
        std::string step;
        if (FAILED(hr = create_inbox_device(adapter_.Get(), inbox, device_, step)))
            return fail(bundled + "; Windows' own runtime (SDK " + std::to_string(inbox) + "): " + hresult_text(step.c_str(), hr));
        runtime_note_ = "Windows' own D3D12 runtime (SDK " + std::to_string(inbox) + ") after the bundled runtime failed: " + bundled;
    }

    // M1 requirements (plan 2.2): SM 6.6 for ResourceDescriptorHeap and
    // binding tier 3. No descriptor-table variant exists.
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6};
    if (FAILED(hr = device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))))
        return fail(hresult_text("CheckFeatureSupport(SHADER_MODEL 6.6): the D3D12 runtime does not know shader model 6.6; "
                                 "update Windows", hr));
    if (model.HighestShaderModel < D3D_SHADER_MODEL_6_6) {
        char text[200];
        std::snprintf(text, sizeof(text), "the GPU driver supports shader model %u.%u; D3D12 mode needs 6.6 "
                      "(update the driver, or use the D3D11 host)",
                      unsigned(model.HighestShaderModel) >> 4, unsigned(model.HighestShaderModel) & 15);
        return fail(text);
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (FAILED(hr = device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))))
        return fail(hresult_text("CheckFeatureSupport(D3D12_OPTIONS)", hr));
    if (options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_3) {
        char text[160];
        std::snprintf(text, sizeof(text), "the GPU has resource binding tier %d; D3D12 mode needs tier 3 (use the D3D11 host)",
                      int(options.ResourceBindingTier));
        return fail(text);
    }

    D3D12_COMMAND_QUEUE_DESC queue{};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(hr = device_->CreateCommandQueue(&queue, IID_PPV_ARGS(&queue_)))) return fail(hresult_text("CreateCommandQueue", hr));
    queue_->SetName(L"eid3d11 direct queue");
    if (FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return fail(hresult_text("CreateFence", hr));
    fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_event_) return fail(hresult_text("CreateEvent (frame fence)", HRESULT_FROM_WIN32(GetLastError())));
    if (FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&idle_fence_))))
        return fail(hresult_text("CreateFence (queue idle)", hr));
    idle_fence_->SetName(L"eid3d11 direct queue idle fence");
    idle_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!idle_event_) return fail(hresult_text("CreateEvent (queue idle)", HRESULT_FROM_WIN32(GetLastError())));
    for (auto& frame : frames_)
        if (FAILED(hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator))))
            return fail(hresult_text("CreateCommandAllocator", hr));
    if (FAILED(hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].allocator.Get(), nullptr,
                                               IID_PPV_ARGS(&list_))))
        return fail(hresult_text("CreateCommandList", hr));
    list_->Close();
    list_->SetName(L"eid3d11 frame list");
    std::string heap_reason;
    // What the two shader-visible heaps cost (GPU segments and process
    // memory), measured around their creation for the M1a hand-off.
    ComPtr<IDXGIAdapter3> adapter3;
    adapter_.As(&adapter3);
    const auto sample = [&](DXGI_QUERY_VIDEO_MEMORY_INFO& local, DXGI_QUERY_VIDEO_MEMORY_INFO& non_local, SIZE_T& private_bytes) {
        if (adapter3) {
            adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
            adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &non_local);
        }
        PROCESS_MEMORY_COUNTERS_EX counters{};
        counters.cb = sizeof(counters);
        private_bytes = GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                                             sizeof(counters)) ? counters.PrivateUsage : 0;
    };
    DXGI_QUERY_VIDEO_MEMORY_INFO local0{}, non_local0{}, local1{}, non_local1{};
    SIZE_T private0 = 0, private1 = 0;
    sample(local0, non_local0, private0);
    if (!views_.create(device_.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewPersistent, kViewTransientStart, heap_reason) ||
        !samplers_.create(device_.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerPersistent, kSamplerTransient, heap_reason) ||
        !staging_.create(device_.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, heap_reason))
        return fail(heap_reason);
    sample(local1, non_local1, private1);
    {
        const auto mb = [](std::uint64_t after, std::uint64_t before) {
            return double(static_cast<std::int64_t>(after - before)) / (1024.0 * 1024.0);
        };
        char text[256];
        std::snprintf(text, sizeof(text),
                      "descriptor heaps: %u view (ring %u, grows by demand) + %u sampler descriptors (%u + %u bytes each, "
                      "%.2f MB of descriptors); measured: local %+.1f MB, non-local %+.1f MB, process private %+.1f MB",
                      views_.size(), views_.transient_capacity(), kSamplerDescriptors,
                      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),
                      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER),
                      (double(views_.size()) * device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) +
                       double(kSamplerDescriptors) * device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)) /
                          (1024.0 * 1024.0),
                      mb(local1.CurrentUsage, local0.CurrentUsage), mb(non_local1.CurrentUsage, non_local0.CurrentUsage),
                      mb(private1, private0));
        heap_cost_ = text;
    }
    std::string root_reason;
    if (!create_root_signature(device_.Get(), root_, root_reason)) return fail(root_reason);
    return true;
}

std::string Core::removal_report() const {
    const HRESULT reason = removed_reason();
    if (SUCCEEDED(reason)) return {};
    char text[1024];
    std::snprintf(text, sizeof(text), "removal reason 0x%08lX%s", static_cast<unsigned long>(reason),
                  reason == DXGI_ERROR_DEVICE_HUNG             ? " DXGI_ERROR_DEVICE_HUNG (GPU took too long: TDR)"
                  : reason == DXGI_ERROR_DEVICE_RESET          ? " DXGI_ERROR_DEVICE_RESET (bad command, e.g. an invalid access)"
                  : reason == DXGI_ERROR_DRIVER_INTERNAL_ERROR ? " DXGI_ERROR_DRIVER_INTERNAL_ERROR"
                  : reason == DXGI_ERROR_INVALID_CALL          ? " DXGI_ERROR_INVALID_CALL (invalid API use)"
                  // DEVICE_REMOVED as the reason itself carries no GPU fault code:
                  // ID3D12Device5::RemoveDevice, a driver update or a removed GPU.
                  : reason == DXGI_ERROR_DEVICE_REMOVED        ? " DXGI_ERROR_DEVICE_REMOVED (RemoveDevice, driver update or GPU "
                                                                 "removed; no GPU fault code)"
                                                               : "");
    std::string report = text;
    ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&dred)))) return report + "; DRED unavailable";
    // DRED 1.2 (breadcrumb contexts): the renderer pass marked last before
    // the first unfinished operation (Executor::marker), and the operations
    // around it.
    ComPtr<ID3D12DeviceRemovedExtendedData1> dred1;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs1{};
    const bool contexts = SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&dred1))) && SUCCEEDED(dred1->GetAutoBreadcrumbsOutput1(&breadcrumbs1));
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs{};
    if (contexts) {
        int unfinished = 0;
        for (const auto* node = breadcrumbs1.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
            const UINT32 done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
            if (done >= node->BreadcrumbCount || ++unfinished > 4) continue;
            char list[96]{}, pass[96]{};
            if (node->pCommandListDebugNameW)
                WideCharToMultiByte(CP_UTF8, 0, node->pCommandListDebugNameW, -1, list, sizeof(list) - 1, nullptr, nullptr);
            UINT pass_index = UINT_MAX;
            for (UINT index = 0; index < node->BreadcrumbContextsCount; ++index) {
                const auto& context = node->pBreadcrumbContexts[index];
                if (context.BreadcrumbIndex <= done && context.pContextString && (pass_index == UINT_MAX || context.BreadcrumbIndex >= pass_index)) {
                    pass_index = context.BreadcrumbIndex;
                    WideCharToMultiByte(CP_UTF8, 0, context.pContextString, -1, pass, sizeof(pass) - 1, nullptr, nullptr);
                }
            }
            std::string around;
            for (UINT32 index = done >= 4 ? done - 4 : 0; node->pCommandHistory && index < node->BreadcrumbCount && index <= done + 4; ++index)
                around += (around.empty() ? "" : ",") + std::string(index == done ? "*" : "") + std::to_string(int(node->pCommandHistory[index]));
            std::snprintf(text, sizeof(text), "; DRED: list '%s' finished %u of %u operations, next D3D12_AUTO_BREADCRUMB_OP %d%s%s; operations %u..: %s",
                          list[0] ? list : "?", done, node->BreadcrumbCount,
                          node->pCommandHistory ? int(node->pCommandHistory[done]) : -1, pass[0] ? ", in pass " : "", pass,
                          done >= 4 ? done - 4 : 0, around.c_str());
            report += text;
        }
        report += !unfinished ? "; DRED: no unfinished command list" : unfinished > 4 ? "; DRED: further unfinished lists" : "";
    } else if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&breadcrumbs))) {
        int unfinished = 0;
        for (const auto* node = breadcrumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
            const UINT32 done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
            if (done >= node->BreadcrumbCount || ++unfinished > 4) continue;
            char list[96]{};
            if (node->pCommandListDebugNameW)
                WideCharToMultiByte(CP_UTF8, 0, node->pCommandListDebugNameW, -1, list, sizeof(list) - 1, nullptr, nullptr);
            std::snprintf(text, sizeof(text), "; DRED: list '%s' finished %u of %u operations, next D3D12_AUTO_BREADCRUMB_OP %d",
                          list[0] ? list : "?", done, node->BreadcrumbCount,
                          node->pCommandHistory ? int(node->pCommandHistory[done]) : -1);
            report += text;
        }
        report += !unfinished ? "; DRED: no unfinished command list" : unfinished > 4 ? "; DRED: further unfinished lists" : "";
    } else {
        report += "; DRED breadcrumbs unavailable";
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&fault)) && fault.PageFaultVA) {
        std::snprintf(text, sizeof(text), "; DRED: GPU page fault at VA 0x%llX", static_cast<unsigned long long>(fault.PageFaultVA));
        report += text;
        const auto names = [&](const D3D12_DRED_ALLOCATION_NODE* node, const char* label) {
            for (int listed = 0; node && listed < 3; node = node->pNext, ++listed) {
                char name[96]{};
                if (node->ObjectNameW) WideCharToMultiByte(CP_UTF8, 0, node->ObjectNameW, -1, name, sizeof(name) - 1, nullptr, nullptr);
                report += std::string(", ") + label + " '" + (name[0] ? name : "?") + "'";
            }
        };
        names(fault.pHeadExistingAllocationNode, "existing");
        names(fault.pHeadRecentFreedAllocationNode, "recently freed");
    }
    return report;
}

void Core::bind(ID3D12GraphicsCommandList* list) const noexcept {
    ID3D12DescriptorHeap* heaps[] = {views_.heap(), samplers_.heap()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootSignature(root_.Get());
    list->SetComputeRootSignature(root_.Get());
}

bool Core::wait_for(std::uint64_t value) noexcept {
    if (fence_->GetCompletedValue() >= value) return true;
    if (FAILED(fence_->SetEventOnCompletion(value, fence_event_))) return false;
    // A hung GPU ends in device removal, which completes every fence value.
    return WaitForSingleObject(fence_event_, 20000) == WAIT_OBJECT_0;
}

bool Core::wait_idle() noexcept {
    const std::uint64_t value = next_idle_value_++;
    if (FAILED(queue_->Signal(idle_fence_.Get(), value))) return false;
    if (idle_fence_->GetCompletedValue() < value) {
        if (FAILED(idle_fence_->SetEventOnCompletion(value, idle_event_))) return false;
        if (WaitForSingleObject(idle_event_, 20000) != WAIT_OBJECT_0) return false;
    }
    const std::uint64_t completed = idle_fence_->GetCompletedValue();
    if (completed < value || completed == UINT64_MAX) return false;
    retire(fence_->GetCompletedValue());
    return true;
}

void Core::retire(std::uint64_t completed) noexcept {
    while (!releases_.empty() && releases_.front().first <= completed) releases_.pop_front();
    views_.retire(completed);
    samplers_.retire(completed);
}

void Core::release_later(ComPtr<IUnknown> object) {
    if (object) releases_.emplace_back(next_value_, std::move(object));
}

ID3D12GraphicsCommandList* Core::begin_frame(std::string& reason) {
    slot_ = static_cast<unsigned>(frame_number_ % kFramesInFlight);
    Frame& frame = frames_[slot_];
    if (!wait_for(frame.fence_value)) { reason = "the GPU did not finish a frame within 20 s"; return nullptr; }
    const std::uint64_t completed = fence_->GetCompletedValue();
    if (completed == UINT64_MAX) { reason = "the D3D12 device was removed"; return nullptr; }  // the caller adds removal_report()
    retire(completed);
    HRESULT hr = frame.allocator->Reset();
    if (FAILED(hr)) { reason = hresult_text("ID3D12CommandAllocator::Reset", hr); return nullptr; }
    if (FAILED(hr = list_->Reset(frame.allocator.Get(), nullptr))) { reason = hresult_text("ID3D12GraphicsCommandList::Reset", hr); return nullptr; }
    bind(list_.Get());
    return list_.Get();
}

std::uint64_t Core::end_frame(std::string& reason) {
    // a submission over 20 ms is named by its steps (job 155: the first
    // zone7 reveal frame's submit took 184.7 ms once, unnamed). Four QPC reads.
    LARGE_INTEGER t0{}, t1{}, t2{}, t3{}, t4{};
    QueryPerformanceCounter(&t0);
    HRESULT hr = list_->Close();
    if (FAILED(hr)) { reason = hresult_text("ID3D12GraphicsCommandList::Close", hr); return 0; }
    QueryPerformanceCounter(&t1);
    // removed while this frame was recorded (before its submission),
    // or by the submission or Present after it? One call a frame.
    if (FAILED(hr = device_->GetDeviceRemovedReason())) {
        reason = hresult_text("the device was already removed before ExecuteCommandLists of this frame (recording); GetDeviceRemovedReason", hr);
        return 0;
    }
    QueryPerformanceCounter(&t2);
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    QueryPerformanceCounter(&t3);
    const std::uint64_t value = next_value_++;
    if (FAILED(hr = queue_->Signal(fence_.Get(), value))) { reason = hresult_text("ID3D12CommandQueue::Signal", hr); return 0; }
    QueryPerformanceCounter(&t4);
    {
        static const double ms = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return 1000.0 / double(f.QuadPart); }();
        static unsigned lines = 0;
        const double total = double(t4.QuadPart - t0.QuadPart) * ms;
        if (total > 20.0 && lines < 200) {
            ++lines;
            remote::host_log("d3d12: slow submit %.1f ms (frame %llu, fence %llu): Close %.1f, GetDeviceRemovedReason %.1f, ExecuteCommandLists %.1f, Signal %.1f",
                             total, static_cast<unsigned long long>(frame_number_), static_cast<unsigned long long>(value),
                             double(t1.QuadPart - t0.QuadPart) * ms, double(t2.QuadPart - t1.QuadPart) * ms,
                             double(t3.QuadPart - t2.QuadPart) * ms, double(t4.QuadPart - t3.QuadPart) * ms);
        }
    }
    frames_[slot_].fence_value = value;
    views_.end_frame(value);
    samplers_.end_frame(value);
    ++frame_number_;
    return value;
}

} // namespace d3d12
