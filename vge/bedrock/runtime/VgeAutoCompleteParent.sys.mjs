import { AutoCompleteParent as BaseAutoCompleteParent } from "moz-src:///toolkit/actors/AutoCompleteParent.sys.mjs";
import { ensureAutoCompletePopup } from "resource://gre/modules/VgeToolkitChrome.sys.mjs";

export class AutoCompleteParent extends BaseAutoCompleteParent {
  receiveMessage(message) {
    let doc = this.browsingContext.top.topChromeWindow?.document;
    let browser = this.browsingContext.top.embedderElement;
    ensureAutoCompletePopup(doc, browser);
    return super.receiveMessage(message);
  }
}
