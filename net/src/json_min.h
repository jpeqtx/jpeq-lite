// Minimal bounded JSON parser for EEW frames (internal, not public API).
// Caps: input bytes, nesting depth, node count, string length. Any cap or
// syntax violation fails the whole parse; no partial value is returned.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace jpeq_lite::detail {

struct Json {
  enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };
  Type type = Type::kNull;
  bool boolean = false;
  double number = 0;
  std::string str;
  std::vector<Json> array;
  std::vector<std::pair<std::string, Json>> object;

  const Json* find(const char* key) const {
    if (type != Type::kObject) return nullptr;
    for (const auto& kv : object)
      if (kv.first == key) return &kv.second;
    return nullptr;
  }
  bool isNumber() const { return type == Type::kNumber; }
  bool isString() const { return type == Type::kString; }
};

bool parseJson(const std::string& input, Json& out);

}  // namespace jpeq_lite::detail
