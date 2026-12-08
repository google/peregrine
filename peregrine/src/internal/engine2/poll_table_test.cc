#include "peregrine/src/internal/engine2/poll_table.h"

#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "peregrine/src/api/transport_trace.h"
#include "peregrine/src/api/transport_types.h"
#include "peregrine/src/internal/trace/trace_context.h"
#include "peregrine/src/internal/trace/trace_event.h"
#include "peregrine/src/internal/trace/trace_recorder.h"

namespace peregrine::internal::engine2 {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;

TEST(PollTableTest, PolledLifecycleAndReapTracing) {
  TraceRecorder tracer(TraceConfig{.sample_every_n = 0});
  PollTable table(tracer);

  const Handle h(1);
  ASSERT_TRUE(table.Register(h, TraceContext(/*is_traced=*/true)));
  EXPECT_THAT(table.Poll(h), IsOkAndHolds(Status::kInProgress));

  table.Complete(h, Status::kSuccess);
  EXPECT_THAT(table.Poll(h), IsOkAndHolds(Status::kSuccess));
  EXPECT_THAT(table.Poll(h), StatusIs(absl::StatusCode::kNotFound));

  const std::vector<TraceEvent> events = tracer.Buffer().Snapshot();
  ASSERT_EQ(events.size(), 1);
  EXPECT_EQ(events[0].stage, TraceStage::kPollReaped);
  EXPECT_EQ(events[0].handle, h.value());
}

TEST(PollTableTest, ValidationDuplicateAndErase) {
  TraceRecorder tracer(TraceConfig{.sample_every_n = 0});
  PollTable table(tracer);

  EXPECT_FALSE(table.Register(kInvalidHandle, TraceContext{}));
  EXPECT_THAT(table.Poll(Handle(99)), StatusIs(absl::StatusCode::kNotFound));

  const Handle h(2);
  ASSERT_TRUE(table.Register(h, TraceContext{}));
  EXPECT_FALSE(table.Register(h, TraceContext{}));

  table.Erase(h);
  EXPECT_THAT(table.Poll(h), StatusIs(absl::StatusCode::kNotFound));
  EXPECT_TRUE(table.Register(h, TraceContext{}));
}

TEST(PollTableTest, FailureStatusReapedOnce) {
  TraceRecorder tracer(TraceConfig{.sample_every_n = 0});
  PollTable table(tracer);

  const Handle h(3);
  ASSERT_TRUE(table.Register(h, TraceContext{}));
  table.Complete(h, Status::kFailure);
  EXPECT_THAT(table.Poll(h), IsOkAndHolds(Status::kFailure));
  EXPECT_THAT(table.Poll(h), StatusIs(absl::StatusCode::kNotFound));
}

}  // namespace
}  // namespace peregrine::internal::engine2
