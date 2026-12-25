#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "fdr/can.hpp"
#include "fdr/endian.hpp"
#include "testing.hpp"

namespace {

bool rejects_frame(const std::string& text) {
  try {
    (void)fdr::parse_candump_frame(text);
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

bool rejects_line(const std::string& text) {
  try {
    (void)fdr::parse_candump_line(text);
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

fdr::CanFrame must_parse(const std::string& text) {
  return fdr::parse_candump_frame(text);
}

void write_file(const std::filesystem::path& path, const std::string& text) {
  std::ofstream out(path);
  out << text;
}

std::vector<std::uint8_t> payload_of(const fdr::CanFrame& frame) {
  return fdr::encode_can_payload(frame);
}

}  // namespace

TEST(can_payload_layout_is_little_endian) {
  const auto frame = must_parse("123#DEADBEEF");
  const auto payload = payload_of(frame);
  CHECK_EQ(payload.size(), std::size_t{10});
  CHECK_EQ(fdr::get_le<std::uint32_t>(payload.data()), 0x123U);
  CHECK_EQ(payload[4], std::uint8_t{0});
  CHECK_EQ(payload[5], std::uint8_t{4});
  CHECK_EQ(payload[6], std::uint8_t{0xDE});
  CHECK_EQ(payload[7], std::uint8_t{0xAD});
  CHECK_EQ(payload[8], std::uint8_t{0xBE});
  CHECK_EQ(payload[9], std::uint8_t{0xEF});
}

TEST(can_payload_round_trips_classical_fd_rtr_and_error) {
  const char* tokens[] = {"123#",
                          "123#DEADBEEF",
                          "7FF#00",
                          "00000080#01020304",
                          "123#R",
                          "123#R4",
                          "00000080#R8",
                          "123##4",
                          "123##4AABBCC",
                          "123##5AABBCC",
                          "123##6AABBCC",
                          "123##7AABBCC",
                          "00000080##4" "00112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF"
                          "00112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF",
                          "20000004#08000000AABBCCDD",
                          "20000000##40011223344556677"};
  for (const char* token : tokens) {
    const auto frame = must_parse(token);
    fdr::CanFrame decoded;
    CHECK(fdr::decode_can_payload(payload_of(frame), decoded));
    CHECK(decoded == frame);
    CHECK_EQ(fdr::format_candump_frame(decoded), std::string(token));
  }
}

TEST(can_fd_flags_map_from_candump_nibble) {
  const auto brs = must_parse("123##5AA");
  CHECK_EQ(brs.flags, static_cast<std::uint8_t>(fdr::kCanFlagFd | fdr::kCanFlagBrs));
  const auto esi = must_parse("123##6AA");
  CHECK_EQ(esi.flags, static_cast<std::uint8_t>(fdr::kCanFlagFd | fdr::kCanFlagEsi));
  const auto both = must_parse("123##7AA");
  CHECK_EQ(both.flags,
           static_cast<std::uint8_t>(fdr::kCanFlagFd | fdr::kCanFlagBrs | fdr::kCanFlagEsi));
}

TEST(can_rtr_payload_has_no_data_bytes) {
  const auto frame = must_parse("123#R4");
  CHECK_EQ(frame.length, std::uint8_t{4});
  CHECK((frame.can_id & fdr::kCanRtrFlag) != 0);
  const auto payload = payload_of(frame);
  CHECK_EQ(payload.size(), fdr::kCanPayloadHeader);
  CHECK_EQ(payload[5], std::uint8_t{4});
}

TEST(can_lowercase_hex_is_accepted) {
  const auto frame = must_parse("1ab#deadbeef");
  CHECK_EQ(frame.can_id, 0x1ABU);
  CHECK_EQ(fdr::format_candump_frame(frame), std::string("1AB#DEADBEEF"));
}

TEST(candump_line_parses_timestamp_iface_and_frame) {
  const auto line = fdr::parse_candump_line("(1700000000.123456) can0 123#DEADBEEF");
  CHECK_EQ(line.timestamp_us, 1700000000123456ULL);
  CHECK_EQ(line.iface, std::string("can0"));
  CHECK_EQ(fdr::format_candump_frame(line.frame), std::string("123#DEADBEEF"));
  CHECK_EQ(fdr::format_candump_line(line.timestamp_us, line.iface, line.frame),
           std::string("(1700000000.123456) can0 123#DEADBEEF\n"));
}

TEST(candump_line_ignores_a_trailing_direction) {
  for (const char* line : {"(1700000000.000001) can0 123#AABB R", "(1700000000.000001) can0 123#AABB T"}) {
    CHECK_EQ(fdr::format_candump_frame(fdr::parse_candump_line(line).frame), std::string("123#AABB"));
  }
  const auto rtr = fdr::parse_candump_line("(1700000000.000001) can0 123#R");
  CHECK((rtr.frame.can_id & fdr::kCanRtrFlag) != 0);
}

TEST(candump_canonical_round_trip_is_byte_exact) {
  const std::string input =
      "(1700000000.000001) vcan0 123#DEADBEEF\n"
      "(1700000000.000002) vcan0 00000080#01020304\n"
      "(1700000000.000003) vcan0 123#R\n"
      "(1700000000.000004) vcan0 123#R4\n"
      "(1700000000.000005) vcan0 123##4AABBCC\n"
      "(1700000000.000006) vcan0 123##5AABBCC\n"
      "(1700000000.000007) vcan0 20000004#08000000AABBCCDD\n";
  std::istringstream in(input);
  std::ostringstream out;
  std::string line;
  while (std::getline(in, line)) {
    const auto parsed = fdr::parse_candump_line(line);
    out << fdr::format_candump_line(parsed.timestamp_us, parsed.iface, parsed.frame);
  }
  CHECK_EQ(out.str(), input);
}

TEST(candump_rejects_every_malformed_case) {
  const char* bad_frames[] = {"",
                              "12#00",
                              "1234#00",
                              "1234567#00",
                              "123456789#00",
                              "800#00",
                              "GGG#00",
                              "123",
                              "123#GG",
                              "123#ABC",
                              "123#001122334455667788",
                              "123##",
                              "123##GAA",
                              "123##4GG",
                              "123##4ABC",
                              "123#R9",
                              "123#R-",
                              "123#R4AA",
                              "123#R8_9",
                              "20000000#R",
                              "123#11.22",
                              "123##4AA.BB",
                              "12 3#00"};
  for (const char* bad : bad_frames) {
    if (!rejects_frame(bad)) {
      fdr_test::report_failure(__FILE__, __LINE__, std::string("accepted frame '") + bad + "'");
    }
  }

  const char* bad_lines[] = {"",
                             "1700000000.123456 can0 123#00",
                             "(1700000000.123456 can0 123#00",
                             "(1700000000) can0 123#00",
                             "(1700000000.12345) can0 123#00",
                             "(1700000000.1234567) can0 123#00",
                             "(1700000000.12345a) can0 123#00",
                             "(abc.123456) can0 123#00",
                             "(.123456) can0 123#00",
                             "(1700000000.123456)",
                             "(1700000000.123456) can0",
                             "(1700000000.123456)  123#00",
                             "(1700000000.123456) thisinterfacenameiswaytoolong 123#00",
                             "(1700000000.123456) can0 123#GG",
                             " (1700000000.123456) can0 123#00"};
  for (const char* bad : bad_lines) {
    if (!rejects_line(bad)) {
      fdr_test::report_failure(__FILE__, __LINE__, std::string("accepted line '") + bad + "'");
    }
  }
}

TEST(can_decode_rejects_hostile_payloads) {
  fdr::CanFrame frame;
  CHECK(!fdr::decode_can_payload(nullptr, 0, frame));
  CHECK(!fdr::decode_can_payload(std::vector<std::uint8_t>{}, frame));
  CHECK(!fdr::decode_can_payload(std::vector<std::uint8_t>(5, 0), frame));

  auto good = payload_of(must_parse("123#AABB"));
  CHECK(fdr::decode_can_payload(good, frame));

  auto truncated = good;
  truncated.pop_back();
  CHECK(!fdr::decode_can_payload(truncated, frame));

  auto extra = good;
  extra.push_back(0);
  CHECK(!fdr::decode_can_payload(extra, frame));

  auto reserved_flags = good;
  reserved_flags[4] = 0x08;
  CHECK(!fdr::decode_can_payload(reserved_flags, frame));

  auto brs_without_fd = good;
  brs_without_fd[4] = fdr::kCanFlagBrs;
  CHECK(!fdr::decode_can_payload(brs_without_fd, frame));

  auto long_classical = good;
  long_classical[5] = 9;
  long_classical.resize(6 + 9);
  CHECK(!fdr::decode_can_payload(long_classical, frame));

  auto long_fd = payload_of(must_parse("123##4AA"));
  long_fd[5] = 65;
  long_fd.resize(6 + 65);
  CHECK(!fdr::decode_can_payload(long_fd, frame));

  auto rtr_with_data = payload_of(must_parse("123#R4"));
  rtr_with_data.push_back(0xAA);
  CHECK(!fdr::decode_can_payload(rtr_with_data, frame));

  auto sff_high_bits = good;
  fdr::put_le<std::uint32_t>(sff_high_bits.data(), 0x800U);
  CHECK(!fdr::decode_can_payload(sff_high_bits, frame));

  auto fd_rtr = payload_of(must_parse("123##4AA"));
  fdr::put_le<std::uint32_t>(fd_rtr.data(), 0x123U | fdr::kCanRtrFlag);
  CHECK(!fdr::decode_can_payload(fd_rtr, frame));

  auto err_rtr = payload_of(must_parse("20000000#00"));
  fdr::put_le<std::uint32_t>(err_rtr.data(), 0x20000000U | fdr::kCanRtrFlag);
  CHECK(!fdr::decode_can_payload(err_rtr, frame));

  auto err_eff = payload_of(must_parse("20000000#00"));
  fdr::put_le<std::uint32_t>(err_eff.data(), 0xA0000000U);
  CHECK(!fdr::decode_can_payload(err_eff, frame));
}

TEST(socket_frame_conversion_classical_and_fd) {
  std::uint8_t classical[fdr::kCanMtu]{};
  const std::uint32_t id = 0x123U;
  std::memcpy(classical, &id, sizeof(id));
  classical[4] = 2;
  classical[8] = 0xDE;
  classical[9] = 0xAD;
  fdr::CanFrame frame;
  CHECK(fdr::can_frame_from_socket(classical, sizeof(classical), frame));
  CHECK_EQ(frame.can_id, 0x123U);
  CHECK_EQ(frame.flags, std::uint8_t{0});
  CHECK_EQ(frame.length, std::uint8_t{2});
  CHECK_EQ(frame.data[0], std::uint8_t{0xDE});
  CHECK_EQ(frame.data[1], std::uint8_t{0xAD});
  const auto record = fdr::can_frame_to_record(42, 3, frame);
  CHECK_EQ(record.timestamp_us, 42ULL);
  CHECK_EQ(record.channel, std::uint16_t{3});
  fdr::CanFrame decoded;
  CHECK(fdr::decode_can_payload(record.payload, decoded));
  CHECK(decoded == frame);

  std::uint8_t rtr[fdr::kCanMtu]{};
  const std::uint32_t rtr_id = 0x123U | fdr::kCanRtrFlag;
  std::memcpy(rtr, &rtr_id, sizeof(rtr_id));
  rtr[4] = 4;
  CHECK(fdr::can_frame_from_socket(rtr, sizeof(rtr), frame));
  CHECK((frame.can_id & fdr::kCanRtrFlag) != 0);
  CHECK_EQ(frame.length, std::uint8_t{4});
  CHECK_EQ(fdr::encode_can_payload(frame).size(), fdr::kCanPayloadHeader);

  std::uint8_t fd[fdr::kCanFdMtu]{};
  const std::uint32_t fd_id = 0x1ABCDEU | fdr::kCanEffFlag;
  std::memcpy(fd, &fd_id, sizeof(fd_id));
  fd[4] = 3;
  fd[5] = 0x03;  // BRS | ESI
  fd[8] = 0x11;
  fd[9] = 0x22;
  fd[10] = 0x33;
  CHECK(fdr::can_frame_from_socket(fd, sizeof(fd), frame));
  CHECK_EQ(frame.flags,
           static_cast<std::uint8_t>(fdr::kCanFlagFd | fdr::kCanFlagBrs | fdr::kCanFlagEsi));
  CHECK_EQ(fdr::format_candump_frame(frame), std::string("001ABCDE##7" "112233"));

  CHECK(!fdr::can_frame_from_socket(classical, 8, frame));
  CHECK(!fdr::can_frame_from_socket(nullptr, fdr::kCanMtu, frame));
  classical[4] = 9;
  CHECK(!fdr::can_frame_from_socket(classical, sizeof(classical), frame));
}

TEST(timestamp_clamp_holds_backwards_steps) {
  fdr::TimestampClamp clamp;
  CHECK_EQ(clamp.apply(100), 100ULL);
  CHECK_EQ(clamp.apply(100), 100ULL);
  CHECK_EQ(clamp.clamped(), 0ULL);
  CHECK_EQ(clamp.apply(90), 100ULL);
  CHECK_EQ(clamp.clamped(), 1ULL);
  CHECK_EQ(clamp.apply(110), 110ULL);
  CHECK_EQ(clamp.clamped(), 1ULL);
  clamp.seed(200);
  CHECK_EQ(clamp.apply(150), 200ULL);
  CHECK_EQ(clamp.clamped(), 2ULL);
}

TEST(candump_source_reads_log_and_reports_malformed_line) {
  fdr_test::TempDir dir;
  const auto path = dir.path() / "ok.log";
  write_file(path,
             "(1700000000.000001) can0 123#AA\n"
             "\n"
             "(1700000000.000002) can0 123#BB\n");
  fdr::CandumpSource source(path.string(), 7, [] { return false; });
  fdr::Record record;
  CHECK(source.next(record));
  CHECK_EQ(record.timestamp_us, 1700000000000001ULL);
  CHECK_EQ(record.channel, std::uint16_t{7});
  fdr::CanFrame frame;
  CHECK(fdr::decode_can_payload(record.payload, frame));
  CHECK_EQ(fdr::format_candump_frame(frame), std::string("123#AA"));
  CHECK(source.next(record));
  CHECK_EQ(record.timestamp_us, 1700000000000002ULL);
  CHECK(!source.next(record));

  const auto bad = dir.path() / "bad.log";
  write_file(bad,
             "(1700000000.000001) can0 123#AA\n"
             "not a candump line\n"
             "(1700000000.000003) can0 123#CC\n");
  fdr::CandumpSource broken(bad.string(), 0, [] { return false; });
  CHECK(broken.next(record));
  bool threw = false;
  try {
    (void)broken.next(record);
  } catch (const std::runtime_error& e) {
    threw = true;
    CHECK(std::string(e.what()).find("candump line 2") != std::string::npos);
  }
  CHECK(threw);
}

TEST(candump_sink_skips_invalid_payloads) {
  std::ostringstream out;
  fdr::CandumpSink sink(out, "can0");
  fdr::Record good = fdr::can_frame_to_record(1700000000000001ULL, 0, must_parse("123#AA"));
  fdr::Record bad;
  bad.timestamp_us = 1700000000000002ULL;
  bad.payload = {1, 2, 3};
  sink.emit(good);
  sink.emit(bad);
  CHECK_EQ(sink.written(), 1ULL);
  CHECK_EQ(sink.skipped(), 1ULL);
  CHECK_EQ(out.str(), std::string("(1700000000.000001) can0 123#AA\n"));
}

TEST(can_source_rejects_missing_interface) {
  bool threw = false;
  try {
    fdr::CanSource source("fdrnocan0", 0, 0, [] { return true; });
  } catch (const std::exception& e) {
    threw = true;
    CHECK(std::string(e.what()).find("does not exist") != std::string::npos);
  }
  CHECK(threw);
}

TEST(encode_rejects_invalid_frame) {
  fdr::CanFrame frame;
  frame.length = 9;
  bool threw = false;
  try {
    (void)fdr::encode_can_payload(frame);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}
