#include "memory_backend.h"

#include <stdexcept>
#include <string>
#include <utility>
#include <fmt/format.h>

#include "defs.h"
#include "numa_memory.h"
#include "numa_topology.h"
#include "ramulator2_driver.h"
#include "ramulator2_memory_backend.h"
#include "runtime_config.h"

namespace champsim
{
std::unique_ptr<memory_backend> make_legacy_memory_backend(const runtime_config& cfg, std::vector<channel*> upper_levels);

std::unique_ptr<memory_backend> make_memory_backend(const runtime_config& cfg, std::vector<channel*> upper_levels)
{
  const auto model = cfg.value<std::string>("dram-model", "legacy");
  if (model != "legacy" && model != "ramulator2") {
    throw std::runtime_error{fmt::format("runtime config: dram-model = '{}': expected legacy or ramulator2", model)};
  }

  const std::string_view inactive_prefix = model == "legacy" ? "ramulator2." : "pmem.";
  for (const auto& [key, value] : cfg.applied()) {
    if (key.compare(0, inactive_prefix.size(), inactive_prefix) == 0) {
      if (model == "ramulator2") {
        throw std::runtime_error{
            fmt::format("runtime config: {} is not supported with dram-model = 'ramulator2'; configure memory in the YAML selected by ramulator2.config", key)};
      }
      throw std::runtime_error{fmt::format("runtime config: {} is not supported with dram-model = '{}'", key, model)};
    }
  }

  const auto make_node = [&](std::vector<channel*> inputs) {
    if (model == "legacy")
      return make_legacy_memory_backend(cfg, std::move(inputs));
    return make_ramulator2_memory_backend(make_ramulator2_driver(cfg), std::move(inputs));
  };
  if (!cfg.value<bool>("numa.enabled", false)) {
    // Enumerate all keys for --knobs and permit turning off an overlay
    // with a last --set without building additional controllers.
    auto single = make_node(std::move(upper_levels));
    (void)numa_topology{cfg, defs::num_cpus, static_cast<uint64_t>(single->size().count())};
    return single;
  }
  if (upper_levels.size() != 1 || !upper_levels.front())
    throw std::runtime_error{"NUMA requires one shared LLC feeder"};
  return make_numa_memory(cfg, *upper_levels.front(), defs::num_cpus, [&](channel* input) { return make_node({input}); });
}
} // namespace champsim
