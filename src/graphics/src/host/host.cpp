#include "host.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "../resource.h"
#include "../resource_types.h"
#include "state.h"

namespace lt::graphics::host {
namespace {
void stop_makers();
}
} // namespace lt::graphics::host

namespace lt::graphics::host {

using Microsoft::WRL::ComPtr;

inline namespace internal {

State& state()
{
    static State all;
    return all;
}

std::atomic<bool> g_active{false};

// Con LOWTIDE_DRED=1: qué pasaba cuando la tarjeta se perdió por primera vez. Un hilo mira
// la tarjeta cada pocos milisegundos; las piezas anotan aquí lo que empiezan y acaban,
// sin tocar el cerrojo general (las operaciones se crean en hilos aparte).
struct Trace {
    std::mutex mutex;
    std::deque<std::string> recent; // lo último que acabó
    std::map<std::uint64_t, std::pair<std::string, double>> inflight; // lo que está en marcha: qué y desde cuándo
    std::vector<std::string> loss;                                   // la primera pérdida vista
    std::uint64_t next_id = 1;
    bool on = false;
    std::atomic<std::uint64_t> presents{0};
    std::atomic<std::uint64_t> submissions{0};
};

Trace& trace()
{
    static Trace all;
    return all;
}

double clock_ms()
{
    LARGE_INTEGER now;
    LARGE_INTEGER rate;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&rate);
    return 1000.0 * static_cast<double>(now.QuadPart) / static_cast<double>(rate.QuadPart);
}

std::uint64_t trace_begin(const std::string& what)
{
    Trace& t = trace();
    if (!t.on) {
        return 0;
    }
    const std::lock_guard<std::mutex> lock(t.mutex);
    const std::uint64_t id = t.next_id++;
    t.inflight[id] = {what, clock_ms()};
    return id;
}

void trace_end(std::uint64_t id, const std::string& result)
{
    Trace& t = trace();
    if (id == 0) {
        return;
    }
    const std::lock_guard<std::mutex> lock(t.mutex);
    const auto found = t.inflight.find(id);
    if (found == t.inflight.end()) {
        return;
    }
    char text[64];
    std::snprintf(text, sizeof(text), " (%.0f ms) ", clock_ms() - found->second.second);
    t.recent.push_back(found->second.first + text + result);
    if (t.recent.size() > 24) {
        t.recent.pop_front();
    }
    t.inflight.erase(found);
}

std::thread g_watchdog;
std::atomic<bool> g_watchdog_run{false};

std::string narrow(const wchar_t* text)
{
    char out[256] = {};
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out, sizeof(out) - 1, nullptr, nullptr);
    return out;
}

void drain_messages(State& s)
{
    if (s.info == nullptr) {
        return;
    }
    const UINT64 count = s.info->GetNumStoredMessages();
    for (UINT64 index = 0; index < count; ++index) {
        SIZE_T size = 0;
        s.info->GetMessage(index, nullptr, &size);
        std::vector<std::uint8_t> raw(size);
        D3D12_MESSAGE* message = reinterpret_cast<D3D12_MESSAGE*>(raw.data());
        if (size != 0 && SUCCEEDED(s.info->GetMessage(index, message, &size)) && message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING &&
            (s.messages.size() < 40 || s.messages.count(message->pDescription) != 0)) {
            ++s.messages[message->pDescription];
        }
    }
    s.info->ClearStoredMessages();
}

const char* breadcrumb_name(D3D12_AUTO_BREADCRUMB_OP op)
{
    switch (op) {
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "dibujo";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "dibujo con índices";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "órdenes indirectas";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "cálculo";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH: return "mallas";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "copia de búfer";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "copia de textura";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "copia de recurso";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "borrado de color";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "borrado de profundidad";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "barrera";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "presentar";
    default: return "otra";
    }
}

// Con LOWTIDE_DRED=1 y la tarjeta perdida: en qué lista iba, qué orden hizo la última y
// cuál no llegó a hacer, y si hubo un fallo de página con qué recursos había cerca.
void collect_dred(State& s)
{
    if (!s.dred_asked || !s.device || SUCCEEDED(s.device->GetDeviceRemovedReason()) || !s.dred.empty()) {
        return;
    }
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData1> data;
    if (FAILED(s.device.As(&data))) {
        s.dred.push_back("DRED: esta versión de Direct3D no da los datos de la tarjeta perdida");
        return;
    }
    char line[400];
    std::snprintf(line, sizeof(line), "DRED: la tarjeta se perdió (%#lx)", static_cast<unsigned long>(s.device->GetDeviceRemovedReason()));
    s.dred.push_back(line);
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs{};
    if (SUCCEEDED(data->GetAutoBreadcrumbsOutput1(&crumbs))) {
        int shown = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE1* node = crumbs.pHeadAutoBreadcrumbNode; node != nullptr; node = node->pNext) {
            const UINT done = node->pLastBreadcrumbValue != nullptr ? *node->pLastBreadcrumbValue : 0;
            if (done >= node->BreadcrumbCount) {
                continue; // la lista terminó entera
            }
            if (++shown > 8) {
                s.dred.push_back("DRED: ... y más listas sin terminar");
                break;
            }
            std::snprintf(line, sizeof(line), "DRED: lista sin terminar (cola %s, lista %s): %u de %u órdenes hechas",
                node->pCommandQueueDebugNameA != nullptr ? node->pCommandQueueDebugNameA : "-",
                node->pCommandListDebugNameA != nullptr ? node->pCommandListDebugNameA : "-", done, node->BreadcrumbCount);
            s.dred.push_back(line);
            const UINT first = done > 6 ? done - 6 : 0;
            for (UINT at = first; at < node->BreadcrumbCount && at < done + 3 && node->pCommandHistory != nullptr; ++at) {
                std::snprintf(line, sizeof(line), "DRED:   %s orden %u: %s (%d)", at < done ? "hecha  " : (at == done ? "EN CURSO" : "pendiente"), at,
                    breadcrumb_name(node->pCommandHistory[at]), static_cast<int>(node->pCommandHistory[at]));
                s.dred.push_back(line);
            }
        }
        if (shown == 0) {
            s.dred.push_back("DRED: ninguna lista de órdenes quedó a medias");
        }
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
    if (SUCCEEDED(data->GetPageFaultAllocationOutput1(&fault)) && fault.PageFaultVA != 0) {
        std::snprintf(line, sizeof(line), "DRED: fallo de página en la dirección de tarjeta %#llx", static_cast<unsigned long long>(fault.PageFaultVA));
        s.dred.push_back(line);
        int shown = 0;
        for (const D3D12_DRED_ALLOCATION_NODE1* node = fault.pHeadExistingAllocationNode; node != nullptr && shown < 6; node = node->pNext, ++shown) {
            std::snprintf(line, sizeof(line), "DRED:   recurso vivo cercano: %s (tipo %d)", node->ObjectNameA != nullptr ? node->ObjectNameA : "-",
                static_cast<int>(node->AllocationType));
            s.dred.push_back(line);
        }
        shown = 0;
        for (const D3D12_DRED_ALLOCATION_NODE1* node = fault.pHeadRecentFreedAllocationNode; node != nullptr && shown < 6; node = node->pNext, ++shown) {
            std::snprintf(line, sizeof(line), "DRED:   recurso liberado hace poco: %s (tipo %d)", node->ObjectNameA != nullptr ? node->ObjectNameA : "-",
                static_cast<int>(node->AllocationType));
            s.dred.push_back(line);
        }
    } else {
        s.dred.push_back("DRED: sin fallo de página registrado");
    }
}

