#ifndef VGE_WEBGPU_VGEDAWNCALLBACK_H_
#define VGE_WEBGPU_VGEDAWNCALLBACK_H_

#include <cstddef>
#include <memory>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "dawn/webgpu.h"

namespace vge::webgpu {

namespace detail {

template <typename F, typename Pointer>
struct Trampoline;

template <typename F, typename... Args>
struct Trampoline<F, void (*)(Args...)> {
  static constexpr size_t kUserArgs = sizeof...(Args) - 2;

  template <size_t... I>
  static void Apply(F& aFunction, std::tuple<Args&...>& aArgs,
                    std::index_sequence<I...>) {
    aFunction(std::get<I>(aArgs)...);
  }

  static void Once(Args... aArgs) {
    std::tuple<Args&...> args(aArgs...);
    std::unique_ptr<F> function(static_cast<F*>(std::get<kUserArgs>(args)));
    Apply(*function, args, std::make_index_sequence<kUserArgs>());
  }

  static void Repeating(Args... aArgs) {
    std::tuple<Args&...> args(aArgs...);
    F* function = static_cast<F*>(std::get<kUserArgs>(args));
    Apply(*function, args, std::make_index_sequence<kUserArgs>());
  }
};

}

template <typename Info, typename F>
Info OnceCallback(F&& aFunction,
                  WGPUCallbackMode aMode = WGPUCallbackMode_AllowSpontaneous) {
  using Function = std::decay_t<F>;
  Info info = {};
  info.mode = aMode;
  info.callback =
      &detail::Trampoline<Function, decltype(info.callback)>::Once;
  info.userdata1 = new Function(std::forward<F>(aFunction));
  return info;
}

template <typename Info, typename Function>
Info RepeatingCallback(Function* aFunction) {
  Info info = {};
  info.callback =
      &detail::Trampoline<Function, decltype(info.callback)>::Repeating;
  info.userdata1 = aFunction;
  return info;
}

inline std::string_view FromStringView(WGPUStringView aView) {
  if (!aView.data) {
    return std::string_view();
  }
  if (aView.length == WGPU_STRLEN) {
    return std::string_view(aView.data);
  }
  return std::string_view(aView.data, aView.length);
}

inline WGPUStringView ToStringView(const char* aData, size_t aLength) {
  WGPUStringView view = WGPU_STRING_VIEW_INIT;
  view.data = aData;
  view.length = aLength;
  return view;
}

}

#endif
