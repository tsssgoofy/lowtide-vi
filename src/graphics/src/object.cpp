#include "object.h"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "descriptor.h"
#include "host/host.h"
#include "host/memory.h"
#include "host/shaders.h"
#include "lt/graphics/graphics.h"
#include "fidelityfx.h"
#include "xg.h"
#include "pipeline.h"
#include "root.h"
#include "resource.h"

namespace lt::graphics {

namespace {

const char* const kind_names[static_cast<unsigned>(Kind::count)] = {
    "dispositivo",
    "dispositivo de pantalla",
    "adaptador",
    "fábrica",
    "salida de vídeo",
    "montón de memoria",
    "recurso",
    "señal",
    "cola de órdenes",
    "reserva de órdenes",
    "lista de órdenes",
    "montón de descriptores",
    "firma raíz",
    "montón de consultas",
    "firma de órdenes indirectas",
    "operación de dibujo",
    "calculador de texturas",
};

std::atomic<StopHandler> g_stop_handler{nullptr};
std::atomic<void*> g_stop_context{nullptr};
std::atomic<std::uint64_t> g_calls[static_cast<unsigned>(Kind::count)][max_slots];

// La interfaz base de todos los objetos.
constexpr Guid unknown_interface{0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

struct PrivateKey {
    const Object* object;
    Guid id;
    bool operator<(const PrivateKey& other) const
    {
        if (object != other.object) {
            return object < other.object;
        }
        return std::memcmp(&id, &other.id, sizeof(Guid)) < 0;
    }
};
std::mutex g_private_mutex;
std::map<PrivateKey, std::vector<std::uint8_t>> g_private;

std::mutex g_created_mutex;
std::map<const Object*, Guid> g_created;

// Errores de la interfaz gráfica para «no está» y «no cabe».
constexpr HRESULT not_found = static_cast<HRESULT>(0x887A0002u);
constexpr HRESULT more_data = static_cast<HRESULT>(0x887A0003u);

HRESULT WINAPI get_private_data(This self, const Guid* id, std::uint32_t* size, std::uint8_t* data)
{
    if (id == nullptr || size == nullptr) {
        return E_INVALIDARG;
    }
    const std::lock_guard<std::mutex> lock(g_private_mutex);
    const auto found = g_private.find(PrivateKey{self, *id});
    if (found == g_private.end()) {
        *size = 0;
        return not_found;
    }
    const std::uint32_t length = static_cast<std::uint32_t>(found->second.size());
    const std::uint32_t room = *size;
    *size = length;
    if (data == nullptr) {
        return S_OK;
    }
    if (room < length) {
        return more_data;
    }
    std::memcpy(data, found->second.data(), length);
    return S_OK;
}

// Sin datos, borra la entrada.
HRESULT WINAPI set_private_data(This self, const Guid* id, std::uint32_t size, const std::uint8_t* data)
{
    if (id == nullptr) {
        return E_INVALIDARG;
    }
    const std::lock_guard<std::mutex> lock(g_private_mutex);
    if (data == nullptr) {
        g_private.erase(PrivateKey{self, *id});
    } else {
        g_private[PrivateKey{self, *id}].assign(data, data + size);
    }
    return S_OK;
}

// Los nombres que el juego pone a sus objetos no se usan.
HRESULT WINAPI set_name(This, const wchar_t*)
{
    return S_OK;
}

} // namespace

const char* kind_name(Kind kind)
{
    const unsigned index = static_cast<unsigned>(kind);
    return index < static_cast<unsigned>(Kind::count) ? kind_names[index] : "objeto desconocido";
}

bool same(const Guid* asked, const Guid& known)
{
    return asked != nullptr && std::memcmp(asked, &known, sizeof(Guid)) == 0;
}

bool is_unknown(const Guid* asked)
{
    return same(asked, unknown_interface);
}

HRESULT report_missing(unsigned kind, unsigned slot, std::uint64_t caller) noexcept
{
    const StopHandler handler = g_stop_handler.load(std::memory_order_acquire);
    if (handler != nullptr) {
        Stop stop;
        stop.object = kind_name(static_cast<Kind>(kind));
        stop.slot = slot;
        stop.caller = caller;
        handler(stop, g_stop_context.load(std::memory_order_acquire));
    }
    return E_NOTIMPL;
}

HRESULT report_interface(Kind kind, const Guid* asked, std::uint64_t caller) noexcept
{
    const StopHandler handler = g_stop_handler.load(std::memory_order_acquire);
    if (handler != nullptr) {
        Stop stop;
        stop.object = kind_name(kind);
        stop.caller = caller;
        stop.interface_asked = true;
        if (asked != nullptr) {
            std::memcpy(stop.interface_id, asked, sizeof(Guid));
        }
        handler(stop, g_stop_context.load(std::memory_order_acquire));
    }
    return E_NOINTERFACE;
}

void tally(Kind kind, unsigned slot) noexcept
{
    if (slot < max_slots) {
        g_calls[static_cast<unsigned>(kind)][slot].fetch_add(1, std::memory_order_relaxed);
    }
}

ULONG WINAPI add_reference(This self)
{
    return self->references.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG WINAPI release_kept(This self)
{
    std::uint32_t current = self->references.load(std::memory_order_relaxed);
    while (current != 0 && !self->references.compare_exchange_weak(current, current - 1, std::memory_order_relaxed)) {
    }
    return current == 0 ? 0 : current - 1;
}

void fill_object_methods(Table& table)
{
    table[1] = slot(&add_reference);
    table[2] = slot(&release_kept);
    table[3] = slot(&get_private_data);
    table[4] = slot(&set_private_data);
    table[6] = slot(&set_name);
}

HRESULT hand_over(This found, This* out)
{
    if (out == nullptr) {
        return E_POINTER;
    }
    add_reference(found);
    *out = found;
    return S_OK;
}

void remember_interface(This object, const Guid* asked)
{
    if (asked != nullptr) {
        const std::lock_guard<std::mutex> lock(g_created_mutex);
        g_created[object] = *asked;
    }
}

void forget_object(This object)
{
    {
        const std::lock_guard<std::mutex> lock(g_created_mutex);
        g_created.erase(object);
    }
    const std::lock_guard<std::mutex> lock(g_private_mutex);
    for (auto entry = g_private.begin(); entry != g_private.end();) {
        entry = entry->first.object == object ? g_private.erase(entry) : std::next(entry);
    }
}

bool created_as(This object, const Guid* asked)
{
    const std::lock_guard<std::mutex> lock(g_created_mutex);
    const auto found = g_created.find(object);
    return found != g_created.end() && same(asked, found->second);
}

Counters& counters()
{
    static Counters all;
    return all;
}

bool writable(std::uint64_t address, std::size_t size)
{
    std::uint64_t at = address;
    const std::uint64_t end = address + size;
    while (at < end) {
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) == 0) {
            return false;
        }
        const DWORD access = info.Protect & 0xffu;
        const bool can_write = info.State == MEM_COMMIT && (info.Protect & PAGE_GUARD) == 0 &&
            (access == PAGE_READWRITE || access == PAGE_WRITECOPY || access == PAGE_EXECUTE_READWRITE ||
                access == PAGE_EXECUTE_WRITECOPY);
        if (!can_write) {
            return false;
        }
        at = reinterpret_cast<std::uint64_t>(info.BaseAddress) + info.RegionSize;
    }
    return address != 0;
}

std::vector<std::string> summary()
{
    const Counters& all = counters();
    std::vector<std::string> out;
    std::string made;
    for (unsigned kind = 0; kind < static_cast<unsigned>(Kind::count); ++kind) {
        const std::uint64_t count = all.objects_created[kind].load(std::memory_order_relaxed);
        if (count != 0) {
            made += (made.empty() ? "" : ", ") + std::to_string(count) + " de " + kind_names[kind];
        }
    }
    if (!made.empty()) {
        out.push_back("objetos creados: " + made);
    }
    const auto line = [&out](const char* text, const std::atomic<std::uint64_t>& value) {
        const std::uint64_t count = value.load(std::memory_order_relaxed);
        if (count != 0) {
            out.push_back(std::string(text) + ": " + std::to_string(count));
        }
    };
    for (std::string& text : descriptor_summary()) {
        out.push_back(std::move(text));
    }
    for (std::string& text : resource_summary()) {
        out.push_back(std::move(text));
    }
    for (std::string& text : root_summary()) {
        out.push_back(std::move(text));
    }
    for (std::string& text : pipeline_summary()) {
        out.push_back(std::move(text));
    }
    for (std::string& text : fidelityfx_summary()) {
        out.push_back(std::move(text));
    }
    for (std::string& text : xg_summary()) {
        out.push_back(std::move(text));
    }
    for (std::string& text : host::summary()) {
        out.push_back(std::move(text));
    }
    line("listas de órdenes enviadas", all.lists_executed);
    line("fotogramas presentados", all.frames_presented);
    line("peticiones de poner páginas en el rango de la tarjeta", all.page_mapping_calls);
    line("páginas puestas en el rango de la tarjeta", all.pages_mapped);
    line("páginas quitadas del rango de la tarjeta", all.pages_unmapped);
    line("tramos de páginas que no se pudieron poner en el rango de la tarjeta", all.page_mappings_failed);
    line("esperas a una señal dadas por cumplidas al agotarse", all.fence_waits_expired);
    line("escrituras que haría la tarjeta, hechas al momento", all.card_writes_done);
    line("escrituras que haría la tarjeta en memoria sin acceso, no hechas", all.card_writes_skipped);
    line("escrituras que haría la tarjeta en el valor de una señal (avisan a quien espera)", all.card_writes_to_fences);
    return out;
}

bool start_host(const HostOptions& options, std::string& error)
{
    host::Options host_options;
    host_options.software = options.software;
    return host::start(host_options, error);
}

void stop_host()
{
    host::stop();
}

namespace {

std::atomic<MemoryLocator> g_memory_locator{nullptr};

bool locate(std::uint64_t address, host::Located& out)
{
    const MemoryLocator locator = g_memory_locator.load(std::memory_order_acquire);
    GameMemoryPlace place;
    if (locator == nullptr || !locator(address, place)) {
        return false;
    }
    out.lot = place.lot;
    out.base = place.base;
    out.lot_bytes = place.lot_bytes;
    out.offset = place.offset;
    out.run = place.run;
    out.openable = place.openable;
    return true;
}

} // namespace

namespace {
std::atomic<PageMapper> g_page_mapper{nullptr};
}

void set_page_mapper(PageMapper mapper)
{
    g_page_mapper.store(mapper, std::memory_order_release);
}

PageMapperRoutine page_mapper()
{
    return g_page_mapper.load(std::memory_order_acquire);
}

void set_memory_locator(MemoryLocator locator)
{
    g_memory_locator.store(locator, std::memory_order_release);
    host::set_locator(locator != nullptr ? &locate : nullptr);
}

bool save_frame(const std::filesystem::path& file)
{
    return host::save_presented(file.c_str());
}

bool use_shader_cache(const std::filesystem::path& description, std::string& error)
{
    std::ifstream file(description);
    if (!file) {
        error = "no hay fichero que describa la caché de sombreadores";
        return false;
    }
    std::string folder;
    std::string precompiled;
    std::vector<host::Digest> translations;
    std::vector<std::uint32_t> versions;
    bool readable = true;
    for (std::string line; std::getline(file, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const std::size_t tab = line.find('\t');
        if (line.empty() || line[0] == '#' || tab == std::string::npos) {
            continue;
        }
        const std::string name = line.substr(0, tab);
        const std::string value = line.substr(tab + 1);
        if (name == "cache") {
            folder = value;
        } else if (name == "precompiled") {
            precompiled = value;
        } else if (name == "translation") {
            // `translation<TAB>fingerprint[<TAB>version]`: the entry version of the translator
            // that wrote it (2 when absent, Whiplash's; 1 for Victory and its forks).
            const std::size_t second = value.find('\t');
            host::Digest digest;
            readable = host::from_hex(value.substr(0, second), digest) && readable;
            std::uint32_t version = 2;
            if (second != std::string::npos) {
                const std::string text = value.substr(second + 1);
                char* end = nullptr;
                const unsigned long read = std::strtoul(text.c_str(), &end, 10);
                readable = !text.empty() && end == text.c_str() + text.size() && read <= 0xffffffffUL && readable;
                version = static_cast<std::uint32_t>(read);
            }
            translations.push_back(digest);
            versions.push_back(version);
        }
    }
    if (folder.empty() || translations.empty() || !readable) {
        error = "the shader cache file does not give `cache` and `translation` (64 hex digits, optionally followed by the entry version)";
        return false;
    }
    std::error_code failed;
    const std::filesystem::path path(std::u8string(folder.begin(), folder.end()));
    if (!std::filesystem::is_directory(path, failed)) {
        error = "la carpeta de la caché de sombreadores no existe";
        return false;
    }
    host::use_store(std::make_unique<host::ShaderStore>(path, std::move(translations), std::move(versions)));
    if (!precompiled.empty()) {
        use_precompiled(std::filesystem::path(std::u8string(precompiled.begin(), precompiled.end())));
    }
    return true;
}

void set_stop_handler(StopHandler handler, void* context)
{
    g_stop_context.store(context, std::memory_order_release);
    g_stop_handler.store(handler, std::memory_order_release);
}

std::vector<MethodCalls> method_calls()
{
    std::vector<MethodCalls> out;
    for (unsigned kind = 0; kind < static_cast<unsigned>(Kind::count); ++kind) {
        for (unsigned index = 0; index < max_slots; ++index) {
            const std::uint64_t calls = g_calls[kind][index].load(std::memory_order_relaxed);
            if (calls != 0) {
                out.push_back(MethodCalls{kind_names[kind], index, calls});
            }
        }
    }
    return out;
}

} // namespace lt::graphics
