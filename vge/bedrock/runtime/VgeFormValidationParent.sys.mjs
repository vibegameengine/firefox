import {
  ensurePopupSet,
  ensureToolkitChromeReady,
} from "resource://gre/modules/VgeToolkitChrome.sys.mjs";

export class FormValidationParent extends JSWindowActorParent {
  receiveMessage(message) {
    let doc = this.browsingContext.top.topChromeWindow?.document;
    let browser = this.browsingContext.top.embedderElement;
    if (!doc) {
      return;
    }
    if (message.name === "FormValidation:HidePopup") {
      doc.getElementById("VgeFormValidationPanel")?.hidePopup();
      return;
    }
    if (message.name !== "FormValidation:ShowPopup") {
      return;
    }
    if (!this.browsingContext.canOpenModalPicker) {
      return;
    }
    ensureToolkitChromeReady(doc, browser);
    let panel = doc.getElementById("VgeFormValidationPanel");
    if (!panel) {
      panel = doc.createXULElement("panel");
      panel.id = "VgeFormValidationPanel";
      panel.setAttribute("type", "arrow");
      panel.setAttribute("noautofocus", "true");
      panel.setAttribute("level", "parent");
      panel.style.padding = "8px 12px";
      panel.style.maxWidth = "320px";
      panel.style.fontSize = "13px";
      ensurePopupSet(doc).appendChild(panel);
    }
    panel.textContent = message.data.message;
    let r = message.data.rect;
    panel.openPopupAtScreenRect(
      "after_start",
      r.left,
      r.top,
      r.width,
      r.height,
      false,
      false
    );
  }
}
