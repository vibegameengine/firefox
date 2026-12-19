/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef DOM_SCRIPT_AUTODIRECTENTRYSCRIPT_H_
#define DOM_SCRIPT_AUTODIRECTENTRYSCRIPT_H_

#include "MainThreadUtils.h"
#include "js/TracingAPI.h"
#include "js/TypeDecls.h"
#include "mozilla/Attributes.h"
#include "mozilla/Maybe.h"
#include "mozilla/ProfilerLabels.h"
#include "mozilla/dom/JSExecutionManager.h"
#include "mozilla/dom/ScriptSettings.h"

class nsIGlobalObject;

namespace xpc {
class AutoScriptActivity;
}

namespace mozilla {
class ErrorResult;
}

namespace mozilla::dom {

class MOZ_STACK_CLASS AutoDirectIncumbentScript
    : protected ScriptSettingsStackEntry {
 public:
  explicit AutoDirectIncumbentScript(nsIGlobalObject* aGlobalObject);
  ~AutoDirectIncumbentScript();
};

class MOZ_STACK_CLASS AutoDirectEntryScript
    : protected ScriptSettingsStackEntry {
 public:
  AutoDirectEntryScript(nsIGlobalObject* aGlobalObject, JS::Realm* aRealm,
                        const char* aReason, bool aIsMainThread);
  ~AutoDirectEntryScript();

  AutoDirectEntryScript(const AutoDirectEntryScript&) = delete;
  AutoDirectEntryScript& operator=(const AutoDirectEntryScript&) = delete;

  JSContext* cx() const { return mCx; }

  bool AdoptAndCheckException();

  JS::Realm* ExceptionRealm();

  void RethrowInto(ErrorResult& aRv);

  void ReportException();

 private:
  JSContext* mCx;
  bool mIsMainThread;
  vge::jsapi::DirectEntryState mState;
  Maybe<xpc::AutoScriptActivity> mScriptActivity;
  Maybe<AutoProfilerLabel> mAutoProfilerLabel;
  Maybe<AutoRequestJSThreadExecution> mJSThreadExecution;
};

}  // namespace mozilla::dom

#endif  // DOM_SCRIPT_AUTODIRECTENTRYSCRIPT_H_
