#include <catch.hpp>
#include <cstdint>
#include <initializer_list>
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
  CHECK(model.store_forward_latency() == 0);
  CHECK(model.latency(0xca407800, false) == 0);
  CHECK(cfg.consulted().size() == 51); // six controls, six base groups and nine optional subgroups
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
  CHECK(model.latency(0x2518e3e0, false) == 6); // PTRUE P0.B
  CHECK(model.latency(0xa540a000, true) == 7);  // LD1W captured a memory operand
  CHECK(model.latency(ldr, true) == 7);
  CHECK(model.latency(ldp_q, true) == 7);
  CHECK(model.latency(0, true) == 7);
}

TEST_CASE_METHOD(arm_execution, "AArch64 shifted logical operands can add latency while sharing integer ports")
{
  cfg.set("ooo_cpu.cpu0.aarch64.integer.latency=3");
  cfg.set("ooo_cpu.cpu0.aarch64.integer.ports=1");
  cfg.set("ooo_cpu.cpu0.aarch64.integer.initiation_interval=2");
  configure();
  CHECK(model.latency(0xca407800, false) == 3); // EOR X0,X0,X0,LSR #30 inherits integer latency
  cfg.set("ooo_cpu.cpu0.aarch64.logical_shifted.latency=4");
  configure();
  CHECK(cfg.unconsulted_keys().empty());
  // AND W,LSL #1; EOR X,LSR #30; BIC W,ASR #31; ORR X,ROR #63.
  for (const auto op : {0x0a020420u, 0xca407800u, 0x0aa27c20u, 0xaac2fc20u}) {
    CAPTURE(op);
    CHECK(model.latency(op, false) == 4);
    CHECK(model.latency(op, true) == 1);
  }
  CHECK(model.latency(0xca000000, false) == 3); // EOR without shift
  CHECK(model.latency(0x4a408000, false) == 3); // reserved W shift of 32
  CHECK(model.latency(0x8b020420, false) == 3); // ADD X0,X1,X2,LSL #1
  CHECK(model.latency(0x92401c20, false) == 3); // AND immediate
  CHECK(model.issue(0xca407800, 0, false));
  CHECK_FALSE(model.issue(add, 1, false));
  CHECK(model.issue(add, 2, false));
  CHECK_FALSE(model.issue(0xca407800, 3, false));
}

TEST_CASE_METHOD(arm_execution, "AArch64 FP subgroups inherit both latency and shared ports unless specialized")
{
  cfg.set("ooo_cpu.cpu0.aarch64.fp.ports=1");
  cfg.set("ooo_cpu.cpu0.aarch64.fp.latency=8");
  cfg.set("ooo_cpu.cpu0.aarch64.fp.initiation_interval=3");
  cfg.set("ooo_cpu.cpu0.aarch64.fp_divide.latency=16");
  cfg.set("ooo_cpu.cpu0.aarch64.simd.ports=1");
  configure();
  CHECK(model.latency(0x1e61c020, false) == 8);
  CHECK(model.latency(0x1e621820, false) == 16);
  CHECK(model.issue(0x1e621820, 0, false));
  CHECK_FALSE(model.issue(scalar_fadd, 1, false));
  CHECK_FALSE(model.issue(0x1f020c20, 2, false));
  CHECK(model.issue(0x1f020c20, 3, false));
  CHECK(model.issue(0x4e62cc20, 3, false));
  CHECK_FALSE(model.issue(vector_add, 3, false));
}

