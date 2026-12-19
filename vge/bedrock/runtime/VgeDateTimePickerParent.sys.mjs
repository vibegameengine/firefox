import { DateTimePickerParent as BaseDateTimePickerParent } from "moz-src:///toolkit/actors/DateTimePickerParent.sys.mjs";
import { ensureToolkitChromeReady } from "resource://gre/modules/VgeToolkitChrome.sys.mjs";

export class DateTimePickerParent extends BaseDateTimePickerParent {
  receiveMessage(message) {
    if (message.name === "InputPicker:Open") {
      let doc = this.browsingContext.top.topChromeWindow?.document;
      let browser = this.browsingContext.top.embedderElement;
      ensureToolkitChromeReady(doc, browser);
    }
    return super.receiveMessage(message);
  }
}
