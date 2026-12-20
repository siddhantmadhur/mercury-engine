// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_RUNTIME_HOST_IPC_CODEC_H
#define MERCURY_RUNTIME_HOST_IPC_CODEC_H

#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <nlohmann/json.hpp>
#include <stb/stb_image_write.h>
#include <string>
#include <string_view>
#include <vector>

#include "serialization/mtext.h"

namespace Mercury::runtime_host {

inline nlohmann::json MakeOkResponse(uint64_t id, nlohmann::json result) {
  return nlohmann::json{
      {"kind", "resp"},
      {"id", id},
      {"ok", true},
      {"result", std::move(result)},
  };
}

inline nlohmann::json MakeErrorResponse(uint64_t id, const std::string& error) {
  return nlohmann::json{
      {"kind", "resp"},
      {"id", id},
      {"ok", false},
      {"error", error},
  };
}

inline nlohmann::json MakeEvent(const std::string& event_name,
                                nlohmann::json data) {
  return nlohmann::json{
      {"kind", "event"},
      {"event", event_name},
      {"data", std::move(data)},
  };
}

inline nlohmann::json MakeBinary(std::vector<uint8_t> bytes) {
  return nlohmann::json::binary(std::move(bytes));
}

inline nlohmann::json Vec3ToJson(const glm::vec3& v) {
  return nlohmann::json::array({v.x, v.y, v.z});
}

inline nlohmann::json Vec4ToJson(const glm::vec4& v) {
  return nlohmann::json::array({v.x, v.y, v.z, v.w});
}

inline bool ParseVec3(const nlohmann::json& j, glm::vec3& out) {
  if (!j.is_array() || j.size() != 3) return false;
  glm::vec3 v(0.0f);
  for (int i = 0; i < 3; ++i) {
    if (!j[i].is_number()) return false;
    v[i] = j[i].get<float>();
    if (!std::isfinite(v[i])) return false;
  }
  out = v;
  return true;
}

inline bool ParseVec4(const nlohmann::json& j, glm::vec4& out) {
  if (!j.is_array() || j.size() != 4) return false;
  glm::vec4 v(0.0f);
  for (int i = 0; i < 4; ++i) {
    if (!j[i].is_number()) return false;
    v[i] = j[i].get<float>();
    if (!std::isfinite(v[i])) return false;
  }
  out = v;
  return true;
}

inline bool ParseMat4(const nlohmann::json& j, glm::mat4& out) {
  if (!j.is_array() || j.size() != 16) return false;
  glm::mat4 m(1.0f);
  for (int c = 0; c < 4; ++c) {
    for (int r = 0; r < 4; ++r) {
      const auto& elem = j[static_cast<size_t>(c * 4 + r)];
      if (!elem.is_number()) return false;
      const float f = elem.get<float>();
      if (!std::isfinite(f)) return false;
      m[c][r] = f;
    }
  }
  out = m;
  return true;
}

inline bool DecodeBase64(std::string_view input, std::vector<uint8_t>& out) {
  static constexpr int8_t kDec[256] = {
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, 62, -1, -1, -1, 63, 52, 53, 54, 55, 56, 57,
      58, 59, 60, 61, -1, -1, -1, -2, -1, -1, -1, 0,  1,  2,  3,  4,  5,  6,
      7,  8,  9,  10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24,
      25, -1, -1, -1, -1, -1, -1, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36,
      37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      -1, -1, -1, -1};
  out.clear();
  out.reserve((input.size() * 3u) / 4u);
  uint32_t acc = 0;
  int bits = 0;
  for (unsigned char c : input) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    const int8_t v = kDec[c];
    if (v == -2) break;  // '=' padding
    if (v < 0) return false;
    acc = (acc << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
    }
  }
  return true;
}

// Extracts raw bytes from a MessagePack `bin` value, a JSON array of uint8s,
// or a base64-encoded string.
inline bool ExtractBinary(const nlohmann::json& j, std::vector<uint8_t>& out,
                          std::string* error = nullptr) {
  out.clear();
  if (j.is_binary()) {
    const auto& bin = j.get_binary();
    out.assign(bin.begin(), bin.end());
    return true;
  }
  if (j.is_array()) {
    out.reserve(j.size());
    for (const auto& elem : j) {
      if (!elem.is_number_integer()) {
        if (error) *error = "binary byte array contains non-integer element";
        return false;
      }
      const int64_t val = elem.get<int64_t>();
      if (val < 0 || val > 255) {
        if (error) *error = "binary byte array element out of [0, 255]";
        return false;
      }
      out.push_back(static_cast<uint8_t>(val));
    }
    return true;
  }
  if (j.is_string()) {
    if (!DecodeBase64(j.get_ref<const std::string&>(), out)) {
      if (error) *error = "invalid base64 binary string";
      return false;
    }
    return true;
  }
  if (error) *error = "expected MessagePack bin, byte array, or base64 string";
  return false;
}

