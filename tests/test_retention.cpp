#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>

#include "fdr/reader.hpp"
#include "fdr/recovery.hpp"
#include "fdr/retention.hpp"
#include "fdr/segment.hpp"
#include "fdr/writer.hpp"
#include "testing.hpp"

// Age limits compare record timestamps, so these tests control time through the
// records they write and never sleep.

namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t kSegmentBytes = 4096;
constexpr std::size_t kPayload = 100;
// Records of this size that fit in one segment, and the resulting file size.
constexpr std::size_t kPerSegment =
    (kSegmentBytes - fdr::kSegmentHeaderSize) / (kPayload + 24);
constexpr std::uint64_t kFullSegment = fdr::kSegmentHeaderSize + kPerSegment * (kPayload + 24);

// Equally sized records, one per millisecond.
std::vector<fdr::Record> steady_records(std::size_t count, std::uint64_t start_us = 1000000) {
  std::vector<fdr::Record> records(count);
  for (std::size_t i = 0; i < count; ++i) {
    records[i].timestamp_us = start_us + i * 1000;
    records[i].payload.assign(kPayload, static_cast<std::uint8_t>(i & 0xFFU));
  }
  return records;
}

fdr::WriterConfig make_config(const fs::path& dir, fdr::RetentionLimits limits) {
  fdr::WriterConfig config;
  config.dir = dir;
  config.segment_bytes = kSegmentBytes;
  config.sync = fdr::SyncPolicy::kNone;
  config.retention = limits;
  return config;
}

std::vector<fdr::Record> read_back(const fs::path& dir) {
  std::vector<fdr::Record> out;
  fdr::Reader(dir).query(0, UINT64_MAX, [&](const fdr::Record& r) {
    out.push_back(r);
    return true;
  });
  return out;
}

std::uint64_t bytes_on_disk(const fs::path& dir) {
  std::uint64_t total = 0;
  for (const auto& f : fdr::list_segments(dir)) {
    total += fs::file_size(f.path);
  }
  return total;
}

std::vector<std::uint32_t> sequences(const fs::path& dir) {
  std::vector<std::uint32_t> out;
  for (const auto& f : fdr::list_segments(dir)) {
    out.push_back(f.sequence);
  }
  return out;
}

bool is_suffix(const std::vector<fdr::Record>& tail, const std::vector<fdr::Record>& all) {
  return tail.size() <= all.size() && std::equal(tail.rbegin(), tail.rend(), all.rbegin());
}

void write_text(const fs::path& path, const std::string& text) {
  std::ofstream(path, std::ios::binary) << text;
}

