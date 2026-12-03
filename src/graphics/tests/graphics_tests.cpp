// Pruebas del dispositivo gráfico: se usa como lo usa el juego, llamando a los métodos
// por su posición en la tabla de cada objeto.
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>

#include "check.h"
#include "lt/graphics/graphics.h"

using namespace lt::graphics;

namespace {

struct Guid {
    std::uint32_t a;
    std::uint16_t b;
    std::uint16_t c;
    std::uint8_t d[8];
};

// Interfaz de dispositivo de nivel más nuevo, la que usa un juego reciente.
constexpr Guid newest_device{0x5405c344, 0xd457, 0x444e, {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}}; // lt-guard: allow identificador público de interfaz
// Una interfaz cualquiera para los objetos creados: se atiende la que se pidió al crear.
constexpr Guid any_interface{0x11111111, 0x2222, 0x3333, {1, 2, 3, 4, 5, 6, 7, 8}};
constexpr Guid other_interface{0x99999999, 0x2222, 0x3333, {1, 2, 3, 4, 5, 6, 7, 8}};

template <typename Function>
Function method(void* object, unsigned position)
{
    void** table = *static_cast<void***>(object);
    return reinterpret_cast<Function>(table[position]);
}

std::vector<Stop> g_stops;

void on_stop(const Stop& stop, void*)
{
    g_stops.push_back(stop);
}

void* create_device()
{
    using Create = HRESULT(WINAPI*)(const void*, const std::uint32_t*, const Guid*, void**);
    Create create = nullptr;
    for (const lt::loader::OwnExport& own : graphics_exports()) {
        if (own.symbol == "D3D12XboxCreateDevice") {
            create = reinterpret_cast<Create>(own.function);
        }
    }
    LT_CHECK(create != nullptr);
    const std::uint32_t parameters[4] = {0x00020004, 0, 0, 0};
    void* device = nullptr;
    LT_CHECK_EQ(create(nullptr, parameters, &newest_device, &device), S_OK);
    LT_CHECK(device != nullptr);
    // Una interfaz que no es de dispositivo se rechaza y se avisa.
    void* none = &device;
    const std::size_t before = g_stops.size();
    LT_CHECK_EQ(create(nullptr, parameters, &other_interface, &none), E_NOINTERFACE);
    LT_CHECK(none == nullptr);
    LT_CHECK_EQ(g_stops.size(), before + 1);
    LT_CHECK(g_stops.back().interface_asked);
    return device;
}

void test_device(void* device)
{
    // El juego mira el byte 0x18 del dispositivo antes de escribir órdenes por su cuenta.
    LT_CHECK(static_cast<std::uint8_t*>(device)[0x18] != 0);
    LT_CHECK_EQ(method<std::uint32_t(WINAPI*)(void*)>(device, 7)(device), 1u);

    // Un método sin escribir avisa de cuál es y contesta que no.
    const std::size_t before = g_stops.size();
    LT_CHECK_EQ(method<HRESULT(WINAPI*)(void*)>(device, 150)(device), E_NOTIMPL);
    LT_CHECK_EQ(g_stops.size(), before + 1);
    LT_CHECK_EQ(g_stops.back().slot, 150u);
    LT_CHECK_EQ(std::string(g_stops.back().object), std::string("dispositivo"));
    LT_CHECK(!g_stops.back().interface_asked);

    // Niveles de características: el más alto de los pedidos que se admite.
    const std::uint32_t levels[] = {0xb000, 0xc000, 0xc100, 0xd000};
    struct {
        std::uint32_t count;
        const std::uint32_t* requested;
        std::uint32_t highest;
    } query{4, levels, 0};
    using Check = HRESULT(WINAPI*)(void*, std::uint32_t, void*, std::uint32_t);
    LT_CHECK_EQ(method<Check>(device, 13)(device, 2, &query, sizeof(query)), S_OK);
    LT_CHECK_EQ(query.highest, 0xc100u);
    LT_CHECK_EQ(method<Check>(device, 13)(device, 2, &query, 4), E_INVALIDARG);

    // Tamaño de descriptor por tipo de montón.
    using Increment = std::uint32_t(WINAPI*)(void*, std::uint32_t);
    LT_CHECK_EQ(method<Increment>(device, 15)(device, 0), 32u);
    LT_CHECK_EQ(method<Increment>(device, 15)(device, 1), 16u);
    LT_CHECK_EQ(method<Increment>(device, 15)(device, 2), 128u);
}

void test_fence_and_queue(void* device)
{
    using CreateFence = HRESULT(WINAPI*)(void*, std::uint64_t, std::uint32_t, const Guid*, void**);
    void* fence = nullptr;
    LT_CHECK_EQ(method<CreateFence>(device, 36)(device, 5, 0, &any_interface, &fence), S_OK);
    using Value = std::uint64_t(WINAPI*)(void*);
    LT_CHECK_EQ(method<Value>(fence, 8)(fence), 5u);
    // El valor vive en la dirección que da la propia señal.
    const std::uint64_t* live = reinterpret_cast<const std::uint64_t*>(method<Value>(fence, 12)(fence));
    LT_CHECK_EQ(*live, 5u);

    // Solo atiende la interfaz con que se creó, y la base.
    using Query = HRESULT(WINAPI*)(void*, const Guid*, void**);
    void* same = nullptr;
    LT_CHECK_EQ(method<Query>(fence, 0)(fence, &any_interface, &same), S_OK);
    LT_CHECK(same == fence);
    const std::size_t before = g_stops.size();
    LT_CHECK_EQ(method<Query>(fence, 0)(fence, &other_interface, &same), E_NOINTERFACE);
    LT_CHECK_EQ(g_stops.size(), before + 1);

    // Una cola: pedirle una señal la deja puesta al momento, y avisa al evento que esperaba.
    struct {
        std::uint32_t kind, flags, engine, queue;
    } description{2, 0, 0, 0};
    using CreateQueue = HRESULT(WINAPI*)(void*, const void*, const Guid*, void**);
    void* queue = nullptr;
    LT_CHECK_EQ(method<CreateQueue>(device, 48)(device, &description, &any_interface, &queue), S_OK);
    LT_CHECK_EQ(*reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(queue) + 0x10), 2u);
    const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    using OnCompletion = HRESULT(WINAPI*)(void*, std::uint64_t, HANDLE);
    LT_CHECK_EQ(method<OnCompletion>(fence, 9)(fence, 9, event), S_OK);
    LT_CHECK_EQ(WaitForSingleObject(event, 0), static_cast<DWORD>(WAIT_TIMEOUT));
    // El dispositivo se pidió por su nivel más nuevo: la señal de la cola está dos más allá.
    using Signal = HRESULT(WINAPI*)(void*, void*, std::uint64_t);
    LT_CHECK_EQ(method<Signal>(queue, 16)(queue, fence, 9), S_OK);
    LT_CHECK_EQ(*live, 9u);
    LT_CHECK_EQ(WaitForSingleObject(event, 0), static_cast<DWORD>(WAIT_OBJECT_0));
    CloseHandle(event);

