/*
 * HeavenBench — Microprofiler frame scope
 *
 * RAII helper that opens one profiler frame on construction and closes it
 * with the recorded outcome on destruction.
 */
#ifndef HEAVENBENCH_SRC_APP_TRACE_ITERATION_H_
#define HEAVENBENCH_SRC_APP_TRACE_ITERATION_H_

#include "benchmark/microprofiler.h"

#include <cstdint>

namespace heaven {

struct TraceIteration {
    profile::Recorder& recorder;
    profile::Context context;
    profile::FrameKind kind = profile::FrameKind::Render;
    profile::FrameOutcome outcome = profile::FrameOutcome::Rejected;
    TraceIteration(profile::Recorder& rec, profile::Context c,
                   profile::FrameKind k = profile::FrameKind::Render) : recorder(rec), context(c), kind(k) {
        recorder.set_frame_context(context);
        recorder.frame_begin(context, kind);
    }
    void finish(profile::FrameOutcome result, uint64_t submission = 0) {
        context.submission_id = submission;
        outcome = result;
    }
    ~TraceIteration() { recorder.frame_end(context, outcome, kind); }
};

} // namespace heaven

#endif // HEAVENBENCH_SRC_APP_TRACE_ITERATION_H_
