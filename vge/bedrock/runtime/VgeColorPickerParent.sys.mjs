import { ColorPickerParent as BaseColorPickerParent } from "moz-src:///toolkit/actors/ColorPickerParent.sys.mjs";
import { ensureToolkitChromeReady } from "resource://gre/modules/VgeToolkitChrome.sys.mjs";

export class ColorPickerParent extends BaseColorPickerParent {
  receiveMessage(message) {
    if (message.name === "InputPicker:Open") {
      let doc = this.browsingContext.top.topChromeWindow?.document;
      let browser = this.browsingContext.top.embedderElement;
      ensureToolkitChromeReady(doc, browser);
    }
    return super.receiveMessage(message);
  }
}
