#ifndef VGE_BEDROCK_RUNTIME_VGE_CDP_JSON_H_
#define VGE_BEDROCK_RUNTIME_VGE_CDP_JSON_H_

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace vge::cdp {

inline std::string JsonEscape(const std::string& aIn) {
  std::string out;
  out.reserve(aIn.size() + 8);
  out.push_back('"');
  for (size_t i = 0; i < aIn.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(aIn[i]);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

struct JsonVal {
  enum Kind { Null, Bool, Number, String, Array, Object };
  Kind kind = Null;
  bool b = false;
  double num = 0.0;
  std::string str;
  std::vector<JsonVal> arr;
  std::unordered_map<std::string, JsonVal> obj;

  bool IsObject() const { return kind == Object; }
  bool IsArray() const { return kind == Array; }
  bool IsString() const { return kind == String; }
  bool IsNumber() const { return kind == Number; }
  bool IsBool() const { return kind == Bool; }

  const JsonVal* Get(const char* aKey) const {
    if (kind != Object) {
      return nullptr;
    }
    auto it = obj.find(aKey);
    return it == obj.end() ? nullptr : &it->second;
  }

  std::string GetString(const char* aKey, const std::string& aDef = "") const {
    const JsonVal* v = Get(aKey);
    return (v && v->kind == String) ? v->str : aDef;
  }

  double GetNumber(const char* aKey, double aDef = 0.0) const {
    const JsonVal* v = Get(aKey);
    return (v && v->kind == Number) ? v->num : aDef;
  }

  int64_t GetInt(const char* aKey, int64_t aDef = 0) const {
    const JsonVal* v = Get(aKey);
    return (v && v->kind == Number) ? static_cast<int64_t>(v->num) : aDef;
  }

  bool GetBool(const char* aKey, bool aDef = false) const {
    const JsonVal* v = Get(aKey);
    return (v && v->kind == Bool) ? v->b : aDef;
  }
};

class JsonParser {
 public:
  explicit JsonParser(const std::string& aSrc) : mSrc(aSrc) {}

  bool Parse(JsonVal& aOut) {
    SkipWs();
    if (!ParseValue(aOut, 0)) {
      return false;
    }
    SkipWs();
    return mPos == mSrc.size();
  }

 private:
  void SkipWs() {
    while (mPos < mSrc.size()) {
      const char c = mSrc[mPos];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++mPos;
      } else {
        break;
      }
    }
  }

  static void AppendUtf8(std::string& aOut, uint32_t aCp) {
    if (aCp < 0x80) {
      aOut.push_back(static_cast<char>(aCp));
    } else if (aCp < 0x800) {
      aOut.push_back(static_cast<char>(0xC0 | (aCp >> 6)));
      aOut.push_back(static_cast<char>(0x80 | (aCp & 0x3F)));
    } else if (aCp < 0x10000) {
      aOut.push_back(static_cast<char>(0xE0 | (aCp >> 12)));
      aOut.push_back(static_cast<char>(0x80 | ((aCp >> 6) & 0x3F)));
      aOut.push_back(static_cast<char>(0x80 | (aCp & 0x3F)));
    } else {
      aOut.push_back(static_cast<char>(0xF0 | (aCp >> 18)));
      aOut.push_back(static_cast<char>(0x80 | ((aCp >> 12) & 0x3F)));
      aOut.push_back(static_cast<char>(0x80 | ((aCp >> 6) & 0x3F)));
      aOut.push_back(static_cast<char>(0x80 | (aCp & 0x3F)));
    }
  }

  bool ParseHex4(uint32_t& aOut) {
    if (mPos + 4 > mSrc.size()) {
      return false;
    }
    uint32_t val = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = mSrc[mPos++];
      val <<= 4;
      if (c >= '0' && c <= '9') {
        val |= static_cast<uint32_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        val |= static_cast<uint32_t>(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        val |= static_cast<uint32_t>(c - 'A' + 10);
      } else {
        return false;
      }
    }
    aOut = val;
    return true;
  }

  bool ParseString(std::string& aOut) {
    if (mPos >= mSrc.size() || mSrc[mPos] != '"') {
      return false;
    }
    ++mPos;
    aOut.clear();
    while (mPos < mSrc.size()) {
      const char c = mSrc[mPos++];
      if (c == '"') {
        return true;
      }
      if (c == '\\') {
        if (mPos >= mSrc.size()) {
          return false;
        }
        const char e = mSrc[mPos++];
        switch (e) {
          case '"': aOut.push_back('"'); break;
          case '\\': aOut.push_back('\\'); break;
          case '/': aOut.push_back('/'); break;
          case 'b': aOut.push_back('\b'); break;
          case 'f': aOut.push_back('\f'); break;
          case 'n': aOut.push_back('\n'); break;
          case 'r': aOut.push_back('\r'); break;
          case 't': aOut.push_back('\t'); break;
          case 'u': {
            uint32_t cp = 0;
            if (!ParseHex4(cp)) {
              return false;
            }
            if (cp >= 0xD800 && cp <= 0xDBFF && mPos + 2 <= mSrc.size() &&
                mSrc[mPos] == '\\' && mSrc[mPos + 1] == 'u') {
              mPos += 2;
              uint32_t lo = 0;
              if (!ParseHex4(lo)) {
                return false;
              }
              if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
              }
            }
            AppendUtf8(aOut, cp);
            break;
          }
          default:
            aOut.push_back(e);
            break;
        }
      } else {
        aOut.push_back(c);
      }
    }
    return false;
  }

  bool ParseValue(JsonVal& aOut, int aDepth) {
    if (aDepth > 64) {
      return false;
    }
    SkipWs();
    if (mPos >= mSrc.size()) {
      return false;
    }
    const char c = mSrc[mPos];
    if (c == '"') {
      aOut.kind = JsonVal::String;
      return ParseString(aOut.str);
    }
    if (c == '{') {
      ++mPos;
      aOut.kind = JsonVal::Object;
      SkipWs();
      if (mPos < mSrc.size() && mSrc[mPos] == '}') {
        ++mPos;
        return true;
      }
      while (mPos < mSrc.size()) {
        SkipWs();
        std::string key;
        if (!ParseString(key)) {
          return false;
        }
        SkipWs();
        if (mPos >= mSrc.size() || mSrc[mPos] != ':') {
          return false;
        }
        ++mPos;
        JsonVal val;
        if (!ParseValue(val, aDepth + 1)) {
          return false;
        }
        aOut.obj[std::move(key)] = std::move(val);
        SkipWs();
        if (mPos < mSrc.size() && mSrc[mPos] == ',') {
          ++mPos;
          continue;
        }
        if (mPos < mSrc.size() && mSrc[mPos] == '}') {
          ++mPos;
          return true;
        }
        return false;
      }
      return false;
    }
    if (c == '[') {
      ++mPos;
      aOut.kind = JsonVal::Array;
      SkipWs();
      if (mPos < mSrc.size() && mSrc[mPos] == ']') {
        ++mPos;
        return true;
      }
      while (mPos < mSrc.size()) {
        JsonVal elem;
        if (!ParseValue(elem, aDepth + 1)) {
          return false;
        }
        aOut.arr.push_back(std::move(elem));
        SkipWs();
        if (mPos < mSrc.size() && mSrc[mPos] == ',') {
          ++mPos;
          continue;
        }
        if (mPos < mSrc.size() && mSrc[mPos] == ']') {
          ++mPos;
          return true;
        }
        return false;
      }
      return false;
    }
    if (mSrc.compare(mPos, 4, "true") == 0) {
      mPos += 4;
      aOut.kind = JsonVal::Bool;
      aOut.b = true;
      return true;
    }
    if (mSrc.compare(mPos, 5, "false") == 0) {
      mPos += 5;
      aOut.kind = JsonVal::Bool;
      aOut.b = false;
      return true;
    }
    if (mSrc.compare(mPos, 4, "null") == 0) {
      mPos += 4;
      aOut.kind = JsonVal::Null;
      return true;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      const char* start = mSrc.c_str() + mPos;
      char* end = nullptr;
      double val = std::strtod(start, &end);
      if (end == start) {
        return false;
      }
      mPos = static_cast<size_t>(end - mSrc.c_str());
      aOut.kind = JsonVal::Number;
      aOut.num = val;
      return true;
    }
    return false;
  }

  const std::string& mSrc;
  size_t mPos = 0;
};

inline std::string MakeResponse(int64_t aId, const std::string& aResultJson) {
  return "{\"id\":" + std::to_string(aId) + ",\"result\":" + aResultJson + "}";
}

inline std::string MakeError(int64_t aId, int aCode, const std::string& aMsg) {
  return "{\"id\":" + std::to_string(aId) + ",\"error\":{\"code\":" +
         std::to_string(aCode) + ",\"message\":" + JsonEscape(aMsg) + "}}";
}

inline std::string MakeEvent(const std::string& aMethod,
                             const std::string& aParamsJson) {
  return "{\"method\":" + JsonEscape(aMethod) + ",\"params\":" + aParamsJson + "}";
}

}

#endif
