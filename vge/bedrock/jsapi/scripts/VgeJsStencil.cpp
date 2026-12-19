#include "VgeJsScripts.h"
#include "platform/VgeJsPlatform.h"
#include "v8-vge.h"

#include <windows.h>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <unordered_set>
#include <vector>

#include "v8-locker.h"

#include "js/Transcoding.h"
#include "js/friend/ErrorMessages.h"

namespace vge::jsapi {

struct StreamedHolder {
  std::mutex lock;
  std::unique_ptr<v8::ScriptCompiler::StreamedSource> stream;
};

namespace {

std::mutex gLiveStreamsLock;
std::unordered_map<uint64_t, std::vector<std::weak_ptr<StreamedHolder>>>
    gLiveStreams;
std::unordered_set<uint64_t> gPurgedStreamRuntimes;

std::shared_ptr<StreamedHolder> RegisterRuntimeStream(
    uint64_t aRuntimeId,
    std::unique_ptr<v8::ScriptCompiler::StreamedSource> aStream) {
  if (!aStream) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(gLiveStreamsLock);
  if (gPurgedStreamRuntimes.count(aRuntimeId)) {
    aStream.reset();
    return nullptr;
  }
  auto holder = std::make_shared<StreamedHolder>();
  holder->stream = std::move(aStream);
  auto& vec = gLiveStreams[aRuntimeId];
  if (vec.size() >= 64) {
    vec.erase(
        std::remove_if(vec.begin(), vec.end(),
                       [](const std::weak_ptr<StreamedHolder>& w) {
                         return w.expired();
                       }),
        vec.end());
  }
  vec.push_back(holder);
  return holder;
}

std::unique_ptr<v8::ScriptCompiler::StreamedSource> TakeStreamedSource(
    std::shared_ptr<StreamedHolder>& aHolder) {
  std::shared_ptr<StreamedHolder> holder = std::move(aHolder);
  if (!holder) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(holder->lock);
  return std::move(holder->stream);
}

}

void PurgeRuntimeStreams(uint64_t aRuntimeId) {
  std::vector<std::weak_ptr<StreamedHolder>> entries;
  {
    std::lock_guard<std::mutex> lock(gLiveStreamsLock);
    gPurgedStreamRuntimes.insert(aRuntimeId);
    auto it = gLiveStreams.find(aRuntimeId);
    if (it != gLiveStreams.end()) {
      entries = std::move(it->second);
      gLiveStreams.erase(it);
    }
  }
  for (auto& weak : entries) {
    if (std::shared_ptr<StreamedHolder> holder = weak.lock()) {
      std::lock_guard<std::mutex> hlock(holder->lock);
      holder->stream.reset();
    }
  }
}

}

js::frontend::InitialStencilAndDelazifications::
    ~InitialStencilAndDelazifications() {
  streamed.reset();
}

namespace js {

class FrontendContext {
 public:
  ~FrontendContext() { ClearFailedStream(); }

  void ClearFailedStream() {
    failedStream.reset();
    failedStencil = nullptr;
    failedRuntime = 0;
  }

  std::atomic<bool> cancelRequested{false};
  bool allowCancel = false;
  bool cancelled = false;
  bool hadError = false;
  bool outOfMemory = false;
  JSExnType errorType = JSEXN_SYNTAXERR;
  std::string message;
  std::string filename;
  uint32_t line = 0;
  uint32_t column = 1;
  std::u16string linebuf;
  size_t tokenOffset = 0;
  bool muted = false;
  JS::NativeStackSize stackQuota = 0;
  uint64_t ownerRuntime = 0;
  uint64_t failedRuntime = 0;
  std::shared_ptr<vge::jsapi::StreamedHolder> failedStream;
  RefPtr<JS::Stencil> failedStencil;
};

}

namespace vge::jsapi {

namespace {

struct HelperIsolate {
  v8::Isolate* isolate = nullptr;
  v8::ArrayBuffer::Allocator* allocator = nullptr;
  v8::Global<v8::Context> context;

  HelperIsolate() {
    NoteHelperIsolateCreated();
    v8::Isolate::CreateParams params;
    allocator = v8::ArrayBuffer::Allocator::NewDefaultAllocator();
    params.array_buffer_allocator = allocator;
    isolate = v8::Isolate::New(params);
    v8::Locker locker(isolate);
    v8::Isolate::Scope isolateScope(isolate);
    v8::HandleScope scope(isolate);
    v8::Local<v8::Context> ctx = v8::Context::New(isolate);
    ctx->SetAlignedPointerInEmbedderData(kRealmEmbedderIndex, nullptr,
                                         kRealmEmbedderTag);
    context.Reset(isolate, ctx);
  }

  ~HelperIsolate() {
    {
      v8::Locker locker(isolate);
      context.Reset();
      PumpHelperIsolate(CurrentPlatform(), isolate);
    }
    ForgetHelperIsolate(CurrentPlatform(), isolate);
    isolate->Dispose();
    delete allocator;
  }
};

struct HelperPool {
  std::mutex lock;
  std::condition_variable released;
  std::vector<std::unique_ptr<HelperIsolate>> helpers;
  std::vector<HelperIsolate*> freeHelpers;
  size_t creating = 0;
  bool closed = false;
};

HelperPool& GetHelperPool() {
  static auto* sPool = new HelperPool();
  return *sPool;
}

HelperIsolate* AcquireHelper() {
  HelperPool& pool = GetHelperPool();
  {
    std::lock_guard<std::mutex> lock(pool.lock);
    if (pool.closed) {
      return nullptr;
    }
    if (!pool.freeHelpers.empty()) {
      HelperIsolate* helper = pool.freeHelpers.back();
      pool.freeHelpers.pop_back();
      return helper;
    }
    pool.creating++;
  }
  auto created = std::make_unique<HelperIsolate>();
  HelperIsolate* helper = created.get();
  std::lock_guard<std::mutex> lock(pool.lock);
  pool.creating--;
  pool.helpers.push_back(std::move(created));
  return helper;
}

void ReleaseHelper(HelperIsolate* aHelper) {
  HelperPool& pool = GetHelperPool();
  {
    std::lock_guard<std::mutex> lock(pool.lock);
    pool.freeHelpers.push_back(aHelper);
  }
  pool.released.notify_all();
}

class HelperLease {
 public:
  HelperLease() : mHelper(AcquireHelper()) {
    if (mHelper) {
      mLocker.emplace(mHelper->isolate);
    }
  }
  ~HelperLease() {
    if (mHelper) {
      mLocker.reset();
      ReleaseHelper(mHelper);
    }
  }
  explicit operator bool() const { return mHelper; }
  HelperIsolate& get() { return *mHelper; }

