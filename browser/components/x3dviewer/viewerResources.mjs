/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

import { hasScripts } from "./scenePolicy.mjs";

export function useViewerResources(engine, loadResource, followFile, show) {
  const fetchOriginal = window.fetch.bind(window);
  window.fetch = async (request, options) => {
    const url = new URL(request instanceof Request ? request.url : request, location.href);
    if (url.href.startsWith("resource://x3d.viewer/") ||
        url.protocol === "data:" || url.protocol === "blob:") {
      return fetchOriginal(request, options);
    }
    try {
      const response = await loadResource(url.href);
      if (!response.ok) {
        show("resource-error");
      }
      return response;
    } catch (error) {
      show(error.name === "SecurityError" ? "resources" : "resource-error");
      throw error;
    }
  };

  // X_ITE exposes these constructors through the release's namespace. Keep
  // the adapters inside this isolated document and leave the engine files intact.
  const loader = engine.require("FileLoader").prototype;
  const loadDocument = loader.loadDocument;
  loader.loadDocument = function (urls, callback) {
    if (this.node.getTypeName?.() === "Script") {
      show("scripts");
      callback(null);
      return;
    }
    return loadDocument.call(this, urls, callback);
  };

  const createScene = loader.createX3DFromString;
  loader.createX3DFromString = function (url, text, resolve, reject) {
    if (this.sceneCallback) {
      let scripting;
      try {
        scripting = hasScripts(text);
      } catch {
        // X_ITE also reads non-X3D assets here. Its importer chooses the format.
        scripting = false;
      }
      if (scripting) {
        show("scripts");
        reject(new DOMException("Scripts in an included scene", "SecurityError"));
        return;
      }
    }
    return createScene.call(this, url, text, resolve, reject);
  };

  const movie = engine.require("MovieTexture").prototype;
  const loadVideo = movie.loadVideo;
  movie.loadVideo = async function (url) {
    if (url.protocol === "blob:" || url.protocol === "data:") {
      return loadVideo.call(this, url);
    }
    const response = await window.fetch(url);
    if (!response.ok) {
      throw new Error("Movie could not be read");
    }
    const objectURL = URL.createObjectURL(await response.blob());
    try {
      const video = await loadVideo.call(this, objectURL);
      video.addEventListener("emptied", () => URL.revokeObjectURL(objectURL), { once: true });
      return video;
    } catch (error) {
      URL.revokeObjectURL(objectURL);
      throw error;
    }
  };

  engine.require("Anchor").prototype.requestImmediateLoad = async function () {
    if (!navigator.userActivation.isActive) {
      return;
    }
    const base = new URL(this.getExecutionContext().getBaseURL());
    for (const value of this._url) {
      if (!value) {
        continue;
      }
      const target = URL.parse(value, base);
      if (!target || !["http:", "https:", "file:"].includes(target.protocol)) {
        show("links");
        continue;
      }
      if (value.startsWith("#")) {
        try {
          const name = decodeURIComponent(target.hash.slice(1));
          const viewpoint = this.getExecutionContext().getNamedNode(name).getValue();
          if (viewpoint.getType().includes(engine.X3DConstants.X3DViewpointNode)) {
            viewpoint._set_bind = true;
            return;
          }
        } catch {
          // The Anchor spec defines a missing viewpoint as leaving the view alone.
        }
        continue;
      }
      const targetName = [...this._parameter].find(item => item.startsWith("target="))?.slice(7) || "_self";
      if (target.protocol === "file:") {
        const newTab = !["_self", "_parent", "_top"].includes(targetName.toLowerCase());
        if (followFile && await followFile(target.href, newTab)) {
          return;
        }
        show("links");
        continue;
      }
      const anchor = document.createElement("a");
      anchor.href = target.href;
      anchor.target = targetName;
      anchor.rel = "noopener";
      document.body.append(anchor);
      anchor.click();
      anchor.remove();
      return;
    }
  };
}
