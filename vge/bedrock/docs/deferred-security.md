# Отложено: безопасность

Решение пользователя (2026-11-21): работа по кросс-ориджин и безопасности отложена, приоритет — скорость. Код
раунда CCW не откатывается; он лежит в рабочем дереве незакоммиченным, потому что даёт регрессию (пункт 1).
Подробности каждого пункта — docs/decision-log.md, разделы «CCW кросс-ориджин окна и Location на стороне JSAPI» и
«Чужой глобал в коэрсивной сигнатуре».

## 1. Регрессия ccw-retain: `location.href` чужого окна читается

- gen12 (коммит 747e369dd2) — как Firefox; gen15 — `before-href` отдаёт URL фрейма, `loc-href` и `loc-string` —
  пустую строку вместо SecurityError (results/ccwr-g15.log против results/ccwr-firefox.log).
- Внесено незакоммиченным раундом CCW: `ToV8` отдаёт V8 цели для политики-обёртки
  (jsapi/VgeJsValues.cpp `ToV8`, `WebCrossOriginTarget` в jsapi/proxies/VgeJsWrappers.cpp:574), `OwnV8`
  (VgeJsValues.cpp:321), `WrapCrossOriginForCaller` (VgeJsValues.cpp:637), булевы `ValueFromV8` по всем
  JSAPI-путям, снятый короткий путь окна в `WrapObjectImpl` (jsapi/classes/VgeJsRealms.cpp:245) и в `Rewrap`.
- Сделать: найти, где доступ к `href` у Location, полученного через CCW, проходит без проверки (CCW теперь
  отображается в V8 как цель, и V8-доступ идёт мимо `CrossOriginObjectWrapper`), исправить, повторить ccwr.

## 2. CCW окна и Location на стороне JSAPI — расхождения стендов

- xo-view (results/xov-g15.log): `xo-location-as-dictionary` — у нас `false`, у Firefox SecurityError на
  `bubbles` (Location читается как словарь мимо обёртки); текст `DataCloneError` отличается («Proxy object could
  not be cloned.»).
- xo-domain (results/xod-g15.log): `dom-kept-location-href-after` — у нас `string`, у Firefox SecurityError: токен
  `document.domain` (jsapi/classes/VgeJsRealms.cpp:621 `RealmDocumentDomainChanged`) не закрывает Location.
- Сделать: после пункта 1 — довести xo-view и xo-domain до Firefox.

## 3. Стенд xo-site: вход через JSAPI и мутация

- Базовый лог Firefox (results/xos-firefox.log) снят до добавления строк `site-*-init-1/2`; снять заново.
- `initMouseEvent(view)` — прямой метод, не путь CCW. Дефект найден: в коэрсивной сигнатуре чужой глобал давал
  TypeError мимо медленного пути (MouseEventBinding.cpp `v8_initMouseEvent_sig0_body`). Правка в дереве, не собрана:
  guard `DirectForeignGlobalValue` (jsapi/VgeV8Direct.h) из `guardsAndConversions` (dom/bindings/Codegen.py, ветка
  `coerce`). Сделать: собрать, проверить ожидание из журнала, приложить `bindingpath argument-foreign-global`.
- Мутация: временно вернуть решение «окно остаётся сырым» (WebWindowStaysRaw) на одну сборку, стенд обязан упасть.

## 4. `this` у вызываемого прокси

- V8 перезаписывает получатель целью перед делегатом call-as-function:
  C:\projects\v8-build\v8\src\builtins\x64\builtins-x64.cc:2141-2144
  (`movq(args.GetReceiverOperand(), target)`), поэтому `CallAsFunction` (jsapi/proxies/VgeJsProxies.cpp:833) не
  видит исходный `this`.
