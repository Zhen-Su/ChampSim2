#ifndef CHAMPSIM_NUMA_MEMORY_H
#define CHAMPSIM_NUMA_MEMORY_H

#include <cstddef>
#include <functional>
#include <memory>

#include "memory_backend.h"

namespace champsim
{
// Construct the same backend independently for each memory node. The factory
// is used only during construction, including when the config is a temporary.
using node_factory = std::function<std::unique_ptr<memory_backend>(channel*)>;
std::unique_ptr<memory_backend> make_numa_memory(const runtime_config& cfg, channel& upstream, std::size_t cpu_count, const node_factory& factory);
} // namespace champsim

#endif
