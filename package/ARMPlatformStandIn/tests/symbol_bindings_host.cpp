// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer symbol_bindings_host.cpp -o /tmp/symbol_bindings_host && /tmp/symbol_bindings_host
#include "../SymbolBindings.h"
#include <cassert>
#include <cstdio>
#include <string>

namespace {
struct Symbol {
  static unsigned copies, live;
  static const Symbol *withCString(const char *name)
  {
    if (std::string(name) == "allocation failure") return nullptr;
    ++copies;
    ++live;
    return new Symbol{std::string(name), 1};
  }
  void release() const { if (!--references) { --live; delete this; } }
  std::string name;
  mutable unsigned references;
};
unsigned Symbol::copies = 0, Symbol::live = 0;
}

int main()
{
  using namespace armplatformstandin;
  const Symbol *first = nullptr, *failed = nullptr, *last = nullptr, *retained = nullptr;
  char name[] = "platform";
  const SymbolBinding<Symbol> bad[] = {{first, name}, {failed, "allocation failure"}, {last, "match"}};
  assert(!bindSymbols(bad) && !first && !failed && !last && Symbol::copies == 1 && Symbol::live == 0);
  const SymbolBinding<Symbol> bindings[] = {{first, name}, {last, "match"}};
  assert(bindSymbols(bindings) && first && last && Symbol::live == 2);
  name[0] = 'P';
  assert(first->name == "platform" && last->name == "match");
  retained = first;
  ++retained->references;
  unbindSymbols(bindings);
  assert(!first && !failed && !last && Symbol::live == 1 && retained->name == "platform");
  retained->release();
  assert(Symbol::live == 0);
  assert(bindSymbols(bindings) && first && first->name == "Platform" && last && Symbol::live == 2);
  unbindSymbols(bindings);
  unbindSymbols(bindings);
  assert(!first && !failed && !last && Symbol::live == 0);
  std::puts("ARMPlatformStandIn host tests: symbol ownership, partial allocation and reload passed");
}