std::string read_text(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Writes a segment file holding one record and returns its description.
fdr::CompletedSegment make_segment(const fs::path& dir, std::uint32_t sequence,
                                   std::uint64_t timestamp_us) {
  std::vector<std::uint8_t> data(fdr::kSegmentHeaderSize);
  fdr::encode_segment_header({sequence, timestamp_us}, data.data());
  fdr::Record r;
  r.timestamp_us = timestamp_us;
  fdr::encode_frame(r, data);
  fdr::CompletedSegment segment;
  segment.sequence = sequence;
  segment.path = dir / fdr::segment_file_name(sequence);
  segment.bytes = data.size();
  segment.base_timestamp_us = timestamp_us;
  segment.last_timestamp_us = timestamp_us;
  write_text(segment.path, std::string(data.begin(), data.end()));
  return segment;
}

bool rejects(const fdr::WriterConfig& config) {
  try {
    const fdr::Writer writer(config);
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

}  // namespace

TEST(retention_is_off_by_default) {
  fdr_test::TempDir dir;
  const auto records = steady_records(kPerSegment * 10);
  fdr::WriterConfig config;
  CHECK(!config.retention.enabled());
  config.dir = dir.path();
  config.segment_bytes = kSegmentBytes;
  fdr::Writer writer(config);
  for (const auto& r : records) {
    writer.append(r);
  }
  writer.close();
  CHECK_EQ(writer.stats().segments_removed, std::uint64_t{0});
  CHECK_EQ(fdr::list_segments(dir.path()).size(), std::size_t{10});
  CHECK(read_back(dir.path()) == records);
}

TEST(size_cap_holds_after_every_append_and_keeps_the_newest_records) {
  for (const bool preallocate : {true, false}) {
    fdr_test::TempDir dir;
    const auto records = fdr_test::make_records(1500, 31);
    const std::uint64_t cap = 4 * kSegmentBytes;
    auto config = make_config(dir.path(), {cap, 0});
    config.preallocate = preallocate;
    fdr::Writer writer(config);
    std::uint64_t peak = 0;
    for (const auto& r : records) {
      writer.append(r);
      peak = std::max(peak, bytes_on_disk(dir.path()));
    }
    writer.close();
    CHECK(peak <= cap);
    CHECK(peak > cap / 2);
    CHECK(writer.stats().segments_removed > 0);
    CHECK_EQ(writer.stats().retention_failures, std::uint64_t{0});

    const auto kept = read_back(dir.path());
    CHECK(!kept.empty());
    CHECK(kept.size() < records.size());
    CHECK(is_suffix(kept, records));
    const auto seq = sequences(dir.path());
    CHECK_EQ(seq.front(), static_cast<std::uint32_t>(writer.stats().segments_removed + 1));
    CHECK_EQ(seq.back(), static_cast<std::uint32_t>(writer.stats().segments_created));
    CHECK_EQ(seq.size(), std::size_t{seq.back() - seq.front() + 1});
  }
}

TEST(age_cap_removes_segments_by_record_time) {
  fdr_test::TempDir dir;
  // Two and a half segments of history at one record per millisecond.
  const std::uint64_t age = kPerSegment * 2500;
  const auto records = steady_records(kPerSegment * 8);
  fdr::Writer writer(make_config(dir.path(), {0, age}));
  for (const auto& r : records) {
    writer.append(r);
  }
  // Segment 8 started at t; the last records of segments 7, 6 and 5 are 1 ms,
  // 1 segment + 1 ms and 2 segments + 1 ms older, segment 4 is past the limit.
  CHECK(sequences(dir.path()) == (std::vector<std::uint32_t>{5, 6, 7, 8}));
  CHECK_EQ(writer.stats().segments_removed, std::uint64_t{4});
  CHECK_EQ(writer.stats().bytes_removed, 4 * kFullSegment);
  writer.close();
  CHECK(is_suffix(read_back(dir.path()), records));
}

TEST(age_limit_is_exclusive_and_tolerates_older_now) {
  fdr_test::TempDir dir;
  fdr::SegmentRetention retention({0, 1000});
  const auto segment = make_segment(dir.path(), 1, 5000);
  retention.add(segment);
  CHECK_EQ(retention.enforce(0, 0, false).removed_segments, std::uint64_t{0});
  CHECK_EQ(retention.enforce(0, 6000, false).removed_segments, std::uint64_t{0});
  CHECK(fs::exists(segment.path));
  CHECK_EQ(retention.enforce(0, 6001, true).removed_segments, std::uint64_t{0});
  const auto result = retention.enforce(0, 6001, false);
  CHECK_EQ(result.removed_segments, std::uint64_t{1});
  CHECK_EQ(result.removed_bytes, segment.bytes);
  CHECK(result.problems.empty());
  CHECK(!fs::exists(segment.path));
}

TEST(size_limit_is_inclusive_and_does_not_overflow) {
  fdr_test::TempDir dir;
  const auto first = make_segment(dir.path(), 1, 10);
  const auto second = make_segment(dir.path(), 2, 20);
  fdr::SegmentRetention retention({first.bytes + second.bytes + 100, 0});
  retention.add(first);
  retention.add(second);
  CHECK_EQ(retention.enforce(100, 20, false).removed_segments, std::uint64_t{0});
  CHECK_EQ(retention.enforce(101, 20, false).removed_segments, std::uint64_t{1});
  CHECK(!fs::exists(first.path));
  CHECK(fs::exists(second.path));
  CHECK_EQ(retention.enforce(UINT64_MAX, 20, false).removed_segments, std::uint64_t{1});
  CHECK(!fs::exists(second.path));
}

TEST(combined_limits_apply_whichever_is_stricter) {
  fdr_test::TempDir by_size;
  fdr_test::TempDir by_age;
  const auto records = steady_records(kPerSegment * 8);
  {
    fdr::Writer writer(make_config(by_size.path(), {2 * kSegmentBytes, UINT64_MAX}));
    fdr::Writer other(make_config(by_age.path(), {UINT64_MAX, 1}));
    for (const auto& r : records) {
      writer.append(r);
      other.append(r);
    }
  }
  CHECK(sequences(by_size.path()) == (std::vector<std::uint32_t>{7, 8}));
  CHECK(sequences(by_age.path()) == (std::vector<std::uint32_t>{8}));
}

TEST(resumed_segment_survives_even_when_its_records_expired) {
  fdr_test::TempDir dir;
  const auto old_records = steady_records(kPerSegment * 3 + 5);
  fdr_test::write_all(dir.path(), old_records, kSegmentBytes);
  fdr::Writer writer(make_config(dir.path(), {0, 1000}));
  CHECK_EQ(fdr::list_segments(dir.path()).size(), std::size_t{4});  // opening removes nothing
  const auto fresh = steady_records(1, 3600000000ULL);
  writer.append(fresh[0]);
  writer.close();
  CHECK(sequences(dir.path()) == (std::vector<std::uint32_t>{4}));
  std::vector<fdr::Record> expected(old_records.end() - 5, old_records.end());
  expected.push_back(fresh[0]);
  CHECK(read_back(dir.path()) == expected);
}

TEST(opening_without_appending_removes_nothing) {
  fdr_test::TempDir dir;
  const auto records = steady_records(kPerSegment * 6);
  fdr_test::write_all(dir.path(), records, kSegmentBytes);
  {
    fdr::Writer writer(make_config(dir.path(), {2 * kSegmentBytes, 1}));
    writer.close();
  }
  CHECK(read_back(dir.path()) == records);
}

TEST(existing_recording_is_cut_to_the_cap_on_first_append) {
  fdr_test::TempDir dir;
  fdr_test::write_all(dir.path(), steady_records(kPerSegment * 9 + 1), kSegmentBytes);
  fdr::Writer writer(make_config(dir.path(), {3 * kSegmentBytes, 0}));
  writer.append(steady_records(1, 900000000)[0]);
  CHECK(sequences(dir.path()) == (std::vector<std::uint32_t>{8, 9, 10}));
  CHECK(bytes_on_disk(dir.path()) <= 3 * kSegmentBytes);
}

TEST(pruned_recording_recovers_after_a_crash_and_continues) {
  fdr_test::TempDir dir;
  fdr_test::TempDir crashed;
  const auto records = steady_records(kPerSegment * 6 + 3);
  fdr::Writer writer(make_config(dir.path(), {3 * kSegmentBytes, 0}));
  for (const auto& r : records) {
    writer.append(r);
  }
  fs::copy(dir.path(), crashed.path(), fs::copy_options::recursive);
  const auto report = fdr::recover(crashed.path(), true);
  CHECK(!report.damaged());
  CHECK_EQ(report.segments.front().sequence, std::uint32_t{5});
  CHECK_EQ(report.records, kPerSegment * 2 + 3);
  CHECK(is_suffix(read_back(crashed.path()), records));

  fdr_test::write_all(crashed.path(), steady_records(kPerSegment, 900000000), kSegmentBytes);
  CHECK(sequences(crashed.path()) == (std::vector<std::uint32_t>{5, 6, 7, 8}));

  // Range queries start at the oldest remaining record.
  const fdr::Reader reader(crashed.path());
  const std::uint64_t first = records[kPerSegment * 4].timestamp_us;
  CHECK_EQ(reader.summary().first_timestamp_us, first);
  const auto count_all = [](const fdr::Record&) { return true; };
  CHECK_EQ(reader.query(0, first - 1, count_all), std::size_t{0});
  CHECK_EQ(reader.query(0, first, count_all), std::size_t{1});
}

TEST(unrelated_files_survive) {
  fdr_test::TempDir dir;
  // The recording exists first: crash recovery (not retention) would take a tiny
  // file with the newest segment number for a half-created segment.
  fdr_test::write_all(dir.path(), steady_records(kPerSegment * 3), kSegmentBytes);
  const std::vector<std::string> names = {"notes.txt",          "fdr-000001.seg.bak",
                                          "fdr-000000.seg",     "fdr-1.seg",
                                          "xfdr-000001.seg",    "fdr-00000a.seg",
                                          "fdr-9999999999.seg", "FDR-000001.SEG.txt"};
  for (const auto& name : names) {
    write_text(dir.path() / name, "keep " + name);
  }
  // A complete recording in a subdirectory, including valid segment files.
  const auto nested = steady_records(kPerSegment * 3);
  fdr_test::write_all(dir.path() / "nested", nested, kSegmentBytes);

  fdr::Writer writer(make_config(dir.path(), {2 * kSegmentBytes, 1}));
  for (const auto& r : steady_records(kPerSegment * 8, 900000000)) {
    writer.append(r);
  }
  writer.close();
  CHECK(writer.stats().segments_removed > 0);
  CHECK_EQ(writer.stats().retention_failures, std::uint64_t{0});
  for (const auto& name : names) {
    CHECK_EQ(read_text(dir.path() / name), "keep " + name);
  }
  CHECK(read_back(dir.path() / "nested") == nested);
}

TEST(valid_segment_under_a_non_canonical_name_is_never_removed) {
  fdr_test::TempDir dir;
  auto segment = make_segment(dir.path(), 7, 100);
  const fs::path renamed = dir.path() / "fdr-7.seg";
  fs::rename(segment.path, renamed);
  segment.path = renamed;
  fdr::SegmentRetention retention({1, 1});
  retention.add(segment);
  const auto result = retention.enforce(0, 1000000, false);
  CHECK_EQ(result.removed_segments, std::uint64_t{0});
  CHECK(fs::exists(renamed));
}

TEST(segment_header_must_match_the_recording) {
  fdr_test::TempDir dir;
  fdr::SegmentRetention retention({1, 1});
  auto wrong_time = make_segment(dir.path(), 1, 100);
  wrong_time.base_timestamp_us = 101;
  retention.add(wrong_time);
  const auto wrong_sequence = make_segment(dir.path(), 2, 200);
  fs::copy_file(make_segment(dir.path(), 3, 200).path, wrong_sequence.path,
                fs::copy_options::overwrite_existing);
  retention.add(wrong_sequence);
  const auto result = retention.enforce(0, 1000000, false);
  CHECK_EQ(result.removed_segments, std::uint64_t{0});
  CHECK_EQ(fdr::list_segments(dir.path()).size(), std::size_t{3});
}

TEST(symlinks_are_neither_followed_nor_removed) {
  fdr_test::TempDir dir;
  fdr_test::TempDir outside;
  fdr_test::write_all(dir.path(), steady_records(kPerSegment * 4 + 1), kSegmentBytes);
  const fs::path link = dir.path() / "fdr-000001.seg";
  const fs::path target = outside.path() / "fdr-000001.seg";
  fs::copy_file(link, target);
  fs::remove(link);
  fs::create_symlink(target, link);
  const std::string before = read_text(target);

  fdr::Writer writer(make_config(dir.path(), {2 * kSegmentBytes, 1}));
  for (const auto& r : steady_records(kPerSegment * 4, 900000000)) {
    writer.append(r);
  }
  writer.close();
  CHECK(writer.stats().segments_removed > 0);
  CHECK(fs::is_symlink(link));
  CHECK(read_text(target) == before);
}

TEST(files_replaced_while_recording_are_left_in_place_and_reported) {
  fdr_test::TempDir dir;
  fdr_test::TempDir outside;
  fdr_test::write_all(dir.path(), steady_records(kPerSegment * 5 + 1), kSegmentBytes);
  fdr::Writer writer(make_config(dir.path(), {2 * kSegmentBytes, 0}));

  const fs::path as_directory = dir.path() / "fdr-000001.seg";
  const fs::path as_text = dir.path() / "fdr-000002.seg";
  const fs::path as_link = dir.path() / "fdr-000003.seg";
  const fs::path target = outside.path() / "target.seg";
  fs::remove(as_directory);
  fs::create_directory(as_directory);
  write_text(as_directory / "inner.txt", "inner");
  write_text(as_text, "somebody else's data");
  fs::copy_file(as_link, target);
  fs::remove(as_link);
  fs::create_symlink(target, as_link);

  const auto more = steady_records(kPerSegment * 2, 900000000);
  for (const auto& r : more) {
    writer.append(r);
  }
  writer.close();
  CHECK_EQ(writer.stats().records, std::uint64_t{more.size()});
  CHECK_EQ(writer.stats().retention_failures, std::uint64_t{3});
  CHECK_EQ(read_text(as_directory / "inner.txt"), std::string("inner"));
  CHECK_EQ(read_text(as_text), std::string("somebody else's data"));
  CHECK(fs::is_symlink(as_link));
  CHECK(fs::exists(target));
  CHECK(!fs::exists(dir.path() / "fdr-000004.seg"));
}

TEST(segment_already_gone_is_not_a_failure) {
  fdr_test::TempDir dir;
  const auto segment = make_segment(dir.path(), 1, 100);
  fdr::SegmentRetention retention({1, 0});
  retention.add(segment);
  fs::remove(segment.path);
  const auto result = retention.enforce(0, 100, false);
  CHECK_EQ(result.removed_segments, std::uint64_t{0});
  CHECK(result.problems.empty());
}

TEST(failed_deletion_is_reported_once_and_retried_without_stopping) {
  if (::geteuid() == 0) {
    std::cout << "note: running as root, directory permissions cannot block deletion\n";
    return;
  }
  fdr_test::TempDir dir;
  fdr_test::write_all(dir.path(), steady_records(kPerSegment * 5 + 1), kSegmentBytes);
  fdr::Writer writer(make_config(dir.path(), {2 * kSegmentBytes, 0}));
  const auto more = steady_records(40, 900000000);

  fs::permissions(dir.path(), fs::perms::owner_read | fs::perms::owner_exec);
  writer.append(more[0]);
  fs::permissions(dir.path(), fs::perms::owner_all);
  CHECK_EQ(writer.stats().records, std::uint64_t{1});
  CHECK_EQ(writer.stats().segments_removed, std::uint64_t{0});
  CHECK_EQ(writer.stats().retention_failures, std::uint64_t{4});
  CHECK_EQ(fdr::list_segments(dir.path()).size(), std::size_t{6});

  for (std::size_t i = 1; i < more.size(); ++i) {
    writer.append(more[i]);
  }
  writer.close();
  CHECK_EQ(writer.stats().segments_removed, std::uint64_t{5});
  CHECK_EQ(writer.stats().retention_failures, std::uint64_t{4});
  CHECK(sequences(dir.path()) == (std::vector<std::uint32_t>{6, 7}));
}

TEST(size_limit_must_hold_two_segments) {
  fdr_test::TempDir dir;
  const fs::path target = dir.path() / "rec";
  CHECK(rejects(make_config(target, {1, 0})));
  CHECK(rejects(make_config(target, {2 * kSegmentBytes - 1, 0})));
  auto huge = make_config(target, {UINT64_MAX, 0});
  huge.segment_bytes = UINT64_MAX;
  CHECK(rejects(huge));
  CHECK(!fs::exists(target));
  CHECK(!rejects(make_config(target, {2 * kSegmentBytes, 0})));
}

TEST(reader_skips_segments_removed_after_it_was_opened) {
  fdr_test::TempDir dir;
  const auto records = steady_records(kPerSegment * 4);
  fdr_test::write_all(dir.path(), records, kSegmentBytes);
  const fdr::Reader reader(dir.path());
  fs::remove(dir.path() / "fdr-000001.seg");
  std::vector<fdr::Record> got;
  reader.query(0, UINT64_MAX, [&](const fdr::Record& r) {
    got.push_back(r);
    return true;
  });
  CHECK_EQ(got.size(), kPerSegment * 3);
  CHECK(is_suffix(got, records));
}
