/* -*- Mode: C++; tab-width: 20; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef WEBGL_STEREO_CAMERA_H_
#define WEBGL_STEREO_CAMERA_H_

#include <array>
#include <cmath>
#include <cstdint>
#include <string_view>

#include "mozilla/Maybe.h"

namespace mozilla::webgl {

// The camera hack (Sparky Stereo OS): a page that draws a 3D scene with
// WebGL and no WebXR hands its camera to the GPU as a mat4 uniform, the
// projection or the view-projection product. The browser recognises that
// camera and draws the page's view of the scene once per eye with two
// cameras: parallel axes, frustums shifted (off-axis) so that they share one
// window at the zero-parallax distance C, never toed in. In clip space that
// is x' = x + s * (w - C) for each eye, with s = -/+ half the separation, a
// fraction of the view's width (a point at infinity moves by s, a point at
// distance C stays). Everything else (the other uniforms, the shaders, the
// passes into the page's own framebuffers) stays as the page made it.

struct StereoCamera {
  // The page's own value, column-major.
  std::array<float, 16> mono = {};
  // The zero-parallax distance, in the camera's units of depth.
  float convergence = 0.0f;
  // The distance along the view's axis of what a depth buffer value z (0 to
  // 1) holds: (mDepthNumerator) / (2 z - 1 - mDepthA).
  float depthNumerator = 0.0f;
  float depthA = 0.0f;
  // An orthographic projection (CAD viewers open in one): its two views are
  // the same parallel cameras in their orthographic form, a shear about the
  // screen plane (StereoCameraRows).
  bool orthographic = false;
};

// The two cameras fitted to the person's limits (the scene fit of an immersive
// session on the flat display, XRSession::FlatFit, and of the camera route):
// u is a coordinate in which a point's parallax is linear, larger nearer:
// 1 / distance for the immersive session, minus the depth buffer value for
// the camera route (WebGLContext::FitStereoToDepth). With the nearest point at
// aNear, the farthest at aFar and the limits as shares of the view's width
// (aSunk behind the screen, aPopped in front of it), the parallax of a point,
// right eye minus left, is aScale * eyes * (plane - u): the nearest point
// lands at -aPopped and the farthest at +aSunk. A scene whose points all lie
// at one depth has none to show: eyes 0, at the screen.
struct StereoFit {
  double eyes = 0.0;
  double plane = 0.0;
};

inline StereoFit FitStereoToLimits(const double aNear, const double aFar,
                                   const double aSunk, const double aPopped,
                                   const double aScale = 1.0) {
  StereoFit fit;
  fit.plane = aNear;
  const double span = aNear - aFar;
  if (!(span > 0.0) || !(aSunk + aPopped > 0.0) || !(aScale > 0.0)) {
    return fit;
  }
  fit.eyes = (aSunk + aPopped) / (aScale * span);
  fit.plane = aFar + aSunk / (aScale * fit.eyes);
  return fit;
}

// A matrix that only an orthographic projection is: x, y and z scaled and
// moved, nothing turned, the last row (0, 0, 0, 1), depth growing away from
// the viewer as WebGL's right-handed cameras have it (m10 < 0). A model or
// view matrix can have that shape (an object neither turned nor scaled), so
// it is taken for a camera only by its uniform's name: a projection.
inline bool StereoProjectionName(std::string_view aName) {
  for (const char* name : {"proj", "Proj", "PROJ", "PMatrix", "pMatrix"}) {
    if (aName.find(name) != std::string_view::npos) {
      return true;
    }
  }
  return false;
}

inline bool StereoOrthographic(const float* aM) {
  for (const int i : {1, 2, 3, 4, 6, 7, 8, 9, 11}) {
    if (std::fabs(aM[i]) > 1e-6f * (std::fabs(aM[0]) + std::fabs(aM[5]))) {
      return false;
    }
  }
  return aM[15] == 1.0f && aM[0] > 0.0f && aM[5] != 0.0f && aM[10] < 0.0f;
}

inline bool StereoCameraFinite(const float* aM) {
  for (int i = 0; i < 16; i++) {
    if (!std::isfinite(aM[i])) {
      return false;
    }
  }
  return true;
}

// A matrix shaped as a camera's projection, perspective or orthographic,
// whether or not it is taken for one (the 3D Canvas menu says when it is not).
inline bool StereoProjectionShaped(const float* aM) {
  return StereoCameraFinite(aM) &&
         ((aM[3] == 0.0f && aM[7] == 0.0f &&
           std::fabs(std::fabs(aM[11]) - 1.0f) < 1e-4f && aM[15] == 0.0f) ||
          StereoOrthographic(aM));
}

// The camera in a column-major mat4, if it is one: a perspective projection
// (the last row is (0, 0, -1, 0) for WebGL's right-handed convention, or
// (0, 0, 1, 0) for a left-handed one), a view-projection product (the last
// row is plus or minus the view's third row, a unit vector), or an
// orthographic projection whose uniform is named as one (StereoOrthographic).
// The zero-parallax distance of a perspective camera is aNearFactor times its
// near distance until the scene's depth is read; an orthographic camera has
// none until then (its two views stay together). Lights' matrices (shadow
// lookups) are left alone by name.
inline Maybe<StereoCamera> ClassifyStereoCamera(const float* aM,
                                                std::string_view aName,
                                                float aNearFactor) {
  if (!StereoCameraFinite(aM)) {
    return Nothing();
  }
  for (const char* skip : {"light", "Light", "shadow", "Shadow"}) {
    if (aName.find(skip) != std::string_view::npos) {
      return Nothing();
    }
  }
  if (StereoOrthographic(aM)) {
    if (!StereoProjectionName(aName)) {
      return Nothing();
    }
    StereoCamera camera;
    for (int i = 0; i < 16; i++) {
      camera.mono[i] = aM[i];
    }
    camera.orthographic = true;
    return Some(camera);
  }
  float near = 0.0f;
  if (aM[3] == 0.0f && aM[7] == 0.0f &&
      std::fabs(std::fabs(aM[11]) - 1.0f) < 1e-4f && aM[15] == 0.0f &&
      aM[0] > 0.0f && aM[5] > 0.0f) {
    // z_clip = m10 z + m14 and w = -m11 z: the near plane is where
    // z_clip = -w.
    near = aM[14] / (-aM[11] * aM[10] - 1.0f);
  } else {
    const float norm2 = aM[3] * aM[3] + aM[7] * aM[7] + aM[11] * aM[11];
    if (std::fabs(norm2 - 1.0f) > 2e-3f) {
      return Nothing();
    }
    // Rows 2 and 3 of the product are P22 V2 + P23 V3 and -/+ V2: the same
    // near distance either way.
    const float a = aM[2] * aM[3] + aM[6] * aM[7] + aM[10] * aM[11];
    near = (aM[14] - a * aM[15]) / (-1.0f - a);
  }
  if (!(near > 0.0f) || !std::isfinite(near)) {
    return Nothing();
  }
  StereoCamera camera;
  for (int i = 0; i < 16; i++) {
    camera.mono[i] = aM[i];
  }
  camera.convergence = near * aNearFactor;
  // The clip w of a perspective camera is the distance along the view's
  // axis, and z_clip = P22 * z_eye + P23: z_ndc = a' + P23 / distance, with
  // a = -P22 for the right-handed camera and P22 for the left-handed one
  // (the same row product as the near distance above).
  {
    const float a = aM[2] * aM[3] + aM[6] * aM[7] + aM[10] * aM[11];
    camera.depthA = a;
    camera.depthNumerator = aM[14] - a * aM[15];
  }
  return Some(camera);
}

// The distance along the view's axis of a depth buffer value (0 to 1, the
// default range), 0 where the camera has no such distance.
inline float StereoCameraDistance(const StereoCamera& aCamera, float aDepth) {
  const float denominator = 2.0f * aDepth - 1.0f - aCamera.depthA;
  if (denominator == 0.0f) {
    return 0.0f;
  }
  const float d = aCamera.depthNumerator / denominator;
  return std::isfinite(d) && d > 0.0f ? d : 0.0f;
}

// One eye's perspective camera before the scene's depth is known: aShift is
// the eye's shift as a share of the view's width (-s for the left eye and +s
// for the right with the page's camera between them, 0 and 2s with the
// page's camera as the left eye), aConvergence the zero-parallax distance (0:
// the camera's own).
inline std::array<float, 16> StereoCameraEye(const StereoCamera& aCamera,
                                             float aShift,
                                             float aConvergence = 0.0f) {
  std::array<float, 16> m = aCamera.mono;
  for (int column = 0; column < 4; column++) {
    m[4 * column] += aShift * aCamera.mono[4 * column + 3];
  }
  m[12] -= aShift * (aConvergence > 0.0f ? aConvergence : aCamera.convergence);
  return m;
}

// One eye's camera fitted to the scene, for a perspective and an orthographic
// projection alike (and for a view-projection product): the first row gains
// aP times the third and aQ times the fourth, x_clip' = x_clip + aP * z_clip +
// aQ * w_clip, so a point moves by aP * z_ndc + aQ in x_ndc. That is affine in
// the point's depth buffer value, which is what the scene fit is made in: for
// a perspective camera it is the parallel pair, the frustum shifted and the
// eye moved; for an orthographic one the shear about the plane.
inline std::array<float, 16> StereoCameraRows(const StereoCamera& aCamera,
                                              double aP, double aQ) {
  std::array<float, 16> m = aCamera.mono;
  for (int column = 0; column < 4; column++) {
    m[4 * column] = float(double(aCamera.mono[4 * column]) +
                          aP * aCamera.mono[4 * column + 2] +
                          aQ * aCamera.mono[4 * column + 3]);
  }
  return m;
}

}  // namespace mozilla::webgl

#endif  // WEBGL_STEREO_CAMERA_H_
