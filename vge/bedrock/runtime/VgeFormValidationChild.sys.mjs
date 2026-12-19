export class FormValidationChild extends JSWindowActorChild {
  #element = null;

  handleEvent(event) {
    if (event.type === "MozInvalidForm") {
      this.#onInvalidForm(event);
      return;
    }
    this.#hide();
  }

  #onInvalidForm(event) {
    let form = event.target;
    if (!form?.elements) {
      return;
    }
    let invalid = [...form.elements].find(
      el => typeof el.checkValidity === "function" && !el.checkValidity()
    );
    if (!invalid || !invalid.validationMessage) {
      return;
    }
    event.preventDefault();
    invalid.focus();
    this.#detach();
    this.#element = invalid;
    let win = invalid.documentGlobal;
    invalid.addEventListener("input", this, { mozSystemGroup: true });
    invalid.addEventListener("blur", this, { mozSystemGroup: true });
    win.addEventListener("pagehide", this, { mozSystemGroup: true });
    win.addEventListener("scroll", this, {
      capture: true,
      mozSystemGroup: true,
    });
    let rect = win.windowUtils.getElementBoundingScreenRect(invalid);
    this.sendAsyncMessage("FormValidation:ShowPopup", {
      message: invalid.validationMessage,
      rect,
    });
  }

  #detach() {
    if (!this.#element) {
      return;
    }
    let win = this.#element.documentGlobal;
    this.#element.removeEventListener("input", this, { mozSystemGroup: true });
    this.#element.removeEventListener("blur", this, { mozSystemGroup: true });
    win?.removeEventListener("pagehide", this, { mozSystemGroup: true });
    win?.removeEventListener("scroll", this, {
      capture: true,
      mozSystemGroup: true,
    });
    this.#element = null;
  }

  #hide() {
    this.#detach();
    this.sendAsyncMessage("FormValidation:HidePopup", {});
  }
}
