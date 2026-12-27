#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mhome::json {

// Minimal JSON value, parser and serializer. No third-party dependency.
// Objects preserve insertion order.

struct Value {
  enum class Type { Null, Bool, Number, String, Array, Object };

  Type type = Type::Null;
  bool boolean = false;
  double number = 0.0;
  std::string string;
  std::vector<Value> array;
  std::vector<std::pair<std::string, Value>> object;

  static Value make_bool(bool b) {
    Value v;
    v.type = Type::Bool;
    v.boolean = b;
    return v;
  }
  static Value make_number(double n) {
    Value v;
    v.type = Type::Number;
    v.number = n;
    return v;
  }
  static Value make_string(std::string s) {
    Value v;
    v.type = Type::String;
    v.string = std::move(s);
    return v;
  }
  static Value make_array() {
    Value v;
    v.type = Type::Array;
    return v;
  }
  static Value make_object() {
    Value v;
    v.type = Type::Object;
    return v;
  }

  bool is(Type t) const { return type == t; }

  // Returns nullptr when this is not an object or the key is absent.
  const Value* find(std::string_view key) const {
    if (type != Type::Object) return nullptr;
    for (const auto& [k, v] : object) {
      if (k == key) return &v;
    }
    return nullptr;
  }
};

class ParseError : public std::runtime_error {
 public:
  ParseError(const std::string& message, std::size_t position)
      : std::runtime_error(message + " at offset " + std::to_string(position)),
        position_(position) {}
  std::size_t position() const { return position_; }

 private:
  std::size_t position_;
};

// Parses a complete JSON document. Throws ParseError on any malformed input,
// including trailing garbage after the top-level value.
Value parse(std::string_view text);

// Serializes with two-space indentation. Numbers that are integral print
// without a decimal point; other doubles print with the shortest precision
// that round-trips.
std::string stringify(const Value& value);

std::string escape_string(std::string_view s);
std::string format_number(double n);

}  // namespace mhome::json
