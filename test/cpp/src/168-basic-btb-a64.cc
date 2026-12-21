#include <catch.hpp>

#include "../../../btb/basic_btb/basic_btb.h"
#include "instruction.h"

TEST_CASE("The basic BTB can hold A64 call width fixed across a nonstandard return")
{
  const bool fixed = GENERATE(true, false);
  champsim::runtime_config config{};
  if (fixed)
    config.set("ooo_cpu.cpu0.basic_btb.fixed_4byte_calls=true");
  basic_btb uut;
  uut.configure(config, "ooo_cpu.cpu0.basic_btb");
  REQUIRE(config.unconsulted_keys().empty());
  const champsim::address call{0x4100}, ret{0x4820};
  uut.update_btb(call, ret, true, BRANCH_DIRECT_CALL);
  uut.update_btb(ret, call + 8, true, BRANCH_RETURN);
  CHECK(uut.btb_prediction(ret).first == champsim::address{});
  uut.update_btb(call, ret, true, BRANCH_INDIRECT_CALL);
  CHECK(uut.btb_prediction(ret).first == call + (fixed ? 4 : 8));
}
