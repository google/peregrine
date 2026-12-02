#include "peregrine/test/cluster/node/p2p_mode.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/strip.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "peregrine/test/cluster/node/cluster_node.h"
#include "peregrine/test/cluster/node/config.h"
#include "peregrine/test/cluster/node/control_channel.h"
#include "peregrine/test/cluster/node/metrics.h"
#include "peregrine/test/cluster/node/topology.h"

namespace peregrine::cluster {
namespace {

constexpr std::string_view kTargetsPrefix = "TARGETS ";
constexpr std::string_view kDoneCmd = "DONE";
constexpr std::string_view kDoneLine = "DONE\n";
constexpr size_t kMaxControlLineBytes = 64 * 1024;

struct ScopedFd {
  int fd = -1;
  explicit ScopedFd(int f = -1) : fd(f) {}
  ~ScopedFd() {
    if (fd >= 0) ::close(fd);
  }
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  ScopedFd(ScopedFd&& o) noexcept : fd(std::exchange(o.fd, -1)) {}
};

using AddrInfoPtr = std::unique_ptr<struct addrinfo, decltype(&::freeaddrinfo)>;

absl::Status SendAll(int fd, std::string_view data) {
  size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n =
        ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      return absl::ErrnoToStatus(errno, "P2P control send() failed");
    }
    if (n == 0) {
      return absl::UnavailableError("P2P control peer closed during send()");
    }
    sent += static_cast<size_t>(n);
  }
  return absl::OkStatus();
}

absl::StatusOr<std::string> RecvLine(int fd) {
  std::string line;
  char ch = '\0';
  while (true) {
    const ssize_t n = ::recv(fd, &ch, 1, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return absl::ErrnoToStatus(errno, "P2P control recv() failed");
    }
    if (n == 0) {
      return absl::UnavailableError(
          "P2P control peer closed connection before newline");
    }
    if (ch == '\n') break;
    if (line.size() >= kMaxControlLineBytes) {
      return absl::ResourceExhaustedError("P2P control line exceeded limit");
    }
    line.push_back(ch);
  }
  return line;
}

uint16_t BoundPort(int fd, uint16_t fallback) {
  struct sockaddr_storage ss = {};
  socklen_t len = sizeof(ss);
  if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&ss), &len) != 0) {
    return fallback;
  }
  if (ss.ss_family == AF_INET) {
    return ntohs(reinterpret_cast<const struct sockaddr_in*>(&ss)->sin_port);
  }
  if (ss.ss_family == AF_INET6) {
    return ntohs(reinterpret_cast<const struct sockaddr_in6*>(&ss)->sin6_port);
  }
  return fallback;
}

struct ListenerResult {
  ScopedFd fd;
  uint16_t bound_port = 0;
};