 private:
  HelperIsolate* mHelper;
  std::optional<v8::Locker> mLocker;
};

class BorrowedSourceStream final
    : public v8::ScriptCompiler::FlexibleExternalSourceStream {
 public:
  BorrowedSourceStream(const SharedSource& aSource,
                       const std::atomic<bool>* aCancelRequested)
      : mLength(aSource.size()),
        mOneByte(aSource.isOneByte()),
        mCancelRequested(aCancelRequested) {
    if (mLength) {
      if (mOneByte) {
        mKeep1 = aSource.pinOneByte();
      } else {
        mKeep2 = aSource.pinTwoByte();
      }
    }
  }

  Chunk GetNextChunk() override {
    if ((mCancelRequested &&
         mCancelRequested->load(std::memory_order_relaxed)) ||
        mOffset >= mLength) {
      return Chunk();
    }
    constexpr size_t kChunkChars = 65536;
    size_t take = std::min(kChunkChars, mLength - mOffset);
    size_t pos = mOffset;
    mOffset += take;
    if (mOneByte) {
      return Chunk(reinterpret_cast<const uint8_t*>(mKeep1->data() + pos), pos,
                   take, ChunkEncoding::kOneByte);
    }
    return Chunk(reinterpret_cast<const uint8_t*>(mKeep2->data() + pos), pos,
                 take, ChunkEncoding::kTwoByte);
  }

 private:
  size_t mLength = 0;
  size_t mOffset = 0;
  bool mOneByte = true;
  const std::atomic<bool>* mCancelRequested = nullptr;
  std::shared_ptr<const std::string> mKeep1;
  std::shared_ptr<const std::u16string> mKeep2;
};

}

void DisposeHelperIsolates() {
  HelperPool& pool = GetHelperPool();
  std::vector<std::unique_ptr<HelperIsolate>> helpers;
  {
    std::unique_lock<std::mutex> lock(pool.lock);
    pool.closed = true;
    pool.released.wait(lock, [&pool] {
      return pool.creating == 0 &&
             pool.freeHelpers.size() == pool.helpers.size();
    });
    helpers.swap(pool.helpers);
    pool.freeHelpers.clear();
  }
}

bool RunOnHelperIsolate(
    const std::function<void(v8::Isolate*, v8::Local<v8::Context>)>& aWork) {
  HelperLease lease;
  if (!lease) {
    return false;
  }
  HelperIsolate& helper = lease.get();
  v8::Isolate::Scope isolateScope(helper.isolate);
  v8::HandleScope scope(helper.isolate);
  v8::Local<v8::Context> context = helper.context.Get(helper.isolate);
  v8::Context::Scope contextScope(context);
  aWork(helper.isolate, context);
  return true;
}

namespace {

void FillStencil(JS::Stencil* aStencil,
                 const JS::ReadOnlyCompileOptions& aOptions, bool aIsModule) {
  aStencil->isModule = aIsModule;
  if (aOptions.filename()) {
    aStencil->filename = aOptions.filename().c_str();
  }
  if (aOptions.introducerFilename()) {
    aStencil->introducerFilename = aOptions.introducerFilename().c_str();
  }
  if (aOptions.sourceMapURL()) {
    aStencil->sourceMapURL = aOptions.sourceMapURL();
  }
  aStencil->introductionType = aOptions.introductionType;
  aStencil->lineno = aOptions.lineno;
  aStencil->column = aOptions.column.oneOriginValue();
  aStencil->mutedErrors = aOptions.mutedErrors();
  aStencil->nonSyntacticScope = aOptions.nonSyntacticScope;
  aStencil->noScriptRval = aOptions.noScriptRval;
  aStencil->hideFromDebugger =
      JS::InstantiateOptions(aOptions).hideScriptFromDebugger;
}

void FillDataFromStencil(JSContext* aCx, ScriptData* aData,
                         const JS::Stencil* aStencil) {
  aData->realm = aCx->realm();
  aData->filename = aStencil->filename;
  aData->introducerFilename = aStencil->introducerFilename;
  aData->introductionType = aStencil->introductionType;
  aData->sourceMapURL = aStencil->sourceMapURL;
  aData->lineno = aStencil->lineno;
  aData->column = aStencil->column;
  aData->mutedErrors = aStencil->mutedErrors;
  aData->nonSyntacticScope = aStencil->nonSyntacticScope;
  aData->noScriptRval = aStencil->noScriptRval;
  aData->hideFromDebugger = aStencil->hideFromDebugger;
  aData->isModule = aStencil->isModule;
  aData->source = aStencil->source;
}

void RecordFrontendError(js::FrontendContext* aFc, v8::Isolate* aIsolate,
                         v8::Local<v8::Context> aContext, v8::TryCatch& aTry) {
  aFc->hadError = true;
  if (aTry.HasTerminated() || aTry.Exception().IsEmpty()) {
    aFc->outOfMemory = true;
    return;
  }
  v8::Local<v8::Value> exception = aTry.Exception();
  aFc->errorType = JSEXN_SYNTAXERR;
  if (exception->IsObject()) {
    v8::Local<v8::Object> error = exception.As<v8::Object>();
    v8::Local<v8::Value> name;
    v8::Local<v8::Value> text;
    if (error->Get(aContext, V8String(aIsolate, "name")).ToLocal(&name)) {
      aFc->errorType = ExnTypeFromName(Utf8Of(aIsolate, name));
    }
    if (error->Get(aContext, V8String(aIsolate, "message")).ToLocal(&text)) {
      aFc->message = Utf8Of(aIsolate, text);
    }
  } else {
    aFc->message = Utf8Of(aIsolate, exception);
  }
  v8::Local<v8::Message> message = aTry.Message();
  if (!message.IsEmpty()) {
    aFc->filename = Utf8Of(aIsolate, message->GetScriptResourceName());
    aFc->line = uint32_t(message->GetLineNumber(aContext).FromMaybe(0));
    int start = message->GetStartColumn(aContext).FromMaybe(0);
    aFc->column = uint32_t(start + 1);
    aFc->tokenOffset = size_t(std::max(start, 0));
    aFc->muted = !message->IsSharedCrossOrigin();
    v8::Local<v8::String> line;
    if (message->GetSourceLine(aContext).ToLocal(&line)) {
      aFc->linebuf = Utf16Of(aIsolate, line);
    }
  }
}

v8::ScriptOrigin StencilOrigin(v8::Isolate* aIsolate, const JS::Stencil* aStencil,
                               uint32_t aReferrerId) {
  ScriptData data;
  data.filename = aStencil->filename;
  data.sourceMapURL = aStencil->sourceMapURL;
  data.lineno = aStencil->lineno;
  data.column = aStencil->column;
  data.mutedErrors = aStencil->mutedErrors;
  data.referrerId = aReferrerId;
  return OriginFor(aIsolate, &data, aStencil->isModule);
}

bool CompileInIsolate(v8::Isolate* aIsolate, v8::Local<v8::Context> aContext,
                      JS::Stencil* aStencil, uint32_t aReferrerId,
                      v8::Local<v8::UnboundScript>* aUnbound,
                      v8::Local<v8::Module>* aModule, bool aMakeCache,
                      v8::TryCatch& aTry) {
  v8::ScriptCompiler::Source source(
      V8Source(aIsolate, aStencil->source),
      StencilOrigin(aIsolate, aStencil, aReferrerId));
  v8::ScriptCompiler::CachedData* cache = nullptr;
  if (aStencil->isModule) {
    if (!v8::ScriptCompiler::CompileModule(aIsolate, &source).ToLocal(aModule)) {
      return false;
    }
    if (aMakeCache) {
      cache = v8::ScriptCompiler::CreateCodeCache(
          (*aModule)->GetUnboundModuleScript());
    }
  } else {
    if (!v8::ScriptCompiler::CompileUnboundScript(aIsolate, &source)
             .ToLocal(aUnbound)) {
      return false;
    }
    if (aMakeCache) {
      cache = v8::ScriptCompiler::CreateCodeCache(*aUnbound);
    }
  }
  if (cache) {
    aStencil->codeCache.assign(cache->data, cache->data + cache->length);
    delete cache;
  }
  return true;
}

void ResetStencilV8Handles(JS::Stencil* aStencil) {
  aStencil->firstModule.Reset();
  aStencil->cachedUnbound.Reset();
  aStencil->cachedModuleScript.Reset();
}

template <typename Unit>
already_AddRefed<JS::Stencil> CompileOffThread(
    js::FrontendContext* aFc, const JS::ReadOnlyCompileOptions& aOptions,
    JS::SourceText<Unit>& aSrcBuf, bool aIsModule) {
  if (aFc->cancelRequested) {
    aFc->cancelled = true;
    return nullptr;
  }
  RefPtr<JS::Stencil> stencil = already_AddRefed<JS::Stencil>(new JS::Stencil());
  FillStencil(stencil, aOptions, aIsModule);
  stencil->source = SharedSource::FromSourceText(aSrcBuf);
  stencil->sourceLength = stencil->source.size();

  uint64_t rtId =
      aFc->ownerRuntime ? aFc->ownerRuntime : PrimaryRuntimeId();
  if (v8::Isolate* targetIsolate = RetainRuntimeIsolate(rtId)) {
    auto stream = std::make_unique<BorrowedSourceStream>(
        stencil->source, &aFc->cancelRequested);
    auto streamed =
        std::make_unique<v8::ScriptCompiler::StreamedSource>(std::move(stream));
    std::unique_ptr<v8::ScriptCompiler::ScriptStreamingTask> task(
        v8::ScriptCompiler::StartStreaming(
            targetIsolate, streamed.get(),
            aIsModule ? v8::ScriptType::kModule : v8::ScriptType::kClassic));
    if (task) {
      NoteStreamedCompile();
      v8::vge::RunStreamedScriptTask(targetIsolate, streamed.get(),
                                     aFc->stackQuota);
      if (aFc->cancelRequested) {
        streamed.reset();
        ReleaseRuntimeIsolate(rtId);
        aFc->cancelled = true;
        return nullptr;
      }
      bool hasErr = v8::vge::StreamedScriptHasError(streamed.get());
      std::shared_ptr<StreamedHolder> holder =
          RegisterRuntimeStream(rtId, std::move(streamed));
      ReleaseRuntimeIsolate(rtId);
      if (!holder) {
        aFc->cancelled = true;
        return nullptr;
      }
      if (hasErr) {
        aFc->ClearFailedStream();
        aFc->hadError = true;
        aFc->failedStream = std::move(holder);
        aFc->failedStencil = stencil;
        aFc->failedRuntime = rtId;
        return nullptr;
      }
      stencil->ownerRuntime = rtId;
      stencil->streamed = std::move(holder);
      return stencil.forget();
    }
    streamed.reset();
    ReleaseRuntimeIsolate(rtId);
  }

  HelperLease lease;
  if (!lease) {
    aFc->cancelled = true;
    return nullptr;
  }
  HelperIsolate& helper = lease.get();
  v8::Isolate::Scope isolateScope(helper.isolate);
  v8::HandleScope scope(helper.isolate);
  v8::Local<v8::Context> context = helper.context.Get(helper.isolate);
  v8::Context::Scope contextScope(context);
  if (aFc->stackQuota) {
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    uintptr_t here = uintptr_t(&low);
    JS::NativeStackSize quota =
        std::min<JS::NativeStackSize>(aFc->stackQuota, here - low);
    helper.isolate->SetStackLimit(here - quota);
  }
  v8::TryCatch tryCatch(helper.isolate);
  v8::Local<v8::UnboundScript> unbound;
  v8::Local<v8::Module> module;
  if (!CompileInIsolate(helper.isolate, context, stencil, 0, &unbound, &module,
                        true, tryCatch)) {
    RecordFrontendError(aFc, helper.isolate, context, tryCatch);
    return nullptr;
  }
  PumpHelperIsolate(CurrentPlatform(), helper.isolate);
  if (aFc->cancelRequested) {
    aFc->cancelled = true;
    return nullptr;
  }
  return stencil.forget();
}

template <typename Unit>
already_AddRefed<JS::Stencil> CompileOnContext(
    JSContext* aCx, const JS::ReadOnlyCompileOptions& aOptions,
    JS::SourceText<Unit>& aSrcBuf, bool aIsModule) {
  EnsureIsolateSetup(aCx);
  DrainGraveyard();
  if (!ValidateFilename(aCx, aOptions.filename().c_str(),
                        JS::InstantiateOptions(aOptions).skipFilenameValidation)) {
    return nullptr;
  }
  RefPtr<JS::Stencil> stencil = already_AddRefed<JS::Stencil>(new JS::Stencil());
  FillStencil(stencil, aOptions, aIsModule);
  stencil->source = SharedSource::FromSourceText(aSrcBuf);
  stencil->sourceLength = stencil->source.size();
  AutoV8 scope(aCx);
  v8::Local<v8::Context> ctx =
      scope.context().IsEmpty() ? EnsureCompilerContext(aCx) : scope.context();
  mozilla::Maybe<v8::Context::Scope> fallbackScope;
  if (scope.context().IsEmpty()) {
    fallbackScope.emplace(ctx);
  }
  ScriptData* data = new ScriptData();
  FillDataFromStencil(aCx, data, stencil);
  data->realm = nullptr;
  NewReferrerId(data);
  v8::TryCatch tryCatch(aCx->isolate);
  v8::Local<v8::UnboundScript> unbound;
  v8::Local<v8::Module> module;
  if (!CompileInIsolate(aCx->isolate, ctx, stencil,
                        data->referrerId, &unbound, &module, false, tryCatch)) {
    MaybeReleaseScriptData(data);
    ReportPending(aCx, tryCatch);
    return nullptr;
  }
  stencil->ownerRuntime = aCx->runtime->id;
  stencil->mainData = data;
  HoldScriptData(data);
  if (aIsModule) {
    stencil->firstModule.Reset(aCx->isolate, module);
    stencil->cachedModuleScript.Reset(aCx->isolate,
                                      module->GetUnboundModuleScript());
    LinkCompiledScript(
        aCx->isolate, data,
        v8::vge::ScriptHostDefinedOptions(module->GetUnboundModuleScript()));
    RegisterV8ScriptId(data, module->ScriptId());
  } else {
    data->unbound.Reset(aCx->isolate, unbound);
    stencil->cachedUnbound.Reset(aCx->isolate, unbound);
    LinkCompiledScript(aCx->isolate, data,
                       v8::vge::ScriptHostDefinedOptions(unbound));
    RegisterV8ScriptId(data, unbound->GetId());
  }
  return stencil.forget();
}

bool EnsureCodeCache(JS::Stencil* aStencil) {
  if (!aStencil->codeCache.empty()) {
    return true;
  }
  JSContext* cx = CurrentContext();
  if (!cx || cx->runtime->id != aStencil->ownerRuntime) {
    return true;
  }
  v8::HandleScope scope(cx->isolate);
  std::unique_ptr<v8::ScriptCompiler::CachedData> cache;
  if (aStencil->isModule) {
    if (!aStencil->cachedModuleScript.IsEmpty()) {
      cache.reset(v8::ScriptCompiler::CreateCodeCache(
          aStencil->cachedModuleScript.Get(cx->isolate)));
    } else if (!aStencil->firstModule.IsEmpty()) {
      cache.reset(v8::ScriptCompiler::CreateCodeCache(
          aStencil->firstModule.Get(cx->isolate)->GetUnboundModuleScript()));
    }
  } else {
    if (!aStencil->cachedUnbound.IsEmpty()) {
      cache.reset(v8::ScriptCompiler::CreateCodeCache(
          aStencil->cachedUnbound.Get(cx->isolate)));
    } else if (aStencil->mainData && !aStencil->mainData->unbound.IsEmpty()) {
      cache.reset(v8::ScriptCompiler::CreateCodeCache(
          aStencil->mainData->unbound.Get(cx->isolate)));
    }
  }
  if (cache) {
    aStencil->codeCache.assign(cache->data, cache->data + cache->length);
  }
  return true;
}

constexpr char kStencilMagic[8] = {'V', 'G', 'E', 'S', 'T', 'N', 'C', '2'};

struct Writer {
  JS::TranscodeBuffer& buffer;
  bool ok = true;

