#include <array>
#include <catch.hpp>

#include "defaults.hpp"
#include "dram_controller.h"
#include "mocks.hpp"
#include "ptw.h"
#include "vmem.h"

SCENARIO("The number of issued steps matches the virtual memory levels")
{
  GIVEN("A 5-level virtual memory")
  {
    constexpr std::size_t levels = 5;
    MEMORY_CONTROLLER dram{champsim::chrono::picoseconds{3200},
                           champsim::chrono::picoseconds{6400},
                           std::size_t{18},
                           std::size_t{18},
                           std::size_t{18},
                           std::size_t{38},
                           champsim::chrono::microseconds{64000},
                           {},
                           64,
                           64,
                           1,
                           champsim::data::bytes{8},
                           1024,
                           1024,
                           4,
                           4,
                           4,
                           8192};
    VirtualMemory vmem{champsim::data::bytes{1 << 12}, levels, champsim::chrono::nanoseconds{640}, dram};
    do_nothing_MRC mock_ll;
    to_rq_MRP mock_ul;
    PageTableWalker uut{champsim::ptw_builder{champsim::defaults::default_ptw}
                            .name("600a-uut")
                            .clock_period(champsim::chrono::picoseconds{3200})
                            .upper_levels({&mock_ul.queues})
                            .lower_level(&mock_ll.queues)
                            .virtual_memory(&vmem)};

    std::array<champsim::operable*, 3> elements{{&mock_ul, &uut, &mock_ll}};

    uut.warmup = false;
    uut.begin_phase();

    WHEN("The PTW receives a request")
    {
      decltype(mock_ul)::request_type test;
      test.address = champsim::address{0xdeadbeef};
      test.v_address = test.address;
      test.cpu = 0;

      auto test_result = mock_ul.issue(test);
      REQUIRE(test_result);

      for (auto i = 0; i < 10000; ++i)
        for (auto elem : elements)
          elem->_operate();

      THEN("5 requests are issued")
      {
        REQUIRE(mock_ll.packet_count() == levels);
        REQUIRE(mock_ul.packets.back().return_time > 0);
      }
    }
  }
}

SCENARIO("Issuing a PTW fills the PSCLs")
{
  GIVEN("A 5-level virtual memory")
  {
    constexpr std::size_t levels = 5;
    MEMORY_CONTROLLER dram{champsim::chrono::picoseconds{3200},
                           champsim::chrono::picoseconds{6400},
                           std::size_t{18},
                           std::size_t{18},
                           std::size_t{18},
                           std::size_t{38},
                           champsim::chrono::microseconds{64000},
                           {},
                           64,
                           64,
                           1,
                           champsim::data::bytes{8},
                           1024,
                           1024,
                           4,
                           4,
                           4,
                           8192};
    VirtualMemory vmem{champsim::data::bytes{1 << 12}, levels, champsim::chrono::nanoseconds{640}, dram};
    do_nothing_MRC mock_ll;
    to_rq_MRP mock_ul;
    PageTableWalker uut{champsim::ptw_builder{champsim::defaults::default_ptw}
                            .name("600b-uut")
                            .clock_period(champsim::chrono::picoseconds{3200})
                            .upper_levels({&mock_ul.queues})
                            .lower_level(&mock_ll.queues)
                            .virtual_memory(&vmem)
                            .add_pscl(5, 1, 1)
                            .add_pscl(4, 1, 1)
                            .add_pscl(3, 1, 1)
                            .add_pscl(2, 1, 1)};

    std::array<champsim::operable*, 3> elements{{&mock_ul, &uut, &mock_ll}};

    uut.warmup = false;
    uut.begin_phase();

    WHEN("The PTW receives a request")
    {
      decltype(mock_ul)::request_type test;
      test.address = champsim::address{0xffff'ffff'ffff'ffff};
      test.v_address = test.address;
      test.cpu = 0;

      auto test_result = mock_ul.issue(test);
      REQUIRE(test_result);

      for (auto i = 0; i < 10000; ++i)
        for (auto elem : elements)
          elem->_operate();

      THEN("The PSCLs contain the request's address")
      {
        CHECK(uut.pscl.at(0).check_hit({test.address, champsim::address{}, 4}).has_value());
        CHECK(uut.pscl.at(1).check_hit({test.address, champsim::address{}, 3}).has_value());
        CHECK(uut.pscl.at(2).check_hit({test.address, champsim::address{}, 2}).has_value());
        CHECK(uut.pscl.at(3).check_hit({test.address, champsim::address{}, 1}).has_value());
      }
    }
  }
}

TEST_CASE("A PSCL hit reads exactly the remaining page table entries in order", "[ptw]")
{
  const auto levels = GENERATE(4u, 5u);
  CAPTURE(levels);
  auto check_walks = [levels](champsim::ptw_builder builder, uint64_t changed_bits, std::size_t expected_reads) {
    CAPTURE(changed_bits, expected_reads);
    VirtualMemory vmem{champsim::data::bytes{4096}, levels, champsim::chrono::nanoseconds{0}, champsim::data::bytes{1 << 24}};
    do_nothing_MRC mock_ll;
    to_rq_MRP mock_ul;
    PageTableWalker uut{builder.upper_levels({&mock_ul.queues}).lower_level(&mock_ll.queues).virtual_memory(&vmem)};
    uut.warmup = false;
    uut.begin_phase();

    auto walk = [&](champsim::address va, std::size_t reads) {
      mock_ul.packets.clear();
      mock_ll.addresses.clear();
      to_rq_MRP::request_type request;
      request.cpu = 0;
      request.address = request.v_address = va;
      REQUIRE(mock_ul.issue(request));
      for (int cycle = 0; cycle < 64 && mock_ul.packets.back().return_time == 0; ++cycle) {
        mock_ul._operate();
        uut._operate();
        mock_ll._operate();
      }
      REQUIRE(mock_ul.packets.back().return_time > 0);
      REQUIRE(mock_ll.packet_count() == reads);
      for (std::size_t i = 0; i < reads; ++i) {
        CAPTURE(i);
        CHECK(mock_ll.addresses.at(i) == vmem.get_pte_pa(0, champsim::page_number{va}, reads - i).first);
      }
    };

    constexpr uint64_t seed = 0x0000'0123'4567'8000;
    walk(champsim::address{seed}, levels);
    walk(champsim::address{seed ^ changed_bits}, expected_reads);
  };

  SECTION("The same page and an adjacent page both require just their own leaf PTE")
  {
    check_walks(champsim::defaults::default_ptw, 0, 1);
    check_walks(champsim::defaults::default_ptw, 1ULL << 12, 1);
  }

  SECTION("A changed index at each higher level resumes at that level")
  {
    for (unsigned level = 2; level <= levels; ++level)
      check_walks(champsim::defaults::default_ptw, 1ULL << (12 + 9 * (level - 1)), level);
  }

  SECTION("A single cached prefix skips only its ancestors and its own PTE")
  {
    check_walks(champsim::ptw_builder{}.add_pscl(3, 1, 1), 0, 2);
  }

  SECTION("Nonconsecutive caches select the deepest matching prefix")
  {
    champsim::ptw_builder sparse;
    sparse.add_pscl(2, 1, 1).add_pscl(4, 1, 1);
    check_walks(sparse, 1ULL << 12, 1);
    check_walks(sparse, 1ULL << 21, 3);
  }

  SECTION("Without a PSCL the same page still requires a complete walk")
  {
    check_walks(champsim::ptw_builder{}, 0, levels);
  }
}