absl::StatusOr<ListenerResult> CreateListener(std::string_view ip,
                                              uint16_t port) {
  struct addrinfo hints = {};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST;

  const std::string host(ip);
  const std::string port_str = absl::StrCat(port);
  struct addrinfo* raw = nullptr;
  const int gai_err = ::getaddrinfo(host.empty() ? nullptr : host.c_str(),
                                    port_str.c_str(), &hints, &raw);
  AddrInfoPtr res(raw, &::freeaddrinfo);
  if (gai_err != 0 || !res) {
    return absl::InvalidArgumentError(absl::StrCat("getaddrinfo failed for ",
                                                   ip, ":", port, ": ",
                                                   ::gai_strerror(gai_err)));
  }

  int last_errno = 0;
  for (struct addrinfo* rp = res.get(); rp != nullptr; rp = rp->ai_next) {
    ScopedFd fd(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
    if (fd.fd < 0) {
      last_errno = errno;
      continue;
    }
    int opt = 1;
    ::setsockopt(fd.fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    if (::bind(fd.fd, rp->ai_addr, rp->ai_addrlen) == 0 &&
        ::listen(fd.fd, 16) == 0) {
      const uint16_t bound_port = BoundPort(fd.fd, port);
      return ListenerResult{.fd = std::move(fd), .bound_port = bound_port};
    }
    last_errno = errno;
  }
  return absl::ErrnoToStatus(
      last_errno,
      absl::StrCat("Failed to bind/listen P2P control port ", ip, ":", port));
}

absl::StatusOr<ScopedFd> ConnectWithRetry(std::string_view peer, uint16_t port,
                                          absl::Duration timeout) {
  const absl::Time deadline = absl::Now() + timeout;
  const std::string host(peer);
  const std::string port_str = absl::StrCat(port);
  absl::Duration backoff = absl::Milliseconds(50);
  std::string last_error = std::strerror(ECONNREFUSED);

  while (true) {
    struct addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* raw = nullptr;
    const int gai_err =
        ::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &raw);
    if (gai_err != 0 || raw == nullptr) {
      last_error = absl::StrCat("getaddrinfo: ", ::gai_strerror(gai_err));
    } else {
      AddrInfoPtr res(raw, &::freeaddrinfo);
      for (struct addrinfo* rp = res.get(); rp != nullptr; rp = rp->ai_next) {
        ScopedFd fd(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
        if (fd.fd < 0) {
          last_error = std::strerror(errno);
          continue;
        }
        if (::connect(fd.fd, rp->ai_addr, rp->ai_addrlen) == 0) return fd;
        last_error = std::strerror(errno);
      }
    }

    const absl::Time now = absl::Now();
    if (now >= deadline) {
      return absl::DeadlineExceededError(absl::StrCat(
          "Timed out connecting to P2P server ", peer, ":", port, " after ",
          absl::FormatDuration(timeout), " (last error: ", last_error, ")"));
    }
    absl::SleepFor(std::min(backoff, deadline - now));
    backoff = std::min(backoff * 2, absl::Milliseconds(500));
  }
}

}  // namespace

absl::StatusOr<NodeMetricsSnapshot> RunP2PServer(
    const NodeConfig& config, std::ostream& out,
    absl::AnyInvocable<void(uint16_t)> on_listening) {
  auto node = ClusterNode::Create(config);
  if (!node.ok()) return node.status();

  auto listener = CreateListener(config.ip, config.p2p.app_control_port);
  if (!listener.ok()) return listener.status();

  LOG(INFO) << "P2P server listening on " << config.ip << ":"
            << listener->bound_port << " with "
            << (*node)->LocalTargets().size() << " local target(s)";
  if (on_listening != nullptr) on_listening(listener->bound_port);

  int raw_client_fd = -1;
  while (raw_client_fd < 0) {
    raw_client_fd = ::accept(listener->fd.fd, nullptr, nullptr);
    if (raw_client_fd < 0 && errno != EINTR) {
      return absl::ErrnoToStatus(errno, "P2P server accept() failed");
    }
  }
  ScopedFd client_fd(raw_client_fd);

  const std::string targets_line = absl::StrCat(
      kTargetsPrefix, FormatTargets((*node)->LocalTargets()), "\n");
  if (absl::Status s = SendAll(client_fd.fd, targets_line); !s.ok()) return s;

  (*node)->ResetTimer();

  // Wait for explicit "DONE\n" from the client.
  auto done_line = RecvLine(client_fd.fd);
  if (!done_line.ok()) return done_line.status();
  if (*done_line != kDoneCmd) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Expected 'DONE' from P2P client, got: '", *done_line, "'"));
  }

  const NodeMetricsSnapshot final_snapshot = (*node)->CaptureMetrics();
  if (absl::Status s = (*node)->WriteTraces(); !s.ok()) return s;
  ControlChannel channel(std::cin, out);
  channel.EmitNodeDone(final_snapshot);
  return final_snapshot;
}

absl::StatusOr<NodeMetricsSnapshot> RunP2PClient(const NodeConfig& config,
                                                 std::ostream& out) {
  if (config.p2p.peer.empty()) {
    return absl::InvalidArgumentError(
        "--peer must be specified when --role=client");
  }
  if (config.p2p.app_control_port == 0) {
    return absl::InvalidArgumentError(
        "--app_control_port must be > 0 when --role=client");
  }

  auto node = ClusterNode::Create(config);
  if (!node.ok()) return node.status();

  auto server_fd = ConnectWithRetry(
      config.p2p.peer, config.p2p.app_control_port, config.p2p.connect_timeout);
  if (!server_fd.ok()) return server_fd.status();

  auto raw_line = RecvLine(server_fd->fd);
  if (!raw_line.ok()) return raw_line.status();

  std::string_view line = *raw_line;
  if (!absl::ConsumePrefix(&line, kTargetsPrefix)) {
    return absl::InvalidArgumentError(absl::StrCat("Expected '", kTargetsPrefix,
                                                   "' from P2P server, got: '",
                                                   *raw_line, "'"));
  }
  auto targets = ParseTargets(line);
  if (!targets.ok()) return targets.status();
  if (targets->empty()) {
    return absl::InvalidArgumentError("P2P server advertised zero targets");
  }

  ControlChannel channel(std::cin, out);
  (*node)->ResetTimer();
  const NodeMetricsSnapshot final_snapshot =
      (*node)->RunWorkload(*targets, [&channel](const NodeMetricsSnapshot& s) {
        channel.EmitMetricsSample(s);
      });

  if (absl::Status s = SendAll(server_fd->fd, kDoneLine); !s.ok()) {
    LOG(WARNING) << "Failed to send DONE to P2P server: " << s;
  }

  if (absl::Status s = (*node)->WriteTraces(); !s.ok()) return s;
  channel.EmitNodeDone(final_snapshot);
  return final_snapshot;
}

}  // namespace peregrine::cluster
