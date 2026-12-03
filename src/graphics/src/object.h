#pragma once

// Lo que tienen en común todos los objetos gráficos que el juego recibe de la consola.
//
// Cada objeto empieza por un puntero a su tabla de métodos, unos bits de gestión y una
// cuenta de referencias. El juego llama a los métodos por su posición en la tabla, así
// que la tabla entera existe siempre: los métodos que todavía no están escritos paran
// la ejecución diciendo qué objeto y qué posición se ha pedido, y desde dónde.
//
// La forma del objeto y el orden de las tablas se han comprobado contra la capa de
// referencia (cool_fox, GPL-3.0-or-later, `crates/victory-gpu/src/object.rs`).

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <intrin.h>
#include <windows.h>

namespace lt::graphics {

enum class Kind : unsigned {
    device,
    display_device,
    adapter,
    factory,
    output,
    heap,
    resource,
    fence,
    queue,
    allocator,
    list,
    descriptor_heap,
    root_signature,
    query_heap,
    command_signature,
    pipeline,
    texture_computer,
    count,
};

const char* kind_name(Kind kind);

struct Object {
    const void* const* table = nullptr;
    std::uint32_t bits = 0;
    std::atomic<std::uint32_t> references{0};
};
static_assert(sizeof(Object) == 16);

using This = Object*;

// Identificador de interfaz, con la forma que tiene en memoria.
struct Guid {
    std::uint32_t a;
    std::uint16_t b;
    std::uint16_t c;
    std::uint8_t d[8];
};
static_assert(sizeof(Guid) == 16);

bool same(const Guid* asked, const Guid& known);
template <std::size_t Count>
bool one_of(const Guid* asked, const Guid (&known)[Count])
{
    for (const Guid& guid : known) {
        if (same(asked, guid)) {
            return true;
        }
    }
    return false;
}
bool is_unknown(const Guid* asked); // la interfaz base, que todo objeto atiende

constexpr std::size_t max_slots = 160;
using Table = std::array<const void*, max_slots>;

// Aviso de método sin escribir. Devuelve lo que el método debe devolver si quien
// escucha decide seguir.
HRESULT report_missing(unsigned kind, unsigned slot, std::uint64_t caller) noexcept;
// Aviso de interfaz desconocida pedida a un objeto.
HRESULT report_interface(Kind kind, const Guid* asked, std::uint64_t caller) noexcept;
// Apunta una llamada a un método escrito, para el informe.
void tally(Kind kind, unsigned slot) noexcept;

template <unsigned KindIndex, unsigned Slot>
HRESULT WINAPI missing_slot() noexcept
{
    return report_missing(KindIndex, Slot, reinterpret_cast<std::uint64_t>(_ReturnAddress()));
}

template <unsigned KindIndex, std::size_t... Index>
Table missing_table_of(std::index_sequence<Index...>)
{
    return Table{reinterpret_cast<const void*>(&missing_slot<KindIndex, static_cast<unsigned>(Index)>)...};
}

// Una tabla en la que todas las posiciones paran diciendo cuál son.
template <Kind kind>
Table missing_table()
{
    return missing_table_of<static_cast<unsigned>(kind)>(std::make_index_sequence<max_slots>{});
}

// Un método que se acepta y se cuenta, sin hacer nada más ni devolver nada útil.
template <unsigned KindIndex, unsigned Slot>
HRESULT WINAPI heard_slot() noexcept
{
    tally(static_cast<Kind>(KindIndex), Slot);
    return S_OK;
}

template <Kind kind, unsigned Slot>
const void* heard()
{
    return reinterpret_cast<const void*>(&heard_slot<static_cast<unsigned>(kind), Slot>);
}

template <typename Function>
const void* slot(Function function)
{
    return reinterpret_cast<const void*>(function);
}

ULONG WINAPI add_reference(This self);
// Para objetos que no se destruyen: baja la cuenta y nada más.
ULONG WINAPI release_kept(This self);

// Rellena los métodos comunes: referencias, datos privados y nombre.
void fill_object_methods(Table& table);

// Entrega `found` como respuesta a una petición de interfaz, con una referencia más.
HRESULT hand_over(This found, This* out);

// Con qué interfaz se creó cada objeto: es la que atiende después, además de la base.
void remember_interface(This object, const Guid* asked);
void forget_object(This object);
bool created_as(This object, const Guid* asked);

// Petición de interfaz a un objeto creado por el dispositivo.
template <Kind kind>
HRESULT WINAPI query_created(This self, const Guid* asked, This* out)
{
    if (out == nullptr) {
        return E_POINTER;
    }
    if (is_unknown(asked) || created_as(self, asked)) {
        return hand_over(self, out);
    }
    *out = nullptr;
    return report_interface(kind, asked, reinterpret_cast<std::uint64_t>(_ReturnAddress()));
}

// El dispositivo que creó el objeto.
HRESULT WINAPI parent_device(This self, const Guid* asked, This* out);

// Cuentas generales del lado gráfico, para el informe.
struct Counters {
    std::atomic<std::uint64_t> lists_executed{0};
    std::atomic<std::uint64_t> frames_presented{0};
    std::atomic<std::uint64_t> page_mapping_calls{0};
    std::atomic<std::uint64_t> pages_mapped{0};
    std::atomic<std::uint64_t> pages_unmapped{0};
    std::atomic<std::uint64_t> page_mappings_failed{0};
    std::atomic<std::uint64_t> fence_waits_expired{0};
    std::atomic<std::uint64_t> card_writes_done{0};
    std::atomic<std::uint64_t> card_writes_skipped{0};
    std::atomic<std::uint64_t> card_writes_to_fences{0};
    std::atomic<std::uint64_t> objects_created[static_cast<unsigned>(Kind::count)] = {};
};
Counters& counters();

// Quien pone páginas en el rango de la tarjeta (lt::graphics::set_page_mapper); nulo si
// nadie.
using PageMapperRoutine = bool (*)(std::uint64_t to, std::uint64_t from, std::uint64_t bytes);
PageMapperRoutine page_mapper();

// Entrega al juego un objeto recién creado, del que pasa a ser dueño. `T` empieza por
// su `Object`.
template <typename T>
HRESULT hand_out(Kind kind, T* object, const Guid* asked, This* out)
{
    if (out == nullptr) {
        delete object; // solo se preguntaba si se podría crear
        return S_FALSE;
    }
    This self = reinterpret_cast<This>(object);
    self->references.store(1, std::memory_order_relaxed);
    remember_interface(self, asked);
    counters().objects_created[static_cast<unsigned>(kind)].fetch_add(1, std::memory_order_relaxed);
    *out = self;
    return S_OK;
}

// La última referencia destruye el objeto.
template <typename T>
ULONG WINAPI release_owned(This self)
{
    std::uint32_t current = self->references.load(std::memory_order_acquire);
    while (current != 0 &&
           !self->references.compare_exchange_weak(current, current - 1, std::memory_order_acq_rel)) {
    }
    if (current == 1) {
        forget_object(self);
        delete reinterpret_cast<T*>(self);
        return 0;
    }
    return current == 0 ? 0 : current - 1;
}

// Si el proceso puede escribir en todo el rango.
bool writable(std::uint64_t address, std::size_t size);

} // namespace lt::graphics
