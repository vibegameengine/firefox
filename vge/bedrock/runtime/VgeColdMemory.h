#ifndef vge_bedrock_VgeColdMemory_h
#define vge_bedrock_VgeColdMemory_h

#include <stdint.h>

namespace vge::bedrock {

struct ColdMemoryCounters {
  uint32_t totalPasses = 0;
  uint32_t skippedActivePasses = 0;
  uint32_t sweepPasses = 0;
  uint64_t evictedPages = 0;
};

void StartColdMemoryManager();
void SetColdMemoryWindow(void* aHwnd);
void SetColdMemoryViewActive(bool aActive);
ColdMemoryCounters GetColdMemoryCounters();

}

#endif