  void bytes(const void* aData, size_t aLength) {
    ok = ok && buffer.append(static_cast<const uint8_t*>(aData), aLength);
  }
  void u32(uint32_t aValue) { bytes(&aValue, sizeof(aValue)); }
  void str(const std::string& aValue) {
    u32(uint32_t(aValue.size()));
    bytes(aValue.data(), aValue.size());
  }
  void str16(const std::u16string& aValue) {
    u32(uint32_t(aValue.size()));
    bytes(aValue.data(), aValue.size() * sizeof(char16_t));
  }
  void source(const SharedSource& aSource) {
    if (aSource.isOneByte()) {
      u32(1);
      auto s = aSource.pinOneByte();
      if (s) {
        str(*s);
      } else {
        u32(0);
      }
      return;
    }
    u32(2);
    str16(aSource.copyUtf16());
  }
};

struct Reader {
  const uint8_t* cursor;
  const uint8_t* end;
  bool ok = true;

  bool bytes(void* aOut, size_t aLength) {
    if (!ok || size_t(end - cursor) < aLength) {
      ok = false;
      return false;
    }
    memcpy(aOut, cursor, aLength);
    cursor += aLength;
    return true;
  }
  uint32_t u32() {
    uint32_t value = 0;
    bytes(&value, sizeof(value));
    return value;
  }
  std::string str() {
    uint32_t length = u32();
    std::string out;
    if (ok && size_t(readerRemaining()) >= length) {
      out.assign(reinterpret_cast<const char*>(cursor), length);
      cursor += length;
    } else {
      ok = false;
    }
    return out;
  }
  std::u16string str16() {
    uint32_t length = u32();
    std::u16string out;
    if (ok && readerRemaining() / sizeof(char16_t) >= length) {
      out.resize(length);
      memcpy(out.data(), cursor, size_t(length) * sizeof(char16_t));
      cursor += size_t(length) * sizeof(char16_t);
    } else {
      ok = false;
    }
    return out;
  }
  SharedSource source() {
    uint32_t kind = u32();
    if (kind == 1) {
      return SharedSource::FromLatin1(str());
    }
    if (kind == 2) {
      SharedSource out;
      out = str16();
      return out;
    }
    ok = false;
    return SharedSource();
  }
  size_t readerRemaining() const { return size_t(end - cursor); }
};

JS::TranscodeResult Encode(JS::Stencil* aStencil, JS::TranscodeBuffer& aBuffer) {
  EnsureCodeCache(aStencil);
  if (aStencil->codeCache.empty()) {
    return JS::TranscodeResult::Failure_BadBuildId;
  }
  Writer writer{aBuffer};
  writer.bytes(kStencilMagic, sizeof(kStencilMagic));
  writer.u32(v8::ScriptCompiler::CachedDataVersionTag());
  uint32_t flags = (aStencil->isModule ? 1 : 0) |
                   (aStencil->mutedErrors ? 2 : 0) |
                   (aStencil->nonSyntacticScope ? 4 : 0) |
                   (aStencil->noScriptRval ? 8 : 0) |
                   (aStencil->hideFromDebugger ? 16 : 0);
  writer.u32(flags);
  writer.u32(aStencil->lineno);
  writer.u32(aStencil->column);
  writer.u32(uint32_t(aStencil->sourceLength));
  writer.str(aStencil->filename);
  writer.str16(aStencil->sourceMapURL);
  writer.source(aStencil->source);
  writer.u32(uint32_t(aStencil->codeCache.size()));
  writer.bytes(aStencil->codeCache.data(), aStencil->codeCache.size());
  return writer.ok ? JS::TranscodeResult::Ok : JS::TranscodeResult::Throw;
}

JS::TranscodeResult Decode(const JS::ReadOnlyDecodeOptions& aOptions,
                           const JS::TranscodeRange& aRange,
                           JS::Stencil** aStencilOut) {
  Reader reader{aRange.begin().get(), aRange.end().get()};
  char magic[sizeof(kStencilMagic)];
  if (!reader.bytes(magic, sizeof(magic)) ||
      memcmp(magic, kStencilMagic, sizeof(magic)) != 0) {
    return JS::TranscodeResult::Failure_BadDecode;
  }
  if (reader.u32() != v8::ScriptCompiler::CachedDataVersionTag()) {
    return JS::TranscodeResult::Failure_BadBuildId;
  }
  RefPtr<JS::Stencil> stencil = already_AddRefed<JS::Stencil>(new JS::Stencil());
  uint32_t flags = reader.u32();
  stencil->isModule = flags & 1;
  stencil->mutedErrors = flags & 2;
  stencil->nonSyntacticScope = flags & 4;
  stencil->noScriptRval = flags & 8;
  stencil->hideFromDebugger = flags & 16;
  stencil->lineno = reader.u32();
  stencil->column = reader.u32();
  stencil->sourceLength = reader.u32();
  stencil->filename = reader.str();
  stencil->sourceMapURL = reader.str16();
  stencil->source = reader.source();
  uint32_t cacheLength = reader.u32();
  if (reader.ok && size_t(reader.end - reader.cursor) >= cacheLength) {
    stencil->codeCache.assign(reader.cursor, reader.cursor + cacheLength);
    reader.cursor += cacheLength;
  } else {
    reader.ok = false;
  }
  if (!reader.ok) {
    return JS::TranscodeResult::Failure_BadDecode;
  }
  if (aOptions.introducerFilename()) {
    stencil->introducerFilename = aOptions.introducerFilename().c_str();
  }
  stencil->introductionType = aOptions.introductionType;
  *aStencilOut = stencil.forget().take();
  return JS::TranscodeResult::Ok;
}

v8::MaybeLocal<v8::UnboundScript> CompileFromStencilCache(
    JSContext* aCx, JS::Stencil* aStencil, ScriptData* aData) {
  v8::Isolate* isolate = aCx->isolate;
  v8::ScriptCompiler::CachedData* cache = nullptr;
  if (!aStencil->codeCache.empty()) {
    cache = new v8::ScriptCompiler::CachedData(
        aStencil->codeCache.data(), int(aStencil->codeCache.size()),
        v8::ScriptCompiler::CachedData::BufferNotOwned);
  }
  v8::ScriptCompiler::Source source(
      V8Source(isolate, aData->source),
      OriginFor(isolate, aData, false), cache);
  return v8::ScriptCompiler::CompileUnboundScript(
      isolate, &source,
      cache ? v8::ScriptCompiler::kConsumeCodeCache
            : v8::ScriptCompiler::kNoCompileOptions);
}

v8::MaybeLocal<v8::Module> CompileModuleFromStencilCache(
    JSContext* aCx, JS::Stencil* aStencil, ScriptData* aData) {
  v8::Isolate* isolate = aCx->isolate;
  v8::ScriptCompiler::CachedData* cache = nullptr;
  if (!aStencil->codeCache.empty()) {
    cache = new v8::ScriptCompiler::CachedData(
        aStencil->codeCache.data(), int(aStencil->codeCache.size()),
        v8::ScriptCompiler::CachedData::BufferNotOwned);
  }
  v8::ScriptCompiler::Source source(
      V8Source(isolate, aData->source),
      OriginFor(isolate, aData, true), cache);
  return v8::ScriptCompiler::CompileModule(
      isolate, &source,
      cache ? v8::ScriptCompiler::kConsumeCodeCache
            : v8::ScriptCompiler::kNoCompileOptions);
}

}

}