    using Release = ULONG(WINAPI*)(void*);
    LT_CHECK_EQ(method<Release>(queue, 2)(queue), 0u);
    LT_CHECK_EQ(method<Release>(fence, 2)(fence), 1u); // queda la referencia de la petición de interfaz
    LT_CHECK_EQ(method<Release>(fence, 2)(fence), 0u);
}

void test_list(void* device)
{
    using CreateAllocator = HRESULT(WINAPI*)(void*, std::uint32_t, const Guid*, void**);
    void* allocator = nullptr;
    LT_CHECK_EQ(method<CreateAllocator>(device, 9)(device, 0, &any_interface, &allocator), S_OK);
    struct {
        std::uint32_t kind, flags, nodes, barrier_batch;
    } description{2, 0, 1, 0};
    using CreateList = HRESULT(WINAPI*)(void*, const void*, void*, void*, const Guid*, void**);
    void* list = nullptr;
    LT_CHECK_EQ(method<CreateList>(device, 73)(device, &description, allocator, nullptr, &any_interface, &list), S_OK);
    LT_CHECK_EQ(method<CreateList>(device, 73)(device, &description, nullptr, nullptr, &any_interface, &list),
        E_INVALIDARG);
    // El cursor y sus límites a cero: al juego no le cabe nada y llama siempre a la tabla.
    const std::uint64_t* put = reinterpret_cast<const std::uint64_t*>(static_cast<std::uint8_t*>(list) + 0x18);
    for (int index = 0; index < 5; ++index) {
        LT_CHECK_EQ(put[index], 0u);
    }
    LT_CHECK_EQ(method<std::uint32_t(WINAPI*)(void*)>(list, 8)(list), 2u);
    // Una orden escuchada (dibujar) se cuenta.
    method<HRESULT(WINAPI*)(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t)>(list, 12)(list, 3, 1, 0,
        0);
    bool counted = false;
    for (const MethodCalls& calls : method_calls()) {
        counted = counted || (std::string(calls.object) == "lista de órdenes" && calls.slot == 12 && calls.calls == 1);
    }
    LT_CHECK(counted);
    // Lo que escribiría la tarjeta se escribe al enviar la lista, no al grabarla, y cada
    // vez que se envía; en memoria que no está, no.
    std::uint64_t target = 0;
    using Write64 = void(WINAPI*)(void*, std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t);
    method<Write64>(list, 72)(list, reinterpret_cast<std::uint64_t>(&target), 77, 0, 0);
    method<Write64>(list, 72)(list, 0x10000, 1, 0, 0);
    LT_CHECK_EQ(target, 0u);
    struct {
        std::uint32_t kind, flags, engine, queue;
    } queue_description{2, 0, 0, 0};
    using CreateQueue = HRESULT(WINAPI*)(void*, const void*, const Guid*, void**);
    void* queue = nullptr;
    LT_CHECK_EQ(method<CreateQueue>(device, 48)(device, &queue_description, &any_interface, &queue), S_OK);
    using Execute = void(WINAPI*)(void*, std::uint32_t, void* const*);
    method<Execute>(queue, 10)(queue, 1, &list);
    LT_CHECK_EQ(target, 77u);
    target = 0; // el juego pone la marca a «pendiente» y vuelve a enviar la misma lista
    method<Execute>(queue, 10)(queue, 1, &list);
    LT_CHECK_EQ(target, 77u);
    // Una escritura en el valor de una señal avisa a quien espera con un evento.
    using CreateFence = HRESULT(WINAPI*)(void*, std::uint64_t, std::uint32_t, const Guid*, void**);
    void* fence = nullptr;
    LT_CHECK_EQ(method<CreateFence>(device, 36)(device, 0, 0, &any_interface, &fence), S_OK);
    const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    LT_CHECK_EQ(method<HRESULT(WINAPI*)(void*, std::uint64_t, HANDLE)>(fence, 9)(fence, 5, event), S_OK);
    const std::uint64_t fence_address = method<std::uint64_t(WINAPI*)(void*)>(fence, 12)(fence);
    method<Write64>(list, 72)(list, fence_address, 5, 0, 0);
    LT_CHECK_EQ(WaitForSingleObject(event, 0), static_cast<DWORD>(WAIT_TIMEOUT));
    method<Execute>(queue, 10)(queue, 1, &list);
    LT_CHECK_EQ(WaitForSingleObject(event, 0), static_cast<DWORD>(WAIT_OBJECT_0));
    CloseHandle(event);
    LT_CHECK_EQ(method<ULONG(WINAPI*)(void*)>(fence, 2)(fence), 0u);
    LT_CHECK_EQ(method<ULONG(WINAPI*)(void*)>(queue, 2)(queue), 0u);
    // Memoria de la lista para subir datos, alineada como se pide.
    using Upload = void*(WINAPI*)(void*, std::uint64_t, std::uint64_t);
    void* block = method<Upload>(list, 148)(list, 100, 256);
    LT_CHECK(block != nullptr && reinterpret_cast<std::uintptr_t>(block) % 256 == 0);
    using Release = ULONG(WINAPI*)(void*);
    LT_CHECK_EQ(method<Release>(list, 2)(list), 0u);
    LT_CHECK_EQ(method<Release>(allocator, 2)(allocator), 0u);
}

