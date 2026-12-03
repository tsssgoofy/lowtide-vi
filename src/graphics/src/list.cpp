// Listas de órdenes y sus reservas.
//
// La lista tiene la forma que lee el código del juego: detrás de la cabecera van el
// cursor de escritura y sus límites, y un bloque de estado que el juego usa para
// escribir órdenes por su cuenta. Con cursor y límites a cero no cabe nada, así que
// todas las órdenes llegan por la tabla, que es donde este dispositivo las escucha.
// Orden de la tabla y forma de los argumentos, de `crates/victory-gpu/src/list.rs` de
// la capa de referencia.
#include "list.h"

#include <cstring>
#include <mutex>
#include <vector>

#include <intrin.h>
#include <malloc.h>

#include "descriptor.h"
#include "device.h"
#include "fence.h"
#include "host/host.h"
#include "lt/graphics/capture.h"
#include "pipeline.h"
#include "resource.h"
#include "root.h"

namespace lt::graphics {

namespace {

struct Allocator {
    Object object;
    std::uint32_t kind = 0;
};

// Una escritura que la tarjeta haría al llegar a ese punto de la lista: un valor (4 u 8
// bytes, o la hora de la tarjeta o del sistema) o una copia entre dos direcciones.
struct CardWrite {
    enum class What : std::uint8_t { value, card_time, system_time, copy };
    What what = What::value;
    std::uint64_t address = 0;
    std::uint64_t value = 0; // el valor, o el origen de la copia
    std::uint64_t bytes = 0;
};

struct List {
    Object object;
    std::uint32_t kind = 0;
    std::uint32_t unused = 0;
    std::uint64_t put[5] = {}; // cursor y cuatro límites: todo a cero
    // Estado que el juego lee y escribe por su cuenta (cabeceras por raíz, copia de la
    // operación de dibujo actual...). Su tamaño real no se conoce: sobra sitio.
    std::uint8_t console_state[0xfc0] = {};
    // Lo nuestro, detrás de la forma de la consola.
    std::mutex mutex;
    std::vector<void*> uploads;
    // Las órdenes que la tarjeta sabe ejecutar, en nuestro formato, hasta el reinicio.
    host::Recording recording;
    // Escrituras de la tarjeta, que se hacen al enviar la lista y no al grabarla.
    std::vector<CardWrite> writes;