using namespace vge::jsapi;

JS::FrontendContext* JS::NewFrontendContext(
    JS::AllowCancellingCompilation allowCancellingCompilation) {
  js::FrontendContext* fc = new js::FrontendContext();
  fc->allowCancel =
      allowCancellingCompilation == JS::AllowCancellingCompilation::Yes;
  if (JSContext* cx = CurrentContext()) {
    fc->ownerRuntime = cx->runtime->id;
  } else {
    fc->ownerRuntime = PrimaryRuntimeId();
  }
  return fc;
}

void JS::DestroyFrontendContext(JS::FrontendContext* fc) { delete fc; }

void JS::SetNativeStackQuota(JS::FrontendContext* fc,
                             JS::NativeStackSize stackSize) {
  fc->stackQuota = stackSize;
}

bool JS::HadFrontendErrors(JS::FrontendContext* fc) {
  return fc->hadError || fc->outOfMemory || fc->cancelled;
}

bool JS::ConvertFrontendErrorsToRuntimeErrors(
    JSContext* cx, JS::FrontendContext* fc,
    const JS::ReadOnlyCompileOptions& options) {
  if (fc->failedStream && fc->failedStencil) {
    std::unique_ptr<v8::ScriptCompiler::StreamedSource> failed =
        TakeStreamedSource(fc->failedStream);
    if (failed && cx && cx->runtime->id == fc->failedRuntime) {
      EnsureIsolateSetup(cx);
      AutoV8 scope(cx);
      v8::Local<v8::Context> ctx =
          scope.context().IsEmpty() ? EnsureCompilerContext(cx) : scope.context();
      mozilla::Maybe<v8::Context::Scope> fallbackScope;
      if (scope.context().IsEmpty()) {
        fallbackScope.emplace(ctx);
      }
      v8::TryCatch tryCatch(cx->isolate);
      JS::Stencil* st = fc->failedStencil.get();
      v8::ScriptOrigin origin = StencilOrigin(cx->isolate, st, 0);
      v8::Local<v8::String> fullSource = V8Source(cx->isolate, st->source);
      if (st->isModule) {
        (void)v8::ScriptCompiler::CompileModule(
            ctx, failed.get(), fullSource, origin);
      } else {
        (void)v8::vge::CompileStreamedUnboundScript(
            cx->isolate, failed.get(), fullSource, origin);
      }
      RecordFrontendError(fc, cx->isolate, ctx, tryCatch);
    } else {
      fc->errorType = JSEXN_SYNTAXERR;
      fc->message = "SyntaxError";
      fc->filename =
          options.filename() ? options.filename().c_str() : "<unknown>";
      fc->line = options.lineno;
      fc->column = options.column.oneOriginValue();
    }
    fc->ClearFailedStream();
  }
  if (fc->outOfMemory) {
    ReportOutOfMemoryWithStack(cx);
    return false;
  }
  if (fc->cancelled) {
    return false;
  }
  if (fc->hadError) {
    ThrowErrorAt(cx, fc->errorType, fc->message, fc->filename, fc->line,
                 fc->column, fc->linebuf, fc->tokenOffset, fc->muted);
  }
  return true;
}

