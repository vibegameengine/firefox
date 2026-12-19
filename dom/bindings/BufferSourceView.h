/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_dom_BufferSourceView_h
#define mozilla_dom_BufferSourceView_h

#include <stddef.h>
#include <stdint.h>

#include "mozilla/Span.h"

namespace mozilla::dom {

struct BufferSourceView {
  Span<const uint8_t> mBytes;
  size_t mElementSize = 1;
};

}  // namespace mozilla::dom

#endif
