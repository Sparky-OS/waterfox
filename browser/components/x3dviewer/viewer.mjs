/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

import { hasScripts, readScene } from "./scenePolicy.mjs";
import { useViewerResources } from "./viewerResources.mjs";

const show = id => { document.getElementById(id).hidden = false; };
const viewer = document.getElementById("viewer");
const source = document.getElementById("source");
const labels = document.getElementById("control-labels");
const [startXr, stopXr, activateSound] = [...labels.content.children].map(node => node.textContent);
labels.remove();
let text;
try {
  if (document.getElementById("source-failed")) {
    show("read-error");
  } else {
    text = readScene(source);
    if (hasScripts(text, source.dataset.encoding)) {
      show("scripts");
    }
  }
} catch (error) {
  show(error instanceof RangeError ? "memory-error" : "invalid");
  console.error("X3D scene could not be read", error);
  text = undefined;
} finally {
  source.remove();
}

if (text !== undefined) {
  await render(text);
}

async function render(text) {
  // X_ITE stores its own display preferences here. Their lifetime is this tab.
  const settings = Object.create(null);
  settings.removeItem = key => { delete settings[key]; };
  Object.defineProperty(window, "localStorage", { value: settings });
  document.addEventListener("securitypolicyviolation", event => {
    show(event.blockedURI === "eval" ? "scripts" : "resources");
  });
  const canvas = document.createElement("x3d-canvas");
  canvas.setAttribute("splashScreen", "false");
  canvas.setAttribute("contextMenu", "false");
  // X_ITE prevents the default context menu even with its own menu off.
  // Keep that listener from cancelling the browser's 3D Canvas menu.
  viewer.addEventListener("contextmenu", event => event.stopPropagation(), { capture: true });
  canvas.setAttribute("notifications", "false");
  viewer.append(canvas);

  let browser;
  try {
    const { default: engine } = await import("./engine/x_ite.min.mjs");
    document.dispatchEvent(new Event("MozX3DViewerInitialize", { bubbles: true }));
    const loadResource = window.loadX3DViewerResource;
    const followFile = window.followX3DViewerFile;
    delete window.loadX3DViewerResource;
    delete window.followX3DViewerFile;
    if (!loadResource) {
      throw new Error("Viewer resource loader unavailable");
    }
    useViewerResources(engine, loadResource, followFile, show);
    await customElements.whenDefined("x3d-canvas");
    browser = canvas.browser;
    browser.setBaseURL(location.href);
    localizeControls(canvas.shadowRoot, browser);
  } catch (error) {
    show("engine-error");
    console.error("X3D renderer could not start", error);
    return;
  }
  try {
    const world = await browser.createX3DFromString(text);
    await browser.replaceWorld(world);
    if (location.hash) {
      browser.changeViewpoint(decodeURIComponent(location.hash.slice(1)));
    }
    document.addEventListener("MozX3DViewerCameraChanged", () => {
      // The first present can replace the canvas renderer. Draw again after
      // that transition even for a scene with no animation or input.
      for (const delay of [0, 250, 500, 750, 1000]) {
        setTimeout(() => browser.addBrowserEvent(), delay);
      }
    });
  } catch (error) {
    show(error instanceof RangeError ? "memory-error" : "invalid");
    console.error("X3D scene could not be rendered", error);
  }
}

function localizeControls(shadow, browser) {
  const update = () => {
    const controls = [
      ["xr-button", browser.getSession() === window ? startXr : stopXr],
      ["no-sound-button", activateSound],
    ];
    for (const [part, label] of controls) {
      const button = shadow.querySelector(`[part~="${part}"]`);
      if (button && button.title !== label) {
        button.title = label;
      }
    }
  };
  const observer = new MutationObserver(update);
  observer.observe(shadow, { subtree: true, childList: true, attributeFilter: ["title"] });
  update();
}
