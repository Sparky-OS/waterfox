# Stereo Waterfox

The browser of [Sparky Stereo OS](https://github.com/Sparky-OS/sparky-stereo-os): web pages and videos in stereo 3D on the screen you have.

- **Video:** a 3D video is read by its own marks and shown to both eyes; for a video without marks, you choose the format from the menu.
- **WebXR:** the 3D screen itself is the WebXR device, so immersive and `inline-stereo` sessions open without a headset.
- **WebGL:** three.js, Babylon.js and PlayCanvas pages are drawn once per eye, with no change to the page.

[How it works, for people who make web pages](https://github.com/Sparky-OS/sparky-stereo-os/blob/main/docs/web-3d-in-stereo.md) and [what was measured](https://github.com/Sparky-OS/sparky-stereo-os/blob/main/docs/proofs/waterfox-stereo-m3.md).

The stereo work is in the `stereo3d` branch.
It is based on [Waterfox](https://github.com/BrowserWorks/waterfox) by BrowserWorks, which is based on Mozilla Firefox.
This is an independent build: please report its problems in [our main repository](https://github.com/Sparky-OS/sparky-stereo-os/issues), not to them.

# Waterfox

Waterfox is a customisable browser based on Mozilla Firefox. This repository contains Mozilla platform code, Waterfox product code, branding, features, packaging, and release files.

## Building

Waterfox uses the Mozilla build system. The usual `./mach` entry points apply:

```sh
./mach bootstrap
./mach build
./mach package
./mach test --auto
```

## Contributing

Most Firefox development documentation still applies to this tree. Use the Firefox Source Docs for the shared Mozilla build system, testing tools, and platform code.

## Resources

- [Waterfox website](https://www.waterfox.net/)
- [Firefox Source Docs](https://firefox-source-docs.mozilla.org/)
