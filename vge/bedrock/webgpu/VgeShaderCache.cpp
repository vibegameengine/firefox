#include "vge/webgpu/VgeShaderCache.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <string_view>

namespace vge::webgpu {

namespace {

constexpr char kPackMagic[4] = {'M', 'G', 'P', 'K'};
constexpr uint32_t kPackVersion = 3;
constexpr size_t kPackHeaderSize =
    sizeof(kPackMagic) + sizeof(uint32_t) + sizeof(uint64_t) + sizeof(uint64_t);
constexpr const char* kPackName = "cache.pack";
constexpr const char* kIndexName = "index.tsv";
constexpr const char* kMetaName = "meta.tsv";
constexpr const char* kPolicyName = "policy.json";
constexpr const char* kQuotaAlertName = "quota-exceeded.json";
constexpr size_t kMaxCacheEntryBytes = 32 * 1024 * 1024;
constexpr size_t kMaxEntriesPerOrigin = 16384;
constexpr int64_t kIdleEvictMs = 20000;

int64_t SteadyNowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
      .count();
}

uint64_t HashKey(const uint8_t* aKey, size_t aSize) {
  uint64_t hash = 1469598103934665603ull;
  for (size_t i = 0; i < aSize; ++i) {
    hash ^= aKey[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

std::string FileName(const uint8_t* aKey, size_t aSize) {
  std::ostringstream name;
  name << std::hex << std::setw(16) << std::setfill('0')
       << HashKey(aKey, aSize) << ".bin";
  return name.str();
}

std::string KindOf(const uint8_t* aKey, size_t aSize) {
  const std::string_view key(reinterpret_cast<const char*>(aKey), aSize);
  if (key.find("ShaderModuleParseRequest") != std::string_view::npos) {
    return "wgsl-module";
  }
  if (key.find("D3DCompilationRequest") != std::string_view::npos) {
    return "shader-bytecode";
  }
  if (aSize >= 4) {
    uint32_t type = 0;
    memcpy(&type, aKey, sizeof(type));
    if (type == 0) {
      return "compute-pipeline";
    }
    if (type == 1) {
      return "render-pipeline";
    }
  }
  return "other";
}

std::string FormatTime(int64_t aSeconds) {
  const std::time_t time = static_cast<std::time_t>(aSeconds);
  std::tm local = {};
  localtime_s(&local, &time);
  std::ostringstream out;
  out << std::put_time(&local, "%Y-%m-%d %H:%M:%S");
  return out.str();
}

int64_t Now() { return static_cast<int64_t>(std::time(nullptr)); }

std::string SanitizeTsv(const std::string& aText) {
  std::string out;
  out.reserve(aText.size());
  for (char c : aText) {
    if (c == '\t' || c == '\r' || c == '\n') {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string JsonEscape(const std::string& aText) {
  std::string out = "\"";
  for (unsigned char c : aText) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(c));
    } else if (c >= 0x20) {
      out.push_back(static_cast<char>(c));
    }
  }
  out.push_back('"');
  return out;
}

bool ExtractJsonUint64(const std::string& aJson, const char* aKey,
                       uint64_t* aOut) {
  const std::string needle = std::string("\"") + aKey + "\"";
  size_t pos = aJson.find(needle);
  if (pos == std::string::npos) {
    return false;
  }
  pos = aJson.find(':', pos + needle.size());
  if (pos == std::string::npos) {
    return false;
  }
  ++pos;
  while (pos < aJson.size() &&
         (aJson[pos] == ' ' || aJson[pos] == '\t' || aJson[pos] == '\r' ||
          aJson[pos] == '\n')) {
    ++pos;
  }
  if (pos >= aJson.size() || aJson[pos] < '0' || aJson[pos] > '9') {
    return false;
  }
  uint64_t val = 0;
  while (pos < aJson.size() && aJson[pos] >= '0' && aJson[pos] <= '9') {
    val = val * 10 + static_cast<uint64_t>(aJson[pos] - '0');
    ++pos;
  }
  *aOut = val;
  return true;
}

std::string Sha256Hex(const uint8_t* aData, size_t aLen) {
  static constexpr uint32_t kK[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
      0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
      0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
      0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
      0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
      0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
      0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
      0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
      0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
      0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
      0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  auto rotr = [](uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); };
  uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  std::vector<uint8_t> msg(aData, aData + aLen);
  msg.push_back(0x80u);
  while ((msg.size() % 64) != 56) {
    msg.push_back(0);
  }
  const uint64_t bitLen = static_cast<uint64_t>(aLen) * 8ull;
  for (int i = 7; i >= 0; --i) {
    msg.push_back(static_cast<uint8_t>((bitLen >> (i * 8)) & 0xffu));
  }
  for (size_t off = 0; off < msg.size(); off += 64) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (uint32_t(msg[off + i * 4]) << 24) |
             (uint32_t(msg[off + i * 4 + 1]) << 16) |
             (uint32_t(msg[off + i * 4 + 2]) << 8) |
             uint32_t(msg[off + i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
      uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = S0 + maj;
      hh = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (uint32_t v : h) {
    for (int i = 7; i >= 0; --i) {
      out.push_back(kHex[(v >> (i * 4)) & 0xfu]);
    }
  }
  return out;
}

std::string OriginPrefix(const std::string& aOrigin) {
  return Sha256Hex(reinterpret_cast<const uint8_t*>(aOrigin.data()),
                   aOrigin.size())
             .substr(0, 16) +
         "-";
}

}

ShaderCacheOrigin::ShaderCacheOrigin(std::filesystem::path aDirectory,
                                     std::string aPrefix,
                                     std::string aOrigin)
    : mDirectory(std::move(aDirectory)),
      mPrefix(std::move(aPrefix)),
      mOrigin(std::move(aOrigin)) {}

std::string ShaderCacheOrigin::EntryFileName(const uint8_t* aKey,
                                             size_t aKeySize) const {
  return mPrefix + FileName(aKey, aKeySize);
}

std::filesystem::path ShaderCacheOrigin::PackPath() const {
  return mDirectory / (mPrefix + kPackName);
}

std::filesystem::path ShaderCacheOrigin::IndexPath() const {
  return mDirectory / (mPrefix + kIndexName);
}

std::filesystem::path ShaderCacheOrigin::MetaPath() const {
  return mDirectory / (mPrefix + kMetaName);
}

size_t ShaderCacheOrigin::PackBytes() const {
  return mPackBytes;
}

void ShaderCacheOrigin::EnsureLoadedLocked() {
  if (mLoaded) {
    return;
  }
  mLoaded = true;
  mPackBytes = 0;

  const int64_t now = Now();
  if (mCreatedAt == 0) {
    std::ifstream metaIn(MetaPath());
    std::string line;
    if (std::getline(metaIn, line)) {
      std::istringstream ss(line);
      std::string orig, bytesStr, countStr, createdStr, lastStr;
      std::getline(ss, orig, '\t');
      std::getline(ss, bytesStr, '\t');
      std::getline(ss, countStr, '\t');
      std::getline(ss, createdStr, '\t');
      std::getline(ss, lastStr, '\t');
      mCreatedAt = std::strtoll(createdStr.c_str(), nullptr, 10);
    }
  }
  if (mCreatedAt == 0) {
    mCreatedAt = now;
  }
  mLastUsedAt = now;

  std::ifstream in(PackPath(), std::ios::binary);
  if (!in) {
    return;
  }
  in.seekg(0, std::ios::end);
  const std::streamoff fileSize = in.tellg();
  const ShaderCachePolicy pol = ShaderCache::Get().Policy();
  const uint64_t maxRead = pol.mOriginLimitBytes > 0
                               ? std::max<uint64_t>(pol.mOriginLimitBytes,
                                                    2048ULL * 1024 * 1024)
                               : 4096ULL * 1024 * 1024;
  if (fileSize <= 0 || static_cast<uint64_t>(fileSize) > maxRead) {
    return;
  }
  std::vector<uint8_t> raw(static_cast<size_t>(fileSize));
  in.seekg(0, std::ios::beg);
  if (!in.read(reinterpret_cast<char*>(raw.data()), fileSize)) {
    return;
  }

  size_t off = 0;
  const size_t total = raw.size();
  while (off + kPackHeaderSize <= total) {
    if (memcmp(raw.data() + off, kPackMagic, sizeof(kPackMagic)) != 0) {
      break;
    }
    uint32_t ver = 0;
    uint64_t keySize = 0;
    uint64_t valueSize = 0;
    memcpy(&ver, raw.data() + off + 4, sizeof(ver));
    memcpy(&keySize, raw.data() + off + 8, sizeof(keySize));
    memcpy(&valueSize, raw.data() + off + 16, sizeof(valueSize));
    if (ver != kPackVersion || keySize > kMaxCacheEntryBytes ||
        valueSize > kMaxCacheEntryBytes ||
        keySize + valueSize > total - off - kPackHeaderSize) {
      break;
    }
    const uint8_t* keyPtr = raw.data() + off + kPackHeaderSize;
    const uint8_t* valPtr = keyPtr + keySize;
    std::string keyStr(reinterpret_cast<const char*>(keyPtr),
                       static_cast<size_t>(keySize));
    mBlobs[std::move(keyStr)].assign(valPtr, valPtr + valueSize);
    const std::string name = EntryFileName(keyPtr, static_cast<size_t>(keySize));
    Entry& entry = mEntries[name];
    entry.mKind = KindOf(keyPtr, static_cast<size_t>(keySize));
    entry.mBytes = kPackHeaderSize + keySize + valueSize;
    if (entry.mCreated == 0) {
      entry.mCreated = now;
    }
    entry.mLastUsed = now;
    off += kPackHeaderSize + static_cast<size_t>(keySize + valueSize);
  }
  mPackBytes = off;
  if (mPackBytes > 0) {
    mMetaDirty = true;
  }
}

size_t ShaderCacheOrigin::Load(const uint8_t* aKey, size_t aKeySize,
                               uint8_t* aValue, size_t aValueSize) {
  if (!aKey || aKeySize == 0 || aKeySize > kMaxCacheEntryBytes) {
    return 0;
  }
  mLastAccessMs.store(SteadyNowMs(), std::memory_order_relaxed);
  const std::string keyStr(reinterpret_cast<const char*>(aKey), aKeySize);

  {
    std::shared_lock rlock(mRwMutex);
    if (mLoaded) {
      auto it = mBlobs.find(keyStr);
      if (it == mBlobs.end()) {
        return 0;
      }
      const auto& val = it->second;
      if (aValue && aValueSize > 0) {
        if (aValueSize < val.size()) {
          return 0;
        }
        memcpy(aValue, val.data(), val.size());
      }
      return val.size();
    }
  }

  std::unique_lock wlock(mRwMutex);
  EnsureLoadedLocked();
  auto it = mBlobs.find(keyStr);
  if (it == mBlobs.end()) {
    return 0;
  }
  const auto& val = it->second;
  if (aValue && aValueSize > 0) {
    if (aValueSize < val.size()) {
      return 0;
    }
    memcpy(aValue, val.data(), val.size());
  }
  return val.size();
}

void ShaderCacheOrigin::Store(const uint8_t* aKey, size_t aKeySize,
                              const uint8_t* aValue, size_t aValueSize) {
  if (!aKey || aKeySize == 0 || !aValue || aValueSize == 0 ||
      aKeySize > kMaxCacheEntryBytes || aValueSize > kMaxCacheEntryBytes ||
      kPackHeaderSize + aKeySize + aValueSize > kMaxCacheEntryBytes) {
    return;
  }
  mLastAccessMs.store(SteadyNowMs(), std::memory_order_relaxed);

  std::unique_lock wlock(mRwMutex);
  EnsureLoadedLocked();

  const size_t recordBytes = kPackHeaderSize + aKeySize + aValueSize;
  if (mBlobs.size() >= kMaxEntriesPerOrigin) {
    return;
  }
  if (!ShaderCache::Get().CheckGlobalQuota(mOrigin, mPackBytes, recordBytes)) {
    return;
  }

  std::string keyStr(reinterpret_cast<const char*>(aKey), aKeySize);
  auto existing = mBlobs.find(keyStr);
  if (existing != mBlobs.end() && existing->second.size() == aValueSize &&
      memcmp(existing->second.data(), aValue, aValueSize) == 0) {
    return;
  }

  if (!mPackOut.is_open()) {
    std::error_code error;
    if (!std::filesystem::exists(mDirectory, error)) {
      std::filesystem::create_directories(mDirectory, error);
    }
    mPackOut.open(PackPath(), std::ios::binary | std::ios::app);
  }
  if (!mPackOut.is_open()) {
    return;
  }

  const uint64_t keySize = aKeySize;
  const uint64_t valueSize = aValueSize;
  mPackOut.write(kPackMagic, sizeof(kPackMagic));
  mPackOut.write(reinterpret_cast<const char*>(&kPackVersion),
                 sizeof(kPackVersion));
  mPackOut.write(reinterpret_cast<const char*>(&keySize), sizeof(keySize));
  mPackOut.write(reinterpret_cast<const char*>(&valueSize), sizeof(valueSize));
  mPackOut.write(reinterpret_cast<const char*>(aKey), aKeySize);
  mPackOut.write(reinterpret_cast<const char*>(aValue), aValueSize);
  if (!mPackOut) {
    mPackOut.close();
    return;
  }

  mPackBytes += recordBytes;
  mBlobs[std::move(keyStr)].assign(aValue, aValue + aValueSize);

  const int64_t now = Now();
  const std::string file = EntryFileName(aKey, aKeySize);
  Entry& entry = mEntries[file];
  entry.mKind = KindOf(aKey, aKeySize);
  entry.mBytes = recordBytes;
  entry.mCreated = now;
  entry.mLastUsed = now;
  mLastUsedAt = now;
  mDirty = true;
  mMetaDirty = true;
}

void ShaderCacheOrigin::FlushIndex() {
  std::unique_lock wlock(mRwMutex);
  if (mPackOut.is_open()) {
    mPackOut.flush();
    mPackOut.close();
  }
  if (mLoaded) {
    std::error_code ec;
    if (mPackBytes > 0 && !std::filesystem::exists(PackPath(), ec)) {
      if (mPackOut.is_open()) {
        mPackOut.close();
      }
      mBlobs.clear();
      mBlobs.rehash(0);
      mEntries.clear();
      mPackBytes = 0;
      mDirty = false;
      mMetaDirty = false;
      mLoaded = false;
      return;
    }
  }
  if (mDirty) {
    WriteIndexLocked();
  }
  if (mMetaDirty) {
    WriteMetaLocked();
  }
  const int64_t lastMs = mLastAccessMs.load(std::memory_order_relaxed);
  if (mLoaded && lastMs > 0 && SteadyNowMs() - lastMs >= kIdleEvictMs) {
    if (mPackOut.is_open()) {
      mPackOut.close();
    }
    mBlobs.clear();
    mBlobs.rehash(0);
    mLoaded = false;
  }
}

void ShaderCacheOrigin::WriteIndexLocked() {
  const std::filesystem::path indexPath = IndexPath();
  std::ofstream out(indexPath, std::ios::trunc);
  if (!out) {
    return;
  }
  out << "file\tkind\tbytes\tcreated\tlast_used\n";
  for (const auto& [file, entry] : mEntries) {
    out << file << '\t' << entry.mKind << '\t' << entry.mBytes << '\t'
        << FormatTime(entry.mCreated) << '\t' << FormatTime(entry.mLastUsed)
        << '\n';
  }
  out.flush();
  if (out) {
    mDirty = false;
  }
}

void ShaderCacheOrigin::WriteMetaLocked() {
  std::ofstream out(MetaPath(), std::ios::trunc);
  if (!out) {
    return;
  }
  const int64_t now = Now();
  if (mCreatedAt == 0) {
    mCreatedAt = now;
  }
  if (mLastUsedAt == 0) {
    mLastUsedAt = now;
  }
  out << SanitizeTsv(mOrigin) << '\t' << mPackBytes << '\t' << mEntries.size()
      << '\t' << mCreatedAt << '\t' << mLastUsedAt << '\n';
  out.flush();
  if (out) {
    mMetaDirty = false;
  }
}

ShaderCache::ShaderCache() {
  if (const char* directory = std::getenv("VGE_SHADER_CACHE_DIR")) {
    if (directory[0] != '\0' && std::strcmp(directory, "none") != 0) {
      mRoot = directory;
    }
  } else if (const char* local = std::getenv("LOCALAPPDATA")) {
    mRoot = std::filesystem::path(local) / "Magma" / "site-shaders";
  }
}

ShaderCache& ShaderCache::Get() {
  static ShaderCache sCache;
  return sCache;
}

void ShaderCache::RefreshPolicyLocked() {
  const auto now = std::chrono::steady_clock::now();
  if (mLastPolicyRead.time_since_epoch().count() != 0 &&
      now - mLastPolicyRead < std::chrono::seconds(3)) {
    return;
  }
  mLastPolicyRead = now;

  ShaderCachePolicy next;
  if (!mRoot.empty()) {
    std::ifstream in(mRoot / kPolicyName);
    if (in) {
      std::ostringstream ss;
      ss << in.rdbuf();
      const std::string body = ss.str();
      uint64_t limitMb = 0;
      if (ExtractJsonUint64(body, "limitMb", &limitMb)) {
        next.mGlobalLimitBytes = limitMb * 1024ULL * 1024ULL;
      }
      uint64_t perOriginMb = 0;
      if (ExtractJsonUint64(body, "perOriginLimitMb", &perOriginMb)) {
        next.mOriginLimitBytes = perOriginMb * 1024ULL * 1024ULL;
      } else if (next.mGlobalLimitBytes == 0) {
        next.mOriginLimitBytes = 2048ULL * 1024ULL * 1024ULL;
      } else {
        next.mOriginLimitBytes = std::min<uint64_t>(
            next.mGlobalLimitBytes,
            std::max<uint64_t>(512ULL * 1024ULL * 1024ULL,
                               next.mGlobalLimitBytes / 2));
      }
    }

    uint64_t diskTotal = 0;
    std::error_code ec;
    for (const auto& item : std::filesystem::directory_iterator(mRoot, ec)) {
      if (ec) {
        break;
      }
      if (item.is_regular_file(ec) && item.path().extension() == ".pack") {
        diskTotal += item.file_size(ec);
      }
    }
    uint64_t memTotal = 0;
    for (const auto& [name, orig] : mOrigins) {
      memTotal += orig->PackBytes();
    }
    mCachedDiskBytes = std::max(diskTotal, memTotal);
  }
  mPolicy = next;
}

ShaderCachePolicy ShaderCache::Policy() {
  std::lock_guard lock(mMutex);
  RefreshPolicyLocked();
  return mPolicy;
}

void ShaderCache::WriteQuotaAlertLocked(const std::string& aOrigin,
                                        uint64_t aTotalBytes,
                                        uint64_t aLimitBytes,
                                        uint64_t aRequestedBytes) {
  const auto now = std::chrono::steady_clock::now();
  if (mLastQuotaAlert.time_since_epoch().count() != 0 &&
      now - mLastQuotaAlert < std::chrono::seconds(5)) {
    return;
  }
  mLastQuotaAlert = now;
  if (mRoot.empty()) {
    return;
  }
  std::ofstream out(mRoot / kQuotaAlertName, std::ios::trunc);
  if (!out) {
    return;
  }
  out << "{\"origin\":" << JsonEscape(aOrigin)
      << ",\"totalBytes\":" << aTotalBytes
      << ",\"limitBytes\":" << aLimitBytes
      << ",\"requestedBytes\":" << aRequestedBytes
      << ",\"timestamp\":" << Now() << "}\n";
  out.flush();
}

bool ShaderCache::CheckGlobalQuota(const std::string& aOrigin,
                                   size_t aOriginBytes, size_t aAddBytes) {
  std::lock_guard lock(mMutex);
  RefreshPolicyLocked();

  if (mPolicy.mOriginLimitBytes > 0 &&
      static_cast<uint64_t>(aOriginBytes) + aAddBytes >
          mPolicy.mOriginLimitBytes) {
    WriteQuotaAlertLocked(aOrigin, mCachedDiskBytes, mPolicy.mGlobalLimitBytes,
                          aAddBytes);
    return false;
  }
  if (mPolicy.mGlobalLimitBytes > 0 &&
      mCachedDiskBytes + aAddBytes > mPolicy.mGlobalLimitBytes) {
    WriteQuotaAlertLocked(aOrigin, mCachedDiskBytes, mPolicy.mGlobalLimitBytes,
                          aAddBytes);
    return false;
  }
  mCachedDiskBytes += aAddBytes;
  return true;
}

ShaderCacheOrigin* ShaderCache::ForOrigin(const std::string& aOrigin) {
  if (mRoot.empty() || aOrigin.empty() || aOrigin == "null") {
    return nullptr;
  }
  std::lock_guard lock(mMutex);
  auto& origin = mOrigins[aOrigin];
  if (!origin) {
    origin = std::make_unique<ShaderCacheOrigin>(mRoot, OriginPrefix(aOrigin),
                                                 aOrigin);
  }
  return origin.get();
}

void ShaderCache::FlushIndexes() {
  const int64_t nowMs = SteadyNowMs();
  const int64_t lastMs = mLastFlushMs.load(std::memory_order_relaxed);
  if (lastMs != 0 && nowMs - lastMs < 5000) {
    return;
  }
  std::lock_guard lock(mMutex);
  const int64_t lockedLastMs = mLastFlushMs.load(std::memory_order_relaxed);
  if (lockedLastMs != 0 && nowMs - lockedLastMs < 5000) {
    return;
  }
  mLastFlushMs.store(nowMs, std::memory_order_relaxed);
  RefreshPolicyLocked();
  for (auto& [name, origin] : mOrigins) {
    origin->FlushIndex();
  }
}

}
