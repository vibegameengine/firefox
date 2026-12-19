/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "VgeShaderDiskCache.h"

#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "GLLibraryEGL.h"
#include "prenv.h"

#ifdef XP_WIN
#  include <windows.h>
#endif

namespace mozilla::gl {

#ifdef XP_WIN

namespace {

using BlobSize = intptr_t;
using SetBlobFunc = void (*)(const void*, BlobSize, const void*, BlobSize);
using GetBlobFunc = BlobSize (*)(const void*, BlobSize, void*, BlobSize);
using SetBlobCacheFuncs = void(GLAPIENTRY*)(EGLDisplay, SetBlobFunc,
                                            GetBlobFunc);

constexpr uint64_t kMaxCacheBytes = 512ull * 1024 * 1024;
constexpr uint32_t kFormatVersion = 1;
constexpr size_t kMaxMemoryEntries = 512;

std::wstring Utf8ToWidePath(const char* aUtf8) {
  if (!aUtf8 || !*aUtf8) {
    return {};
  }
  int len = MultiByteToWideChar(CP_UTF8, 0, aUtf8, -1, nullptr, 0);
  if (len <= 1) {
    return {};
  }
  std::wstring out(static_cast<size_t>(len - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, aUtf8, -1, out.data(), len - 1);
  return out;
}

bool EnsureDirectoryPath(const std::wstring& aDir) {
  if (aDir.empty()) {
    return false;
  }
  if (CreateDirectoryW(aDir.c_str(), nullptr) ||
      GetLastError() == ERROR_ALREADY_EXISTS) {
    return true;
  }
  size_t pos = aDir.find_last_of(L"\\/");
  if (pos != std::wstring::npos && pos > 2) {
    EnsureDirectoryPath(aDir.substr(0, pos));
  }
  return CreateDirectoryW(aDir.c_str(), nullptr) ||
         GetLastError() == ERROR_ALREADY_EXISTS;
}

uint64_t Fnv1a(const uint8_t* aData, size_t aSize, uint64_t aSeed) {
  uint64_t hash = aSeed;
  for (size_t i = 0; i < aSize; i++) {
    hash ^= aData[i];
    hash *= 0x100000001b3ull;
  }
  return hash;
}

class ShaderDiskCache {
 public:
  static ShaderDiskCache& Get() {
    static ShaderDiskCache cache;
    return cache;
  }

  bool Ready() const { return !mDirectory.empty(); }

  void Set(const void* aKey, BlobSize aKeySize, const void* aValue,
           BlobSize aValueSize) {
    if (aKeySize <= 0 || aValueSize <= 0) {
      return;
    }
    std::string name = NameOf(aKey, aKeySize);
    Entry entry;
    entry.key.assign(static_cast<const uint8_t*>(aKey),
                     static_cast<const uint8_t*>(aKey) + aKeySize);
    entry.value.assign(static_cast<const uint8_t*>(aValue),
                       static_cast<const uint8_t*>(aValue) + aValueSize);
    {
      std::lock_guard<std::mutex> lock(mMutex);
      if (mEntries.size() >= kMaxMemoryEntries &&
          mEntries.find(name) == mEntries.end()) {
        mEntries.erase(mEntries.begin());
      }
      mEntries[name] = entry;
    }
    {
      std::lock_guard<std::mutex> lock(mWriteMutex);
      if (mWriteQueue.size() < 2048) {
        mWriteQueue.emplace_back(std::move(name), std::move(entry));
        mWriteCv.notify_one();
      }
    }
  }

  BlobSize GetBlob(const void* aKey, BlobSize aKeySize, void* aValue,
                   BlobSize aValueSize) {
    if (aKeySize <= 0) {
      return 0;
    }
    std::string name = NameOf(aKey, aKeySize);
    std::lock_guard<std::mutex> lock(mMutex);
    auto it = mEntries.find(name);
    if (it == mEntries.end()) {
      Entry entry;
      if (!Read(name, entry)) {
        return 0;
      }
      if (mEntries.size() >= kMaxMemoryEntries) {
        mEntries.erase(mEntries.begin());
      }
      it = mEntries.emplace(name, std::move(entry)).first;
    }
    const Entry& entry = it->second;
    if (entry.key.size() != size_t(aKeySize) ||
        memcmp(entry.key.data(), aKey, entry.key.size()) != 0) {
      mEntries.erase(it);
      return 0;
    }
    BlobSize size = BlobSize(entry.value.size());
    if (aValue && aValueSize >= size) {
      memcpy(aValue, entry.value.data(), entry.value.size());
    }
    return size;
  }

 private:
  struct Entry {
    std::vector<uint8_t> key;
    std::vector<uint8_t> value;
  };

  ShaderDiskCache() {
    if (PR_GetEnv("VGE_NO_SHADER_CACHE")) {
      return;
    }
    std::wstring directory;
    if (const char* cacheDir = PR_GetEnv("VGE_SHADER_CACHE_DIR")) {
      if (_stricmp(cacheDir, "none") == 0) {
        return;
      }
      std::wstring base = Utf8ToWidePath(cacheDir);
      if (!base.empty()) {
        while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) {
          base.pop_back();
        }
        directory = base + L"\\angle";
      }
    }
    if (directory.empty()) {
      wchar_t temp[MAX_PATH];
      DWORD length = GetTempPathW(MAX_PATH, temp);
      if (!length || length >= MAX_PATH) {
        return;
      }
      std::wstring profile = std::wstring(temp) + L"vge-bedrock-profile";
      directory = profile + L"\\shader-cache";
    }
    if (!EnsureDirectoryPath(directory)) {
      return;
    }
    mDirectory = directory;
    std::thread([this]() { WriterLoop(); }).detach();
    std::thread([directory]() { Trim(directory); }).detach();
  }

  void WriterLoop() {
    for (;;) {
      std::pair<std::string, Entry> job;
      {
        std::unique_lock<std::mutex> lock(mWriteMutex);
        mWriteCv.wait(lock, [this]() { return !mWriteQueue.empty(); });
        job = std::move(mWriteQueue.front());
        mWriteQueue.pop_front();
      }
      Write(job.first, job.second);
    }
  }

  static std::string NameOf(const void* aKey, BlobSize aKeySize) {
    const auto* bytes = static_cast<const uint8_t*>(aKey);
    uint64_t first = Fnv1a(bytes, size_t(aKeySize), 0xcbf29ce484222325ull);
    uint64_t second = Fnv1a(bytes, size_t(aKeySize), 0x84222325cbf29ce4ull);
    char name[33];
    snprintf(name, sizeof(name), "%016llx%016llx",
             static_cast<unsigned long long>(first),
             static_cast<unsigned long long>(second));
    return name;
  }

  std::wstring PathOf(const std::string& aName, const wchar_t* aSuffix) const {
    return mDirectory + L"\\" + std::wstring(aName.begin(), aName.end()) +
           aSuffix;
  }

  void Write(const std::string& aName, const Entry& aEntry) const {
    std::wstring temporary = PathOf(aName, L".tmp");
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      return;
    }
    uint32_t header[3] = {kFormatVersion, uint32_t(aEntry.key.size()),
                          uint32_t(aEntry.value.size())};
    DWORD written = 0;
    bool ok = WriteFile(file, header, sizeof(header), &written, nullptr) &&
              WriteFile(file, aEntry.key.data(), DWORD(aEntry.key.size()),
                        &written, nullptr) &&
              WriteFile(file, aEntry.value.data(), DWORD(aEntry.value.size()),
                        &written, nullptr);
    CloseHandle(file);
    if (!ok) {
      DeleteFileW(temporary.c_str());
      return;
    }
    if (!MoveFileExW(temporary.c_str(), PathOf(aName, L".bin").c_str(),
                     MOVEFILE_REPLACE_EXISTING)) {
      DeleteFileW(temporary.c_str());
    }
  }

