/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

export class X3DViewerParent extends JSWindowActorParent {
  receiveMessage({ name, data }) {
    const manager = this.manager;
    const context = this.browsingContext;
    const source = manager.documentURI;
    const viewer = manager.documentPrincipal;
    if (name !== "X3DViewer:FollowFile" ||
        context.parent ||
        context.currentWindowGlobal !== manager ||
        viewer.originNoSuffix !== "resource://x3d.viewer" ||
        !source.schemeIs("file")) {
      return false;
    }

    const uri = Services.io.newURI(data.address);
    if (!uri.schemeIs("file")) {
      return false;
    }
    const principal = Services.scriptSecurityManager.createContentPrincipal(
      source, viewer.originAttributes
    );
    Services.scriptSecurityManager.checkLoadURIWithPrincipal(
      principal, uri, Ci.nsIScriptSecurityManager.STANDARD
    );
    const browser = context.embedderElement;
    const openLinkIn = browser?.documentGlobal.openLinkIn;
    if (!openLinkIn) {
      return false;
    }
    openLinkIn(uri.spec, data.newTab ? "tab" : "current", {
      triggeringPrincipal: principal,
      userContextId: viewer.originAttributes.userContextId,
      openerBrowser: browser,
      hasValidUserGestureActivation: true,
      allowInheritPrincipal: false,
    });
    return true;
  }
}
