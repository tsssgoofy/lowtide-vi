// Lo que comparten las piezas de la tarjeta (host.cpp, draw.cpp). No es para fuera.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "../resource_types.h"
#include "host.h"
#include "memory.h"
#include "pipelines.h"
#include "title_root.h"

namespace lt::graphics::host {

// La pareja en la tarjeta de una textura del juego.
struct Texture {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth_or_layers = 1;
    std::uint32_t mips = 1;
    std::uint32_t dimension = 3; // 2 una dimensión, 3 dos, 4 tres
    std::uint32_t samples = 1;
    std::uint64_t bytes = 0;
    bool target = false;
    bool depth = false;
    bool unordered = false; // la tarjeta escribe en ella por vistas de escritura
    bool filled = false; // su contenido ya se trajo de la memoria del juego
    bool placed = false; // su clave no es un recurso del juego sino una dirección de su memoria
    bool volume = false; // a 3D texture (only ones the card writes are made); depth_or_layers is its depth
    bool cleared = false;
    std::uint64_t contents = 0; // digest of its game memory when it was last brought over
    float last_clear[4] = {};
};

constexpr std::uint32_t sample_points = 5;
constexpr std::uint32_t sample_stride = 512; // cada muestra, en su trozo alineado del búfer de lectura
constexpr std::uint64_t sample_every = 32;   // cada cuántos fotogramas se mira qué se presentó
constexpr std::uint64_t refresh_every = 30;  // how many frames between checks for changed textures

// Los montones de la tarjeta que hacen de espejo de los del juego. Los sombreadores
// traducidos piden cada vista por su posición en el montón del juego, así que aquí
// tienen la misma. La última posición es la vista nula a la que van las que se salen.
constexpr std::uint32_t host_views = 1'000'000;
constexpr std::uint32_t host_samplers = 2048;
constexpr std::uint32_t target_ring = 256;
constexpr std::uint32_t depth_ring = 64;

struct State {
    std::mutex mutex;
    bool started = false;
    std::string adapter;
    std::string failure; // por qué dejó de funcionar, si dejó
    // Con LOWTIDE_D3D_DEBUG=1: lo que la capa de diagnóstico de Direct3D tenga que decir.
    Microsoft::WRL::ComPtr<ID3D12InfoQueue> info;
    std::map<std::string, std::uint64_t> messages;
    bool debug_asked = false;
    std::uint32_t shot_every = 0; // con LOWTIDE_SHOTS=<n>: una captura de la ventana cada n fotogramas
    bool debug_on = false;
    // Con LOWTIDE_DRED=1: si la tarjeta se pierde, lo que Direct3D sabe de dónde y por qué (DRED).
    bool dred_asked = false;
    // Con LOWTIDE_NO_MESH=1: los dibujos de mallas no se hacen (para ver si alguno pierde la tarjeta).
    bool no_mesh = false;
    std::vector<std::string> dred;

    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::uint64_t fence_value = 0;
    HANDLE fence_event = nullptr;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> view_heap; // una sola vista de destino, de usar y tirar
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    bool pending = false; // hay órdenes en la lista sin enviar

    std::map<This, Texture> textures;
    // Las operaciones de dibujo que alguna lista ha puesto: creada, o por qué no.
    // Crear una tarda (la tarjeta compila sus sombreadores) y el juego vigila que sus
    // hilos no se queden parados: se crean en hilos aparte, y lo que las use mientras
    // tanto espera un poco por fotograma o se salta.
    struct Made {
        HostPipeline pipeline;
        std::string why;
        double ms = 0;
        std::atomic<int> status{0}; // 0 creándose, 1 creada, 2 no se pudo
        bool counted = false;
        bool per_targets = false;
    };
    // Las precompiladas, una por cada juego de destinos con que se usan.
    std::map<std::pair<const PipelineDescription*, BoundTargets>, std::shared_ptr<Made>> pipelines;
    double pipeline_wait_left_ms = 0;        // lo que este fotograma puede esperar aún
    double pipeline_wait_screen_left_ms = 0; // y por las de pases sobre la pantalla
    std::uint64_t pipelines_awaited = 0;
    double pipelines_awaited_ms = 0;
    std::uint64_t pipelines_made = 0;
    std::uint64_t pipelines_mesh = 0;
    std::uint64_t pipelines_compute = 0;
    std::uint64_t pipelines_rectangles = 0;
    std::uint64_t pipelines_rectangles_whole = 0;
    std::uint64_t pipelines_per_targets = 0;
    std::uint64_t pipelines_failed = 0;
    std::uint64_t pipeline_sets = 0;
    double pipeline_ms = 0;
    double pipeline_slowest_ms = 0;
    std::map<std::string, std::uint64_t> pipeline_failures; // por motivo