void fail(State& s, const char* what, HRESULT code)
{
    drain_messages(s);
    collect_dred(s);
    char text[160];
    std::snprintf(text, sizeof(text), "%s (código %#lx)", what, static_cast<unsigned long>(code));
    s.failure = text;
    g_active.store(false, std::memory_order_release);
}

// El formato con tipo de una familia sin tipo, para verla como color o enseñarla.
DXGI_FORMAT typed(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R8_TYPELESS:
        return DXGI_FORMAT_R8_UNORM;
    default:
        return format;
    }
}

// El formato en que se puede enseñar en la ventana; desconocido si no se puede tal cual.
DXGI_FORMAT shown(DXGI_FORMAT format)
{
    switch (typed(format)) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// Envía lo pendiente, espera a que la tarjeta termine y deja la lista lista para grabar.
void flush(State& s)
{
    if (!s.pending) {
        return;
    }
    HRESULT result = s.list->Close();
    if (FAILED(result)) {
        fail(s, "la tarjeta no admitió la lista de órdenes", result);
        return;
    }
    ID3D12CommandList* lists[] = {s.list.Get()};
    s.queue->ExecuteCommandLists(1, lists);
    drain_messages(s);
    ++s.fence_value;
    s.queue->Signal(s.fence.Get(), s.fence_value);
    if (s.fence->GetCompletedValue() < s.fence_value) {
        s.fence->SetEventOnCompletion(s.fence_value, s.fence_event);
        WaitForSingleObject(s.fence_event, INFINITE);
    }
    result = s.allocator->Reset();
    if (SUCCEEDED(result)) {
        result = s.list->Reset(s.allocator.Get(), nullptr);
    }
    if (FAILED(result)) {
        const HRESULT removed = s.device->GetDeviceRemovedReason();
        fail(s, "la tarjeta dejó de responder", FAILED(removed) ? removed : result);
        return;
    }
    s.pending = false;
    ++s.submissions;
    trace().submissions.fetch_add(1, std::memory_order_relaxed);
    s.memory.finished();
}

void transition(State& s, ID3D12Resource* resource, D3D12_RESOURCE_STATES& current, D3D12_RESOURCE_STATES wanted)
{
    if (current == wanted) {
        return;
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = current;
    barrier.Transition.StateAfter = wanted;
    s.list->ResourceBarrier(1, &barrier);
    current = wanted;
    s.pending = true;
}

// La pareja en la tarjeta de una textura del juego, creada la primera vez que hace falta.
Texture* texture_for(State& s, This title)
{
    const auto found = s.textures.find(title);
    if (found != s.textures.end()) {
        return &found->second;
    }
    ResourceDescription description;
    return resource_describe(title, description) ? texture_described(s, title, description) : nullptr;
}

Texture* texture_described(State& s, This title, const ResourceDescription& description)
{
    const auto found = s.textures.find(title);
    if (found != s.textures.end()) {
        return &found->second;
    }
    constexpr std::uint32_t allow_render_target = 1;
    constexpr std::uint32_t allow_depth_stencil = 2;
    constexpr std::uint32_t allow_unordered_access = 4;
    const bool depth = (description.flags & allow_depth_stencil) != 0;
    const bool unordered = !depth && (description.flags & allow_unordered_access) != 0;
    // 3D textures only when the card writes them (a colour-grading table filled by a
    // compute pass, 33 deep): their contents never come from game memory, so `fill`,
    // which copies layer by layer, is never asked for them.
    const bool volume = description.dimension == resource_dimension::texture_3d && unordered;
    if ((description.dimension != resource_dimension::texture_2d && !volume) || description.width == 0 ||
        description.width > 16384 || description.height == 0) {
        return nullptr;
    }
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = description.width;
    desc.Height = description.height;
    desc.DepthOrArraySize = description.depth_or_array_size == 0 ? 1 : description.depth_or_array_size;
    desc.MipLevels = description.mip_levels == 0 ? 1 : description.mip_levels;
    const bool target = !depth && ((description.flags & allow_render_target) != 0 || unordered);
    desc.Format = pc_format(description.format);
    if (target) {
        desc.Format = target_format(desc.Format);
    }
    desc.SampleDesc.Count = description.sample_count == 0 ? 1 : description.sample_count;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                 : target ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                          : D3D12_RESOURCE_FLAG_NONE;
    if (unordered) {
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    Texture made;
    made.state = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE
                 : target ? D3D12_RESOURCE_STATE_RENDER_TARGET
                          : D3D12_RESOURCE_STATE_COPY_DEST;
    const HRESULT result = s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, made.state, nullptr,
        IID_PPV_ARGS(&made.resource));
    if (FAILED(result)) {
        return nullptr;
    }
    made.format = desc.Format;
    made.width = static_cast<std::uint32_t>(desc.Width);
    made.height = desc.Height;
    made.samples = desc.SampleDesc.Count;
    made.depth_or_layers = desc.DepthOrArraySize;
    made.mips = desc.MipLevels;
    made.target = target;
    made.depth = depth;
    made.unordered = unordered;
    made.volume = volume;
    made.bytes = s.device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    ++s.textures_made;
    s.texture_bytes += made.bytes;
    return &s.textures.emplace(title, std::move(made)).first->second;
}

struct WindowSearch {
    DWORD process = 0;
    HWND found = nullptr;
};

BOOL CALLBACK window_seen(HWND window, LPARAM parameter)
{
    WindowSearch* search = reinterpret_cast<WindowSearch*>(parameter);
    DWORD process = 0;
    GetWindowThreadProcessId(window, &process);
    RECT client{};
    if (process == search->process && IsWindowVisible(window) && GetWindow(window, GW_OWNER) == nullptr &&
        GetClientRect(window, &client) && client.right > 0 && client.bottom > 0) {
        search->found = window;
        return FALSE;
    }
    return TRUE;
}

// La ventana del juego: la crea él mismo, con su propio código.
HWND title_window()
{
    WindowSearch search;
    search.process = GetCurrentProcessId();
    EnumWindows(&window_seen, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

// La cadena de presentación tiene el tamaño de lo que se presenta; Windows la estira a
// la ventana, así que no hace falta un sombreador nuestro para escalar.
struct Size {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

bool swap_chain_for(State& s, const Size& source, DXGI_FORMAT format)
{
    if (s.swap_chain != nullptr && s.shown_width == source.width && s.shown_height == source.height &&
        s.shown_format == format) {
        return true;
    }
    if (s.window == nullptr) {
        s.window = title_window();
        if (s.window == nullptr) {
            return false;
        }
    }
    flush(s);
    if (s.swap_chain != nullptr) {
        const HRESULT resized = s.swap_chain->ResizeBuffers(2, source.width, source.height, format, 0);
        if (FAILED(resized)) {
            s.swap_chain.Reset();
            return false;
        }
    } else {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = source.width;
        desc.Height = source.height;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        ComPtr<IDXGISwapChain1> made;
        const HRESULT result = s.factory->CreateSwapChainForHwnd(s.queue.Get(), s.window, &desc, nullptr, nullptr, &made);
        if (FAILED(result) || FAILED(made.As(&s.swap_chain))) {
            s.window = nullptr; // puede que la ventana haya cambiado: se busca otra vez
            return false;
        }
        s.factory->MakeWindowAssociation(s.window, DXGI_MWA_NO_ALT_ENTER);
    }
    s.shown_width = source.width;
    s.shown_height = source.height;
    s.shown_format = format;
    return true;
}

// Copia a un búfer de lectura un píxel de la textura, en el trozo `index`.
void queue_sample(State& s, Texture& texture, std::uint32_t x, std::uint32_t y, std::uint32_t index)
{
    transition(s, texture.resource.Get(), texture.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = texture.resource.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = s.readback.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Offset = static_cast<UINT64>(index) * sample_stride;
    to.PlacedFootprint.Footprint.Format = typed(texture.format);
    to.PlacedFootprint.Footprint.Width = 1;
    to.PlacedFootprint.Footprint.Height = 1;
    to.PlacedFootprint.Footprint.Depth = 1;
    to.PlacedFootprint.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const D3D12_BOX box{x, y, 0, x + 1, y + 1, 1};
    s.list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    s.pending = true;
}

bool read_samples(State& s, std::uint32_t count, std::uint8_t out[][4])
{
    std::uint8_t* data = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(count) * sample_stride};
    if (FAILED(s.readback->Map(0, &range, reinterpret_cast<void**>(&data)))) {
        return false;
    }
    for (std::uint32_t index = 0; index < count; ++index) {
        std::memcpy(out[index], data + static_cast<std::size_t>(index) * sample_stride, 4);
    }
    const D3D12_RANGE none{0, 0};
    s.readback->Unmap(0, &none);
    return true;
}

bool samplable(const Texture& texture)
{
    return texture.samples == 1 && shown(texture.format) != DXGI_FORMAT_UNKNOWN &&
        shown(texture.format) != DXGI_FORMAT_R16G16B16A16_FLOAT;
}

} // namespace internal

bool start(const Options& options, std::string& error)
{
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    if (s.started) {
        return true;
    }
    HRESULT result = CreateDXGIFactory2(0, IID_PPV_ARGS(&s.factory));
    if (FAILED(result)) {
        error = "no se puede hablar con el sistema gráfico de Windows";
        return false;
    }
    ComPtr<IDXGIAdapter1> adapter;
    if (options.software) {
        result = s.factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
    } else {
        result = DXGI_ERROR_NOT_FOUND;
        ComPtr<IDXGIAdapter1> candidate;
        for (UINT index = 0; s.factory->EnumAdapters1(index, &candidate) != DXGI_ERROR_NOT_FOUND; ++index) {
            DXGI_ADAPTER_DESC1 desc{};
            candidate->GetDesc1(&desc);
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                SUCCEEDED(D3D12CreateDevice(candidate.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr))) {
                adapter = candidate;
                result = S_OK;
                break;
            }
            candidate.Reset();
        }
    }
    if (FAILED(result) || adapter == nullptr) {
        error = options.software ? "no hay adaptador por software" : "no hay ninguna tarjeta que admita Direct3D 12";
        s.factory.Reset();
        return false;
    }
    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);
    s.adapter = narrow(desc.Description);
    wchar_t wanted[8] = {};
    s.debug_asked = GetEnvironmentVariableW(L"LOWTIDE_D3D_DEBUG", wanted, 8) != 0 && wanted[0] == L'1';
    wchar_t shots[16] = {};
    s.shot_every = GetEnvironmentVariableW(L"LOWTIDE_SHOTS", shots, 16) != 0 ? static_cast<std::uint32_t>(_wtoi(shots)) : 0;
    wchar_t dred_wanted[8] = {};
    s.dred_asked = GetEnvironmentVariableW(L"LOWTIDE_DRED", dred_wanted, 8) != 0 && dred_wanted[0] == L'1';
    if (s.dred_asked) {
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> dred;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        } else {
            s.dred_asked = false;
        }
    }
    if (s.debug_asked) {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
            debug->EnableDebugLayer();
            s.debug_on = true;
        }
    }
    result = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&s.device));
    if (SUCCEEDED(result) && s.debug_on) {
        s.device.As(&s.info);
    }
    D3D12_COMMAND_QUEUE_DESC queue{};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (SUCCEEDED(result)) {
        result = s.device->CreateCommandQueue(&queue, IID_PPV_ARGS(&s.queue));
    }
    if (SUCCEEDED(result)) {
        result = s.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator));
    }
    if (SUCCEEDED(result)) {
        result = s.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr,
            IID_PPV_ARGS(&s.list));
    }
    if (SUCCEEDED(result)) {
        result = s.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence));
    }
    D3D12_DESCRIPTOR_HEAP_DESC views{};
    views.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    views.NumDescriptors = 1;
    if (SUCCEEDED(result)) {
        result = s.device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&s.view_heap));
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = static_cast<UINT64>(sample_points) * sample_stride;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (SUCCEEDED(result)) {
        result = s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&s.readback));
    }
    if (FAILED(result)) {
        error = "la tarjeta no dejó crear el dispositivo y sus piezas";
        s.readback.Reset();
        s.view_heap.Reset();
        s.fence.Reset();
        s.list.Reset();
        s.allocator.Reset();
        s.queue.Reset();
        s.device.Reset();
        s.factory.Reset();
        return false;
    }
    s.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    s.memory.start(s.device.Get());
    draw_start(s); // sin sus montones, los dibujos se cuentan y no se hacen
    s.started = true;
    g_active.store(true, std::memory_order_release);
    if (s.dred_asked) {
        Trace& t = trace();
        t.on = true;
        g_watchdog_run.store(true);
        g_watchdog = std::thread([device = s.device] {
            const double origin = clock_ms();
            while (g_watchdog_run.load()) {
                const HRESULT reason = device->GetDeviceRemovedReason();
                if (FAILED(reason)) {
                    Trace& t = trace();
                    const std::lock_guard<std::mutex> lock(t.mutex);
                    char line[300];
                    std::snprintf(line, sizeof(line),
                        "primera señal de pérdida: a los %.0f ms del arranque de la tarjeta, motivo %#lx, %llu fotogramas presentados, %llu envíos",
                        clock_ms() - origin, static_cast<unsigned long>(reason),
                        static_cast<unsigned long long>(t.presents.load()), static_cast<unsigned long long>(t.submissions.load()));
                    t.loss.push_back(line);
                    const double now = clock_ms();
                    for (const auto& [id, what] : t.inflight) {
                        std::snprintf(line, sizeof(line), "  en marcha desde hace %.0f ms: ", now - what.second);
                        t.loss.push_back(line + what.first);
                    }
                    for (const std::string& done : t.recent) {
                        t.loss.push_back("  acabó antes: " + done);
                    }
                    return;
                }
                Sleep(2);
            }
        });
    }
    return true;
}

