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
const MAX_SCENE_BYTES = 32 * 1024 * 1024;
const CSP = `default-src 'none'; script-src ${VIEWER} 'wasm-unsafe-eval'; style-src ${VIEWER} 'unsafe-inline'; img-src ${VIEWER} data: blob:; font-src ${VIEWER}; connect-src ${VIEWER}; media-src data: blob:; base-uri 'none'; form-action 'none'`;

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
  #chunks = [];
  #length = 0;
  #tooLarge = false;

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
  }

  onDataAvailable(_request, inputStream, _offset, count) {
    const input = Cc["@mozilla.org/binaryinputstream;1"].createInstance(
      Ci.nsIBinaryInputStream
    );
    input.setInputStream(inputStream);
    if (this.#tooLarge || this.#length + count > MAX_SCENE_BYTES) {
      this.#tooLarge = true;
      this.#chunks = [];
      while (count) {
        const size = Math.min(count, 65536);
        input.readByteArray(size);
        count -= size;
      }
      return;
    }
    const chunk = new Uint8Array(count);
    input.readArrayBuffer(count, chunk.buffer);
    this.#chunks.push(chunk);
    this.#length += count;
  }

  onStopRequest(request, status) {
    try {
      const localization = new Localization(["browser/browserContext.ftl"], true);
      const [title, invalid, readError, tooLarge, scripts, resources, links,
        engineError, startXr, stopXr, activateSound] =
        localization.formatValuesSync([
          "x3d-viewer-title",
          "x3d-viewer-invalid",
          "x3d-viewer-read-error",
          "x3d-viewer-too-large",
          "x3d-viewer-scripts-blocked",
          "x3d-viewer-resources-blocked",
          "x3d-viewer-links-blocked",
          "x3d-viewer-engine-error",
          "x3d-viewer-start-xr",
          "stereo-xr-exit",
          "x3d-viewer-activate-sound",
        ]).map(escapeText);
      const error = this.#tooLarge
        ? tooLarge
        : Components.isSuccessCode(status)
          ? ""
          : readError;
      let data = "";
      if (!error) {
        const scene = new Uint8Array(this.#length);
        let offset = 0;
        for (const chunk of this.#chunks) {
          scene.set(chunk, offset);
          offset += chunk.length;
        }
        data = scene.toBase64();
      }
      const page = `<!doctype html>
<html lang="${Services.locale.appLocaleAsBCP47}">
<meta charset="utf-8">
<meta http-equiv="Content-Security-Policy" content="${CSP}">
<link rel="icon" href="${VIEWER}engine/assets/images/logo.svg" type="image/svg+xml">
<link rel="stylesheet" href="${VIEWER}viewer.css">
<title>${title}</title>
<main id="viewer"></main>
<aside id="messages" aria-live="polite">
  <p id="invalid" hidden>${invalid}</p>
  <p id="engine-error" hidden>${engineError}</p>
  <p id="scripts" hidden>${scripts}</p>
  <p id="resources" hidden>${resources}</p>
  <p id="links" hidden>${links}</p>
  ${error ? `<p>${error}</p>` : ""}
</aside>
${error ? "" : `<template id="control-labels"><span>${startXr}</span><span>${stopXr}</span><span>${activateSound}</span></template>
<script id="source" type="application/octet-stream" data-encoding="${this.#encoding}">${data}</script>
<script type="module" src="${VIEWER}viewer.mjs"></script>`}`;
      const bytes = new TextEncoder().encode(page);
      const stream = Cc["@mozilla.org/io/arraybuffer-input-stream;1"].createInstance(
        Ci.nsIArrayBufferInputStream
      );
      stream.setData(bytes.buffer, 0, bytes.length);
      this.#listener.onDataAvailable(request, stream, 0, bytes.length);
      status = Cr.NS_OK;
    } catch (error) {
      console.error(error);
      status = Cr.NS_ERROR_FAILURE;
    } finally {
      this.#chunks = [];
      this.#listener.onStopRequest(request, status);
      this.#listener = null;
    }
  }
}