void JS::RequestFrontendCompilationCancellation(JS::FrontendContext* fc) {
  fc->cancelRequested = true;
}

void JS::ClearFrontendErrors(JS::FrontendContext* fc) {
  fc->ClearFailedStream();
  fc->hadError = false;
  fc->outOfMemory = false;
  fc->cancelled = false;
  fc->message.clear();
  fc->filename.clear();
  fc->linebuf.clear();
  fc->line = 0;
  fc->column = 1;
  fc->tokenOffset = 0;
}

void JS::detail::ReportSourceTooLong(JS::FrontendContext* fc) {
  fc->hadError = true;
  fc->errorType = JSEXN_RANGEERR;
  fc->message = js::GetErrorMessage(nullptr, JSMSG_SOURCE_TOO_LONG)->format;
  fc->filename = "<unknown>";
  fc->line = 0;
  fc->column = 1;
  fc->linebuf.clear();
  fc->tokenOffset = 0;
  fc->muted = false;
}

already_AddRefed<JS::Stencil> JS::CompileGlobalScriptToStencil(
    JS::FrontendContext* fc, const JS::ReadOnlyCompileOptions& options,
    JS::SourceText<mozilla::Utf8Unit>& srcBuf) {
  return CompileOffThread(fc, options, srcBuf, false);
}