void stop()
{
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    g_active.store(false, std::memory_order_release);
    if (!s.started) {
        return;
    }
    flush(s);
    if (s.fence_event != nullptr) {
        CloseHandle(s.fence_event);
    }
    s.textures.clear();
    stop_makers();
    s.pipelines.clear();
    draw_stop(s);
    compose_stop(s);
    s.memory.stop();
    g_watchdog_run.store(false);
    if (g_watchdog.joinable()) {
        g_watchdog.join();
    }
    s.info.Reset();
    s.last_presented = nullptr;
    s.swap_chain.Reset();
    s.readback.Reset();
    s.view_heap.Reset();
    s.list.Reset();
    s.allocator.Reset();
    s.fence.Reset();
    s.queue.Reset();
    s.device.Reset();
    s.factory.Reset();
    s.fence_event = nullptr;
    s.window = nullptr;
    s.started = false;
    s.pending = false;
}

bool active()
{
    return g_active.load(std::memory_order_acquire);
}

// La operación de la tarjeta para una del juego: se crea la primera vez que una lista
// enviada la pone. Nulo si no se pudo (el motivo queda contado).
namespace {

// Los hilos que crean operaciones de dibujo.
class Makers {
public:
    ~Makers() { stop(); }

    void add(std::function<void()> job)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (threads_.empty()) {
            unsigned count = std::clamp(std::thread::hardware_concurrency() / 2, 2u, 6u);
            // LOWTIDE_MAKERS=<n>: cuántos hilos crean operaciones a la vez (para probar si crearlas en paralelo pierde la tarjeta).
            wchar_t wanted[8] = {};
            if (GetEnvironmentVariableW(L"LOWTIDE_MAKERS", wanted, 8) != 0) {
                count = std::clamp(static_cast<unsigned>(_wtoi(wanted)), 1u, 16u);
            }
            for (unsigned index = 0; index < count; ++index) {
                threads_.emplace_back([this] { run(); });
            }
        }
        jobs_.push_back(std::move(job));
        wake_.notify_one();
    }

