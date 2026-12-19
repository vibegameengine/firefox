#include "mozilla/net/CookieSitesIndex.h"

#include <algorithm>

#include "mozilla/StaticMutex.h"
#include "nsHashKeys.h"
#include "nsString.h"
#include "nsTHashMap.h"
#include "prtime.h"

namespace mozilla::net {

namespace {

struct Site {
  uint32_t mEntries = 0;
  int64_t mLatestExpiryInMSec = 0;
};

StaticMutex sMutex MOZ_UNANNOTATED;
nsTHashMap<nsCStringHashKey, Site>* sSites = nullptr;
bool sLoaded = false;

nsTHashMap<nsCStringHashKey, Site>& Sites() {
  if (!sSites) {
    sSites = new nsTHashMap<nsCStringHashKey, Site>();
  }
  return *sSites;
}

}  // namespace

void CookieSitesIndex::Add(const nsACString& aBaseDomain) {
  StaticMutexAutoLock lock(sMutex);
  Sites().LookupOrInsert(aBaseDomain).mEntries++;
}

void CookieSitesIndex::NoteExpiry(const nsACString& aBaseDomain,
                                  int64_t aExpiryInMSec) {
  StaticMutexAutoLock lock(sMutex);
  Site& site = Sites().LookupOrInsert(aBaseDomain);
  site.mLatestExpiryInMSec = std::max(site.mLatestExpiryInMSec, aExpiryInMSec);
}

void CookieSitesIndex::Remove(const nsACString& aBaseDomain) {
  StaticMutexAutoLock lock(sMutex);
  auto entry = Sites().Lookup(aBaseDomain);
  if (!entry) {
    return;
  }
  if (entry.Data().mEntries <= 1) {
    entry.Remove();
    return;
  }
  entry.Data().mEntries--;
}

void CookieSitesIndex::MarkLoaded() {
  StaticMutexAutoLock lock(sMutex);
  sLoaded = true;
}

bool CookieSitesIndex::Contains(const nsACString& aBaseDomain) {
  int64_t now = PR_Now() / PR_USEC_PER_MSEC;
  StaticMutexAutoLock lock(sMutex);
  if (!sLoaded) {
    return true;
  }
  auto entry = Sites().Lookup(aBaseDomain);
  return entry && entry.Data().mEntries > 0 &&
         entry.Data().mLatestExpiryInMSec > now;
}

}  // namespace mozilla::net
