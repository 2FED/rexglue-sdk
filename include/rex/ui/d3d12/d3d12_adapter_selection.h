/**
 ******************************************************************************
 * ReXGlue runtime                                                            *
 ******************************************************************************
 * M11 l122 (MCLA KI-097): pure D3D12 adapter selection (no DXGI, no Win32).
 *
 * The d3d12_adapter cvar is a raw IDXGIFactory::EnumAdapters1 ordinal, which is
 * only meaningful inside the process that enumerated it: two processes on one
 * hybrid-GPU machine were observed to enumerate the same two adapters in
 * different orders. d3d12_adapter_luid names the adapter by its LUID
 * (DXGI_ADAPTER_DESC1::AdapterLuid), which is the same in every process for as
 * long as the adapter stays present. When the LUID is set it wins over the
 * index, and a LUID that no D3D12-capable adapter has fails startup: there is
 * no fallback to another adapter.
 *
 * LUID text form: "HHHHHHHH:LLLLLLLL", exactly 8 hex digits of HighPart (as an
 * unsigned 32-bit value), a colon, 8 hex digits of LowPart; either case is
 * accepted, the formatter writes upper case.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace rex::ui::d3d12 {

struct AdapterLuid {
  uint32_t high = 0;  // LUID::HighPart, reinterpreted as unsigned
  uint32_t low = 0;   // LUID::LowPart
  friend bool operator==(const AdapterLuid&, const AdapterLuid&) = default;
};

inline constexpr size_t kAdapterLuidTextLength = 17;

inline std::optional<AdapterLuid> ParseAdapterLuid(std::string_view text) {
  if (text.size() != kAdapterLuidTextLength || text[8] != ':') {
    return std::nullopt;
  }
  const auto hex = [](std::string_view part) -> std::optional<uint32_t> {
    uint32_t value = 0;
    for (char c : part) {
      uint32_t digit;
      if (c >= '0' && c <= '9') {
        digit = uint32_t(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        digit = uint32_t(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        digit = uint32_t(c - 'A' + 10);
      } else {
        return std::nullopt;
      }
      value = (value << 4) | digit;
    }
    return value;
  };
  const auto high = hex(text.substr(0, 8));
  const auto low = hex(text.substr(9, 8));
  if (!high || !low) {
    return std::nullopt;
  }
  return AdapterLuid{*high, *low};
}

inline std::string FormatAdapterLuid(const AdapterLuid& luid) {
  constexpr char kDigits[] = "0123456789ABCDEF";
  std::string text(kAdapterLuidTextLength, ':');
  for (int i = 0; i < 8; ++i) {
    text[size_t(i)] = kDigits[(luid.high >> (28 - 4 * i)) & 0xF];
    text[size_t(9 + i)] = kDigits[(luid.low >> (28 - 4 * i)) & 0xF];
  }
  return text;
}

enum class AdapterRequestKind {
  kAnyHardware,  // d3d12_adapter = -1 (or any negative other than -2)
  kWarp,         // d3d12_adapter = -2
  kIndex,        // d3d12_adapter >= 0, d3d12_adapter_luid empty
  kLuid,         // d3d12_adapter_luid set (the index is ignored)
};

struct AdapterRequest {
  AdapterRequestKind kind = AdapterRequestKind::kAnyHardware;
  int32_t index = -1;  // the d3d12_adapter value as given (logged even if ignored)
  AdapterLuid luid{};  // valid for kLuid only
};

// From the two cvars. An empty d3d12_adapter_luid keeps the pre-l122 index
// behaviour exactly. A nonempty but malformed one is an error (nullopt), never
// silently treated as "not set".
inline std::optional<AdapterRequest> MakeAdapterRequest(int32_t index_cvar,
                                                        std::string_view luid_cvar,
                                                        std::string& error) {
  AdapterRequest request;
  request.index = index_cvar;
  if (!luid_cvar.empty()) {
    const auto luid = ParseAdapterLuid(luid_cvar);
    if (!luid) {
      error = "d3d12_adapter_luid must be HHHHHHHH:LLLLLLLL (hex), got '" +
              std::string(luid_cvar.substr(0, 64)) + "'";
      return std::nullopt;
    }
    request.kind = AdapterRequestKind::kLuid;
    request.luid = *luid;
    return request;
  }
  if (index_cvar >= 0) {
    request.kind = AdapterRequestKind::kIndex;
  } else if (index_cvar == -2) {
    request.kind = AdapterRequestKind::kWarp;
  } else {
    request.kind = AdapterRequestKind::kAnyHardware;
  }
  return request;
}

// "index=1 luid=none" / "index=1 luid=00000000:0001A2B3 (index ignored)".
inline std::string DescribeAdapterRequest(const AdapterRequest& request) {
  std::string text = "index=" + std::to_string(request.index);
  switch (request.kind) {
    case AdapterRequestKind::kLuid:
      text += " luid=" + FormatAdapterLuid(request.luid) + " (index ignored)";
      break;
    case AdapterRequestKind::kWarp:
      text += " luid=none (WARP)";
      break;
    case AdapterRequestKind::kAnyHardware:
      text += " luid=none (first hardware adapter)";
      break;
    case AdapterRequestKind::kIndex:
      text += " luid=none";
      break;
  }
  return text;
}

// One entry per IDXGIFactory::EnumAdapters1 result, in enumeration order.
struct AdapterCandidate {
  uint32_t index = 0;          // raw EnumAdapters1 ordinal
  AdapterLuid luid{};          // DXGI_ADAPTER_DESC1::AdapterLuid
  bool software = false;       // DXGI_ADAPTER_FLAG_SOFTWARE
  bool d3d12_capable = false;  // D3D12CreateDevice(FL 11_0) probe succeeded
};

struct AdapterSelection {
  std::optional<size_t> position;  // into the candidate span; nullopt = fail startup
  std::string error;               // set when position is nullopt
};

// kLuid: the first capable adapter with that LUID; none -> error (no fallback).
// kIndex: the capable adapter with that raw ordinal; none -> error (as before).
// kWarp: the first capable software adapter. kAnyHardware: the first capable
// hardware adapter. These two keep the pre-l122 provider loop's order.
inline AdapterSelection SelectAdapter(const AdapterRequest& request,
                                      std::span<const AdapterCandidate> candidates) {
  AdapterSelection result;
  bool luid_seen_incapable = false;
  for (size_t i = 0; i < candidates.size(); ++i) {
    const AdapterCandidate& candidate = candidates[i];
    bool wanted = false;
    switch (request.kind) {
      case AdapterRequestKind::kLuid:
        wanted = candidate.luid == request.luid;
        if (wanted && !candidate.d3d12_capable) {
          luid_seen_incapable = true;
        }
        break;
      case AdapterRequestKind::kIndex:
        wanted = request.index >= 0 && candidate.index == uint32_t(request.index);
        break;
      case AdapterRequestKind::kWarp:
        wanted = candidate.software;
        break;
      case AdapterRequestKind::kAnyHardware:
        wanted = !candidate.software;
        break;
    }
    if (wanted && candidate.d3d12_capable) {
      result.position = i;
      return result;
    }
  }
  switch (request.kind) {
    case AdapterRequestKind::kLuid:
      result.error = luid_seen_incapable
                         ? "the adapter with LUID " + FormatAdapterLuid(request.luid) +
                               " does not support Direct3D 12 feature level 11_0; no other "
                               "adapter was selected"
                         : "no DXGI adapter has LUID " + FormatAdapterLuid(request.luid) +
                               " (GPU removed, disabled or driver reset since the launcher "
                               "chose it); no other adapter was selected";
      break;
    case AdapterRequestKind::kIndex:
      result.error = "no Direct3D 12 feature level 11_0 adapter at DXGI index " +
                     std::to_string(request.index);
      break;
    case AdapterRequestKind::kWarp:
      result.error = "no Direct3D 12 capable WARP adapter";
      break;
    case AdapterRequestKind::kAnyHardware:
      result.error = "no hardware adapter supporting Direct3D 12 feature level 11_0";
      break;
  }
  return result;
}

}  // namespace rex::ui::d3d12
