// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stddef.h>

namespace armplatformstandin {

template <class Symbol>
struct SymbolBinding {
  const Symbol *&slot;
  const char *name;
};

template <class Symbol, size_t Count>
void unbindSymbols(const SymbolBinding<Symbol> (&bindings)[Count])
{
  for (const auto &binding : bindings) {
    const Symbol *symbol = binding.slot;
    binding.slot = nullptr;
    if (symbol) symbol->release();
  }
}

// The module's explicit start/stop hooks own the references. A consumer can
// retain an interned symbol independently, so the name must have owned storage.
template <class Symbol, size_t Count>
bool bindSymbols(const SymbolBinding<Symbol> (&bindings)[Count])
{
  for (const auto &binding : bindings) {
    binding.slot = Symbol::withCString(binding.name);
    if (!binding.slot) {
      unbindSymbols(bindings);
      return false;
    }
  }
  return true;
}

}  // namespace armplatformstandin
