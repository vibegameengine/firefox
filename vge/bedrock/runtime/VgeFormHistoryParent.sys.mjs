import { FormHistoryParent as BaseFormHistoryParent } from "resource://gre/actors/FormHistoryParent.sys.mjs";

const lazy = {};
ChromeUtils.defineESModuleGetters(lazy, {
  FormHistory: "resource://gre/modules/FormHistory.sys.mjs",
});

export class FormHistoryParent extends BaseFormHistoryParent {
  get formOrigin() {
    return this.manager?.documentPrincipal?.originNoSuffix || "";
  }

  async searchAutoCompleteEntries(searchString, data) {
    let fieldname = data?.inputName || "";
    if (!fieldname) {
      return { formHistoryEntries: [], externalEntries: [] };
    }
    try {
      if (!lazy.FormHistory.isAllowedFieldname(fieldname)) {
        return { formHistoryEntries: [], externalEntries: [] };
      }
      let query = (searchString || "").trim().toLowerCase();
      let formHistoryEntries = await lazy.FormHistory.getAutoCompleteResults(
        query,
        { fieldname }
      );
      return { formHistoryEntries, externalEntries: [] };
    } catch {
      return { formHistoryEntries: [], externalEntries: [] };
    }
  }
}
