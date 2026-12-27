// What guest_heap.cpp names of the Mac games' platform layer, which this port does not have.
#include "scimitar/arb_store.h"
#include "scimitar/imports.h"

namespace scimitar {
bool import_trace_enabled() { return false; }
std::vector<std::string>& import_trace() {
    static std::vector<std::string> v;
    return v;
}
ShimRegistrar::ShimRegistrar(const ImportShim*, size_t) {}
namespace arb_store {
bool enabled() { return false; }
Stats stats() { return {}; }
}  // namespace arb_store
}  // namespace scimitar
