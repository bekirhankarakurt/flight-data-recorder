#include "fdr/can.hpp"

#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "fdr/endian.hpp"

namespace fdr {
namespace {

[[noreturn]] void throw_net(const std::string& what) {
  const int err = errno;
  throw std::system_error(err, std::generic_category(), what);
}

bool hex_digit(char c, std::uint8_t& out) noexcept {
  if (c >= '0' && c <= '9') {
    out = static_cast<std::uint8_t>(c - '0');
    return true;
  }
  if (c >= 'A' && c <= 'F') {
    out = static_cast<std::uint8_t>(c - 'A' + 10);
    return true;
  }
  if (c >= 'a' && c <= 'f') {
    out = static_cast<std::uint8_t>(c - 'a' + 10);
    return true;
  }
  return false;
}

bool parse_hex_u32(const std::string& text, std::size_t begin, std::size_t digits,
                   std::uint32_t& out) noexcept {
  if (begin + digits > text.size()) {
    return false;
  }
  std::uint32_t value = 0;
  for (std::size_t i = 0; i < digits; ++i) {
    std::uint8_t nibble = 0;
    if (!hex_digit(text[begin + i], nibble)) {
      return false;
    }
    value = (value << 4U) | nibble;
  }
  out = value;
  return true;
}

void append_hex_byte(std::string& out, std::uint8_t byte) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  out.push_back(kHex[byte >> 4U]);
  out.push_back(kHex[byte & 0x0FU]);
}

void append_hex_id(std::string& out, std::uint32_t id, int digits) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  for (int i = digits - 1; i >= 0; --i) {
    out.push_back(kHex[(id >> (4 * i)) & 0x0FU]);
  }
}

bool parse_data_bytes(const std::string& text, std::size_t begin, std::uint8_t max_len,
                      CanFrame& frame) {
  const std::size_t hex = text.size() - begin;
  if ((hex % 2U) != 0U) {
    return false;
  }
  const std::size_t nbytes = hex / 2U;
  if (nbytes > max_len) {
    return false;
  }
  frame.length = static_cast<std::uint8_t>(nbytes);
  for (std::size_t i = 0; i < nbytes; ++i) {
    std::uint8_t hi = 0;
    std::uint8_t lo = 0;
    if (!hex_digit(text[begin + (2U * i)], hi) || !hex_digit(text[begin + (2U * i) + 1U], lo)) {
      return false;
    }
    frame.data[i] = static_cast<std::uint8_t>((hi << 4U) | lo);
  }
  return true;
}

std::uint64_t wall_clock_us() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count());
}

bool timeval_to_us(std::int64_t sec, std::int64_t frac, std::int64_t frac_per_us,
                   std::uint64_t& out) noexcept {
  if (sec < 0 || frac < 0 || frac_per_us <= 0) {
    return false;
  }
  const auto usec = static_cast<std::uint64_t>(frac / frac_per_us);
  if (usec >= 1000000U) {
    return false;
  }
  const auto seconds = static_cast<std::uint64_t>(sec);
  if (seconds > (std::numeric_limits<std::uint64_t>::max() - usec) / 1000000U) {
    return false;
  }
  out = (seconds * 1000000U) + usec;
  return true;
}

std::string strip_cr(std::string line) {
  if (!line.empty() && line.back() == '\r') {
    line.pop_back();
  }
  return line;
}

}  // namespace

bool valid_can_frame(const CanFrame& frame) noexcept {
  if ((frame.flags & static_cast<std::uint8_t>(~(kCanFlagFd | kCanFlagBrs | kCanFlagEsi))) != 0) {
    return false;
  }
  const bool fd = (frame.flags & kCanFlagFd) != 0;
  const bool rtr = (frame.can_id & kCanRtrFlag) != 0;
  const bool err = (frame.can_id & kCanErrFlag) != 0;
  const bool eff = (frame.can_id & kCanEffFlag) != 0;
  if (!fd && (frame.flags & (kCanFlagBrs | kCanFlagEsi)) != 0) {
    return false;
  }
  if (fd && rtr) {
    return false;
  }
  if (err && rtr) {
    return false;
  }
  if (err && eff) {
    return false;
  }
  if (err) {
    if ((frame.can_id & ~(kCanErrMask | kCanErrFlag)) != 0) {
      return false;
    }
  } else if (eff) {
    if ((frame.can_id & ~(kCanEffMask | kCanEffFlag | kCanRtrFlag)) != 0) {
      return false;
    }
  } else if ((frame.can_id & ~(kCanSffMask | kCanRtrFlag)) != 0) {
    return false;
  }
  if (fd) {
    return frame.length <= kCanFdMaxDlen;
  }
  return frame.length <= kCanMaxDlen;
}