  bool Read(const std::string& aName, Entry& aEntry) const {
    std::wstring path = PathOf(aName, L".bin");
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      return false;
    }
    LARGE_INTEGER fileSize = {};
    uint32_t header[3] = {};
    DWORD read = 0;
    constexpr uint32_t kMaxEntryBytes = 32u * 1024u * 1024u;
    bool ok = GetFileSizeEx(file, &fileSize) &&
              fileSize.QuadPart >= static_cast<LONGLONG>(sizeof(header)) &&
              ReadFile(file, header, sizeof(header), &read, nullptr) &&
              read == sizeof(header) && header[0] == kFormatVersion &&
              header[1] <= kMaxEntryBytes && header[2] <= kMaxEntryBytes &&
              uint64_t(sizeof(header)) + uint64_t(header[1]) +
                  uint64_t(header[2]) ==
                  static_cast<uint64_t>(fileSize.QuadPart);
    if (ok) {
      aEntry.key.resize(header[1]);
      aEntry.value.resize(header[2]);
      ok = ReadFile(file, aEntry.key.data(), header[1], &read, nullptr) &&
           read == header[1] &&
           ReadFile(file, aEntry.value.data(), header[2], &read, nullptr) &&
           read == header[2];
    }
    CloseHandle(file);
    return ok;
  }

