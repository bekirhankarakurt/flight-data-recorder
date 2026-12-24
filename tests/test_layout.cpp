#include <sstream>
#include <stdexcept>

#include "fdr/layout.hpp"
#include "testing.hpp"

namespace {

bool rejects(const std::string& text) {
  try {
    (void)fdr::parse_layout(text, "--decode");
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

// Decodes one payload and returns its CSV row without the fixed columns.
std::string decode(const std::string& layout, const std::vector<std::uint8_t>& payload) {
  std::ostringstream out;
  fdr::TypedCsvSink sink(out, fdr::parse_layout(layout, "--decode"));
  out.str("");
  fdr::Record r;
  r.payload = payload;
  sink.emit(r);
  CHECK_EQ(sink.mismatched(), std::uint64_t{0});
  const std::string prefix = "0,0," + std::to_string(payload.size()) + ",";
  CHECK_EQ(out.str().substr(0, prefix.size()), prefix);
  return out.str().substr(prefix.size());
}

}  // namespace

TEST(layout_offsets_are_packed) {
  const auto layout = fdr::parse_layout("a:u8,b_2:f64,_c:i16", "--decode");
  CHECK_EQ(layout.fields.size(), std::size_t{3});
  CHECK_EQ(layout.size, std::size_t{11});
  CHECK_EQ(layout.fields[1].name, std::string("b_2"));
  CHECK(layout.fields[1].type == fdr::FieldType::kF64);
  CHECK_EQ(layout.fields[1].offset, std::size_t{1});
  CHECK_EQ(layout.fields[2].offset, std::size_t{9});
}

TEST(layout_rejects_malformed_text) {
  for (const char* bad :
       {"", ",", "a", "a:", ":u8", "a:u8,", ",a:u8", "a:u8,,b:u8", "a:u9", "a:U8", "a:u8:u8",
        "a: u8", " a:u8", "1a:u8", "a-b:u8", "a\"b:u8", "=a:u8", "a\n:u8", "a:u8,a:i8",
        "channel:u8", "length:u8", "timestamp_us:u64"}) {
    if (!rejects(bad)) {
      fdr_test::report_failure(__FILE__, __LINE__, std::string("accepted '") + bad + "'");
    }
  }
}

TEST(layout_is_limited_to_the_maximum_payload) {
  std::string text;
  for (std::size_t i = 0; i < fdr::kMaxPayloadSize / 8; ++i) {
    text += (i == 0 ? "f" : ",f") + std::to_string(i) + ":u64";
  }
  CHECK_EQ(fdr::parse_layout(text, "--decode").size, fdr::kMaxPayloadSize);
  CHECK(rejects(text + ",extra:u8"));
}

TEST(integers_decode_little_endian_with_sign) {
  CHECK_EQ(decode("a:u8,b:i8", {0xFF, 0x80}), std::string("255,-128\n"));
  CHECK_EQ(decode("a:u16,b:i16", {0x01, 0x80, 0x01, 0x80}), std::string("32769,-32767\n"));
  CHECK_EQ(decode("a:u32,b:i32", {0xFE, 0xFF, 0xFF, 0xFF, 0xFE, 0xFF, 0xFF, 0xFF}),
           std::string("4294967294,-2\n"));
  CHECK_EQ(decode("a:u64", std::vector<std::uint8_t>(8, 0xFF)),
           std::string("18446744073709551615\n"));
  CHECK_EQ(decode("a:i64", {0, 0, 0, 0, 0, 0, 0, 0x80}), std::string("-9223372036854775808\n"));
}

TEST(floats_decode_with_round_trip_precision) {
  CHECK_EQ(decode("a:f32,b:f32", {0x00, 0x00, 0xC0, 0x3F, 0xCD, 0xCC, 0xCC, 0x3D}),
           std::string("1.5,0.100000001\n"));
  CHECK_EQ(decode("a:f64", {0x9A, 0x99, 0x99, 0x99, 0x99, 0x99, 0xB9, 0x3F}),
           std::string("0.10000000000000001\n"));
  CHECK_EQ(decode("a:f32,b:f32,c:f32,d:f32", {0x00, 0x00, 0x80, 0x7F, 0x00, 0x00, 0x80, 0xFF,
                                              0x00, 0x00, 0xC0, 0x7F, 0x00, 0x00, 0xC0, 0xFF}),
           std::string("inf,-inf,nan,nan\n"));
}

TEST(mismatched_payloads_keep_their_row_with_empty_columns) {
  std::ostringstream out;
  fdr::TypedCsvSink sink(out, fdr::parse_layout("x:u8,y:u8", "--decode"));
  fdr::Record r;
  r.timestamp_us = 5;
  r.channel = 9;
  for (std::size_t size = 0; size <= 3; ++size) {
    r.payload.assign(size, 7);
    sink.emit(r);
  }
  CHECK_EQ(out.str(), std::string("timestamp_us,channel,length,x,y\n"
                                  "5,9,0,,\n"
                                  "5,9,1,,\n"
                                  "5,9,2,7,7\n"
                                  "5,9,3,,\n"));
  CHECK_EQ(sink.mismatched(), std::uint64_t{3});
}