inline mtext::Variant JsonToVariant(const nlohmann::json& j, int depth = 0) {
  if (depth > 16 || j.is_null()) return mtext::Variant{};
  if (j.is_boolean()) return mtext::Variant(j.get<bool>());
  if (j.is_number_integer() || j.is_number_unsigned()) {
    return mtext::Variant(j.get<int64_t>());
  }
  if (j.is_number_float()) return mtext::Variant(j.get<double>());
  if (j.is_string()) return mtext::Variant(j.get<std::string>());
  if (j.is_object()) {
    if (j.contains("res") && j["res"].is_string()) {
      return mtext::Variant(mtext::Resource{j["res"].get<std::string>()});
    }
    if (j.contains("path") && j["path"].is_string()) {
      return mtext::Variant(mtext::NodePath{j["path"].get<std::string>()});
    }
    if (j.contains("ext") && j["ext"].is_string()) {
      return mtext::Variant(mtext::ExtResource{j["ext"].get<std::string>()});
    }
    if (j.contains("color") && j["color"].is_array() &&
        j["color"].size() == 4) {
      glm::vec4 c(1.0f);
      if (ParseVec4(j["color"], c)) {
        return mtext::Variant(mtext::Color{c});
      }
    }
    if (j.contains("vec2") && j["vec2"].is_array() && j["vec2"].size() == 2) {
      return mtext::Variant(
          glm::vec2(j["vec2"][0].get<float>(), j["vec2"][1].get<float>()));
    }
    if (j.contains("vec3") && j["vec3"].is_array() && j["vec3"].size() == 3) {
      glm::vec3 v(0.0f);
      if (ParseVec3(j["vec3"], v)) return mtext::Variant(v);
    }
    return mtext::Variant{};
  }
  if (j.is_array()) {
    bool all_numbers = !j.empty();
    for (const auto& el : j) {
      if (!el.is_number()) {
        all_numbers = false;
        break;
      }
    }
    if (all_numbers && j.size() == 2) {
      return mtext::Variant(glm::vec2(j[0].get<float>(), j[1].get<float>()));
    }
    if (all_numbers && j.size() == 3) {
      return mtext::Variant(
          glm::vec3(j[0].get<float>(), j[1].get<float>(), j[2].get<float>()));
    }
    if (all_numbers && j.size() == 4) {
      return mtext::Variant(
          mtext::Color{glm::vec4(j[0].get<float>(), j[1].get<float>(),
                                 j[2].get<float>(), j[3].get<float>())});
    }
    mtext::Array arr;
    arr.reserve(j.size());
    for (const auto& el : j) {
      arr.push_back(JsonToVariant(el, depth + 1));
    }
    return mtext::Variant(std::move(arr));
  }
  return mtext::Variant{};
}

inline mtext::PropertyList JsonToPropertyList(const nlohmann::json& j) {
  mtext::PropertyList props;
  if (!j.is_object()) return props;
  for (auto it = j.begin(); it != j.end(); ++it) {
    props.Set(it.key(), JsonToVariant(it.value()));
  }
  return props;
}

inline bool EncodeRgbaToPng(const uint8_t* rgba, int width, int height,
                            std::vector<uint8_t>& out_png) {
  out_png.clear();
  if (!rgba || width <= 0 || height <= 0) return false;
  auto write_cb = [](void* ctx, void* data, int size) {
    auto* vec = static_cast<std::vector<uint8_t>*>(ctx);
    const auto* bytes = static_cast<const uint8_t*>(data);
    vec->insert(vec->end(), bytes, bytes + size);
  };
  return stbi_write_png_to_func(write_cb, &out_png, width, height, 4, rgba,
                                width * 4) != 0 &&
         !out_png.empty();
}

}  // namespace Mercury::runtime_host

#endif  // MERCURY_RUNTIME_HOST_IPC_CODEC_H