  static void Trim(const std::wstring& aDirectory) {
    struct Found {
      std::wstring path;
      uint64_t size;
      uint64_t time;
    };
    std::vector<Found> found;
    uint64_t total = 0;
    WIN32_FIND_DATAW data;
    HANDLE search =
        FindFirstFileW((aDirectory + L"\\*.bin").c_str(), &data);
    if (search == INVALID_HANDLE_VALUE) {
      return;
    }
    do {
      uint64_t size =
          (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
      uint64_t time = (uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) |
                      data.ftLastWriteTime.dwLowDateTime;
      found.push_back({aDirectory + L"\\" + data.cFileName, size, time});
      total += size;
    } while (FindNextFileW(search, &data));
    FindClose(search);
    if (total <= kMaxCacheBytes) {
      return;
    }
    std::sort(found.begin(), found.end(),
              [](const Found& a, const Found& b) { return a.time < b.time; });
    for (const Found& file : found) {
      if (total <= kMaxCacheBytes) {
        break;
      }
      if (DeleteFileW(file.path.c_str())) {
        total -= file.size;
      }
    }
  }

  std::wstring mDirectory;
  std::mutex mMutex;
  std::unordered_map<std::string, Entry> mEntries;
  std::mutex mWriteMutex;
  std::condition_variable mWriteCv;
  std::deque<std::pair<std::string, Entry>> mWriteQueue;
};

void SetBlob(const void* aKey, BlobSize aKeySize, const void* aValue,
             BlobSize aValueSize) {
  ShaderDiskCache::Get().Set(aKey, aKeySize, aValue, aValueSize);
}

BlobSize GetBlob(const void* aKey, BlobSize aKeySize, void* aValue,
                 BlobSize aValueSize) {
  return ShaderDiskCache::Get().GetBlob(aKey, aKeySize, aValue, aValueSize);
}

}  // namespace

void InstallShaderDiskCache(const GLLibraryEGL& aLib, EGLDisplay aDisplay,
                            const char* aDisplayExtensions) {
  if (!aDisplayExtensions ||
      !strstr(aDisplayExtensions, "EGL_ANDROID_blob_cache")) {
    return;
  }
  auto setFuncs = reinterpret_cast<SetBlobCacheFuncs>(
      aLib.fGetProcAddress("eglSetBlobCacheFuncsANDROID"));
  if (!setFuncs || !ShaderDiskCache::Get().Ready()) {
    return;
  }
  setFuncs(aDisplay, SetBlob, GetBlob);
}

#else

void InstallShaderDiskCache(const GLLibraryEGL&, EGLDisplay, const char*) {}

#endif

}  // namespace mozilla::gl
