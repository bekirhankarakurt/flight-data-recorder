# Changelog

All notable changes to this project are documented here.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project uses [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added
- Segment retention (ring-buffer mode): `record --max-total-kib` and `--max-age-s`, or `WriterConfig::retention`, delete the oldest completed segments. Off by default.
- Typed CSV columns: `export --channel N --decode name:type,...` decodes a channel's payload into one column per field. The default CSV format is unchanged.
- CAN bus recording: `record --source can --iface IFACE` reads classical CAN and CAN FD frames from SocketCAN, and `record --source candump --input FILE|-` imports a `candump -L` log. `export --format candump` writes the frames back as `candump -L` lines. Backwards timestamps are clamped and counted. A malformed candump line is reported with its line number after the records before it have been written, and the command then fails.

### Changed
- `Reader` skips segments that disappear while it is in use instead of failing, so a recording with retention can be read live.

### Fixed
- `record --segment-kib` rejects values that overflow when converted to bytes.
- Opening a recording whose last remaining segment has no valid header starts a new segment instead of appending to the damaged one, which could make the first new records unreadable.
- Only files with the exact segment name (`fdr-000001.seg`) are treated as segments. Similar names such as `fdr-1.seg` are no longer read, truncated or deleted.

## [1.0.0] - 2026-11-04

### Added
- Append-only segmented storage with CRC-32 framed records and sync markers.
- Crash recovery that truncates torn writes and trims pre-allocation padding, with resynchronisation after mid-file corruption.
- Configurable fsync policy (`none`, `every`, `batch`, `interval`) and segment pre-allocation.
- Sparse in-memory time index for time-range queries.
- `fdr` command line tool: `record`, `recover`, `info`, `export` (CSV) and `replay` (stdout or UDP, original or scaled speed).
- Deterministic telemetry simulator and UDP source so everything runs without hardware.
- Unit tests, randomised fault-injection tests and a CLI smoke test, run through CTest.
- Continuous integration (GCC, Clang, ASan/UBSan, cppcheck, clang-tidy, CodeQL), coverage and API documentation published to GitHub Pages.

[Unreleased]: https://github.com/bekirhankarakurt/flight-data-recorder/compare/v1.0.0...HEAD
[1.0.0]: https://github.com/bekirhankarakurt/flight-data-recorder/releases/tag/v1.0.0
