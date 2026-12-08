#include "peregrine/src/internal/channel/channel_stream.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <utility>

#include "absl/log/check.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/base/types.h"
#include "peregrine/src/internal/channel/pipe.h"
#include "peregrine/src/internal/lib/iovec_cursor.h"
#include "peregrine/src/internal/util/test_iov.h"
#include "peregrine/src/internal/util/util.h"
#include "peregrine/src/util/util.h"

namespace peregrine::internal::testing {

MemStreamChannel::MemStreamChannel(const BidiPipe& bidi, const bool blocking,
                                   const int error_rate)
    : blocking_(blocking),
      error_rate_(std::clamp(error_rate, 0, 100)),
      in_pipe_(bidi.InputPipe()),
      out_pipe_(bidi.OutputPipe()) {
  DCHECK_NE(in_pipe_, nullptr);
  DCHECK_NE(out_pipe_, nullptr);
}

ssize_t MemStreamChannel::Write(IoVecCursor& iovecs) {
  DCHECK(iovecs.IsValid());

  const size_t len = iovecs.RemainingBytes();
  DCHECK_GE(len, 1);

  if (wouldBlock()) return 0;

  absl::MutexLock lock(out_pipe_->mu);
  if (out_pipe_->shutdown) return -1;
  for (const auto& v : iovecs.RemainingSpan()) {
    // Do not merge multiple iovecs into a single one.
    DCHECK(IsValid(v));
    OwnedIoVec owned_iov = TestOnly_Linearize({v});
    out_pipe_->queue.push_back(std::move(owned_iov));
  }
  iovecs.Advance(len);
  return len;
}

bool MemStreamChannel::hasIncomingData() const { return in_pipe_->HasData(); }

ssize_t MemStreamChannel::read(Byte* const buf, const size_t len) {
  DCHECK_GE(len, 1);

  absl::MutexLock lock(in_pipe_->mu);
  if (blocking_) {
    in_pipe_->mu.Await(
        absl::Condition(this, &MemStreamChannel::hasIncomingData));
  }
  if (in_pipe_->queue.empty()) {
    DCHECK(in_pipe_->shutdown || !blocking_);
    return 0;
  }

  size_t rcvd = 0;
  size_t left = len;
  Byte* ptr = buf;
  while (left > 0) {
    if (in_pipe_->queue.empty()) return rcvd ?: -1;
    if (wouldBlock()) return rcvd;

    OwnedIoVec owned_iov = std::move(in_pipe_->queue.front());
    in_pipe_->queue.pop_front();
    if (error()) return rcvd ?: -1;

    const Byte* const iov_ptr = owned_iov.data.get();
    const size_t size = owned_iov.size;
    if (size == 0) {
      continue;
    } else if (size <= left) {
      if (ptr != nullptr) {
        std::memcpy(ptr, iov_ptr, size);
        ptr += size;
      }
      left -= size;
      rcvd += size;
    } else {
      if (ptr != nullptr) {
        std::memcpy(ptr, iov_ptr, left);
      }
      const void* const p = iov_ptr + left;
      const IoVec v(const_cast<void*>(p), size - left);
      OwnedIoVec iov = TestOnly_Linearize({v});
      in_pipe_->queue.push_front(std::move(iov));
      rcvd += left;
      left = 0;
      break;
    }
  }
  return rcvd;
}

ssize_t MemStreamChannel::Discard(const size_t len) {
  return read(/*buf=*/nullptr, len);
}

ssize_t MemStreamChannel::Read(IoVecCursor& iovecs) {
  DCHECK(iovecs.IsValid());
  DCHECK_GE(iovecs.RemainingBytes(), 1);

  ssize_t total = 0;
  for (const auto& iov : iovecs.RemainingSpan()) {
    Byte* buf = reinterpret_cast<Byte*>(iov.iov_base);
    const size_t len = iov.iov_len;
    const ssize_t n = read(buf, len);
    if (n <= 0) return total ?: n;
    iovecs.Advance(n);
    total += n;
    if (static_cast<size_t>(n) < len) break;
  }
  return total;
}

void MemStreamChannel::Shutdown() {
  in_pipe_->Shutdown();
  out_pipe_->Shutdown();
}

std::string MemStreamChannel::ToString() const {
  return absl::StrFormat("MemStreamChannel: error_rate=%d%%", error_rate_);
}

bool MemStreamChannel::random(const int threshold) {
  absl::MutexLock _(bitgen_mu_);
  return util::Random<int>(bitgen_, 1, 100) <= threshold;
}

}  // namespace peregrine::internal::testing
