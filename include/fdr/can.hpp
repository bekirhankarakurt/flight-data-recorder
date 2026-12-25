#pragma once

#include <cstdint>
#include <functional>
#include <istream>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

#include "fdr/fd.hpp"
#include "fdr/record.hpp"
#include "fdr/sink.hpp"
#include "fdr/source.hpp"

namespace fdr {

// SocketCAN identifier flags, stored in CanFrame::can_id.
constexpr std::uint32_t kCanEffFlag = 0x80000000U;
constexpr std::uint32_t kCanRtrFlag = 0x40000000U;
constexpr std::uint32_t kCanErrFlag = 0x20000000U;
constexpr std::uint32_t kCanSffMask = 0x000007FFU;
constexpr std::uint32_t kCanEffMask = 0x1FFFFFFFU;
constexpr std::uint32_t kCanErrMask = 0x1FFFFFFFU;

// Payload flag bits (not the SocketCAN canfd_frame.flags values).
constexpr std::uint8_t kCanFlagFd = 0x01U;
constexpr std::uint8_t kCanFlagBrs = 0x02U;
constexpr std::uint8_t kCanFlagEsi = 0x04U;

constexpr std::uint8_t kCanMaxDlen = 8;
constexpr std::uint8_t kCanFdMaxDlen = 64;
constexpr std::size_t kCanMtu = 16;
constexpr std::size_t kCanFdMtu = 72;
constexpr std::size_t kCanPayloadHeader = 6;

// One classical CAN or CAN FD frame.
struct CanFrame {
  std::uint32_t can_id = 0;  // identifier plus EFF/RTR/ERR flags
  std::uint8_t flags = 0;    // bit0 FD, bit1 BRS, bit2 ESI
  std::uint8_t length = 0;   // data length, or requested DLC for RTR
  std::uint8_t data[kCanFdMaxDlen]{};
};

[[nodiscard]] inline bool operator==(const CanFrame& a, const CanFrame& b) noexcept {
  if (a.can_id != b.can_id || a.flags != b.flags || a.length != b.length) {
    return false;
  }
  if ((a.can_id & kCanRtrFlag) != 0) {
    return true;
  }
  for (std::uint8_t i = 0; i < a.length; ++i) {
    if (a.data[i] != b.data[i]) {
      return false;
    }
  }
  return true;
}

// True when the frame fields are a legal classical CAN or CAN FD frame.
[[nodiscard]] bool valid_can_frame(const CanFrame& frame) noexcept;

// Encodes a CAN record payload: little-endian u32 can_id, u8 flags, u8 length,
// then the data bytes (none for RTR). Throws std::invalid_argument if the
// frame is not valid.
[[nodiscard]] std::vector<std::uint8_t> encode_can_payload(const CanFrame& frame);

// Decodes a CAN record payload. Returns false when the bytes are not a valid
// CAN payload.
[[nodiscard]] bool decode_can_payload(const std::uint8_t* data, std::size_t size,
                                      CanFrame& out) noexcept;
[[nodiscard]] bool decode_can_payload(const std::vector<std::uint8_t>& payload,
                                      CanFrame& out) noexcept;

// Builds a record from a CAN frame.
[[nodiscard]] Record can_frame_to_record(std::uint64_t timestamp_us, std::uint16_t channel,
                                         const CanFrame& frame);

// Interprets a SocketCAN read: 16-byte classical frame or 72-byte CAN FD frame
// in host byte order. Returns false when the size or fields are invalid.
[[nodiscard]] bool can_frame_from_socket(const std::uint8_t* data, std::size_t nbytes,
                                         CanFrame& out) noexcept;

// Parses one candump -L frame token such as "123#DEADBEEF" or "123##4AABB".
// Throws std::invalid_argument when the text is malformed.
[[nodiscard]] CanFrame parse_candump_frame(const std::string& text);

// Formats a frame as a candump -L token (uppercase hex, no timestamp).
[[nodiscard]] std::string format_candump_frame(const CanFrame& frame);

struct CandumpLine {
  std::uint64_t timestamp_us = 0;
  std::string iface;
  CanFrame frame;
};

// Parses one candump -L line: "(sec.usec) iface frame". Throws
// std::invalid_argument when the line is malformed.
[[nodiscard]] CandumpLine parse_candump_line(const std::string& line_in);

// Formats a canonical candump -L line, including the trailing newline.
[[nodiscard]] std::string format_candump_line(std::uint64_t timestamp_us, const std::string& iface,
                                              const CanFrame& frame);

// Forces timestamps to be non-decreasing by clamping backwards steps.
class TimestampClamp {
 public:
  void seed(std::uint64_t timestamp_us) noexcept;
  [[nodiscard]] std::uint64_t apply(std::uint64_t timestamp_us) noexcept;
  [[nodiscard]] std::uint64_t clamped() const noexcept { return clamped_; }

 private:
  bool has_last_ = false;
  std::uint64_t last_us_ = 0;
  std::uint64_t clamped_ = 0;
};

// Records classical CAN and CAN FD frames from a SocketCAN interface.
class CanSource final : public Source {
 public:
  // `idle_ms` ends the source after that much silence (0 = wait forever).
  // `should_stop` is polled about every 100 ms. Throws std::runtime_error
  // when the interface does not exist.
  CanSource(std::string iface, std::uint16_t channel, std::uint32_t idle_ms,
            std::function<bool()> should_stop);
  [[nodiscard]] bool next(Record& out) override;

 private:
  UniqueFd fd_;
  std::string iface_;
  std::uint16_t channel_;
  std::uint32_t idle_ms_;
  std::function<bool()> should_stop_;
  bool fd_enabled_ = false;
  bool timestamp_ns_ = false;
};

// Imports a candump -L log. A malformed line throws std::runtime_error that
// names the line number, after earlier records have already been produced.
class CandumpSource final : public Source {
 public:
  // `path` is a file name, or "-" for stdin. `should_stop` is polled between
  // lines.
  CandumpSource(const std::string& path, std::uint16_t channel,
                std::function<bool()> should_stop);
  [[nodiscard]] bool next(Record& out) override;

 private:
  std::unique_ptr<std::istream> owned_;
  std::istream* in_ = nullptr;
  std::string path_;
  std::uint16_t channel_;
  std::function<bool()> should_stop_;
  std::uint64_t line_no_ = 0;
};

// Writes CAN records as candump -L lines. Records whose payload is not a valid
// CAN frame are skipped and counted in skipped().
class CandumpSink final : public Sink {
 public:
  CandumpSink(std::ostream& out, std::string iface);
  void emit(const Record& record) override;
  [[nodiscard]] std::uint64_t skipped() const noexcept { return skipped_; }
  [[nodiscard]] std::uint64_t written() const noexcept { return written_; }

 private:
  std::ostream* out_;
  std::string iface_;
  std::uint64_t skipped_ = 0;
  std::uint64_t written_ = 0;
};

}  // namespace fdr
