/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_net_LoadGroupFlags_h
#define mozilla_net_LoadGroupFlags_h

#include "mozilla/Atomics.h"
#include "nsIRequest.h"
#include "nsISupportsImpl.h"

class nsILoadGroup;

namespace mozilla::net {

class LoadGroupFlags final {
 public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(LoadGroupFlags)

  nsLoadFlags Get() const { return mFlags; }
  void Set(nsLoadFlags aFlags) { mFlags = aFlags; }

  static already_AddRefed<LoadGroupFlags> For(nsILoadGroup* aGroup);

 private:
  ~LoadGroupFlags() = default;

  Atomic<nsLoadFlags> mFlags{0};
};

}  // namespace mozilla::net

#endif