std::vector<std::uint8_t> encode_can_payload(const CanFrame& frame) {
  if (!valid_can_frame(frame)) {
    throw std::invalid_argument("invalid CAN frame");
  }
  const bool rtr = (frame.can_id & kCanRtrFlag) != 0;
  const std::size_t data_bytes = rtr ? 0 : frame.length;
  std::vector<std::uint8_t> payload(kCanPayloadHeader + data_bytes);
  put_le<std::uint32_t>(payload.data(), frame.can_id);
  payload[4] = frame.flags;
  payload[5] = frame.length;
  if (data_bytes != 0) {
    std::memcpy(payload.data() + kCanPayloadHeader, frame.data, data_bytes);
  }
  return payload;
}

bool decode_can_payload(const std::uint8_t* data, std::size_t size, CanFrame& out) noexcept {
  if (data == nullptr || size < kCanPayloadHeader) {
    return false;
  }
  CanFrame frame;
  frame.can_id = get_le<std::uint32_t>(data);
  frame.flags = data[4];
  frame.length = data[5];
  if (!valid_can_frame(frame)) {
    return false;
  }
  const bool rtr = (frame.can_id & kCanRtrFlag) != 0;
  const std::size_t data_bytes = rtr ? 0 : frame.length;
  if (size != kCanPayloadHeader + data_bytes) {
    return false;
  }
  if (data_bytes != 0) {
    std::memcpy(frame.data, data + kCanPayloadHeader, data_bytes);
  }
  out = frame;
  return true;
}

bool decode_can_payload(const std::vector<std::uint8_t>& payload, CanFrame& out) noexcept {
  return decode_can_payload(payload.data(), payload.size(), out);
}

Record can_frame_to_record(std::uint64_t timestamp_us, std::uint16_t channel,
                           const CanFrame& frame) {
  Record record;
  record.timestamp_us = timestamp_us;
  record.channel = channel;
  record.payload = encode_can_payload(frame);
  return record;
}

bool can_frame_from_socket(const std::uint8_t* data, std::size_t nbytes, CanFrame& out) noexcept {
  if (data == nullptr || (nbytes != kCanMtu && nbytes != kCanFdMtu)) {
    return false;
  }
  CanFrame frame;
  std::memcpy(&frame.can_id, data, sizeof(frame.can_id));
  const bool fd = nbytes == kCanFdMtu;
  if (fd) {
    frame.flags = kCanFlagFd;
    const std::uint8_t socket_flags = data[5];
    if ((socket_flags & 0x01U) != 0) {  // CANFD_BRS
      frame.flags = static_cast<std::uint8_t>(frame.flags | kCanFlagBrs);
    }
    if ((socket_flags & 0x02U) != 0) {  // CANFD_ESI
      frame.flags = static_cast<std::uint8_t>(frame.flags | kCanFlagEsi);
    }
    frame.length = data[4];
    if (frame.length > kCanFdMaxDlen) {
      return false;
    }
    std::memcpy(frame.data, data + 8, frame.length);
  } else {
    frame.length = data[4];
    if (frame.length > kCanMaxDlen) {
      return false;
    }
    if ((frame.can_id & kCanRtrFlag) == 0) {
      std::memcpy(frame.data, data + 8, frame.length);
    }
  }
  if (!valid_can_frame(frame)) {
    return false;
  }
  out = frame;
  return true;
}

