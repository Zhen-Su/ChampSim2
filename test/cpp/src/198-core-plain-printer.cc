#include <catch.hpp>
#include <sstream>
#include <nlohmann/json.hpp>
// NB: expected sequences include the "Branch type executed" block added by
// commit 4f492ab4; this test asserts exact output and must track the printer.

#include "core_stats.h"
#include "stats_printer.h"

TEST_CASE("An empty core stats prints zero")
{
  cpu_stats given{};
  given.name = "test_cpu";

  std::vector<std::string> expected{"test_cpu cumulative IPC: - instructions: 0 cycles: 0",
                                    "test_cpu DIB lookups: 0 hits: 0 misses: 0 hit rate: -%",
                                    "test_cpu Branch Prediction Accuracy: -% MPKI: - Average ROB Occupancy at Mispredict: -",
                                    "test_cpu Cycles on wrong path: 0 CycWPKI: - Average cycles per mispredict: -",
                                    "Branch type MPKI",
                                    "BRANCH_DIRECT_JUMP: -",
                                    "BRANCH_INDIRECT: -",
                                    "BRANCH_CONDITIONAL: -",
                                    "BRANCH_DIRECT_CALL: -",
                                    "BRANCH_INDIRECT_CALL: -",
                                    "BRANCH_RETURN: -",
                                    "BRANCH_OTHER: -",
                                    "Branch type executed",
                                    "BRANCH_DIRECT_JUMP: 0",
                                    "BRANCH_INDIRECT: 0",
                                    "BRANCH_CONDITIONAL: 0",
                                    "BRANCH_DIRECT_CALL: 0",
                                    "BRANCH_INDIRECT_CALL: 0",
                                    "BRANCH_RETURN: 0",
                                    "BRANCH_OTHER: 0"};

  REQUIRE_THAT(champsim::plain_printer::format(given), Catch::Matchers::RangeEquals(expected));
}

TEST_CASE("The number of instructions and cycles modifies the IPC")
{
  cpu_stats given{};
  given.name = "test_cpu";
  given.begin_instrs = 0;
  given.begin_cycles = 0;
  given.end_instrs = 100;
  given.end_cycles = 50;

  std::vector<std::string> expected{"test_cpu cumulative IPC: 2 instructions: 100 cycles: 50",
                                    "test_cpu DIB lookups: 0 hits: 0 misses: 0 hit rate: -%",
                                    "test_cpu Branch Prediction Accuracy: -% MPKI: 0 Average ROB Occupancy at Mispredict: -",
                                    "test_cpu Cycles on wrong path: 0 CycWPKI: 0 Average cycles per mispredict: -",
                                    "Branch type MPKI",
                                    "BRANCH_DIRECT_JUMP: 0",
                                    "BRANCH_INDIRECT: 0",
                                    "BRANCH_CONDITIONAL: 0",
                                    "BRANCH_DIRECT_CALL: 0",
                                    "BRANCH_INDIRECT_CALL: 0",
                                    "BRANCH_RETURN: 0",
                                    "BRANCH_OTHER: 0",
                                    "Branch type executed",
                                    "BRANCH_DIRECT_JUMP: 0",
                                    "BRANCH_INDIRECT: 0",
                                    "BRANCH_CONDITIONAL: 0",
                                    "BRANCH_DIRECT_CALL: 0",
                                    "BRANCH_INDIRECT_CALL: 0",
                                    "BRANCH_RETURN: 0",
                                    "BRANCH_OTHER: 0"};

  REQUIRE_THAT(champsim::plain_printer::format(given), Catch::Matchers::RangeEquals(expected));
}

