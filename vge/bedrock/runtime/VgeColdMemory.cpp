#include "VgeColdMemory.h"

#include <windows.h>

#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "prenv.h"

namespace vge::bedrock {

namespace {

constexpr size_t kPageSize = 4096;
constexpr size_t kBlockPages = 16;
constexpr size_t kBlockSize = kPageSize * kBlockPages;
constexpr size_t kTickPages = 512;
constexpr size_t kTickProbes = 4096;
constexpr uint32_t kTickMs = 50;
constexpr uint32_t kPassPauseMs = 15000;
constexpr uint32_t kGraceMs = 30000;
constexpr uint32_t kBaseIntervalMs = 30000;

std::atomic<uintptr_t> gColdOwnHwnd{0};
std::atomic<int32_t> gColdActiveViews{0};
std::atomic<bool> gColdHasExplicitActive{false};
std::atomic<uint32_t> gColdTotalPasses{0};
std::atomic<uint32_t> gColdSkippedActivePasses{0};
std::atomic<uint32_t> gColdSweepPasses{0};
std::atomic<uint64_t> gColdEvictedPages{0};
std::once_flag gColdStartOnce;

uint32_t ReadEnvMs(const char* aName, uint32_t aDefault) {
  const char* text = PR_GetEnv(aName);
  if (!text || !*text) return aDefault;
  unsigned long val = strtoul(text, nullptr, 10);
  return val > 0 ? static_cast<uint32_t>(val) : aDefault;
}

struct Block {
  uint32_t nextProbe = 0;
  uint32_t pass = 0;
  uint16_t evicted = 0;
  bool hot = false;
};

class ColdMemoryManager {
 public:
  void Run() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"VgeColdMemory");
    mLog = !!PR_GetEnv("VGE_MEMORY_TRIM_LOG");
    mLowMemory = CreateMemoryResourceNotification(LowMemoryResourceNotification);
    mPassPauseMs = ReadEnvMs("VGE_COLD_MEMORY_PASS_MS", kPassPauseMs);
    mGraceMs = ReadEnvMs("VGE_COLD_MEMORY_GRACE_MS", kGraceMs);
    mBaseIntervalMs = ReadEnvMs("VGE_COLD_MEMORY_INTERVAL_MS", kBaseIntervalMs);
    InitForegroundTarget();
    for (;;) {
      Pass();
      Sleep(mPassPauseMs);
    }
  }

 private:
  void InitForegroundTarget() {
    mSelfPid = GetCurrentProcessId();
    const char* hostText = PR_GetEnv("VGE_HOST_HWND");
    if (!hostText || !*hostText) {
      hostText = PR_GetEnv("VGE_PARENT_HWND");
    }
    if (hostText && *hostText) {
      HWND candidate = reinterpret_cast<HWND>(
          static_cast<uintptr_t>(strtoull(hostText, nullptr, 16)));
      if (candidate && ::IsWindow(candidate)) {
        mHostHwnd = candidate;
      }
    }
    if (const char* parentText = PR_GetEnv("VGE_PARENT_HWND")) {
      if (*parentText) {
        HWND parent = reinterpret_cast<HWND>(
            static_cast<uintptr_t>(strtoull(parentText, nullptr, 16)));
        if (parent && ::IsWindow(parent)) {
          mParentHwnd = parent;
        }
      }
    }
  }

  HWND ResolveTopRoot() const {
    HWND own = reinterpret_cast<HWND>(gColdOwnHwnd.load(std::memory_order_acquire));
    if (own && ::IsWindow(own)) {
      HWND root = GetAncestor(own, GA_ROOT);
      return root ? root : own;
    }
    if (mParentHwnd && ::IsWindow(mParentHwnd)) {
      HWND root = GetAncestor(mParentHwnd, GA_ROOT);
      return root ? root : mParentHwnd;
    }
    if (mHostHwnd && ::IsWindow(mHostHwnd)) {
      HWND root = GetAncestor(mHostHwnd, GA_ROOT);
      if (root && ::IsWindowVisible(root)) {
        return root;
      }
    }
    return nullptr;
  }