already_AddRefed<JS::Stencil> JS::CompileGlobalScriptToStencil(
    JS::FrontendContext* fc, const JS::ReadOnlyCompileOptions& options,
    JS::SourceText<char16_t>& srcBuf) {
  return CompileOffThread(fc, options, srcBuf, false);
}

already_AddRefed<JS::Stencil> JS::CompileModuleScriptToStencil(
    JS::FrontendContext* fc, const JS::ReadOnlyCompileOptions& options,
    JS::SourceText<mozilla::Utf8Unit>& srcBuf) {
  return CompileOffThread(fc, options, srcBuf, true);
}

already_AddRefed<JS::Stencil> JS::CompileModuleScriptToStencil(
    JS::FrontendContext* fc, const JS::ReadOnlyCompileOptions& options,
    JS::SourceText<char16_t>& srcBuf) {
  return CompileOffThread(fc, options, srcBuf, true);
}

already_AddRefed<JS::Stencil> JS::CompileGlobalScriptToStencil(
    JSContext* cx, const ReadOnlyCompileOptions& options,
    SourceText<mozilla::Utf8Unit>& srcBuf) {
  return CompileOnContext(cx, options, srcBuf, false);
}

already_AddRefed<JS::Stencil> JS::CompileGlobalScriptToStencil(
    JSContext* cx, const ReadOnlyCompileOptions& options,
    SourceText<char16_t>& srcBuf) {
  return CompileOnContext(cx, options, srcBuf, false);
}

