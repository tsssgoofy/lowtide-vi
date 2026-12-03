// Los dibujos del juego, ejecutados en la tarjeta.
//
// Cada dibujo se hace con lo que el juego dejó puesto en su lista: la operación, los
// destinos, los búferes de vértices y de índices y los argumentos de raíz. De ahí sale
// lo que el sombreador traducido espera (pipelines.h):
// - sus datos de usuario, compuestos palabra a palabra de las constantes y las tablas
//   que puso el juego;
// - las vistas de las tablas que nombra, copiadas al espejo del montón del juego en su
//   misma posición. Solo se miran los huecos de esas tablas, y una vista ya copiada se
//   reconoce por su número: no se vuelve a crear;
// - los búferes, leídos en la memoria del juego (memory.h).
//
// Todo el estado se vuelve a poner en cada dibujo. Es lo más simple y lo más seguro
// mientras se llega a la imagen correcta; ahorrar órdenes repetidas viene después.
#include "state.h"

#include <cstdio>
#include <cstring>

#include "../descriptor.h"
#include "../resource.h"
#include "../resource_types.h"
#include "samplers.h"

namespace lt::graphics::host {

inline namespace internal {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::uint32_t null_view_slot = host_views - 1;
constexpr std::uint32_t strides_count = 1u << 21;
constexpr std::uint32_t table_cap = 1024; // huecos que se miran como mucho por tabla

bool note(State& s, const char* what)
{
    ++s.draw_notes[what];
    return false;
}

D3D12_CPU_DESCRIPTOR_HANDLE at(const ComPtr<ID3D12DescriptorHeap>& heap, std::uint32_t index, std::uint32_t step)
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(index) * step;
    return handle;
}

DXGI_FORMAT depth_view_format(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_D32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_D16_UNORM;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    default:
        return format;
    }
}

// La familia de un formato: los que pueden mirar una misma textura. Una vista con un
// formato de otra familia hace que la tarjeta deje de funcionar, así que se comprueba
// antes de crearla.
int format_family(DXGI_FORMAT format)
{
    struct Range {
        int first;
        int last;
    };
    static constexpr Range families[] = {{1, 4}, {5, 8}, {9, 14}, {15, 18}, {19, 22}, {23, 25}, {27, 32}, {33, 38},
        {39, 43}, {44, 47}, {48, 52}, {53, 59}, {60, 64}, {70, 72}, {73, 75}, {76, 78}, {79, 81}, {82, 84}, {94, 96},
        {97, 99}};
    const int value = static_cast<int>(format);
    if (value == 87 || value == 90 || value == 91) {
        return 87;
    }
    if (value == 88 || value == 92 || value == 93) {
        return 88;
    }
    for (const Range& family : families) {
        if (value >= family.first && value <= family.last) {
            return family.first;
        }
    }
    return value;
}

// Cómo se lee como textura lo que se creó para profundidad o sin tipo.
DXGI_FORMAT read_format(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default:
        return typed(format);
    }
}

// Lo que mide el nivel `mip` de algo que en el nivel 0 mide `size`.
std::uint32_t level_size(std::uint32_t size, std::uint32_t mip)
{
    size >>= mip;
    return size == 0 ? 1 : size;
}