TEST_CASE_METHOD(arm_execution, "AArch64 extended FP and Advanced SIMD timings classify ordinary and indexed forms")
{
  cfg.set("ooo_cpu.cpu0.aarch64.fp_multiply.latency=5");
  cfg.set("ooo_cpu.cpu0.aarch64.fp_divide.latency=6");
  cfg.set("ooo_cpu.cpu0.aarch64.fp_sqrt.latency=7");
  cfg.set("ooo_cpu.cpu0.aarch64.fp_fma.latency=8");
  cfg.set("ooo_cpu.cpu0.aarch64.simd_fp_add.latency=9");
  cfg.set("ooo_cpu.cpu0.aarch64.simd_fp_multiply.latency=10");
  cfg.set("ooo_cpu.cpu0.aarch64.simd_divide.latency=11");
  cfg.set("ooo_cpu.cpu0.aarch64.simd_sqrt.latency=12");
  cfg.set("ooo_cpu.cpu0.aarch64.simd_fma.latency=13");
  configure();
  CHECK(cfg.unconsulted_keys().empty());
  // Encodings assembled for Armv8.2-A + FP16. Include H/S/D, 64- and
  // 128-bit vectors and examples outside each special encoding group.
  const auto check_group = [this](unsigned cycles, std::initializer_list<uint32_t> words) {
    for (const auto opcode : words) {
      CAPTURE(opcode);
      CHECK(model.latency(opcode, false) == cycles);
      CHECK(model.latency(opcode, true) == 1); // a recorded memory access still gets AGU timing
    }
  };
  check_group(5, {0x1e220820, 0x1e620820, 0x1ee20820});                                                  // FMUL
  check_group(6, {0x1e221820, 0x1e621820, 0x1ee21820});                                                  // FDIV
  check_group(7, {0x1e21c020, 0x1e61c020, 0x1ee1c020});                                                  // FSQRT
  check_group(8, {0x1f020c20, 0x1f428c20, 0x1f220c20, 0x1f628c20, 0x1fc20c20});                          // FMADD, FMSUB, FNMADD, FNMSUB
  check_group(9, {0x0e22d420, 0x4ea2d420, 0x4e62d420, 0x4ee2d420, 0x4e421420, 0x4ec21420});              // FADD, FSUB
  check_group(10, {0x6e22dc20, 0x6e62dc20, 0x6e421c20, 0x4fc29820, 0x0fa29020, 0x0f329020, 0x5f829820}); // FMUL
  check_group(11, {0x6e22fc20, 0x6e62fc20, 0x6e423c20});                                                 // FDIV
  check_group(12, {0x6ea1f820, 0x6ee1f820, 0x6ef9f820});                                                 // FSQRT
  check_group(13, {0x4e22cc20, 0x4ea2cc20, 0x4e62cc20, 0x4ee2cc20, 0x4e420c20, 0x4ec20c20, 0x4f821820, 0x4fc25820, 0x4f321820, 0x5fc21820}); // FMLA, FMLS
  check_group(4, {scalar_fadd, 0x1e622820});                                                                                                 // scalar FADD
  check_group(3, {vector_add, 0x4e62f420, 0x4ee2f420, 0x6ee1d820, 0x4ee1d820, 0x4e62dc20, 0x6e62d420, 0x6f820820});                          // other SIMD
}

TEST_CASE_METHOD(arm_execution, "AArch64 FP and SIMD reservations enforce a combined limit without leaking port capacity")
{
  cfg.set("ooo_cpu.cpu0.aarch64.fp_simd_ports=2");
  cfg.set("ooo_cpu.cpu0.aarch64.fp_divide.ports=1");
  cfg.set("ooo_cpu.cpu0.aarch64.fp_divide.initiation_interval=8");
  cfg.set("ooo_cpu.cpu0.aarch64.simd_fma.ports=1");
  cfg.set("ooo_cpu.cpu0.aarch64.simd_fma.initiation_interval=4");
  configure();
  CHECK(model.issue(0x1e621820, 0, false));
  CHECK_FALSE(model.issue(0x1e621820, 0, false)); // local rejection keeps one shared slot
  CHECK(model.issue(scalar_fadd, 0, false));
  CHECK_FALSE(model.issue(0x4e62cc20, 0, false)); // shared rejection keeps FMLA free
  CHECK(model.issue(ldr, 0, true));
  CHECK(model.issue(add, 0, false));
  CHECK(model.issue(0x4e62cc20, 1, false));
  CHECK(model.issue(vector_add, 1, false));
  CHECK_FALSE(model.issue(scalar_fadd, 1, false));
  CHECK_FALSE(model.issue(0x4e62cc20, 4, false));
  CHECK(model.issue(0x4e62cc20, 5, false));
  CHECK_FALSE(model.issue(0x1e621820, 7, false));
  CHECK(model.issue(0x1e621820, 8, false));
  CHECK(model.issue(scalar_fadd, 8, false));
  configure();
  CHECK(model.issue(0x1e621820, 8, false));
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
  const auto invalid =
      GENERATE("pair_agu_cost=0", "pair_agu_cost=3", "agu.ports=1", "simd.ports=0", "fp.latency=0", "integer.initiation_interval=-1", "multiply.ports=65536",
               "divide.initiation_interval=0", "fp_simd_ports=-1", "fp_divide.initiation_interval=8", "simd_fma.latency=0", "simd_sqrt.ports=65536",
               "store_forward_latency=-1", "logical_shifted.latency=0");
  CAPTURE(invalid);
  cfg.set(std::string{"ooo_cpu.cpu0.aarch64."} + invalid);
  REQUIRE_THROWS_AS(configure(), std::runtime_error);
}
