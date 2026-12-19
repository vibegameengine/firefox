import { SelectParent as BaseSelectParent } from "moz-src:///toolkit/actors/SelectParent.sys.mjs";
import { ensureToolkitChromeReady } from "resource://gre/modules/VgeToolkitChrome.sys.mjs";

export class SelectParent extends BaseSelectParent {
  receiveMessage(message) {
    if (message.name === "Forms:ShowDropDown") {
      ensureToolkitChromeReady(this._document, this.relevantBrowser);
    }
    return super.receiveMessage(message);
  }
}