// La vista de destino de color que pide el juego, sobre la pareja de su textura: con su
// descripción (formato, clase, nivel y capa) si la dio. `width` y `height` reciben lo que
// mide lo que mira.
D3D12_CPU_DESCRIPTOR_HANDLE target_view(State& s, const Texture& texture, const TargetRef& ref, std::uint32_t* width = nullptr,
    std::uint32_t* height = nullptr, DXGI_FORMAT* format = nullptr)
{
    D3D12_RENDER_TARGET_VIEW_DESC view{};
    static_assert(sizeof(view) <= sizeof(ref.description));
    std::uint32_t mip = 0;
    if (ref.described != 0 && ref.description[1] != 0) {
        std::memcpy(&view, ref.description, sizeof(view));
        const DXGI_FORMAT asked = target_format(pc_format(static_cast<std::uint32_t>(view.Format)));
        view.Format = typed(asked != DXGI_FORMAT_UNKNOWN && format_family(asked) == format_family(texture.format)
                                ? asked
                                : texture.format);
        // El nivel va en el mismo sitio en las vistas 2D y en las de lista.
        if (view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D || view.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
            if (view.Texture2D.MipSlice >= texture.mips) {
                view.Texture2D.MipSlice = 0;
            }
            mip = view.Texture2D.MipSlice;
        }
    } else if (texture.volume) {
        view.Format = typed(texture.format);
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
        view.Texture3D.WSize = static_cast<UINT>(-1);
    } else {
        view.Format = typed(texture.format);
        view.ViewDimension = texture.samples > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
    }
    if (width != nullptr) {
        *width = level_size(texture.width, mip);
    }
    if (height != nullptr) {
        *height = level_size(texture.height, mip);
    }
    if (format != nullptr) {
        *format = view.Format;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE handle = at(s.target_views, s.target_next++ % target_ring, s.target_step);
    s.device->CreateRenderTargetView(texture.resource.Get(), &view, handle);
    return handle;
}

D3D12_CPU_DESCRIPTOR_HANDLE depth_view(State& s, const Texture& texture, const TargetRef& ref, DXGI_FORMAT* format = nullptr)
{
    D3D12_DEPTH_STENCIL_VIEW_DESC view{};
    static_assert(sizeof(view) <= sizeof(ref.description));
    if (ref.described != 0 && ref.description[1] != 0) {
        std::memcpy(&view, ref.description, sizeof(view));
        const DXGI_FORMAT asked = pc_format(static_cast<std::uint32_t>(view.Format));
        view.Format = depth_view_format(asked != DXGI_FORMAT_UNKNOWN ? asked : texture.format);
        if ((view.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D || view.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY) &&
            view.Texture2D.MipSlice >= texture.mips) {
            view.Texture2D.MipSlice = 0;
        }
    } else {
        view.Format = depth_view_format(texture.format);
        view.ViewDimension = texture.samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
    }
    if (format != nullptr) {
        *format = view.Format;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE handle = at(s.depth_views, s.depth_next++ % depth_ring, s.depth_step);
    s.device->CreateDepthStencilView(texture.resource.Get(), &view, handle);
    return handle;
}

void null_view(State& s, std::uint32_t index)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Texture2D.MipLevels = 1;
    s.device->CreateShaderResourceView(nullptr, &view, at(s.views, index, s.view_step));
}

// La tabla auxiliar de pasos: una palabra por posición del montón de vistas.
bool strides_ready(State& s)
{
    if (s.strides != nullptr) {
        return true;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = std::uint64_t{strides_count} * 4;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped = nullptr;
    if (FAILED(s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, IID_PPV_ARGS(&s.strides))) ||
        FAILED(s.strides->Map(0, nullptr, &mapped))) {
        s.strides.Reset();
        return false;
    }
    s.strides_mapped = static_cast<std::uint32_t*>(mapped);
    std::memset(mapped, 0, std::size_t{strides_count} * 4);
    return true;
}

// Deshace el orden de consola de un nivel hacia filas; la memoria del juego puede no
// estar, y entonces no se trae nada.
// Devuelve 0 si fue bien; 1 a 3, el motivo que da el orden de memoria; 9, que la memoria
// del juego no estaba.
int detile_guarded(const texture::Layout* layout, const std::uint8_t* tiled, std::size_t tiled_size, std::uint32_t mip,
    std::uint32_t slice, std::uint8_t* rows, std::size_t rows_size, std::size_t row_pitch)
{
    __try {
        return static_cast<int>(layout->detile(tiled, tiled_size, mip, slice, rows, rows_size, row_pitch, rows_size));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 9;
    }
}

// Trae a la tarjeta el contenido de una textura del juego: cada nivel se pasa del orden
// de la consola a filas, en un búfer de paso, y de ahí a la textura. Una sola vez.
// `first`: el primer nivel que enseña la vista. De lo que el juego carga por partes solo
// están en memoria ese nivel y los menores (van primero, los grandes detrás), así que no
// se lee más allá. Regla de `first_mip_for` y `read_from` en la capa de referencia.
void fill(State& s, std::uint64_t address, const ResourceDescription& description, Texture& texture,
    std::uint32_t first = 0)
{
    texture.filled = true;
    texture::Texture console;
    if (address == 0 || !console_texture(description, console) || console.planes.empty()) {
        note(s, "textura sin contenido que traer (sin memoria o sin orden conocido)");
        return;
    }
    const texture::Plane& plane = console.planes.front();
    const texture::Layout& layout = plane.layout;
    if (!layout.addressable()) {
        note(s, "textura con un orden de memoria que no se sabe deshacer");
        return;
    }
    transition(s, texture.resource.Get(), texture.state, D3D12_RESOURCE_STATE_COPY_DEST);
    const std::uint8_t* tiled = reinterpret_cast<const std::uint8_t*>(address + plane.offset);
    const std::uint32_t mips = texture.mips < layout.mips.size() ? texture.mips : static_cast<std::uint32_t>(layout.mips.size());
    // Los niveles más pequeños comparten un bloque y se leen juntos; y si los grandes no
    // van detrás de los pequeños (varias capas), se lee la textura entera.
    std::uint32_t base = 0;
    if (first != 0 && layout.slices == 1 && mips != 0) {
        base = first < layout.first_tail_mip ? first : layout.first_tail_mip;
        base = base < mips - 1 ? base : mips - 1;
        base = layout.bytes_from(base) < layout.size ? base : 0;
    }
    const std::size_t held = static_cast<std::size_t>(layout.bytes_from(base));
    std::uint64_t brought = 0;
    for (std::uint32_t layer = 0; layer < texture.depth_or_layers; ++layer) {
        for (std::uint32_t mip = base; mip < mips; ++mip) {
            const texture::Mip& level = layout.mips[mip];
            const std::size_t row_bytes = std::size_t{level.width} * layout.desc.element_bytes;
            const std::size_t row_pitch = (row_bytes + 255) & ~std::size_t{255};
            const std::size_t rows_size = row_pitch * level.height;
            Place place;
            void* mapped = nullptr;
            if (rows_size == 0 || !s.memory.scratch(rows_size, place, mapped)) {
                note(s, "nivel de textura sin sitio de paso");
                continue;
            }
            const int failed = detile_guarded(&layout, tiled, held, mip, layer,
                static_cast<std::uint8_t*>(mapped), rows_size, row_pitch);
            if (failed != 0) {
                static const char* const why[] = {"", "nivel de textura que el orden de memoria da por inválido",
                    "nivel de textura con un orden de memoria sin escribir", "nivel de textura al que le falta memoria"};
                note(s, failed == 9 ? "nivel de textura ilegible en la memoria del juego" : why[failed < 4 ? failed : 1]);
                static int shown = 0;
                if (shown++ < 6) {
                    std::printf("diagnóstico: nivel %u capa %u falla (%d): dimensión %u, %llu x %u x %u, %u niveles, formato %u, "
                                "disposición %#x, indicadores %#x; orden: %zu niveles, %u capas, %llu bytes\n",
                        mip, layer, failed, description.dimension, static_cast<unsigned long long>(description.width),
                        description.height, description.depth_or_array_size, description.mip_levels, description.format,
                        description.layout, description.flags, layout.mips.size(), layout.slices,
                        static_cast<unsigned long long>(layout.size));
                    MEMORY_BASIC_INFORMATION info{};
                    VirtualQuery(tiled, &info, sizeof(info));
                    std::printf("diagnóstico:   en %p: estado %#lx, protección %#lx, tipo %#lx, tramo de %zu bytes\n",
                        static_cast<const void*>(tiled), info.State, info.Protect, info.Type, info.RegionSize);
                }
                continue;
            }
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = place.buffer;
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Offset = place.offset;
            from.PlacedFootprint.Footprint.Format = texture.format;
            from.PlacedFootprint.Footprint.Width = level.width * layout.desc.block;
            from.PlacedFootprint.Footprint.Height = level.height * layout.desc.block;
            from.PlacedFootprint.Footprint.Depth = 1;
            from.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(row_pitch);
            D3D12_TEXTURE_COPY_LOCATION to{};
            to.pResource = texture.resource.Get();
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.SubresourceIndex = mip + layer * texture.mips;
            s.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            s.pending = true;
            brought += rows_size;
        }
    }
    s.draw_notes["texturas traídas de la memoria del juego"] += 1;
    s.draw_notes["bytes de texturas traídos a la tarjeta"] += brought;
}

// A digest of a game texture's memory, 8 bytes at a time; 0 if it cannot be read or its
// size is unknown.
std::uint64_t memory_digest(std::uint64_t address, std::uint64_t bytes)
{
    std::uint64_t hash = 0x9e3779b97f4a7c15ull;
    __try {
        const auto* words = reinterpret_cast<const std::uint64_t*>(address);
        for (std::uint64_t index = 0; index < bytes / 8; ++index) {
            hash = (hash ^ words[index]) * 0xff51afd7ed558ccdull;
            hash ^= hash >> 29;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return hash;
}

std::uint64_t texture_digest(std::uint64_t address, const ResourceDescription& description)
{
    texture::Texture console;
    if (address == 0 || !console_texture(description, console) || console.planes.empty()) {
        return 0;
    }
    return memory_digest(address, console.planes.front().offset + console.planes.front().layout.size);
}

// La pareja de una textura del juego con su contenido ya en la tarjeta.
Texture* texture_with_contents(State& s, This title)
{
    Texture* texture = texture_for(s, title);
    ResourceDescription description;
    if (texture != nullptr && !texture->target && !texture->depth && !texture->filled && resource_describe(title, description)) {
        const std::uint64_t address = resource_address(title);
        texture->contents = texture_digest(address, description);
        fill(s, address, description, *texture);
    }
    return texture;
}

// Una vista de lectura de búfer sobre los bytes del juego que empiezan en `address`.
// Falso si no se pudo poner (queda una vista nula).
bool put_buffer_view(State& s, std::uint32_t index, std::uint64_t address, std::uint64_t size,
    D3D12_SHADER_RESOURCE_VIEW_DESC view)
{
    const bool raw = (view.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
    texture::Format format;
    const std::uint64_t stride = view.Buffer.StructureByteStride != 0 ? view.Buffer.StructureByteStride
                                 : raw ? 4
                                 : texture::format_of(static_cast<std::uint32_t>(view.Format), format) ? format.bytes
                                                                                                       : 0;
    // Solo lo que la vista mira: desde su primer elemento y cuantos diga (lo que la
    // vista alcanza a leer manda sobre el tamaño que diga el recurso).
    const std::uint64_t first = view.Buffer.FirstElement * stride;
    const std::uint64_t bytes = view.Buffer.NumElements != 0 ? view.Buffer.NumElements * stride : size > first ? size - first : 0;
    Place place;
    const bool readable = stride != 0 && bytes != 0 && bytes <= (std::uint64_t{1} << 30) &&
                          s.memory.view(address + first, bytes, place, false, stride) && place.offset % stride == 0;
    if (!readable) {
        null_view(s, index);
        note(s, "vista de lectura de un búfer sin memoria legible o sin paso");
        return false;
    }
    view.Buffer.FirstElement = place.offset / stride;
    s.device->CreateShaderResourceView(place.buffer, &view, at(s.views, index, s.view_step));
    ++s.draw_notes[place.in_place ? "vistas de búfer puestas, en su sitio" : "vistas de búfer puestas, por copia"];
    if (s.strides_mapped != nullptr && index < strides_count) {
        s.strides_mapped[index] = view.Buffer.StructureByteStride;
    }
    if (!place.in_place) {
        s.view_serial[index] = 0;
    }
    return true;
}

// Una vista de lectura sobre la pareja de una textura.
void put_texture_view(State& s, std::uint32_t index, Texture& texture, This key, bool described,
    D3D12_SHADER_RESOURCE_VIEW_DESC view)
{
    if (described) {
        // En un destino de dibujo, el formato de la vista pasa por las mismas
        // sustituciones que el de la textura (los de 16 bits de la consola).
        DXGI_FORMAT asked = texture.target ? target_format(view.Format) : view.Format;
        if (asked != DXGI_FORMAT_UNKNOWN && format_family(asked) != format_family(texture.format)) {
            asked = DXGI_FORMAT_UNKNOWN;
            note(s, "vista de lectura con un formato que no es de la familia del de su textura: con el de la textura");
        }
        view.Format = read_format(asked == DXGI_FORMAT_UNKNOWN ? texture.format : asked);
        // La plantilla de una textura de profundidad es su segundo plano y se lee con
        // un formato propio; el plano dice cuál de los dos quiere la vista.
        if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D || view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
            UINT& plane = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D ? view.Texture2D.PlaneSlice
                                                                               : view.Texture2DArray.PlaneSlice;
            const bool stencil = plane == 1 || asked == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
                                 asked == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
            const DXGI_FORMAT family = read_format(texture.format);
            if (stencil && family == DXGI_FORMAT_R24_UNORM_X8_TYPELESS) {
                view.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
                plane = 1;
            } else if (stencil && family == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) {
                view.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
                plane = 1;
            } else {
                plane = 0;
            }
        }
    } else {
        view = D3D12_SHADER_RESOURCE_VIEW_DESC{};
        view.Format = read_format(texture.format);
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (texture.volume) {
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            view.Texture3D.MipLevels = texture.mips;
        } else {
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipLevels = texture.mips;
        }
    }
    s.device->CreateShaderResourceView(texture.resource.Get(), &view, at(s.views, index, s.view_step));
    s.view_texture[index] = key;
}

// Pone en la posición `index` del espejo la vista del juego `slot`.
void make_view(State& s, std::uint32_t index, const ViewSlot& slot)
{
    const D3D12_CPU_DESCRIPTOR_HANDLE handle = at(s.views, index, s.view_step);
    s.view_serial[index] = slot.serial;
    s.view_texture.erase(index);
    s.view_written.erase(index);
    if (s.strides_mapped != nullptr && index < strides_count) {
        s.strides_mapped[index] = 0;
    }
    if (slot.kind == view_kind::constants) {
        Place place;
        // Entre 256 bytes y 64 KiB, que es lo más que mide una vista de constantes en PC
        // (un tamaño disparatado en el hueco no debe pedir un búfer de paso gigante).
        const std::uint64_t size = slot.extra < 256 ? 256 : slot.extra > 65536 ? 65536 : slot.extra;
        // En su sitio si empieza en un múltiplo de 256, que es lo que exige PC; si no,
        // por copia (son pocos bytes).
        const bool readable = slot.subject % 256 == 0 ? s.memory.view(slot.subject, size, place)
                                                       : s.memory.copy(slot.subject, size, place);
        if (!readable || place.address % 256 != 0) {
            null_view(s, index);
            note(s, "vista de constantes sobre memoria ilegible");
            return;
        }
        const D3D12_CONSTANT_BUFFER_VIEW_DESC view{place.address, static_cast<UINT>((size + 255) & ~std::uint64_t{255})};
        s.device->CreateConstantBufferView(&view, handle);
        ++s.draw_notes[place.in_place ? "vistas de constantes puestas, en su sitio" : "vistas de constantes puestas, por copia"];
        if (!place.in_place) {
            s.view_serial[index] = 0; // la copia dura lo que este envío: la próxima vez se rehace
        }
        return;
    }
    ViewDetail detail;
    const bool described = view_detail(slot.serial, detail) && detail.description_bytes >= 40;
    if (slot.kind == view_kind::shader) {
        const This resource = reinterpret_cast<This>(slot.subject);
        ResourceDescription description;
        if (!resource_describe(resource, description)) {
            null_view(s, index);
            note(s, "vista de lectura sin recurso");
            return;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        if (described) {
            std::memcpy(&view, detail.description, sizeof(view));
            view.Format = pc_format(static_cast<std::uint32_t>(view.Format));
        }
        if (description.dimension == resource_dimension::buffer) {
            std::uint8_t* data = nullptr;
            std::uint64_t size = 0;
            if (!described || !resource_bytes(resource, data, size)) {
                null_view(s, index);
                note(s, "vista de lectura de un búfer sin descripción o sin memoria");
                return;
            }
            put_buffer_view(s, index, reinterpret_cast<std::uint64_t>(data), size, view);
            return;
        }
        Texture* texture = texture_with_contents(s, resource);
        if (texture == nullptr) {
            null_view(s, index);
            note(s, "vista de lectura de una textura sin pareja (forma que aún no se crea)");
            return;
        }
        put_texture_view(s, index, *texture, resource, described, view);
        ++s.draw_notes[texture->target || texture->depth ? "vistas de textura puestas, sobre un destino de dibujo"
                                                         : "vistas de textura puestas, sobre una textura del juego"];
        return;
    }
    if (slot.kind == view_kind::placed_shader && described && detail.placed) {
        // Memoria que el juego ha colocado él mismo, sin objeto recurso: su descripción
        // de recurso y la de la vista vienen con la vista, y la dirección en el hueco.
        ResourceDescription description;
        std::memcpy(&description, detail.placed_resource, sizeof(description));
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        std::memcpy(&view, detail.description, sizeof(view));
        view.Format = pc_format(static_cast<std::uint32_t>(view.Format));
        if (description.dimension == resource_dimension::buffer) {
            if (put_buffer_view(s, index, slot.subject, description.width, view)) {
                ++s.draw_notes["vistas sobre un búfer colocado por el juego, puestas"];
            }
            return;
        }
        // Si un recurso del juego que es destino de dibujo o de profundidad empieza en
        // esa dirección, la vista mira su pareja: lo que la tarjeta dibujó está ahí y
        // no en la memoria del juego. (Idea de Jacob Szczepaniak, tsssgoofy/lowtide-vi#4.)
        for (auto& [title, twin] : s.textures) {
            if (!twin.placed && (twin.target || twin.depth) && resource_address(title) == slot.subject &&
                twin.width == description.width && twin.height == description.height &&
                format_family(twin.format) == format_family(target_format(pc_format(description.format)))) {
                put_texture_view(s, index, twin, title, true, view);
                ++s.draw_notes["vistas sobre memoria colocada que es un destino de dibujo, puestas sobre su pareja"];
                return;
            }
        }
        // Una textura: su pareja lleva por clave la dirección. Si en esa dirección
        // había otra de otra forma, se sustituye; el contenido se trae cada vez que el
        // juego crea la vista de nuevo, que es cuando lo ha cambiado.
        const This key = reinterpret_cast<This>(slot.subject);
        const auto old = s.textures.find(key);
        if (old != s.textures.end() &&
            (old->second.width != description.width || old->second.height != description.height ||
                old->second.format != pc_format(description.format))) {
            flush(s);
            s.texture_bytes -= old->second.bytes;
            s.textures.erase(old);
        }
        Texture* texture = texture_described(s, key, description);
        if (texture != nullptr) {
            texture->placed = true;
        }
        if (texture == nullptr || texture->target || texture->depth) {
            null_view(s, index);
            note(s, "vista sobre una textura colocada por el juego de una forma que aún no se crea");
            return;
        }
        // El primer nivel de la vista (su quinta palabra), en las vistas 2D y en las de
        // lista de una sola capa.
        std::uint32_t words[10];
        std::memcpy(words, detail.description, sizeof(words));
        const bool single = description.dimension == resource_dimension::texture_2d && description.depth_or_array_size <= 1;
        const std::uint32_t first = words[1] == D3D12_SRV_DIMENSION_TEXTURE2D || (words[1] == D3D12_SRV_DIMENSION_TEXTURE2DARRAY && single)
                                        ? (words[4] < 15 ? words[4] : 15)
                                        : 0;
        fill(s, slot.subject, description, *texture, first);
        put_texture_view(s, index, *texture, key, true, view);
        ++s.draw_notes["vistas sobre una textura colocada por el juego, puestas"];
        return;
    }
    if (slot.kind == view_kind::unordered || (slot.kind == view_kind::placed_unordered && described && detail.placed)) {
        // Una vista por la que la tarjeta escribe: sobre un recurso del juego o sobre
        // memoria que el juego ha colocado él mismo.
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        if (described) {
            std::memcpy(&view, detail.description, sizeof(view));
            view.Format = pc_format(static_cast<std::uint32_t>(view.Format));
        }
        ResourceDescription description{};
        std::uint64_t address = slot.subject;
        const This resource = slot.kind == view_kind::unordered ? reinterpret_cast<This>(slot.subject) : nullptr;
        if (resource != nullptr) {
            if (!resource_describe(resource, description)) {
                null_view(s, index);
                note(s, "vista de escritura sin recurso");
                return;
            }
            address = resource_address(resource);
        } else {
            std::memcpy(&description, detail.placed_resource, sizeof(description));
        }
        if (description.dimension == resource_dimension::buffer) {
            // En un búfer solo vale en su sitio: una copia no devolvería nada al juego.
            const bool raw = (view.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
            texture::Format format;
            const std::uint64_t stride = view.Buffer.StructureByteStride != 0 ? view.Buffer.StructureByteStride
                                         : raw ? 4
                                         : texture::format_of(static_cast<std::uint32_t>(view.Format), format) ? format.bytes
                                                                                                               : 0;
            const std::uint64_t first = view.Buffer.FirstElement * stride;
            const std::uint64_t size = view.Buffer.NumElements != 0   ? view.Buffer.NumElements * stride
                                       : description.width > first ? description.width - first
                                                                   : 0;
            Place place;
            if (!described || stride == 0 || size == 0 || !s.memory.view(address + first, size, place, true, stride) ||
                place.offset % stride != 0) {
                null_view(s, index);
                note(s, "vista de escritura de un búfer que no está en un lote abierto, sin poner");
                return;
            }
            view.Buffer.FirstElement = place.offset / stride;
            view.Buffer.CounterOffsetInBytes = 0;
            s.device->CreateUnorderedAccessView(place.buffer, nullptr, &view, handle);
            if (s.strides_mapped != nullptr && index < strides_count) {
                s.strides_mapped[index] = view.Buffer.StructureByteStride;
            }
            ++s.draw_notes["vistas de escritura de búfer puestas, en su sitio"];
            return;
        }
        Texture* texture = resource != nullptr ? texture_for(s, resource) : nullptr;
        if (texture == nullptr || !texture->unordered) {
            null_view(s, index);
            // Which of the three it is decides what to build next.
            if (resource == nullptr) {
                note(s, "write view of a texture placed by the game, not set (placed write views are not made yet)");
            } else if (texture == nullptr) {
                ++s.draw_notes["write view of a texture with no pair (dimension " + std::to_string(description.dimension) +
                               ", " + std::to_string(description.depth_or_array_size) + " layers), not set"];
            } else {
                note(s, "write view of a texture whose pair was made without write access, not set");
            }
            return;
        }
        if (described) {
            const DXGI_FORMAT wanted = target_format(view.Format);
            view.Format = typed(wanted != DXGI_FORMAT_UNKNOWN && format_family(wanted) == format_family(texture->format)
                                    ? wanted
                                    : texture->format);
        } else {
            view = D3D12_UNORDERED_ACCESS_VIEW_DESC{};
            view.Format = typed(texture->format);
            if (texture->volume) {
                view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
                view.Texture3D.WSize = static_cast<UINT>(-1);
            } else {
                view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            }
        }
        s.device->CreateUnorderedAccessView(texture->resource.Get(), nullptr, &view, handle);
        s.view_texture[index] = resource;
        s.view_written[index] = resource;
        ++s.draw_notes["vistas de escritura de textura puestas"];
        return;
    }
    null_view(s, index);
    note(s, "vista sobre memoria colocada por el juego sin descripción");
}

// Las vistas de una tabla del juego, puestas en el espejo. Devuelve la posición de su
// primer hueco en el montón, en bytes de consola.
std::uint32_t sync_table(State& s, Binding& binding, const BindingSide& side, std::uint32_t parameter,
    std::uint64_t handle)
{
    HeapSpan heap;
    if (handle >= binding.views.start && handle < binding.views.start + binding.views.bytes) {
        heap = binding.views;
    } else if (handle >= binding.samplers.start && handle < binding.samplers.start + binding.samplers.bytes) {
        heap = binding.samplers;
    } else if (!heap_containing(handle, heap)) {
        note(s, "tabla fuera de todo montón");
        return 0;
    }
    const std::uint32_t offset = static_cast<std::uint32_t>(handle - heap.start);
    std::uint32_t count = 16;
    if (side.root != nullptr && parameter < side.root->parameters.size()) {
        const TitleRootParameter& described = side.root->parameters[parameter];
        count = described.descriptors;
        if (described.unbounded) {
            note(s, "tabla con un tramo sin límite: solo se miran sus huecos acotados");
        }
    } else {
        note(s, "tabla sin firma de raíz del juego: se miran 16 huecos");
    }
    if (count > table_cap) {
        count = table_cap;
        note(s, "tabla recortada a 1024 huecos");
    }
    if (heap.kind == 1) {
        if (s.mirrored_samplers_start == 0) {
            s.mirrored_samplers_start = heap.start;
        } else if (s.mirrored_samplers_start != heap.start) {
            note(s, "tabla de otro montón de muestreadores que el reflejado");
            return offset;
        }
        const std::uint32_t first = offset / 16;
        for (std::uint32_t index = first; index < first + count && index < host_samplers; ++index) {
            std::uint64_t serial = 0;
            bool console = false;
            if (!read_sampler(handle + std::uint64_t{index - first} * 16, serial, console) || s.sampler_serial[index] == serial) {
                continue;
            }
            // Con la descripción que dio el juego, de consola (27 palabras) o de PC (13).
            D3D12_SAMPLER_DESC sampler{};
            ViewDetail detail;
            std::uint32_t words[27] = {};
            if (view_detail(serial, detail) && (detail.description_bytes == 108 || detail.description_bytes == 52)) {
                std::memcpy(words, detail.description, detail.description_bytes);
                sampler = detail.description_bytes == 108 ? console_sampler(words) : plain_sampler(words);
                ++s.draw_notes["muestreadores del juego puestos"];
            } else {
                sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
                sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
                sampler.MaxLOD = D3D12_FLOAT32_MAX;
                sampler.MaxAnisotropy = 1;
                sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
                note(s, "muestreador sin descripción: uno por omisión (lineal, repetido)");
            }
            s.device->CreateSampler(&sampler, at(s.samplers, index, s.sampler_step));
            s.sampler_serial[index] = serial;
        }
        return offset;
    }
    if (s.mirrored_views_start == 0) {
        s.mirrored_views_start = heap.start;
    } else if (s.mirrored_views_start != heap.start) {
        note(s, "tabla de otro montón de vistas que el reflejado");
        return offset;
    }
    const std::uint32_t first = offset / 32;
    ++s.draw_notes["tablas de vistas miradas"];
    s.draw_notes["huecos de tablas de vistas mirados"] += count;
    for (std::uint32_t index = first; index < first + count && index < null_view_slot; ++index) {
        ViewSlot slot;
        if (!read_view(handle + std::uint64_t{index - first} * 32, slot)) {
            ++s.draw_notes["huecos de tabla sin una vista nuestra"];
            // Un hueco no puede dejar lo que hubiera: una vista vieja de un recurso ya
            // liberado, o un descriptor sin escribir, que la tarjeta leería igual.
            if (s.view_serial[index] != 0 || s.view_texture.count(index) != 0) {
                null_view(s, index);
                s.view_serial[index] = 0;
                s.view_texture.erase(index);
                s.view_written.erase(index);
                ++s.draw_notes["huecos de tabla puestos a nulo"];
            }
            continue;
        }
        if (s.view_serial[index] != slot.serial) {
            make_view(s, index, slot);
        }
        // Una textura que se va a leer tiene que estar en estado de lectura, salvo que
        // este mismo dibujo la tenga de destino.
        const auto textured = s.view_texture.find(index);
        if (textured != s.view_texture.end()) {
            bool is_target = binding.has_depth && textured->second == binding.depth.resource;
            for (std::uint32_t colour = 0; colour < binding.colours; ++colour) {
                is_target = is_target || binding.colour[colour].resource == textured->second;
            }
            const auto found = s.textures.find(textured->second);
            if (!is_target && found != s.textures.end()) {
                transition(s, found->second.resource.Get(), found->second.state,
                    s.view_written.count(index) != 0 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                    : found->second.depth ? D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE
                                          : D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
            }
        }
    }
    return offset;
}

// Los bytes del juego que empiezan en `address`, sin saber cuántos son: en su sitio no
// hace falta saberlo; si hay que copiar, lo más que se deje leer. `aligned`: tienen que
// empezar en un múltiplo de 256 (constantes).
bool view_open(State& s, std::uint64_t address, Place& place, bool aligned = false)
{
    for (const std::uint64_t size : {std::uint64_t{65536}, std::uint64_t{4096}, std::uint64_t{256}}) {
        if (aligned && address % 256 != 0 ? s.memory.copy(address, size, place) : s.memory.view(address, size, place)) {
            return !aligned || place.address % 256 == 0;
        }
    }
    return false;
}

// El búfer de escritura que recibe lo que los sombreadores apuntan para quien tradujo.
bool sink_ready(State& s)
{
    if (s.sink != nullptr) {
        return true;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = 4u << 20; // las marcas mayores piden 512 KiB
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return SUCCEEDED(s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&s.sink)));
}

// Pone en la raíz de la tarjeta lo que cada etapa espera. Falso si el dibujo no se
// puede hacer.
bool bind_stages(State& s, Binding& binding, const HostPipeline& pipeline, BindingSide& side, bool compute)
{
    ID3D12GraphicsCommandList* list = s.list.Get();
    for (const StageBinding& stage : pipeline.stages) {
        if (stage.user_data_parameter >= 0) {
            std::uint32_t values[256] = {};
            const std::uint32_t dwords = stage.user_data_dwords < 256 ? stage.user_data_dwords : 256;
            for (const UserData& data : stage.user_data) {
                if (data.index >= dwords || data.slot >= 64) {
                    continue;
                }
                const RootArgument& argument = side.arguments[data.slot];
                if (data.root == 0) {
                    if (argument.type == RootArgument::constants && data.dword < argument.dwords.size()) {
                        values[data.index] = argument.dwords[data.dword];
                    } else {
                        note(s, "el sombreador lee una constante que el juego no puso");
                    }
                } else if (data.root == 2) {
                    if (argument.type == RootArgument::table) {
                        values[data.index] = sync_table(s, binding, side, data.slot, argument.value);
                    } else {
                        note(s, "el sombreador lee una tabla que el juego no puso");
                    }
                } else if (data.root >= 6) {
                    note(s, "palabra propia del traductor, puesta a cero");
                } else {
                    note(s, "dato de usuario de otra clase, puesto a cero");
                }
            }
            if (compute) {
                list->SetComputeRoot32BitConstants(static_cast<UINT>(stage.user_data_parameter), dwords, values, 0);
            } else {
                list->SetGraphicsRoot32BitConstants(static_cast<UINT>(stage.user_data_parameter), dwords, values, 0);
            }
        }
        for (const auto& [slot, parameter] : stage.root_cbvs) {
            Place place;
            if (slot >= 64 || side.arguments[slot].type != RootArgument::view ||
                !view_open(s, side.arguments[slot].value, place, true)) {
                return note(s, "dibujo sin hacer: constantes por raíz que el juego no puso o ilegibles");
            }
            if (compute) {
                list->SetComputeRootConstantBufferView(parameter, place.address);
            } else {
                list->SetGraphicsRootConstantBufferView(parameter, place.address);
            }
        }
        for (const auto& [slot, parameter] : stage.root_srvs) {
            D3D12_GPU_VIRTUAL_ADDRESS address = 0;
            if (slot == slot_strides || slot == slot_table_strides) {
                if (!strides_ready(s)) {
                    return note(s, "dibujo sin hacer: no hay tabla de pasos");
                }
                address = s.strides->GetGPUVirtualAddress();
            } else if (slot == slot_memory || slot == slot_addresses) {
                return note(s, "dibujo sin hacer: pide el directorio de memoria del traductor");
            } else {
                Place place;
                if (slot >= 64 || side.arguments[slot].type != RootArgument::view ||
                    !view_open(s, side.arguments[slot].value, place)) {
                    return note(s, "dibujo sin hacer: búfer por raíz que el juego no puso o ilegible");
                }
                if (!place.in_place) {
                    note(s, "búfer por raíz copiado sin saber su tamaño (64 KiB como mucho)");
                }
                address = place.address;
            }
            if (compute) {
                list->SetComputeRootShaderResourceView(parameter, address);
            } else {
                list->SetGraphicsRootShaderResourceView(parameter, address);
            }
        }
        for (const auto& [slot, parameter] : stage.root_uavs) {
            // Desde la 250 son de quien tradujo (marcas, fallos de página, contadores):
            // van a un búfer propio que nadie lee. (De Jacob Szczepaniak,
            // tsssgoofy/lowtide-vi#5.)
            if (slot >= slot_nan) {
                if (!sink_ready(s)) {
                    return note(s, "dibujo sin hacer: no hay búfer para lo que apunta el traductor");
                }
                if (compute) {
                    list->SetComputeRootUnorderedAccessView(parameter, s.sink->GetGPUVirtualAddress());
                } else {
                    list->SetGraphicsRootUnorderedAccessView(parameter, s.sink->GetGPUVirtualAddress());
                }
                ++s.draw_notes["búfer de escritura del traductor puesto"];
                continue;
            }
            Place place;
            if (slot >= 64 || side.arguments[slot].type != RootArgument::view ||
                !s.memory.view(side.arguments[slot].value, 256, place, true)) {
                return note(s, "dibujo sin hacer: escribe por raíz en memoria que no está en un lote abierto");
            }
            if (compute) {
                list->SetComputeRootUnorderedAccessView(parameter, place.address);
            } else {
                list->SetGraphicsRootUnorderedAccessView(parameter, place.address);
            }
        }
    }
    return true;
}

constexpr std::uint64_t transient_cap = 256ull << 20;

// Si los búferes de paso se llenan, se envía lo grabado y se espera a la tarjeta: así
// se pueden volver a usar. Falso si la tarjeta ha dejado de funcionar.
bool make_room(State& s)
{
    if (s.memory.in_use() > transient_cap) {
        flush(s);
        ++s.draw_notes["envíos adelantados por llenarse los búferes de paso"];
    }
    return active();
}

// La pareja del destino de profundidad, crecida si hace falta: la consola deja dibujar
// en un color mayor que su profundidad y PC no.
Texture* depth_for(State& s, This title, std::uint32_t width, std::uint32_t height)
{
    Texture* texture = texture_for(s, title);
    if (texture == nullptr || !texture->depth || (texture->width >= width && texture->height >= height)) {
        return texture;
    }
    ResourceDescription description;
    if (!resource_describe(title, description)) {
        return texture;
    }
    flush(s); // puede haber órdenes pendientes que usan la pequeña
    if (!active()) {
        return nullptr;
    }
    s.texture_bytes -= texture->bytes;
    s.textures.erase(title);
    description.width = description.width > width ? description.width : width;
    description.height = description.height > height ? description.height : height;
    ++s.draw_notes["destinos de profundidad crecidos al tamaño del de color"];
    return texture_described(s, title, description);
}

// Lo común a un dibujo de vértices y a uno de mallas: la operación, los destinos, los
// visores y los montones. Nulo si el dibujo no se puede hacer.
const HostPipeline* begin_draw(State& s, Binding& binding, bool mesh)
{
    ++s.draws;
    if (s.views == nullptr) {
        note(s, "dibujo sin hacer: la tarjeta no dio los montones espejo");
        return nullptr;
    }
    if (binding.pipeline == nullptr) {
        note(s, "dibujo sin hacer: sin operación puesta");
        return nullptr;
    }
    if (!make_room(s)) {
        return nullptr;
    }
    if (binding.pipeline->stages[stage_compute] != nullptr || (binding.pipeline->stages[stage_mesh] != nullptr) != mesh) {
        note(s, mesh ? "dibujo de mallas sin hacer: la operación puesta no es de mallas"
                     : "dibujo sin hacer: la operación puesta no es de vértices");
        return nullptr;
    }
    // Una operación precompilada se crea para los destinos con que se usa: primero se
    // miran los destinos y después se pide la operación.
    const bool depth_wanted = uses_depth(*binding.pipeline);
    BoundTargets bound;
    ID3D12GraphicsCommandList* list = s.list.Get();

    // Destinos. Primero se miran todos (el de profundidad puede tener que crecer, y eso
    // envía lo pendiente); después se ponen.
    Texture* colour_textures[8] = {};
    for (std::uint32_t index = 0; index < binding.colours; ++index) {
        colour_textures[index] = binding.colour[index].resource != nullptr ? texture_for(s, binding.colour[index].resource) : nullptr;
        if (colour_textures[index] == nullptr || !colour_textures[index]->target) {
            note(s, "dibujo sin hacer: un destino de color sin pareja en la tarjeta");
            return nullptr;
        }
    }
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE colours[8];
    for (std::uint32_t index = 0; index < binding.colours; ++index) {
        std::uint32_t one_width = 0;
        std::uint32_t one_height = 0;
        colours[index] =
            target_view(s, *colour_textures[index], binding.colour[index], &one_width, &one_height, &bound.colour[index]);
        width = index == 0 || one_width < width ? one_width : width;
        height = index == 0 || one_height < height ? one_height : height;
    }
    bound.colours = binding.colours;
    if (binding.colours != 0) {
        bound.samples = colour_textures[0]->samples;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE depth{};
    bool has_depth = false;
    if (binding.has_depth) {
        // Si la operación no prueba ni escribe profundidad, una más pequeña que el
        // color se deja sin poner; si la usa, se hace crecer.
        const bool grow = depth_wanted && binding.colours != 0;
        Texture* texture = depth_for(s, binding.depth.resource, grow ? width : 0, grow ? height : 0);
        if (!active()) {
            return nullptr;
        }
        if (texture != nullptr && texture->depth &&
            (binding.colours == 0 || (texture->width >= width && texture->height >= height))) {
            transition(s, texture->resource.Get(), texture->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            depth = depth_view(s, *texture, binding.depth, &bound.depth);
            has_depth = true;
            width = width != 0 ? width : texture->width;
            height = height != 0 ? height : texture->height;
            if (binding.colours == 0) {
                bound.samples = texture->samples;
            }
        } else if (depth_wanted) {
            note(s, "dibujo sin hacer: el destino de profundidad no tiene pareja en la tarjeta");
            return nullptr;
        } else {
            note(s, "destino de profundidad menor que el de color, sin poner (la operación no lo usa)");
        }
    }
    if (binding.colours == 0 && !has_depth) {
        note(s, "dibujo sin hacer: sin destinos");
        return nullptr;
    }
    constexpr std::uint32_t console_rectangles = 17;
    bound.kind = binding.topology == D3D_PRIMITIVE_TOPOLOGY_POINTLIST ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                 : binding.topology == D3D_PRIMITIVE_TOPOLOGY_LINELIST || binding.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP ||
                           binding.topology == D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ ||
                           binding.topology == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ
                       ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                       : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    bound.rectangles = binding.topology == console_rectangles;
    const HostPipeline* pipeline = pipeline_for(s, binding.pipeline, bound);
    if (pipeline == nullptr) {
        note(s, "dibujo sin hacer: su operación no está (creándose o rechazada)");
        return nullptr;
    }
    for (std::uint32_t index = 0; index < binding.colours; ++index) {
        transition(s, colour_textures[index]->resource.Get(), colour_textures[index]->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    list->OMSetRenderTargets(binding.colours, binding.colours != 0 ? colours : nullptr, FALSE, has_depth ? &depth : nullptr);
    if (!binding.viewports.empty()) {
        list->RSSetViewports(static_cast<UINT>(binding.viewports.size()), binding.viewports.data());
    } else {
        const D3D12_VIEWPORT whole{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
        list->RSSetViewports(1, &whole);
    }
    if (!binding.scissors.empty()) {
        list->RSSetScissorRects(static_cast<UINT>(binding.scissors.size()), binding.scissors.data());
    } else {
        const D3D12_RECT whole{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        list->RSSetScissorRects(1, &whole);
    }
    list->OMSetBlendFactor(binding.blend);
    list->OMSetStencilRef(binding.stencil);

    ID3D12DescriptorHeap* heaps[2] = {s.views.Get(), s.samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetPipelineState(pipeline->state.Get());
    list->SetGraphicsRootSignature(pipeline->root.Get());
    return pipeline;
}

// La topología y los búferes de vértices y de índices de un dibujo de vértices.
bool input_assembly(State& s, Binding& binding, const HostPipeline& pipeline, bool indexed)
{
    ID3D12GraphicsCommandList* list = s.list.Get();
    // Las topologías de la consola que PC no tiene (rectángulos de tres vértices) se
    // dibujan como triángulos: falta la mitad de cada rectángulo hasta que haya una
    // etapa que lo complete.
    D3D_PRIMITIVE_TOPOLOGY topology = static_cast<D3D_PRIMITIVE_TOPOLOGY>(binding.topology);
    if (pipeline.rectangles || pipeline.completes_rectangles || binding.topology == 0 ||
        (binding.topology > 13 && binding.topology < 33)) {
        topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        if (pipeline.rectangles) {
            note(s, "rectángulos de consola dibujados como triángulos (la mitad de cada uno)");
        } else if (pipeline.completes_rectangles) {
            ++s.draw_notes["rectángulos de consola dibujados enteros"];
        }
    }
    list->IASetPrimitiveTopology(topology);

    D3D12_VERTEX_BUFFER_VIEW vertices[32] = {};
    for (std::uint32_t slot = 0; slot < binding.vertex_slots; ++slot) {
        const VertexView& from = binding.vertex[slot];
        Place place;
        if (from.address != 0 && from.bytes != 0 && s.memory.view(from.address, from.bytes, place)) {
            vertices[slot] = D3D12_VERTEX_BUFFER_VIEW{place.address, from.bytes, from.stride};
        } else if (from.address != 0) {
            note(s, "búfer de vértices ilegible");
        }
    }
    if (binding.vertex_slots != 0) {
        list->IASetVertexBuffers(0, binding.vertex_slots, vertices);
    }
    if (indexed) {
        Place place;
        if (binding.index_address == 0 || binding.index_bytes == 0 ||
            !s.memory.view(binding.index_address, binding.index_bytes, place)) {
            return note(s, "dibujo sin hacer: sin búfer de índices");
        }
        const D3D12_INDEX_BUFFER_VIEW indices{place.address, binding.index_bytes, static_cast<DXGI_FORMAT>(binding.index_format)};
        list->IASetIndexBuffer(&indices);
    }
    return true;
}

bool do_draw(State& s, Binding& binding, const std::uint32_t* arguments, bool indexed)
{
    const HostPipeline* pipeline = begin_draw(s, binding, false);
    if (pipeline == nullptr || !input_assembly(s, binding, *pipeline, indexed) ||
        !bind_stages(s, binding, *pipeline, binding.graphics, false)) {
        return false;
    }
    if (indexed) {
        s.list->DrawIndexedInstanced(arguments[0], arguments[1], arguments[2], static_cast<INT>(arguments[3]), arguments[4]);
    } else {
        s.list->DrawInstanced(arguments[0], arguments[1], arguments[2], arguments[3]);
    }
    s.pending = true;
    ++s.draws_done;
    return true;
}

// Un dibujo de mallas: los programas del juego cuentan sus grupos solo en x.
bool do_mesh(State& s, Binding& binding, std::uint32_t groups)
{
    if (s.mesh_list == nullptr) {
        ++s.draws;
        return note(s, s.no_mesh ? "dibujo de mallas sin hacer: apagados con LOWTIDE_NO_MESH=1" : "dibujo de mallas sin hacer: este Direct3D no los tiene");
    }
    const HostPipeline* pipeline = begin_draw(s, binding, true);
    if (pipeline == nullptr || !bind_stages(s, binding, *pipeline, binding.graphics, false)) {
        return false;
    }
    s.mesh_list->DispatchMesh(groups, 1, 1);
    s.pending = true;
    ++s.draws_done;
    ++s.draw_notes["dibujos de mallas hechos"];
    return true;
}

// Lo común a un cálculo: la operación, los montones y lo que espera su sombreador.
const HostPipeline* begin_compute(State& s, Binding& binding)
{
    ++s.dispatches;
    if (s.views == nullptr || binding.pipeline == nullptr) {
        note(s, "cálculo sin hacer: sin montones espejo o sin operación puesta");
        return nullptr;
    }
    if (!make_room(s)) {
        return nullptr;
    }
    const HostPipeline* pipeline = pipeline_for(s, binding.pipeline, BoundTargets{});
    if (pipeline == nullptr) {
        note(s, "cálculo sin hacer: su operación no está (creándose o rechazada)");
        return nullptr;
    }
    if (!pipeline->compute) {
        note(s, "cálculo sin hacer: la operación puesta no es de cálculo");
        return nullptr;
    }
    ID3D12GraphicsCommandList* list = s.list.Get();
    ID3D12DescriptorHeap* heaps[2] = {s.views.Get(), s.samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetPipelineState(pipeline->state.Get());
    list->SetComputeRootSignature(pipeline->root.Get());
    if (!bind_stages(s, binding, *pipeline, binding.compute, true)) {
        return nullptr;
    }
    // Lo que escribió el cálculo anterior tiene que estar escrito antes de este.
    D3D12_RESOURCE_BARRIER written{};
    written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    list->ResourceBarrier(1, &written);
    return pipeline;
}

bool do_dispatch(State& s, Binding& binding, const std::uint32_t* groups)
{
    if (begin_compute(s, binding) == nullptr) {
        return false;
    }
    s.list->Dispatch(groups[0], groups[1], groups[2]);
    s.pending = true;
    ++s.dispatches_done;
    return true;
}

// Órdenes cuyos argumentos están en memoria del juego: la tarjeta los lee donde están.
// Los escribe casi siempre un cálculo anterior del mismo envío, así que una copia desde
// el procesador llegaría atrasada: fuera de un lote abierto no se hacen.
bool do_indirect(State& s, Binding& binding, const Op& op, std::uint32_t most)
{
    enum : std::uint32_t { draw, draw_indexed, dispatch, mesh = 10, dispatch_single = 105 };
    const std::uint32_t kind = op.a == dispatch_single ? static_cast<std::uint32_t>(dispatch) : op.a;
    const std::uint32_t stride = static_cast<std::uint32_t>(op.c);
    if ((kind > dispatch && kind != mesh) || stride == 0 || most == 0) {
        return note(s, "órdenes indirectas sin hacer: de una clase que no se conoce");
    }
    auto& signature = s.signatures[{kind, stride}];
    if (signature == nullptr) {
        D3D12_INDIRECT_ARGUMENT_DESC argument{};
        argument.Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(kind);
        D3D12_COMMAND_SIGNATURE_DESC description{};
        description.ByteStride = stride;
        description.NumArgumentDescs = 1;
        description.pArgumentDescs = &argument;
        if (FAILED(s.device->CreateCommandSignature(&description, nullptr, IID_PPV_ARGS(&signature)))) {
            return note(s, "órdenes indirectas sin hacer: la tarjeta no admite su firma");
        }
    }
    Place arguments;
    if (!s.memory.view(op.b, std::uint64_t{most} * stride, arguments) || !arguments.in_place) {
        if (kind == dispatch) {
            ++s.dispatches;
        } else {
            ++s.draws;
        }
        return note(s, "órdenes indirectas sin hacer: sus argumentos no están en un lote abierto");
    }
    if (kind == dispatch) {
        if (begin_compute(s, binding) == nullptr) {
            return false;
        }
        ++s.dispatches_done;
    } else if (kind == mesh) {
        if (s.mesh_list == nullptr) {
            ++s.draws;
            return note(s, s.no_mesh ? "dibujo de mallas sin hacer: apagados con LOWTIDE_NO_MESH=1" : "dibujo de mallas sin hacer: este Direct3D no los tiene");
        }
        const HostPipeline* pipeline = begin_draw(s, binding, true);
        if (pipeline == nullptr || !bind_stages(s, binding, *pipeline, binding.graphics, false)) {
            return false;
        }
        ++s.draws_done;
    } else {
        const HostPipeline* pipeline = begin_draw(s, binding, false);
        if (pipeline == nullptr || !input_assembly(s, binding, *pipeline, kind == draw_indexed) ||
            !bind_stages(s, binding, *pipeline, binding.graphics, false)) {
            return false;
        }
        ++s.draws_done;
    }
    s.list->ExecuteIndirect(signature.Get(), most, arguments.buffer, arguments.offset, nullptr, 0);
    s.pending = true;
    ++s.draw_notes["órdenes indirectas hechas, leyendo sus argumentos en su sitio"];
    return true;
}

// Copia de bytes entre memoria del juego, hecha por la tarjeta en su sitio.
void copy_buffer(State& s, std::uint64_t to_address, std::uint64_t from_address, std::uint64_t bytes)
{
    Place to;
    Place from;
    if (bytes == 0 || !s.memory.view(to_address, bytes, to, true)) {
        note(s, "copia entre búferes sin hacer: el destino no está en un lote abierto");
        return;
    }
    if (!make_room(s) || !s.memory.view(from_address, bytes, from)) {
        note(s, "copia entre búferes sin hacer: el origen no se deja leer");
        return;
    }
    // El búfer de escritura del lote vive en estado de escritura por vistas: se pasa a
    // destino de copia y vuelve.
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    transition(s, to.buffer, state, D3D12_RESOURCE_STATE_COPY_DEST);
    s.list->CopyBufferRegion(to.buffer, to.offset, from.buffer, from.offset, bytes);
    transition(s, to.buffer, state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    s.pending = true;
    ++s.draw_notes["copias entre búferes hechas por la tarjeta"];
}

// Copia de un recurso entero en otro.
void copy_resource(State& s, This to_title, This from_title)
{
    ResourceDescription to_description;
    ResourceDescription from_description;
    if (!resource_describe(to_title, to_description) || !resource_describe(from_title, from_description)) {
        return;
    }
    const bool to_buffer = to_description.dimension == resource_dimension::buffer;
    const bool from_buffer = from_description.dimension == resource_dimension::buffer;
    if (to_buffer && from_buffer) {
        const std::uint64_t bytes = to_description.width < from_description.width ? to_description.width : from_description.width;
        copy_buffer(s, resource_address(to_title), resource_address(from_title), bytes);
        return;
    }
    Texture* to = to_buffer ? nullptr : texture_for(s, to_title);
    Texture* from = from_buffer ? nullptr : texture_with_contents(s, from_title);
    if (to == nullptr || from == nullptr || to == from || to->format != from->format || to->width != from->width ||
        to->height != from->height || to->mips != from->mips || to->depth_or_layers != from->depth_or_layers ||
        to->samples != from->samples) {
        note(s, "copia entre texturas sin hacer: sin pareja o de formas distintas");
        return;
    }
    transition(s, from->resource.Get(), from->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(s, to->resource.Get(), to->state, D3D12_RESOURCE_STATE_COPY_DEST);
    s.list->CopyResource(to->resource.Get(), from->resource.Get());
    to->filled = true;
    s.pending = true;
    ++s.draw_notes["copias entre texturas hechas por la tarjeta"];
}

void clear_colour(State& s, const Op& op, const TargetRef& ref)
{
    Texture* texture = texture_for(s, ref.resource);
    if (texture == nullptr || !texture->target || s.target_views == nullptr) {
        ++s.clears_skipped;
        return;
    }
    transition(s, texture->resource.Get(), texture->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    s.list->ClearRenderTargetView(target_view(s, *texture, ref), op.colour, 0, nullptr);
    s.pending = true;
    std::memcpy(texture->last_clear, op.colour, sizeof(texture->last_clear));
    texture->cleared = true;
    ++s.clears;
}

void clear_depth(State& s, const Op& op, const TargetRef& ref)
{
    Texture* texture = texture_for(s, ref.resource);
    if (texture == nullptr || !texture->depth || s.depth_views == nullptr) {
        note(s, "borrado de profundidad sin pareja en la tarjeta");
        return;
    }
    transition(s, texture->resource.Get(), texture->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    const D3D12_CPU_DESCRIPTOR_HANDLE view = depth_view(s, *texture, ref);
    const bool has_stencil = depth_view_format(texture->format) == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                             depth_view_format(texture->format) == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    const D3D12_CLEAR_FLAGS flags = static_cast<D3D12_CLEAR_FLAGS>(op.a & (has_stencil ? 3u : 1u));
    if (flags == 0) {
        return;
    }
    s.list->ClearDepthStencilView(view, flags, op.colour[0], static_cast<UINT8>(op.b), 0, nullptr);
    s.pending = true;
    ++s.draw_notes["borrados de profundidad hechos"];
}

void set_argument(BindingSide& side, const Recording& recording, const Op& op, RootArgument::Type type)
{
    if (op.a >= 64) {
        return;
    }
    RootArgument& argument = side.arguments[op.a];
    if (type == RootArgument::constants) {
        // Las palabras se ponen a partir de la que dice `b`, sin tocar las demás.
        if (argument.type != RootArgument::constants) {
            argument.dwords.clear();
        }
        argument.type = RootArgument::constants;
        const std::size_t first = static_cast<std::size_t>(op.b);
        const std::size_t count = op.data_bytes / 4;
        if (argument.dwords.size() < first + count) {
            argument.dwords.resize(first + count, 0);
        }
        std::memcpy(argument.dwords.data() + first, recording.data.data() + op.data_at, count * 4);
        return;
    }
    argument.type = type;
    argument.value = op.b;
}

} // namespace

bool draw_start(State& s)
{
    D3D12_DESCRIPTOR_HEAP_DESC views{};
    views.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    views.NumDescriptors = host_views;
    views.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    D3D12_DESCRIPTOR_HEAP_DESC samplers{};
    samplers.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    samplers.NumDescriptors = host_samplers;
    samplers.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    D3D12_DESCRIPTOR_HEAP_DESC targets{};
    targets.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    targets.NumDescriptors = target_ring;
    D3D12_DESCRIPTOR_HEAP_DESC depths{};
    depths.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    depths.NumDescriptors = depth_ring;
    if (FAILED(s.device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&s.views))) ||
        FAILED(s.device->CreateDescriptorHeap(&samplers, IID_PPV_ARGS(&s.samplers))) ||
        FAILED(s.device->CreateDescriptorHeap(&targets, IID_PPV_ARGS(&s.target_views))) ||
        FAILED(s.device->CreateDescriptorHeap(&depths, IID_PPV_ARGS(&s.depth_views)))) {
        draw_stop(s);
        return false;
    }
    s.view_step = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    s.sampler_step = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    s.target_step = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    s.depth_step = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    s.view_serial.assign(host_views, 0);
    s.sampler_serial.assign(host_samplers, 0);
    wchar_t no_mesh[8] = {};
    s.no_mesh = GetEnvironmentVariableW(L"LOWTIDE_NO_MESH", no_mesh, 8) != 0 && no_mesh[0] == L'1';
    if (!s.no_mesh) {
        s.list.As(&s.mesh_list); // nulo si este Direct3D no tiene dibujos de mallas
    }
    // Todo el espejo empieza en nulo: ninguna posición se lee sin haberse escrito.
    for (std::uint32_t index = 0; index < host_views; ++index) {
        null_view(s, index);
    }
    return true;
}

void draw_stop(State& s)
{
    s.strides.Reset();
    s.strides_mapped = nullptr;
    s.views.Reset();
    s.samplers.Reset();
    s.target_views.Reset();
    s.depth_views.Reset();
    s.view_serial.clear();
    s.sampler_serial.clear();
    s.view_texture.clear();
    s.view_written.clear();
    s.signatures.clear();
    s.sink.Reset();
    s.mesh_list.Reset();
    s.mirrored_views_start = 0;
    s.mirrored_samplers_start = 0;
}

void apply(State& s, Binding& binding, const Recording& recording, const Op& op)
{
    const std::uint8_t* data = recording.data.data() + op.data_at;
    switch (op.kind) {
    case OpKind::clear_colour:
    case OpKind::clear_depth: {
        TargetRef ref;
        if (op.data_bytes >= sizeof(ref)) {
            std::memcpy(&ref, data, sizeof(ref));
        } else {
            ref.resource = op.resource;
            ref.view_format = op.view_format;
        }
        if (op.kind == OpKind::clear_colour) {
            clear_colour(s, op, ref);
        } else {
            clear_depth(s, op, ref);
        }
        break;
    }
    case OpKind::heaps:
        for (std::uint32_t index = 0; index < op.data_bytes / sizeof(HeapSpan); ++index) {
            HeapSpan span;
            std::memcpy(&span, data + index * sizeof(HeapSpan), sizeof(span));
            (span.kind == 1 ? binding.samplers : binding.views) = span;
        }
        break;
    case OpKind::graphics_root:
        binding.graphics.root = op.root;
        break;
    case OpKind::compute_root:
        binding.compute.root = op.root;
        break;
    case OpKind::graphics_table:
        set_argument(binding.graphics, recording, op, RootArgument::table);
        break;
    case OpKind::compute_table:
        set_argument(binding.compute, recording, op, RootArgument::table);
        break;
    case OpKind::graphics_constants:
        set_argument(binding.graphics, recording, op, RootArgument::constants);
        break;
    case OpKind::compute_constants:
        set_argument(binding.compute, recording, op, RootArgument::constants);
        break;
    case OpKind::graphics_view:
        set_argument(binding.graphics, recording, op, RootArgument::view);
        break;
    case OpKind::compute_view:
        set_argument(binding.compute, recording, op, RootArgument::view);
        break;
    case OpKind::topology:
        binding.topology = op.a;
        break;
    case OpKind::viewports:
        binding.viewports.resize(op.data_bytes / sizeof(D3D12_VIEWPORT));
        std::memcpy(binding.viewports.data(), data, binding.viewports.size() * sizeof(D3D12_VIEWPORT));
        break;
    case OpKind::scissors:
        binding.scissors.resize(op.data_bytes / sizeof(D3D12_RECT));
        std::memcpy(binding.scissors.data(), data, binding.scissors.size() * sizeof(D3D12_RECT));
        break;
    case OpKind::blend_factor:
        std::memcpy(binding.blend, op.colour, sizeof(binding.blend));
        break;
    case OpKind::stencil_ref:
        binding.stencil = op.a;
        break;
    case OpKind::index_buffer:
        binding.index_address = op.b;
        binding.index_bytes = op.a;
        binding.index_format = static_cast<std::uint32_t>(op.c);
        break;
    case OpKind::vertex_buffers: {
        const std::uint32_t count = op.data_bytes != 0 ? op.data_bytes / sizeof(VertexView) : static_cast<std::uint32_t>(op.b);
        for (std::uint32_t index = 0; index < count && op.a + index < 32; ++index) {
            VertexView view;
            if (op.data_bytes != 0) {
                std::memcpy(&view, data + index * sizeof(VertexView), sizeof(view));
            }
            binding.vertex[op.a + index] = view;
            if (op.a + index + 1 > binding.vertex_slots) {
                binding.vertex_slots = op.a + index + 1;
            }
        }
        break;
    }
    case OpKind::targets:
        binding.colours = op.a < 8 ? op.a : 8;
        std::memcpy(binding.colour, data, binding.colours * sizeof(TargetRef));
        binding.has_depth = op.b != 0 && op.data_bytes >= (std::size_t{op.a} + 1) * sizeof(TargetRef);
        if (binding.has_depth) {
            std::memcpy(&binding.depth, data + std::size_t{op.a} * sizeof(TargetRef), sizeof(TargetRef));
        }
        break;
    case OpKind::draw:
    case OpKind::draw_indexed: {
        std::uint32_t arguments[5] = {};
        std::memcpy(arguments, data, op.data_bytes < sizeof(arguments) ? op.data_bytes : sizeof(arguments));
        do_draw(s, binding, arguments, op.kind == OpKind::draw_indexed);
        break;
    }
    case OpKind::dispatch: {
        std::uint32_t groups[3] = {};
        std::memcpy(groups, data, op.data_bytes < sizeof(groups) ? op.data_bytes : sizeof(groups));
        do_dispatch(s, binding, groups);
        break;
    }
    case OpKind::draw_mesh: {
        std::uint32_t groups = 0;
        std::memcpy(&groups, data, op.data_bytes < sizeof(groups) ? op.data_bytes : sizeof(groups));
        do_mesh(s, binding, groups);
        break;
    }
    case OpKind::indirect: {
        std::uint32_t most = 0;
        std::memcpy(&most, data, op.data_bytes < sizeof(most) ? op.data_bytes : sizeof(most));
        do_indirect(s, binding, op, most);
        break;
    }
    case OpKind::copy_buffer: {
        std::uint64_t bytes = 0;
        std::memcpy(&bytes, data, op.data_bytes < sizeof(bytes) ? op.data_bytes : sizeof(bytes));
        copy_buffer(s, op.b, op.c, bytes);
        break;
    }
    case OpKind::copy_texture:
        copy_resource(s, op.resource, reinterpret_cast<This>(op.b));
        break;
    case OpKind::upscale: {
        // La ampliación que el juego pide a su reescalador: por ahora, la parte dibujada
        // de la imagen pequeña estirada al destino.
        std::uint32_t sizes[4] = {};
        std::memcpy(sizes, data, op.data_bytes < sizeof(sizes) ? op.data_bytes : sizeof(sizes));
        Texture* from = texture_for(s, reinterpret_cast<This>(op.b));
        Texture* to = texture_for(s, op.resource);
        if (from == nullptr || from->width == 0 || from->height == 0) {
            note(s, "ampliación sin hacer: la imagen de origen no tiene pareja en la tarjeta");
            break;
        }
        if (to == nullptr) {
            ResourceDescription wanted{};
            static int shown = 0;
            if (resource_describe(op.resource, wanted) && shown++ < 3) {
                std::printf("diagnóstico: destino de la ampliación sin pareja: dimensión %u, %llu x %u x %u, %u niveles, formato %u, "
                            "indicadores %#x\n",
                    wanted.dimension, static_cast<unsigned long long>(wanted.width), wanted.height, wanted.depth_or_array_size,
                    wanted.mip_levels, wanted.format, wanted.flags);
            }
            note(s, "ampliación sin hacer: el destino no tiene pareja en la tarjeta");
            break;
        }
        const float part_x = sizes[0] != 0 && sizes[0] < from->width ? static_cast<float>(sizes[0]) / static_cast<float>(from->width) : 1.0f;
        const float part_y = sizes[1] != 0 && sizes[1] < from->height ? static_cast<float>(sizes[1]) / static_cast<float>(from->height) : 1.0f;
        if (stretch(s, *from, *to, part_x, part_y)) {
            ++s.draw_notes["ampliaciones hechas (simple, lineal)"];
        } else {
            note(s, "ampliación sin hacer: en el destino no se puede dibujar");
        }
        break;
    }
    default:
        break;
    }
}

std::vector<std::string> draw_summary(const State& s)
{
    std::vector<std::string> out;
    if (s.draws + s.dispatches == 0) {
        return out;
    }
    out.push_back("tarjeta, dibujos: " + std::to_string(s.draws_done) + " hechos de " + std::to_string(s.draws) +
                  " pedidos; cálculos: " + std::to_string(s.dispatches_done) + " hechos de " + std::to_string(s.dispatches) +
                  " pedidos");
    for (const auto& [what, count] : s.draw_notes) {
        out.push_back("tarjeta, " + what + ": " + std::to_string(count));
    }
    return out;
}

// A texture is brought over the first time it is read, but the game may keep writing to
// its memory: a font's glyphs, for example, arrive later. Every `refresh_every` frames the
// memory of each game resource texture that is not a target is digested and, if it
// changed, brought over again. Placed textures are skipped: their key is an address, not
// a resource, and they are already brought over each time a view of them is written.
void refresh_textures(State& s)
{
    for (auto& [title, texture] : s.textures) {
        if (texture.target || texture.depth || texture.placed || !texture.filled) {
            continue;
        }
        ResourceDescription description;
        if (!resource_describe(title, description)) {
            continue;
        }
        const std::uint64_t address = resource_address(title);
        const std::uint64_t now = texture_digest(address, description);
        if (now == texture.contents) {
            continue;
        }
        texture.contents = now;
        fill(s, address, description, texture);
        transition(s, texture.resource.Get(), texture.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        ++s.draw_notes["textures brought over again because their memory changed"];
    }
}

} // namespace internal

} // namespace lt::graphics::host
