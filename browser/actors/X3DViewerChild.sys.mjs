/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

import { NetUtil } from "resource://gre/modules/NetUtil.sys.mjs";

const VIEWER_ORIGIN = "resource://x3d.viewer";

export class X3DViewerChild extends JSWindowActorChild {
  #requests = new Set();

  didDestroy() {
    for (const request of this.#requests) {
      request.cancel(Cr.NS_BINDING_ABORTED);
    }
    this.#requests.clear();
  }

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
    if (local) {
      const file = source.QueryInterface(Ci.nsIFileURL).file;
      directory = file.parent;
      directory.normalize();
    } else if (!source.schemeIs("http") && !source.schemeIs("https")) {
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
        this.#load(address, principal, directory).then(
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

  async #load(address, principal, directory) {
    const uri = Services.io.newURI(address);
    if (directory && uri.schemeIs("file")) {
      const target = uri.QueryInterface(Ci.nsIFileURL).file;
      target.normalize();
      if (directory.contains(target) && target.isFile()) {
        const file = await this.contentWindow.File.createFromNsIFile(target);
        return { body: file, type: file.type, status: 200 };
      }
    } else if (!directory &&
        (uri.schemeIs("http") || uri.schemeIs("https")) &&
        principal.isSameOrigin(uri)) {
      return this.#loadNetwork(uri, principal);
    }
    throw Components.Exception("Outside the scene origin", Cr.NS_ERROR_DOM_BAD_URI);
  }

  #loadNetwork(uri, principal) {
    const channel = NetUtil.newChannel({
      uri,
      loadingPrincipal: principal,
      securityFlags: Ci.nsILoadInfo.SEC_REQUIRE_SAME_ORIGIN_INHERITS_SEC_CONTEXT |
        Ci.nsILoadInfo.SEC_COOKIES_SAME_ORIGIN,
      contentPolicyType: Ci.nsIContentPolicy.TYPE_OTHER,
    });
    channel.loadFlags |= Ci.nsIRequest.INHIBIT_CACHING | Ci.nsIRequest.LOAD_BYPASS_CACHE;
    let redirectedOutside = false;
    const requests = this.#requests;
    channel.notificationCallbacks = {
      QueryInterface: ChromeUtils.generateQI(["nsIInterfaceRequestor", "nsIChannelEventSink"]),
      getInterface(iid) {
        return this.QueryInterface(iid);
      },
      asyncOnChannelRedirect(previous, next, _flags, callback) {
        const target = next.URI;
        redirectedOutside = !(target.schemeIs("http") || target.schemeIs("https")) ||
          !principal.isSameOrigin(target);
        if (!redirectedOutside) {
          requests.delete(previous);
          requests.add(next);
        }
        callback.onRedirectVerifyCallback(redirectedOutside ? Cr.NS_ERROR_DOM_BAD_URI : Cr.NS_OK);
      },
    };

    const win = this.contentWindow;
    return new Promise((resolve, reject) => {
      const chunks = [];
      channel.asyncOpen({
        QueryInterface: ChromeUtils.generateQI(["nsIStreamListener", "nsIRequestObserver"]),
        onStartRequest() {},
        onDataAvailable(request, stream, _offset, count) {
          try {
            const input = Cc["@mozilla.org/binaryinputstream;1"].createInstance(
              Ci.nsIBinaryInputStream
            );
            input.setInputStream(stream);
            const data = new Uint8Array(count);
            input.readArrayBuffer(count, data.buffer);
            chunks.push(data);
          } catch (error) {
            request.cancel(Cr.NS_ERROR_FAILURE);
            reject(error);
          }
        },
        onStopRequest(request, status) {
          requests.delete(request);
          requests.delete(channel);
          try {
            if (!Components.isSuccessCode(status)) {
              throw Components.Exception("X3D resource request failed",
                redirectedOutside ? Cr.NS_ERROR_DOM_BAD_URI : status);
            }
            const http = request.QueryInterface(Ci.nsIHttpChannel);
            const code = http.responseStatus;
            const type = http.contentType;
            const body = code >= 200 && code < 300 && code !== 204 && code !== 205
              ? new win.Blob(chunks, { type })
              : null;
            resolve({ body, type, status: code });
          } catch (error) {
            reject(error);
          }
        },
      });
      requests.add(channel);
    });
  }
}