    void stop()
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            quit_ = true;
            jobs_.clear();
        }
        wake_.notify_all();
        for (std::thread& thread : threads_) {
            thread.join();
        }
        threads_.clear();
        quit_ = false;
    }

private:
    void run()
    {
        while (true) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return quit_ || !jobs_.empty(); });
                if (quit_) {
                    return;
                }
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            job();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> jobs_;
    std::vector<std::thread> threads_;
    bool quit_ = false;
};

Makers g_makers;

void stop_makers()
{
    g_makers.stop();
}

} // namespace

const HostPipeline* internal::pipeline_for(State& s, const PipelineDescription* description, const BoundTargets& bound)
{
    const bool compute = description->stages[stage_compute] != nullptr;
    // Solo las precompiladas dependen de dónde se dibuja; y las de mallas, ni de la forma.
    std::pair<const PipelineDescription*, BoundTargets> key{description, BoundTargets{}};
    if (description->per_targets) {
        key.second = bound;
        if (description->stages[stage_mesh] != nullptr) {
            key.second.kind = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            key.second.rectangles = false;
        }
    }
    auto found = s.pipelines.find(key);
    if (found == s.pipelines.end()) {
        const std::shared_ptr<State::Made> fresh = std::make_shared<State::Made>();
        fresh->per_targets = description->per_targets;
        found = s.pipelines.emplace(key, fresh).first;
        // El hilo trabaja con su copia de la descripción: el juego puede soltar la
        // operación mientras tanto.
        g_makers.add([fresh, copy = *description, targets = key.second, device = s.device] {
            const double before = clock_ms();
            char label[96];
            std::snprintf(label, sizeof(label), "operación %p (%s)", static_cast<const void*>(fresh.get()),
                copy.stages[stage_compute] != nullptr ? "cálculo" : (copy.stages[stage_mesh] != nullptr ? "mallas" : "dibujo"));
            const std::uint64_t traced = trace_begin(label);
            const bool usable = make_pipeline(device.Get(), copy, targets, fresh->pipeline, fresh->why);
            trace_end(traced, usable ? "bien" : "no se pudo: " + fresh->why);
            fresh->ms = clock_ms() - before;
            fresh->status.store(usable ? 1 : 2, std::memory_order_release);
        });
    }
    State::Made& made = *found->second;
    int status = made.status.load(std::memory_order_acquire);
    // Las cifras de la capa de referencia: medio segundo por fotograma, y diez para los
    // pases sobre la pantalla (por debajo de los 30 s del vigilante del juego).
    double& left = screen_pass(*description, bound) ? s.pipeline_wait_screen_left_ms : s.pipeline_wait_left_ms;
    if (status == 0 && left > 0) {
        const double before = clock_ms();
        double waited = 0;
        while (status == 0 && waited < left) {
            Sleep(1);
            status = made.status.load(std::memory_order_acquire);
            waited = clock_ms() - before;
        }
        left -= waited;
        ++s.pipelines_awaited;
        s.pipelines_awaited_ms += waited;
    }
    if (status == 0) {
        ++s.draw_notes[compute ? "cálculos saltados mientras su operación se crea"
                               : "dibujos saltados mientras su operación se crea"];
        return nullptr;
    }
    if (!made.counted) {
        made.counted = true;
        s.pipeline_ms += made.ms;
        s.pipeline_slowest_ms = made.ms > s.pipeline_slowest_ms ? made.ms : s.pipeline_slowest_ms;
        if (status == 1) {
            ++s.pipelines_made;
            s.pipelines_mesh += made.pipeline.mesh ? 1 : 0;
            s.pipelines_compute += made.pipeline.compute ? 1 : 0;
            s.pipelines_rectangles += made.pipeline.rectangles ? 1 : 0;
            s.pipelines_rectangles_whole += made.pipeline.completes_rectangles ? 1 : 0;
            s.pipelines_per_targets += made.per_targets ? 1 : 0;
        } else {
            ++s.pipelines_failed;
            ++s.pipeline_failures[made.why];
        }
    }
    return status == 1 ? &made.pipeline : nullptr;
}