void test_descriptors_and_resources(void* device)
{
    // Un montón de vistas con memoria propia, y una vista de constantes apuntada en él.
    struct {
        std::uint32_t kind, count, flags, nodes;
        std::uint64_t address, size;
    } description{0, 8, 1, 1, 0, 0};
    using CreateHeap = HRESULT(WINAPI*)(void*, const void*, const Guid*, void**);
    void* heap = nullptr;
    LT_CHECK_EQ(method<CreateHeap>(device, 14)(device, &description, &any_interface, &heap), S_OK);
    const std::uint64_t start = method<std::uint64_t(WINAPI*)(void*)>(heap, 9)(heap);
    LT_CHECK(start != 0);
    LT_CHECK_EQ(method<std::uint64_t(WINAPI*)(void*)>(heap, 10)(heap), start);
    const std::uint32_t constants[4] = {0x1000, 0, 256, 0};
    method<void(WINAPI*)(void*, const std::uint32_t*, std::uint64_t)>(device, 17)(device, constants, start + 32);
    std::uint8_t first[32];
    std::uint8_t second[32];
    std::memcpy(first, reinterpret_cast<const void*>(start), 32);
    std::memcpy(second, reinterpret_cast<const void*>(start + 32), 32);
    const std::uint8_t zero[32] = {};
    LT_CHECK(std::memcmp(first, zero, 32) == 0);
    LT_CHECK(std::memcmp(second, zero, 32) != 0);
    // Copiar descriptores como bytes, que es lo que hace el juego al componer tablas.
    method<void(WINAPI*)(void*, std::uint32_t, std::uint64_t, std::uint64_t, std::uint32_t)>(device, 24)(device, 1,
        start + 96, start + 32, 0);
    LT_CHECK(std::memcmp(reinterpret_cast<const void*>(start + 96), second, 32) == 0);
    // Un montón sobre memoria del juego empieza donde el juego dice.
    static std::uint8_t own[4 * 32];
    description = {0, 4, 1, 1, reinterpret_cast<std::uint64_t>(own), sizeof(own)};
    void* placed = nullptr;
    LT_CHECK_EQ(method<CreateHeap>(device, 14)(device, &description, &any_interface, &placed), S_OK);
    LT_CHECK_EQ(method<std::uint64_t(WINAPI*)(void*)>(placed, 9)(placed), reinterpret_cast<std::uint64_t>(own));

    // Tamaños: un búfer ocupa su ancho en trozos de 64 KiB; un destino de dibujo de un
    // nivel se redondea a los bloques de la consola (128 x 128 píxeles a 4 bytes).
    struct ResourceDescription {
        std::uint32_t dimension;
        std::uint64_t alignment;
        std::uint64_t width;
        std::uint32_t height;
        std::uint16_t depth_or_array_size;
        std::uint16_t mip_levels;
        std::uint32_t format;
        std::uint32_t sample_count;
        std::uint32_t sample_quality;
        std::uint32_t layout;
        std::uint32_t flags;
    };
    struct {
        std::uint64_t size, alignment;
    } info{};
    using Info = void*(WINAPI*)(void*, void*, std::uint32_t, std::uint32_t, const ResourceDescription*);
    const ResourceDescription buffer{1, 0, 100000, 1, 1, 1, 0, 1, 0, 1, 0};
    method<Info>(device, 25)(&info, device, 1, 1, &buffer);
    LT_CHECK_EQ(info.size, 131072u);
    const ResourceDescription target{3, 0, 1920, 1080, 1, 1, 28, 1, 0, 0, 1};
    method<Info>(device, 25)(&info, device, 1, 1, &target);
    LT_CHECK_EQ(info.size, 1920u * 1152u * 4u);
    LT_CHECK_EQ(info.alignment, 65536u);

    // Un recurso sobre memoria del juego da esa dirección; uno con memoria del
    // dispositivo da memoria que se puede escribir.
    using At = HRESULT(WINAPI*)(void*, std::uint64_t, const ResourceDescription*, std::uint32_t, const void*,
        const Guid*, void**);
    void* resource = nullptr;
    LT_CHECK_EQ(method<At>(device, 133)(device, 0x123450000, &buffer, 0, nullptr, &any_interface, &resource), S_OK);
    LT_CHECK_EQ(method<std::uint64_t(WINAPI*)(void*)>(resource, 11)(resource), 0x123450000u);
    const std::uint32_t heap_properties[5] = {2, 0, 0, 1, 1};
    using Committed = HRESULT(WINAPI*)(void*, const void*, std::uint32_t, const ResourceDescription*, std::uint32_t,
        const void*, const Guid*, void**);
    void* committed = nullptr;
    LT_CHECK_EQ(method<Committed>(device, 27)(device, heap_properties, 0, &buffer, 0, nullptr, &any_interface,
                    &committed),
        S_OK);
    std::uint8_t* data = nullptr;
    LT_CHECK_EQ(method<HRESULT(WINAPI*)(void*, std::uint32_t, const void*, std::uint8_t**)>(committed, 8)(committed, 0,
                    nullptr, &data),
        S_OK);
    LT_CHECK(data != nullptr);
    data[0] = 1;
    data[99999] = 2;
    using Release = ULONG(WINAPI*)(void*);
    LT_CHECK_EQ(method<Release>(committed, 2)(committed), 0u);
    LT_CHECK_EQ(method<Release>(resource, 2)(resource), 0u);
    LT_CHECK_EQ(method<Release>(placed, 2)(placed), 0u);
    LT_CHECK_EQ(method<Release>(heap, 2)(heap), 0u);
}

