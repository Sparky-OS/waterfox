/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

function sceneDecoder(bytes, encoding) {
  if (encoding !== "xml") {
    return new TextDecoder("utf-8", { fatal: true });
  }
  const [a, b, c, d] = bytes;
  const prefix = new TextDecoder().decode(bytes.subarray(0, 512));
  const declared = /^<\?xml\s+[^?]*\bencoding\s*=\s*['"]([^'"]+)['"]/i.exec(prefix)?.[1];
  let charset = declared || "utf-8";
  if ((a === 0xff && b === 0xfe) || (a === 60 && b === 0 && c === 63 && d === 0)) {
    charset = "utf-16le";
  } else if ((a === 0xfe && b === 0xff) || (a === 0 && b === 60 && c === 0 && d === 63)) {
    charset = "utf-16be";
  }
  return new TextDecoder(charset, { fatal: true });
}

export function readScene(source) {
  const parts = [];
  const prefix = new Uint8Array(512);
  let prefixLength = 0;
  let decoder;
  while (source.firstElementChild) {
    const part = source.firstElementChild;
    let bytes = Uint8Array.fromBase64(part.content.textContent);
    part.remove();
    if (!decoder) {
      const used = Math.min(bytes.length, prefix.length - prefixLength);
      prefix.set(bytes.subarray(0, used), prefixLength);
      prefixLength += used;
      if (prefixLength < prefix.length && source.firstElementChild) {
        continue;
      }
      const head = prefix.subarray(0, prefixLength);
      decoder = sceneDecoder(head, source.dataset.encoding);
      parts.push(decoder.decode(head, { stream: true }));
      bytes = bytes.subarray(used);
    }
    parts.push(decoder.decode(bytes, { stream: true }));
  }
  if (decoder) {
    parts.push(decoder.decode());
  }
  return parts.join("");
}

export function hasScripts(text, encoding) {
  // FileLoader supplies inflated bytes for a fetched Inline or ExternProto.
  if (text instanceof ArrayBuffer) {
    const bytes = new Uint8Array(text);
    const decoder = sceneDecoder(bytes, "xml");
    let first;
    for (let start = 0; !first && start < bytes.length; start += 4096) {
      first = decoder.decode(bytes.subarray(start, start + 4096), { stream: true }).trimStart()[0];
    }
    if (!["<", "{", "#"].includes(first)) {
      return false;
    }
    text = sceneDecoder(bytes, "xml").decode(bytes);
  }
  if (typeof text !== "string") {
    return false;
  }
  if (!encoding) {
    const first = text.trimStart()[0];
    encoding = { "<": "xml", "{": "json", "#": "classic" }[first];
  }

  switch (encoding) {
    case "xml": {
      const doc = new DOMParser().parseFromString(text, "application/xml");
      if (doc.documentElement?.localName !== "X3D") {
        throw new SyntaxError("Expected an X3D XML document");
      }
      return doc.getElementsByTagNameNS("*", "Script").length !== 0;
    }
    case "json": {
      const { X3D } = JSON.parse(text);
      if (!X3D || typeof X3D !== "object" || Array.isArray(X3D)) {
        throw new SyntaxError("Expected an X3D JSON object");
      }
      const pending = [X3D];
      while (pending.length) {
        for (const [key, value] of Object.entries(pending.pop())) {
          if (key === "Script") {
            return true;
          }
          if (value && typeof value === "object") {
            pending.push(value);
          }
        }
      }
      return false;
    }
    case "classic": {
      if (!/^#(?:X3D V\d+\.\d+|VRML V2\.0) utf8(?:\s|$)/.test(text)) {
        throw new SyntaxError("Expected an X3D ClassicVRML document");
      }
      let previous = "";
      // ClassicVRML also allows #/* … */# block comments. Keep whole names
      // together so a name ending in "Script" does not look like that node.
      const tokens = /#\/\*[\s\S]*?\*\/#|#[^\r\n]*|"(?:\\[\s\S]|[^"\\])*"|[^\s"#',.\[\]\\{}]+|[{}.[\]\\'"]/g;
      for (const [token] of text.matchAll(tokens)) {
        if (token === "{" && previous === "Script") {
          return true;
        }
        if (!token.startsWith("#")) {
          previous = token;
        }
      }
      return false;
    }
    default:
      return false;
  }
}