void replay(const Recording& recording)
{
    if (!active() || recording.empty()) {
        return;
    }
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    if (!active()) {
        return;
    }
    Binding binding;
    for (const Op& op : recording.ops) {
        if (!active()) {
            return;
        }
        switch (op.kind) {
        case OpKind::set_pipeline:
            ++s.pipeline_sets;
            binding.pipeline = op.pipeline;
            break;
        default:
            apply(s, binding, recording, op);
            break;
        }
    }
}

void finish()
{
    if (!active()) {
        return;
    }
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    if (active()) {
        flush(s);
    }
}

namespace {

std::uint32_t crc32(std::uint32_t crc, const std::uint8_t* data, std::size_t size)
{
    static std::uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (std::uint32_t index = 0; index < 256; ++index) {
            std::uint32_t value = index;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1) != 0 ? 0xEDB88320u ^ (value >> 1) : value >> 1;
            }
            table[index] = value;
        }
        ready = true;
    }
    crc = ~crc;
    for (std::size_t index = 0; index < size; ++index) {
        crc = table[(crc ^ data[index]) & 0xff] ^ (crc >> 8);
    }
    return ~crc;
}

void put_be(std::vector<std::uint8_t>& out, std::uint32_t value)
{
    out.push_back(static_cast<std::uint8_t>(value >> 24));
    out.push_back(static_cast<std::uint8_t>(value >> 16));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
}

void put_chunk(std::vector<std::uint8_t>& out, const char* name, const std::vector<std::uint8_t>& body)
{
    put_be(out, static_cast<std::uint32_t>(body.size()));
    const std::size_t start = out.size();
    out.insert(out.end(), name, name + 4);
    out.insert(out.end(), body.begin(), body.end());
    put_be(out, crc32(0, out.data() + start, out.size() - start));
}

