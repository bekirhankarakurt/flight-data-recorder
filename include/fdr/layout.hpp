#pragma once

#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string>
#include <vector>

#include "fdr/record.hpp"
#include "fdr/sink.hpp"

namespace fdr {

// Little-endian, unpadded payload field types.
enum class FieldType : std::uint8_t { kU8, kI8, kU16, kI16, kU32, kI32, kU64, kI64, kF32, kF64 };

struct Field {
  std::string name;
  FieldType type = FieldType::kU8;
  std::size_t offset = 0;  // from the start of the payload
};

// Describes how one channel's payload splits into typed columns.
struct PayloadLayout {
  std::vector<Field> fields;
  std::size_t size = 0;  // exact payload size in bytes
};

// Parses "name:type,name:type,...", e.g. "lat:i32,lon:i32,alt:i32". Types are
// u8 i8 u16 i16 u32 i32 u64 i64 f32 f64. Names are unique C-style identifiers
// other than the fixed CSV columns. Throws std::invalid_argument otherwise.
// `what` names the option in the error message.
[[nodiscard]] PayloadLayout parse_layout(const std::string& text, const std::string& what);

// One CSV row per record: timestamp_us,channel,length,<one column per field>.
// A record whose payload size differs from the layout keeps its row, with the
// field columns left empty, and is counted in mismatched(). The caller selects
// the channel.
class TypedCsvSink final : public Sink {
 public:
  TypedCsvSink(std::ostream& out, PayloadLayout layout);  // writes the header row immediately
  void emit(const Record& record) override;
  [[nodiscard]] std::uint64_t mismatched() const noexcept { return mismatched_; }

 private:
  std::ostream* out_;
  PayloadLayout layout_;
  std::uint64_t mismatched_ = 0;
};

}  // namespace fdr
