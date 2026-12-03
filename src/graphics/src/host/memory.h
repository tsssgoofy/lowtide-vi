// La memoria del juego vista por la tarjeta.
//
// En la consola el procesador y la tarjeta comparten una sola memoria: el juego escribe
// sus búferes (constantes, vértices, índices, tablas) donde quiere y los nombra por su
// dirección. Aquí hay dos caminos para que la tarjeta lea esos bytes:
//
// - en su sitio: la memoria del juego que está en lotes de páginas se abre, el lote
//   entero, como un montón de Direct3D 12 con un búfer encima. La tarjeta lee y escribe
//   los mismos bytes que el juego; nada se copia, nada se vigila, y lo que el juego
//   escriba después lo ve la tarjeta sin que nadie avise. Medido en una RTX 2080 SUPER:
//   abrir un lote fija su memoria en la RAM de golpe (2 GiB en 230 ms);
// - copia pasajera: lo que no está en un lote abierto (o no va seguido dentro de él) se
//   copia a un búfer de subida que dura hasta que la tarjeta termina lo enviado. Se
//   cuenta aparte: es lo que queda por pasar al primer camino.
#pragma once

#include <cstdint>
#include <map>
#include <tuple>
#include <utility>
#include <string>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

namespace lt::graphics::host {

// Dónde cae una dirección del juego dentro de un lote de páginas (lo sabe la capa de
// consola; el anfitrión la conecta).
struct Located {
    std::uint64_t lot = 0;
    void* base = nullptr; // una vista del lote entero, que vive hasta el final
    std::uint64_t lot_bytes = 0;
    std::uint64_t offset = 0;
    std::uint64_t run = 0;
    bool openable = false;
};
using Locator = bool (*)(std::uint64_t address, Located& out);
void set_locator(Locator locator);

// Unos bytes del juego tal como los ve la tarjeta.
struct Place {
    ID3D12Resource* buffer = nullptr;
    std::uint64_t offset = 0;
    D3D12_GPU_VIRTUAL_ADDRESS address = 0;
    bool in_place = false;
};

class CardMemory {
public:
    void start(ID3D12Device* device);
    void stop();

    // Los bytes [address, address + size) del juego. Falso si no son legibles.
    // `writable`: para que la tarjeta escriba en ellos. Solo vale en su sitio (una copia
    // no devolvería nada al juego), sobre un segundo búfer del mismo lote que está
    // siempre en estado de escritura: así un mismo cálculo lee de una parte del lote y
    // escribe en otra sin que un solo recurso tenga que estar en dos estados a la vez.
    // `multiple`: lo que mide un elemento de quien va a mirar. Direct3D solo deja mirar
    // un búfer por elementos enteros desde su principio, y el principio del lote casi
    // nunca cae a un número entero de elementos de la dirección pedida: entonces se
    // mira por otro búfer colocado sobre el mismo lote que empieza más adelante, en el
    // múltiplo de 64 KiB que sí cuadra. Si no lo hay, de lectura se copia.
    bool view(std::uint64_t address, std::uint64_t size, Place& out, bool writable = false, std::uint64_t multiple = 1);
    // Bytes de búferes de paso repartidos desde la última vez que la tarjeta terminó.
    std::uint64_t in_use() const;
    // Lo mismo, pero siempre por copia: para lo que Direct3D de PC no admite en su
    // sitio (las constantes tienen que empezar en un múltiplo de 256 y el juego, que
    // viene de una consola sin esa regla, las pone donde quiere).
    // `multiple`: la copia empieza en un múltiplo de ese número de bytes dentro de su
    // búfer (lo que pide una vista de elementos de ese tamaño).
    bool copy(std::uint64_t address, std::uint64_t size, Place& out, std::uint64_t multiple = 1);
    // Cuántos bytes desde `address` se pueden leer en su sitio: seguidos, en orden y en
    // un lote que se puede abrir. 0 si la dirección no está en ninguno.
    std::uint64_t contiguous(std::uint64_t address) const;
    // Lo que una copia pasajera mueve de una vez sin que se note. Más que esto, copiado
    // otra vez en cada envío, deja al juego esperando a la tarjeta hasta que su vigilante
    // lo da por colgado.
    static constexpr std::uint64_t large_copy = std::uint64_t{64} << 20;
    // Sitio pasajero para bytes nuestros (tablas auxiliares, constantes compuestas).
    bool scratch(std::uint64_t size, Place& out, void*& mapped);
    // La tarjeta ha terminado todo lo enviado: las copias pasajeras se pueden reutilizar.
    void finished();

    std::vector<std::string> summary() const;

private:
    struct Lot {
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        D3D12_GPU_VIRTUAL_ADDRESS address = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> writable; // el mismo lote, para escribir
        D3D12_GPU_VIRTUAL_ADDRESS writable_address = 0;
        bool writable_failed = false;
        // Búferes sobre el mismo lote que empiezan más adelante: (dónde, si es de
        // escritura) y el búfer; nulo si la tarjeta no lo dio.
        std::map<std::pair<std::uint64_t, bool>, Microsoft::WRL::ComPtr<ID3D12Resource>> later;
        bool failed = false;
    };
    struct Block {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        std::uint8_t* mapped = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS address = 0;
        std::uint64_t size = 0;
    };

    Lot* lot_for(const Located& where);
    // El búfer del lote que empieza en `start` (múltiplo de 64 KiB); nulo si no se puede.
    ID3D12Resource* later_buffer(Lot& lot, std::uint64_t start, bool writable);
    bool take(std::uint64_t size, Place& out, void*& mapped);

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12Device3> device3_;
    std::map<std::uint64_t, Lot> lots_;
    std::vector<Block> blocks_;
    std::size_t block_ = 0;      // el bloque del que se está repartiendo
    std::uint64_t block_used_ = 0;

    std::uint64_t lots_opened_ = 0;
    std::uint64_t lots_failed_ = 0;
    std::uint64_t lot_bytes_ = 0;
    double lot_ms_ = 0;
    std::uint64_t views_in_place_ = 0;
    std::uint64_t bytes_in_place_ = 0;
    std::uint64_t views_copied_ = 0;
    std::uint64_t bytes_copied_ = 0;
    std::uint64_t views_unreadable_ = 0;
    std::uint64_t views_written_ = 0;
    // Lo ya copiado desde la última vez que la tarjeta terminó: (dirección, tamaño,
    // múltiplo) y dónde quedó. Lo que se graba se reproduce de una vez, así que una
    // segunda copia de los mismos bytes en el mismo envío sería la misma.
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, Place> copies_;
    std::uint64_t copies_reused_ = 0;
    std::uint64_t views_shifted_ = 0; // en su sitio gracias a un búfer que empieza más adelante
    // De lo copiado por no estar en un lote: veces y bytes por tramo de 256 MiB.
    std::map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> outside_;
    std::uint64_t writes_refused_ = 0; // escrituras pedidas sobre memoria que no está en un lote abierto
    std::uint64_t copied_no_lot_ = 0;      // la dirección no está en ningún lote
    std::uint64_t copied_not_openable_ = 0; // el lote no se pudo abrir
    std::uint64_t copied_split_ = 0;        // en el lote, pero no va seguido
    std::uint64_t copied_unaligned_ = 0;    // legible en su sitio, pero mal alineada para PC
    std::uint64_t large_copies_ = 0;        // copias de más de `large_copy` bytes
    std::uint64_t large_copy_bytes_ = 0;
    std::uint64_t largest_copy_ = 0;
    std::uint64_t block_bytes_ = 0;
};

} // namespace lt::graphics::host
