#pragma once

#include "object.h"

namespace lt::graphics {

// Método del dispositivo: crea una señal con un valor inicial.
HRESULT WINAPI fence_create(This device, std::uint64_t initial, std::uint32_t flags, const Guid* asked, This* out);

// Lleva la señal a `value` y avisa a quien esperaba.
void fence_set(This fence, std::uint64_t value);

// La tarjeta ha escrito en `address`: si es el valor de una señal, avisa a quien
// esperaba (ya con el valor escrito). Falso si no es de ninguna.
bool fence_written(std::uint64_t address);

} // namespace lt::graphics
