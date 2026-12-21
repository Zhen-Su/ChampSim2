#include <catch.hpp>
#include <cstdint>
#include <stdexcept>
#include <string>

#include "aarch64_execution.h"

namespace
{
using champsim::aarch64::execution_model;
constexpr uint32_t add = 0x8b020020, mul = 0x9b027c20, udiv = 0x1ac20820, sdiv = 0x9ac20c20;
constexpr uint32_t scalar_fadd = 0x1e222820, vector_add = 0x4ea28420, ldr = 0xf9400020, stp = 0xa98107e0, ldp_q = 0xacc10440;

struct arm_execution {
  champsim::runtime_config cfg{};
  execution_model model{};
  arm_execution() { cfg.set("ooo_cpu.cpu0.aarch64.enabled=true"); }
  void configure() { model.configure(cfg, "ooo_cpu.cpu0"); }
};
} // namespace

TEST_CASE("AArch64 execution timing defaults to a bypass and advertises every knob")
{
  champsim::runtime_config cfg{};
  execution_model model{};
  CHECK_FALSE(model.enabled());
  model.configure(cfg, "ooo_cpu.cpu0");
  CHECK_FALSE(model.enabled());
  CHECK(model.latency(udiv, false) == 0);
  CHECK(model.issue(udiv, 0, false));
  CHECK(model.issue(udiv, 0, false));
  CHECK(cfg.consulted().size() == 20); // enabled, pair_agu_cost and six groups of three
}

TEST_CASE_METHOD(arm_execution, "AArch64 execution uses independent latency settings for all six groups")
{
  cfg.set("ooo_cpu.cpu0.aarch64.integer.latency=2");
  cfg.set("ooo_cpu.cpu0.aarch64.multiply.latency=3");
  cfg.set("ooo_cpu.cpu0.aarch64.divide.latency=4");
  cfg.set("ooo_cpu.cpu0.aarch64.fp.latency=5");
  cfg.set("ooo_cpu.cpu0.aarch64.simd.latency=6");
  cfg.set("ooo_cpu.cpu0.aarch64.agu.latency=7");
  configure();
  CHECK(model.enabled());
  CHECK(cfg.unconsulted_keys().empty());
  CHECK(model.latency(add, false) == 2);
  CHECK(model.latency(0x9ac22020, false) == 2); // LSLV shares the two-source group with integer divide
  CHECK(model.latency(mul, false) == 3);
  CHECK(model.latency(0x1b020c20, false) == 3); // MADD W0,W1,W2,W3
  CHECK(model.latency(udiv, false) == 4);
  CHECK(model.latency(sdiv, false) == 4);
  CHECK(model.latency(scalar_fadd, false) == 5);
  CHECK(model.latency(0x1f020c20, false) == 5); // FMADD S0,S1,S2,S3
  CHECK(model.latency(vector_add, false) == 6);
  CHECK(model.latency(ldr, true) == 7);
  CHECK(model.latency(ldp_q, true) == 7);
  CHECK(model.latency(0, true) == 7);
}

TEST_CASE_METHOD(arm_execution, "AArch64 initiation intervals are per port and independent of latency")
{
  cfg.set("ooo_cpu.cpu0.aarch64.multiply.ports=2");
  cfg.set("ooo_cpu.cpu0.aarch64.multiply.latency=9");
  cfg.set("ooo_cpu.cpu0.aarch64.multiply.initiation_interval=3");
  configure();
  CHECK(model.latency(mul, false) == 9);
  CHECK(model.issue(mul, 0, false));
  CHECK(model.issue(mul, 1, false));
  CHECK_FALSE(model.issue(mul, 2, false));
  CHECK(model.issue(sdiv, 2, false));
  CHECK(model.issue(mul, 3, false));
  CHECK_FALSE(model.issue(mul, 3, false));
  CHECK(model.issue(mul, 4, false));
  CHECK_FALSE(model.issue(udiv, 13, false));
  CHECK(model.issue(udiv, 14, false));
  configure();
  CHECK(model.issue(mul, 0, false));
}

TEST_CASE_METHOD(arm_execution, "AArch64 pairs reserve both AGU ports together or consume neither")
{
  configure();
  CHECK(model.issue(ldr, 0, true));
  CHECK_FALSE(model.issue(stp, 0, true));
  CHECK(model.issue(ldr, 0, true));
  CHECK_FALSE(model.issue(ldr, 0, true));
  CHECK(model.issue(stp, 1, true));
  CHECK_FALSE(model.issue(ldr, 1, true));
  CHECK(model.issue(ldp_q, 2, true));
  CHECK_FALSE(model.issue(ldr, 2, true));
  CHECK(model.issue(vector_add, 2, false));
}

TEST_CASE_METHOD(arm_execution, "AArch64 pair cost can be reduced on a single AGU")
{
  cfg.set("ooo_cpu.cpu0.aarch64.agu.ports=1");
  cfg.set("ooo_cpu.cpu0.aarch64.pair_agu_cost=1");
  configure();
  CHECK(model.issue(ldp_q, 0, true));
  CHECK_FALSE(model.issue(stp, 0, true));
  CHECK(model.issue(stp, 1, true));
}

TEST_CASE_METHOD(arm_execution, "AArch64 execution rejects impossible reservations and nonpositive timings")
{
  const auto invalid = GENERATE("pair_agu_cost=0", "pair_agu_cost=3", "agu.ports=1", "simd.ports=0", "fp.latency=0", "integer.initiation_interval=-1",
                                "multiply.ports=65536", "divide.initiation_interval=0");
  CAPTURE(invalid);
  cfg.set(std::string{"ooo_cpu.cpu0.aarch64."} + invalid);
  REQUIRE_THROWS_AS(configure(), std::runtime_error);
}