// Un PNG sin comprimir (bloques «guardados»): no hace falta ninguna biblioteca.
bool write_png(const wchar_t* path, std::uint32_t width, std::uint32_t height, const std::vector<std::uint8_t>& rgba)
{
    std::vector<std::uint8_t> raw;
    raw.reserve((std::size_t{width} * 4 + 1) * height);
    for (std::uint32_t y = 0; y < height; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgba.begin() + std::size_t{y} * width * 4, rgba.begin() + (std::size_t{y} + 1) * width * 4);
    }
    std::vector<std::uint8_t> packed = {0x78, 0x01};
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (const std::uint8_t byte : raw) {
        a = (a + byte) % 65521;
        b = (b + a) % 65521;
    }
    for (std::size_t at = 0; at < raw.size(); at += 65535) {
        const std::size_t piece = raw.size() - at < 65535 ? raw.size() - at : 65535;
        packed.push_back(at + piece == raw.size() ? 1 : 0);
        packed.push_back(static_cast<std::uint8_t>(piece));
        packed.push_back(static_cast<std::uint8_t>(piece >> 8));
        packed.push_back(static_cast<std::uint8_t>(~piece));
        packed.push_back(static_cast<std::uint8_t>(~piece >> 8));
        packed.insert(packed.end(), raw.begin() + static_cast<std::ptrdiff_t>(at), raw.begin() + static_cast<std::ptrdiff_t>(at + piece));
    }
    put_be(packed, b << 16 | a);
    std::vector<std::uint8_t> file = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    std::vector<std::uint8_t> header;
    put_be(header, width);
    put_be(header, height);
    header.insert(header.end(), {8, 6, 0, 0, 0});
    put_chunk(file, "IHDR", header);
    put_chunk(file, "IDAT", packed);
    put_chunk(file, "IEND", {});
    const HANDLE handle = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const BOOL done = WriteFile(handle, file.data(), static_cast<DWORD>(file.size()), &written, nullptr);
    CloseHandle(handle);
    return done != FALSE && written == file.size();
}

} // namespace

namespace {

float half_to_float(std::uint16_t half)
{
    const std::uint32_t exponent = (half >> 10) & 31;
    const std::uint32_t mantissa = half & 1023;
    float value = 0;
    if (exponent == 0) {
        value = static_cast<float>(mantissa) / 1024.0f / 16384.0f;
    } else if (exponent == 31) {
        value = 65504.0f;
    } else {
        float scale = 1.0f;
        for (std::uint32_t step = 15; step < exponent; ++step) {
            scale *= 2.0f;
        }
        for (std::uint32_t step = exponent; step < 15; ++step) {
            scale *= 0.5f;
        }
        value = (1.0f + static_cast<float>(mantissa) / 1024.0f) * scale;
    }
    return (half & 0x8000) != 0 ? -value : value;
}

std::uint8_t to_byte(float value)
{
    return value <= 0 ? 0 : value >= 1 ? 255 : static_cast<std::uint8_t>(value * 255.0f + 0.5f);
}

// Guarda el primer nivel de una textura de la tarjeta en un PNG, a la mitad si es
// grande y sin transparencia: lo que cuenta es verla.
bool save_texture(State& s, Texture& texture, const std::wstring& path, std::uint32_t widest = 1280)
{
    const DXGI_FORMAT format = shown(texture.format);
    if (texture.samples != 1 || texture.depth || format == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    const std::uint32_t pixel_bytes = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
    const std::uint32_t row_pitch = (texture.width * pixel_bytes + 255) & ~255u;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = std::uint64_t{row_pitch} * texture.height;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    if (FAILED(s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&readback)))) {
        return false;
    }
    transition(s, texture.resource.Get(), texture.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = texture.resource.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = readback.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Footprint.Format = typed(texture.format);
    to.PlacedFootprint.Footprint.Width = texture.width;
    to.PlacedFootprint.Footprint.Height = texture.height;
    to.PlacedFootprint.Footprint.Depth = 1;
    to.PlacedFootprint.Footprint.RowPitch = row_pitch;
    s.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    s.pending = true;
    flush(s);
    std::uint8_t* data = nullptr;
    if (!active() || FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&data)))) {
        return false;
    }
    const std::uint32_t step = (texture.width + widest - 1) / widest;
    const std::uint32_t width = texture.width / step;
    const std::uint32_t height = texture.height / step;
    std::vector<std::uint8_t> rgba(std::size_t{width} * height * 4);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint8_t* pixel = data + std::size_t{y} * step * row_pitch + std::size_t{x} * step * pixel_bytes;
            std::uint8_t* out = rgba.data() + (std::size_t{y} * width + x) * 4;
            if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                std::uint16_t halves[4];
                std::memcpy(halves, pixel, sizeof(halves));
                out[0] = to_byte(half_to_float(halves[0]));
                out[1] = to_byte(half_to_float(halves[1]));
                out[2] = to_byte(half_to_float(halves[2]));
            } else if (format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                std::uint32_t packed = 0;
                std::memcpy(&packed, pixel, 4);
                out[0] = static_cast<std::uint8_t>((packed & 1023) >> 2);
                out[1] = static_cast<std::uint8_t>(((packed >> 10) & 1023) >> 2);
                out[2] = static_cast<std::uint8_t>(((packed >> 20) & 1023) >> 2);
            } else {
                out[0] = format == DXGI_FORMAT_B8G8R8A8_UNORM ? pixel[2] : pixel[0];
                out[1] = pixel[1];
                out[2] = format == DXGI_FORMAT_B8G8R8A8_UNORM ? pixel[0] : pixel[2];
            }
            out[3] = 255;
        }
    }
    readback->Unmap(0, nullptr);
    return write_png(path.c_str(), width, height, rgba);
}

} // namespace

