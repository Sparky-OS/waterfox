/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

const VIEWER = "resource://x3d.viewer/";
const MIME_ENCODINGS = new Map([
  ["model/x3d+xml", "xml"],
  ["model/x3d-vrml", "classic"],
  ["model/x3d+vrml", "classic"],
  ["model/x3d+json", "json"],
]);
const CSP = `default-src 'none'; script-src ${VIEWER} 'wasm-unsafe-eval'; style-src ${VIEWER} 'unsafe-inline'; img-src ${VIEWER} data: blob:; font-src ${VIEWER}; connect-src ${VIEWER} data: blob:; media-src data: blob:; base-uri 'none'; form-action 'none'`;

function escapeText(value) {
  return value.replace(/[&<>]/g, ch => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;" })[ch]);
}

export class X3DStreamConverter {
  QueryInterface = ChromeUtils.generateQI([
    "nsIStreamConverter",
    "nsIStreamListener",
    "nsIRequestObserver",
  ]);

  #listener;
  #encoding;
  #offset = 0;

  getConvertedType(type, channel) {
    const uri = channel?.URI;
    const load = channel?.loadInfo;
    if (
      !MIME_ENCODINGS.has(type) ||
      !uri ||
      !(uri.schemeIs("file") || uri.schemeIs("http") || uri.schemeIs("https")) ||
      load?.externalContentPolicyType !== Ci.nsIContentPolicy.TYPE_DOCUMENT ||
      load.targetBrowsingContext?.parent
    ) {
      throw Components.Exception("Not an X3D document navigation", Cr.NS_ERROR_FAILURE);
    }
    // DocumentLoadListener probes the conversion before the parent channel
    // tees the body into the HTTP cache. Keep only the navigation in history.
    if (Services.appinfo.processType === Ci.nsIXULRuntime.PROCESS_TYPE_DEFAULT &&
        channel instanceof Ci.nsICachingChannel) {
      let entry;
      try {
        entry = channel.cacheToken;
      } catch (error) {
        if (error.result !== Cr.NS_ERROR_NOT_AVAILABLE) {
          throw error;
        }
      }
      entry?.QueryInterface(Ci.nsICacheEntry).asyncDoom(null);
    }
    return "text/html";
  }

  convert() {
    throw Components.Exception("X3D requires a document channel", Cr.NS_ERROR_NOT_IMPLEMENTED);
  }

  asyncConvertData(type, _toType, listener, channel) {
    if (channel instanceof Ci.nsIChannel) {
      channel.QueryInterface(Ci.nsIChannel);
    }
    this.getConvertedType(type, channel);
    this.#encoding = MIME_ENCODINGS.get(type);
    this.#listener = listener;
  }

  onStartRequest(request) {
    const channel = request.QueryInterface(Ci.nsIChannel);
    channel.contentType = "text/html";
    channel.contentCharset = "UTF-8";
    channel.owner = Services.scriptSecurityManager.createContentPrincipal(
      Services.io.newURI(VIEWER),
      channel.loadInfo.originAttributes
    );
    if (channel instanceof Ci.nsIHttpChannel) {
      // The source response is data. The viewer has its own document policy.
      for (const header of [
        "Content-Security-Policy",
        "Content-Security-Policy-Report-Only",
        "Link",
        "Refresh",
      ]) {
        channel.setResponseHeader(header, "", false);
      }
    }
    this.#listener.onStartRequest(request);
    this.#write(request, this.#header());
  }

  #write(request, text) {
    const bytes = new TextEncoder().encode(text);
    const stream = Cc["@mozilla.org/io/arraybuffer-input-stream;1"].createInstance(
      Ci.nsIArrayBufferInputStream
    );
    stream.setData(bytes.buffer, 0, bytes.length);
    this.#listener.onDataAvailable(request, stream, this.#offset, bytes.length);
    this.#offset += bytes.length;
  }

  onDataAvailable(request, inputStream, _offset, count) {
    const input = Cc["@mozilla.org/binaryinputstream;1"].createInstance(
      Ci.nsIBinaryInputStream
    );
    input.setInputStream(inputStream);
    while (count > 0) {
      const size = Math.min(count, 65536);
      const chunk = new Uint8Array(size);
      input.readArrayBuffer(size, chunk.buffer);
      this.#write(request, `<template>${chunk.toBase64()}</template>`);
      count -= size;
    }
  }

  onStopRequest(request, status) {
    try {
      const marker = Components.isSuccessCode(status)
        ? ""
        : '<template id="source-failed"></template>';
      this.#write(request, `</div>${marker}<script type="module" src="${VIEWER}viewer.mjs"></script>`);
      status = Cr.NS_OK;
    } catch (error) {
      console.error(error);
      status = Cr.NS_ERROR_FAILURE;
    } finally {
      this.#listener.onStopRequest(request, status);
      this.#listener = null;
    }
  }

  #header() {
    const localization = new Localization(["browser/browserContext.ftl"], true);
    const [title, invalid, readError, memoryError, scripts, resources, resourceError, links,
      engineError, startXr, stopXr, activateSound] =
      localization.formatValuesSync([
        "x3d-viewer-title",
        "x3d-viewer-invalid",
        "x3d-viewer-read-error",
        "x3d-viewer-memory-error",
        "x3d-viewer-scripts-blocked",
        "x3d-viewer-resources-blocked",
        "x3d-viewer-resource-error",
        "x3d-viewer-links-blocked",
        "x3d-viewer-engine-error",
        "x3d-viewer-start-xr",
        "stereo-xr-exit",
        "x3d-viewer-activate-sound",
      ]).map(escapeText);
    return `<!doctype html>
<html lang="${Services.locale.appLocaleAsBCP47}">
<meta charset="utf-8">
<meta http-equiv="Content-Security-Policy" content="${CSP}">
<link rel="icon" href="${VIEWER}engine/assets/images/logo.svg" type="image/svg+xml">
<link rel="stylesheet" href="${VIEWER}viewer.css">
<title>${title}</title>
<main id="viewer"></main>
<aside id="messages" aria-live="polite">
  <p id="invalid" hidden>${invalid}</p>
  <p id="read-error" hidden>${readError}</p>
  <p id="memory-error" hidden>${memoryError}</p>
  <p id="engine-error" hidden>${engineError}</p>
  <p id="scripts" hidden>${scripts}</p>
  <p id="resources" hidden>${resources}</p>
  <p id="resource-error" hidden>${resourceError}</p>
  <p id="links" hidden>${links}</p>
</aside>
<template id="control-labels"><span>${startXr}</span><span>${stopXr}</span><span>${activateSound}</span></template>
<div id="source" hidden data-encoding="${this.#encoding}">`;
  }
}