TEST_CASE("The number of mispredictions modifies the MPKI")
{
  auto num_misses = 255;
  auto [line_index, miss_type, expected_line] =
      GENERATE(as<std::tuple<std::size_t, branch_type, std::string>>{}, std::tuple{5, branch_type::BRANCH_DIRECT_JUMP, "BRANCH_DIRECT_JUMP: 255"},
               std::tuple{6, branch_type::BRANCH_INDIRECT, "BRANCH_INDIRECT: 255"}, std::tuple{7, branch_type::BRANCH_CONDITIONAL, "BRANCH_CONDITIONAL: 255"},
               std::tuple{8, branch_type::BRANCH_DIRECT_CALL, "BRANCH_DIRECT_CALL: 255"},
               std::tuple{9, branch_type::BRANCH_INDIRECT_CALL, "BRANCH_INDIRECT_CALL: 255"}, std::tuple{10, branch_type::BRANCH_RETURN, "BRANCH_RETURN: 255"},
               std::tuple{11, branch_type::BRANCH_OTHER, "BRANCH_OTHER: 255"});

  cpu_stats given{};
  given.name = "test_cpu";
  given.begin_instrs = 0;
  given.begin_cycles = 0;
  given.end_instrs = 1000;
  given.end_cycles = 500;
  given.total_branch_types.set(miss_type, 2 * num_misses);
  given.branch_type_misses.set(miss_type, num_misses);

  std::vector<std::string> expected{"test_cpu cumulative IPC: 2 instructions: 1000 cycles: 500",
                                    "test_cpu DIB lookups: 0 hits: 0 misses: 0 hit rate: -%",
                                    "test_cpu Branch Prediction Accuracy: 50% MPKI: 255 Average ROB Occupancy at Mispredict: 0",
                                    "test_cpu Cycles on wrong path: 0 CycWPKI: 0 Average cycles per mispredict: 0",
                                    "Branch type MPKI",
                                    "BRANCH_DIRECT_JUMP: 0",
                                    "BRANCH_INDIRECT: 0",
                                    "BRANCH_CONDITIONAL: 0",
                                    "BRANCH_DIRECT_CALL: 0",
                                    "BRANCH_INDIRECT_CALL: 0",
                                    "BRANCH_RETURN: 0",
                                    "BRANCH_OTHER: 0",
                                    "Branch type executed",
                                    "BRANCH_DIRECT_JUMP: 0",
                                    "BRANCH_INDIRECT: 0",
                                    "BRANCH_CONDITIONAL: 0",
                                    "BRANCH_DIRECT_CALL: 0",
                                    "BRANCH_INDIRECT_CALL: 0",
                                    "BRANCH_RETURN: 0",
                                    "BRANCH_OTHER: 0"};
  expected.at(line_index) = expected_line;
  // The executed-counts block mirrors the MPKI block below it
  // ("Branch type executed" header + same type order); this case sets
  // total_branch_types to 2*num_misses, so the same type's executed line
  // must read 510.
  {
    const auto type_name = expected_line.substr(0, expected_line.find(':'));
    expected.at(line_index + 1 + branch_type_names.size()) = type_name + ": 510";
  }

  REQUIRE_THAT(champsim::plain_printer::format(given), Catch::Matchers::RangeEquals(expected));
}

TEST_CASE("Core reports include BRANCH_OTHER in branch totals and penalties and exclude NOT_BRANCH")
{
  cpu_stats given{};
  given.name = "test_cpu";
  given.end_instrs = 1000;
  given.end_cycles = 500;
  given.total_branch_types.set(BRANCH_DIRECT_JUMP, 80);
  given.total_branch_types.set(BRANCH_OTHER, 20);
  given.total_branch_types.set(NOT_BRANCH, 900);
  given.branch_type_misses.set(BRANCH_DIRECT_JUMP, 4);
  given.branch_type_misses.set(BRANCH_OTHER, 6);
  given.total_rob_occupancy_at_branch_mispredict = 120;
  given.cycles_on_wrong_path = 30;

  const auto plain = champsim::plain_printer::format(given);
  REQUIRE(plain.at(2) == "test_cpu Branch Prediction Accuracy: 90% MPKI: 10 Average ROB Occupancy at Mispredict: 12");
  REQUIRE(plain.at(3) == "test_cpu Cycles on wrong path: 30 CycWPKI: 30 Average cycles per mispredict: 3");

  const auto toml = champsim::toml_printer::format(given, "core.cpu0");
  for (const auto* line : {"total_branches = 100", "total_mispredicts = 10", "mpki = 10.00", "branch_prediction_accuracy = 90.00",
                           "avg_rob_occupancy_at_mispredict = 12.00", "avg_cycles_per_mispredict = 3.00", "branch_other = 6", "branch_other = 20"}) {
    REQUIRE_THAT(toml, Catch::Matchers::Contains(std::string{line}));
  }

  std::vector<champsim::phase_stats> phases(1);
  phases.front().roi_cpu_stats.push_back(given);
  std::ostringstream output;
  champsim::json_printer{output}.print(phases);
  const auto doc = nlohmann::json::parse(output.str());
  const auto& core = doc.at(0).at("roi").at("cores").at(0);
  REQUIRE(core.at("Avg ROB occupancy at mispredict") == 12);
  REQUIRE(core.at("mispredict").at("BRANCH_OTHER") == 6);
  REQUIRE_FALSE(core.at("mispredict").contains("NOT_BRANCH"));
}