already_AddRefed<JS::Stencil> JS::CompileModuleScriptToStencil(
    JSContext* cx, const ReadOnlyCompileOptions& options,
    SourceText<mozilla::Utf8Unit>& srcBuf) {
  return CompileOnContext(cx, options, srcBuf, true);
}

already_AddRefed<JS::Stencil> JS::CompileModuleScriptToStencil(
    JSContext* cx, const ReadOnlyCompileOptions& options,
    SourceText<char16_t>& srcBuf) {
  return CompileOnContext(cx, options, srcBuf, true);
}

bool JS::PrepareForInstantiate(JS::FrontendContext* fc, JS::Stencil& stencil,
                               JS::InstantiationStorage& storage) {
  if (!storage.gcOutput_) {
    storage.gcOutput_ = new js::frontend::PreallocatedCompilationGCOutput();
  }
  storage.gcOutput_->prepared = true;
  return true;
}

JS::InstantiationStorage::~InstantiationStorage() { delete gcOutput_; }

void JS::StencilAddRef(JS::Stencil* stencil) { stencil->refCount++; }

void JS::StencilRelease(JS::Stencil* stencil) {
  if (--stencil->refCount == 0) {
    stencil->streamed.reset();
    JSContext* cx = CurrentContext();
    bool onOwner = cx && cx->runtime->id == stencil->ownerRuntime;
    bool hasV8Globals = !stencil->firstModule.IsEmpty() ||
                        !stencil->cachedUnbound.IsEmpty() ||
                        !stencil->cachedModuleScript.IsEmpty();
    if ((!hasV8Globals && !stencil->mainData) || onOwner) {
      ResetStencilV8Handles(stencil);
      if (stencil->mainData) {
        DropScriptData(stencil->mainData);
      }
      delete stencil;
      return;
    }
    bool queued = Bury(stencil->ownerRuntime, [stencil] {
      ResetStencilV8Handles(stencil);
      if (stencil->mainData) {
        DropScriptData(stencil->mainData);
      }
      delete stencil;
    });
    if (!queued) {
      delete stencil;
    }
  }
}

bool JS::StencilIsBorrowed(JS::Stencil* stencil) { return stencil->borrowed; }

size_t JS::SizeOfStencil(JS::Stencil* stencil,
                         mozilla::MallocSizeOf mallocSizeOf) {
  return mallocSizeOf(stencil) + stencil->source.residentBytes() +
         stencil->codeCache.capacity() + stencil->filename.capacity() +
         stencil->introducerFilename.capacity() +
         stencil->sourceMapURL.capacity() * sizeof(char16_t);
}

JSScript* JS::InstantiateGlobalStencil(JSContext* cx,
                                       const InstantiateOptions& options,
                                       Stencil* stencil,
                                       InstantiationStorage* storage) {
  EnsureIsolateSetup(cx);
  DrainGraveyard();
  if (!ValidateFilename(cx, stencil->filename.c_str(),
                        options.skipFilenameValidation)) {
    return nullptr;
  }
  ScriptData* main = stencil->mainData;
  if (main && stencil->ownerRuntime == cx->runtime->id &&
      !main->unbound.IsEmpty() &&
      (!main->cell || main->realm == cx->realm())) {
    SetScriptDataRealm(main, cx->realm());
    main->hideFromDebugger = options.hideScriptFromDebugger;
    stencil->mainData = nullptr;
    if (!main->cell) {
      NewScriptCell(cx, main);
    }
    DropScriptData(main);
    return main->cell;
  }
  AutoV8 scope(cx);
  v8::Local<v8::Context> ctx =
      scope.context().IsEmpty() ? EnsureCompilerContext(cx) : scope.context();
  mozilla::Maybe<v8::Context::Scope> fallbackScope;
  if (scope.context().IsEmpty()) {
    fallbackScope.emplace(ctx);
  }
  ScriptData* data = new ScriptData();
  FillDataFromStencil(cx, data, stencil);
  data->hideFromDebugger = options.hideScriptFromDebugger;
  NewReferrerId(data);
  v8::TryCatch tryCatch(cx->isolate);
  v8::Local<v8::UnboundScript> unbound;
  std::unique_ptr<v8::ScriptCompiler::StreamedSource> streamed =
      stencil->ownerRuntime == cx->runtime->id
          ? TakeStreamedSource(stencil->streamed)
          : nullptr;
  if (streamed) {
    bool ok =
        v8::vge::CompileStreamedUnboundScript(
            cx->isolate, streamed.get(),
            V8Source(cx->isolate, data->source),
            OriginFor(cx->isolate, data, false))
            .ToLocal(&unbound);
    streamed.reset();
    if (!ok) {
      MaybeReleaseScriptData(data);
      ReportPending(cx, tryCatch);
      return nullptr;
    }
    stencil->cachedUnbound.Reset(cx->isolate, unbound);
  } else if (!stencil->cachedUnbound.IsEmpty() &&
             stencil->ownerRuntime == cx->runtime->id) {
    unbound = stencil->cachedUnbound.Get(cx->isolate);
  } else {
    if (!CompileFromStencilCache(cx, stencil, data).ToLocal(&unbound)) {
      MaybeReleaseScriptData(data);
      ReportPending(cx, tryCatch);
      return nullptr;
    }
    if (!stencil->ownerRuntime) {
      stencil->ownerRuntime = cx->runtime->id;
      stencil->cachedUnbound.Reset(cx->isolate, unbound);
    }
  }
  data->unbound.Reset(cx->isolate, unbound);
  LinkCompiledScript(cx->isolate, data,
                     v8::vge::ScriptHostDefinedOptions(unbound));
  RegisterV8ScriptId(data, unbound->GetId());
  return NewScriptCell(cx, data);
}