    ~List()
    {
        for (void* block : uploads) {
            _aligned_free(block);
        }
    }
};
static_assert(offsetof(List, put) == 0x18);
static_assert(offsetof(List, console_state) == 0x40);

List& list_of(This self)
{
    return *reinterpret_cast<List*>(self);
}

void free_uploads(List& list)
{
    const std::lock_guard<std::mutex> lock(list.mutex);
    for (void* block : list.uploads) {
        _aligned_free(block);
    }
    list.uploads.clear();
    list.recording.clear();
    list.writes.clear();
}

std::uint32_t WINAPI list_type(This self)
{
    return list_of(self).kind;
}

HRESULT WINAPI reset(This self, This, This)
{
    tally(Kind::list, 10);
    free_uploads(list_of(self));
    return S_OK;
}

HRESULT WINAPI reset_x(This self, This, This, std::uint32_t)
{
    tally(Kind::list, 137);
    free_uploads(list_of(self));
    return S_OK;
}

std::uint64_t card_clock()
{
    LARGE_INTEGER frequency;
    LARGE_INTEGER now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    const std::uint64_t ticks = static_cast<std::uint64_t>(now.QuadPart);
    const std::uint64_t per_second = static_cast<std::uint64_t>(frequency.QuadPart);
    return ticks / per_second * 100'000'000ull + ticks % per_second * 100'000'000ull / per_second;
}

// Lo que la tarjeta escribiría al llegar a ese punto de la lista se apunta en la lista y
// se hace al enviarla, no al grabarla. El juego graba la escritura de una marca («esta
// tanda ha terminado»), pone la marca a «pendiente» al enviar y espera a verla escrita:
// hecha al grabar, se perdía al ponerla a «pendiente», y el juego esperaba a agotar su
// plazo. Lo mismo con una lista que se envía más de una vez.
void note_write(This self, const CardWrite& write)
{
    if (self == nullptr || write.address == 0) {
        return;
    }
    // Si la memoria se puede escribir se mira aquí, en el hilo del juego que graba (muchos
    // a la vez), y no al enviar: preguntarlo al sistema espera a que otros hilos terminen
    // de poner y quitar páginas, y en el hilo que envía eso frenaba todo lo enviado.
    const std::size_t bytes = static_cast<std::size_t>(write.bytes);
    if (!writable(write.address, bytes) ||
        (write.what == CardWrite::What::copy && !writable(write.value, bytes))) {
        counters().card_writes_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    List& list = list_of(self);
    const std::lock_guard<std::mutex> lock(list.mutex);
    list.writes.push_back(write);
}

// La escritura al enviar, por si la memoria se soltó entre grabar y enviar.
bool move_guarded(void* to, const void* from, std::size_t size)
{
    __try {
        std::memmove(to, from, size);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

void do_write(const CardWrite& write)
{
    std::uint64_t value = write.value;
    const void* from = &value;
    switch (write.what) {
    case CardWrite::What::card_time:
        value = card_clock();
        break;
    case CardWrite::What::system_time: {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        value = static_cast<std::uint64_t>(now.QuadPart);
        break;
    }
    case CardWrite::What::copy:
        from = reinterpret_cast<const void*>(write.value);
        break;
    case CardWrite::What::value:
        break;
    }
    const std::size_t bytes = static_cast<std::size_t>(write.bytes);
    if (!move_guarded(reinterpret_cast<void*>(write.address), from, bytes)) {
        counters().card_writes_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    counters().card_writes_done.fetch_add(1, std::memory_order_relaxed);
    if (bytes <= 8 && fence_written(write.address)) {
        counters().card_writes_to_fences.fetch_add(1, std::memory_order_relaxed);
    }
}

void WINAPI write32(This self, std::uint64_t address, std::uint32_t value, std::uint32_t, std::uint32_t)
{
    tally(Kind::list, 69);
    note_write(self, CardWrite{CardWrite::What::value, address, value, 4});
}

void WINAPI write64(This self, std::uint64_t address, std::uint64_t value, std::uint32_t, std::uint32_t flags)
{
    tally(Kind::list, 70);
    enum : std::uint32_t { card_timestamp = 1, system_timestamp = 2 };
    CardWrite::What what = CardWrite::What::value;
    if (flags == card_timestamp) {
        what = CardWrite::What::card_time;
    } else if (flags == system_timestamp) {
        what = CardWrite::What::system_time;
    }
    note_write(self, CardWrite{what, address, value, 8});
}

// Copia entre dos direcciones que haría la tarjeta.
void WINAPI copy_memory(This self, std::uint64_t destination, std::uint64_t source, std::uint64_t length, std::uint32_t)
{
    tally(Kind::list, 60);
    if (destination == 0 || source == 0 || length == 0) {
        return;
    }
    note_write(self, CardWrite{CardWrite::What::copy, destination, source, length});
}

// Memoria de la lista hasta que se reinicie: el procesador la escribe y la tarjeta la
// leería en la misma dirección.
void* WINAPI allocate_upload(This self, std::uint64_t size, std::uint64_t alignment)
{
    tally(Kind::list, 148);
    const std::size_t align = alignment < 16 ? 16 : static_cast<std::size_t>(alignment);
    if (self == nullptr || (align & (align - 1)) != 0 || size == 0) {
        return nullptr;
    }
    void* block = _aligned_malloc(static_cast<std::size_t>(size), align);
    if (block == nullptr) {
        return nullptr;
    }
    std::memset(block, 0, static_cast<std::size_t>(size));
    List& list = list_of(self);
    const std::lock_guard<std::mutex> lock(list.mutex);
    list.uploads.push_back(block);
    return block;
}

// Borrar un destino de color: (vista, color, cuántos rectángulos, rectángulos). Se
// apunta para la tarjeta si la hay; con rectángulos se borra entero igualmente.
void WINAPI clear_colour(This self, std::uint64_t handle, const float* colour, std::uint32_t, const void*)
{
    tally(Kind::list, 52);
    if (!host::active() || colour == nullptr) {
        return;
    }
    host::Op op;
    op.kind = host::OpKind::clear_colour;
    host::TargetRef target;
    if (!target_ref(handle, false, target)) {
        return;
    }
    op.resource = target.resource;
    op.view_format = target.view_format;
    std::memcpy(op.colour, colour, sizeof(op.colour));
    list_record(self, op, &target, sizeof(target));
}

// Borrar un destino de profundidad: (vista, qué, profundidad, plantilla, rectángulos).
void WINAPI clear_depth(This self, std::uint64_t handle, std::uint32_t flags, float depth, std::uint8_t stencil,
    std::uint32_t, const void*)
{
    tally(Kind::list, 51);
    if (!host::active()) {
        return;
    }
    host::Op op;
    op.kind = host::OpKind::clear_depth;
    host::TargetRef target;
    if (!target_ref(handle, true, target)) {
        return;
    }
    op.resource = target.resource;
    op.view_format = target.view_format;
    op.a = flags;
    op.b = stencil;
    op.colour[0] = depth;
    list_record(self, op, &target, sizeof(target));
}

// Los montones de descriptores con los que trabajan las órdenes siguientes.
void WINAPI set_heaps(This self, std::uint32_t count, const This* heaps)
{
    tally(Kind::list, 32);
    if (!host::active() || heaps == nullptr) {
        return;
    }
    host::HeapSpan spans[4];
    std::uint32_t found = 0;
    for (std::uint32_t index = 0; index < count && found < 4; ++index) {
        found += heap_span(heaps[index], spans[found]) ? 1 : 0;
    }
    host::Op op;
    op.kind = host::OpKind::heaps;
    list_record(self, op, spans, found * sizeof(host::HeapSpan));
}

void WINAPI draw(This self, std::uint32_t vertices, std::uint32_t instances, std::uint32_t first, std::uint32_t first_instance)
{
    tally(Kind::list, 12);
    if (host::active()) {
        const std::uint32_t arguments[4] = {vertices, instances, first, first_instance};
        host::Op op;
        op.kind = host::OpKind::draw;
        list_record(self, op, arguments, sizeof(arguments));
    }
}

void WINAPI draw_indexed(This self, std::uint32_t indices, std::uint32_t instances, std::uint32_t first,
    std::int32_t base_vertex, std::uint32_t first_instance)
{
    tally(Kind::list, 13);
    if (host::active()) {
        const std::uint32_t arguments[5] = {indices, instances, first, static_cast<std::uint32_t>(base_vertex), first_instance};
        host::Op op;
        op.kind = host::OpKind::draw_indexed;
        list_record(self, op, arguments, sizeof(arguments));
    }
}

void WINAPI dispatch(This self, std::uint32_t x, std::uint32_t y, std::uint32_t z)
{
    tally(Kind::list, 14);
    if (host::active()) {
        const std::uint32_t arguments[3] = {x, y, z};
        host::Op op;
        op.kind = host::OpKind::dispatch;
        list_record(self, op, arguments, sizeof(arguments));
    }
}

// El cálculo de la consola: (x, y, z, indicadores). De los indicadores, uno dice que
// las cuentas son de hilos y no de grupos; lo usa el constructor de estructuras de
// trazado de rayos, que aquí todavía no se atiende: se graba como un cálculo corriente.
void WINAPI dispatch_x(This self, std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint32_t)
{
    tally(Kind::list, 78);
    if (host::active()) {
        const std::uint32_t arguments[3] = {x, y, z};
        host::Op op;
        op.kind = host::OpKind::dispatch;
        list_record(self, op, arguments, sizeof(arguments));
    }
}

// Dibujo de mallas: grupos en x (los programas del juego solo cuentan en x).
void WINAPI dispatch_mesh(This self, std::uint32_t x, std::uint32_t, std::uint32_t)
{
    tally(Kind::list, 127);
    if (host::active()) {
        host::Op op;
        op.kind = host::OpKind::draw_mesh;
        list_record(self, op, &x, sizeof(x));
    }
}

// El de la consola: (grupos, indicadores, argumentos en memoria, carga). Con los grupos
// en memoria no se hace todavía.
void WINAPI dispatch_mesh_x(This self, std::uint32_t x, std::uint64_t, const void* indirect, const void*)
{
    tally(Kind::list, 98);
    if (host::active() && indirect == nullptr) {
        host::Op op;
        op.kind = host::OpKind::draw_mesh;
        list_record(self, op, &x, sizeof(x));
    }
}

// Órdenes cuyos argumentos están en memoria del juego: (firma, cuántas como mucho,
// búfer de argumentos, posición, búfer de la cuenta, posición). Las firmas del juego
// llevan un solo argumento y nunca dan búfer de cuenta. La tarjeta lee los argumentos
// donde están.
void WINAPI execute_indirect(This self, This signature, std::uint32_t max, This arguments, std::uint64_t offset, This count,
    std::uint64_t)
{
    tally(Kind::list, 59);
    std::uint32_t kind = 0;
    std::uint32_t stride = 0;
    std::uint8_t* data = nullptr;
    std::uint64_t size = 0;
    if (!host::active() || count != nullptr || !command_signature_of(signature, kind, stride) ||
        !resource_bytes(arguments, data, size) || offset >= size) {
        return;
    }
    host::Op op;
    op.kind = host::OpKind::indirect;
    op.a = kind;
    op.b = reinterpret_cast<std::uint64_t>(data) + offset;
    op.c = stride;
    list_record(self, op, &max, sizeof(max));
}

// Copia entre búferes: (destino, posición, origen, posición, bytes). En memoria del
// juego, la hace la tarjeta en su sitio y en su orden.
void WINAPI copy_buffer_region(This self, This destination, std::uint64_t destination_offset, This source,
    std::uint64_t source_offset, std::uint64_t bytes)
{
    tally(Kind::list, 15);
    std::uint8_t* to = nullptr;
    std::uint8_t* from = nullptr;
    std::uint64_t to_size = 0;
    std::uint64_t from_size = 0;
    if (!host::active() || bytes == 0 || !resource_bytes(destination, to, to_size) || !resource_bytes(source, from, from_size) ||
        destination_offset + bytes > to_size || source_offset + bytes > from_size) {
        return;
    }
    host::Op op;
    op.kind = host::OpKind::copy_buffer;
    op.b = reinterpret_cast<std::uint64_t>(to) + destination_offset;
    op.c = reinterpret_cast<std::uint64_t>(from) + source_offset;
    list_record(self, op, &bytes, sizeof(bytes));
}

// Copia de un recurso entero en otro: (destino, origen[, indicadores]).
void WINAPI copy_resource(This self, This destination, This source)
{
    tally(Kind::list, 17);
    if (host::active() && destination != nullptr && source != nullptr && destination != source) {
        host::Op op;
        op.kind = host::OpKind::copy_texture;
        op.resource = destination;
        op.b = reinterpret_cast<std::uint64_t>(source);
        list_record(self, op);
    }
}

void WINAPI copy_resource_x(This self, This destination, This source, std::uint32_t)
{
    tally(Kind::list, 84);
    if (host::active() && destination != nullptr && source != nullptr && destination != source) {
        host::Op op;
        op.kind = host::OpKind::copy_texture;
        op.resource = destination;
        op.b = reinterpret_cast<std::uint64_t>(source);
        list_record(self, op);
    }
}

// Resultados de consultas: (montón, clase, primera, cuántas, búfer, posición). No hay
// consultas de verdad todavía: las de visibilidad dicen que todo se ve (así el juego no
// descarta nada por ellas) y las de tiempo dan el reloj de la tarjeta.
void WINAPI resolve_queries(This, This, std::uint32_t kind, std::uint32_t, std::uint32_t count, This buffer,
    std::uint64_t offset)
{
    tally(Kind::list, 30);
    std::uint8_t* data = nullptr;
    std::uint64_t size = 0;
    if (!resource_bytes(buffer, data, size)) {
        return;
    }
    enum : std::uint32_t { occlusion, binary_occlusion, timestamp, statistics };
    const std::uint64_t each = kind == statistics ? 88 : kind <= timestamp ? 8 : 16;
    if (offset > size || std::uint64_t{count} * each > size - offset) {
        return;
    }
    for (std::uint64_t index = 0; index < count; ++index) {
        const std::uint64_t at = reinterpret_cast<std::uint64_t>(data) + offset + index * each;
        const std::uint64_t first = kind == occlusion ? 1u << 20 : kind == binary_occlusion ? 1 : kind == timestamp ? card_clock() : 0;
        card_write(at, first, 8);
        for (std::uint64_t piece = 8; piece < each; piece += 8) {
            card_write(at + piece, 0, 8);
        }
    }
}

// Poner una operación de dibujo. Se apunta como el resto de métodos de estado y, si hay
// tarjeta, se graba para que la operación exista allí cuando la lista se envíe.
void WINAPI set_pipeline(This self, This pipeline)
{
    tally(Kind::list, 25);
    capture::record(25, reinterpret_cast<std::uint64_t>(_ReturnAddress()), {reinterpret_cast<std::uint64_t>(pipeline)});
    if (!host::active()) {
        return;
    }
    host::Op op;
    op.kind = host::OpKind::set_pipeline;
    op.pipeline = pipeline_description(pipeline);
    if (op.pipeline == nullptr) {
        return;
    }
    list_record(self, op);
}

// Las listas nuevas tienen dos métodos más detrás de los borrados: todo lo que va de la
// posición 59 en adelante está dos más allá.
unsigned placed(unsigned position, bool newer)
{
    return newer && position >= 59 ? position + 2 : position;
}

template <unsigned... Position>
void fill_heard(Table& made, bool newer)
{
    ((made[placed(Position, newer)] = heard<Kind::list, Position>()), ...);
}

Table build_list_table(bool newer)
{
    Table made = missing_table<Kind::list>();
    fill_object_methods(made);
    made[0] = slot(&query_created<Kind::list>);
    made[2] = slot(&release_owned<List>);
    made[7] = slot(&parent_device);
    made[8] = slot(&list_type);
    made[10] = slot(&reset);
    // Órdenes que se escuchan y se cuentan: cierre, dibujos, copias, estado, enlaces,
    // destinos, borrados, consultas, esperas y avisos.
    fill_heard<9, 12, 13, 14, 15, 16, 17, 19, 20, 21, 22, 23, 24, 25, 26, 28, 29, 30, 32, 33, 34, 35, 36, 37, 38, 39, 40,
        41, 42, 43, 44, 45, 46, 47, 48, 50, 51, 52, 59, 68, 71, 72, 73, 78, 83, 84, 98, 99, 124, 127, 129, 130>(made,
        newer);
    made[12] = slot(&draw);
    made[13] = slot(&draw_indexed);
    made[14] = slot(&dispatch);
    made[15] = slot(&copy_buffer_region);
    made[17] = slot(&copy_resource);
    made[30] = slot(&resolve_queries);
    made[placed(59, newer)] = slot(&execute_indirect);
    made[placed(78, newer)] = slot(&dispatch_x);
    made[placed(84, newer)] = slot(&copy_resource_x);
    made[placed(98, newer)] = slot(&dispatch_mesh_x);
    made[placed(127, newer)] = slot(&dispatch_mesh);
    made[32] = slot(&set_heaps);
    made[51] = slot(&clear_depth);
    made[52] = slot(&clear_colour);
    made[placed(60, newer)] = slot(&copy_memory);
    made[placed(69, newer)] = slot(&write32);
    made[placed(70, newer)] = slot(&write64);
    made[placed(137, newer)] = slot(&reset_x);
    if (newer) {
        made[142] = heard<Kind::list, 142>(); // valor de 64 bits que el juego da al volcar estado
        made[146] = heard<Kind::list, 146>(); // barreras por grupos
        made[148] = slot(&allocate_upload);
    }
    fill_state_methods(made, newer); // los de estado, con sus argumentos (list_state.cpp)
    made[25] = slot(&set_pipeline);
    return made;
}

const Table& allocator_table()
{
    static const Table built = [] {
        Table made = missing_table<Kind::allocator>();
        fill_object_methods(made);
        made[0] = slot(&query_created<Kind::allocator>);
        made[2] = slot(&release_owned<Allocator>);
        made[7] = slot(&parent_device);
        made[8] = heard<Kind::allocator, 8>(); // reinicio: no hay nada grabado que soltar
        made[9] = heard<Kind::allocator, 9>(); // aviso de reparto de memoria
        return made;
    }();
    return built;
}

const Table& list_table(bool newer)
{
    static const Table older_table = build_list_table(false);
    static const Table newer_table = build_list_table(true);
    return newer ? newer_table : older_table;
}

HRESULT new_list(std::uint32_t kind, This allocator, const Guid* asked, This* out)
{
    if (allocator == nullptr) {
        return E_INVALIDARG;
    }
    List* list = new List;
    list->object.table = list_table(newer_layouts()).data();
    list->kind = kind;
    return hand_out(Kind::list, list, asked, out);
}

// La descripción de lista de la consola.
struct ListDescription {
    std::uint32_t kind;
    std::uint32_t flags;
    std::uint32_t nodes;
    std::uint32_t barrier_batch;
};

} // namespace

bool list_known(This list)
{
    if (list == nullptr) {
        return false;
    }
    const void* const table = reinterpret_cast<const Object*>(list)->table;
    return table == list_table(false).data() || table == list_table(true).data();
}

void list_record(This self, const host::Op& op, const void* payload, std::size_t bytes)
{
    List& list = list_of(self);
    const std::lock_guard<std::mutex> lock(list.mutex);
    list.recording.add(op, payload, bytes);
}

void list_submit(This list)
{
    if (list == nullptr) {
        return;
    }
    List& submitted = list_of(list);
    const std::lock_guard<std::mutex> lock(submitted.mutex);
    if (host::active()) {
        host::replay(submitted.recording);
    }
    // shortcut: las escrituras van todas detrás de lo reproducido, no intercaladas entre
    // las órdenes, y sin esperar a que la tarjeta lo termine (como antes, que se hacían
    // aún antes). Una señal pedida a la cola sí espera a la tarjeta.
    for (const CardWrite& write : submitted.writes) {
        do_write(write);
    }
}

HRESULT WINAPI allocator_create(This, std::uint32_t kind, const Guid* asked, This* out)
{
    tally(Kind::device, 9);
    Allocator* allocator = new Allocator;
    allocator->object.table = allocator_table().data();
    allocator->kind = kind;
    return hand_out(Kind::allocator, allocator, asked, out);
}

// Las listas nacen abiertas.
HRESULT WINAPI list_create(This, std::uint32_t, std::uint32_t kind, This allocator, This, const Guid* asked,
    This* out)
{
    tally(Kind::device, 12);
    return new_list(kind, allocator, asked, out);
}

HRESULT WINAPI list_create_x(This, const void* description, This allocator, This, const Guid* asked, This* out)
{
    tally(Kind::device, 73);
    if (description == nullptr) {
        return E_INVALIDARG;
    }
    return new_list(static_cast<const ListDescription*>(description)->kind, allocator, asked, out);
}

} // namespace lt::graphics