void test_display_and_pipelines(void* device)
{
    // Del dispositivo a su lado de pantalla, al adaptador, a la salida y a su único modo.
    constexpr Guid display{0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}}; // lt-guard: allow identificador público de interfaz
    using Query = HRESULT(WINAPI*)(void*, const Guid*, void**);
    void* display_device = nullptr;
    LT_CHECK_EQ(method<Query>(device, 0)(device, &display, &display_device), S_OK);
    void* adapter = nullptr;
    LT_CHECK_EQ(method<HRESULT(WINAPI*)(void*, void**)>(display_device, 7)(display_device, &adapter), S_OK);
    void* output = nullptr;
    using Indexed = HRESULT(WINAPI*)(void*, std::uint32_t, void**);
    LT_CHECK_EQ(method<Indexed>(adapter, 7)(adapter, 0, &output), S_OK);
    LT_CHECK(method<Indexed>(adapter, 7)(adapter, 1, &output) != S_OK);
    LT_CHECK_EQ(method<Indexed>(adapter, 7)(adapter, 0, &output), S_OK);
    DisplayOptions options;
    options.width = 1280;
    options.height = 720;
    set_display(options);
    std::uint32_t count = 0;
    std::uint32_t mode[8] = {};
    using Modes = HRESULT(WINAPI*)(void*, std::uint32_t, std::uint32_t, std::uint32_t*, void*);
    LT_CHECK_EQ(method<Modes>(output, 21)(output, 0, 0, &count, nullptr), S_OK);
    LT_CHECK_EQ(count, 1u);
    LT_CHECK_EQ(method<Modes>(output, 21)(output, 0, 0, &count, mode), S_OK);
    LT_CHECK_EQ(mode[0], 1280u);
    LT_CHECK_EQ(mode[1], 720u);

    // Una operación de cálculo: el objeto lleva 32 bytes a cero detrás de la cabecera.
    const std::uint8_t code[] = {1, 2, 3, 4};
    struct {
        void* root;
        const std::uint8_t* code;
        std::size_t size;
    } compute{nullptr, code, sizeof(code)};
    using Create = HRESULT(WINAPI*)(void*, const void*, std::uint32_t, const void*, const Guid*, void**);
    void* pipeline = nullptr;
    LT_CHECK_EQ(method<Create>(device, 62)(device, &compute, 0, nullptr, &any_interface, &pipeline), S_OK);
    const std::uint8_t zero[32] = {};
    LT_CHECK(std::memcmp(static_cast<std::uint8_t*>(pipeline) + 0x10, zero, 32) == 0);
    LT_CHECK_EQ(method<ULONG(WINAPI*)(void*)>(pipeline, 2)(pipeline), 0u);
    // Las de forma desconocida se rechazan dejando la salida vacía.
    void* unknown = &pipeline;
    LT_CHECK_EQ(method<HRESULT(WINAPI*)(void*, const void*, const Guid*, void**)>(device, 57)(device, &compute,
                    &any_interface, &unknown),
        E_NOTIMPL);
    LT_CHECK(unknown == nullptr);
    LT_CHECK(!summary().empty());
}

} // namespace

int main()
{
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
    set_stop_handler(&on_stop, nullptr);
    void* device = create_device();
    test_device(device);
    test_fence_and_queue(device);
    test_list(device);
    test_descriptors_and_resources(device);
    test_display_and_pipelines(device);
    return lt_test::finish("lt_graphics");
}