CanFrame parse_candump_frame(const std::string& text) {
  CanFrame frame;
  if (text.size() < 4) {
    throw std::invalid_argument("malformed CAN frame");
  }
  std::size_t idx = 0;
  std::uint32_t raw_id = 0;
  if (text[3] == '#') {
    if (!parse_hex_u32(text, 0, 3, raw_id) || raw_id > kCanSffMask) {
      throw std::invalid_argument("malformed CAN frame");
    }
    frame.can_id = raw_id;
    idx = 4;
  } else if (text.size() >= 9 && text[8] == '#') {
    if (!parse_hex_u32(text, 0, 8, raw_id)) {
      throw std::invalid_argument("malformed CAN frame");
    }
    if ((raw_id & kCanErrFlag) != 0) {
      if ((raw_id & (kCanEffFlag | kCanRtrFlag)) != 0) {
        throw std::invalid_argument("malformed CAN frame");
      }
      frame.can_id = raw_id;
    } else {
      if ((raw_id & ~kCanEffMask) != 0) {
        throw std::invalid_argument("malformed CAN frame");
      }
      frame.can_id = raw_id | kCanEffFlag;
    }
    idx = 9;
  } else {
    throw std::invalid_argument("malformed CAN frame");
  }

  if (idx >= text.size()) {
    if (!valid_can_frame(frame)) {
      throw std::invalid_argument("malformed CAN frame");
    }
    return frame;  // empty data, length 0
  }

  if (text[idx] == 'R' || text[idx] == 'r') {
    if ((frame.can_id & kCanErrFlag) != 0) {
      throw std::invalid_argument("malformed CAN frame");
    }
    frame.can_id |= kCanRtrFlag;
    ++idx;
    if (idx < text.size()) {
      std::uint8_t dlc = 0;
      if (!hex_digit(text[idx], dlc) || dlc > kCanMaxDlen) {
        throw std::invalid_argument("malformed CAN frame");
      }
      frame.length = dlc;
      ++idx;
    }
    if (idx != text.size()) {
      throw std::invalid_argument("malformed CAN frame");
    }
  } else if (text[idx] == '#') {
    ++idx;
    if (idx >= text.size()) {
      throw std::invalid_argument("malformed CAN frame");
    }
    std::uint8_t nibble = 0;
    if (!hex_digit(text[idx], nibble)) {
      throw std::invalid_argument("malformed CAN frame");
    }
    ++idx;
    frame.flags = kCanFlagFd;
    if ((nibble & 0x01U) != 0) {
      frame.flags = static_cast<std::uint8_t>(frame.flags | kCanFlagBrs);
    }
    if ((nibble & 0x02U) != 0) {
      frame.flags = static_cast<std::uint8_t>(frame.flags | kCanFlagEsi);
    }
    if (!parse_data_bytes(text, idx, kCanFdMaxDlen, frame)) {
      throw std::invalid_argument("malformed CAN frame");
    }
  } else if (!parse_data_bytes(text, idx, kCanMaxDlen, frame)) {
    throw std::invalid_argument("malformed CAN frame");
  }

  if (!valid_can_frame(frame)) {
    throw std::invalid_argument("malformed CAN frame");
  }
  return frame;
}

std::string format_candump_frame(const CanFrame& frame) {
  if (!valid_can_frame(frame)) {
    throw std::invalid_argument("invalid CAN frame");
  }
  std::string out;
  if ((frame.can_id & kCanErrFlag) != 0) {
    append_hex_id(out, frame.can_id & (kCanErrMask | kCanErrFlag), 8);
  } else if ((frame.can_id & kCanEffFlag) != 0) {
    append_hex_id(out, frame.can_id & kCanEffMask, 8);
  } else {
    append_hex_id(out, frame.can_id & kCanSffMask, 3);
  }
  out.push_back('#');
  const bool fd = (frame.flags & kCanFlagFd) != 0;
  if (!fd && (frame.can_id & kCanRtrFlag) != 0) {
    out.push_back('R');
    if (frame.length != 0) {
      static constexpr char kHex[] = "0123456789ABCDEF";
      out.push_back(kHex[frame.length]);
    }
    return out;
  }
  if (fd) {
    out.push_back('#');
    std::uint8_t nibble = 0x04U;  // CANFD_FDF, as candump -L prints
    if ((frame.flags & kCanFlagBrs) != 0) {
      nibble = static_cast<std::uint8_t>(nibble | 0x01U);
    }
    if ((frame.flags & kCanFlagEsi) != 0) {
      nibble = static_cast<std::uint8_t>(nibble | 0x02U);
    }
    static constexpr char kHex[] = "0123456789ABCDEF";
    out.push_back(kHex[nibble]);
  }
  if ((frame.can_id & kCanRtrFlag) == 0) {
    for (std::uint8_t i = 0; i < frame.length; ++i) {
      append_hex_byte(out, frame.data[i]);
    }
  }
  return out;
}

