/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

const VIEWER_ORIGIN = "resource://x3d.viewer";

export class X3DViewerChild extends JSWindowActorChild {
  handleEvent() {
    const win = this.contentWindow;
    const doc = this.document;
    if (this.browsingContext.parent ||
        doc.nodePrincipal.originNoSuffix !== VIEWER_ORIGIN) {
      return;
    }

    const source = doc.documentURIObject;
    const principal = Services.scriptSecurityManager.createContentPrincipal(
      source, doc.nodePrincipal.originAttributes
    );
    const local = source.schemeIs("file");
    let directory;
    let network;
    if (local) {
      const file = source.QueryInterface(Ci.nsIFileURL).file;
      directory = file.parent;
      directory.normalize();
    } else if (source.schemeIs("http") || source.schemeIs("https")) {
      network = Cu.Sandbox(principal, { wantGlobalProperties: ["fetch"] });
    } else {
      return;
    }

    if (local) {
      Cu.exportFunction(
        (address, newTab) => new win.Promise(resolve => {
          if (!win.navigator.userActivation.isActive) {
            resolve(false);
            return;
          }
          this.sendQuery("X3DViewer:FollowFile", { address, newTab }).then(
            resolve, () => resolve(false)
          );
        }),
        win,
        { defineAs: "followX3DViewerFile" }
      );
    }

    Cu.exportFunction(
      address => new win.Promise((resolve, reject) => {
        this.#load(address, principal, directory, network).then(
          ({ body, type, status }) => {
            resolve(new win.Response(body, {
              status,
              headers: type ? { "Content-Type": type } : {},
            }));
          },
          error => {
            reject(new win.DOMException(
              error.result === Cr.NS_ERROR_DOM_BAD_URI ? "Outside the scene origin" : "Resource could not be read",
              error.result === Cr.NS_ERROR_DOM_BAD_URI ? "SecurityError" : "NetworkError"
            ));
          }
        ).catch(() => reject(new win.DOMException("Resource could not be read", "NetworkError")));
      }),
      win,
      { defineAs: "loadX3DViewerResource" }
    );
  }

  async #load(address, principal, directory, network) {
    const uri = Services.io.newURI(address);
    if (directory && uri.schemeIs("file")) {
      const target = uri.QueryInterface(Ci.nsIFileURL).file;
      target.normalize();
      if (directory.contains(target) && target.isFile()) {
        const file = await this.contentWindow.File.createFromNsIFile(target);
        return { body: file, type: file.type, status: 200 };
      }
    } else if (network &&
        (uri.schemeIs("http") || uri.schemeIs("https")) &&
        principal.isSameOrigin(uri)) {
      const response = await network.fetch(uri.spec, {
        credentials: "same-origin",
        mode: "same-origin",
        cache: "no-store",
      });
      return {
        body: response.ok && response.status !== 204 && response.status !== 205
          ? await response.blob()
          : null,
        type: response.headers.get("Content-Type"),
        status: response.status,
      };
    }
    throw Components.Exception("Outside the scene origin", Cr.NS_ERROR_DOM_BAD_URI);
  }
}
