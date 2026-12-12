// l122 (MCLA KI-097): pure D3D12 adapter selection by LUID or index. No test
// touches DXGI.

#include <catch2/catch_test_macros.hpp>

#include <rex/ui/d3d12/d3d12_adapter_selection.h>

#include <string>
#include <vector>

namespace {

using namespace rex::ui::d3d12;

// The KI-097 laptop as the game process saw it on 2026-12-12: the AMD iGPU at
// raw index 0, the NVIDIA dGPU at 1, WARP last. The launcher saw 0 and 1 the
// other way round, so only the LUID is shared between the two processes.
constexpr AdapterLuid kAmdLuid{0x00000000u, 0x0000D2E1u};
constexpr AdapterLuid kNvidiaLuid{0x00000000u, 0x0000F3A7u};
constexpr AdapterLuid kWarpLuid{0x00000000u, 0x00011B42u};

std::vector<AdapterCandidate> GameProcessOrder() {
  return {
      {0, kAmdLuid, false, true},
      {1, kNvidiaLuid, false, true},
      {2, kWarpLuid, true, true},
  };
}

AdapterRequest Request(int32_t index, std::string_view luid) {
  std::string error;
  const auto request = MakeAdapterRequest(index, luid, error);
  REQUIRE(request.has_value());
  REQUIRE(error.empty());
  return *request;
}

}  // namespace

TEST_CASE("Adapter LUID text round-trips", "[ui][d3d12][adapter_selection]") {
  const auto parsed = ParseAdapterLuid("0000ABCD:12345678");
  REQUIRE(parsed.has_value());
  CHECK(parsed->high == 0x0000ABCDu);
  CHECK(parsed->low == 0x12345678u);
  CHECK(FormatAdapterLuid(*parsed) == "0000ABCD:12345678");
  CHECK(ParseAdapterLuid("0000abcd:1234567f") == AdapterLuid{0x0000ABCDu, 0x1234567Fu});
  CHECK(FormatAdapterLuid(AdapterLuid{0xFFFFFFFFu, 0u}) == "FFFFFFFF:00000000");
  CHECK(FormatAdapterLuid(AdapterLuid{}) == "00000000:00000000");
}

TEST_CASE("Malformed adapter LUID text is rejected", "[ui][d3d12][adapter_selection]") {
  for (const char* bad : {"", "0", "0000ABCD12345678", "0000ABCD-12345678", "0000ABCD:1234567",
                          "0000ABCD:123456789", " 000ABCD:12345678", "0000ABCD:1234567 ",
                          "0000ABCG:12345678", "0x00ABCD:12345678", "0000ABCD:+2345678",
                          "12345678:", ":12345678"}) {
    INFO(bad);
    CHECK_FALSE(ParseAdapterLuid(bad).has_value());
  }
}

TEST_CASE("An empty LUID keeps the index request kinds", "[ui][d3d12][adapter_selection]") {
  CHECK(Request(-1, "").kind == AdapterRequestKind::kAnyHardware);
  CHECK(Request(-3, "").kind == AdapterRequestKind::kAnyHardware);
  CHECK(Request(-2, "").kind == AdapterRequestKind::kWarp);
  const auto index = Request(1, "");
  CHECK(index.kind == AdapterRequestKind::kIndex);
  CHECK(index.index == 1);
  CHECK(DescribeAdapterRequest(index) == "index=1 luid=none");
}

TEST_CASE("A set LUID wins over the index", "[ui][d3d12][adapter_selection]") {
  // The launcher's own index for NVIDIA was 0; the game process has AMD at 0.
  const auto request = Request(0, "00000000:0000F3A7");
  CHECK(request.kind == AdapterRequestKind::kLuid);
  CHECK(request.luid == kNvidiaLuid);
  CHECK(DescribeAdapterRequest(request) == "index=0 luid=00000000:0000F3A7 (index ignored)");
  const auto candidates = GameProcessOrder();
  const auto selection = SelectAdapter(request, candidates);
  REQUIRE(selection.position.has_value());
  CHECK(candidates[*selection.position].index == 1);
  CHECK(candidates[*selection.position].luid == kNvidiaLuid);
  CHECK(selection.error.empty());
}