JSObject* JS::InstantiateModuleStencil(JSContext* cx,
                                       const InstantiateOptions& options,
                                       Stencil* stencil,
                                       InstantiationStorage* storage) {
  EnsureIsolateSetup(cx);
  DrainGraveyard();
  if (!ValidateFilename(cx, stencil->filename.c_str(),
                        options.skipFilenameValidation)) {
    return nullptr;
  }
  AutoV8 scope(cx);
  v8::Local<v8::Context> ctx =
      scope.context().IsEmpty() ? EnsureCompilerContext(cx) : scope.context();
  mozilla::Maybe<v8::Context::Scope> fallbackScope;
  if (scope.context().IsEmpty()) {
    fallbackScope.emplace(ctx);
  }
  if (stencil->mainData && stencil->ownerRuntime == cx->runtime->id &&
      !stencil->firstModule.IsEmpty()) {
    ScriptData* data = stencil->mainData;
    SetScriptDataRealm(data, cx->realm());
    data->hideFromDebugger = options.hideScriptFromDebugger;
    v8::Local<v8::Module> module = stencil->firstModule.Get(cx->isolate);
    stencil->firstModule.Reset();
    stencil->mainData = nullptr;
    NewScriptCell(cx, data);
    JSObject* moduleObject = NewModuleObjectFor(cx, module, data);
    DropScriptData(data);
    return moduleObject;
  }
  ScriptData* data = new ScriptData();
  FillDataFromStencil(cx, data, stencil);
  data->hideFromDebugger = options.hideScriptFromDebugger;
  NewReferrerId(data);
  v8::TryCatch tryCatch(cx->isolate);
  v8::Local<v8::Module> module;
  std::unique_ptr<v8::ScriptCompiler::StreamedSource> streamed =
      stencil->ownerRuntime == cx->runtime->id
          ? TakeStreamedSource(stencil->streamed)
          : nullptr;
  if (streamed) {
    bool ok =
        v8::ScriptCompiler::CompileModule(
            ctx, streamed.get(),
            V8Source(cx->isolate, data->source),
            OriginFor(cx->isolate, data, true))
            .ToLocal(&module);
    streamed.reset();
    if (!ok) {
      MaybeReleaseScriptData(data);
      ReportPending(cx, tryCatch);
      return nullptr;
    }
    stencil->cachedModuleScript.Reset(cx->isolate,
                                      module->GetUnboundModuleScript());
  } else {
    if (!CompileModuleFromStencilCache(cx, stencil, data).ToLocal(&module)) {
      MaybeReleaseScriptData(data);
      ReportPending(cx, tryCatch);
      return nullptr;
    }
    if (!stencil->ownerRuntime) {
      stencil->ownerRuntime = cx->runtime->id;
      stencil->cachedModuleScript.Reset(cx->isolate,
                                        module->GetUnboundModuleScript());
    }
  }
  LinkCompiledScript(
      cx->isolate, data,
      v8::vge::ScriptHostDefinedOptions(module->GetUnboundModuleScript()));
  RegisterV8ScriptId(data, module->ScriptId());
  NewScriptCell(cx, data);
  return NewModuleObjectFor(cx, module, data);
}

JS::TranscodeResult JS::EncodeStencil(JSContext* cx, Stencil* stencil,
                                      TranscodeBuffer& buffer) {
  JS::TranscodeResult result = Encode(stencil, buffer);
  if (result == JS::TranscodeResult::Throw) {
    ReportOutOfMemoryWithStack(cx);
  }
  return result;
}

JS::TranscodeResult JS::EncodeStencil(JS::FrontendContext* fc,
                                      Stencil* stencil,
                                      TranscodeBuffer& buffer) {
  JS::TranscodeResult result = Encode(stencil, buffer);
  if (result == JS::TranscodeResult::Throw) {
    fc->outOfMemory = true;
  }
  return result;
}

JS::TranscodeResult JS::DecodeStencil(JSContext* cx,
                                      const ReadOnlyDecodeOptions& options,
                                      const TranscodeRange& range,
                                      Stencil** stencilOut) {
  return Decode(options, range, stencilOut);
}

JS::TranscodeResult JS::DecodeStencil(JS::FrontendContext* fc,
                                      const ReadOnlyDecodeOptions& options,
                                      const TranscodeRange& range,
                                      Stencil** stencilOut) {
  return Decode(options, range, stencilOut);
}

bool JS::StartCollectingDelazifications(JSContext* cx,
                                        JS::Handle<JSScript*> script,
                                        Stencil* stencil,
                                        CollectDelazificationsResult& result) {
  ScriptData* data = ScriptDataOf(script);
  if (data->collectingDelazifications) {
    result = CollectDelazificationsResult::AlreadyStarted;
    return true;
  }
  data->collectingDelazifications = true;
  result = CollectDelazificationsResult::NewlyStarted;
  return true;
}

bool JS::StartCollectingDelazifications(JSContext* cx,
                                        JS::Handle<JSObject*> module,
                                        Stencil* stencil,
                                        CollectDelazificationsResult& result) {
  JS::Rooted<JSScript*> script(cx, JS::GetModuleScript(module));
  if (!script) {
    result = CollectDelazificationsResult::NotSupported;
    return true;
  }
  return StartCollectingDelazifications(cx, script, stencil, result);
}

void JS::AbortCollectingDelazifications(JSScript* script) {
  ScriptDataOf(script)->collectingDelazifications = false;
}

void JS::AbortCollectingDelazifications(JSObject* module) {
  JSContext* cx = CurrentContext();
  JS::Rooted<JSObject*> rooted(cx, module);
  if (JSScript* script = JS::GetModuleScript(rooted)) {
    ScriptDataOf(script)->collectingDelazifications = false;
  }
}

bool JS::IsStencilCacheable(JS::Stencil* stencil) { return stencil->cacheable; }

size_t JS::GetScriptSourceLength(JS::Stencil* stencil) {
  return stencil->sourceLength;
}

bool JS::GetScriptSourceText(JSContext* cx, JS::Stencil* stencil,
                             JS::MutableHandle<JS::Value> result) {
  JSString* text = NewJSStringFromSource(cx, stencil->source);
  if (!text) {
    return false;
  }
  result.setString(text);
  return true;
}
