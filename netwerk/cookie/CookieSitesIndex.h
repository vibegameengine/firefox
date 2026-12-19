#ifndef mozilla_net_CookieSitesIndex_h
#define mozilla_net_CookieSitesIndex_h

#include <stdint.h>

#include "nsStringFwd.h"

namespace mozilla::net {

class CookieSitesIndex final {
 public:
  static void Add(const nsACString& aBaseDomain);
  static void NoteExpiry(const nsACString& aBaseDomain, int64_t aExpiryInMSec);
  static void Remove(const nsACString& aBaseDomain);
  static bool Contains(const nsACString& aBaseDomain);
  static void MarkLoaded();
};

}  // namespace mozilla::net

#endif