TEST_CASE("The KI-097 failure: the raw index opens the other GPU",
          "[ui][d3d12][adapter_selection]") {
  // Documents why the index alone is unsafe across processes.
  const auto candidates = GameProcessOrder();
  const auto selection = SelectAdapter(Request(0, ""), candidates);
  REQUIRE(selection.position.has_value());
  CHECK(candidates[*selection.position].luid == kAmdLuid);
}

TEST_CASE("A malformed LUID fails instead of falling back", "[ui][d3d12][adapter_selection]") {
  std::string error;
  CHECK_FALSE(MakeAdapterRequest(1, "nvidia", error).has_value());
  CHECK(error.find("d3d12_adapter_luid") != std::string::npos);
}

TEST_CASE("An absent LUID fails with no fallback", "[ui][d3d12][adapter_selection]") {
  const auto candidates = GameProcessOrder();
  const auto selection = SelectAdapter(Request(1, "00000000:DEADBEEF"), candidates);
  CHECK_FALSE(selection.position.has_value());
  CHECK(selection.error.find("00000000:DEADBEEF") != std::string::npos);
  CHECK(selection.error.find("no other adapter") != std::string::npos);
}

TEST_CASE("A LUID on an incapable adapter fails with its own reason",
          "[ui][d3d12][adapter_selection]") {
  auto candidates = GameProcessOrder();
  candidates[1].d3d12_capable = false;
  const auto selection = SelectAdapter(Request(-1, "00000000:0000F3A7"), candidates);
  CHECK_FALSE(selection.position.has_value());
  CHECK(selection.error.find("feature level 11_0") != std::string::npos);
}

TEST_CASE("A LUID may name WARP explicitly", "[ui][d3d12][adapter_selection]") {
  const auto candidates = GameProcessOrder();
  const auto selection = SelectAdapter(Request(-1, "00000000:00011B42"), candidates);
  REQUIRE(selection.position.has_value());
  CHECK(candidates[*selection.position].software);
}

TEST_CASE("Index requests keep the pre-l122 rules", "[ui][d3d12][adapter_selection]") {
  auto candidates = GameProcessOrder();
  auto selection = SelectAdapter(Request(1, ""), candidates);
  REQUIRE(selection.position.has_value());
  CHECK(*selection.position == 1);

  // An out-of-range or incapable index fails (the old loop also found none).
  CHECK_FALSE(SelectAdapter(Request(7, ""), candidates).position.has_value());
  candidates[1].d3d12_capable = false;
  CHECK_FALSE(SelectAdapter(Request(1, ""), candidates).position.has_value());

  // -1: the first capable hardware adapter, skipping incapable ones.
  candidates[0].d3d12_capable = false;
  candidates[1].d3d12_capable = true;
  selection = SelectAdapter(Request(-1, ""), candidates);
  REQUIRE(selection.position.has_value());
  CHECK(*selection.position == 1);

  // -2: the first capable software adapter.
  selection = SelectAdapter(Request(-2, ""), candidates);
  REQUIRE(selection.position.has_value());
  CHECK(*selection.position == 2);

  // No capable hardware adapter at all.
  candidates[1].d3d12_capable = false;
  CHECK_FALSE(SelectAdapter(Request(-1, ""), candidates).position.has_value());
  CHECK_FALSE(SelectAdapter(Request(-1, ""), {}).position.has_value());
}

TEST_CASE("Raw ordinals are matched, not positions", "[ui][d3d12][adapter_selection]") {
  // The provider pushes every enumerated adapter, so positions equal ordinals;
  // the rule still keys on the ordinal.
  const std::vector<AdapterCandidate> candidates{{3, kAmdLuid, false, true},
                                                 {5, kNvidiaLuid, false, true}};
  const auto selection = SelectAdapter(Request(5, ""), candidates);
  REQUIRE(selection.position.has_value());
  CHECK(*selection.position == 1);
}