- Сделать (по критику): правка форка V8 для всех входов в делегат — Call, CallVarargs, CallWithSpread,
  CallWithArrayLike (Reflect.apply, apply/call), путь CallProxy, Construct callable API-объектов, места в
  Maglev/Turbofan (искать `CALL_AS_FUNCTION_DELEGATE`, `GetCallAsFunctionDelegate`); исходный получатель —
  `This()`, цель — `Holder()`; `InterceptorScope(cx, aInfo.This())` в `CallAsFunction` перевести на `Holder()`.
  Стенд: обычный вызов, `.call(x)`, `Reflect.apply`, spread, вызов из оптимизированного кода, против SM
  `Wrapper::call`.

## 5. `GetPromiseResult`

- gen15 собран с булевой `ValueFromV8` и `mozalloc_handle_oom` на провал — ложный OOM-краш: `NewProxyCell`
  возвращает nullptr и при исключении/прерывании V8 (jsapi/proxies/VgeJsProxies.cpp:1469-1488).
- В дереве (не собрано): сырое значение без обёртки, как SM (js/src/jsapi.cpp:2938-2943), обёртку делают
  вызывающие (jsapi/buffers/VgeJsPromises.cpp `JS::GetPromiseResult`). Сделать: собрать, проверить.

## 6. Расхождение transplant с SM

- У нас существующая CCW на WindowProxy при `JS_TransplantObject` становится пересыльщиком
  (`js::Wrapper::singleton`), а `WebCrossOriginTarget` отдаёт его цель; в SM старые CCW переводятся на новую
  идентичность. Сделать: сверить с js/src/proxy/Wrapper.cpp / `RemapAllWrappersForObject` и выровнять
  (jsapi/proxies/VgeJsProxies.cpp:1338 `SwapProxies`, jsapi/classes/VgeJsRealms.cpp:1212
  `RemapRemoteWindowProxies`).

## 7. bfcache в window-proxy.html

- `wpprobe FAIL bfcache-restored false`, `FAIL restored-expando`: восстановление из bfcache не возвращает старый
  внутренний глобал (decision-log.md, раздел про `Context::ReattachGlobal`). Сделать: правка V8 «reattach» для своего
  прокси или вывод bfcache из Magma — решение пользователя.

## 9. Процессы внутри вкладки: песочница, GPU-процесс, изоляция сайтов (после работ по скорости)

- Решение пользователя (2026-11-21): безопасностью ради памяти не жертвуем; делать после того, как разберёмся со
  скоростью. Вкладка остаётся независимым процессом, который хост может убить (модель 2026-11-19, docs/embedding.md),
  но внутри неё возвращается устройство Gecko: процесс страницы с песочницей (e10s), общий GPU-процесс, Fission для
  cross-origin iframe. Сейчас JS страницы выполняется в процессе с полным доступом к GPU и правам пользователя,
  песочницы нет, cross-origin фреймы в одном процессе.
- Попутно: ускоренный 2D canvas работает через GPU-процесс штатно (remote canvas; сейчас 39 из 102 мс разрыва
  Charts-chartjs с Firefox — canvas на CPU); один GPU-процесс снимает цену драйвера на каждую вкладку
  (docs/memory-research.md: пул драйвера 57–135 МБ на процесс). Память решать отпуском закоммиченного и другими
  оптимизациями, а не отказом от процессов.

## 8. Общий V8-скрипт на несколько реалмов: principals кадров и import()

- После правки кэша компиляции изолята (decision-log.md, «Кэш компиляции изолята V8 не совпадал») один V8-скрипт
  может принадлежать нескольким реалмам, в том числе разных origin (один URL, например CDN). SavedFrames берёт
  principals кадра из `ScriptData` текущего реалма, а без совпадения — из текущего реалма
  (jsapi/scripts/VgeJsSavedFrames.cpp, `FieldsOfFrame`): кадр общего скрипта из другого origin получит principals
  вызывающего. Сделать: реалм кадра из самого кадра V8 (контекст функции кадра), а не из текущего.
- `import()` из общего скрипта в одном реалме не различает экземпляры с разными параметрами загрузки (nonce)
  (jsapi/scripts/VgeJsScripts.cpp `ScriptDataForImport`). Стенд: два inline-скрипта с одинаковым текстом и разным
  nonce делают `import()`.
