#ifndef VGE_WEBGPU_VGESHADERCACHE_H_
#define VGE_WEBGPU_VGESHADERCACHE_H_

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vge::webgpu {

struct ShaderCachePolicy {
  uint64_t mGlobalLimitBytes = 2048ULL * 1024 * 1024;
  uint64_t mOriginLimitBytes = 512ULL * 1024 * 1024;
};

class ShaderCacheOrigin final {
 public:
  ShaderCacheOrigin(std::filesystem::path aDirectory, std::string aPrefix,
                    std::string aOrigin);

  size_t Load(const uint8_t* aKey, size_t aKeySize, uint8_t* aValue,
              size_t aValueSize);
  void Store(const uint8_t* aKey, size_t aKeySize, const uint8_t* aValue,
             size_t aValueSize);
  void FlushIndex();
  size_t PackBytes() const;

 private:
  struct Entry {
    std::string mKind;
    uint64_t mBytes = 0;
    int64_t mCreated = 0;
    int64_t mLastUsed = 0;
  };

  void EnsureLoadedLocked();
  void WriteIndexLocked();
  void WriteMetaLocked();
  std::string EntryFileName(const uint8_t* aKey, size_t aKeySize) const;
  std::filesystem::path PackPath() const;
  std::filesystem::path IndexPath() const;
  std::filesystem::path MetaPath() const;

  const std::filesystem::path mDirectory;
  const std::string mPrefix;
  const std::string mOrigin;
  std::shared_mutex mRwMutex;
  bool mLoaded = false;
  bool mDirty = false;
  bool mMetaDirty = false;
  size_t mPackBytes = 0;
  int64_t mCreatedAt = 0;
  int64_t mLastUsedAt = 0;
  std::atomic<int64_t> mLastAccessMs{0};
  std::ofstream mPackOut;
  std::unordered_map<std::string, std::vector<uint8_t>> mBlobs;
  std::map<std::string, Entry> mEntries;
};

class ShaderCache final {
 public:
  static ShaderCache& Get();

  ShaderCacheOrigin* ForOrigin(const std::string& aOrigin);
  void FlushIndexes();
  const std::filesystem::path& Root() const { return mRoot; }
  ShaderCachePolicy Policy();
  bool CheckGlobalQuota(const std::string& aOrigin, size_t aOriginBytes,
                        size_t aAddBytes);

 private:
  ShaderCache();
  void RefreshPolicyLocked();
  void WriteQuotaAlertLocked(const std::string& aOrigin, uint64_t aTotalBytes,
                             uint64_t aLimitBytes, uint64_t aRequestedBytes);

  std::filesystem::path mRoot;
  std::mutex mMutex;
  std::atomic<int64_t> mLastFlushMs{0};
  std::chrono::steady_clock::time_point mLastPolicyRead;
  std::chrono::steady_clock::time_point mLastQuotaAlert;
  ShaderCachePolicy mPolicy;
  uint64_t mCachedDiskBytes = 0;
  std::map<std::string, std::unique_ptr<ShaderCacheOrigin>> mOrigins;
};

}

#endif