CandumpLine parse_candump_line(const std::string& line_in) {
  const std::string line = strip_cr(line_in);
  if (line.size() < 8 || line.front() != '(') {
    throw std::invalid_argument("malformed candump line");
  }
  const auto close = line.find(')');
  if (close == std::string::npos || close < 4) {
    throw std::invalid_argument("malformed candump line");
  }
  const std::string stamp = line.substr(1, close - 1);
  const auto dot = stamp.find('.');
  if (dot == std::string::npos || dot == 0 || stamp.size() != dot + 7) {
    throw std::invalid_argument("malformed candump line");
  }
  std::uint64_t sec = 0;
  for (std::size_t i = 0; i < dot; ++i) {
    if (stamp[i] < '0' || stamp[i] > '9') {
      throw std::invalid_argument("malformed candump line");
    }
    const auto digit = static_cast<std::uint64_t>(stamp[i] - '0');
    if (sec > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) {
      throw std::invalid_argument("malformed candump line");
    }
    sec = (sec * 10U) + digit;
  }
  std::uint32_t usec = 0;
  for (std::size_t i = 0; i < 6; ++i) {
    const char c = stamp[dot + 1 + i];
    if (c < '0' || c > '9') {
      throw std::invalid_argument("malformed candump line");
    }
    usec = (usec * 10U) + static_cast<std::uint32_t>(c - '0');
  }
  if (usec >= 1000000U) {
    throw std::invalid_argument("malformed candump line");
  }
  if (sec > (std::numeric_limits<std::uint64_t>::max() - usec) / 1000000U) {
    throw std::invalid_argument("malformed candump line");
  }

  std::size_t pos = close + 1;
  if (pos >= line.size() || line[pos] != ' ') {
    throw std::invalid_argument("malformed candump line");
  }
  while (pos < line.size() && line[pos] == ' ') {
    ++pos;
  }
  const std::size_t iface_begin = pos;
  while (pos < line.size() && line[pos] != ' ') {
    ++pos;
  }
  if (iface_begin == pos || pos >= line.size()) {
    throw std::invalid_argument("malformed candump line");
  }
  const std::string iface = line.substr(iface_begin, pos - iface_begin);
  if (iface.size() >= IFNAMSIZ) {
    throw std::invalid_argument("malformed candump line");
  }
  while (pos < line.size() && line[pos] == ' ') {
    ++pos;
  }
  if (pos >= line.size()) {
    throw std::invalid_argument("malformed candump line");
  }
  CandumpLine parsed;
  parsed.timestamp_us = (sec * 1000000U) + usec;
  parsed.iface = iface;
  std::string token = line.substr(pos);
  // Newer can-utils can append the direction (" R" or " T") to a log line.
  if (token.size() > 2 && token[token.size() - 2] == ' ' &&
      (token.back() == 'R' || token.back() == 'T')) {
    token.resize(token.size() - 2);
  }
  parsed.frame = parse_candump_frame(token);
  return parsed;
}

std::string format_candump_line(std::uint64_t timestamp_us, const std::string& iface,
                                const CanFrame& frame) {
  if (iface.empty() || iface.size() >= IFNAMSIZ) {
    throw std::invalid_argument("invalid CAN interface name");
  }
  const std::uint64_t sec = timestamp_us / 1000000U;
  const std::uint64_t usec = timestamp_us % 1000000U;
  std::string sec_text = std::to_string(sec);
  if (sec_text.size() < 10) {
    sec_text.insert(0, 10 - sec_text.size(), '0');
  }
  std::string usec_text = std::to_string(usec);
  if (usec_text.size() < 6) {
    usec_text.insert(0, 6 - usec_text.size(), '0');
  }
  std::string line = "(" + sec_text + "." + usec_text + ") ";
  line += iface;
  line.push_back(' ');
  line += format_candump_frame(frame);
  line.push_back('\n');
  return line;
}

void TimestampClamp::seed(std::uint64_t timestamp_us) noexcept {
  last_us_ = timestamp_us;
  has_last_ = true;
}

std::uint64_t TimestampClamp::apply(std::uint64_t timestamp_us) noexcept {
  if (has_last_ && timestamp_us < last_us_) {
    ++clamped_;
    timestamp_us = last_us_;
  }
  last_us_ = timestamp_us;
  has_last_ = true;
  return timestamp_us;
}

