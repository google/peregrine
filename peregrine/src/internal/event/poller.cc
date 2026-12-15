#include "peregrine/src/internal/event/poller.h"

#include <sys/epoll.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "absl/base/optimization.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/util/errno.h"

namespace peregrine::internal {

namespace {
using util::Errno;

std::string OkMsg(std::string_view what, fd_t fd) {
  return absl::StrCat("event poller ", what, ", fd=", fd.value());
}

std::string ErrMsg(const std::string_view what, const Errno err) {
  return absl::ErrnoToStatus(err.value(), what).ToString();
}

int RegisterEvent(const fd_t epoll_fd, const fd_t fd, epoll_event& ev) {
  if (::epoll_ctl(epoll_fd.value(), EPOLL_CTL_ADD, fd.value(), &ev) < 0) {
    const Errno err(errno);
    LOG(ERROR) << ErrMsg("epoll_ctl", err);
    return -1;
  }
  LOG(INFO) << OkMsg("registered", fd);
  return 0;
}
}  // namespace

std::unique_ptr<Poller> Poller::Create() {
  const int ret = ::epoll_create1(/*flags=*/EPOLL_CLOEXEC);
  if ABSL_PREDICT_FALSE (ret < 0) {
    const Errno err(errno);
    LOG(ERROR) << ErrMsg("epoll_create1", err);
    return nullptr;
  }
  const fd_t epoll_fd(ret);
  LOG(INFO) << OkMsg("created", epoll_fd);
  return absl::WrapUnique(new Poller(epoll_fd));
}

Poller::~Poller() {
  DCHECK(invariant());
  ::close(epoll_fd_.value());
  LOG(INFO) << OkMsg("destroyed", epoll_fd_);
}

int Poller::Register(const fd_t fd, const uint32_t events) {
  struct epoll_event ev = {
      .events = events,
      .data = {.fd = fd.value()},
  };
  return RegisterEvent(epoll_fd_, fd, ev);
}

int Poller::Register(const fd_t fd, const uint32_t events,
                     const uint64_t data) {
  struct epoll_event ev = {
      .events = events,
      .data = {.u64 = data},
  };
  return RegisterEvent(epoll_fd_, fd, ev);
}

int Poller::Unregister(const fd_t fd) {
  if (::epoll_ctl(epoll_fd_.value(), EPOLL_CTL_DEL, fd.value(), nullptr) < 0) {
    const Errno err(errno);
    LOG(ERROR) << ErrMsg("epoll_ctl", err);
    return -1;
  }
  LOG(INFO) << OkMsg("unregistered", fd);
  return 0;
}

int Poller::BlockingWait(epoll_event* const events, const int max_events,
                         const int timeout_ms) {
  DCHECK_NE(events, nullptr);
  DCHECK_GE(max_events, 1);

  const int efd = epoll_fd_.value();
  const int nfds = ::epoll_wait(efd, events, max_events, timeout_ms);
  if ABSL_PREDICT_FALSE (nfds < 0) {
    const Errno err(errno);
    if (err.value() == EINTR) return 0;
    LOG_EVERY_N_SEC(ERROR, 1) << ErrMsg("epoll_wait", err);
  }
  return nfds;
}

}  // namespace peregrine::internal