// Guarda lo último presentado y, a su lado, las demás texturas que la tarjeta tiene
// (`nombre-N.png`): para ver en cuál de ellas está o falta la imagen.
bool save_presented(const wchar_t* path)
{
    if (!active()) {
        return false;
    }
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto found = s.textures.find(s.last_presented);
    if (!active() || found == s.textures.end()) {
        return false;
    }
    const std::wstring name(path);
    const std::size_t dot = name.rfind(L'.');
    const std::wstring stem = dot == std::wstring::npos ? name : name.substr(0, dot);
    unsigned number = 0;
    for (auto& [title, texture] : s.textures) {
        if (title != s.last_presented && number < 16 && active()) {
            ++number;
            save_texture(s, texture, stem + L"-" + std::to_wstring(number) + L".png");
        }
    }
    // Y lo que quedó en la ventana tras mezclar los planos: el búfer recién enseñado.
    if (s.swap_chain != nullptr && active()) {
        DXGI_SWAP_CHAIN_DESC1 chain{};
        s.swap_chain->GetDesc1(&chain);
        const UINT shown_index = (s.swap_chain->GetCurrentBackBufferIndex() + chain.BufferCount - 1) % chain.BufferCount;
        Texture window;
        if (SUCCEEDED(s.swap_chain->GetBuffer(shown_index, IID_PPV_ARGS(&window.resource)))) {
            window.format = s.shown_format;
            window.width = s.shown_width;
            window.height = s.shown_height;
            window.state = D3D12_RESOURCE_STATE_PRESENT;
            save_texture(s, window, stem + L"-ventana.png");
            if (active()) {
                transition(s, window.resource.Get(), window.state, D3D12_RESOURCE_STATE_PRESENT);
                flush(s);
            }
        }
    }
    return active() && save_texture(s, found->second, name);
}

void forget_pipeline(const PipelineDescription* description)
{
    if (!active()) {
        return;
    }
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto first = s.pipelines.lower_bound({description, BoundTargets{}});
    auto last = first;
    while (last != s.pipelines.end() && last->first.first == description) {
        ++last;
    }
    if (first == last) {
        return;
    }
    flush(s); // puede haber órdenes pendientes que la usan
    s.pipelines.erase(first, last);
}

void present(This source, This overlay_title)
{
    if (!active()) {
        return;
    }
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    if (!active()) {
        return;
    }
    ++s.presents;
    s.pipeline_wait_left_ms = 500;
    s.pipeline_wait_screen_left_ms = 10000;
    s.last_presented = source;
    if (s.presents % refresh_every == 0) {
        refresh_textures(s);
    }
    Texture* texture = texture_for(s, source);
    const DXGI_FORMAT format = texture != nullptr ? shown(texture->format) : DXGI_FORMAT_UNKNOWN;
    if (texture == nullptr || texture->samples != 1 || format == DXGI_FORMAT_UNKNOWN) {
        ++s.presents_not_shown;
        flush(s);
        return;
    }
    const bool sample = samplable(*texture) && s.presents % sample_every == 1;
    if (sample) {
        const std::uint32_t points[sample_points][2] = {
            {texture->width / 2, texture->height / 2},
            {texture->width / 4, texture->height / 4},
            {texture->width * 3 / 4, texture->height / 4},
            {texture->width / 4, texture->height * 3 / 4},
            {texture->width * 3 / 4, texture->height * 3 / 4},
        };
        for (std::uint32_t index = 0; index < sample_points; ++index) {
            queue_sample(s, *texture, points[index][0], points[index][1], index);
        }
    }
    // Con un plano de interfaz encima, la ventana toma el tamaño del mayor de los dos y
    // se dibujan mezclados; con uno solo basta copiarlo.
    Texture* overlay = overlay_title != nullptr ? texture_for(s, overlay_title) : nullptr;
    if (overlay != nullptr && (overlay->samples != 1 || overlay->depth || shown(overlay->format) == DXGI_FORMAT_UNKNOWN)) {
        overlay = nullptr;
    }
    Size size{texture->width, texture->height};
    if (overlay != nullptr && overlay->width > size.width) {
        size = Size{overlay->width, overlay->height};
    }
    const bool window = swap_chain_for(s, size, format);
    if (window && overlay != nullptr) {
        ComPtr<ID3D12Resource> back;
        Texture* planes[2] = {texture, overlay};
        if (SUCCEEDED(s.swap_chain->GetBuffer(s.swap_chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back))) &&
            compose(s, back.Get(), format, size.width, size.height, planes, 2)) {
            ++s.presents_composed;
        }
    } else if (window) {
        ComPtr<ID3D12Resource> back;
        if (SUCCEEDED(s.swap_chain->GetBuffer(s.swap_chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)))) {
            transition(s, texture->resource.Get(), texture->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_RESOURCE_STATES back_state = D3D12_RESOURCE_STATE_PRESENT;
            transition(s, back.Get(), back_state, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = texture->resource.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION to{};
            to.pResource = back.Get();
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            s.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            transition(s, back.Get(), back_state, D3D12_RESOURCE_STATE_PRESENT);
            s.pending = true;
        }
    } else {
        ++s.presents_no_window;
    }
    flush(s);
    if (!active()) {
        return;
    }
    if (window) {
        // Sin esperar al refresco de la pantalla: el ritmo lo pone el juego.
        const HRESULT result = s.swap_chain->Present(0, 0);
        if (FAILED(result)) {
            fail(s, "la tarjeta no admitió la presentación", result);
            return;
        }
        ++s.presents_shown;
        trace().presents.fetch_add(1, std::memory_order_relaxed);
        if (s.shot_every != 0 && s.presents % s.shot_every == 0) {
            // Una captura de lo que acaba de salir en la ventana, a tamaño reducido.
            DXGI_SWAP_CHAIN_DESC1 chain{};
            s.swap_chain->GetDesc1(&chain);
            const UINT shown_index = (s.swap_chain->GetCurrentBackBufferIndex() + chain.BufferCount - 1) % chain.BufferCount;
            Texture shot;
            if (SUCCEEDED(s.swap_chain->GetBuffer(shown_index, IID_PPV_ARGS(&shot.resource)))) {
                shot.format = s.shown_format;
                shot.width = s.shown_width;
                shot.height = s.shown_height;
                shot.state = D3D12_RESOURCE_STATE_PRESENT;
                wchar_t name[48];
                swprintf_s(name, L"ventana-%06llu.png", static_cast<unsigned long long>(s.presents));
                save_texture(s, shot, name, 1280);
                if (active()) {
                    transition(s, shot.resource.Get(), shot.state, D3D12_RESOURCE_STATE_PRESENT);
                    flush(s);
                }
            }
        }
    }
    if (sample && read_samples(s, sample_points, s.samples)) {
        s.sampled = true;
        s.sampled_frame = s.presents;
    }
}

