#include "peregrine/src/internal/base/nicinfo.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "peregrine/src/internal/assumptions.h"
#include "peregrine/src/internal/base/endpoint.h"
#include "peregrine/src/util/nic.h"

namespace peregrine::internal {

namespace {
using util::NicType::kInvalid;
using util::NicType::kIP;
using util::NicType::kRDMA;

constexpr absl::string_view kNicInfoSep = "/";
constexpr absl::string_view kEndpointSep = ",";

}  // namespace

bool NicInfo::IsValid() const {
  if (name.empty()) return false;
  if (type == kInvalid) return false;
  if (endpoints.empty()) return false;
  return std::all_of(
      endpoints.begin(), endpoints.end(), [this](const Endpoint& e) {
        static_assert(assumptions::kUseIpAddrToRepresentRdmaRoCEv2Gid);
        DCHECK(type == kIP || type == kRDMA);
        return e.HasNonzeroIpPort() && (type != kRDMA || e.IsIPv6());
      });
}

std::string NicInfo::ToString() const {
  // "lo/ip/127.0.0.1:35247,[::1]:35247"
  // "eth0/ip/183.10.20.11:43521,183.10.30.59:51691"
  // "irdma0/rdma/[2202:a05:7901:1000::]:1"
  return absl::StrCat(name, kNicInfoSep, util::ToString(type), kNicInfoSep,
                      absl::StrJoin(endpoints, kEndpointSep));
}

NicInfo NicInfo::Create(std::string_view s) {
  const NicInfo invalid;
  DCHECK(!invalid.IsValid());

  constexpr int kNumParts = 3;
  const std::vector<std::string_view> p = absl::StrSplit(
      s, absl::MaxSplits(kNicInfoSep, kNumParts - 1), absl::SkipWhitespace());
  if (p.size() != kNumParts) return invalid;

  const std::string name = std::string(p[0]);
  const util::NicType type = util::FromString(p[1]);
  std::vector<Endpoint> endpoints;
  for (const auto e :
       absl::StrSplit(p[2], kEndpointSep, absl::SkipWhitespace())) {
    endpoints.push_back(Endpoint::Create(absl::StripAsciiWhitespace(e)));
  }
  const NicInfo nic(name, type, endpoints);
  return nic.IsValid() ? nic : invalid;
}

bool NicInfo::IsDeviceAllowed(
    const absl::Span<const std::string> allowed_devices,
    const std::string_view name) {
  return allowed_devices.empty() ||
         (!name.empty() &&
          std::find(allowed_devices.begin(), allowed_devices.end(), name) !=
              allowed_devices.end());
}

absl::flat_hash_map<std::string, NicInfo> NicInfo::GetTcpListenerCandidates(
    const bool include_loopback,
    const absl::Span<const std::string> allowed_devices) {
  absl::flat_hash_map<std::string, NicInfo> candidates;
  for (const auto& [ifc, nis] : util::FindRoutableIpAddrs()) {
    if (!IsDeviceAllowed(allowed_devices, ifc)) {
      continue;
    }
    if (nis.type == util::NicType::kIP) {
      std::vector<Endpoint> es;
      for (const auto& ip : nis.addrs) {
        if (include_loopback || !ip.IsLoopback()) {
          es.emplace_back(ip, /*port=*/0);
        }
      }
      if (!es.empty()) {
        candidates.emplace(ifc, NicInfo(ifc, nis.type, es));
      }
    }
  }
  return candidates;
}

namespace {
template <int kFamily>
std::optional<Endpoint> PickLocalhost(const std::vector<Endpoint>& endpoints) {
  static_assert(kFamily == AF_INET || kFamily == AF_INET6);
  for (const auto& e : endpoints) {
    if (kFamily == AF_INET && !e.IsIPv4()) continue;
    if (kFamily == AF_INET6 && !e.IsIPv6()) continue;
    if (e.HasNonzeroIpPort() && e.GetIpAddr().IsLoopback()) return e;
  }
  return std::nullopt;
}
}  // namespace

std::optional<Endpoint> NicInfo::PickIPv4Localhost() const {
  return PickLocalhost<AF_INET>(endpoints);
}

std::optional<Endpoint> NicInfo::PickIPv6Localhost() const {
  return PickLocalhost<AF_INET6>(endpoints);
}

}  // namespace peregrine::internal