CanSource::CanSource(std::string iface, std::uint16_t channel, std::uint32_t idle_ms,
                     std::function<bool()> should_stop)
    : iface_(std::move(iface)),
      channel_(channel),
      idle_ms_(idle_ms),
      should_stop_(std::move(should_stop)) {
  if (iface_.empty() || iface_.size() >= IFNAMSIZ) {
    throw std::runtime_error("CAN interface '" + iface_ + "' does not exist");
  }
  const unsigned ifindex = ::if_nametoindex(iface_.c_str());
  if (ifindex == 0) {
    throw std::runtime_error("CAN interface '" + iface_ + "' does not exist");
  }
  fd_.reset(::socket(PF_CAN, SOCK_RAW | SOCK_CLOEXEC, CAN_RAW));
  if (!fd_.valid()) {
    throw_net("CAN socket");
  }
  const int on = 1;
  fd_enabled_ = ::setsockopt(fd_.get(), SOL_CAN_RAW, CAN_RAW_FD_FRAMES, &on, sizeof(on)) == 0;
#ifdef SO_TIMESTAMPNS
  timestamp_ns_ = ::setsockopt(fd_.get(), SOL_SOCKET, SO_TIMESTAMPNS, &on, sizeof(on)) == 0;
#endif
  if (!timestamp_ns_) {
    (void)::setsockopt(fd_.get(), SOL_SOCKET, SO_TIMESTAMP, &on, sizeof(on));
  }
  sockaddr_can addr{};
  addr.can_family = AF_CAN;
  addr.can_ifindex = static_cast<int>(ifindex);
  if (::bind(fd_.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    if (errno == ENODEV || errno == EADDRNOTAVAIL) {
      throw std::runtime_error("CAN interface '" + iface_ + "' does not exist");
    }
    throw_net("bind CAN interface " + iface_);
  }
}

bool CanSource::next(Record& out) {
  using clock = std::chrono::steady_clock;
  auto last_activity = clock::now();
  std::uint8_t buffer[kCanFdMtu];
  while (!should_stop_()) {
    pollfd pfd{};
    pfd.fd = fd_.get();
    pfd.events = POLLIN;
    const int ready = ::poll(&pfd, 1, 100);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw_net("poll CAN");
    }
    if (ready == 0) {
      if (idle_ms_ != 0 && clock::now() - last_activity >= std::chrono::milliseconds(idle_ms_)) {
        return false;
      }
      continue;
    }
    if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      throw std::runtime_error("CAN interface '" + iface_ + "' failed");
    }
    iovec iov{};
    iov.iov_base = buffer;
    iov.iov_len = sizeof(buffer);
    char control[256];
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    const ssize_t n = ::recvmsg(fd_.get(), &msg, 0);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN) {
        continue;
      }
      throw_net("recv CAN");
    }
    CanFrame frame;
    if (!can_frame_from_socket(buffer, static_cast<std::size_t>(n), frame)) {
      last_activity = clock::now();
      continue;
    }
    std::uint64_t timestamp_us = wall_clock_us();
    for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
      if (cmsg->cmsg_level != SOL_SOCKET) {
        continue;
      }
#ifdef SCM_TIMESTAMPNS
      if (cmsg->cmsg_type == SCM_TIMESTAMPNS) {
        timespec ts{};
        std::memcpy(&ts, CMSG_DATA(cmsg), sizeof(ts));
        std::uint64_t converted = 0;
        if (timeval_to_us(ts.tv_sec, ts.tv_nsec, 1000, converted)) {
          timestamp_us = converted;
        }
        break;
      }
#endif
      if (cmsg->cmsg_type == SCM_TIMESTAMP) {
        timeval tv{};
        std::memcpy(&tv, CMSG_DATA(cmsg), sizeof(tv));
        std::uint64_t converted = 0;
        if (timeval_to_us(tv.tv_sec, tv.tv_usec, 1, converted)) {
          timestamp_us = converted;
        }
        break;
      }
    }
    last_activity = clock::now();
    out = can_frame_to_record(timestamp_us, channel_, frame);
    return true;
  }
  return false;
}

CandumpSource::CandumpSource(const std::string& path, std::uint16_t channel,
                             std::function<bool()> should_stop)
    : path_(path), channel_(channel), should_stop_(std::move(should_stop)) {
  if (path == "-") {
    in_ = &std::cin;
    return;
  }
  auto file = std::make_unique<std::ifstream>(path);
  if (!*file) {
    throw std::runtime_error("cannot open " + path);
  }
  in_ = file.get();
  owned_ = std::move(file);
}

bool CandumpSource::next(Record& out) {
  std::string line;
  while (!should_stop_() && std::getline(*in_, line)) {
    ++line_no_;
    line = strip_cr(line);
    if (line.empty()) {
      continue;
    }
    try {
      const CandumpLine parsed = parse_candump_line(line);
      out = can_frame_to_record(parsed.timestamp_us, channel_, parsed.frame);
      return true;
    } catch (const std::invalid_argument&) {
      throw std::runtime_error("candump line " + std::to_string(line_no_) + ": malformed line");
    }
  }
  if (!in_->eof() && in_->fail() && !should_stop_()) {
    throw std::runtime_error("cannot read " + path_);
  }
  return false;
}

CandumpSink::CandumpSink(std::ostream& out, std::string iface)
    : out_(&out), iface_(std::move(iface)) {
  if (iface_.empty() || iface_.size() >= IFNAMSIZ) {
    throw std::invalid_argument("invalid CAN interface name");
  }
}

void CandumpSink::emit(const Record& record) {
  CanFrame frame;
  if (!decode_can_payload(record.payload, frame)) {
    ++skipped_;
    return;
  }
  *out_ << format_candump_line(record.timestamp_us, iface_, frame);
  ++written_;
}

}  // namespace fdr