void forget(This resource)
{
    if (!active()) {
        return;
    }
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto found = s.textures.find(resource);
    if (found == s.textures.end()) {
        return;
    }
    flush(s); // puede haber órdenes pendientes que la nombran
    s.texture_bytes -= found->second.bytes;
    s.textures.erase(found);
}

bool read_pixel(This resource, std::uint32_t x, std::uint32_t y, std::uint8_t rgba[4])
{
    if (!active()) {
        return false;
    }
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto found = s.textures.find(resource);
    if (found == s.textures.end() || !samplable(found->second) || x >= found->second.width ||
        y >= found->second.height) {
        return false;
    }
    queue_sample(s, found->second, x, y, 0);
    flush(s);
    std::uint8_t out[1][4];
    if (!active() || !read_samples(s, 1, out)) {
        return false;
    }
    std::memcpy(rgba, out[0], 4);
    return true;
}

std::vector<std::string> summary()
{
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    std::vector<std::string> out;
    if (!s.started) {
        return out;
    }
    out.push_back("tarjeta: " + s.adapter + (s.failure.empty() ? "" : "; DEJÓ DE FUNCIONAR: " + s.failure));
    for (const std::string& line : s.dred) {
        out.push_back("tarjeta, " + line);
    }
    {
        Trace& t = trace();
        const std::lock_guard<std::mutex> trace_lock(t.mutex);
        for (const std::string& line : t.loss) {
            out.push_back("tarjeta, " + line);
        }
    }
    if (s.debug_asked) {
        out.push_back(s.debug_on ? "tarjeta, capa de diagnóstico de Direct3D puesta: " + std::to_string(s.messages.size()) +
                                       " mensajes distintos"
                                 : "tarjeta, capa de diagnóstico pedida pero no instalada en este Windows");
        for (const auto& [text, count] : s.messages) {
            out.push_back("tarjeta, Direct3D dice (" + std::to_string(count) + "): " + text.substr(0, 600));
        }
    }
    out.push_back("tarjeta, texturas con pareja: " + std::to_string(s.textures.size()) + " vivas (" +
                  std::to_string(s.texture_bytes >> 20) + " MiB), " + std::to_string(s.textures_made) +
                  " creadas en total");
    out.push_back("tarjeta, borrados de color hechos: " + std::to_string(s.clears) + "; sin hacer por no ser destino de color: " +
                  std::to_string(s.clears_skipped));
    out.push_back("tarjeta, fotogramas: " + std::to_string(s.presents) + " presentados por el juego, " +
                  std::to_string(s.presents_shown) + " enseñados en la ventana, " + std::to_string(s.presents_no_window) +
                  " sin ventana, " + std::to_string(s.presents_not_shown) + " de un formato que no se enseña, " +
                  std::to_string(s.presents_composed) + " con el plano de interfaz mezclado encima; " +
                  std::to_string(s.submissions) + " envíos a la tarjeta");
    if (s.pipeline_sets != 0) {
        char text[640];
        std::snprintf(text, sizeof(text),
            "tarjeta, operaciones de dibujo: %llu creadas (%llu de mallas, %llu de cálculo, %llu precompiladas, %llu de "
            "rectángulos enteros y %llu de rectángulos a medias) y %llu que no "
            "se pudieron, en %.0f ms de hilos aparte (la más lenta, %.0f ms; esperadas %llu veces, %.0f ms); puestas por las "
            "listas %llu veces",
            static_cast<unsigned long long>(s.pipelines_made), static_cast<unsigned long long>(s.pipelines_mesh),
            static_cast<unsigned long long>(s.pipelines_compute), static_cast<unsigned long long>(s.pipelines_per_targets),
            static_cast<unsigned long long>(s.pipelines_rectangles_whole),
            static_cast<unsigned long long>(s.pipelines_rectangles),
            static_cast<unsigned long long>(s.pipelines_failed), s.pipeline_ms, s.pipeline_slowest_ms,
            static_cast<unsigned long long>(s.pipelines_awaited), s.pipelines_awaited_ms,
            static_cast<unsigned long long>(s.pipeline_sets));
        out.emplace_back(text);
        std::size_t reasons = 0;
        for (const auto& [why, count] : s.pipeline_failures) {
            if (reasons++ < 12) {
                out.push_back("tarjeta, operación no creada (" + std::to_string(count) + "): " + why);
            }
        }
    }
    for (std::string& line : draw_summary(s)) {
        out.push_back(std::move(line));
    }
    for (std::string& line : s.memory.summary()) {
        out.push_back(std::move(line));
    }
    if (s.swap_chain != nullptr) {
        out.push_back("tarjeta, lo presentado mide " + std::to_string(s.shown_width) + " x " +
                      std::to_string(s.shown_height) + " (formato " + std::to_string(static_cast<unsigned>(s.shown_format)) +
                      ")");
    }
    if (s.sampled) {
        std::string text = "tarjeta, color de lo presentado en el fotograma " + std::to_string(s.sampled_frame) +
            " (centro y cuatro cuartos, rojo verde azul alfa):";
        for (const std::uint8_t* sample : s.samples) {
            char one[40];
            std::snprintf(one, sizeof(one), " %u,%u,%u,%u;", sample[0], sample[1], sample[2], sample[3]);
            text += one;
        }
        out.push_back(text);
    }
    std::size_t listed = 0;
    for (const auto& entry : s.textures) {
        const Texture& texture = entry.second;
        if (texture.cleared && listed < 8) {
            char one[160];
            std::snprintf(one, sizeof(one),
                "tarjeta, último borrado de la textura de %u x %u (formato %u): %.3f, %.3f, %.3f, %.3f", texture.width,
                texture.height, static_cast<unsigned>(texture.format), texture.last_clear[0], texture.last_clear[1],
                texture.last_clear[2], texture.last_clear[3]);
            out.emplace_back(one);
            ++listed;
        }
    }
    return out;
}

} // namespace lt::graphics::host
