// Señales: el número con el que el juego sabe hasta dónde ha llegado la tarjeta.
//
// El juego también lee el valor directamente de la memoria, en la dirección que le da la
// propia señal. Comprobado contra `crates/victory-gpu/src/fence.rs` de la capa de
// referencia.
#include "fence.h"

#include <mutex>
#include <unordered_map>
#include <vector>

namespace lt::graphics {

namespace {

struct Waiter {
    std::uint64_t value;
    HANDLE event;
};

struct Fence;

// Dónde vive el valor de cada señal: el juego graba en sus listas escrituras de la
// tarjeta en esa dirección (la que le da `card_address`), y quien espera con un evento
// tiene que enterarse igual que con `signal`.
std::mutex& registry_mutex()
{
    static std::mutex mutex;
    return mutex;
}
std::unordered_map<std::uint64_t, Fence*>& registry()
{
    static std::unordered_map<std::uint64_t, Fence*> by_address;
    return by_address;
}

struct Fence {
    Object object;
    std::atomic<std::uint64_t> value{0};
    std::uint32_t flags = 0;
    std::mutex mutex;
    std::vector<Waiter> waiters;

    ~Fence()
    {
        const std::lock_guard<std::mutex> lock(registry_mutex());
        registry().erase(reinterpret_cast<std::uint64_t>(&value));
    }
};
static_assert(offsetof(Fence, value) == 0x10);

Fence& fence_of(This self)
{
    return *reinterpret_cast<Fence*>(self);
}

std::uint64_t WINAPI completed(This self)
{
    tally(Kind::fence, 8);
    return fence_of(self).value.load(std::memory_order_acquire);
}

// Avisa por un evento cuando la señal llegue al valor. Sin evento, espera aquí.
HRESULT WINAPI set_event_on_completion(This self, std::uint64_t value, HANDLE event)
{
    tally(Kind::fence, 9);
    Fence& fence = fence_of(self);
    {
        const std::lock_guard<std::mutex> lock(fence.mutex);
        if (fence.value.load(std::memory_order_acquire) >= value) {
            if (event != nullptr) {
                SetEvent(event);
            }
            return S_OK;
        }
        if (event != nullptr) {
            fence.waiters.push_back(Waiter{value, event});
            return S_OK;
        }
    }
    // Espera sin evento: hasta que otro hilo la señale. Aquí no hay tarjeta que tarde,
    // así que si en un cuarto de segundo no ha llegado se da por cumplida y se cuenta.
    const ULONGLONG deadline = GetTickCount64() + 250;
    for (;;) {
        std::uint64_t current = fence.value.load(std::memory_order_acquire);
        if (current >= value) {
            return S_OK;
        }
        if (GetTickCount64() >= deadline) {
            break;
        }
        WaitOnAddress(&fence.value, &current, sizeof(current), 10);
    }
    counters().fence_waits_expired.fetch_add(1, std::memory_order_relaxed);
    fence_set(self, value);
    return S_OK;
}

HRESULT WINAPI signal(This self, std::uint64_t value)
{
    tally(Kind::fence, 10);
    fence_set(self, value);
    return S_OK;
}

std::uint32_t WINAPI creation_flags(This self)
{
    return fence_of(self).flags;
}

// Dónde vive el valor: las direcciones de la tarjeta son las del procesador.
std::uint64_t WINAPI card_address(This self)
{
    tally(Kind::fence, 12);
    return reinterpret_cast<std::uint64_t>(&fence_of(self).value);
}

const Table& table()
{
    static const Table built = [] {
        Table made = missing_table<Kind::fence>();
        fill_object_methods(made);
        made[0] = slot(&query_created<Kind::fence>);
        made[2] = slot(&release_owned<Fence>);
        made[7] = slot(&parent_device);
        made[8] = slot(&completed);
        made[9] = slot(&set_event_on_completion);
        made[10] = slot(&signal);
        made[11] = slot(&creation_flags);
        made[12] = slot(&card_address);
        return made;
    }();
    return built;
}

} // namespace

HRESULT WINAPI fence_create(This, std::uint64_t initial, std::uint32_t flags, const Guid* asked, This* out)
{
    tally(Kind::device, 36);
    Fence* fence = new Fence;
    fence->object.table = table().data();
    fence->value.store(initial, std::memory_order_relaxed);
    fence->flags = flags;
    if (out != nullptr) {
        const std::lock_guard<std::mutex> lock(registry_mutex());
        registry()[reinterpret_cast<std::uint64_t>(&fence->value)] = fence;
    }
    return hand_out(Kind::fence, fence, asked, out);
}

void fence_set(This self, std::uint64_t value)
{
    Fence& fence = fence_of(self);
    {
        const std::lock_guard<std::mutex> lock(fence.mutex);
        fence.value.store(value, std::memory_order_release);
        for (auto waiter = fence.waiters.begin(); waiter != fence.waiters.end();) {
            if (waiter->value <= value) {
                SetEvent(waiter->event);
                waiter = fence.waiters.erase(waiter);
            } else {
                ++waiter;
            }
        }
    }
    WakeByAddressAll(&fence.value);
}

bool fence_written(std::uint64_t address)
{
    const std::lock_guard<std::mutex> lock(registry_mutex());
    const auto found = registry().find(address & ~std::uint64_t{7});
    if (found == registry().end()) {
        return false;
    }
    Fence* fence = found->second;
    fence_set(reinterpret_cast<This>(fence), fence->value.load(std::memory_order_acquire));
    return true;
}

} // namespace lt::graphics
