#include "fdr/writer.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include "fdr/segment.hpp"

namespace fdr {
namespace {

// Reserves `bytes` of disk space so later appends cannot fail with ENOSPC and
// do not fragment the file. Falls back to a sparse file where unsupported.
void reserve(const UniqueFd& fd, std::uint64_t bytes, const std::filesystem::path& path) {
  const int rc = ::posix_fallocate(fd.get(), 0, static_cast<off_t>(bytes));
  if (rc == 0) {
    return;
  }
  if (rc != EOPNOTSUPP && rc != EINVAL) {
    throw std::system_error(rc, std::generic_category(), "fallocate " + path.string());
  }
  if (::ftruncate(fd.get(), static_cast<off_t>(bytes)) != 0) {
    throw_errno("truncate", path);
  }
}

}  // namespace

Writer::Writer(WriterConfig config)
    : config_(std::move(config)),
      retention_(config_.retention),
      retention_due_(config_.retention.enabled()) {
  if (config_.segment_bytes < kMinSegmentBytes) {
    throw std::invalid_argument("segment_bytes must be at least 4096");
  }
  if (config_.batch_records == 0) {
    throw std::invalid_argument("batch_records must be at least 1");
  }
  if (config_.retention.max_bytes != 0 &&
      config_.retention.max_bytes / 2 < config_.segment_bytes) {
    throw std::invalid_argument("retention size limit must be at least two segments");
  }
  std::filesystem::create_directories(config_.dir);
  recovery_ = recover(config_.dir, true);
  const auto newest = std::find_if(recovery_.segments.rbegin(), recovery_.segments.rend(),
                                   [](const SegmentReport& s) { return s.records != 0; });
  if (newest != recovery_.segments.rend()) {
    last_timestamp_us_ = newest->last_timestamp_us;
    has_last_timestamp_ = true;
  }
  if (!recovery_.segments.empty()) {
    // Without a valid header the last segment may not even have room reserved for
    // one, so it is left as it is and the next append starts a new segment.
    const SegmentReport& last = recovery_.segments.back();
    const bool resume = last.header_ok;
    std::for_each(recovery_.segments.begin(), recovery_.segments.end() - (resume ? 1 : 0),
                  [this](const SegmentReport& s) {
                    retention_.add({s.sequence, s.path, s.valid_end, s.base_timestamp_us,
                                    std::max(s.base_timestamp_us, s.last_timestamp_us)});
                  });
    if (resume) {
      resume_segment(last);
    } else {
      next_sequence_ = last.sequence + 1;
    }
  }
  last_sync_ = std::chrono::steady_clock::now();
}

Writer::~Writer() {
  try {
    close();
  } catch (const std::exception& e) {
    // Destructors must not throw; call close() to handle errors yourself.
    std::cerr << "fdr: failed to finalise segment: " << e.what() << "\n";
  }
}

void Writer::resume_segment(const SegmentReport& segment) {
  fd_ = open_file(segment.path, O_WRONLY);
  segment_path_ = segment.path;
  offset_ = segment.valid_end;
  segment_base_us_ = segment.base_timestamp_us;
  next_sequence_ = segment.sequence + 1;
  if (config_.preallocate && offset_ < config_.segment_bytes) {
    reserve(fd_, config_.segment_bytes, segment_path_);
  }
}

void Writer::open_new_segment(std::uint64_t base_timestamp_us) {
  const std::uint32_t sequence = next_sequence_;
  segment_path_ = config_.dir / segment_file_name(sequence);
  fd_ = open_file(segment_path_, O_WRONLY | O_CREAT | O_EXCL, 0644);
  std::uint8_t header[kSegmentHeaderSize];
  encode_segment_header({sequence, base_timestamp_us}, header);
  pwrite_all(fd_, header, sizeof(header), 0, segment_path_);
  if (config_.preallocate) {
    reserve(fd_, config_.segment_bytes, segment_path_);
  }
  sync_directory(config_.dir);
  offset_ = kSegmentHeaderSize;
  segment_base_us_ = base_timestamp_us;
  next_sequence_ = sequence + 1;
  retention_due_ = config_.retention.enabled();
  ++stats_.segments_created;
}

void Writer::finalize_segment() {
  if (!fd_.valid()) {
    return;
  }
  if (::ftruncate(fd_.get(), static_cast<off_t>(offset_)) != 0) {
    throw_errno("truncate", segment_path_);
  }
  if (config_.sync != SyncPolicy::kNone) {
    if (::fdatasync(fd_.get()) != 0) {
      throw_errno("sync", segment_path_);
    }
    ++stats_.syncs;
    unsynced_ = 0;
  }
  fd_.reset();
  retention_.add({next_sequence_ - 1, segment_path_, offset_, segment_base_us_,
                  std::max(segment_base_us_, last_timestamp_us_)});
}

void Writer::sync() {
  if (!fd_.valid() || unsynced_ == 0) {
    return;
  }
  if (::fdatasync(fd_.get()) != 0) {
    throw_errno("sync", segment_path_);
  }
  ++stats_.syncs;
  unsynced_ = 0;
  last_sync_ = std::chrono::steady_clock::now();
}

void Writer::apply_sync_policy() {
  switch (config_.sync) {
    case SyncPolicy::kNone:
      break;
    case SyncPolicy::kEveryRecord:
      sync();
      break;
    case SyncPolicy::kBatch:
      if (unsynced_ >= config_.batch_records) {
        sync();
      }
      break;
    case SyncPolicy::kInterval:
      if (std::chrono::steady_clock::now() - last_sync_ >= config_.interval) {
        sync();
      }
      break;
  }
}

void Writer::enforce_retention() {
  // The active segment counts with its full size, so the limit also holds while
  // it fills up. Between two segments the newest completed one is kept, so a
  // crash at that point cannot leave the recording empty.
  const bool between_segments = !fd_.valid();
  const std::uint64_t active_bytes =
      between_segments ? config_.segment_bytes : std::max(offset_, config_.segment_bytes);
  const RetentionResult result =
      retention_.enforce(active_bytes, last_timestamp_us_, between_segments);
  if (result.removed_segments != 0) {
    sync_directory(config_.dir);
  }
  stats_.segments_removed += result.removed_segments;
  stats_.bytes_removed += result.removed_bytes;
  stats_.retention_failures += result.problems.size();
  for (const std::string& problem : result.problems) {
    std::cerr << "fdr: retention: " << problem << "\n";
  }
}

void Writer::append(const Record& record) {
  if (has_last_timestamp_ && record.timestamp_us < last_timestamp_us_) {
    throw std::invalid_argument("timestamp went backwards");
  }
  frame_.clear();
  encode_frame(record, frame_);
  if (kSegmentHeaderSize + frame_.size() > config_.segment_bytes) {
    throw std::length_error("record does not fit in a segment");
  }
  if (fd_.valid() && offset_ + frame_.size() > config_.segment_bytes) {
    finalize_segment();
  }
  if (!fd_.valid()) {
    if (config_.retention.enabled()) {
      enforce_retention();  // make room before the new segment takes up space
    }
    open_new_segment(record.timestamp_us);
  }
  pwrite_all(fd_, frame_.data(), frame_.size(), offset_, segment_path_);
  offset_ += frame_.size();
  last_timestamp_us_ = record.timestamp_us;
  has_last_timestamp_ = true;
  ++stats_.records;
  stats_.bytes += frame_.size();
  ++unsynced_;
  apply_sync_policy();
  if (retention_due_) {
    retention_due_ = false;
    enforce_retention();
  }
}

void Writer::close() { finalize_segment(); }

}  // namespace fdr
