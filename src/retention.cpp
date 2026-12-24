#include "fdr/retention.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <system_error>
#include <utility>

#include "fdr/fd.hpp"
#include "fdr/segment.hpp"

namespace fdr {
namespace {

enum class FileCheck : std::uint8_t {
  kOwned,    // the expected segment of this recording
  kMissing,  // nothing at this path
  kForeign,  // something else, which must not be touched
  kError,    // could not be determined; errno tells why
};

FileCheck check_file(const CompletedSegment& segment) {
  if (segment.path.filename() != segment_file_name(segment.sequence)) {
    return FileCheck::kForeign;
  }
  UniqueFd fd;
  try {
    // O_NONBLOCK keeps a FIFO placed at this path from blocking the recorder.
    fd = open_file(segment.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  } catch (const std::system_error& e) {
    if (e.code().value() == ENOENT) {
      return FileCheck::kMissing;
    }
    if (e.code().value() == ELOOP) {
      return FileCheck::kForeign;  // a symlink
    }
    errno = e.code().value();
    return FileCheck::kError;
  }
  struct stat st {};
  if (::fstat(fd.get(), &st) != 0) {
    return FileCheck::kError;
  }
  if (!S_ISREG(st.st_mode)) {
    return FileCheck::kForeign;
  }
  std::uint8_t raw[kSegmentHeaderSize] = {};
  const ssize_t n = ::pread(fd.get(), raw, sizeof(raw), 0);
  if (n < 0) {
    return FileCheck::kError;
  }
  SegmentHeader header;
  const bool owned = decode_segment_header(raw, static_cast<std::size_t>(n), header) &&
                     header.sequence == segment.sequence &&
                     header.base_timestamp_us == segment.base_timestamp_us;
  return owned ? FileCheck::kOwned : FileCheck::kForeign;
}

}  // namespace

void SegmentRetention::add(CompletedSegment segment) {
  if (!limits_.enabled() || check_file(segment) != FileCheck::kOwned) {
    return;
  }
  total_bytes_ += segment.bytes;
  segments_.push_back(std::move(segment));
}

bool SegmentRetention::exceeds_limits(const CompletedSegment& oldest, std::uint64_t active_bytes,
                                      std::uint64_t now_us) const noexcept {
  const bool too_large =
      limits_.max_bytes != 0 &&
      (active_bytes > limits_.max_bytes || total_bytes_ > limits_.max_bytes - active_bytes);
  const bool too_old = limits_.max_age_us != 0 && now_us > oldest.last_timestamp_us &&
                       now_us - oldest.last_timestamp_us > limits_.max_age_us;
  return too_large || too_old;
}

void SegmentRetention::dispose(CompletedSegment segment, bool is_retry, RetentionResult& result) {
  FileCheck check = check_file(segment);
  // unlink(2) removes a directory entry and never follows a symlink.
  if (check == FileCheck::kOwned && ::unlink(segment.path.c_str()) != 0) {
    check = errno == ENOENT ? FileCheck::kMissing : FileCheck::kError;
  }
  switch (check) {
    case FileCheck::kOwned:
      ++result.removed_segments;
      result.removed_bytes += segment.bytes;
      break;
    case FileCheck::kMissing:
      break;
    case FileCheck::kForeign:
      result.problems.push_back("left " + segment.path.string() +
                                " in place: no longer a segment of this recording");
      break;
    case FileCheck::kError:
      if (!is_retry) {
        const std::error_code error(errno, std::generic_category());
        result.problems.push_back("cannot remove " + segment.path.string() + ": " +
                                  error.message());
      }
      stuck_.push_back(std::move(segment));
      break;
  }
}

RetentionResult SegmentRetention::enforce(std::uint64_t active_bytes, std::uint64_t now_us,
                                          bool keep_newest) {
  RetentionResult result;
  std::vector<CompletedSegment> retries;
  retries.swap(stuck_);
  for (CompletedSegment& segment : retries) {
    dispose(std::move(segment), true, result);
  }
  const std::size_t keep = keep_newest ? 1 : 0;
  while (segments_.size() > keep && exceeds_limits(segments_.front(), active_bytes, now_us)) {
    CompletedSegment oldest = std::move(segments_.front());
    segments_.pop_front();
    total_bytes_ -= oldest.bytes;
    dispose(std::move(oldest), false, result);
  }
  return result;
}

}  // namespace fdr