TEST_CASE("The ROB occupancy modifies the flush penalty")
{
  auto num_misses = 100;

  cpu_stats given{};
  given.name = "test_cpu";
  given.begin_instrs = 0;
  given.begin_cycles = 0;
  given.end_instrs = 1000;
  given.end_cycles = 500;
  given.total_branch_types.set(branch_type::BRANCH_DIRECT_JUMP, 2 * num_misses);
  given.branch_type_misses.set(branch_type::BRANCH_DIRECT_JUMP, num_misses);
  given.total_rob_occupancy_at_branch_mispredict = (uint64_t)(10 * num_misses);

  std::vector<std::string> expected{"test_cpu cumulative IPC: 2 instructions: 1000 cycles: 500",
                                    "test_cpu DIB lookups: 0 hits: 0 misses: 0 hit rate: -%",
                                    "test_cpu Branch Prediction Accuracy: 50% MPKI: 100 Average ROB Occupancy at Mispredict: 10",
                                    "test_cpu Cycles on wrong path: 0 CycWPKI: 0 Average cycles per mispredict: 0",
                                    "Branch type MPKI",
                                    "BRANCH_DIRECT_JUMP: 100",
                                    "BRANCH_INDIRECT: 0",
                                    "BRANCH_CONDITIONAL: 0",
                                    "BRANCH_DIRECT_CALL: 0",
                                    "BRANCH_INDIRECT_CALL: 0",
                                    "BRANCH_RETURN: 0",
                                    "BRANCH_OTHER: 0",
                                    "Branch type executed",
                                    "BRANCH_DIRECT_JUMP: 200",
                                    "BRANCH_INDIRECT: 0",
                                    "BRANCH_CONDITIONAL: 0",
                                    "BRANCH_DIRECT_CALL: 0",
                                    "BRANCH_INDIRECT_CALL: 0",
                                    "BRANCH_RETURN: 0",
                                    "BRANCH_OTHER: 0"};

  REQUIRE_THAT(champsim::plain_printer::format(given), Catch::Matchers::RangeEquals(expected));
}

TEST_CASE("Wrong-path cycles are reported as a total, per KI, and per mispredict")
{
  cpu_stats given{};
  given.name = "test_cpu";
  given.begin_instrs = 0;
  given.begin_cycles = 0;
  given.end_instrs = 1000;
  given.end_cycles = 500;
  given.total_branch_types.set(branch_type::BRANCH_CONDITIONAL, 200);
  given.branch_type_misses.set(branch_type::BRANCH_CONDITIONAL, 100);
  given.cycles_on_wrong_path = 2000;

  // 2000 cycles over 1000 instructions is CycWPKI 2000; over 100 mispredicts,
  // 20 cycles each.
  const auto lines = champsim::plain_printer::format(given);
  REQUIRE_THAT(lines.at(3), Catch::Matchers::Equals("test_cpu Cycles on wrong path: 2000 CycWPKI: 2000 Average cycles per mispredict: 20"));
}

TEST_CASE("DIB lookups are reported as a total, a hit count, a miss count, and a rate")
{
  cpu_stats given{};
  given.name = "test_cpu";
  given.begin_instrs = 0;
  given.begin_cycles = 0;
  given.end_instrs = 1000;
  given.end_cycles = 500;
  given.dib_hits = 900;
  given.dib_misses = 123;

  // 1023 lookups against 1000 instructions, deliberately unequal: the rate's
  // denominator is the LOOKUP count, not the retired instruction count, and a
  // real run's two never match. 900/1023 = 87.9765...; against `instrs()` the
  // same data would read 90%. The counts are reported alongside the rate
  // because a percentage cannot be pooled across traces on its own.
  const auto lines = champsim::plain_printer::format(given);
  REQUIRE_THAT(lines.at(1), Catch::Matchers::Equals("test_cpu DIB lookups: 1023 hits: 900 misses: 123 hit rate: 87.98%"));
}