    // --- dibujos (draw.cpp) ---
    CardMemory memory;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> views;    // espejo del montón de vistas del juego
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> samplers; // y del de muestreadores
    std::uint32_t view_step = 0;
    std::uint32_t sampler_step = 0;
    std::vector<std::uint64_t> view_serial;    // qué vista del juego hay en cada posición (0: ninguna fija)
    std::vector<std::uint64_t> sampler_serial;
    std::map<std::uint32_t, This> view_texture; // posiciones del espejo que miran una textura, y cuál
    std::map<std::uint32_t, This> view_written; // de ellas, las que son de escritura
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList6> mesh_list; // la misma lista, para los dibujos de mallas
    std::map<std::pair<std::uint32_t, std::uint32_t>, Microsoft::WRL::ComPtr<ID3D12CommandSignature>> signatures;
    std::uint64_t mirrored_views_start = 0;    // el montón del juego que refleja cada espejo
    std::uint64_t mirrored_samplers_start = 0;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> target_views; // vistas de destino, en rueda
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> depth_views;
    std::uint32_t target_next = 0;
    std::uint32_t depth_next = 0;
    std::uint32_t target_step = 0;
    std::uint32_t depth_step = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> strides; // tabla auxiliar de pasos por vista
    // Donde escriben los sombreadores lo que es de quien tradujo (marcas, fallos de
    // página, contadores): nadie lo lee, pero sin él la tarjeta no deja dibujar.
    Microsoft::WRL::ComPtr<ID3D12Resource> sink;
    std::uint32_t* strides_mapped = nullptr;
    std::map<std::string, std::uint64_t> draw_notes; // cuentas del camino de dibujo, por frase
    std::uint64_t draws = 0;
    std::uint64_t draws_done = 0;
    std::uint64_t dispatches = 0;
    std::uint64_t dispatches_done = 0;
    This last_presented = nullptr;
    // La mezcla de los planos presentados (compose.cpp).
    Microsoft::WRL::ComPtr<ID3D12RootSignature> compose_root;
    Microsoft::WRL::ComPtr<ID3DBlob> compose_vertex;
    Microsoft::WRL::ComPtr<ID3DBlob> compose_pixel;
    std::map<DXGI_FORMAT, Microsoft::WRL::ComPtr<ID3D12PipelineState>> compose_plain;   // por formato de destino
    std::map<DXGI_FORMAT, Microsoft::WRL::ComPtr<ID3D12PipelineState>> compose_blended;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> compose_heap;
    std::uint32_t compose_next = 0;
    bool compose_failed = false;
    std::uint64_t presents_composed = 0;

    Microsoft::WRL::ComPtr<IDXGISwapChain3> swap_chain;
    HWND window = nullptr;
    std::uint32_t shown_width = 0;
    std::uint32_t shown_height = 0;
    DXGI_FORMAT shown_format = DXGI_FORMAT_UNKNOWN;

    // Cuentas para el informe.
    std::uint64_t textures_made = 0;
    std::uint64_t texture_bytes = 0;
    std::uint64_t clears = 0;
    std::uint64_t clears_skipped = 0;
    std::uint64_t presents = 0;
    std::uint64_t presents_shown = 0;
    std::uint64_t presents_no_window = 0;
    std::uint64_t presents_not_shown = 0;
    std::uint64_t submissions = 0;
    bool sampled = false;
    std::uint8_t samples[sample_points][4] = {};
    std::uint64_t sampled_frame = 0;
};

// El estado que el juego ha ido poniendo en la lista que se está reproduciendo.
struct RootArgument {
    enum Type : std::uint8_t { none, table, constants, view } type = none;
    std::uint64_t value = 0; // tabla: su primer descriptor; vista: la dirección
    std::vector<std::uint32_t> dwords;
};
struct BindingSide {
    const TitleRoot* root = nullptr;
    RootArgument arguments[64];
};
struct Binding {
    const PipelineDescription* pipeline = nullptr;
    BindingSide graphics;
    BindingSide compute;
    HeapSpan views;
    HeapSpan samplers;
    std::uint32_t topology = 0;
    std::vector<D3D12_VIEWPORT> viewports;
    std::vector<D3D12_RECT> scissors;
    float blend[4] = {1, 1, 1, 1};
    std::uint32_t stencil = 0;
    std::uint64_t index_address = 0;
    std::uint32_t index_bytes = 0;
    std::uint32_t index_format = 0;
    VertexView vertex[32];
    std::uint32_t vertex_slots = 0;
    TargetRef colour[8];
    std::uint32_t colours = 0;
    TargetRef depth;
    bool has_depth = false;
};

inline namespace internal {

State& state();
// Recoge los mensajes de la capa de diagnóstico, si está puesta.
void drain_messages(State& s);
void fail(State& s, const char* what, HRESULT code);
// Envía lo pendiente, espera a que la tarjeta termine y deja la lista lista para grabar.
void flush(State& s);
void transition(State& s, ID3D12Resource* resource, D3D12_RESOURCE_STATES& current, D3D12_RESOURCE_STATES wanted);
// La pareja en la tarjeta de una textura del juego, creada la primera vez que hace falta.
Texture* texture_for(State& s, This title);
// Lo mismo a partir de una descripción, con la clave que se le dé (las texturas que el
// juego coloca él mismo en su memoria no tienen objeto: su clave es su dirección).
Texture* texture_described(State& s, This key, const ResourceDescription& description);
DXGI_FORMAT typed(DXGI_FORMAT format);
const HostPipeline* pipeline_for(State& s, const PipelineDescription* description, const BoundTargets& bound);

// draw.cpp
bool draw_start(State& s);
// Brings over again the game textures whose memory changed since they were brought over.
void refresh_textures(State& s);
void draw_stop(State& s);
void apply(State& s, Binding& binding, const Recording& recording, const Op& op);
std::vector<std::string> draw_summary(const State& s);

// compose.cpp: dibuja en el búfer de la ventana los planos presentados, el primero tal
// cual y los demás mezclados por su transparencia.
bool compose(State& s, ID3D12Resource* back, DXGI_FORMAT format, std::uint32_t width, std::uint32_t height, Texture* planes[],
    std::uint32_t count);
// Estira a todo `to` la parte (`part_x`, `part_y`, de 0 a 1) de `from` que empieza en su
// esquina, con filtro lineal. Falso si `to` no admite que se dibuje en él.
bool stretch(State& s, Texture& from, Texture& to, float part_x, float part_y);
void compose_stop(State& s);

} // namespace internal

} // namespace lt::graphics::host