  bool IsActiveAndVisible() const {
    HWND topRoot = ResolveTopRoot();
    if (topRoot && (::IsIconic(topRoot) || !::IsWindowVisible(topRoot))) {
      return false;
    }
    if (gColdHasExplicitActive.load(std::memory_order_acquire)) {
      if (gColdActiveViews.load(std::memory_order_acquire) <= 0) {
        return false;
      }
      if (topRoot) {
        return true;
      }
    }
    return IsForegroundProcessTree();
  }

  bool IsForegroundProcessTree() const {
    HWND fg = GetForegroundWindow();
    if (!fg || IsIconic(fg)) {
      return false;
    }
    HWND fgRoot = GetAncestor(fg, GA_ROOT);
    if (!fgRoot) {
      fgRoot = fg;
    }
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fgRoot, &fgPid);
    if (fgPid && fgPid == mSelfPid) {
      return true;
    }
    if (mHostHwnd && ::IsWindow(mHostHwnd)) {
      HWND hostRoot = GetAncestor(mHostHwnd, GA_ROOT);
      if (!hostRoot) {
        hostRoot = mHostHwnd;
      }
      if (fgRoot == hostRoot) {
        return true;
      }
      DWORD hostPid = 0;
      GetWindowThreadProcessId(hostRoot, &hostPid);
      if (hostPid && fgPid == hostPid) {
        return true;
      }
    }
    return false;
  }

  void Pass() {
    mPass++;
    gColdTotalPasses.fetch_add(1, std::memory_order_relaxed);
    mEvictedInPass = 0;
    mReturnedInPass = 0;
    BOOL low = FALSE;
    mUnderPressure = mLowMemory &&
                     QueryMemoryResourceNotification(mLowMemory, &low) && low;
    if (!mUnderPressure && IsActiveAndVisible()) {
      gColdSkippedActivePasses.fetch_add(1, std::memory_order_relaxed);
      if (mLog) {
        printf("coldmem pass %u skipped (active foreground)\n", mPass);
        fflush(stdout);
      }
      return;
    }
    mAbortedActive = false;
    gColdSweepPasses.fetch_add(1, std::memory_order_relaxed);
    constexpr DWORD kSkipProtectMask =
        PAGE_GUARD | PAGE_NOACCESS | PAGE_EXECUTE | PAGE_EXECUTE_READ |
        PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    uintptr_t cursor = 0;
    MEMORY_BASIC_INFORMATION info;
    while (!mAbortedActive &&
           VirtualQuery(reinterpret_cast<void*>(cursor), &info, sizeof(info))) {
      if (!mUnderPressure && IsActiveAndVisible()) {
        mAbortedActive = true;
        break;
      }
      uintptr_t base = uintptr_t(info.BaseAddress);
      uintptr_t end = base + info.RegionSize;
      if (info.State == MEM_COMMIT && info.Type == MEM_PRIVATE &&
          !(info.Protect & kSkipProtectMask)) {
        VisitRegion(base, end);
      }
      if (end <= cursor) {
        break;
      }
      cursor = end;
    }
    if (!mAbortedActive) {
      for (auto it = mBlocks.begin(); it != mBlocks.end();) {
        it = it->second.pass == mPass ? std::next(it) : mBlocks.erase(it);
      }
    }
    if (mLog) {
      printf("coldmem pass %u blocks %zu evicted_pages %zu returned_pages %zu\n",
             mPass, mBlocks.size(), mEvictedInPass, mReturnedInPass);
      fflush(stdout);
    }
  }

  void VisitRegion(uintptr_t aBase, uintptr_t aEnd) {
    for (uintptr_t block = aBase & ~(kBlockSize - 1); block < aEnd;
         block += kBlockSize) {
      if (mAbortedActive || (!mUnderPressure && IsActiveAndVisible())) {
        mAbortedActive = true;
        return;
      }
      uintptr_t from = std::max(block, aBase);
      uintptr_t to = std::min(block + kBlockSize, aEnd);
      VisitBlock(from, (to - from) / kPageSize);
    }
  }

  void VisitBlock(uintptr_t aFrom, size_t aPages) {
    uint32_t now = GetTickCount();
    auto [it, inserted] = mBlocks.try_emplace(aFrom);
    Block& state = it->second;
    state.pass = mPass;
    if (inserted) {
      state.nextProbe = now + mGraceMs;
      return;
    }
    if (state.hot && !mUnderPressure) {
      return;
    }
    if (int32_t(now - state.nextProbe) < 0) {
      return;
    }
    size_t resident = CountResident(aFrom, aPages);
    Pace(mProbes, 1, kTickProbes);
    if (!mUnderPressure && IsActiveAndVisible()) {
      mAbortedActive = true;
      return;
    }
    state.nextProbe = now + mBaseIntervalMs;
    if (!resident) {
      state.evicted = 0;
      return;
    }
    if (state.evicted && !mUnderPressure) {
      state.hot = true;
      state.evicted = 0;
      mReturnedInPass += resident;
      return;
    }
    VirtualUnlock(reinterpret_cast<void*>(aFrom), aPages * kPageSize);
    state.evicted = uint16_t(resident);
    mEvictedInPass += resident;
    gColdEvictedPages.fetch_add(resident, std::memory_order_relaxed);
    Pace(mEvicted, resident, kTickPages);
    if (!mUnderPressure && IsActiveAndVisible()) {
      mAbortedActive = true;
    }
  }

  size_t CountResident(uintptr_t aFrom, size_t aPages) {
    PSAPI_WORKING_SET_EX_INFORMATION pages[kBlockPages];
    for (size_t i = 0; i < aPages; i++) {
      pages[i].VirtualAddress = reinterpret_cast<void*>(aFrom + i * kPageSize);
      pages[i].VirtualAttributes.Flags = 0;
    }
    if (!QueryWorkingSetEx(GetCurrentProcess(), pages,
                           DWORD(aPages * sizeof(pages[0])))) {
      return 0;
    }
    size_t resident = 0;
    for (size_t i = 0; i < aPages; i++) {
      resident += pages[i].VirtualAttributes.Valid &&
                  !pages[i].VirtualAttributes.Locked;
    }
    return resident;
  }

  void Pace(size_t& aCounter, size_t aAmount, size_t aLimit) {
    aCounter += aAmount;
    if (aCounter >= aLimit) {
      aCounter = 0;
      Sleep(kTickMs);
    }
  }

  std::unordered_map<uintptr_t, Block> mBlocks;
  uint32_t mPass = 0;
  size_t mEvicted = 0;
  size_t mProbes = 0;
  size_t mEvictedInPass = 0;
  size_t mReturnedInPass = 0;
  bool mLog = false;
  bool mUnderPressure = false;
  bool mAbortedActive = false;
  HANDLE mLowMemory = nullptr;
  DWORD mSelfPid = 0;
  HWND mHostHwnd = nullptr;
  HWND mParentHwnd = nullptr;
  uint32_t mPassPauseMs = kPassPauseMs;
  uint32_t mGraceMs = kGraceMs;
  uint32_t mBaseIntervalMs = kBaseIntervalMs;
};

}  // namespace

