import { AutoCompleteChild as BaseAutoCompleteChild } from "moz-src:///toolkit/actors/AutoCompleteChild.sys.mjs";

const lazy = {};
ChromeUtils.defineESModuleGetters(lazy, {
  ContentDOMReference: "resource://gre/modules/ContentDOMReference.sys.mjs",
});

function safeOrigin(uri) {
  try {
    let parsed = new URL(uri);
    if (parsed.origin && parsed.origin !== "null") {
      return parsed.origin;
    }
  } catch {}
  return "";
}

export class AutoCompleteChild extends BaseAutoCompleteChild {
  providersByInput(input) {
    let providers = super.providersByInput(input);
    for (let provider of providers) {
      if (provider?.actorName === "FormHistory" && !provider._vgeWrapped) {
        provider._vgeWrapped = true;
        provider.getAutoCompleteSearchOption = el => ({
          inputName: el.name || el.id,
          inputType: el.type,
          scenarioName: "",
        });
      }
    }
    return providers;
  }

  openAutocompletePopup(input, element) {
    if (this._popupOpen || !input || !element?.isConnected) {
      return;
    }
    let window = element.documentGlobal;
    let rect = window.windowUtils.getElementBoundingScreenRect(element);
    let dir = window.getComputedStyle(element).direction;
    let isDarkBackground = ChromeUtils.isDarkBackground(element);
    let results = this.getResultsFromController(input);
    let formOrigin = safeOrigin(element.ownerDocument.documentURI);
    let inputElementIdentifier = lazy.ContentDOMReference.get(element);
    let selectedIndex = Services.focus.focusedElement == element ? -1 : 0;

    this.sendAsyncMessage("AutoComplete:MaybeOpenPopup", {
      results,
      rect,
      dir,
      isDarkBackground,
      inputElementIdentifier,
      formOrigin,
      selectedIndex,
    });

    this._input = input;
  }
}
