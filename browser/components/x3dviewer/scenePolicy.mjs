/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

const RESOURCE_NODES = new Set([
  "AudioClip", "ExternProtoDeclare", "EXTERNPROTO", "ImageTexture",
  "ImageCubeMapTexture", "ImageTexture3D", "Inline", "MovieTexture",
  "PackagedShader", "ShaderPart", "ShaderProgram", "URLSoundSource",
]);

function sceneText(bytes, encoding) {
  if (encoding !== "xml") {
    return new TextDecoder("utf-8", { fatal: true }).decode(bytes);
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
  return new TextDecoder(charset, { fatal: true }).decode(bytes);
}

export function inspectScene(bytes, encoding) {
  const text = sceneText(bytes, encoding);
  const warnings = { scripts: false, resources: false, links: false };
  const observe = type => {
    warnings.scripts ||= type === "Script";
    warnings.resources ||= RESOURCE_NODES.has(type);
    warnings.links ||= type === "Anchor";
  };
  switch (encoding) {
    case "xml": {
      const doc = new DOMParser().parseFromString(text, "application/xml");
      if (doc.documentElement?.localName !== "X3D") {
        throw new SyntaxError("Expected an X3D XML document");
      }
      for (const node of doc.getElementsByTagName("*")) {
        observe(node.localName);
      }
      break;
    }
    case "json": {
      const { X3D } = JSON.parse(text);
      if (!X3D || typeof X3D !== "object" || Array.isArray(X3D)) {
        throw new SyntaxError("Expected an X3D JSON object");
      }
      const pending = [X3D];
      while (pending.length) {
        for (const [key, value] of Object.entries(pending.pop())) {
          observe(key);
          if (value && typeof value === "object") {
            pending.push(value);
          }
        }
      }
      break;
    }
    case "classic": {
      if (!/^#X3D V\d+\.\d+ utf8(?:\s|$)/.test(text)) {
        throw new SyntaxError("Expected an X3D ClassicVRML document");
      }
      // Strings and comments can contain node names without declaring one.
      for (const token of text.matchAll(/"(?:\\[\s\S]|[^"\\])*"|#[^\r\n]*|[A-Za-z][\w-]*/g)) {
        observe(token[0]);
      }
      break;
    }
    default:
      throw new SyntaxError("Unknown X3D encoding");
  }
  return { text, warnings };
}
