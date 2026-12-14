#ifndef PEREGRINE_SRC_INTERNAL_BASE_CONSTANTS_H_
#define PEREGRINE_SRC_INTERNAL_BASE_CONSTANTS_H_

namespace peregrine::internal {

// For TCP listening sockets.
// Make sure the following sysctl values are big enough.
// - net.core.somaxconn
// - net.core.netdev_max_backlog
// - net.ipv4.tcp_max_syn_backlog
inline constexpr int kTcpListenBacklog = 8192;

// Max duration (ms) transmitted TCP data may remain unacknowledged before the
// kernel aborts the connection with ETIMEDOUT.
inline constexpr unsigned int kTcpUserTimeoutMs = 20'000;

// TCP keepalive parameters for detecting silently dead peers on idle or
// receive-only connections (where `TCP_USER_TIMEOUT` does not trigger until
// probes are sent). `kTcpKeepIdleSec + kTcpKeepIntvlSec * kTcpKeepCnt` matches
// `kTcpUserTimeoutMs` (20s) so all 5 probes fire within Linux's
// `TCP_USER_TIMEOUT` budget (and `kTcpKeepCnt` provides the matching fallback
// if `TCP_USER_TIMEOUT` is ever disabled).
inline constexpr int kTcpKeepIdleSec = 10;
inline constexpr int kTcpKeepIntvlSec = 2;
inline constexpr int kTcpKeepCnt = 5;

// For epoll.
inline constexpr int kEpollMaxNumEvents = 128;
inline constexpr int kEpollWaitTimeoutMs = 100;

}  // namespace peregrine::internal

#endif  // PEREGRINE_SRC_INTERNAL_BASE_CONSTANTS_H_
