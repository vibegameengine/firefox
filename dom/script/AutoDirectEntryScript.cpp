/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/dom/AutoDirectEntryScript.h"

#include "js/ErrorReport.h"
#include "js/Exception.h"
#include "js/ProfilingCategory.h"
#include "js/ProfilingStack.h"
#include "js/friend/ErrorMessages.h"
#include "jsapi.h"
#include "mozilla/CycleCollectedJSContext.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/dom/ScriptSettings.h"
#include "nsContentUtils.h"
#include "nsGlobalWindowInner.h"
#include "nsJSUtils.h"
#include "xpcpublic.h"

namespace mozilla::dom {

void WarningOnlyErrorReporter(JSContext* aCx, JSErrorReport* aRep);

AutoDirectIncumbentScript::AutoDirectIncumbentScript(
    nsIGlobalObject* aGlobalObject)
    : ScriptSettingsStackEntry(aGlobalObject, eIncumbentScript) {
  PushEntry(this);
}

AutoDirectIncumbentScript::~AutoDirectIncumbentScript() { PopEntry(this); }

AutoDirectEntryScript::AutoDirectEntryScript(nsIGlobalObject* aGlobalObject,
                                             JS::Realm* aRealm,
                                             const char* aReason,
                                             bool aIsMainThread)
    : ScriptSettingsStackEntry(aGlobalObject, eDirectEntryScript),
      mCx(danger::GetJSContext()),
      mIsMainThread(aIsMainThread) {
  MOZ_ASSERT(aGlobalObject);
  MOZ_ASSERT(aRealm);
  PushEntry(this);
  vge::jsapi::DirectEnterEntry(mCx, aRealm, WarningOnlyErrorReporter, mState);
  mAutoProfilerLabel.emplace(
      "", aReason, JS::ProfilingCategoryPair::JS,
      uint32_t(js::ProfilingStackFrame::Flags::RELEVANT_FOR_JS));
  mJSThreadExecution.emplace(aGlobalObject, aIsMainThread);
  if (aIsMainThread) {
    mScriptActivity.emplace(true);
  }
}

AutoDirectEntryScript::~AutoDirectEntryScript() {
  mJSThreadExecution.reset();
  mAutoProfilerLabel.reset();
  vge::jsapi::DirectEntryUnhideCaller(mCx, mState);
  mScriptActivity.reset();
  ReportException();
  vge::jsapi::DirectLeaveEntry(mCx, mState);
  PopEntry(this);
}

bool AutoDirectEntryScript::AdoptAndCheckException() {
  vge::jsapi::DirectEntryAdoptPending(mCx, mState);
  return vge::jsapi::DirectEntryHasException(mState);
}

JS::Realm* AutoDirectEntryScript::ExceptionRealm() {
  return vge::jsapi::DirectEntryExceptionRealm(mCx, mState);
}

void AutoDirectEntryScript::RethrowInto(ErrorResult& aRv) {
  if (void* exception = vge::jsapi::DirectEntryTakeException(mCx, mState)) {
    aRv.ThrowV8Exception(exception);
  }
}

namespace {

struct ReportClosure {
  nsIGlobalObject* mGlobal;
  bool mIsMainThread;
};

void ReportDirectException(JSContext* aCx, JSErrorReport* aReport,
                           const char* aToString,
                           JS::Handle<JS::Value> aException,
                           JS::Handle<JSObject*> aStack, void* aClosure) {
  auto* closure = static_cast<ReportClosure*>(aClosure);
  JS::Rooted<JSObject*> errorGlobal(aCx,
                                    closure->mGlobal->GetGlobalJSObject());
  if (!closure->mIsMainThread) {
    CycleCollectedJSContext* ccjscx = CycleCollectedJSContext::GetFor(aCx);
    MOZ_ASSERT(ccjscx);
    JS::ExceptionStack exnStack(aCx, aException, aStack);
    JS::SetPendingExceptionStack(aCx, exnStack);
    ccjscx->ReportError(aReport, JS::ConstUTF8CharsZ(aToString));
    JS_ClearPendingException(aCx);
    return;
  }
  RefPtr<xpc::ErrorReport> xpcReport = new xpc::ErrorReport();
  RefPtr<nsGlobalWindowInner> inner = xpc::WindowOrNull(errorGlobal);
  uint64_t innerWindowID = 0;
  if (inner) {
    innerWindowID = inner->WindowID();
  } else if (nsGlobalWindowInner* win = xpc::SandboxWindowOrNull(
                 JS::GetNonCCWObjectGlobal(errorGlobal), aCx)) {
    innerWindowID = win->WindowID();
  }
  bool isChrome =
      nsContentUtils::ObjectPrincipal(errorGlobal)->IsSystemPrincipal();
  xpcReport->Init(aReport, aToString, isChrome, innerWindowID);
  if (inner && aReport->errorNumber != JSMSG_OUT_OF_MEMORY) {
    JS::RootingContext* rcx = JS::RootingContext::get(aCx);
    DispatchScriptErrorEvent(inner, rcx, xpcReport, aException, aStack);
    return;
  }
  JS::Rooted<JSObject*> stack(aCx);
  JS::Rooted<JSObject*> stackGlobal(aCx);
  xpc::FindExceptionStackForConsoleReport(inner, aException, aStack, &stack,
                                          &stackGlobal);
  xpcReport->LogToConsoleWithStack(inner, JS::NothingHandleValue, stack,
                                   stackGlobal);
}

}  // namespace

void AutoDirectEntryScript::ReportException() {
  if (!AdoptAndCheckException()) {
    return;
  }
  vge::jsapi::DirectCountPath("callback-exception-report");
  ReportClosure closure{mGlobalObject, mIsMainThread};
  vge::jsapi::DirectEntryReport(mCx, mState, ReportDirectException, &closure);
}

}  // namespace mozilla::dom
