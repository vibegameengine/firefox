const STYLESHEETS = [
  ["VgeToolkitGlobalCss", "chrome://global/skin/global.css"],
  ["VgeToolkitPopupCss", "chrome://global/skin/popup.css"],
  ["VgeToolkitMenuCss", "chrome://global/skin/menu.css"],
  ["VgeToolkitAutoCompleteContentCss", "chrome://global/content/autocomplete.css"],
  ["VgeToolkitAutoCompleteSkinCss", "chrome://global/skin/autocomplete.css"],
];

const EXTRA_SCRIPTS = [
  "chrome://global/content/elements/text.js",
  "chrome://global/content/elements/toolbarbutton.js",
];

function ensureChromeStyles(doc) {
  if (!doc.head || doc.getElementById(STYLESHEETS[0][0])) {
    return;
  }
  for (let [id, href] of STYLESHEETS) {
    let link = doc.createElementNS("http://www.w3.org/1999/xhtml", "link");
    link.id = id;
    link.rel = "stylesheet";
    link.href = href;
    doc.head.appendChild(link);
  }
}

function ensureBrowserHooks(win, browser) {
  if (!browser) {
    return;
  }
  if (typeof browser.getTabBrowser !== "function") {
    browser.getTabBrowser = () => null;
  }
  if (typeof browser.constrainPopup !== "function") {
    browser.constrainPopup = popup => {
      let rect = browser.getBoundingClientRect();
      popup.setConstraintRect(
        new win.DOMRect(
          rect.left + win.mozInnerScreenX,
          rect.top + win.mozInnerScreenY,
          rect.width,
          rect.height
        )
      );
    };
  }
}

export function ensurePopupSet(doc) {
  return (
    doc.getElementById("mainPopupSet") ||
    doc.querySelector("popupset") ||
    doc.documentElement.appendChild(doc.createXULElement("popupset"))
  );
}

function ensureToolkitL10n(win) {
  try {
    let reg = win.L10nRegistry?.getInstance();
    if (reg && !reg.hasSource("toolkit")) {
      reg.registerSources([
        new win.L10nFileSource(
          "toolkit",
          "app",
          ["en-US"],
          "resource://gre/localization/{locale}/"
        ),
      ]);
    }
  } catch {}
}

export function ensureToolkitChromeReady(doc, browser) {
  let win = doc?.documentGlobal;
  if (!win) {
    return;
  }
  ensureToolkitL10n(win);
  if (!win.MozXULElement) {
    try {
      Services.scriptloader.loadSubScript(
        "chrome://global/content/customElements.js",
        win
      );
    } catch {}
    for (let script of EXTRA_SCRIPTS) {
      try {
        Services.scriptloader.loadSubScript(script, win);
      } catch {}
    }
    if (doc.readyState !== "loading") {
      doc.dispatchEvent(new win.Event("DOMContentLoaded", { bubbles: true }));
    }
  }
  ensureChromeStyles(doc);
  ensureBrowserHooks(win, browser);
}

export function ensureAutoCompletePopup(doc, browser) {
  ensureToolkitChromeReady(doc, browser);
  if (!doc || !browser || browser.autoCompletePopup) {
    return;
  }
  let popup = doc.getElementById("PopupAutoComplete");
  if (!popup) {
    popup = doc.createXULElement("panel", {
      is: "autocomplete-richlistbox-popup",
    });
    popup.id = "PopupAutoComplete";
    popup.setAttribute("type", "autocomplete-richlistbox");
    popup.setAttribute("noautofocus", "true");
    popup.setAttribute("norolluponanchor", "true");
    popup.setAttribute("nomaxresults", "true");
    popup.setAttribute("level", "parent");
    popup.setAttribute("hidden", "true");
    ensurePopupSet(doc).appendChild(popup);
  }
  browser.setAttribute("autocompletepopup", "PopupAutoComplete");
}