void SetColdMemoryWindow(void* aHwnd) {
  gColdOwnHwnd.store(reinterpret_cast<uintptr_t>(aHwnd),
                     std::memory_order_release);
}

void SetColdMemoryViewActive(bool aActive) {
  gColdHasExplicitActive.store(true, std::memory_order_release);
  if (aActive) {
    gColdActiveViews.fetch_add(1, std::memory_order_acq_rel);
  } else {
    int32_t prev = gColdActiveViews.fetch_sub(1, std::memory_order_acq_rel);
    if (prev <= 0) {
      gColdActiveViews.store(0, std::memory_order_release);
    }
  }
}

ColdMemoryCounters GetColdMemoryCounters() {
  ColdMemoryCounters out;
  out.totalPasses = gColdTotalPasses.load(std::memory_order_relaxed);
  out.skippedActivePasses =
      gColdSkippedActivePasses.load(std::memory_order_relaxed);
  out.sweepPasses = gColdSweepPasses.load(std::memory_order_relaxed);
  out.evictedPages = gColdEvictedPages.load(std::memory_order_relaxed);
  return out;
}

void StartColdMemoryManager() {
  if (PR_GetEnv("VGE_MEMORY_PRESSURE_DELAY") ||
      PR_GetEnv("VGE_NO_MEMORY_TRIM")) {
    return;
  }
  std::call_once(gColdStartOnce, [] {
    std::thread([] {
      static ColdMemoryManager manager;
      manager.Run();
    }).detach();
  });
}

}  // namespace vge::bedrock
