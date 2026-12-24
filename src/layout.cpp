#include "fdr/layout.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <locale>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "fdr/endian.hpp"

namespace fdr {
namespace {

struct TypeInfo {
  const char* name;
  FieldType type;
  std::size_t size;
};

constexpr std::array<TypeInfo, 10> kTypes{{{"u8", FieldType::kU8, 1},
                                           {"i8", FieldType::kI8, 1},
                                           {"u16", FieldType::kU16, 2},
                                           {"i16", FieldType::kI16, 2},
                                           {"u32", FieldType::kU32, 4},
                                           {"i32", FieldType::kI32, 4},
                                           {"u64", FieldType::kU64, 8},
                                           {"i64", FieldType::kI64, 8},
                                           {"f32", FieldType::kF32, 4},
                                           {"f64", FieldType::kF64, 8}}};

bool valid_name(const std::string& name) {
  static const std::string kLetters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_";
  static const std::string kDigits = "0123456789";
  return !name.empty() && kLetters.find(name.front()) != std::string::npos &&
         name.find_first_not_of(kLetters + kDigits) == std::string::npos;
}

// Enough digits to round-trip the value, independent of the global locale.
template <typename Float, typename Bits>
std::string format_float(Bits bits) {
  static_assert(sizeof(Float) == sizeof(Bits), "size mismatch");
  Float value = 0;
  std::memcpy(&value, &bits, sizeof(value));
  if (std::isnan(value)) {
    return "nan";
  }
  if (std::isinf(value)) {
    return value < 0 ? "-inf" : "inf";
  }
  std::ostringstream text;
  text.imbue(std::locale::classic());
  text.precision(std::numeric_limits<Float>::max_digits10);
  text << value;
  return text.str();
}

std::string format_field(FieldType type, const std::uint8_t* p) {
  switch (type) {
    case FieldType::kU8:
      return std::to_string(static_cast<unsigned>(p[0]));
    case FieldType::kI8:
      return std::to_string(static_cast<int>(static_cast<std::int8_t>(p[0])));
    case FieldType::kU16:
      return std::to_string(static_cast<unsigned>(get_le<std::uint16_t>(p)));
    case FieldType::kI16:
      return std::to_string(static_cast<int>(static_cast<std::int16_t>(get_le<std::uint16_t>(p))));
    case FieldType::kU32:
      return std::to_string(get_le<std::uint32_t>(p));
    case FieldType::kI32:
      return std::to_string(static_cast<std::int32_t>(get_le<std::uint32_t>(p)));
    case FieldType::kU64:
      return std::to_string(get_le<std::uint64_t>(p));
    case FieldType::kI64:
      return std::to_string(static_cast<std::int64_t>(get_le<std::uint64_t>(p)));
    case FieldType::kF32:
      return format_float<float>(get_le<std::uint32_t>(p));
    case FieldType::kF64:
      return format_float<double>(get_le<std::uint64_t>(p));
  }
  return {};
}

// Parses one "name:type" item and appends it to `layout`.
void add_field(const std::string& item, const std::string& what, std::set<std::string>& used,
               PayloadLayout& layout) {
  const std::size_t colon = item.find(':');
  if (colon == std::string::npos) {
    throw std::invalid_argument(what + ": expected name:type, got '" + item + "'");
  }
  const std::string name = item.substr(0, colon);
  const std::string type = item.substr(colon + 1);
  if (!valid_name(name)) {
    throw std::invalid_argument(what + ": invalid field name '" + name + "'");
  }
  if (!used.insert(name).second) {
    throw std::invalid_argument(what + ": field name '" + name + "' is reserved or repeated");
  }
  const auto* const info = std::find_if(kTypes.begin(), kTypes.end(),
                                        [&type](const TypeInfo& t) { return type == t.name; });
  if (info == kTypes.end()) {
    throw std::invalid_argument(what + ": unknown field type '" + type + "'");
  }
  layout.fields.push_back({name, info->type, layout.size});
  layout.size += info->size;
  if (layout.size > kMaxPayloadSize) {
    throw std::invalid_argument(what + ": layout is larger than the maximum payload");
  }
}

}  // namespace

PayloadLayout parse_layout(const std::string& text, const std::string& what) {
  PayloadLayout layout;
  std::set<std::string> used{"timestamp_us", "channel", "length"};
  std::size_t begin = 0;
  while (begin <= text.size()) {
    const std::size_t end = std::min(text.find(',', begin), text.size());
    add_field(text.substr(begin, end - begin), what, used, layout);
    begin = end + 1;
  }
  return layout;
}

TypedCsvSink::TypedCsvSink(std::ostream& out, PayloadLayout layout)
    : out_(&out), layout_(std::move(layout)) {
  *out_ << "timestamp_us,channel,length";
  for (const Field& field : layout_.fields) {
    *out_ << ',' << field.name;
  }
  *out_ << '\n';
}

void TypedCsvSink::emit(const Record& record) {
  const bool matches = record.payload.size() == layout_.size;
  if (!matches) {
    ++mismatched_;
  }
  *out_ << record.timestamp_us << ',' << record.channel << ',' << record.payload.size();
  for (const Field& field : layout_.fields) {
    *out_ << ',';
    if (matches) {
      *out_ << format_field(field.type, record.payload.data() + field.offset);
    }
  }
  *out_ << '\n';
}

}  // namespace fdr
