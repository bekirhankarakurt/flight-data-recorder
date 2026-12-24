#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <string>
#include <vector>

namespace fdr {

// Opt-in limits for ring-buffer recording. Zero means unlimited.
struct RetentionLimits {
  std::uint64_t max_bytes = 0;   // completed segments plus the full active segment
  std::uint64_t max_age_us = 0;  // newest record minus the last record of a segment

  [[nodiscard]] bool enabled() const noexcept { return max_bytes != 0 || max_age_us != 0; }
};

struct CompletedSegment {
  std::uint32_t sequence = 0;
  std::filesystem::path path;
  std::uint64_t bytes = 0;
  std::uint64_t base_timestamp_us = 0;  // from the segment header
  std::uint64_t last_timestamp_us = 0;
};

struct RetentionResult {
  std::uint64_t removed_segments = 0;
  std::uint64_t removed_bytes = 0;
  std::vector<std::string> problems;  // one message per segment that was not removed
};

// Removes the oldest completed segments of one recording once a limit is
// exceeded. Only files passed to add() are ever considered; the directory is
// never searched. Both add() and the removal itself verify that the path is a
// regular file (not a symlink) with the canonical segment name and a valid
// header that carries the expected sequence number and base timestamp.
//
// Age is measured in record time, not wall-clock time.
class SegmentRetention {
 public:
  explicit SegmentRetention(RetentionLimits limits) noexcept : limits_(limits) {}

  // Registers a completed segment; call in recording order. A file that cannot
  // be verified is ignored: it is neither counted nor removed.
  void add(CompletedSegment segment);

  // Removes segments, oldest first, until the rest and `active_bytes` fit the
  // limits. With `keep_newest` the newest completed segment survives. Does not
  // throw on file system errors: a segment that cannot be removed is reported
  // once, no longer counted against the size limit (so that it does not push
  // out newer data) and retried on every later call.
  [[nodiscard]] RetentionResult enforce(std::uint64_t active_bytes, std::uint64_t now_us,
                                        bool keep_newest);

 private:
  [[nodiscard]] bool exceeds_limits(const CompletedSegment& oldest, std::uint64_t active_bytes,
                                    std::uint64_t now_us) const noexcept;
  void dispose(CompletedSegment segment, bool is_retry, RetentionResult& result);

  RetentionLimits limits_;
  std::deque<CompletedSegment> segments_;  // oldest first
  std::uint64_t total_bytes_ = 0;          // of segments_
  std::vector<CompletedSegment> stuck_;    // removal failed, retried later
};

}  // namespace fdr
