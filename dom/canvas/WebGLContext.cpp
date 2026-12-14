/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "WebGLContext.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cctype>
#include <limits>

#include "AccessCheck.h"
#include "CompositableHost.h"
#include "GLBlitHelper.h"
#include "GLContext.h"
#include "GLContextProvider.h"
#include "GLReadTexImageHelper.h"
#include "GLScreenBuffer.h"
#include "ImageContainer.h"
#include "ImageEncoder.h"
#include "LayerUserData.h"
#include "MozFramebuffer.h"
#include "ScopedGLHelpers.h"
#include "SharedSurfaceGL.h"
#include "VRManagerChild.h"
#include "gfxConfig.h"
#include "gfxContext.h"
#include "gfxCrashReporterUtils.h"
#include "gfxEnv.h"
#include "gfxPattern.h"
#include "mozilla/EnumeratedArrayCycleCollection.h"
#include "mozilla/Preferences.h"
#include "mozilla/ProcessPriorityManager.h"
#include "mozilla/ResultVariant.h"
#include "mozilla/SVGObserverUtils.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/Services.h"
#include "mozilla/StaticPrefs_webgl.h"
#include "mozilla/Logging.h"
#include "mozilla/HashFunctions.h"
#include "mozilla/TimeStamp.h"
#include "nsThreadUtils.h"
#include "mozilla/dom/BindingUtils.h"
#include "mozilla/dom/ContentChild.h"
#include "mozilla/dom/Document.h"
#include "mozilla/dom/Event.h"
#include "mozilla/dom/HTMLVideoElement.h"
#include "mozilla/dom/ImageData.h"
#include "mozilla/dom/WebGLContextEvent.h"
#include "mozilla/gfx/Swizzle.h"
#include "mozilla/gfx/gfxVars.h"
#include "mozilla/glean/DomCanvasMetrics.h"
#include "mozilla/layers/BufferTexture.h"
#include "mozilla/layers/CompositorBridgeChild.h"
#include "mozilla/layers/ImageBridgeChild.h"
#include "mozilla/layers/RemoteTextureMap.h"
#include "mozilla/layers/WebRenderCanvasRenderer.h"
#include "mozilla/layers/WebRenderUserData.h"
#include "nsContentUtils.h"
#include "nsDisplayList.h"
#include "nsError.h"
#include "nsIClassInfoImpl.h"
#include "nsIWidget.h"
#include "nsServiceManagerUtils.h"
#include "prenv.h"

// Local
#include "CanvasUtils.h"
#include "ClientWebGLContext.h"
#include "HostWebGLContext.h"
#include "WebGLBuffer.h"
#include "WebGLChild.h"
#include "WebGLContextLossHandler.h"
#include "WebGLContextUtils.h"
#include "WebGLExtensions.h"
#include "WebGLFormats.h"
#include "WebGLFramebuffer.h"
#include "WebGLMemoryTracker.h"
#include "WebGLRenderbuffer.h"
#include "WebGLTexture.h"
#include "WebGLObjectModel.h"
#include "WebGLParent.h"
#include "WebGLProgram.h"
#include "WebGLQuery.h"
#include "WebGLSampler.h"
#include "WebGLShader.h"
#include "WebGLShaderValidator.h"
#include "WebGLSync.h"
#include "WebGLTransformFeedback.h"
#include "WebGLValidateStrings.h"
#include "WebGLVertexArray.h"

#ifdef XP_WIN
#  include "WGLLibrary.h"
#endif

#ifdef MOZ_WIDGET_GTK
#  include "SharedSurfaceDMABUF.h"
#endif

// Generated
#include "mozilla/dom/WebGLRenderingContextBinding.h"

namespace mozilla {

// The camera hack's per-frame draw counts (WebGLStereoCamera.h).
static LazyLogModule gWebGLStereoLog("WebGLStereo");


WebGLContextOptions::WebGLContextOptions() {
  // Set default alpha state based on preference.
  alpha = !StaticPrefs::webgl_default_no_alpha();
  antialias = StaticPrefs::webgl_default_antialias();
}

StaticMutex WebGLContext::sLruMutex;
MOZ_RUNINIT std::list<WebGLContext*> WebGLContext::sLru;

WebGLContext::LruPosition::LruPosition() {
  StaticMutexAutoLock lock(sLruMutex);
  mItr = sLru.end();
}  // NOLINT

WebGLContext::LruPosition::LruPosition(WebGLContext& context) {
  StaticMutexAutoLock lock(sLruMutex);
  mItr = sLru.insert(sLru.end(), &context);
}

void WebGLContext::LruPosition::AssignLocked(WebGLContext& aContext) {
  ResetLocked();
  mItr = sLru.insert(sLru.end(), &aContext);
}

void WebGLContext::LruPosition::ResetLocked() {
  const auto end = sLru.end();
  if (mItr != end) {
    sLru.erase(mItr);
    mItr = end;
  }
}

void WebGLContext::LruPosition::Reset() {
  StaticMutexAutoLock lock(sLruMutex);
  ResetLocked();
}

bool WebGLContext::LruPosition::IsInsertedLocked() const {
  return mItr != sLru.end();
}

WebGLContext::WebGLContext(HostWebGLContext* host,
                           const webgl::InitContextDesc& desc)
    : gl(mGL_OnlyClearInDestroyResourcesAndContext),  // const reference
      mHost(host),
      mResistFingerprinting(desc.resistFingerprinting),
      mOptions(desc.options),
      mPrincipalKey(desc.principalKey),
      mContextLossHandler(this),
      mRequestedSize(desc.size) {
  if (host) {
    host->mContext = this;
  }
  const FuncScope funcScope(*this, "<Create>");
  WebGLMemoryTracker::EnsureRegistered();
}

WebGLContext::~WebGLContext() { DestroyResourcesAndContext(); }

void WebGLContext::DestroyResourcesAndContext() {
  if (mRemoteTextureOwner) {
    // Clean up any remote textures registered for framebuffer swap chains.
    mRemoteTextureOwner->UnregisterAllTextureOwners();
    mRemoteTextureOwner = nullptr;
  }

  if (!gl) return;

  mDefaultFB = nullptr;
  mResolvedDefaultFB = nullptr;

  mBound2DTextures.Clear();
  mBoundCubeMapTextures.Clear();
  mBound3DTextures.Clear();
  mBound2DArrayTextures.Clear();
  mBoundSamplers.Clear();
  mBoundArrayBuffer = nullptr;
  mBoundCopyReadBuffer = nullptr;
  mBoundCopyWriteBuffer = nullptr;
  mBoundPixelPackBuffer = nullptr;
  mBoundPixelUnpackBuffer = nullptr;
  mBoundTransformFeedbackBuffer = nullptr;
  mBoundUniformBuffer = nullptr;
  mCurrentProgram = nullptr;
  mActiveProgramLinkInfo = nullptr;
  mBoundDrawFramebuffer = nullptr;
  mBoundReadFramebuffer = nullptr;
  mBoundVertexArray = nullptr;
  mDefaultVertexArray = nullptr;
  mBoundTransformFeedback = nullptr;
  mDefaultTransformFeedback = nullptr;

  mQuerySlot_SamplesPassed = nullptr;
  mQuerySlot_TFPrimsWritten = nullptr;
  mQuerySlot_TimeElapsed = nullptr;

  mIndexedUniformBufferBindings.clear();

  //////

  if (mEmptyTFO) {
    gl->fDeleteTransformFeedbacks(1, &mEmptyTFO);
    mEmptyTFO = 0;
  }

  //////

  if (mFakeVertexAttrib0BufferObject) {
    gl->fDeleteBuffers(1, &mFakeVertexAttrib0BufferObject);
    mFakeVertexAttrib0BufferObject = 0;
  }

  // disable all extensions except "WEBGL_lose_context". see bug #927969
  // spec: http://www.khronos.org/registry/webgl/specs/latest/1.0/#5.15.2
  for (size_t i = 0; i < size_t(WebGLExtensionID::Max); ++i) {
    WebGLExtensionID extension = WebGLExtensionID(i);
    if (extension == WebGLExtensionID::WEBGL_lose_context) continue;
    mExtensions[extension] = nullptr;
  }

  // We just got rid of everything, so the context had better
  // have been going away.
  if (gl::GLContext::ShouldSpew()) {
    printf_stderr("--- WebGL context destroyed: %p\n", gl.get());
  }

  MOZ_ASSERT(gl);
  gl->MarkDestroyed();
  mGL_OnlyClearInDestroyResourcesAndContext = nullptr;
  MOZ_ASSERT(!gl);
}

void ClientWebGLContext::MarkCanvasDirty() {
  if (!mCanvasElement && !mOffscreenCanvas) return;

  mFrameCaptureState = FrameCaptureState::DIRTY;

  if (mIsCanvasDirty) return;
  mIsCanvasDirty = true;

  if (mCanvasElement) {
    SVGObserverUtils::InvalidateDirectRenderingObservers(mCanvasElement);
    mCanvasElement->InvalidateCanvasContent(nullptr);
  } else if (mOffscreenCanvas) {
    mOffscreenCanvas->QueueCommitToCompositor();
  }
}

void WebGLContext::OnMemoryPressure() {
  bool shouldLoseContext = mLoseContextOnMemoryPressure;

  if (!mCanLoseContextInForeground &&
      ProcessPriorityManager::CurrentProcessIsForeground()) {
    shouldLoseContext = false;
  }

  if (shouldLoseContext) LoseContext();
}

// --

bool WebGLContext::CreateAndInitGL(
    bool forceEnabled, std::vector<FailureReason>* const out_failReasons) {
  const FuncScope funcScope(*this, "<Create>");

  // WebGL2 is separately blocked:
  if (IsWebGL2() && !forceEnabled) {
    FailureReason reason;
    if (!gfx::gfxVars::AllowWebgl2()) {
      reason.info =
          "AllowWebgl2:false restricts context creation on this system.";
      out_failReasons->push_back(reason);
      GenerateWarning("%s", reason.info.get());
      return false;
    }
  }

  auto flags = gl::CreateContextFlags::PREFER_ROBUSTNESS;

  if (StaticPrefs::webgl_gl_khr_no_error()) {
    flags |= gl::CreateContextFlags::NO_VALIDATION;
  }

  // -

  if (StaticPrefs::webgl_forbid_hardware()) {
    flags |= gl::CreateContextFlags::FORBID_HARDWARE;
  }
  if (StaticPrefs::webgl_forbid_software()) {
    flags |= gl::CreateContextFlags::FORBID_SOFTWARE;
  }

  if (mOptions.forceSoftwareRendering) {
    flags |= gl::CreateContextFlags::FORBID_HARDWARE;
    flags &= ~gl::CreateContextFlags::FORBID_SOFTWARE;
  }

  if (forceEnabled) {
    flags &= ~gl::CreateContextFlags::FORBID_HARDWARE;
    flags &= ~gl::CreateContextFlags::FORBID_SOFTWARE;
  }

  if ((flags & gl::CreateContextFlags::FORBID_HARDWARE) &&
      (flags & gl::CreateContextFlags::FORBID_SOFTWARE)) {
    FailureReason reason;
    reason.info = "Both hardware and software were forbidden by config.";
    out_failReasons->push_back(reason);
    GenerateWarning("%s", reason.info.get());
    return false;
  }

  // -

  if (StaticPrefs::webgl_cgl_multithreaded()) {
    flags |= gl::CreateContextFlags::PREFER_MULTITHREADED;
  }

  if (IsWebGL2()) {
    flags |= gl::CreateContextFlags::PREFER_ES3;
  } else {
    if (StaticPrefs::webgl_1_request_es2()) {
      // Request and prefer ES2 context for WebGL1.
      flags |= gl::CreateContextFlags::PREFER_EXACT_VERSION;
    }
  }

  {
    auto powerPref = mOptions.powerPreference;

    // If "Use hardware acceleration when available" option is disabled:
    if (!gfx::gfxConfig::IsEnabled(gfx::Feature::HW_COMPOSITING)) {
      powerPref = dom::WebGLPowerPreference::Low_power;
    }

    const auto overrideVal = StaticPrefs::webgl_power_preference_override();
    if (overrideVal > 0) {
      powerPref = dom::WebGLPowerPreference::High_performance;
    } else if (overrideVal < 0) {
      powerPref = dom::WebGLPowerPreference::Low_power;
    }

    if (powerPref == dom::WebGLPowerPreference::High_performance) {
      flags |= gl::CreateContextFlags::HIGH_POWER;
    }
  }

  if (!gfx::gfxVars::WebglAllowCoreProfile()) {
    flags |= gl::CreateContextFlags::REQUIRE_COMPAT_PROFILE;
  }

  // --

  const bool useEGL = PR_GetEnv("MOZ_WEBGL_FORCE_EGL");

  bool tryNativeGL = true;
  bool tryANGLE = false;

#ifdef XP_WIN
  tryNativeGL = false;
  tryANGLE = true;

  if (StaticPrefs::webgl_disable_wgl()) {
    tryNativeGL = false;
  }

  if (StaticPrefs::webgl_disable_angle() ||
      PR_GetEnv("MOZ_WEBGL_FORCE_OPENGL") || useEGL) {
    tryNativeGL = true;
    tryANGLE = false;
  }
#endif

  if (tryNativeGL && !forceEnabled) {
    FailureReason reason;
    if (!gfx::gfxVars::WebglAllowWindowsNativeGl()) {
      reason.info =
          "WebglAllowWindowsNativeGl:false restricts context creation on this "
          "system.";

      out_failReasons->push_back(reason);

      GenerateWarning("%s", reason.info.get());
      tryNativeGL = false;
    }
  }

  // --

  using fnCreateT = decltype(gl::GLContextProviderEGL::CreateHeadless);
  const auto fnCreate = [&](fnCreateT* const pfnCreate,
                            const char* const info) {
    nsCString failureId;
    const RefPtr<gl::GLContext> gl = pfnCreate({flags}, &failureId);
    if (!gl) {
      out_failReasons->push_back(WebGLContext::FailureReason(failureId, info));
    }
    return gl;
  };

  const auto newGL = [&]() -> RefPtr<gl::GLContext> {
    if (tryNativeGL) {
      if (useEGL)
        return fnCreate(&gl::GLContextProviderEGL::CreateHeadless, "useEGL");

      const auto ret =
          fnCreate(&gl::GLContextProvider::CreateHeadless, "tryNativeGL");
      if (ret) return ret;
    }

    if (tryANGLE) {
      return fnCreate(&gl::GLContextProviderEGL::CreateHeadless, "tryANGLE");
    }
    return nullptr;
  }();

  if (!newGL) {
    out_failReasons->push_back(
        FailureReason("FEATURE_FAILURE_WEBGL_EXHAUSTED_DRIVERS",
                      "Exhausted GL driver options."));
    return false;
  }

  // --

  FailureReason reason;

  mGL_OnlyClearInDestroyResourcesAndContext = newGL;
  MOZ_RELEASE_ASSERT(gl);
  if (!InitAndValidateGL(&reason)) {
    DestroyResourcesAndContext();
    MOZ_RELEASE_ASSERT(!gl);

    // The fail reason here should be specific enough for now.
    out_failReasons->push_back(reason);
    return false;
  }

  const auto val = StaticPrefs::webgl_debug_incomplete_tex_color();
  if (val) {
    mIncompleteTexOverride.reset(new gl::Texture(*gl));
    const gl::ScopedBindTexture autoBind(gl, mIncompleteTexOverride->name);
    const auto heapVal = std::make_unique<uint32_t>(val);
    gl->fTexImage2D(LOCAL_GL_TEXTURE_2D, 0, LOCAL_GL_RGBA, 1, 1, 0,
                    LOCAL_GL_RGBA, LOCAL_GL_UNSIGNED_BYTE, heapVal.get());
  }

  return true;
}

// Fallback for resizes:

bool WebGLContext::EnsureDefaultFB() {
  if (mDefaultFB) {
    MOZ_ASSERT(*uvec2::FromSize(mDefaultFB->mSize) == mRequestedSize);
    return true;
  }

  const bool depthStencil = mOptions.depth || mOptions.stencil;
  auto attemptSize = gfx::IntSize{mRequestedSize.x, mRequestedSize.y};

  while (attemptSize.width || attemptSize.height) {
    attemptSize.width = std::max(attemptSize.width, 1);
    attemptSize.height = std::max(attemptSize.height, 1);

    [&]() {
      if (mOptions.antialias) {
        MOZ_ASSERT(!mDefaultFB);
        mDefaultFB = gl::MozFramebuffer::Create(gl, attemptSize, mMsaaSamples,
                                                depthStencil);
        if (mDefaultFB) return;
        if (mOptionsFrozen) return;
      }

      MOZ_ASSERT(!mDefaultFB);
      mDefaultFB = gl::MozFramebuffer::Create(gl, attemptSize, 0, depthStencil);
    }();

    if (mDefaultFB) break;

    attemptSize.width /= 2;
    attemptSize.height /= 2;
  }

  if (!mDefaultFB) {
    GenerateWarning("Backbuffer resize failed. Losing context.");
    LoseContext();
    return false;
  }

  mDefaultFB_IsInvalid = true;

  const auto actualSize = *uvec2::FromSize(mDefaultFB->mSize);
  if (actualSize != mRequestedSize) {
    GenerateWarning(
        "Requested size %ux%u was too large, but resize"
        " to %ux%u succeeded.",
        mRequestedSize.x, mRequestedSize.y, actualSize.x, actualSize.y);
  }
  mRequestedSize = actualSize;
  return true;
}

void WebGLContext::Resize(uvec2 requestedSize) {
  // Zero-sized surfaces can cause problems.
  if (!requestedSize.x) {
    requestedSize.x = 1;
  }
  if (!requestedSize.y) {
    requestedSize.y = 1;
  }

  // Kill our current default fb(s), for later lazy allocation.
  mRequestedSize = requestedSize;
  mDefaultFB = nullptr;
  mResolvedDefaultFB = nullptr;
  mStereoRightFB = nullptr;
  mStereoRightResolvedFB = nullptr;
  mResetLayer = true;  // New size means new Layer.
}

// -

bool WebGLContext::StereoCameraDraws() const {
  return mStereoCamera && !mBoundDrawFramebuffer && mDefaultFB &&
         const_cast<WebGLContext*>(this)->EnsureStereoRightFB();
}

bool WebGLContext::EnsureStereoRightFB() {
  if (mStereoRightFB) {
    return true;
  }
  if (!mDefaultFB) {
    return false;
  }
  const bool depthStencil = mOptions.depth || mOptions.stencil;
  mStereoRightFB = gl::MozFramebuffer::Create(gl, mDefaultFB->mSize,
                                              mDefaultFB->mSamples,
                                              depthStencil);
  if (!mStereoRightFB) {
    GenerateWarning("Stereo camera: the right eye's framebuffer failed.");
    mStereoCamera = false;
    return false;
  }
  // The right eye starts from what the left eye has so far, its depth and
  // stencil included: the page cleared them before its camera was seen, and a
  // depth left as the new buffer had it fails every depth-tested draw of the
  // frame (a page that draws on demand kept a right eye without its scene).
  gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, mDefaultFB->mFB);
  gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, mStereoRightFB->mFB);
  const auto& size = mDefaultFB->mSize;
  if (mScissorTestEnabled) {
    gl->fDisable(LOCAL_GL_SCISSOR_TEST);
  }
  gl->fBlitFramebuffer(0, 0, size.width, size.height, 0, 0, size.width,
                       size.height,
                       LOCAL_GL_COLOR_BUFFER_BIT |
                           (depthStencil && mDefaultFB->HasDepth()
                                ? LOCAL_GL_DEPTH_BUFFER_BIT |
                                      LOCAL_GL_STENCIL_BUFFER_BIT
                                : 0),
                       LOCAL_GL_NEAREST);
  if (mScissorTestEnabled) {
    gl->fEnable(LOCAL_GL_SCISSOR_TEST);
  }
  DoBindFB(mBoundReadFramebuffer, LOCAL_GL_READ_FRAMEBUFFER);
  DoBindFB(mBoundDrawFramebuffer, LOCAL_GL_DRAW_FRAMEBUFFER);
  return true;
}

// Cameras in uniform blocks (WebGL 2 engines keep the scene's matrices in a
// uniform buffer), read from the buffers' copies: aFn(buffer, offset,
// length, stride, row major, camera) for each.
static void ForEachBlockCamera(
    const webgl::LinkedProgramInfo& aLink,
    const std::function<void(const WebGLBuffer&, uint64_t, uint64_t, uint64_t,
                             bool, const webgl::StereoCamera&)>& aFn) {
  for (const auto& block : aLink.uniformBlocks) {
    const auto* binding = block.binding;
    if (!binding || !binding->mBufferBinding ||
        binding->mBufferBinding->mStereoShadow.empty()) {
      continue;
    }
    const auto& buffer = *binding->mBufferBinding;
    const auto& shadow = buffer.mStereoShadow;
    for (const auto index : block.info.activeUniformIndices) {
      if (index >= aLink.active.activeUniforms.size()) {
        continue;
      }
      const auto& uniform = aLink.active.activeUniforms[index];
      if (uniform.elemType != LOCAL_GL_FLOAT_MAT4 || uniform.elemCount != 1 ||
          uniform.block_offset < 0) {
        continue;
      }
      const uint64_t stride =
          uniform.block_matrixStride > 0 ? uniform.block_matrixStride : 16;
      const uint64_t offset = binding->mRangeStart + uniform.block_offset;
      const uint64_t length = 3 * stride + 16;
      if (offset + length > shadow.size()) {
        continue;
      }
      // Column-major, whatever the block's layout.
      std::array<float, 16> m;
      for (int i = 0; i < 16; i++) {
        const int major = uniform.block_isRowMajor ? i % 4 : i / 4;
        const int minor = uniform.block_isRowMajor ? i / 4 : i % 4;
        memcpy(&m[i], shadow.data() + offset + major * stride + minor * 4, 4);
      }
      const auto camera = webgl::ClassifyStereoCamera(
          m.data(), uniform.name,
          StaticPrefs::webgl_stereo_camera_convergence());
      if (camera) {
        aFn(buffer, offset, length, stride, uniform.block_isRowMajor, *camera);
      }
    }
  }
}

bool WebGLContext::HasStereoCamera() const {
  if (!mActiveProgramLinkInfo) {
    return false;
  }
  const auto& link = *mActiveProgramLinkInfo;
  if (!link.stereoCameras.empty()) {
    return true;
  }
  bool found = false;
  ForEachBlockCamera(link, [&](const WebGLBuffer&, uint64_t, uint64_t,
                               uint64_t, bool, const webgl::StereoCamera&) {
    found = true;
  });
  return found;
}

// One eye's matrix of a recognised camera (row 1207, decision 2). The eyes
// share the parallax, right eye minus left: the page's camera is the left eye
// (webgl.stereo-camera.left-eye-is-page-camera) or sits between them. Once the
// scene's depth was read every camera takes the one fit, P(d) = a d + b of the
// view's width in the depth buffer value d, through its own matrix
// (StereoCameraRows): with the depth range in force a point moves by
// p z_ndc + q in x_ndc in all, p = a (far - near), q = a (far + near) + 2 b. The
// separation stays capped at a quarter of the view's width: for a perspective
// camera the parallax at infinity (z_ndc = depthA), for an orthographic one the
// parallax over a unit of z_ndc; a camera over the cap takes the fit scaled
// down about its plane. A draw that leaves nothing in the depth buffer is
// where the depth buffer cannot show it: an orthographic camera's is a 2D item
// over the scene, the page's own view in both eyes (skill stereo-two-cameras);
// a perspective camera's, drawn before the scene, is a background at the fit's
// far end (the far plane, ReadStereoSceneAtPresent), and drawn after it (a
// composite) an ordinary draw (WebGLContext::DrawPerEye). Before the first
// answer a perspective camera has the limits' default and an orthographic one
// the page's own view.
std::array<float, 16> WebGLContext::StereoEyeMatrix(
    const webgl::StereoCamera& aCamera, const StereoEye aEye,
    const StereoFlat aFlat) const {
  // An orthographic camera's draw without depth is a 2D item; a perspective
  // camera's is a background before the scene and an ordinary draw after it.
  const bool noDepth =
      aFlat == StereoFlat::BeforeScene ||
      (aFlat == StereoFlat::AfterScene && aCamera.orthographic);
  if (aEye == StereoEye::Page || mStereoLimitShare <= 0.0f) {
    return aCamera.mono;
  }
  const bool pageIsLeft =
      StaticPrefs::webgl_stereo_camera_left_eye_is_page_camera();
  const double share = pageIsLeft ? (aEye == StereoEye::Left ? 0.0 : 1.0)
                                  : (aEye == StereoEye::Left ? -0.5 : 0.5);
  if (share == 0.0) {
    return aCamera.mono;
  }
  if (!mStereoFitted) {
    if (aCamera.orthographic) {
      return aCamera.mono;
    }
    const double shift = 2.0 * share * mStereoSeparation;
    return noDepth ? webgl::StereoCameraRows(aCamera, 0.0, shift)
                    : webgl::StereoCameraEye(aCamera, float(shift));
  }
  if (noDepth && aCamera.orthographic) {
    return aCamera.mono;
  }
  // A camera of another kind than the fit was made for (Perspective view
  // switched on or off): the fit says nothing about its depth values, so its
  // frame is drawn with the views together, and its own answer brings the
  // fitted picture (row 1207, continuation 3, part 4).
  if (!(mStereoFitKinds & (aCamera.orthographic ? 2 : 1))) {
    return aCamera.mono;
  }
  const double range = double(mDepthRangeFar) - double(mDepthRangeNear);
  const double p = mStereoFitA * range;
  const double q = mStereoFitA * (double(mDepthRangeFar) + mDepthRangeNear) +
                   2.0 * mStereoFitB;
  const double reach = aCamera.orthographic ? 0.5 * p
                                            : 0.5 * (p * aCamera.depthA + q);
  const double scale = reach > 0.25 ? 0.25 / reach : 1.0;
  if (noDepth) {
    // The far plane's parallax, P(far): z_ndc = 1.
    return webgl::StereoCameraRows(aCamera, 0.0, share * scale * (p + q));
  }
  return webgl::StereoCameraRows(aCamera, share * scale * p, share * scale * q);
}

uint8_t WebGLContext::UploadStereoCameras(const StereoEye aEye,
                                          const StereoFlat aFlat) const {
  if (!mActiveProgramLinkInfo) {
    return 0;
  }
  const auto& link = *mActiveProgramLinkInfo;
  uint8_t kinds = 0;
  const auto noteCamera = [&](const webgl::StereoCamera& aCamera) {
    if (aEye == StereoEye::Left && !aCamera.orthographic) {
      mStereoUploadedPerspective.set = true;
      mStereoUploadedPerspective.convergence = aCamera.convergence;
      mStereoUploadedPerspective.depthA = aCamera.depthA;
      mStereoUploadedPerspective.depthNumerator = aCamera.depthNumerator;
    }
  };
  if (aEye == StereoEye::Left) {
    mStereoUploadedPerspective.set = false;
  }
  for (const auto& [loc, camera] : link.stereoCameras) {
    kinds |= camera.orthographic ? 2 : 1;
    noteCamera(camera);
    const auto m = StereoEyeMatrix(camera, aEye, aFlat);
    gl->fUniformMatrix4fv(static_cast<GLint>(loc), 1, false, m.data());
  }

  // Cameras in uniform blocks: written back per eye.
  bool rebound = false;
  ForEachBlockCamera(
      link, [&](const WebGLBuffer& buffer, const uint64_t offset,
                const uint64_t length, const uint64_t stride,
                const bool rowMajor, const webgl::StereoCamera& camera) {
        kinds |= camera.orthographic ? 2 : 1;
        noteCamera(camera);
        const auto& shadow = buffer.mStereoShadow;
        std::vector<uint8_t> bytes(shadow.begin() + offset,
                                   shadow.begin() + offset + length);
        if (aEye != StereoEye::Page) {
          const auto eye = StereoEyeMatrix(camera, aEye, aFlat);
          for (int i = 0; i < 16; i++) {
            const int major = rowMajor ? i % 4 : i / 4;
            const int minor = rowMajor ? i / 4 : i % 4;
            memcpy(bytes.data() + major * stride + minor * 4, &eye[i], 4);
          }
        }
        gl->fBindBuffer(LOCAL_GL_UNIFORM_BUFFER, buffer.mGLName);
        gl->fBufferSubData(LOCAL_GL_UNIFORM_BUFFER, offset, length,
                           bytes.data());
        rebound = true;
      });
  if (rebound) {
    gl->fBindBuffer(LOCAL_GL_UNIFORM_BUFFER,
                    mBoundUniformBuffer ? mBoundUniformBuffer->mGLName : 0);
  }
  return kinds;
}

// -
// Per-eye render targets (WebGLContext.h).

bool WebGLContext::StereoTargetsActive() {
  return mStereoCamera && StaticPrefs::webgl_stereo_camera_render_targets() &&
         mDefaultFB && EnsureStereoRightFB();
}

// The right eye's copy of level 0 of a 2D texture: the same size and format.
GLuint WebGLContext::StereoTwinTexture(WebGLTexture& aTex) {
  if (aTex.Target().get() != LOCAL_GL_TEXTURE_2D) {
    return 0;
  }
  const auto& info = aTex.ImageInfoAtFace(0, 0);
  if (!info.IsDefined() || !info.mFormat->format->sizedFormat) {
    return 0;
  }
  const GLenum format = info.mFormat->format->sizedFormat;
  if (aTex.mStereoTwin && aTex.mStereoTwinFormat == format &&
      aTex.mStereoTwinWidth == info.mWidth &&
      aTex.mStereoTwinHeight == info.mHeight) {
    return aTex.mStereoTwin;
  }
  if (aTex.mStereoTwin) {
    gl->fDeleteTextures(1, &aTex.mStereoTwin);
    aTex.mStereoTwin = 0;
  }
  aTex.mStereoTwinValid = false;
  aTex.mStereoTwinSampling = Nothing();

  gl::GLContext::LocalErrorScope errorScope(*gl);
  GLuint name = 0;
  gl->fGenTextures(1, &name);
  {
    const gl::ScopedBindTexture bind(gl, name, LOCAL_GL_TEXTURE_2D);
    if (gl->IsSupported(gl::GLFeature::texture_storage)) {
      gl->fTexStorage2D(LOCAL_GL_TEXTURE_2D, 1, format, info.mWidth,
                        info.mHeight);
    } else if (const auto* unpack = info.mFormat->idealUnpack) {
      gl->fTexImage2D(LOCAL_GL_TEXTURE_2D, 0, unpack->internalFormat,
                      info.mWidth, info.mHeight, 0, unpack->unpackFormat,
                      unpack->unpackType, nullptr);
      gl->fTexParameteri(LOCAL_GL_TEXTURE_2D, LOCAL_GL_TEXTURE_MAX_LEVEL, 0);
    }
  }
  if (errorScope.GetError()) {
    gl->fDeleteTextures(1, &name);
    return 0;
  }
  aTex.mStereoTwin = name;
  aTex.mStereoTwinFormat = format;
  aTex.mStereoTwinWidth = info.mWidth;
  aTex.mStereoTwinHeight = info.mHeight;
  return name;
}

// The right eye's copy of a renderbuffer: the driver's own format and
// sample count.
GLuint WebGLContext::StereoTwinRenderbuffer(WebGLRenderbuffer& aRb) {
  const auto& info = aRb.ImageInfo();
  if (aRb.HasSecondaryRB() || !info.IsDefined()) {
    return 0;
  }
  if (aRb.mStereoTwin && aRb.mStereoTwinUsage == info.mFormat &&
      aRb.mStereoTwinSamples == info.mSamples &&
      aRb.mStereoTwinWidth == info.mWidth &&
      aRb.mStereoTwinHeight == info.mHeight) {
    return aRb.mStereoTwin;
  }
  if (aRb.mStereoTwin) {
    gl->fDeleteRenderbuffers(1, &aRb.mStereoTwin);
    aRb.mStereoTwin = 0;
  }
  aRb.mStereoTwinValid = false;

  GLint format = 0;
  GLint samples = 0;
  {
    const gl::ScopedBindRenderbuffer bind(gl, aRb.mPrimaryRB);
    gl->fGetRenderbufferParameteriv(LOCAL_GL_RENDERBUFFER,
                                    LOCAL_GL_RENDERBUFFER_INTERNAL_FORMAT,
                                    &format);
    if (gl->IsSupported(gl::GLFeature::framebuffer_multisample)) {
      gl->fGetRenderbufferParameteriv(LOCAL_GL_RENDERBUFFER,
                                      LOCAL_GL_RENDERBUFFER_SAMPLES, &samples);
    }
  }
  if (!format) {
    return 0;
  }
  gl::GLContext::LocalErrorScope errorScope(*gl);
  GLuint name = 0;
  gl->fGenRenderbuffers(1, &name);
  {
    const gl::ScopedBindRenderbuffer bind(gl, name);
    if (samples > 0) {
      gl->fRenderbufferStorageMultisample(LOCAL_GL_RENDERBUFFER, samples,
                                          format, info.mWidth, info.mHeight);
    } else {
      gl->fRenderbufferStorage(LOCAL_GL_RENDERBUFFER, format, info.mWidth,
                               info.mHeight);
    }
  }
  if (errorScope.GetError()) {
    gl->fDeleteRenderbuffers(1, &name);
    return 0;
  }
  aRb.mStereoTwin = name;
  aRb.mStereoTwinUsage = info.mFormat;
  aRb.mStereoTwinSamples = info.mSamples;
  aRb.mStereoTwinWidth = info.mWidth;
  aRb.mStereoTwinHeight = info.mHeight;
  return name;
}

// The right eye's framebuffer: each attachment's copy at the same point, the
// same draw buffers. Not for attachments the copies do not cover (cube
// faces, layers, mipmap levels, multiview): those framebuffers hold one view.
bool WebGLContext::EnsureStereoTwinFB(WebGLFramebuffer& aFb) {
  std::vector<std::pair<GLenum, GLuint>> wanted;
  std::vector<bool> isTexture;
  for (const auto* attach : aFb.Attachments()) {
    if (!attach->HasAttachment()) {
      continue;
    }
    GLuint twin = 0;
    if (auto* tex = attach->Texture()) {
      if (tex->Target().get() != LOCAL_GL_TEXTURE_2D || attach->MipLevel() != 0 ||
          attach->IsMultiview()) {
        return false;
      }
      twin = StereoTwinTexture(*tex);
      isTexture.push_back(true);
    } else if (auto* rb = attach->Renderbuffer()) {
      twin = StereoTwinRenderbuffer(*rb);
      isTexture.push_back(false);
    }
    if (!twin) {
      return false;
    }
    wanted.emplace_back(attach->mAttachmentPoint, twin);
  }
  if (wanted.empty()) {
    return false;
  }
  if (aFb.mStereoTwinFB && wanted == aFb.mStereoTwinAttachments) {
    return true;
  }

  const gl::ScopedBindFramebuffer bindFb(gl);
  if (aFb.mStereoTwinFB) {
    gl->fDeleteFramebuffers(1, &aFb.mStereoTwinFB);
    aFb.mStereoTwinFB = 0;
    aFb.mStereoTwinAttachments.clear();
  }
  GLuint fb = 0;
  gl->fGenFramebuffers(1, &fb);
  gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, fb);
  for (size_t i = 0; i < wanted.size(); i++) {
    const auto& [point, twin] = wanted[i];
    if (isTexture[i]) {
      if (point == LOCAL_GL_DEPTH_STENCIL_ATTACHMENT) {
        gl->fFramebufferTexture2D(LOCAL_GL_DRAW_FRAMEBUFFER,
                                  LOCAL_GL_DEPTH_ATTACHMENT,
                                  LOCAL_GL_TEXTURE_2D, twin, 0);
        gl->fFramebufferTexture2D(LOCAL_GL_DRAW_FRAMEBUFFER,
                                  LOCAL_GL_STENCIL_ATTACHMENT,
                                  LOCAL_GL_TEXTURE_2D, twin, 0);
      } else {
        gl->fFramebufferTexture2D(LOCAL_GL_DRAW_FRAMEBUFFER, point,
                                  LOCAL_GL_TEXTURE_2D, twin, 0);
      }
    } else {
      gl->fFramebufferRenderbuffer(LOCAL_GL_DRAW_FRAMEBUFFER, point,
                                   LOCAL_GL_RENDERBUFFER, twin);
    }
  }
  aFb.mStereoTwinFB = fb;
  aFb.mStereoTwinAttachments = wanted;
  ApplyStereoTwinDrawBuffers(aFb);
  if (gl->fCheckFramebufferStatus(LOCAL_GL_DRAW_FRAMEBUFFER) !=
      LOCAL_GL_FRAMEBUFFER_COMPLETE) {
    gl->fDeleteFramebuffers(1, &aFb.mStereoTwinFB);
    aFb.mStereoTwinFB = 0;
    aFb.mStereoTwinAttachments.clear();
    return false;
  }
  return true;
}

// The right eye's framebuffer draws into the same colour attachments as the
// page's framebuffer (binds it as the draw framebuffer).
void WebGLContext::ApplyStereoTwinDrawBuffers(const WebGLFramebuffer& aFb) {
  gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, aFb.mStereoTwinFB);
  if (!gl->IsSupported(gl::GLFeature::draw_buffers)) {
    return;
  }
  std::vector<GLenum> buffers(Limits().maxColorDrawBuffers, LOCAL_GL_NONE);
  for (const auto& attach : aFb.ColorDrawBuffers()) {
    if (attach->HasAttachment()) {
      const uint32_t index = attach->mAttachmentPoint - LOCAL_GL_COLOR_ATTACHMENT0;
      if (index < buffers.size()) {
        buffers[index] = attach->mAttachmentPoint;
      }
    }
  }
  gl->fDrawBuffers(buffers.size(), buffers.data());
}

bool WebGLContext::StereoTargetHoldsEyes(const WebGLFramebuffer& aFb) const {
  for (const auto* attach : aFb.Attachments()) {
    if (!attach->ColorAttachmentId()) {
      continue;
    }
    if (const auto* tex = attach->Texture()) {
      if (tex->mStereoTwin && tex->mStereoTwinValid) {
        return true;
      }
    } else if (const auto* rb = attach->Renderbuffer()) {
      if (rb->mStereoTwin && rb->mStereoTwinValid) {
        return true;
      }
    }
  }
  return false;
}

// A draw into a page framebuffer is drawn once per eye when the framebuffer
// holds two eyes already, when the draw samples a texture that holds two
// eyes, or when it draws through the page's camera into a framebuffer of
// the canvas's shape (the scene drawn for post-processing; a light's shadow
// map, square and drawn from the light, stays one picture).
bool WebGLContext::StereoTargetPerEye(WebGLFramebuffer& aFb) {
  if (!StereoTargetsActive()) {
    return false;
  }
  bool perEye = StereoTargetHoldsEyes(aFb) || StereoSamplesTwins();
  if (!perEye && HasStereoCamera()) {
    const auto* info = aFb.GetCompletenessInfo();
    const auto& canvas = mDefaultFB->mSize;
    if (info && info->width && info->height && canvas.width > 0 &&
        canvas.height > 0) {
      const double target = double(info->width) / info->height;
      const double shape = double(canvas.width) / canvas.height;
      perEye = std::fabs(target - shape) <= 0.02 * shape;
    }
  }
  return perEye && EnsureStereoTwinFB(aFb);
}

// Copies that do not hold the right eye's picture start from what the
// attachment holds.
void WebGLContext::SyncStereoTwin(WebGLFramebuffer& aFb) {
  std::vector<GLenum> colors;
  GLbitfield depthStencil = 0;
  for (const auto* attach : aFb.Attachments()) {
    if (!attach->HasAttachment()) {
      continue;
    }
    const bool valid = attach->Texture()
                           ? attach->Texture()->mStereoTwinValid
                           : attach->Renderbuffer()->mStereoTwinValid;
    if (valid) {
      continue;
    }
    switch (attach->mAttachmentPoint) {
      case LOCAL_GL_DEPTH_ATTACHMENT:
        depthStencil |= LOCAL_GL_DEPTH_BUFFER_BIT;
        break;
      case LOCAL_GL_STENCIL_ATTACHMENT:
        depthStencil |= LOCAL_GL_STENCIL_BUFFER_BIT;
        break;
      case LOCAL_GL_DEPTH_STENCIL_ATTACHMENT:
        depthStencil |= LOCAL_GL_DEPTH_BUFFER_BIT | LOCAL_GL_STENCIL_BUFFER_BIT;
        break;
      default:
        colors.push_back(attach->mAttachmentPoint);
        break;
    }
  }
  const auto* info = aFb.GetCompletenessInfo();
  if ((colors.empty() && !depthStencil) || !info) {
    return;
  }
  const GLint w = info->width;
  const GLint h = info->height;
  const gl::ScopedBindFramebuffer bindFb(gl);
  if (mScissorTestEnabled) {
    gl->fDisable(LOCAL_GL_SCISSOR_TEST);
  }
  gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, aFb.mGLName);
  gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, aFb.mStereoTwinFB);
  for (const GLenum color : colors) {
    gl->fReadBuffer(color);
    std::vector<GLenum> buffers(color - LOCAL_GL_COLOR_ATTACHMENT0 + 1,
                                LOCAL_GL_NONE);
    buffers.back() = color;
    gl->fDrawBuffers(buffers.size(), buffers.data());
    gl->fBlitFramebuffer(0, 0, w, h, 0, 0, w, h, LOCAL_GL_COLOR_BUFFER_BIT,
                         LOCAL_GL_NEAREST);
  }
  if (depthStencil) {
    gl->fBlitFramebuffer(0, 0, w, h, 0, 0, w, h, depthStencil,
                         LOCAL_GL_NEAREST);
  }
  // The page's framebuffer reads from where the page set it.
  gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, aFb.mGLName);
  const auto* read = aFb.ColorReadBuffer();
  gl->fReadBuffer(read && read->HasAttachment() ? read->mAttachmentPoint
                                                : LOCAL_GL_NONE);
  ApplyStereoTwinDrawBuffers(aFb);
  if (mScissorTestEnabled) {
    gl->fEnable(LOCAL_GL_SCISSOR_TEST);
  }
}

void WebGLContext::MarkStereoTwinsValid(WebGLFramebuffer& aFb) {
  for (const auto* attach : aFb.Attachments()) {
    if (auto* tex = attach->Texture()) {
      tex->mStereoTwinValid = true;
    } else if (auto* rb = attach->Renderbuffer()) {
      rb->mStereoTwinValid = true;
    }
  }
}

bool WebGLContext::StereoSamplesTwins() const {
  if (!mActiveProgramLinkInfo) {
    return false;
  }
  for (const auto& pUniform : mActiveProgramLinkInfo->samplerUniforms) {
    const auto& uniform = *pUniform;
    if (&uniform.texListForType != &mBound2DTextures) {
      continue;
    }
    for (const auto& unit : uniform.texUnits) {
      if (unit >= mBound2DTextures.Length()) {
        continue;
      }
      const auto* tex = mBound2DTextures[unit].get();
      if (tex && tex->mStereoTwin && tex->mStereoTwinValid) {
        return true;
      }
    }
  }
  return false;
}

// For the right eye's draw, the textures the draw samples that hold two eyes
// are swapped for their right eye's copies (with the texture's sampling
// state); swapped back after. Returns whether any was.
bool WebGLContext::BindStereoTwins(const bool aRight) {
  if (!mActiveProgramLinkInfo) {
    return false;
  }
  bool any = false;
  for (const auto& pUniform : mActiveProgramLinkInfo->samplerUniforms) {
    const auto& uniform = *pUniform;
    if (&uniform.texListForType != &mBound2DTextures) {
      continue;
    }
    for (const auto& unit : uniform.texUnits) {
      if (unit >= mBound2DTextures.Length()) {
        continue;
      }
      auto* tex = mBound2DTextures[unit].get();
      if (!tex || !tex->mStereoTwin || !tex->mStereoTwinValid) {
        continue;
      }
      gl->fActiveTexture(LOCAL_GL_TEXTURE0 + unit);
      gl->fBindTexture(LOCAL_GL_TEXTURE_2D,
                       aRight ? tex->mStereoTwin : tex->mGLName);
      any = true;
      if (!aRight) {
        continue;
      }
      const auto& want = tex->mSamplingState;
      const auto& have = tex->mStereoTwinSampling;
      if (!have || have->minFilter.get() != want.minFilter.get() ||
          have->magFilter.get() != want.magFilter.get() ||
          have->wrapS.get() != want.wrapS.get() ||
          have->wrapT.get() != want.wrapT.get() ||
          have->compareMode.get() != want.compareMode.get()) {
        // The copy has one level: a mipmap filter samples it.
        gl->fTexParameteri(LOCAL_GL_TEXTURE_2D, LOCAL_GL_TEXTURE_MIN_FILTER,
                           want.minFilter.get());
        gl->fTexParameteri(LOCAL_GL_TEXTURE_2D, LOCAL_GL_TEXTURE_MAG_FILTER,
                           want.magFilter.get());
        gl->fTexParameteri(LOCAL_GL_TEXTURE_2D, LOCAL_GL_TEXTURE_WRAP_S,
                           want.wrapS.get());
        gl->fTexParameteri(LOCAL_GL_TEXTURE_2D, LOCAL_GL_TEXTURE_WRAP_T,
                           want.wrapT.get());
        if (gl->IsSupported(gl::GLFeature::texture_storage)) {
          gl->fTexParameteri(LOCAL_GL_TEXTURE_2D,
                             LOCAL_GL_TEXTURE_COMPARE_MODE,
                             want.compareMode.get());
        }
        tex->mStereoTwinSampling = Some(want);
      }
    }
  }
  if (any) {
    gl->fActiveTexture(LOCAL_GL_TEXTURE0 + mActiveTexture);
  }
  return any;
}

void WebGLContext::StereoRepeat(const std::function<void()>& aOp) {
  if (StereoCameraDraws()) {
    gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, mStereoRightFB->mFB);
    aOp();
    gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, mDefaultFB->mFB);
    return;
  }
  if (mBoundDrawFramebuffer && StereoTargetsActive() &&
      StereoTargetHoldsEyes(*mBoundDrawFramebuffer) &&
      EnsureStereoTwinFB(*mBoundDrawFramebuffer)) {
    ApplyStereoTwinDrawBuffers(*mBoundDrawFramebuffer);
    aOp();
    gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER,
                         mBoundDrawFramebuffer->mGLName);
  }
}

// A blit from a framebuffer that holds two eyes copies the right eye's
// picture into the destination's right eye's framebuffer (the canvas's,
// for the default framebuffer); a blit of one picture into a framebuffer
// that holds two eyes goes to both.
void WebGLContext::StereoBlit(const GLint aSrcX0, const GLint aSrcY0,
                              const GLint aSrcX1, const GLint aSrcY1,
                              const GLint aDstX0, const GLint aDstY0,
                              const GLint aDstX1, const GLint aDstY1,
                              const GLbitfield aMask, const GLenum aFilter) {
  if (!StereoTargetsActive()) {
    return;
  }
  WebGLFramebuffer* const src = mBoundReadFramebuffer;
  WebGLFramebuffer* const dst = mBoundDrawFramebuffer;
  const bool srcEyes =
      src && StereoTargetHoldsEyes(*src) && EnsureStereoTwinFB(*src);
  GLuint drawRight = 0;
  if (!dst) {
    drawRight = mStereoRightFB->mFB;
  } else {
    if (!srcEyes && !StereoTargetHoldsEyes(*dst)) {
      return;
    }
    if (!EnsureStereoTwinFB(*dst)) {
      return;
    }
    SyncStereoTwin(*dst);
    drawRight = dst->mStereoTwinFB;
  }
  GLuint readRight = mStereoRightFB->mFB;
  if (src) {
    readRight = srcEyes ? src->mStereoTwinFB : src->mGLName;
  }
  const gl::ScopedBindFramebuffer bindFb(gl);
  gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, readRight);
  if (srcEyes && gl->IsSupported(gl::GLFeature::read_buffer)) {
    const auto* read = src->ColorReadBuffer();
    gl->fReadBuffer(read && read->HasAttachment() ? read->mAttachmentPoint
                                                  : LOCAL_GL_NONE);
  }
  if (dst) {
    ApplyStereoTwinDrawBuffers(*dst);
  } else {
    gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, drawRight);
  }
  gl->fBlitFramebuffer(aSrcX0, aSrcY0, aSrcX1, aSrcY1, aDstX0, aDstY0, aDstX1,
                       aDstY1, aMask, aFilter);
  if (dst) {
    MarkStereoTwinsValid(*dst);
  }
}

// The right eye, into the right half of the bound draw framebuffer.
void WebGLContext::BlitStereoRightToCurDriverFB(const gfx::IntSize& aEyeSize) {
  // Blits are scissored: the page's scissor box must not cut the right eye
  // (as in BlitBackbufferToCurDriverFB).
  if (mScissorTestEnabled) {
    gl->fDisable(LOCAL_GL_SCISSOR_TEST);
  }
  const auto cleanup = MakeScopeExit([&]() {
    if (mScissorTestEnabled) {
      gl->fEnable(LOCAL_GL_SCISSOR_TEST);
    }
  });
  GLuint readFb = mStereoRightFB->mFB;
  if (mStereoRightFB->mSamples) {
    // A multisampled framebuffer resolves only into the same rectangle.
    if (!mStereoRightResolvedFB) {
      mStereoRightResolvedFB =
          gl::MozFramebuffer::Create(gl, aEyeSize, 0, false);
    }
    if (!mStereoRightResolvedFB) {
      return;
    }
    GLint drawFb = 0;
    gl->fGetIntegerv(LOCAL_GL_DRAW_FRAMEBUFFER_BINDING, &drawFb);
    gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, mStereoRightFB->mFB);
    gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER,
                         mStereoRightResolvedFB->mFB);
    gl->fBlitFramebuffer(0, 0, aEyeSize.width, aEyeSize.height, 0, 0,
                         aEyeSize.width, aEyeSize.height,
                         LOCAL_GL_COLOR_BUFFER_BIT, LOCAL_GL_NEAREST);
    gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, drawFb);
    readFb = mStereoRightResolvedFB->mFB;
  }
  gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, readFb);
  gl->fBlitFramebuffer(0, 0, aEyeSize.width, aEyeSize.height, aEyeSize.width,
                       0, 2 * aEyeSize.width, aEyeSize.height,
                       LOCAL_GL_COLOR_BUFFER_BIT, LOCAL_GL_NEAREST);
}

std::unique_ptr<webgl::FormatUsageAuthority> WebGLContext::CreateFormatUsage(
    gl::GLContext* gl) const {
  return webgl::FormatUsageAuthority::CreateForWebGL1(gl);
}

/*static*/
RefPtr<WebGLContext> WebGLContext::Create(HostWebGLContext* host,
                                          const webgl::InitContextDesc& desc,
                                          webgl::InitContextResult* const out) {
  AUTO_PROFILER_LABEL("WebGLContext::Create", GRAPHICS);
  nsCString failureId = "FEATURE_FAILURE_WEBGL_UNKOWN"_ns;
  const bool forceEnabled = StaticPrefs::webgl_force_enabled();
  ScopedGfxFeatureReporter reporter("WebGL", forceEnabled);

  auto res = [&]() -> Result<RefPtr<WebGLContext>, std::string> {
    bool disabled = StaticPrefs::webgl_disabled();

    // TODO: When we have software webgl support we should use that instead.
    disabled |= gfxPlatform::InSafeMode();

    if (disabled) {
      if (gfxPlatform::InSafeMode()) {
        failureId = "FEATURE_FAILURE_WEBGL_SAFEMODE"_ns;
      } else {
        failureId = "FEATURE_FAILURE_WEBGL_DISABLED"_ns;
      }
      return Err("WebGL is currently disabled.");
    }

    // Alright, now let's start trying.

    RefPtr<WebGLContext> webgl;
    if (desc.isWebgl2) {
      webgl = new WebGL2Context(host, desc);
    } else {
      webgl = new WebGLContext(host, desc);
    }

    MOZ_ASSERT(!webgl->gl);
    std::vector<FailureReason> failReasons;
    if (!webgl->CreateAndInitGL(forceEnabled, &failReasons)) {
      nsCString text("WebGL creation failed: ");
      for (const auto& cur : failReasons) {
        // Don't try to accumulate using an empty key if |cur.key| is empty.
        if (cur.key.IsEmpty()) {
          glean::canvas::webgl_failure_id
              .Get("FEATURE_FAILURE_REASON_UNKNOWN"_ns)
              .Add(1);
        } else {
          glean::canvas::webgl_failure_id.Get(cur.key).Add(1);
        }

        const auto str =
            nsPrintfCString("\n* %s (%s)", cur.info.get(), cur.key.get());
        text.Append(str);
      }
      failureId = "FEATURE_FAILURE_REASON"_ns;
      return Err(std::string{text.View()});
    }
    MOZ_ASSERT(webgl->gl);

    if (desc.options.failIfMajorPerformanceCaveat) {
      if (webgl->gl->IsWARP()) {
        failureId = "FEATURE_FAILURE_WEBGL_PERF_WARP"_ns;
        return Err(
            "failIfMajorPerformanceCaveat: Driver is not"
            " hardware-accelerated.");
      }

#ifdef XP_WIN
      if (webgl->gl->GetContextType() == gl::GLContextType::WGL &&
          !gl::sWGLLib.HasDXInterop2()) {
        failureId = "FEATURE_FAILURE_WEBGL_DXGL_INTEROP2"_ns;
        return Err("failIfMajorPerformanceCaveat: WGL without DXGLInterop2.");
      }
#endif
    }

    const FuncScope funcScope(*webgl, "getContext/restoreContext");

    MOZ_ASSERT(!webgl->mDefaultFB);
    if (!webgl->EnsureDefaultFB()) {
      MOZ_ASSERT(!webgl->mDefaultFB);
      MOZ_ASSERT(webgl->IsContextLost());
      failureId = "FEATURE_FAILURE_WEBGL_BACKBUFFER"_ns;
      return Err("Initializing WebGL backbuffer failed.");
    }

    return webgl;
  }();
  if (res.isOk()) {
    failureId = "SUCCESS"_ns;
  }
  glean::canvas::webgl_failure_id.Get(failureId).Add(1);

  if (!res.isOk()) {
    out->error = res.unwrapErr();
    return nullptr;
  }
  const auto webgl = res.unwrap();

  // Update our internal stuff:
  webgl->FinishInit();

  reporter.SetSuccessful();
  if (gl::GLContext::ShouldSpew()) {
    printf_stderr("--- WebGL context created: %p\n", webgl.get());
  }

  // -

  constexpr GLenum SHADER_TYPES[] = {
      LOCAL_GL_VERTEX_SHADER,
      LOCAL_GL_FRAGMENT_SHADER,
  };
  constexpr GLenum PRECISIONS[] = {
      LOCAL_GL_LOW_FLOAT, LOCAL_GL_MEDIUM_FLOAT, LOCAL_GL_HIGH_FLOAT,
      LOCAL_GL_LOW_INT,   LOCAL_GL_MEDIUM_INT,   LOCAL_GL_HIGH_INT,
  };
  for (const auto& shaderType : SHADER_TYPES) {
    for (const auto& precisionType : PRECISIONS) {
      auto spf = webgl::ShaderPrecisionFormat{};

      GLint range[2] = {};
      GLint precision = 0;
      webgl->gl->fGetShaderPrecisionFormat(shaderType, precisionType, range,
                                           &precision);
      spf.rangeMin = LazyAssertedCast(range[0]);
      spf.rangeMax = LazyAssertedCast(range[1]);
      spf.precision = LazyAssertedCast(precision);

      out->shaderPrecisions->insert({{shaderType, precisionType}, spf});
    }
  }

  if (webgl->mDisableFragHighP) {
    out->shaderPrecisions->at(
        {LOCAL_GL_FRAGMENT_SHADER, LOCAL_GL_HIGH_FLOAT}) = {};
    out->shaderPrecisions->at(
        {LOCAL_GL_FRAGMENT_SHADER, LOCAL_GL_HIGH_INT}) = {};
  }

  // -

  out->options = webgl->mOptions;
  out->limits = *webgl->mLimits;
  out->uploadableSdTypes = webgl->mUploadableSdTypes;
  out->vendor = webgl->gl->Vendor();
  out->optionalRenderableFormatBits = webgl->mOptionalRenderableFormatBits;

  return webgl;
}

void WebGLContext::FinishInit() {
  mOptions.antialias &= bool(mDefaultFB->mSamples);

  if (!mOptions.alpha) {
    // We always have alpha.
    mNeedsFakeNoAlpha = true;
  }

  if (mOptions.depth || mOptions.stencil) {
    // We always have depth+stencil if we have either.
    if (!mOptions.depth) {
      mNeedsFakeNoDepth = true;
    }
    if (!mOptions.stencil) {
      mNeedsFakeNoStencil = true;
    }
  }

  mResetLayer = true;
  mOptionsFrozen = true;

  //////
  // Initial setup.

  gl->mImplicitMakeCurrent = true;
  gl->mElideDuplicateBindFramebuffers = true;

  const auto& size = mDefaultFB->mSize;

  mViewportX = mViewportY = 0;
  mViewportWidth = size.width;
  mViewportHeight = size.height;
  gl->fViewport(mViewportX, mViewportY, mViewportWidth, mViewportHeight);

  mScissorRect = {0, 0, size.width, size.height};
  mScissorRect.Apply(*gl);

  {
    const auto& isEnabledMap = webgl::MakeIsEnabledMap(IsWebGL2());
    for (const auto& pair : isEnabledMap) {
      mIsEnabledMapKeys.insert(pair.first);
    }
  }

  //////
  // Check everything

  AssertCachedBindings();
  AssertCachedGlobalState();

  mShouldPresent = true;

  //////
  // mIsRgb8Renderable

  {
    const auto tex = gl::ScopedTexture(gl);
    const auto fb = gl::ScopedFramebuffer(gl);
    gl->fBindTexture(LOCAL_GL_TEXTURE_2D, tex);
    gl->fBindFramebuffer(LOCAL_GL_FRAMEBUFFER, fb);
    gl->fFramebufferTexture2D(LOCAL_GL_FRAMEBUFFER, LOCAL_GL_COLOR_ATTACHMENT0,
                              LOCAL_GL_TEXTURE_2D, tex, 0);

    const auto IsRenderable = [&](const GLint internalFormat,
                                  const GLenum unpackFormat) {
      gl->fTexImage2D(LOCAL_GL_TEXTURE_2D, 0, internalFormat, 1, 1, 0,
                      unpackFormat, LOCAL_GL_UNSIGNED_BYTE, nullptr);
      const auto status = gl->fCheckFramebufferStatus(LOCAL_GL_FRAMEBUFFER);
      return (status == LOCAL_GL_FRAMEBUFFER_COMPLETE);
    };

    if (IsRenderable(LOCAL_GL_RGB, LOCAL_GL_RGB)) {
      mOptionalRenderableFormatBits |=
          webgl::OptionalRenderableFormatBits::RGB8;
    }
    if (gl->IsSupported(gl::GLFeature::sRGB)) {
      struct {
        GLint internal;
        GLenum unpack;
      } formats = {LOCAL_GL_SRGB8, LOCAL_GL_RGB};
      const bool isEs2 = (gl->IsGLES() && gl->Version() < 300);
      if (isEs2) {
        formats = {LOCAL_GL_SRGB, LOCAL_GL_SRGB};
      }
      if (IsRenderable(formats.internal, formats.unpack)) {
        mOptionalRenderableFormatBits |=
            webgl::OptionalRenderableFormatBits::SRGB8;
      }
    }
  }

  //////

  gl->ResetSyncCallCount("WebGLContext Initialization");
  LoseLruContextIfLimitExceeded();

  InitUploadableSdTypes();
}

void WebGLContext::InitUploadableSdTypes() {
  webgl::EnumMask<layers::SurfaceDescriptor::Type> types;
  types[layers::SurfaceDescriptor::TSurfaceDescriptorBuffer] = true;
  // Only support canvas surface interchange if using AC2D. This guarantees
  // that WebGL and AC2D commands are sequenced and processed on the same
  // thread, so that there is no mal-ordering between AC2D and WebGL
  // processing. We can flush out AC2D commands to produce a surface in time
  // for WebGL to use without requiring any blocking to occur.
  types[layers::SurfaceDescriptor::TSurfaceDescriptorCanvasSurface] =
      gfx::gfxVars::UseAcceleratedCanvas2D();
  // This is conditional on not using the Compositor thread because we may
  // need to synchronize with the RDD process over the PVideoBridge protocol
  // to wait for the texture to be available in the compositor process. We
  // cannot block on the Compositor thread, so in that configuration, we would
  // prefer to do the readback from the RDD which is guaranteed to work, and
  // only block the owning thread for WebGL.
  const bool offCompositorThread = gfx::gfxVars::UseCanvasRenderThread() ||
                                   !gfx::gfxVars::SupportsThreadsafeGL();
  types[layers::SurfaceDescriptor::TSurfaceDescriptorGPUVideo] =
      offCompositorThread;
  // Similarly to the PVideoBridge protocol, we may need to synchronize with
  // the content process over the PCompositorManager protocol to wait for the
  // shared surface to be available in the compositor process, and we cannot
  // block on the Compositor thread.
  types[layers::SurfaceDescriptor::TSurfaceDescriptorExternalImage] =
      offCompositorThread;
  if (gl->IsANGLE()) {
    types[layers::SurfaceDescriptor::TSurfaceDescriptorD3D10] = true;
    types[layers::SurfaceDescriptor::TSurfaceDescriptorDXGIYCbCr] = true;
  }
  if (kIsMacOS) {
    types[layers::SurfaceDescriptor::TSurfaceDescriptorMacIOSurface] = true;
  }
  if (kIsAndroid) {
    types[layers::SurfaceDescriptor::TSurfaceTextureDescriptor] = true;
  }
  if (kIsLinux) {
    types[layers::SurfaceDescriptor::TSurfaceDescriptorDMABuf] = true;
  }

  mUploadableSdTypes = types;
}

bool WebGLContext::IsUploadableSdType(
    const layers::SurfaceDescriptor& sd) const {
  // If the WebGLContext is remote, then validate that the SD is an allowed
  // type.
  return !bool(mHost) || mUploadableSdTypes[sd.type()];
}

void WebGLContext::SetCompositableHost(
    RefPtr<layers::CompositableHost>& aCompositableHost) {
  mCompositableHost = aCompositableHost;
}

void WebGLContext::BumpLruLocked() {
  if (!mIsContextLost && !mPendingContextLoss) {
    mLruPosition.AssignLocked(*this);
  } else {
    MOZ_ASSERT(!mLruPosition.IsInsertedLocked());
  }
}

void WebGLContext::BumpLru() {
  StaticMutexAutoLock lock(sLruMutex);
  BumpLruLocked();
}

void WebGLContext::LoseLruContextIfLimitExceeded() {
  StaticMutexAutoLock lock(sLruMutex);

  const auto maxContexts = std::max(1u, StaticPrefs::webgl_max_contexts());
  const auto maxContextsPerPrincipal =
      std::max(1u, StaticPrefs::webgl_max_contexts_per_principal());

  // it's important to update the index on a new context before losing old
  // contexts, otherwise new unused contexts would all have index 0 and we
  // couldn't distinguish older ones when choosing which one to lose first.
  BumpLruLocked();

  {
    size_t forPrincipal = 0;
    for (const auto& context : sLru) {
      if (context->mPrincipalKey == mPrincipalKey) {
        forPrincipal += 1;
      }
    }

    while (forPrincipal > maxContextsPerPrincipal) {
      const auto text = nsPrintfCString(
          "Exceeded %u live WebGL contexts for this principal, losing the "
          "least recently used one.",
          maxContextsPerPrincipal);
      JsWarning(ToString(text));

      for (const auto& context : sLru) {
        if (context->mPrincipalKey == mPrincipalKey) {
          MOZ_ASSERT(context != this);
          context->LoseContextLruLocked(webgl::ContextLossReason::None);
          forPrincipal -= 1;
          break;
        }
      }
    }
  }

  auto total = sLru.size();
  while (total > maxContexts) {
    const auto text = nsPrintfCString(
        "Exceeded %u live WebGL contexts, losing the least "
        "recently used one.",
        maxContexts);
    JsWarning(ToString(text));

    const auto& context = sLru.front();
    MOZ_ASSERT(context != this);
    context->LoseContextLruLocked(webgl::ContextLossReason::None);
    total -= 1;
  }
}

// -

namespace webgl {

ScopedPrepForResourceClear::ScopedPrepForResourceClear(
    const WebGLContext& webgl_)
    : webgl(webgl_) {
  const auto& gl = webgl.gl;

  if (webgl.mScissorTestEnabled) {
    gl->fDisable(LOCAL_GL_SCISSOR_TEST);
  }
  if (webgl.mRasterizerDiscardEnabled) {
    gl->fDisable(LOCAL_GL_RASTERIZER_DISCARD);
  }

  // "The clear operation always uses the front stencil write mask
  //  when clearing the stencil buffer."
  webgl.DoColorMask(Some(0), 0b1111);
  gl->fDepthMask(true);
  gl->fStencilMaskSeparate(LOCAL_GL_FRONT, 0xffffffff);

  gl->fClearColor(0.0f, 0.0f, 0.0f, 0.0f);
  gl->fClearDepth(1.0f);  // Depth formats are always cleared to 1.0f, not 0.0f.
  gl->fClearStencil(0);
}

ScopedPrepForResourceClear::~ScopedPrepForResourceClear() {
  const auto& gl = webgl.gl;

  if (webgl.mScissorTestEnabled) {
    gl->fEnable(LOCAL_GL_SCISSOR_TEST);
  }
  if (webgl.mRasterizerDiscardEnabled) {
    gl->fEnable(LOCAL_GL_RASTERIZER_DISCARD);
  }

  webgl.DoColorMask(Some(0), webgl.mColorWriteMask0);
  gl->fDepthMask(webgl.mDepthWriteMask);
  gl->fStencilMaskSeparate(LOCAL_GL_FRONT, webgl.mStencilWriteMaskFront);

  gl->fClearColor(webgl.mColorClearValue[0], webgl.mColorClearValue[1],
                  webgl.mColorClearValue[2], webgl.mColorClearValue[3]);
  gl->fClearDepth(webgl.mDepthClearValue);
  gl->fClearStencil(webgl.mStencilClearValue);
}

}  // namespace webgl

// -

void WebGLContext::OnEndOfFrame() {
  if (StaticPrefs::webgl_perf_spew_frame_allocs()) {
    GeneratePerfWarning("[webgl.perf.spew-frame-allocs] %" PRIu64
                        " data allocations this frame.",
                        mDataAllocGLCallCount);
  }
  mDataAllocGLCallCount = 0;
  gl->ResetSyncCallCount("WebGLContext PresentScreenBuffer");

  mDrawCallsSinceLastFlush = 0;

  PollPendingSyncs();

  BumpLru();
}

void WebGLContext::BlitBackbufferToCurDriverFB(
    WebGLFramebuffer* const srcAsWebglFb,
    const gl::MozFramebuffer* const srcAsMozFb, bool srcIsBGRA, bool yFlip,
    Maybe<gfxAlphaType> convertAlpha) const {
  // BlitFramebuffer ignores ColorMask().

  if (mScissorTestEnabled) {
    gl->fDisable(LOCAL_GL_SCISSOR_TEST);
  }
  const auto cleanup = MakeScopeExit([&]() {
    if (mScissorTestEnabled) {
      gl->fEnable(LOCAL_GL_SCISSOR_TEST);
    }
  });

  // If a MozFramebuffer is supplied, ensure that a WebGLFramebuffer is not
  // used since it might not have completeness info, while the MozFramebuffer
  // can still supply the needed information.
  MOZ_ASSERT(!(srcAsMozFb && srcAsWebglFb));
  const auto* mozFb = srcAsMozFb ? srcAsMozFb : mDefaultFB.get();
  GLuint fbo = 0;
  gfx::IntSize size;
  if (srcAsWebglFb) {
    fbo = srcAsWebglFb->mGLName;
    const auto* info = srcAsWebglFb->GetCompletenessInfo();
    MOZ_ASSERT(info);
    size = gfx::IntSize(info->width, info->height);
  } else {
    fbo = mozFb->mFB;
    size = mozFb->mSize;
  }

  // If no format conversion is necessary, then attempt to directly blit
  // between framebuffers. Otherwise, if we need to convert to RGBA from
  // the source format or do other conversions, then we will need to use
  // the texture blit path below.
  if (!srcIsBGRA && !yFlip && !convertAlpha) {
    if (gl->IsSupported(gl::GLFeature::framebuffer_blit)) {
      gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, fbo);
      gl->fBlitFramebuffer(0, 0, size.width, size.height, 0, 0, size.width,
                           size.height, LOCAL_GL_COLOR_BUFFER_BIT,
                           LOCAL_GL_NEAREST);
      return;
    }
    if (mDefaultFB->mSamples &&
        gl->IsExtensionSupported(
            gl::GLContext::APPLE_framebuffer_multisample)) {
      gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, fbo);
      gl->fResolveMultisampleFramebufferAPPLE();
      return;
    }
  }

  GLuint colorTex = 0;
  if (srcAsWebglFb) {
    const auto& attach = srcAsWebglFb->ColorAttachment0();
    MOZ_ASSERT(attach.Texture());
    colorTex = attach.Texture()->mGLName;
  } else {
    colorTex = mozFb->ColorTex();
  }

  // DrawBlit handles ColorMask itself.
  gl->BlitHelper()->DrawBlitTextureToFramebuffer(colorTex, size, size,
                                                 LOCAL_GL_TEXTURE_2D, srcIsBGRA,
                                                 yFlip, convertAlpha);
}

// -

template <typename T, typename... Args>
constexpr auto MakeArray(Args... args) -> std::array<T, sizeof...(Args)> {
  return {{static_cast<T>(args)...}};
}

inline gfx::ColorSpace2 ToColorSpace2ForOutput(
    const std::optional<dom::PredefinedColorSpace> chosenCspace) {
  const auto cmsMode = GfxColorManagementMode();
  switch (cmsMode) {
    case CMSMode::Off:
      return gfx::ColorSpace2::Display;
    case CMSMode::TaggedOnly:
      if (!chosenCspace) {
        return gfx::ColorSpace2::Display;
      }
      break;
    case CMSMode::All:
      if (!chosenCspace) {
        return gfx::ColorSpace2::SRGB;
      }
      break;
  }
  return gfx::ToColorSpace2(*chosenCspace);
}

// -

template <class T>
GLuint GLNameOrZero(const T& t) {
  if (t) return t->mGLName;
  return 0;
}

#ifdef MOZ_WIDGET_GTK
// The front buffer carries the canvas's stereo mode to the compositor, which
// declares it on the canvas's own surface. A DMABuf holds the mode itself.
// Any other front buffer (software WebRender's, which is read back into a
// buffer for the compositor) has the returned mark carried with that buffer:
// 0 for one picture, so a 2D canvas reaches the compositor as before.
static uint32_t SetStereoMode(gl::SharedSurface* const surf,
                              const uint8_t stereoMode, const bool camera) {
  const auto mode = stereoMode < uint8_t(StereoMode::MAX)
                        ? StereoMode(stereoMode)
                        : StereoMode::MONO;
  const auto source = mode == StereoMode::MONO ? StereoSource::NONE
                      : camera                 ? StereoSource::CAMERA
                                               : StereoSource::XR;
  if (surf && surf->mDesc.type == gl::SharedSurfaceType::EGLSurfaceDMABUF) {
    static_cast<gl::SharedSurface_DMABUF*>(surf)->mSurface->SetStereoMode(
        mode, source);
  }
  return mode == StereoMode::MONO
             ? 0
             : EncodeStereoMark(mode, source, /* aIsVideo */ false);
}
#endif

// -
// The read of the scene's depth (row 1207, decision 1; WebGLContext.h).

// What a reduction touches, put back after it so that the page sees none of
// it: the program, the vertex array, texture unit 0's texture and sampler and
// the active unit, the viewport, the capabilities a draw obeys and the first
// draw buffer's colour mask. The framebuffers (ScopedFBRebinder) and the pixel
// pack state (gl::ScopedPackState) have their own.
class ScopedStereoReduceState final {
  gl::GLContext& mGL;
  const GLuint mProgram;
  GLuint mVertexArray = 0;
  GLuint mActiveUnit = 0;
  GLuint mTexture = 0;
  GLuint mSampler = 0;
  GLint mViewport[4] = {};
  realGLboolean mColorMask[4] = {};
  const bool mBlend;
  const bool mCullFace;
  const bool mDepthTest;
  const bool mDither;
  const bool mPolygonOffset;
  const bool mAlphaToCoverage;
  const bool mSampleCoverage;
  const bool mScissor;
  const bool mStencil;
  Maybe<bool> mDiscard;

 public:
  explicit ScopedStereoReduceState(gl::GLContext& aGL)
      : mGL(aGL),
        mProgram(aGL.GetIntAs<GLuint>(LOCAL_GL_CURRENT_PROGRAM)),
        mBlend(aGL.PushEnabled(LOCAL_GL_BLEND, false)),
        mCullFace(aGL.PushEnabled(LOCAL_GL_CULL_FACE, false)),
        mDepthTest(aGL.PushEnabled(LOCAL_GL_DEPTH_TEST, false)),
        mDither(aGL.PushEnabled(LOCAL_GL_DITHER, false)),
        mPolygonOffset(aGL.PushEnabled(LOCAL_GL_POLYGON_OFFSET_FILL, false)),
        mAlphaToCoverage(
            aGL.PushEnabled(LOCAL_GL_SAMPLE_ALPHA_TO_COVERAGE, false)),
        mSampleCoverage(aGL.PushEnabled(LOCAL_GL_SAMPLE_COVERAGE, false)),
        mScissor(aGL.PushEnabled(LOCAL_GL_SCISSOR_TEST, false)),
        mStencil(aGL.PushEnabled(LOCAL_GL_STENCIL_TEST, false)) {
    if (mGL.IsSupported(gl::GLFeature::transform_feedback2)) {
      mDiscard = Some(mGL.PushEnabled(LOCAL_GL_RASTERIZER_DISCARD, false));
    }
    if (mGL.IsSupported(gl::GLFeature::vertex_array_object)) {
      mVertexArray = mGL.GetIntAs<GLuint>(LOCAL_GL_VERTEX_ARRAY_BINDING);
    }
    mActiveUnit = mGL.GetIntAs<GLuint>(LOCAL_GL_ACTIVE_TEXTURE);
    mGL.fActiveTexture(LOCAL_GL_TEXTURE0);
    mTexture = mGL.GetIntAs<GLuint>(LOCAL_GL_TEXTURE_BINDING_2D);
    if (mGL.IsSupported(gl::GLFeature::sampler_objects)) {
      mSampler = mGL.GetIntAs<GLuint>(LOCAL_GL_SAMPLER_BINDING);
      if (mSampler) {
        mGL.fBindSampler(0, 0);
      }
    }
    mGL.fGetIntegerv(LOCAL_GL_VIEWPORT, mViewport);
    mGL.fGetBooleanv(LOCAL_GL_COLOR_WRITEMASK, mColorMask);
    if (mGL.IsSupported(gl::GLFeature::draw_buffers_indexed)) {
      mGL.fColorMaski(0, true, true, true, true);
    } else {
      mGL.fColorMask(true, true, true, true);
    }
  }

  ~ScopedStereoReduceState() {
    mGL.fUseProgram(mProgram);
    if (mGL.IsSupported(gl::GLFeature::vertex_array_object)) {
      mGL.fBindVertexArray(mVertexArray);
    }
    mGL.fBindTexture(LOCAL_GL_TEXTURE_2D, mTexture);
    if (mSampler) {
      mGL.fBindSampler(0, mSampler);
    }
    mGL.fActiveTexture(mActiveUnit);
    mGL.fViewport(mViewport[0], mViewport[1], mViewport[2], mViewport[3]);
    if (mGL.IsSupported(gl::GLFeature::draw_buffers_indexed)) {
      mGL.fColorMaski(0, mColorMask[0], mColorMask[1], mColorMask[2],
                      mColorMask[3]);
    } else {
      mGL.fColorMask(mColorMask[0], mColorMask[1], mColorMask[2],
                     mColorMask[3]);
    }
    const auto put = [&](const GLenum aCap, const bool aWas, const bool aNow) {
      if (aWas != aNow) {
        mGL.SetEnabled(aCap, aWas);
      }
    };
    put(LOCAL_GL_BLEND, mBlend, false);
    put(LOCAL_GL_CULL_FACE, mCullFace, false);
    put(LOCAL_GL_DEPTH_TEST, mDepthTest, false);
    put(LOCAL_GL_DITHER, mDither, false);
    put(LOCAL_GL_POLYGON_OFFSET_FILL, mPolygonOffset, false);
    put(LOCAL_GL_SAMPLE_ALPHA_TO_COVERAGE, mAlphaToCoverage, false);
    put(LOCAL_GL_SAMPLE_COVERAGE, mSampleCoverage, false);
    put(LOCAL_GL_SCISSOR_TEST, mScissor, false);
    put(LOCAL_GL_STENCIL_TEST, mStencil, false);
    if (mDiscard) {
      put(LOCAL_GL_RASTERIZER_DISCARD, *mDiscard, false);
    }
  }
};

// The reduction: each pass draws one texel for every 8 by 8 block of its
// source (blocks at the right and top edges are cut to the source, so sizes
// that do not divide are covered), holding the nearest thing, the farthest
// thing and the farthest value of all; a value at the far plane (1) is not a
// thing. The first pass reads the depth texture, the others the pass before,
// down to at most 16 by 16 texels, which are read back.
static const char kStereoReduceVertex[] = R"(
void main() {
  gl_Position = vec4(float((gl_VertexID & 1) * 4 - 1),
                     float((gl_VertexID >> 1) * 4 - 1), 0.0, 1.0);
}
)";

static const char kStereoReduceFragment[] = R"(
uniform sampler2D uSource;
uniform ivec2 uSourceSize;
layout(location = 0) out vec4 oPair;
void main() {
  ivec2 base = ivec2(gl_FragCoord.xy) * 8;
  float nearest = 2.0;
  float farthest = -1.0;
  float most = -1.0;
  for (int j = 0; j < 8; j++) {
    for (int i = 0; i < 8; i++) {
      ivec2 p = base + ivec2(i, j);
      if (p.x < uSourceSize.x && p.y < uSourceSize.y) {
        vec4 v = texelFetch(uSource, p, 0);
#ifdef DEPTH
        most = max(most, v.r);
        if (v.r < 1.0) {
          nearest = min(nearest, v.r);
          farthest = max(farthest, v.r);
        }
#else
        nearest = min(nearest, v.r);
        farthest = max(farthest, v.g);
        most = max(most, v.b);
#endif
      }
    }
  }
  oPair = vec4(nearest, farthest, most, 0.0);
}
)";

// The way the depth is read, chosen once for the context and said once: on
// the card (a float target, GLSL 3.30 or ES 3.00), else the whole depth
// through the pixel pack buffer; without fences or buffer mapping there is no
// read that does not wait, and none is made.
bool WebGLContext::EnsureStereoReduce() {
  if (mStereoReduceWay != StereoReduceWay::Unknown) {
    return mStereoReduceWay != StereoReduceWay::None;
  }
  if (!gl->IsSupported(gl::GLFeature::sync) ||
      !gl->IsSupported(gl::GLFeature::map_buffer_range)) {
    mStereoReduceWay = StereoReduceWay::None;
    MOZ_LOG(gWebGLStereoLog, LogLevel::Warning,
            ("scene read: none, this context has no %s",
             gl->IsSupported(gl::GLFeature::sync) ? "buffer mapping"
                                                  : "fences (sync objects)"));
    SaySceneUnreadable(
        "this graphics context has no fences or buffer mapping, so it cannot "
        "be read without waiting for the card");
    return false;
  }
  nsCString version;
  const auto language = gl->ShadingLanguageVersion();
  if (gl->IsGLES()) {
    if (language >= 300) {
      version.AssignLiteral(
          "#version 300 es\nprecision highp float;\nprecision highp int;\n"
          "precision highp sampler2D;\n");
    }
  } else if (language >= 330) {
    version.AssignLiteral("#version 330\n");
  }
  nsCString why;
  if (version.IsEmpty()) {
    why = nsPrintfCString("its shading language is %u", language);
  } else if (!gl->IsSupported(gl::GLFeature::texture_storage)) {
    why.AssignLiteral("it has no immutable texture storage");
  }
  const auto compile = [&](const GLenum aType, const nsCString& aSource) {
    const GLuint shader = gl->fCreateShader(aType);
    const char* parts[] = {aSource.get()};
    gl->fShaderSource(shader, 1, parts, nullptr);
    gl->fCompileShader(shader);
    GLint ok = 0;
    gl->fGetShaderiv(shader, LOCAL_GL_COMPILE_STATUS, &ok);
    if (!ok && why.IsEmpty()) {
      char log[512] = {};
      gl->fGetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
      why = nsPrintfCString("its reduction shader did not compile: %s", log);
    }
    return shader;
  };
  for (int i = 0; i < 2 && why.IsEmpty(); i++) {
    nsCString vertexSource(version);
    vertexSource.Append(kStereoReduceVertex);
    nsCString fragmentSource(version);
    if (i == 0) {
      fragmentSource.AppendLiteral("#define DEPTH 1\n");
    }
    fragmentSource.Append(kStereoReduceFragment);
    const GLuint vertex = compile(LOCAL_GL_VERTEX_SHADER, vertexSource);
    const GLuint fragment = compile(LOCAL_GL_FRAGMENT_SHADER, fragmentSource);
    const GLuint program = gl->fCreateProgram();
    gl->fAttachShader(program, vertex);
    gl->fAttachShader(program, fragment);
    gl->fLinkProgram(program);
    gl->fDeleteShader(vertex);
    gl->fDeleteShader(fragment);
    GLint linked = 0;
    gl->fGetProgramiv(program, LOCAL_GL_LINK_STATUS, &linked);
    if (!linked) {
      if (why.IsEmpty()) {
        char log[512] = {};
        gl->fGetProgramInfoLog(program, sizeof(log) - 1, nullptr, log);
        why = nsPrintfCString("its reduction program did not link: %s", log);
      }
      gl->fDeleteProgram(program);
      break;
    }
    mStereoReduceProgram[i] = program;
    mStereoReduceSrcSize[i] = gl->fGetUniformLocation(program, "uSourceSize");
    gl->fUseProgram(program);
    gl->fUniform1i(gl->fGetUniformLocation(program, "uSource"), 0);
  }
  if (why.IsEmpty()) {
    // A float target the reduction can draw into.
    gl::GLContext::LocalErrorScope errorScope(*gl);
    const GLuint tex = gl->CreateTexture();
    gl->fBindTexture(LOCAL_GL_TEXTURE_2D, tex);
    gl->fTexStorage2D(LOCAL_GL_TEXTURE_2D, 1, LOCAL_GL_RGBA32F, 1, 1);
    const GLuint fb = gl->CreateFramebuffer();
    gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, fb);
    gl->fFramebufferTexture2D(LOCAL_GL_DRAW_FRAMEBUFFER,
                              LOCAL_GL_COLOR_ATTACHMENT0, LOCAL_GL_TEXTURE_2D,
                              tex, 0);
    const GLenum status =
        gl->fCheckFramebufferStatus(LOCAL_GL_DRAW_FRAMEBUFFER);
    const GLenum error = errorScope.GetError();
    gl->fDeleteFramebuffers(1, &fb);
    gl->fDeleteTextures(1, &tex);
    if (status != LOCAL_GL_FRAMEBUFFER_COMPLETE || error) {
      why = nsPrintfCString(
          "it cannot draw into a float target (RGBA32F: status 0x%x, error "
          "0x%x)",
          status, error);
    }
  }
  if (why.IsEmpty() &&
      gl->IsSupported(gl::GLFeature::vertex_array_object)) {
    gl->fGenVertexArrays(1, &mStereoReduceVAO);
  }
  if (why.IsEmpty()) {
    mStereoReduceWay = StereoReduceWay::Card;
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("scene read: the depth is reduced on the card to at most 16x16 "
             "(nearest, farthest) pairs, read through a pixel pack buffer "
             "with a fence, never waited for (%s %u)",
             gl->IsGLES() ? "GLSL ES" : "GLSL", language));
  } else {
    for (GLuint& program : mStereoReduceProgram) {
      if (program) {
        gl->fDeleteProgram(program);
        program = 0;
      }
    }
    mStereoReduceWay = StereoReduceWay::WholeDepth;
    MOZ_LOG(gWebGLStereoLog, LogLevel::Warning,
            ("scene read: the whole depth goes through a pixel pack buffer "
             "with a fence, never waited for, and is scanned on the "
             "processor, because this context cannot reduce it on the card: "
             "%s",
             why.get()));
  }
  return true;
}

// Issued at a present: the depth of aFB (its first sample where it has
// several) resolved into a depth texture of its own format and size,
// reduced, and read into a free pixel pack buffer with a fence after it.
// False when no read was issued (all three on their way, or an error, which
// mStereoReadError holds).
bool WebGLContext::IssueStereoDepthRead(const GLuint aFB,
                                        const gfx::IntSize aSize,
                                        const StereoDepthRead& aFor) {
  // The thread's time for the issue, the state put back included.
  const TimeStamp start = TimeStamp::Now();
  const uint32_t serial = mStereoReadSerial;
  const bool issued = IssueStereoDepthReadSteps(aFB, aSize, aFor);
  if (issued) {
    const double ms = (TimeStamp::Now() - start).ToMilliseconds();
    mStereoIssued++;
    mStereoIssueMs += ms;
    mStereoIssueMsMost = std::max(mStereoIssueMsMost, ms);
    MOZ_LOG(gWebGLStereoLog, LogLevel::Debug,
            ("scene read %u: the thread's time to issue it %.3f ms, the state "
             "put back included",
             serial + 1, ms));
  }
  return issued;
}

bool WebGLContext::IssueStereoDepthReadSteps(const GLuint aFB,
                                             const gfx::IntSize aSize,
                                             const StereoDepthRead& aFor) {
  mStereoReadError = 0;
  if (!aFB || aSize.width <= 0 || aSize.height <= 0) {
    return false;
  }
  if (mBoundTransformFeedback &&
      mBoundTransformFeedback->IsActiveAndNotPaused()) {
    // Its draws would capture the reduction's.
    return false;
  }
  StereoDepthRead* slot = nullptr;
  for (auto& read : mStereoDepthReads) {
    if (!read.fence) {
      slot = &read;
      break;
    }
  }
  if (!slot) {
    mStereoBusy++;
    return false;
  }
  const TimeStamp start = TimeStamp::Now();
  const ScopedFBRebinder saveFB(this);
  const ScopedStereoReduceState saveState(*gl);
  if (!EnsureStereoReduce()) {
    return false;
  }
  const bool card = mStereoReduceWay == StereoReduceWay::Card;
  const TimeStamp saved = TimeStamp::Now();
  gl::GLContext::LocalErrorScope errorScope(*gl);
  // The source's depth format: a blit of depth needs the same one.
  gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, aFB);
  GLint kind = 0, bits = 0, stencil = 0, type = 0;
  gl->fGetFramebufferAttachmentParameteriv(
      LOCAL_GL_READ_FRAMEBUFFER, LOCAL_GL_DEPTH_ATTACHMENT,
      LOCAL_GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &kind);
  if (kind == LOCAL_GL_NONE) {
    errorScope.GetError();
    return false;
  }
  gl->fGetFramebufferAttachmentParameteriv(
      LOCAL_GL_READ_FRAMEBUFFER, LOCAL_GL_DEPTH_ATTACHMENT,
      LOCAL_GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE, &bits);
  gl->fGetFramebufferAttachmentParameteriv(
      LOCAL_GL_READ_FRAMEBUFFER, LOCAL_GL_DEPTH_ATTACHMENT,
      LOCAL_GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE, &stencil);
  gl->fGetFramebufferAttachmentParameteriv(
      LOCAL_GL_READ_FRAMEBUFFER, LOCAL_GL_DEPTH_ATTACHMENT,
      LOCAL_GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE, &type);
  const bool floatDepth = type == LOCAL_GL_FLOAT;
  const GLenum format =
      stencil > 0 ? (floatDepth ? LOCAL_GL_DEPTH32F_STENCIL8
                                : LOCAL_GL_DEPTH24_STENCIL8)
      : floatDepth ? LOCAL_GL_DEPTH_COMPONENT32F
      : bits >= 32 ? LOCAL_GL_DEPTH_COMPONENT32
      : bits >= 24 ? LOCAL_GL_DEPTH_COMPONENT24
                   : LOCAL_GL_DEPTH_COMPONENT16;
  if (!mStereoDepthFB || mStereoDepthSize != aSize ||
      mStereoDepthFormat != format) {
    if (mStereoDepthFB) {
      gl->fDeleteFramebuffers(1, &mStereoDepthFB);
      gl->fDeleteTextures(1, &mStereoDepthTex);
    }
    mStereoDepthTex = gl->CreateTexture();
    gl->fBindTexture(LOCAL_GL_TEXTURE_2D, mStereoDepthTex);
    gl->fTexStorage2D(LOCAL_GL_TEXTURE_2D, 1, format, aSize.width,
                      aSize.height);
    gl->fTexParameteri(LOCAL_GL_TEXTURE_2D, LOCAL_GL_TEXTURE_MIN_FILTER,
                       LOCAL_GL_NEAREST);
    gl->fTexParameteri(LOCAL_GL_TEXTURE_2D, LOCAL_GL_TEXTURE_MAG_FILTER,
                       LOCAL_GL_NEAREST);
    mStereoDepthFB = gl->CreateFramebuffer();
    gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, mStereoDepthFB);
    gl->fFramebufferTexture2D(
        LOCAL_GL_DRAW_FRAMEBUFFER,
        stencil > 0 ? LOCAL_GL_DEPTH_STENCIL_ATTACHMENT
                    : LOCAL_GL_DEPTH_ATTACHMENT,
        LOCAL_GL_TEXTURE_2D, mStereoDepthTex, 0);
    mStereoDepthSize = aSize;
    mStereoDepthFormat = format;
  }
  gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, mStereoDepthFB);
  const TimeStamp formatted = TimeStamp::Now();
  gl->fBlitFramebuffer(0, 0, aSize.width, aSize.height, 0, 0, aSize.width,
                       aSize.height, LOCAL_GL_DEPTH_BUFFER_BIT,
                       LOCAL_GL_NEAREST);
  const TimeStamp resolved = TimeStamp::Now();
  gfx::IntSize picture = aSize;
  if (card) {
    if (mStereoReduceFor != aSize) {
      for (auto& level : mStereoReduceLevels) {
        gl->fDeleteFramebuffers(1, &level.fb);
        gl->fDeleteTextures(1, &level.tex);
      }
      mStereoReduceLevels.clear();
      gfx::IntSize size = aSize;
      do {
        size = gfx::IntSize((size.width + 7) / 8, (size.height + 7) / 8);
        StereoReduceLevel level;
        level.size = size;
        level.tex = gl->CreateTexture();
        gl->fBindTexture(LOCAL_GL_TEXTURE_2D, level.tex);
        gl->fTexStorage2D(LOCAL_GL_TEXTURE_2D, 1, LOCAL_GL_RGBA32F,
                          size.width, size.height);
        gl->fTexParameteri(LOCAL_GL_TEXTURE_2D, LOCAL_GL_TEXTURE_MIN_FILTER,
                           LOCAL_GL_NEAREST);
        gl->fTexParameteri(LOCAL_GL_TEXTURE_2D, LOCAL_GL_TEXTURE_MAG_FILTER,
                           LOCAL_GL_NEAREST);
        level.fb = gl->CreateFramebuffer();
        gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, level.fb);
        gl->fFramebufferTexture2D(LOCAL_GL_DRAW_FRAMEBUFFER,
                                  LOCAL_GL_COLOR_ATTACHMENT0,
                                  LOCAL_GL_TEXTURE_2D, level.tex, 0);
        mStereoReduceLevels.push_back(level);
      } while (size.width > 16 || size.height > 16);
      mStereoReduceFor = aSize;
    }
    if (mStereoReduceVAO) {
      gl->fBindVertexArray(mStereoReduceVAO);
    }
    GLuint source = mStereoDepthTex;
    gfx::IntSize sourceSize = aSize;
    for (size_t i = 0; i < mStereoReduceLevels.size(); i++) {
      const auto& level = mStereoReduceLevels[i];
      const int program = i == 0 ? 0 : 1;
      gl->fUseProgram(mStereoReduceProgram[program]);
      gl->fUniform2i(mStereoReduceSrcSize[program], sourceSize.width,
                     sourceSize.height);
      gl->fBindTexture(LOCAL_GL_TEXTURE_2D, source);
      gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, level.fb);
      gl->fViewport(0, 0, level.size.width, level.size.height);
      gl->fDrawArrays(LOCAL_GL_TRIANGLES, 0, 3);
      source = level.tex;
      sourceSize = level.size;
    }
    picture = sourceSize;
    gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER,
                         mStereoReduceLevels.back().fb);
  } else {
    gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, mStereoDepthFB);
  }
  const size_t bytes = size_t(picture.width) * size_t(picture.height) *
                       (card ? 4 * sizeof(float) : sizeof(float));
  const TimeStamp reduced = TimeStamp::Now();
  {
    const gl::ScopedPackState pack(gl);
    if (!slot->pbo) {
      gl->fGenBuffers(1, &slot->pbo);
    }
    gl->fBindBuffer(LOCAL_GL_PIXEL_PACK_BUFFER, slot->pbo);
    if (slot->pboBytes < bytes) {
      gl->fBufferData(LOCAL_GL_PIXEL_PACK_BUFFER, bytes, nullptr,
                      LOCAL_GL_STREAM_READ);
      slot->pboBytes = bytes;
    }
    if (card) {
      gl->fReadPixels(0, 0, picture.width, picture.height, LOCAL_GL_RGBA,
                      LOCAL_GL_FLOAT, nullptr);
    } else {
      gl->fReadPixels(0, 0, picture.width, picture.height,
                      LOCAL_GL_DEPTH_COMPONENT, LOCAL_GL_FLOAT, nullptr);
    }
    gl->fBindBuffer(LOCAL_GL_PIXEL_PACK_BUFFER, 0);
  }
  const GLsync fence =
      gl->fFenceSync(LOCAL_GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  if (const GLenum error = errorScope.GetError()) {
    if (fence) {
      gl->fDeleteSync(fence);
    }
    MOZ_LOG(gWebGLStereoLog, LogLevel::Debug,
            ("scene read: framebuffer %u (%dx%d, depth %d bits, stencil %d, "
             "format 0x%x): error 0x%x",
             aFB, aSize.width, aSize.height, bits, stencil, format, error));
    mStereoReadError = error;
    return false;
  }
  const GLuint pbo = slot->pbo;
  const size_t pboBytes = slot->pboBytes;
  *slot = aFor;
  slot->pbo = pbo;
  slot->pboBytes = pboBytes;
  slot->fence = fence;
  slot->flushed = false;
  slot->serial = ++mStereoReadSerial;
  slot->picture = picture;
  slot->wholeDepth = !card;
  slot->issued = start;
  const double ms = (TimeStamp::Now() - start).ToMilliseconds();
  MOZ_LOG(gWebGLStereoLog, LogLevel::Debug,
          ("scene read %u issued at present %u: %s %dx%d -> %dx%d in %.3f ms "
           "(state %.3f, format and target %.3f, resolve %.3f, reduction "
           "%.3f, read and fence %.3f)",
           slot->serial, slot->present,
           aFor.pageFB ? "the page's framebuffer" : "the canvas", aSize.width,
           aSize.height, picture.width, picture.height, ms,
           (saved - start).ToMilliseconds(),
           (formatted - saved).ToMilliseconds(),
           (resolved - formatted).ToMilliseconds(),
           (reduced - resolved).ToMilliseconds(),
           (TimeStamp::Now() - reduced).ToMilliseconds()));
  return true;
}

// The answers that have come back, looked at without waiting: fences signal
// in the order they were put, so the first that has not signalled ends the
// look. The camera route takes the newest frame whose last read has come
// back, all of that frame's reads joined (nearest of all, farthest of all);
// the immersive session takes its newest read. Older answers go without
// being looked at.
void WebGLContext::TakeStereoDepthReads(const StereoTakeAt aAt) {
  std::array<StereoDepthRead*, std::tuple_size<decltype(mStereoDepthReads)>::value>
      order = {};
  size_t pending = 0;
  for (auto& read : mStereoDepthReads) {
    if (read.fence) {
      order[pending++] = &read;
    }
  }
  if (!pending) {
    return;
  }
  const TimeStamp start = TimeStamp::Now();
  std::sort(order.begin(), order.begin() + pending,
            [](const StereoDepthRead* aA, const StereoDepthRead* aB) {
              return aA->serial < aB->serial;
            });
  const auto release = [&](StereoDepthRead& aRead) {
    gl->fDeleteSync(aRead.fence);
    aRead.fence = nullptr;
  };
  size_t signalled = 0;
  for (; signalled < pending; signalled++) {
    auto& read = *order[signalled];
    const GLenum status = gl->fClientWaitSync(
        read.fence, read.flushed ? 0 : LOCAL_GL_SYNC_FLUSH_COMMANDS_BIT, 0);
    read.flushed = true;
    if (status == LOCAL_GL_TIMEOUT_EXPIRED) {
      break;
    }
    if (status == LOCAL_GL_WAIT_FAILED) {
      read.discard = true;
    }
  }
  // What each route takes: the flat session's newest read; the camera
  // route's newest frame whose last read is among those that came back.
  StereoDepthRead* flat = nullptr;
  uint32_t frame = 0;
  for (size_t i = 0; i < signalled; i++) {
    auto& read = *order[i];
    if (read.discard) {
      continue;
    }
    if (read.route == StereoRoute::Flat) {
      flat = &read;
    } else if (read.last) {
      frame = read.present;
    }
  }
  const auto map = [&](const StereoDepthRead& aRead, float* aNearest,
                       float* aFarthest, float* aMost) {
    const size_t bytes =
        size_t(aRead.picture.width) * size_t(aRead.picture.height) *
        (aRead.wholeDepth ? sizeof(float) : 4 * sizeof(float));
    bool mapped = false;
    gl::GLContext::LocalErrorScope errorScope(*gl);
    const GLuint was = gl->GetIntAs<GLuint>(LOCAL_GL_PIXEL_PACK_BUFFER_BINDING);
    gl->fBindBuffer(LOCAL_GL_PIXEL_PACK_BUFFER, aRead.pbo);
    const auto* data = static_cast<const float*>(gl->fMapBufferRange(
        LOCAL_GL_PIXEL_PACK_BUFFER, 0, bytes, LOCAL_GL_MAP_READ_BIT));
    if (data) {
      mapped = true;
      if (aRead.wholeDepth) {
        for (size_t j = 0; j < bytes / sizeof(float); j++) {
          const float d = data[j];
          *aMost = std::max(*aMost, d);
          if (d < 1.0f) {
            *aNearest = std::min(*aNearest, d);
            *aFarthest = std::max(*aFarthest, d);
          }
        }
      } else {
        for (size_t j = 0; j < bytes / sizeof(float); j += 4) {
          *aNearest = std::min(*aNearest, data[j]);
          *aFarthest = std::max(*aFarthest, data[j + 1]);
          *aMost = std::max(*aMost, data[j + 2]);
        }
      }
      gl->fUnmapBuffer(LOCAL_GL_PIXEL_PACK_BUFFER);
    }
    gl->fBindBuffer(LOCAL_GL_PIXEL_PACK_BUFFER, was);
    return !errorScope.GetError() && mapped;
  };
  bool taken = false;
  float nearest = 2.0f, farthest = -1.0f, most = -1.0f;
  bool mapped = true;
  StereoDepthRead last;
  uint32_t joined = 0;
  for (size_t i = 0; i < signalled; i++) {
    auto& read = *order[i];
    if (read.route == StereoRoute::Flat) {
      if (&read == flat) {
        float n = 2.0f, f = -1.0f, m = -1.0f;
        const bool ok = map(read, &n, &f, &m);
        const StereoDepthRead answer = read;
        release(read);
        if (ok) {
          const double ms = (TimeStamp::Now() - start).ToMilliseconds();
          mStereoTaken++;
          mStereoAtDraw += aAt == StereoTakeAt::Draw ? 1 : 0;
          mStereoTakeMs += ms;
          mStereoTakeMsMost = std::max(mStereoTakeMsMost, ms);
          ApplyStereoDepthRead(answer, n, f, m, n < 1.0f, aAt, ms);
        } else {
          mStereoDropped++;
        }
      } else {
        release(read);
        mStereoDropped++;
      }
      continue;
    }
    if (read.discard || !frame || read.present < frame) {
      // Discarded, or of a frame older than the one taken.
      release(read);
      mStereoDropped++;
      continue;
    }
    if (read.present > frame) {
      // Of a frame still being drawn or whose last read has not come back:
      // kept for a later look.
      continue;
    }
    float n = 2.0f, f = -1.0f, m = -1.0f;
    mapped = map(read, &n, &f, &m) && mapped;
    MOZ_LOG(gWebGLStereoLog, LogLevel::Debug,
            ("scene read %u of present %u, issued %s after %u draws with "
             "depth: nearest %.7f farthest %.7f most %.7f",
             read.serial, read.present,
             read.clearMask ? "before a clear of the canvas's depth"
                            : "at the present",
             read.draws, n, f, m));
    nearest = std::min(nearest, n);
    farthest = std::max(farthest, f);
    most = std::max(most, m);
    joined++;
    if (read.last) {
      last = read;
      taken = true;
    }
    release(read);
  }
  if (taken) {
    if (!mapped) {
      mStereoDropped++;
      return;
    }
    const double ms = (TimeStamp::Now() - start).ToMilliseconds();
    mStereoTaken++;
    mStereoAtDraw += aAt == StereoTakeAt::Draw ? 1 : 0;
    mStereoAtTimer += aAt == StereoTakeAt::Timer ? 1 : 0;
    mStereoTakeMs += ms;
    mStereoTakeMsMost = std::max(mStereoTakeMsMost, ms);
    last.joined = joined;
    ApplyStereoDepthRead(last, nearest, farthest, most, nearest < 1.0f, aAt,
                         ms);
  }
}

// An answer: the camera route fits its cameras to it (FitStereoToDepth); the
// immersive session's distances are decoded with the depth terms of its own
// projection, the far plane counting as infinity.
void WebGLContext::ApplyStereoDepthRead(const StereoDepthRead& aRead,
                                        const float aNearest,
                                        const float aFarthest,
                                        const float aMost, const bool aThing,
                                        const StereoTakeAt aAt,
                                        const double aTakeMs) {
  // Frames drawn before the answer was in: at a present the frame being
  // presented and at a draw the frame being drawn count; between frames
  // (the timer) none is drawn yet.
  const uint32_t frames = mStereoPresentSerial - aRead.present +
                          (aAt == StereoTakeAt::Present ? 2
                           : aAt == StereoTakeAt::Draw  ? 1
                                                        : 0);
  mStereoLagFrames += frames;
  mStereoLagMost = std::max(mStereoLagMost, frames);
  const char* const where = aAt == StereoTakeAt::Present ? "a present"
                            : aAt == StereoTakeAt::Draw  ? "a frame's first draw"
                                                         : "the timer, between frames";
  if (aRead.route == StereoRoute::Flat) {
    float nearest = 0.0f, farthest = 0.0f;
    bool read = aThing;
    if (read) {
      webgl::StereoCamera camera;
      camera.depthA = aRead.depthA;
      camera.depthNumerator = aRead.depthNumerator;
      nearest =
          webgl::StereoCameraDistance(camera, std::max(aNearest, 0.0f));
      farthest = aMost >= 1.0f ? std::numeric_limits<float>::infinity()
                               : webgl::StereoCameraDistance(camera, aFarthest);
      read = nearest > 0.0f && farthest >= nearest;
    }
    const auto state = read ? webgl::StereoSceneState::Read
                            : webgl::StereoSceneState::FarPlaneOnly;
    const bool changed =
        state != mSceneState ||
        (read && (nearest != mSceneNearest || farthest != mSceneFarthest));
    mSceneState = state;
    if (read) {
      mSceneNearest = nearest;
      mSceneFarthest = farthest;
    }
    MOZ_LOG(gWebGLStereoLog,
            changed || aRead.frame <= 4 ? LogLevel::Info : LogLevel::Verbose,
            ("scene (flat session): frame %u, state %d, nearest pixel %.4f m, "
             "farthest pixel %.4f m%s; read %u taken %u frames later at %s; "
             "take %.3f ms",
             aRead.frame, int(state), double(mSceneNearest),
             double(mSceneFarthest),
             aRead.pageFB ? " (the page's framebuffer)" : "", aRead.serial,
             frames, where, aTakeMs));
    return;
  }
  if (!mStereoCamera) {
    return;
  }
  // The frame on screen's own depth (LookAtStereoStill), when this answer is
  // its: its own read, or that of the frame whose picture it repeats.
  auto& still = mStereoStill;
  const bool forStill = still.present && !still.answered &&
                        still.answerFrom == aRead.present;
  if (!aThing) {
    mSceneState = webgl::StereoSceneState::FarPlaneOnly;
    mStereoAnswerPresent = 0;
    if (forStill) {
      still.answered = true;
      still.empty = true;
      still.answeredAt = TimeStamp::Now();
    }
    MOZ_LOG(gWebGLStereoLog, LogLevel::Debug,
            ("scene fit: no scene in the depth buffer (%s), read %u taken %u "
             "frames later at %s; take %.3f ms",
             aRead.pageFB ? "the page's framebuffer" : "the canvas",
             aRead.serial, frames, where, aTakeMs));
    if (++mStereoSceneMisses >= 4) {
      SaySceneUnreadable(
          "it holds no scene, only the far plane, in the frames looked at");
    }
    return;
  }
  mStereoSceneMisses = 0;
  if (mSceneState != webgl::StereoSceneState::Waiting) {
    mSceneState = webgl::StereoSceneState::Read;
  }
  const double a = mStereoFitA, b = mStereoFitB;
  const bool was = mStereoFitted;
  const uint8_t kindsWere = mStereoFitKinds;
  mStereoFitNear = std::max(aNearest, 0.0f);
  mStereoFitFar = aRead.farEnd >= 0.0f ? aRead.farEnd : aFarthest;
  mSceneNearest = mStereoFitNear;
  mSceneFarthest = mStereoFitFar;
  mStereoFitKinds = aRead.kinds ? aRead.kinds : 3;
  FitStereoToDepth();
  mStereoAnswerPresent = aRead.present;
  mStereoAnswerNear = mStereoFitNear;
  mStereoAnswerFar = mStereoFitFar;
  if (forStill) {
    still.answered = true;
    still.nearest = mStereoFitNear;
    still.farthest = mStereoFitFar;
    still.answeredAt = TimeStamp::Now();
  }
  if (kindsWere != mStereoFitKinds) {
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("scene fit: made for %s cameras now (read %u of present %u); "
             "a camera of another kind draws its frame with the views "
             "together until that frame is read",
             mStereoFitKinds == 1   ? "perspective"
             : mStereoFitKinds == 2 ? "orthographic"
                                    : "perspective and orthographic",
             aRead.serial, aRead.present));
  }
  const bool changed = !was || a != mStereoFitA || b != mStereoFitB;
  MOZ_LOG(gWebGLStereoLog, changed ? LogLevel::Info : LogLevel::Debug,
          ("scene fit: nearest d %.7f farthest d %.7f%s -> parallax %.6f d "
           "%+.6f of the width (limits sunk %.1f px popped %.1f px, view ratio "
           "%.3f); read %u of %s at present %u (%u read%s joined), %dx%d%s, "
           "taken %u frames later at %s; take %.3f ms",
           mStereoFitNear, mStereoFitFar,
           aRead.farEnd >= 0.0f ? " (the far plane: a background)" : "",
           mStereoFitA, mStereoFitB, mStereoSunkPx, mStereoPoppedPx,
           mStereoViewRatio, aRead.serial,
           aRead.pageFB ? "the page's framebuffer" : "the canvas",
           aRead.present, aRead.joined, aRead.joined == 1 ? "" : "s",
           aRead.picture.width, aRead.picture.height,
           aRead.wholeDepth ? " (the whole depth)" : " pairs", frames, where,
           aTakeMs));
  if (mStereoTaken % 20 == 0) {
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("scene reads: %u issued (mean %.3f ms, most %.3f ms), %u taken "
             "(mean %.3f ms, most %.3f ms; %u at a first draw, %u between "
             "frames; %.2f frames later on the mean, most %u), %u not issued "
             "while three were on their way, %u dropped",
             mStereoIssued, mStereoIssueMs / std::max(mStereoIssued, 1u),
             mStereoIssueMsMost, mStereoTaken,
             mStereoTakeMs / std::max(mStereoTaken, 1u), mStereoTakeMsMost,
             mStereoAtDraw, mStereoAtTimer,
             double(mStereoLagFrames) / std::max(mStereoTaken, 1u),
             mStereoLagMost, mStereoBusy, mStereoDropped));
  }
}

// The fit in the depth buffer's terms (row 1207, decision 2): the nearest
// thing at the popped limit, the farthest at the sunk limit, as shares of the
// view's width (limit / 1920 * view ratio), P(d) = a d + b with u = -d in
// webgl::FitStereoToLimits.
void WebGLContext::FitStereoToDepth() {
  const double ratio = mStereoViewRatio;
  const double sunk = mStereoSunkPx / 1920.0 * ratio;
  const double popped = mStereoPoppedPx / 1920.0 * ratio;
  const auto fit = webgl::FitStereoToLimits(-double(mStereoFitNear),
                                            -double(mStereoFitFar), sunk,
                                            popped);
  mStereoFitA = fit.eyes;
  mStereoFitB = fit.eyes * fit.plane;
  mStereoFitted = true;
}

// A plane that stays the camera's own because the depth buffer cannot be read
// is said on the page's web console, once for the canvas, with the reason:
// the page's scene then sits at webgl.stereo-camera.convergence times the
// camera's near distance, not at the scene's own plane.
void WebGLContext::SaySceneUnreadable(const char* const aReason) {
  if (mStereoSceneSaid) {
    return;
  }
  mStereoSceneSaid = true;
  MOZ_LOG(gWebGLStereoLog, LogLevel::Warning,
          ("scene plane: the depth buffer cannot be read: %s", aReason));
  GenerateWarning(
      "Stereo camera: the depth buffer cannot be read, so the zero-parallax "
      "plane stays at %.1f times the camera's near distance instead of "
      "following the scene: %s.",
      StaticPrefs::webgl_stereo_camera_convergence(), aReason);
}

// Once for each framebuffer and projection (WebGLContext.h).
void WebGLContext::NoteStereoCameraTarget(const char* const aWhere,
                                          const GLuint aFB, const int aWidth,
                                          const int aHeight) {
  if (!mActiveProgramLinkInfo || mStereoTargetsSaid.size() >= 32 ||
      !MOZ_LOG_TEST(gWebGLStereoLog, LogLevel::Debug)) {
    return;
  }
  const auto& cameras = mActiveProgramLinkInfo->stereoCameras;
  if (cameras.empty()) {
    return;
  }
  const auto& m = cameras.begin()->second.mono;
  const std::pair<GLuint, float> key(aFB, m[0]);
  if (std::find(mStereoTargetsSaid.begin(), mStereoTargetsSaid.end(), key) !=
      mStereoTargetsSaid.end()) {
    return;
  }
  mStereoTargetsSaid.push_back(key);
  MOZ_LOG(gWebGLStereoLog, LogLevel::Debug,
          ("camera target: %s camera (m0 %.4g m5 %.4g m10 %.4g m14 %.4g) "
           "draws into %s, framebuffer %u (%dx%d), depth test %s",
           cameras.begin()->second.orthographic ? "an orthographic"
                                                 : "a perspective",
           m[0], m[5], m[10], m[14], aWhere, aFB, aWidth, aHeight,
           mDepthTestEnabled ? "on" : "off"));
}

// Before the page clears the canvas's depth in a frame in which recognised
// cameras drew into it with depth (Onshape draws its model, then clears the
// depth and draws small items over it): the depth as they left it is read
// then, and joined to the frame's other reads at its present.
void WebGLContext::ReadStereoSceneAtClear(const GLbitfield aMask) {
  mStereoFrame.drawing = true;
  if (aMask & LOCAL_GL_COLOR_BUFFER_BIT) {
    // A new picture (Onshape draws two in a frame): the present keeps the
    // newest read of the frame.
    mStereoFrame.overScene = false;
    mStereoFrame.canvasDepthThisPicture = 0;
    mStereoPictureDigest = 0;
    if (aMask & LOCAL_GL_DEPTH_BUFFER_BIT) {
      mStereoFrame.canvasDepthSinceClear = 0;
    }
    return;
  }
  const uint32_t draws = mStereoFrame.canvasDepthSinceClear;
  mStereoFrame.canvasDepthSinceClear = 0;
  if (draws && mStereoCamera) {
    mStereoFrame.overScene = true;
  }
  if (!draws || !mStereoCamera ||
      !StaticPrefs::webgl_stereo_camera_scene_plane() || !mDefaultFB ||
      !(mOptions.depth && mDefaultFB->HasDepth())) {
    return;
  }
  // Due as at a present: the first four presents, a picture whose matrices
  // differ from the one read last, another target.
  if (mStereoPresents >= 4 && mStereoPictureDigest == mStereoReadPictureDigest &&
      mStereoReadTarget == mDefaultFB->mFB) {
    return;
  }
  StereoDepthRead read;
  read.route = StereoRoute::Camera;
  read.present = mStereoPresentSerial + 1;
  read.last = false;
  read.clearMask = aMask;
  read.draws = draws;
  read.kinds = mStereoFrame.DominantKind();
  if (IssueStereoDepthRead(mDefaultFB->mFB, mDefaultFB->mSize, read)) {
    mStereoFrame.clearReads++;
    mStereoReadPictureDigest = mStereoPictureDigest;
  } else {
    mStereoFrame.clearReadMissed = true;
  }
}

// The camera route at a present (webgl.stereo-camera.scene-plane): the target
// is the one this frame's recognised cameras drew into with depth, the canvas
// when they drew into it, else the page's framebuffer drawn per eye that they
// drew into most, never one kept from an earlier frame (row 1207, decision 2).
// Its depth is read at the first four presents and then at the present of
// every frame whose matrices or target differ from those of the frame read
// last (a zoom, a pan, a turn, a fit to the view, another camera); the answer
// comes back later (decision 1) and every camera takes it from the frame it
// is taken in. A frame in which a perspective camera drew into the target
// without depth before the scene has a background the depth buffer cannot
// show: the fit's far end is then the far plane, as on the immersive route, so
// it stands at the sunk limit. Where the page cleared the canvas's depth after
// its scene, the read made before that clear is the frame's
// (ReadStereoSceneAtClear).
void WebGLContext::ReadStereoSceneAtPresent() {
  // A frame the page drew: the canvas no longer waits for it.
  if (mSceneState == webgl::StereoSceneState::Waiting) {
    mSceneState = webgl::StereoSceneState::Read;
  }
  TakeStereoDepthReads(StereoTakeAt::Present);
  mStereoPresentSerial++;
  // Reads before a clear in an earlier frame that was never completed.
  for (auto& read : mStereoDepthReads) {
    if (read.fence && read.route == StereoRoute::Camera && !read.last &&
        read.present < mStereoPresentSerial) {
      read.discard = true;
    }
  }
  const uint64_t digest = mStereoFrameDigest;
  mStereoFrameDigest = 0;
  const StereoFrame frame = std::move(mStereoFrame);
  mStereoFrame = StereoFrame();
  // This frame replaces the one on screen (LookAtStereoStill).
  mStereoStill = StereoStill();
  if (!StaticPrefs::webgl_stereo_camera_scene_plane() || !mDefaultFB) {
    return;
  }
  // Whose answer is this frame's depth, noted at every way out below: its own
  // read, the read of the frame whose picture it repeats, kStereoNotRead when
  // its picture was due and no read could be issued, 0 when it has nothing to
  // read.
  uint32_t answerFrom = 0;
  auto noteStill =
      MakeScopeExit([&]() { NoteStereoStill(frame, answerFrom); });
  MOZ_LOG(gWebGLStereoLog, LogLevel::Verbose,
          ("frame: cameras drew %u times into the canvas with depth, %u "
           "without, %u over the scene after a clear of its depth (read "
           "before %u clears), into %zu framebuffers of the page per eye, %u "
           "times into other framebuffers (one view); without depth %u "
           "perspective and %u orthographic",
           frame.canvasDepthDraws, frame.canvasFlatDraws, frame.overSceneDraws,
           frame.clearReads, frame.targets.size(), frame.otherDraws,
           frame.perspectiveNoDepth, frame.orthographicNoDepth));
  const bool background = frame.perspectiveNoDepth > 0;
  if (background && !mStereoBackgroundSaid) {
    mStereoBackgroundSaid = true;
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("scene fit: a perspective camera draws without depth (a "
             "background): the fit's far end is the far plane in the frames "
             "that have one, and such draws stand at it"));
  }
  const bool canvasDepth = mOptions.depth && mDefaultFB->HasDepth();
  GLuint fb = 0;
  gfx::IntSize size;
  bool pageFB = false;
  if (frame.canvasDepthDraws && canvasDepth) {
    fb = mDefaultFB->mFB;
    size = mDefaultFB->mSize;
  } else if (!frame.targets.empty()) {
    const auto& target = *std::max_element(
        frame.targets.begin(), frame.targets.end(),
        [](const StereoFrameTarget& aA, const StereoFrameTarget& aB) {
          return aA.draws < aB.draws;
        });
    if (gl->fIsFramebuffer(target.fb)) {
      fb = target.fb;
      size = target.size;
      pageFB = true;
    }
  } else if ((frame.canvasDepthDraws || frame.canvasFlatDraws) &&
             !canvasDepth) {
    mSceneState = webgl::StereoSceneState::NoDepthBuffer;
    SaySceneUnreadable(
        "the canvas has no depth buffer (it was created with depth: false) "
        "and the page draws into no framebuffer of its own");
    return;
  }
  // The reads made before this frame's clears of the canvas's depth: they
  // belong to the canvas, and to a frame that is read.
  StereoDepthRead* lastClearRead = nullptr;
  const auto dropClearReads = [&]() {
    for (auto& read : mStereoDepthReads) {
      if (read.fence && read.route == StereoRoute::Camera && !read.last) {
        read.discard = true;
      }
    }
  };
  for (auto& read : mStereoDepthReads) {
    if (read.fence && read.route == StereoRoute::Camera && !read.last &&
        !read.discard && read.present == mStereoPresentSerial &&
        (!lastClearRead || read.serial > lastClearRead->serial)) {
      lastClearRead = &read;
    }
  }
  if (!fb) {
    dropClearReads();
    return;
  }
  if (!pageFB && !frame.canvasDepthSinceClear &&
      (lastClearRead || frame.overScene)) {
    // The page cleared the canvas's depth after its scene: the newest read
    // made before such a clear is the frame's (it was due then), the older
    // ones go; with none (the picture was read already), nothing is read.
    mStereoPresents++;
    if (lastClearRead) {
      lastClearRead->last = true;
      lastClearRead->farEnd = background ? mDepthRangeFar : -1.0f;
      lastClearRead->frame = mStereoPresents;
      mStereoReadDigest = digest;
      mStereoReadTarget = fb;
      mStereoLastReadPresent = mStereoPresentSerial;
      answerFrom = mStereoPresentSerial;
    } else {
      answerFrom =
          frame.clearReadMissed ? kStereoNotRead : mStereoLastReadPresent;
    }
    dropClearReads();
    return;
  }
  const bool due = mStereoPresents < 4 || digest != mStereoReadDigest ||
                   fb != mStereoReadTarget;
  mStereoPresents++;
  if (!due || pageFB) {
    dropClearReads();
  }
  if (!due) {
    answerFrom = mStereoLastReadPresent;
    return;
  }
  StereoDepthRead read;
  read.route = StereoRoute::Camera;
  read.present = mStereoPresentSerial;
  read.frame = mStereoPresents;
  read.farEnd = background ? mDepthRangeFar : -1.0f;
  read.pageFB = pageFB;
  read.last = true;
  read.draws = pageFB ? 0 : frame.canvasDepthSinceClear;
  read.kinds = frame.DominantKind();
  answerFrom = kStereoNotRead;
  if (IssueStereoDepthRead(fb, size, read)) {
    mStereoReadDigest = digest;
    mStereoReadTarget = fb;
    mStereoLastReadPresent = mStereoPresentSerial;
    answerFrom = mStereoPresentSerial;
  } else {
    // Not issued (no slot free, or an error): the frame's earlier reads
    // cannot be joined to its last.
    dropClearReads();
  }
  if (mStereoReadError) {
    mSceneState = webgl::StereoSceneState::Unreadable;
    char reason[96];
    SprintfLiteral(reason, "reading it failed with GL error 0x%x",
                   mStereoReadError);
    SaySceneUnreadable(reason);
  }
}

// A frame left on screen (row 1207, continuation 3). A page that draws only
// when something changes (Onshape, three.js on demand) leaves its last frame
// on screen; drawn before its own answer was in, it was drawn with the fit of
// an earlier frame (a jump of its camera, the end of a turn, a first frame),
// and stays that way until the page draws again. So each frame keeps the
// parallax its scene was drawn with (NoteStereoDrawn); the answers are looked
// at between frames on a short timer of the context's own (LookAtStereoStill,
// part 1); when the answer of the frame on screen puts either of its ends more
// than half an output pixel from where it was drawn, the page is given the
// signal a real change of its window gives, once (part 2); and a frame outside
// the person's limits that gets no new picture is presented again with the
// left eye's picture in both eyes until the page draws (part 3).

// What the frame's scene is drawn with, at each draw of a recognised camera
// with depth into the canvas or into a framebuffer drawn per eye
// (StereoEyeMatrix): the draws by kind, and at the first of them the fit in
// force with the kind it was made for (a camera of the other kind draws with
// the views together, part 4); before the first answer, a perspective camera
// has the limits' default x' = x + s (w - C) for each eye
// (webgl::StereoCameraEye), whose parallax is sep (1 - C / w) of the view's
// width, with 1 / w = (2 d - 1 - depthA) / depthNumerator
// (webgl::StereoCameraDistance), and an orthographic one the page's own view.
// NoteStereoStill takes the parallax of the kind that drew most of it.
void WebGLContext::NoteStereoDrawn(const uint8_t aKinds, const bool aCanvas) {
  auto& frame = mStereoFrame;
  // A scene drawn into a framebuffer drawn per eye: the timer takes no answer
  // for a short while (kStereoPassMs), so that no fit changes between the
  // passes of one frame; a pass no draw into the canvas follows (Onshape
  // draws such passes between frames) is not a frame being drawn.
  if (!aCanvas) {
    frame.passAt = TimeStamp::Now();
  }
  // A program with cameras of both kinds counts as perspective.
  auto& draws = aCanvas ? frame.canvasSceneDraws : frame.targetSceneDraws;
  draws[(aKinds & 1) ? 0 : 1]++;
  if (!frame.drawnSet) {
    frame.drawnSet = true;
    frame.drawnFitted = mStereoFitted;
    frame.drawnFitKinds = mStereoFitKinds;
    frame.drawnA = mStereoFitA;
    frame.drawnB = mStereoFitB;
  }
  if (mStereoFitted || !(aKinds & 1) || frame.defaultKnown) {
    return;
  }
  const auto& camera = mStereoUploadedPerspective;
  if (!camera.set || camera.depthNumerator == 0.0f) {
    return;
  }
  const double separation = mStereoSeparation;
  const double c = camera.convergence;
  const double numerator = camera.depthNumerator;
  frame.defaultKnown = true;
  frame.defaultA = -2.0 * separation * c / numerator;
  frame.defaultB = separation * (1.0 + c * (1.0 + camera.depthA) / numerator);
}

double WebGLContext::StereoHalfPixel() const {
  const double width = mStereoOutputWidth ? double(mStereoOutputWidth) : 1920.0;
  return 0.5 * double(mStereoViewRatio) / width;
}

// The frame just presented is the one on screen now: what its scene was drawn
// with and whose answer is its depth (ReadStereoSceneAtPresent). A frame that
// drew no recognised camera with depth, or that has nothing to read, has
// nothing to look after.
void WebGLContext::NoteStereoStill(const StereoFrame& aFrame,
                                   const uint32_t aAnswerFrom) {
  const TimeStamp now = TimeStamp::Now();
  const bool first = mStereoLastPresentAt.IsNull();
  const double interval =
      first ? 1e9 : (now - mStereoLastPresentAt).ToMilliseconds();
  // A page shows a rhythm from its third frame on (an engine presents a frame
  // or two while it loads, then starts its loop).
  const bool early = mStereoPresentsSeen < 2;
  mStereoPresentsSeen++;
  mStereoLastPresentAt = now;
  // The page's last intervals between presents while it draws (a second or
  // more starts again).
  if (interval >= kStereoDrawingByItselfMs) {
    mStereoIntervals = {};
  } else {
    std::rotate(mStereoIntervals.rbegin(), mStereoIntervals.rbegin() + 1,
                mStereoIntervals.rend());
    mStereoIntervals[0] = interval;
  }
  double drawingWait =
      interval < kStereoDrawingByItselfMs
          ? 2.0 * *std::max_element(mStereoIntervals.begin(),
                                    mStereoIntervals.end())
          : 0.0;
  // Presented while the person interacts with the page: drawn by itself in
  // answer to that input (the first frame of a turn after a pause included).
  if (mStereoInteracting) {
    drawingWait = std::max(drawingWait, kStereoInteractingWaitMs);
  }
  // The page's first two frames: whether it draws by itself is not known yet
  // (an engine's loop presents its next frame well within this).
  if (early) {
    drawingWait = std::max(drawingWait, kStereoFirstFrameWaitMs);
  }
  if (!aFrame.drawnSet || !aAnswerFrom || mStereoLimitShare <= 0.0f) {
    return;
  }
  auto& still = mStereoStill;
  still.present = mStereoPresentSerial;
  still.at = now;
  still.drawingWait = drawingWait;
  // The parallax its scene was drawn with: that of the kind of camera that
  // drew most of it.
  const uint8_t dominant = aFrame.DominantKind();
  still.known = true;
  if (aFrame.drawnFitted) {
    still.together = !(aFrame.drawnFitKinds & dominant);
    if (!still.together) {
      still.a = aFrame.drawnA;
      still.b = aFrame.drawnB;
    }
  } else if (dominant == 2) {
    still.together = true;
  } else if (aFrame.defaultKnown) {
    still.a = aFrame.defaultA;
    still.b = aFrame.defaultB;
  } else {
    still.known = false;
  }
  still.answerFrom = aAnswerFrom;
  if (aAnswerFrom != kStereoNotRead && aAnswerFrom == mStereoAnswerPresent) {
    // It repeats the picture read last, whose answer is in.
    still.answered = true;
    still.nearest = mStereoAnswerNear;
    still.farthest = mStereoAnswerFar;
    still.answeredAt = now;
  }
  EnsureStereoLook();
}

// Part 1: the context's own timer, as WebGL polls its sync objects
// (EnsurePollPendingSyncs_Pending), on the thread the context lives on; it is
// set only while a frame on screen waits for its answer or for what follows
// it, and never runs while nothing is pending.
void WebGLContext::EnsureStereoLook() {
  if (mStereoLook) {
    return;
  }
  mStereoLook = NS_NewRunnableFunction(
      "WebGLContext::LookAtStereoStill", [weak = WeakPtr{this}]() {
        if (const auto strong = RefPtr{weak.get()}) {
          strong->mStereoLook = nullptr;
          strong->LookAtStereoStill();
        }
      });
  if (const auto eventTarget = GetCurrentSerialEventTarget()) {
    eventTarget->DelayedDispatch(do_AddRef(mStereoLook), kStereoLookMs);
  } else {
    mStereoLook = nullptr;
    NS_WARNING("[EnsureStereoLook] GetCurrentSerialEventTarget() -> nullptr");
  }
}

void WebGLContext::LookAtStereoStill() {
  const FuncScope funcScope(*this, "<stereoLook>");
  if (IsContextLost() || !mStereoCamera) {
    return;
  }
  // A frame being drawn for the canvas is drawn with one fit: nothing is
  // taken until its present, which looks again.
  const TimeStamp now = TimeStamp::Now();
  if (mStereoFrame.drawing) {
    if (mStereoStill.present && !mStereoStill.done &&
        (now - mStereoLastPresentAt).ToMilliseconds() < kStereoLookBoundMs) {
      EnsureStereoLook();
    }
    return;
  }
  const gl::GLContext::TlsScope inTls(gl);
  const auto anyPending = [&]() {
    return std::any_of(mStereoDepthReads.begin(), mStereoDepthReads.end(),
                       [](const StereoDepthRead& aRead) {
                         return aRead.fence &&
                                aRead.route == StereoRoute::Camera;
                       });
  };
  bool pending = anyPending();
  const bool passing =
      !mStereoFrame.passAt.IsNull() &&
      (now - mStereoFrame.passAt).ToMilliseconds() < kStereoPassMs;
  if (pending && !passing) {
    // The zero-time check of a frame's first draw (TakeStereoDepthReads).
    TakeStereoDepthReads(StereoTakeAt::Timer);
    pending = anyPending();
  }
  auto& still = mStereoStill;
  const bool onScreen =
      still.present && still.present == mStereoPresentSerial && !still.done;
  bool more = false;
  if (pending) {
    // Looked at for kStereoAnswerBoundMs after the last present; after that
    // the next present or draw takes them.
    more = (now - mStereoLastPresentAt).ToMilliseconds() < kStereoAnswerBoundMs;
  }
  if (!onScreen) {
    if (more) {
      EnsureStereoLook();
    }
    return;
  }
  const double sinceShown = (now - still.at).ToMilliseconds();
  // A page that draws by itself replaces its frame within its own intervals:
  // the signal waits (StereoStill::drawingWait).
  const double drawingWait = still.drawingWait;
  const auto signal = [&](const char* aWhy) {
    still.signalled = true;
    still.signalledAt = now;
    mStereoSignals++;
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("still frame: present %u %s, %.1f ms after its present: the page "
             "is given the signal a change of its window gives, for a new "
             "picture (signal %u)",
             still.present, aWhy, sinceShown, mStereoSignals));
    if (mHost) {
      mHost->StereoRedraw(webgl::StereoRedraw::Signal);
    }
  };
  if (!still.answered) {
    if (still.answerFrom == kStereoNotRead && !pending &&
        mSceneState == webgl::StereoSceneState::Read) {
      // Its picture was due and could not be read (three reads on their
      // way): a new picture of it can be.
      if (sinceShown < drawingWait) {
        EnsureStereoLook();
        return;
      }
      still.done = true;
      signal("was not read (three reads were on their way)");
      return;
    }
    if (more) {
      EnsureStereoLook();
    } else {
      still.done = true;
    }
    return;
  }
  if (still.empty) {
    still.done = true;
    return;
  }
  // Where the frame's ends stand as drawn, and where the fit in force puts
  // them, as shares of the view's width; in output pixels for the log.
  const double half = StereoHalfPixel();
  const double pixels = 0.5 / half;
  const double ratio = mStereoViewRatio;
  const double sunk = mStereoSunkPx / 1920.0 * ratio;
  const double popped = mStereoPoppedPx / 1920.0 * ratio;
  const double nearest = still.nearest, farthest = still.farthest;
  const double drawnNear = still.together ? 0.0 : still.a * nearest + still.b;
  const double drawnFar = still.together ? 0.0 : still.a * farthest + still.b;
  const double fitNear = mStereoFitA * nearest + mStereoFitB;
  const double fitFar = mStereoFitA * farthest + mStereoFitB;
  const bool stale = !still.known || std::fabs(drawnNear - fitNear) > half ||
                     std::fabs(drawnFar - fitFar) > half;
  if (!stale) {
    still.done = true;
    if (more) {
      EnsureStereoLook();
    }
    return;
  }
  const auto outsideOf = [&](const double aParallax) {
    return aParallax < -popped - half || aParallax > sunk + half;
  };
  const bool outside =
      still.known && (outsideOf(drawnNear) || outsideOf(drawnFar));
  char drawn[160];
  if (!still.known) {
    SprintfLiteral(drawn,
                   "drawn before the scene was read, with a camera whose depth "
                   "terms are not known");
  } else {
    SprintfLiteral(drawn,
                   "drawn %s: its nearest thing at %.2f px and its farthest "
                   "at %.2f px, %.2f and %.2f px under the fit now",
                   still.together ? "with the views together"
                                  : "with an earlier fit",
                   drawnNear * pixels, drawnFar * pixels, fitNear * pixels,
                   fitFar * pixels);
  }
  if (!still.signalled) {
    if (sinceShown < drawingWait) {
      EnsureStereoLook();
      return;
    }
    signal(drawn);
    EnsureStereoLook();
    return;
  }
  if ((now - still.signalledAt).ToMilliseconds() < kStereoFlatAfterMs) {
    EnsureStereoLook();
    return;
  }
  // Part 3: no new picture.
  still.done = true;
  if (outside) {
    mStereoFlatPresents++;
    mSceneState = webgl::StereoSceneState::Waiting;
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("still frame: present %u %s, outside the person's limits (sunk "
             "%.2f px, popped %.2f px), and no new picture %.1f ms after the "
             "signal: presented again with the left eye's picture in both "
             "eyes until the page draws (flat present %u)",
             still.present, drawn, sunk * pixels, popped * pixels,
             (now - still.signalledAt).ToMilliseconds(), mStereoFlatPresents));
    if (mHost) {
      mHost->StereoRedraw(webgl::StereoRedraw::Flat);
    }
  } else if (still.together) {
    mSceneState = webgl::StereoSceneState::Waiting;
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("still frame: present %u %s, and no new picture %.1f ms after "
             "the signal: it stays flat until the page draws, and the 3D "
             "Canvas menu says why",
             still.present, drawn,
             (now - still.signalledAt).ToMilliseconds()));
    if (mHost) {
      mHost->StereoRedraw(webgl::StereoRedraw::Told);
    }
  } else {
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("still frame: present %u %s, and no new picture %.1f ms after "
             "the signal: %s, so it stays as drawn",
             still.present, drawn,
             (now - still.signalledAt).ToMilliseconds(),
             still.known ? "inside the person's limits"
                         : "its parallax as drawn is not known"));
  }
}

// Part 3: the frame on screen presented again with the left eye's picture in
// both eyes. The swap chain keeps the frame on screen as its front buffer, so
// no copy of the picture is held for this: its left half is copied into both
// halves of the next surface.
bool WebGLContext::PresentStereoFlatAgain(
    gl::SwapChain& aSwapChain, const webgl::SwapChainOptions& aOptions) {
  const auto front = aSwapChain.FrontBuffer();
  if (!front || front->mDesc.size.width < 2) {
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("still frame: no frame on screen to present again flat: "
             "presented as drawn"));
    return PresentInto(aSwapChain, aOptions);
  }
  OnEndOfFrame();
  const auto size = front->mDesc.size;
  auto presenter = aSwapChain.Acquire(size, front->mDesc.colorSpace,
                                      front->mDesc.transferFunction);
  if (!presenter) {
    GenerateWarning("Swap chain surface creation failed.");
    LoseContext();
    return false;
  }
  // A swap chain with a pool of one gives the front buffer back: its left
  // half is then copied into its right half.
  const bool same = presenter->BackBuffer().get() == front.get();
  if (!same) {
    front->BeginRead();
  }
  if (mScissorTestEnabled) {
    gl->fDisable(LOCAL_GL_SCISSOR_TEST);
  }
  const int half = size.width / 2;
  gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER,
                       front->mFb ? front->mFb->mFB : 0);
  gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, presenter->Fb());
  if (!same) {
    gl->fBlitFramebuffer(0, 0, half, size.height, 0, 0, half, size.height,
                         LOCAL_GL_COLOR_BUFFER_BIT, LOCAL_GL_NEAREST);
  }
  gl->fBlitFramebuffer(0, 0, half, size.height, half, 0, 2 * half,
                       size.height, LOCAL_GL_COLOR_BUFFER_BIT,
                       LOCAL_GL_NEAREST);
  if (mScissorTestEnabled) {
    gl->fEnable(LOCAL_GL_SCISSOR_TEST);
  }
  if (!same) {
    front->EndRead();
  }
  MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
          ("still frame: present %u presented again flat, %dx%d",
           mStereoStill.present, size.width, size.height));
  return true;
}

void WebGLContext::NoteStereoMatrices(const void* const aData,
                                      const size_t aLength) const {
  if (!mStereoCamera || !aData || !aLength) {
    return;
  }
  const uint64_t hash =
      uint64_t(HashBytes(aData, aLength)) * 0x9E3779B97F4A7C15ull + aLength;
  mStereoFrameDigest += hash;
  mStereoPictureDigest += hash;
}

// For an overview of how WebGL compositing works, see:
// https://wiki.mozilla.org/Platform/GFX/WebGL/Compositing
bool WebGLContext::PresentInto(gl::SwapChain& swapChain,
                               const webgl::SwapChainOptions& options) {
  OnEndOfFrame();

  if (!ValidateAndInitFB(nullptr)) return false;

  if (mStereoCamera) {
    ReadStereoSceneAtPresent();
  } else if (options.stereoDepthNumerator != 0.0f) {
    // Inline stereo draws both views directly into the canvas. Read its
    // depth before presenting invalidates the default framebuffer.
    ReadXRScene(*mDefaultFB, options);
  }
  mStereoFrame.polled = false;
  mStereoFrame.drawing = false;

  const auto size = mDefaultFB->mSize;
  // The camera hack presents both eyes, full side by side, left eye first.
  const bool stereo = mStereoCamera && EnsureStereoRightFB();
  const auto presentedSize =
      stereo ? gfx::IntSize(2 * size.width, size.height) : size;
  MOZ_LOG(gWebGLStereoLog, LogLevel::Debug,
          ("present %s: %u draws per eye, %u into the page's framebuffers, "
           "%u per eye into the page's framebuffers",
           stereo ? "two eyes" : "one view", mStereoEyeDraws,
           mStereoOffscreenDraws, mStereoTargetDraws));
  mStereoEyeDraws = 0;
  mStereoOffscreenDraws = 0;
  mStereoTargetDraws = 0;

  const auto error = [&]() -> std::optional<std::string> {
    const auto canvasCspace = ToColorSpace2ForOutput(mDrawingBufferColorSpace);
    const auto canvasTF = gfx::TransferFunction::SRGB;
    auto presenter = swapChain.Acquire(presentedSize, canvasCspace, canvasTF);
    if (!presenter) {
      return "Swap chain surface creation failed.";
    }
    const auto outputCspace = presenter->BackBuffer()->mDesc.colorSpace;
    const auto outputTF = presenter->BackBuffer()->mDesc.transferFunction;
    const auto destFb = presenter->Fb();

    // -

    bool colorManage = (canvasCspace != gfx::ColorSpace2::Display);
    if (canvasCspace == outputCspace) {
      colorManage = false;
    }
    if (!gl->IsSupported(gl::GLFeature::texture_3D)) {
      NS_WARNING("Missing GLFeature::texture_3D => colorManage = false.");
      colorManage = false;
    }

    auto colorLut = std::shared_ptr<gl::Texture>{};
    if (colorManage) {
      MOZ_ASSERT(canvasCspace != gfx::ColorSpace2::Display);
      const gl::GLBlitHelper::CSTF src{.cs = canvasCspace, .tf = canvasTF};
      const gl::GLBlitHelper::CSTF dst{.cs = outputCspace, .tf = outputTF};
      colorLut = gl->BlitHelper()->GetColorLutTex(
          gl::GLBlitHelper::ColorLutKey{.src = src, .dst = dst});
      if (!colorLut) {
        NS_WARNING("GetColorLutTex() -> nullptr => colorManage = false.");
        colorManage = false;
      }
    }

    if (stereo) {
      // Each eye as it is; colour management of stereo canvases is not
      // done yet.
      colorManage = false;
    }

    if (!colorManage) {
      gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, destFb);
      BlitBackbufferToCurDriverFB();
      if (stereo) {
        BlitStereoRightToCurDriverFB(size);
      }
      return {};
    }

    // -

    const auto canvasFb = GetDefaultFBForRead({.endOfFrame = true});
    if (!canvasFb) {
      return "[WebGLContext::PresentInto] BindDefaultFBForRead failed.";
    }

    const auto& blitter = gl->BlitHelper()->GetDrawBlitProg({
        .fragHeader = gl::kFragHeader_Tex2D,
        .fragParts = {gl::kFragSample_OnePlane, gl::kFragConvert_ColorLut3d},
    });

    constexpr uint8_t texUnit_src = 0;
    constexpr uint8_t texUnit_lut = 1;
    gl->BindSamplerTexture(texUnit_src, SamplerLinear(), LOCAL_GL_TEXTURE_2D,
                           canvasFb->ColorTex());
    gl->BindSamplerTexture(texUnit_lut, SamplerLinear(), LOCAL_GL_TEXTURE_3D,
                           colorLut->name);
    const auto texCleanup = MakeScopeExit([&]() {
      gl->BindSamplerTexture(
          texUnit_src, GLNameOrZero(mBoundSamplers[texUnit_src]),
          LOCAL_GL_TEXTURE_2D, GLNameOrZero(mBound2DTextures[texUnit_src]));
      gl->BindSamplerTexture(
          texUnit_lut, GLNameOrZero(mBoundSamplers[texUnit_lut]),
          LOCAL_GL_TEXTURE_3D, GLNameOrZero(mBound3DTextures[texUnit_lut]));
      gl->fActiveTexture(LOCAL_GL_TEXTURE0 + mActiveTexture);
    });

    gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, destFb);

    gl->fUseProgram(blitter.mProg);
    const auto cleanupProg = MakeScopeExit(
        [&]() { gl->fUseProgram(GLNameOrZero(mCurrentProgram)); });

    gl->fUniform1i(blitter.mLoc_uColorLut, texUnit_lut);

    blitter.Draw({
        .texMatrix0 = gl::Mat3::I(),
        .yFlip = false,
        .fbSize = size,
        .destRect = {},
    });

    gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, canvasFb->mFB);
    return {};
  }();
  if (error) {
    GenerateWarning("%s", error->c_str());
    LoseContext();
    return false;
  }

  if (!mOptions.preserveDrawingBuffer) {
    gl->InvalidateFramebuffer(LOCAL_GL_READ_FRAMEBUFFER);
    mDefaultFB_IsInvalid = true;
  }

  return true;
}

bool WebGLContext::PresentIntoXR(gl::SwapChain& swapChain,
                                 const gl::MozFramebuffer& fb) {
  OnEndOfFrame();

  const auto colorSpace = ToColorSpace2ForOutput(mDrawingBufferColorSpace);
  const auto transferFunction = gfx::TransferFunction::SRGB;
  auto presenter = swapChain.Acquire(fb.mSize, colorSpace, transferFunction);
  if (!presenter) {
    GenerateWarning("Swap chain surface creation failed.");
    LoseContext();
    return false;
  }

  const auto destFb = presenter->Fb();
  gl->fBindFramebuffer(LOCAL_GL_FRAMEBUFFER, destFb);

  BlitBackbufferToCurDriverFB(nullptr, &fb);

  // https://immersive-web.github.io/webxr/#opaque-framebuffer
  // Opaque framebuffers will always be cleared regardless of the
  // associated WebGL context’s preserveDrawingBuffer value.
  if (gl->IsSupported(gl::GLFeature::invalidate_framebuffer)) {
    gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, fb.mFB);
    constexpr auto attachments = MakeArray<GLenum>(
        LOCAL_GL_COLOR_ATTACHMENT0, LOCAL_GL_DEPTH_STENCIL_ATTACHMENT);
    gl->fInvalidateFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, attachments.size(),
                               attachments.data());
  }

  return true;
}

// Initialize a swap chain's surface factory given the desired surface type.
void InitSwapChain(gl::GLContext& gl, gl::SwapChain& swapChain,
                   const layers::TextureType consumerType, bool useAsync) {
  if (!swapChain.mFactory) {
    auto typedFactory = gl::SurfaceFactory::Create(&gl, consumerType);
    if (typedFactory) {
      swapChain.mFactory = std::move(typedFactory);
    }
  }
  if (!swapChain.mFactory) {
    NS_WARNING("Failed to make an ideal SurfaceFactory.");
    swapChain.mFactory = MakeUnique<gl::SurfaceFactory_Basic>(gl);
  }
  MOZ_ASSERT(swapChain.mFactory);
  if (useAsync) {
    // RemoteTextureMap will handle recycling any surfaces, so don't rely on the
    // SwapChain's internal pooling.
    swapChain.DisablePool();
  }
}

// The depth limits are the person's, built on the display (the window's
// kde_stereo_depth_v1 depth_limits, pixels of a view 1920 wide, scaled to the
// output's width): a point at infinity shows the sunk limit as its parallax,
// so it lands at the sunk limit in the output's pixels, and no choice of the
// browser scales it. The separation is a share of the canvas's own width, so
// it is the sunk limit over 1920 times the output's width over the canvas's
// on-screen width (aViewRatio, in thousandths). The client presents in stereo
// only where limits are known, so none made up stands here: no limits, no
// separation.
void WebGLContext::SetStereoSeparation(const uint16_t aSunk,
                                       const uint16_t aPopped,
                                       const uint32_t aViewRatio) {
  const float popped = aPopped / 10.0f;
  const float sunk = aSunk / 10.0f;
  const float ratio = aViewRatio ? aViewRatio / 1000.0f : 1.0f;
  const bool refit = popped != mStereoPoppedPx || sunk != mStereoSunkPx ||
                     ratio != mStereoViewRatio;
  mStereoPoppedPx = popped;
  mStereoSunkPx = sunk;
  mStereoViewRatio = ratio;
  if (refit && mStereoFitted) {
    // New limits, or the canvas shown at another size: the scene's last
    // answer fitted again, no read needed.
    FitStereoToDepth();
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("scene fit again for new limits: parallax %.6f d %+.6f of the "
             "width (sunk %.1f px, popped %.1f px, view ratio %.3f)",
             mStereoFitA, mStereoFitB, mStereoSunkPx, mStereoPoppedPx,
             mStereoViewRatio));
  }
  float separation;
  if (aSunk > 0) {
    mStereoLimitShare = 1.0f;
    separation = std::min(mStereoSunkPx / 1920.0f * ratio, 0.25f);
  } else {
    mStereoLimitShare = 0.0f;
    separation = 0.0f;
  }
  if (separation != mStereoDefaultSeparation) {
    MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
            ("separation before a fit %.4f of the width (sunk %.1f px, "
             "popped %.1f px, view ratio %.3f, was %.4f)",
             separation, mStereoSunkPx, mStereoPoppedPx, aViewRatio / 1000.0,
             mStereoDefaultSeparation));
  }
  mStereoDefaultSeparation = separation;
  UpdateStereoSeparation();
}

// The separation a perspective camera is drawn with before the scene is read
// (none where no limits are known); after that every camera takes the fit
// (StereoEyeMatrix).
void WebGLContext::UpdateStereoSeparation() {
  mStereoSeparation =
      mStereoLimitShare <= 0.0f ? 0.0f : mStereoDefaultSeparation;
}

void WebGLContext::BeginStereoCamera(const uint16_t aSunk,
                                     const uint16_t aPopped,
                                     const uint32_t aViewRatio) {
  if (IsContextLost()) {
    return;
  }
  SetStereoSeparation(aSunk, aPopped, aViewRatio);
  mStereoCamera = true;
}

void WebGLContext::Present(WebGLFramebuffer* const xrFb,
                           const layers::TextureType consumerType,
                           const bool webvr,
                           const webgl::SwapChainOptions& options) {
  const FuncScope funcScope(*this, "<Present>");
  if (IsContextLost()) {
    EnsureContextLostRemoteTextureOwner(options);
    return;
  }

  auto swapChain = GetSwapChain(xrFb, webvr);
  const gl::MozFramebuffer* maybeFB = nullptr;
  if (xrFb) {
    maybeFB = xrFb->mOpaque.get();
  } else {
    mResolvedDefaultFB = nullptr;
  }

  bool useAsync = options.remoteTextureOwnerId.IsValid() &&
                  options.remoteTextureId.IsValid();

  // The camera hack's depth for the canvas's site.
  if (!xrFb && !webvr && options.stereoCamera) {
    mStereoOutputWidth = options.stereoOutputWidth;
    mStereoInteracting =
        options.stereoPresentFlags & webgl::kStereoPresentInteracting;
    SetStereoSeparation(options.stereoSunk, options.stereoPopped,
                        options.stereoViewRatio);
  }
  // The camera hack: the canvas presents both eyes from now on.
  if (!xrFb && !webvr && options.stereoCamera != mStereoCamera) {
    mStereoCamera = options.stereoCamera;
    if (!mStereoCamera) {
      mStereoRightFB = nullptr;
      mStereoRightResolvedFB = nullptr;
      mStereoPresents = 0;
      mStereoFitted = false;
      mStereoFitKinds = 0;
      mStereoStill = StereoStill();
      mStereoAnswerPresent = 0;
      if (mSceneState == webgl::StereoSceneState::Waiting) {
        mSceneState = webgl::StereoSceneState::None;
      }
      mStereoFrameDigest = 0;
      mStereoReadDigest = 0;
      mStereoReadTarget = 0;
      mStereoFrame = StereoFrame();
      for (auto& read : mStereoDepthReads) {
        if (read.fence && read.route == StereoRoute::Camera) {
          read.discard = true;
        }
      }
      UpdateStereoSeparation();
    }
  }

  // The canvas of an immersive session on the flat stereo display shows the
  // session's last frame, copied when it was submitted.
  if (!xrFb && !webvr) {
    mFlatXRPresenting = options.flatXR && mFlatXRSwapChain.FrontBuffer();
    if (mFlatXRPresenting) {
      swapChain = &mFlatXRSwapChain;
    }
  }

  InitSwapChain(*gl, *swapChain, consumerType, useAsync);

  if (maybeFB && options.flatXR) {
    PresentFlatXR(*maybeFB, consumerType, options);
  }

  bool valid = true;
  if (maybeFB) {
    valid = PresentIntoXR(*swapChain, *maybeFB);
  } else if (swapChain != &mFlatXRSwapChain) {
    // The frame on screen again, flat (LookAtStereoStill), unless the page
    // drew since: then that frame is presented as drawn.
    const bool askedFlat =
        options.stereoPresentFlags & webgl::kStereoPresentFlatAgain;
    const bool flatAgain = askedFlat && mStereoCamera && !mStereoFrame.drawing;
    if (askedFlat && !flatAgain) {
      MOZ_LOG(gWebGLStereoLog, LogLevel::Info,
              ("still frame: the page drew before it could be presented "
               "again flat: presented as drawn"));
    }
    valid = flatAgain ? PresentStereoFlatAgain(*swapChain, options)
                      : PresentInto(*swapChain, options);
  }
  if (!valid) {
    EnsureContextLostRemoteTextureOwner(options);
    return;
  }
  uint32_t stereoMark = 0;
#ifdef MOZ_WIDGET_GTK
  if (!maybeFB) {
    stereoMark = SetStereoMode(swapChain->FrontBuffer().get(),
                               options.stereoMode, options.stereoCamera);
  }
#endif

  if (useAsync) {
    PushRemoteTexture(nullptr, *swapChain, swapChain->FrontBuffer(), options,
                      nullptr, stereoMark);
  }
}

void WebGLContext::ReadXRScene(const gl::MozFramebuffer& fb,
                               const webgl::SwapChainOptions& options) {
  // The scene the session drew, for the flat display's views
  // (XRSession::FitFlatViews fits them to it once a frame): every frame, every
  // pixel of its depth, decoded with the depth terms of the session's own
  // projection, read the way the camera route reads (IssueStereoDepthRead)
  // and taken when it has come back.
  if ((!options.flatXR || StaticPrefs::webgl_stereo_camera_scene_plane()) &&
      options.stereoDepthNumerator != 0.0f) {
    TakeStereoDepthReads(StereoTakeAt::Present);
    mStereoPresentSerial++;
    mStereoXRPresents++;
    mSceneWatch = true;
    mStereoFrame.polled = false;
    const GLuint sceneFB = mFlatSceneFB;
    const gfx::IntSize sceneSize = mFlatSceneSize;
    mFlatSceneFB = 0;
    if (!sceneFB &&
        (!fb.HasDepth() || (!options.flatXR && !mOptions.depth))) {
      const bool changed =
          mSceneState != webgl::StereoSceneState::NoDepthBuffer;
      mSceneState = webgl::StereoSceneState::NoDepthBuffer;
      MOZ_LOG(gWebGLStereoLog,
              changed || mStereoXRPresents <= 4 ? LogLevel::Info
                                                : LogLevel::Verbose,
              ("scene (flat session): frame %u, state %d, no depth buffer",
               mStereoXRPresents, int(mSceneState)));
      return;
    }
    StereoDepthRead read;
    read.route = StereoRoute::Flat;
    read.present = mStereoPresentSerial;
    read.frame = mStereoXRPresents;
    read.depthA = options.stereoDepthA;
    read.depthNumerator = options.stereoDepthNumerator;
    read.pageFB = sceneFB != 0;
    if (!IssueStereoDepthRead(sceneFB ? sceneFB : fb.mFB,
                              sceneFB ? sceneSize : fb.mSize, read) &&
        mStereoReadError) {
      const bool changed =
          mSceneState != webgl::StereoSceneState::Unreadable;
      mSceneState = webgl::StereoSceneState::Unreadable;
      MOZ_LOG(gWebGLStereoLog, changed ? LogLevel::Info : LogLevel::Verbose,
              ("scene (flat session): frame %u, state %d, reading the depth "
               "failed with GL error 0x%x",
               mStereoXRPresents, int(mSceneState), mStereoReadError));
    }
  }
}

void WebGLContext::PresentFlatXR(const gl::MozFramebuffer& fb,
                                 const layers::TextureType consumerType,
                                 const webgl::SwapChainOptions& options) {
  ReadXRScene(fb, options);
  InitSwapChain(*gl, mFlatXRSwapChain, consumerType, true);
  const auto colorSpace = ToColorSpace2ForOutput(mDrawingBufferColorSpace);
  auto presenter = mFlatXRSwapChain.Acquire(fb.mSize, colorSpace,
                                            gfx::TransferFunction::SRGB);
  if (!presenter) {
    GenerateWarning("Swap chain surface creation failed.");
    return;
  }
  const ScopedFBRebinder saveFB(this);
  gl->fBindFramebuffer(LOCAL_GL_FRAMEBUFFER, presenter->Fb());
  BlitBackbufferToCurDriverFB(nullptr, &fb);
}

void WebGLContext::WaitForTxn(layers::RemoteTextureOwnerId ownerId,
                              layers::RemoteTextureTxnType txnType,
                              layers::RemoteTextureTxnId txnId) {
  if (!ownerId.IsValid() || !txnType || !txnId) {
    return;
  }
  if (mRemoteTextureOwner && mRemoteTextureOwner->IsRegistered(ownerId)) {
    mRemoteTextureOwner->WaitForTxn(ownerId, txnType, txnId);
  }
}

bool WebGLContext::CopyToSwapChain(
    WebGLFramebuffer* const srcFb, const layers::TextureType consumerType,
    const webgl::SwapChainOptions& options,
    layers::RemoteTextureOwnerClient* ownerClient) {
  const FuncScope funcScope(*this, "<CopyToSwapChain>");
  if (IsContextLost()) {
    return false;
  }

  OnEndOfFrame();

  if (!srcFb || !srcFb->IsCheckFramebufferStatusComplete()) {
    return false;
  }
  const auto* info = srcFb->GetCompletenessInfo();
  if (!info) {
    return false;
  }
  gfx::IntSize size(info->width, info->height);

  bool useAsync = options.remoteTextureOwnerId.IsValid() &&
                  options.remoteTextureId.IsValid();

  InitSwapChain(*gl, srcFb->mSwapChain, consumerType, useAsync);

  // If we're using async present and if there is no way to serialize surfaces,
  // then a readback is required to do the copy. In this case, there's no reason
  // to copy into a separate shared surface for the front buffer. Just directly
  // read back the WebGL framebuffer into and push it as a remote texture.
  if (useAsync && srcFb->mSwapChain.mFactory->GetConsumerType() ==
                      layers::TextureType::Unknown) {
    return PushRemoteTexture(srcFb, srcFb->mSwapChain, nullptr, options,
                             ownerClient);
  }

  {
    // TODO: ColorSpace will need to be part of SwapChainOptions for DTWebgl.
    const auto colorSpace = ToColorSpace2ForOutput(mDrawingBufferColorSpace);
    const auto transferFunction = gfx::TransferFunction::SRGB;
    auto presenter =
        srcFb->mSwapChain.Acquire(size, colorSpace, transferFunction);
    if (!presenter) {
      GenerateWarning("Swap chain surface creation failed.");
      LoseContext();
      return false;
    }

    const ScopedFBRebinder saveFB(this);

    const auto destFb = presenter->Fb();
    gl->fBindFramebuffer(LOCAL_GL_FRAMEBUFFER, destFb);

    BlitBackbufferToCurDriverFB(srcFb, nullptr, options.bgra);
  }

  if (useAsync) {
    return PushRemoteTexture(srcFb, srcFb->mSwapChain,
                             srcFb->mSwapChain.FrontBuffer(), options,
                             ownerClient);
  }
  return true;
}

bool WebGLContext::PushRemoteTexture(
    WebGLFramebuffer* fb, gl::SwapChain& swapChain,
    std::shared_ptr<gl::SharedSurface> surf,
    const webgl::SwapChainOptions& options,
    layers::RemoteTextureOwnerClient* ownerClient, uint32_t aStereoMark) {
  const auto onFailure = [&]() -> bool {
    GenerateWarning("Remote texture creation failed.");
    LoseContext();
    if (ownerClient && ownerClient == mRemoteTextureOwner) {
      ownerClient->PushDummyTexture(options.remoteTextureId,
                                    options.remoteTextureOwnerId);
    }
    return false;
  };

  if (!ownerClient) {
    if (!mRemoteTextureOwner) {
      // Ensure we have a remote texture owner client for WebGLParent.
      if (!mHost) {
        return onFailure();
      }
      auto pid = mHost->mOwner->OtherPid();
      mRemoteTextureOwner = MakeRefPtr<layers::RemoteTextureOwnerClient>(pid);
    }
    ownerClient = mRemoteTextureOwner;
  }

  layers::RemoteTextureOwnerId ownerId = options.remoteTextureOwnerId;
  layers::RemoteTextureId textureId = options.remoteTextureId;

  if (!ownerClient->IsRegistered(ownerId)) {
    // Register a texture owner to represent the swap chain.
    RefPtr<layers::RemoteTextureOwnerClient> textureOwner = ownerClient;
    auto destroyedCallback = [textureOwner, ownerId]() {
      textureOwner->UnregisterTextureOwner(ownerId);
    };

    swapChain.SetDestroyedCallback(destroyedCallback);
    ownerClient->RegisterTextureOwner(ownerId,
                                      /* aSharedRecycling */ !!fb);
  }

  MOZ_ASSERT(fb || surf);
  gfx::IntSize size;
  if (surf) {
    size = surf->mDesc.size;
  } else {
    const auto* info = fb->GetCompletenessInfo();
    MOZ_ASSERT(info);
    size = gfx::IntSize(info->width, info->height);
  }

  const auto surfaceFormat = mOptions.alpha ? gfx::SurfaceFormat::B8G8R8A8
                                            : gfx::SurfaceFormat::B8G8R8X8;

  Maybe<layers::SurfaceDescriptor> desc;
  if (surf) {
    desc = surf->ToSurfaceDescriptor();
  }
  if (!desc) {
    if (surf && surf->mDesc.type != gl::SharedSurfaceType::Basic) {
      return onFailure();
    }
    // If we can't serialize to a surface descriptor, then we need to create
    // a buffer to read back into that will become the remote texture.
    auto data = ownerClient->CreateOrRecycleBufferTextureData(
        size, surfaceFormat, ownerId);
    if (!data) {
      gfxCriticalNoteOnce << "Failed to allocate BufferTextureData";
      return onFailure();
    }

    layers::MappedTextureData mappedData;
    if (!data->BorrowMappedData(mappedData)) {
      return onFailure();
    }

    Range<uint8_t> range = {mappedData.data,
                            data->AsBufferTextureData()->GetBufferSize()};

    // If we have a surface representing the front buffer, then try to snapshot
    // that. Otherwise, when there is no surface, we read back directly from the
    // WebGL framebuffer.
    auto valid =
        surf ? FrontBufferSnapshotInto(surf, Some(range),
                                       Some(mappedData.stride))
             : SnapshotInto(fb->mGLName, size, range, Some(mappedData.stride));
    if (!valid) {
      return onFailure();
    }

    if (!options.bgra) {
      // If the buffer is already BGRA, we don't need to swizzle. However, if it
      // is RGBA, then a swizzle to BGRA is required.
      bool rv = gfx::SwizzleData(mappedData.data, mappedData.stride,
                                 gfx::SurfaceFormat::R8G8B8A8, mappedData.data,
                                 mappedData.stride,
                                 gfx::SurfaceFormat::B8G8R8A8, mappedData.size);
      MOZ_RELEASE_ASSERT(rv, "SwizzleData failed!");
    }

    // The buffer read back holds what the front buffer holds: two views side
    // by side when the canvas presents both eyes, so their mark goes with it.
    ownerClient->PushTexture(textureId, ownerId, std::move(data), aStereoMark);
    return true;
  }

  // SharedSurfaces of SurfaceDescriptorD3D10 and SurfaceDescriptorMacIOSurface
  // need to be kept alive. They will be recycled by
  // RemoteTextureOwnerClient::GetRecycledSharedSurface() when their usages are
  // ended.
  std::shared_ptr<gl::SharedSurface> keepAlive;
  switch (desc->type()) {
    case layers::SurfaceDescriptor::TSurfaceDescriptorD3D10:
    case layers::SurfaceDescriptor::TSurfaceDescriptorMacIOSurface:
    case layers::SurfaceDescriptor::TSurfaceTextureDescriptor:
    case layers::SurfaceDescriptor::TSurfaceDescriptorAndroidHardwareBuffer:
    case layers::SurfaceDescriptor::TEGLImageDescriptor:
    case layers::SurfaceDescriptor::TSurfaceDescriptorDMABuf:
      keepAlive = surf;
      break;
    default:
      break;
  }

  ownerClient->PushTexture(textureId, ownerId, keepAlive, size, surfaceFormat,
                           *desc);

  // Look for a recycled surface that matches the swap chain.
  while (auto recycledSurface = ownerClient->GetRecycledSharedSurface(
             size, surfaceFormat, desc->type(), ownerId)) {
    if (swapChain.StoreRecycledSurface(recycledSurface)) {
      break;
    }
  }
  return true;
}

void WebGLContext::EnsureContextLostRemoteTextureOwner(
    const webgl::SwapChainOptions& options) {
  if (!options.remoteTextureOwnerId.IsValid()) {
    return;
  }

  if (!mRemoteTextureOwner) {
    // Ensure we have a remote texture owner client for WebGLParent.
    if (!mHost) {
      return;
    }
    auto pid = mHost->mOwner->OtherPid();
    mRemoteTextureOwner = MakeRefPtr<layers::RemoteTextureOwnerClient>(pid);
  }

  layers::RemoteTextureOwnerId ownerId = options.remoteTextureOwnerId;

  if (!mRemoteTextureOwner->IsRegistered(ownerId)) {
    mRemoteTextureOwner->RegisterTextureOwner(ownerId);
  }
  mRemoteTextureOwner->NotifyContextLost();
}

void WebGLContext::EndOfFrame() {
  const FuncScope funcScope(*this, "<EndOfFrame>");
  if (IsContextLost()) return;

  OnEndOfFrame();
}

gl::SwapChain* WebGLContext::GetSwapChain(WebGLFramebuffer* const xrFb,
                                          const bool webvr) {
  auto swapChain = webvr ? &mWebVRSwapChain : &mSwapChain;
  if (xrFb) {
    swapChain = &xrFb->mSwapChain;
  }
  return swapChain;
}

Maybe<layers::SurfaceDescriptor> WebGLContext::GetFrontBuffer(
    WebGLFramebuffer* const xrFb, const bool webvr) {
  auto* swapChain = GetSwapChain(xrFb, webvr);
  if (!xrFb && !webvr && mFlatXRPresenting) {
    swapChain = &mFlatXRSwapChain;
  }
  if (!swapChain) return {};
  const auto& front = swapChain->FrontBuffer();
  if (!front) return {};

  return front->ToSurfaceDescriptor();
}

Maybe<uvec2> WebGLContext::FrontBufferSnapshotInto(
    const Maybe<Range<uint8_t>> maybeDest, const Maybe<size_t> destStride) {
  const auto& front = mSwapChain.FrontBuffer();
  if (!front) return {};
  return FrontBufferSnapshotInto(front, maybeDest, destStride);
}

Maybe<uvec2> WebGLContext::FrontBufferSnapshotInto(
    const std::shared_ptr<gl::SharedSurface>& front,
    const Maybe<Range<uint8_t>> maybeDest, const Maybe<size_t> destStride) {
  const auto& size = front->mDesc.size;
  if (!maybeDest) return Some(*uvec2::FromSize(size));

  // -

  front->BeginRead();
  auto reset = MakeScopeExit([&] { front->EndRead(); });

  // -

  return SnapshotInto(front->mFb ? front->mFb->mFB : 0, size, *maybeDest,
                      destStride);
}

Maybe<uvec2> WebGLContext::SnapshotInto(GLuint srcFb, const gfx::IntSize& size,
                                        const Range<uint8_t>& dest,
                                        const Maybe<size_t> destStride) {
  const auto minStride = CheckedInt<size_t>(size.width) * 4;
  if (!minStride.isValid()) {
    gfxCriticalError() << "SnapshotInto: invalid stride, width:" << size.width;
    return {};
  }
  size_t stride = destStride.valueOr(minStride.value());
  if (stride < minStride.value() || (stride % 4) != 0) {
    gfxCriticalError() << "SnapshotInto: invalid stride, width:" << size.width
                       << ", stride:" << stride;
    return {};
  }

  gl->fPixelStorei(LOCAL_GL_PACK_ALIGNMENT, 1);
  if (IsWebGL2()) {
    gl->fPixelStorei(LOCAL_GL_PACK_ROW_LENGTH,
                     stride > minStride.value() ? stride / 4 : 0);
    gl->fPixelStorei(LOCAL_GL_PACK_SKIP_PIXELS, 0);
    gl->fPixelStorei(LOCAL_GL_PACK_SKIP_ROWS, 0);
  }

  // -

  const auto readFbWas = mBoundReadFramebuffer;
  const auto pboWas = mBoundPixelPackBuffer;

  GLenum fbTarget = LOCAL_GL_READ_FRAMEBUFFER;
  if (!IsWebGL2()) {
    fbTarget = LOCAL_GL_FRAMEBUFFER;
  }
  auto reset2 = MakeScopeExit([&] {
    DoBindFB(readFbWas, fbTarget);
    if (pboWas) {
      BindBuffer(LOCAL_GL_PIXEL_PACK_BUFFER, pboWas);
    }
  });

  gl->fBindFramebuffer(fbTarget, srcFb);
  if (pboWas) {
    BindBuffer(LOCAL_GL_PIXEL_PACK_BUFFER, nullptr);
  }

  // -

  const auto srcByteCount = CheckedInt<size_t>(stride) * size.height;
  if (!srcByteCount.isValid()) {
    gfxCriticalError() << "SnapshotInto: invalid srcByteCount, width:"
                       << size.width << ", height:" << size.height;
    return {};
  }
  const auto dstByteCount = dest.length();
  if (srcByteCount.value() > dstByteCount) {
    gfxCriticalError() << "SnapshotInto: srcByteCount:" << srcByteCount.value()
                       << " > dstByteCount:" << dstByteCount;
    return {};
  }

  // Ensure pending GL commands are submitted before readback. Some drivers
  // (NVIDIA proprietary on X11/GLX) may not properly synchronize in-flight
  // rendering when reading from a recently-written framebuffer. (Bug 2014363)
  gl->fFlush();

  uint8_t* dstPtr = dest.begin().get();
  gl->fReadPixels(0, 0, size.width, size.height, LOCAL_GL_RGBA,
                  LOCAL_GL_UNSIGNED_BYTE, dstPtr);

  if (!IsWebGL2() && stride > minStride.value() && size.height > 1) {
    // WebGL 1 doesn't support PACK_ROW_LENGTH. Instead, we read the data tight
    // into the front of the buffer, and use memmove (since the source and dest
    // may overlap) starting from the back to move it to the correct stride
    // offsets. We don't move the first row as it is already in the right place.
    uint8_t* destRow = dstPtr + stride * (size.height - 1);
    const uint8_t* srcRow = dstPtr + minStride.value() * (size.height - 1);
    while (destRow > dstPtr) {
      memmove(destRow, srcRow, minStride.value());
      destRow -= stride;
      srcRow -= minStride.value();
    }
  }

  return Some(*uvec2::FromSize(size));
}

already_AddRefed<gfx::SourceSurface> WebGLContext::GetBackBufferSnapshot(
    const bool requireAlphaPremult) {
  if (IsContextLost()) {
    return nullptr;
  }

  const auto surfSize = DrawingBufferSize();
  if (surfSize.x <= 0 || surfSize.y <= 0) {
    return nullptr;
  }

  const auto surfFormat = mOptions.alpha ? gfx::SurfaceFormat::B8G8R8A8
                                         : gfx::SurfaceFormat::B8G8R8X8;

  RefPtr<gfx::DataSourceSurface> dataSurf =
      gfx::Factory::CreateDataSourceSurface(
          gfx::IntSize(surfSize.x, surfSize.y), surfFormat);
  if (!dataSurf) {
    NS_WARNING("Failed to alloc DataSourceSurface for GetBackBufferSnapshot");
    return nullptr;
  }

  {
    gfx::DataSourceSurface::ScopedMap map(dataSurf,
                                          gfx::DataSourceSurface::READ_WRITE);
    if (!map.IsMapped()) {
      NS_WARNING("Failed to map DataSourceSurface for GetBackBufferSnapshot");
      return nullptr;
    }

    // GetDefaultFBForRead might overwrite FB state if it needs to resolve a
    // multisampled FB, so save/restore the FB state here just in case.
    const gl::ScopedBindFramebuffer bindFb(gl);
    const auto fb = GetDefaultFBForRead();
    if (!fb) {
      gfxCriticalNote << "GetDefaultFBForRead failed for GetBackBufferSnapshot";
      return nullptr;
    }
    const auto byteCount = CheckedInt<size_t>(map.GetStride()) * surfSize.y;
    if (!byteCount.isValid()) {
      gfxCriticalNote << "Invalid byte count for GetBackBufferSnapshot";
      return nullptr;
    }
    const Range<uint8_t> range = {map.GetData(), byteCount.value()};
    if (!SnapshotInto(fb->mFB, fb->mSize, range,
                      Some(size_t(map.GetStride())))) {
      gfxCriticalNote << "SnapshotInto failed for GetBackBufferSnapshot";
      return nullptr;
    }

    if (requireAlphaPremult && mOptions.alpha && !mOptions.premultipliedAlpha) {
      bool rv = gfx::PremultiplyYFlipData(
          map.GetData(), map.GetStride(), gfx::SurfaceFormat::R8G8B8A8,
          map.GetData(), map.GetStride(), surfFormat, dataSurf->GetSize());
      MOZ_RELEASE_ASSERT(rv, "PremultiplyYFlipData failed!");
    } else {
      bool rv = gfx::SwizzleYFlipData(
          map.GetData(), map.GetStride(), gfx::SurfaceFormat::R8G8B8A8,
          map.GetData(), map.GetStride(), surfFormat, dataSurf->GetSize());
      MOZ_RELEASE_ASSERT(rv, "SwizzleYFlipData failed!");
    }
  }

  return dataSurf.forget();
}

std::shared_ptr<gl::SharedSurface>
WebGLContext::GetBackBufferSnapshotSharedSurface(layers::TextureType texType,
                                                 bool bgra, bool yFlip,
                                                 bool requireAlphaPremult) {
  const FuncScope funcScope(*this, "<GetBackBufferSnapshotSharedSurface>");
  if (IsContextLost()) {
    return nullptr;
  }

  const auto surfSize = DrawingBufferSize();
  if (surfSize.x <= 0 || surfSize.y <= 0) {
    return nullptr;
  }

  InitSwapChain(*gl, mSnapshotSwapChain, texType, true);

  {
    // TODO: ColorSpace will need to be part of SwapChainOptions for DTWebgl.
    // TODO: TransferFunction will need to be part of SwapChainOptions for
    // DTWebgl.
    const auto colorSpace = ToColorSpace2ForOutput(mDrawingBufferColorSpace);
    const auto transferFunction = gfx::TransferFunction::SRGB;
    auto presenter = mSnapshotSwapChain.Acquire(
        gfx::IntSize(surfSize.x, surfSize.y), colorSpace, transferFunction);
    if (!presenter) {
      GenerateWarning("Swap chain surface creation failed.");
      return nullptr;
    }

    const ScopedFBRebinder saveFB(this);
    const auto srcFb = GetDefaultFBForRead();

    const auto destFb = presenter->Fb();
    gl->fBindFramebuffer(LOCAL_GL_FRAMEBUFFER, destFb);

    BlitBackbufferToCurDriverFB(
        nullptr, srcFb, bgra, yFlip,
        requireAlphaPremult && mOptions.alpha && !mOptions.premultipliedAlpha
            ? Some(gfxAlphaType::Premult)
            : Nothing());
  }

  return mSnapshotSwapChain.FrontBuffer();
}

void WebGLContext::RecycleSnapshotSharedSurface(
    std::shared_ptr<gl::SharedSurface> sharedSurface) {
  mSnapshotSwapChain.StoreRecycledSurface(sharedSurface);
}

void WebGLContext::ClearVRSwapChain() { mWebVRSwapChain.ClearPool(); }

// ------------------------

void WebGLContext::DummyReadFramebufferOperation() {
  if (!mBoundReadFramebuffer) return;  // Infallible.

  const auto status = mBoundReadFramebuffer->CheckFramebufferStatus();
  if (status != LOCAL_GL_FRAMEBUFFER_COMPLETE) {
    ErrorInvalidFramebufferOperation("Framebuffer must be complete.");
  }
}

layers::SharedSurfacesHolder* WebGLContext::GetSharedSurfacesHolder() const {
  if (mHost) {
    return mHost->mOwner->mSharedSurfacesHolder;
  }
  MOZ_ASSERT_UNREACHABLE("Unexpected missing host!");
  return nullptr;
}

dom::ContentParentId WebGLContext::GetContentId() const {
  if (mHost) {
    return mHost->mOwner->mContentId;
  }
  MOZ_ASSERT_UNREACHABLE("Unexpected missing host!");
  return dom::ContentParentId();
}

bool WebGLContext::Has64BitTimestamps() const {
  // 'sync' provides glGetInteger64v either by supporting ARB_sync, GL3+, or
  // GLES3+.
  return gl->IsSupported(gl::GLFeature::sync);
}

static bool CheckContextLost(gl::GLContext* gl, bool* const out_isGuilty) {
  MOZ_ASSERT(gl);

  const auto resetStatus = gl->fGetGraphicsResetStatus();
  if (resetStatus == LOCAL_GL_NO_ERROR) {
    *out_isGuilty = false;
    return false;
  }

  // Assume guilty unless we find otherwise!
  bool isGuilty = true;
  switch (resetStatus) {
    case LOCAL_GL_INNOCENT_CONTEXT_RESET_ARB:
    case LOCAL_GL_PURGED_CONTEXT_RESET_NV:
      // Either nothing wrong, or not our fault.
      isGuilty = false;
      break;
    case LOCAL_GL_GUILTY_CONTEXT_RESET_ARB:
      NS_WARNING(
          "WebGL content on the page definitely caused the graphics"
          " card to reset.");
      break;
    case LOCAL_GL_UNKNOWN_CONTEXT_RESET_ARB:
      NS_WARNING(
          "WebGL content on the page might have caused the graphics"
          " card to reset");
      // If we can't tell, assume not-guilty.
      // Todo: Implement max number of "unknown" resets per document or time.
      isGuilty = false;
      break;
    default:
      gfxCriticalError() << "Unexpected glGetGraphicsResetStatus: "
                         << gfx::hexa(resetStatus);
      break;
  }

  if (isGuilty) {
    NS_WARNING(
        "WebGL context on this page is considered guilty, and will"
        " not be restored.");
  }

  *out_isGuilty = isGuilty;
  return true;
}

void WebGLContext::RunContextLossTimer() { mContextLossHandler.RunTimer(); }

// We use this timer for many things. Here are the things that it is activated
// for:
// 1) If a script is using the MOZ_WEBGL_lose_context extension.
// 2) If we are using EGL and _NOT ANGLE_, we query periodically to see if the
//    CONTEXT_LOST_WEBGL error has been triggered.
// 3) If we are using ANGLE, or anything that supports ARB_robustness, query the
//    GPU periodically to see if the reset status bit has been set.
// In all of these situations, we use this timer to send the script context lost
// and restored events asynchronously. For example, if it triggers a context
// loss, the webglcontextlost event will be sent to it the next time the
// robustness timer fires.
// Note that this timer mechanism is not used unless one of these 3 criteria are
// met.
// At a bare minimum, from context lost to context restores, it would take 3
// full timer iterations: detection, webglcontextlost, webglcontextrestored.
void WebGLContext::CheckForContextLoss() {
  bool isGuilty = true;
  const auto isContextLost = CheckContextLost(gl, &isGuilty);
  if (!isContextLost) return;

  mWebGLError = LOCAL_GL_CONTEXT_LOST;

  auto reason = webgl::ContextLossReason::None;
  if (isGuilty) {
    reason = webgl::ContextLossReason::Guilty;
  }
  LoseContext(reason);
}

void WebGLContext::HandlePendingContextLoss() {
  mIsContextLost = true;
  if (mHost) {
    mHost->OnContextLoss(mPendingContextLossReason);
  }
}

void WebGLContext::LoseContextLruLocked(const webgl::ContextLossReason reason) {
  printf_stderr("WebGL(%p)::LoseContext(%u)\n", this,
                static_cast<uint32_t>(reason));
  mLruPosition.ResetLocked();
  mPendingContextLossReason = reason;
  mPendingContextLoss = true;
}

void WebGLContext::LoseContext(const webgl::ContextLossReason reason) {
  StaticMutexAutoLock lock(sLruMutex);
  LoseContextLruLocked(reason);
  HandlePendingContextLoss();
  if (mRemoteTextureOwner) {
    mRemoteTextureOwner->NotifyContextLost();
  }
}

void WebGLContext::DidRefresh() {
  if (gl) {
    gl->FlushIfHeavyGLCallsSinceLastFlush();
  }
}

////////////////////////////////////////////////////////////////////////////////

uvec2 WebGLContext::DrawingBufferSize() {
  const FuncScope funcScope(*this, "width/height");
  if (IsContextLost()) return {};

  if (!EnsureDefaultFB()) return {};

  return *uvec2::FromSize(mDefaultFB->mSize);
}

bool WebGLContext::ValidateAndInitFB(const WebGLFramebuffer* const fb,
                                     const GLenum incompleteFbError) {
  if (fb) return fb->ValidateAndInitAttachments(incompleteFbError);

  if (!EnsureDefaultFB()) return false;

  if (mDefaultFB_IsInvalid) {
    // Clear it!
    gl->fBindFramebuffer(LOCAL_GL_FRAMEBUFFER, mDefaultFB->mFB);
    const webgl::ScopedPrepForResourceClear scopedPrep(*this);
    if (!mOptions.alpha) {
      gl->fClearColor(0, 0, 0, 1);
    }
    const GLbitfield bits = LOCAL_GL_COLOR_BUFFER_BIT |
                            LOCAL_GL_DEPTH_BUFFER_BIT |
                            LOCAL_GL_STENCIL_BUFFER_BIT;
    gl->fClear(bits);
    if (mStereoRightFB) {
      gl->fBindFramebuffer(LOCAL_GL_FRAMEBUFFER, mStereoRightFB->mFB);
      gl->fClear(bits);
      gl->fBindFramebuffer(LOCAL_GL_FRAMEBUFFER, mDefaultFB->mFB);
    }

    mDefaultFB_IsInvalid = false;
  }
  return true;
}

void WebGLContext::DoBindFB(const WebGLFramebuffer* const fb,
                            const GLenum target) const {
  const GLenum driverFB = fb ? fb->mGLName : (mDefaultFB ? mDefaultFB->mFB : 0);
  gl->fBindFramebuffer(target, driverFB);
}

bool WebGLContext::BindCurFBForDraw() {
  const auto& fb = mBoundDrawFramebuffer;
  if (!ValidateAndInitFB(fb)) return false;

  DoBindFB(fb);
  return true;
}

bool WebGLContext::BindCurFBForColorRead(
    const webgl::FormatUsageInfo** const out_format, uint32_t* const out_width,
    uint32_t* const out_height, const GLenum incompleteFbError) {
  const auto& fb = mBoundReadFramebuffer;

  if (fb) {
    if (!ValidateAndInitFB(fb, incompleteFbError)) return false;
    if (!fb->ValidateForColorRead(out_format, out_width, out_height))
      return false;

    gl->fBindFramebuffer(LOCAL_GL_FRAMEBUFFER, fb->mGLName);
    return true;
  }

  if (!BindDefaultFBForRead()) return false;

  if (mDefaultFB_ReadBuffer == LOCAL_GL_NONE) {
    ErrorInvalidOperation(
        "Can't read from backbuffer when readBuffer mode is NONE.");
    return false;
  }

  auto effFormat = mOptions.alpha ? webgl::EffectiveFormat::RGBA8
                                  : webgl::EffectiveFormat::RGB8;

  *out_format = mFormatUsage->GetUsage(effFormat);
  MOZ_ASSERT(*out_format);

  *out_width = mDefaultFB->mSize.width;
  *out_height = mDefaultFB->mSize.height;
  return true;
}

const gl::MozFramebuffer* WebGLContext::GetDefaultFBForRead(
    const GetDefaultFBForReadDesc& desc) {
  if (!ValidateAndInitFB(nullptr)) return nullptr;

  if (!mDefaultFB->mSamples) {
    return mDefaultFB.get();
  }

  if (!mResolvedDefaultFB) {
    mResolvedDefaultFB =
        gl::MozFramebuffer::Create(gl, mDefaultFB->mSize, 0, false);
    if (!mResolvedDefaultFB) {
      gfxCriticalNote << FuncName() << ": Failed to create mResolvedDefaultFB.";
      return nullptr;
    }
  }

  gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER, mResolvedDefaultFB->mFB);
  BlitBackbufferToCurDriverFB();

  if (desc.endOfFrame && !mOptions.preserveDrawingBuffer) {
    gl->InvalidateFramebuffer(LOCAL_GL_READ_FRAMEBUFFER);
  }

  return mResolvedDefaultFB.get();
}

bool WebGLContext::BindDefaultFBForRead() {
  const auto fb = GetDefaultFBForRead();
  if (!fb) return false;
  gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER, fb->mFB);
  return true;
}

void WebGLContext::DoColorMask(Maybe<GLuint> i, const uint8_t bitmask) const {
  if (!IsExtensionEnabled(WebGLExtensionID::OES_draw_buffers_indexed)) {
    i = Nothing();
  }
  const auto bs = std::bitset<4>(bitmask);
  if (i) {
    gl->fColorMaski(*i, bs[0], bs[1], bs[2], bs[3]);
  } else {
    gl->fColorMask(bs[0], bs[1], bs[2], bs[3]);
  }
}

////////////////////////////////////////////////////////////////////////////////

ScopedDrawCallWrapper::ScopedDrawCallWrapper(WebGLContext& webgl)
    : mWebGL(webgl) {
  uint8_t driverColorMask0 = mWebGL.mColorWriteMask0;
  bool driverDepthTest = mWebGL.mDepthTestEnabled;
  bool driverStencilTest = mWebGL.mStencilTestEnabled;
  const auto& fb = mWebGL.mBoundDrawFramebuffer;
  if (!fb) {
    if (mWebGL.mDefaultFB_DrawBuffer0 == LOCAL_GL_NONE) {
      driverColorMask0 = 0;  // Is this well-optimized enough for depth-first
                             // rendering?
    } else {
      driverColorMask0 &= ~(uint8_t(mWebGL.mNeedsFakeNoAlpha) << 3);
    }
    driverDepthTest &= !mWebGL.mNeedsFakeNoDepth;
    driverStencilTest &= !mWebGL.mNeedsFakeNoStencil;
  }

  const auto& gl = mWebGL.gl;
  mWebGL.DoColorMask(Some(0), driverColorMask0);
  if (mWebGL.mDriverDepthTest != driverDepthTest) {
    // "When disabled, the depth comparison and subsequent possible updates to
    // the
    //  depth buffer value are bypassed and the fragment is passed to the next
    //  operation." [GLES 3.0.5, p177]
    mWebGL.mDriverDepthTest = driverDepthTest;
    gl->SetEnabled(LOCAL_GL_DEPTH_TEST, mWebGL.mDriverDepthTest);
  }
  if (mWebGL.mDriverStencilTest != driverStencilTest) {
    // "When disabled, the stencil test and associated modifications are not
    // made, and
    //  the fragment is always passed." [GLES 3.0.5, p175]
    mWebGL.mDriverStencilTest = driverStencilTest;
    gl->SetEnabled(LOCAL_GL_STENCIL_TEST, mWebGL.mDriverStencilTest);
  }
}

ScopedDrawCallWrapper::~ScopedDrawCallWrapper() {
  if (mWebGL.mBoundDrawFramebuffer) return;

  mWebGL.mResolvedDefaultFB = nullptr;
  mWebGL.mShouldPresent = true;
}

// -

void WebGLContext::ScissorRect::Apply(gl::GLContext& gl) const {
  gl.fScissor(x, y, w, h);
}

////////////////////////////////////////

IndexedBufferBinding::IndexedBufferBinding() = default;
IndexedBufferBinding::~IndexedBufferBinding() = default;

uint64_t IndexedBufferBinding::ByteCount() const {
  if (!mBufferBinding) return 0;

  uint64_t bufferSize = mBufferBinding->ByteLength();
  if (!mRangeSize)  // BindBufferBase
    return bufferSize;

  if (mRangeStart >= bufferSize) return 0;
  bufferSize -= mRangeStart;

  return std::min(bufferSize, mRangeSize);
}

////////////////////////////////////////

ScopedFBRebinder::~ScopedFBRebinder() {
  const auto fnName = [&](WebGLFramebuffer* fb) {
    return fb ? fb->mGLName : 0;
  };

  const auto& gl = mWebGL->gl;
  if (mWebGL->IsWebGL2()) {
    gl->fBindFramebuffer(LOCAL_GL_DRAW_FRAMEBUFFER,
                         fnName(mWebGL->mBoundDrawFramebuffer));
    gl->fBindFramebuffer(LOCAL_GL_READ_FRAMEBUFFER,
                         fnName(mWebGL->mBoundReadFramebuffer));
  } else {
    MOZ_ASSERT(mWebGL->mBoundDrawFramebuffer == mWebGL->mBoundReadFramebuffer);
    gl->fBindFramebuffer(LOCAL_GL_FRAMEBUFFER,
                         fnName(mWebGL->mBoundDrawFramebuffer));
  }
}

////////////////////

void DoBindBuffer(gl::GLContext& gl, const GLenum target,
                  const WebGLBuffer* const buffer) {
  gl.fBindBuffer(target, buffer ? buffer->mGLName : 0);
}

////////////////////////////////////////

bool Intersect(const int32_t srcSize, const int32_t read0,
               const int32_t readSize, int32_t* const out_intRead0,
               int32_t* const out_intWrite0, int32_t* const out_intSize) {
  MOZ_ASSERT(srcSize >= 0);
  MOZ_ASSERT(readSize >= 0);
  const auto read1 = int64_t(read0) + readSize;

  int32_t intRead0 = read0;  // Clearly doesn't need validation.
  int64_t intWrite0 = 0;
  int64_t intSize = readSize;

  if (read1 <= 0 || read0 >= srcSize) {
    // Disjoint ranges.
    intSize = 0;
  } else {
    if (read0 < 0) {
      const auto diff = int64_t(0) - read0;
      MOZ_ASSERT(diff >= 0);
      intRead0 = 0;
      intWrite0 = diff;
      intSize -= diff;
    }
    if (read1 > srcSize) {
      const auto diff = int64_t(read1) - srcSize;
      MOZ_ASSERT(diff >= 0);
      intSize -= diff;
    }

    if (!CheckedInt<int32_t>(intWrite0).isValid() ||
        !CheckedInt<int32_t>(intSize).isValid()) {
      return false;
    }
  }

  *out_intRead0 = intRead0;
  *out_intWrite0 = intWrite0;
  *out_intSize = intSize;
  return true;
}

// --

uint64_t AvailGroups(const uint64_t totalAvailItemBytes,
                     const uint64_t firstItemOffset, const uint32_t groupSize,
                     const uint32_t groupStride) {
  MOZ_ASSERT(groupSize && groupStride);

  if (totalAvailItemBytes <= firstItemOffset) {
    return 0;
  }

  const size_t availItemBytes = totalAvailItemBytes - firstItemOffset;
  if (availItemBytes < groupSize) {
    return 0;
  }

  return (availItemBytes - groupSize) / groupStride + 1;
}

////////////////////////////////////////////////////////////////////////////////

const char* WebGLContext::FuncName() const {
  const char* ret;
  if (mFuncScope) [[likely]] {
    ret = mFuncScope->mFuncName;
  } else {
    ret = "<unknown function>";
  }
  return ret;
}

// -

WebGLContext::FuncScope::FuncScope(const WebGLContext& webgl,
                                   const char* const funcName)
    : mWebGL(webgl), mFuncName(bool(mWebGL.mFuncScope) ? nullptr : funcName) {
  if (!mFuncName) return;
  mWebGL.mFuncScope = this;
}

WebGLContext::FuncScope::~FuncScope() {
  if (mBindFailureGuard) {
    gfxCriticalError() << "mBindFailureGuard failure: Early exit from "
                       << mWebGL.FuncName();
  }

  if (!mFuncName) return;
  mWebGL.mFuncScope = nullptr;
}

// --

bool ClientWebGLContext::IsXRCompatible() const { return mXRCompatible; }

already_AddRefed<dom::Promise> ClientWebGLContext::MakeXRCompatible(
    ErrorResult& aRv) {
  const FuncScope funcScope(*this, "MakeXRCompatible");
  nsCOMPtr<nsIGlobalObject> global = GetParentObject();
  if (!global) {
    aRv.ThrowInvalidAccessError(
        "Using a WebGL context that is not attached to either a canvas or an "
        "OffscreenCanvas");
    return nullptr;
  }
  RefPtr<dom::Promise> promise = dom::Promise::Create(global, aRv);
  NS_ENSURE_TRUE(!aRv.Failed(), nullptr);

  if (IsContextLost()) {
    promise->MaybeRejectWithInvalidStateError(
        "Can not make context XR compatible when context is already lost.");
    return promise.forget();
  }

  // TODO: Bug 1580258 - WebGLContext.MakeXRCompatible needs to switch to
  //                     the device connected to the XR hardware
  // This should update `options` and lose+restore the context.
  mXRCompatible = true;
  promise->MaybeResolveWithUndefined();
  return promise.forget();
}

// --

webgl::AvailabilityRunnable& ClientWebGLContext::EnsureAvailabilityRunnable()
    const {
  if (!mAvailabilityRunnable) {
    mAvailabilityRunnable = new webgl::AvailabilityRunnable(this);
    auto forgettable = mAvailabilityRunnable;
    NS_DispatchToCurrentThread(forgettable.forget());
  }
  return *mAvailabilityRunnable;
}

webgl::AvailabilityRunnable::AvailabilityRunnable(
    const ClientWebGLContext* const webgl)
    : DiscardableRunnable("webgl::AvailabilityRunnable"), mWebGL(webgl) {}

webgl::AvailabilityRunnable::~AvailabilityRunnable() {
  MOZ_ASSERT(mQueries.empty());
  MOZ_ASSERT(mSyncs.empty());
}

nsresult webgl::AvailabilityRunnable::Run() {
  for (const auto& cur : mQueries) {
    if (!cur) continue;
    cur->mCanBeAvailable = true;
  }
  mQueries.clear();

  for (const auto& cur : mSyncs) {
    if (!cur) continue;
    cur->mCanBeAvailable = true;
  }
  mSyncs.clear();

  if (mWebGL) {
    mWebGL->mAvailabilityRunnable = nullptr;
  }
  return NS_OK;
}

// -

void WebGLContext::JsWarning(const std::string& text) const {
  if (mHost) {
    mHost->JsWarning(text);
  }
#ifdef DEBUG
  if (!mHost) {
    NS_WARNING(text.c_str());
  }
#endif
}

void WebGLContext::GenerateErrorImpl(const GLenum errOrWarning,
                                     const std::string& text) const {
  auto err = errOrWarning;
  bool isPerfWarning = false;
  if (err == webgl::kErrorPerfWarning) {
    err = 0;
    isPerfWarning = true;
  }

  if (err && mFuncScope && mFuncScope->mBindFailureGuard) {
    gfxCriticalError() << "mBindFailureGuard failure: Generating error "
                       << EnumString(err) << ": " << text;
  }

  /* ES2 section 2.5 "GL Errors" states that implementations can have
   * multiple 'flags', as errors might be caught in different parts of
   * a distributed implementation.
   * We're signing up as a distributed implementation here, with
   * separate flags for WebGL and the underlying GLContext.
   */
  if (!mWebGLError) mWebGLError = err;

  if (!mHost) return;  // Impossible?

  // -

  const auto ShouldWarn = [&]() {
    if (isPerfWarning) {
      return ShouldGeneratePerfWarnings();
    }
    return ShouldGenerateWarnings();
  };
  if (!ShouldWarn()) return;

  // -

  auto* pNumWarnings = &mWarningCount;
  const char* warningsType = "warnings";
  if (isPerfWarning) {
    pNumWarnings = &mNumPerfWarnings;
    warningsType = "perf warnings";
  }

  if (isPerfWarning) {
    const auto perfText = std::string("WebGL perf warning: ") + text;
    JsWarning(perfText);
  } else {
    JsWarning(text);
  }
  *pNumWarnings += 1;

  if (!ShouldWarn()) {
    const auto& msg = nsPrintfCString(
        "After reporting %i, no further %s will be reported for this WebGL "
        "context.",
        int(*pNumWarnings), warningsType);
    JsWarning(ToString(msg));
  }
}

// -

Maybe<std::string> WebGLContext::GetString(const GLenum pname) const {
  const WebGLContext::FuncScope funcScope(*this, "getParameter");
  if (IsContextLost()) return {};

  const auto FromRaw = [](const char* const raw) -> Maybe<std::string> {
    if (!raw) return {};
    return Some(std::string(raw));
  };

  switch (pname) {
    case LOCAL_GL_EXTENSIONS: {
      if (!gl->IsCoreProfile()) {
        const auto rawExt = (const char*)gl->fGetString(LOCAL_GL_EXTENSIONS);
        return FromRaw(rawExt);
      }
      std::string ret;
      const auto& numExts = gl->GetIntAs<GLuint>(LOCAL_GL_NUM_EXTENSIONS);
      for (GLuint i = 0; i < numExts; i++) {
        const auto rawExt =
            (const char*)gl->fGetStringi(LOCAL_GL_EXTENSIONS, i);
        if (!rawExt) continue;

        if (i > 0) {
          ret += " ";
        }
        ret += rawExt;
      }
      return Some(std::move(ret));
    }

    case LOCAL_GL_RENDERER:
    case LOCAL_GL_VENDOR:
    case LOCAL_GL_VERSION: {
      const auto raw = (const char*)gl->fGetString(pname);
      return FromRaw(raw);
    }

    case dom::MOZ_debug_Binding::WSI_INFO: {
      nsCString info;
      gl->GetWSIInfo(&info);
      return Some(std::string(info.View()));
    }

    case dom::MOZ_debug_Binding::CONTEXT_TYPE: {
      gl::GLContextType ctxType = gl->GetContextType();
      switch (ctxType) {
        case gl::GLContextType::Unknown:
          return Some("unknown"_ns);
        case gl::GLContextType::WGL:
          return Some("wgl"_ns);
        case gl::GLContextType::CGL:
          return Some("cgl"_ns);
        case gl::GLContextType::GLX:
          return Some("glx"_ns);
        case gl::GLContextType::EGL:
          return Some("egl"_ns);
        case gl::GLContextType::EAGL:
          return Some("eagl"_ns);
      }
      return Some("unknown"_ns);
    }

    default:
      ErrorInvalidEnumArg("pname", pname);
      return {};
  }
}

// ---------------------------------

Maybe<webgl::IndexedName> webgl::ParseIndexed(const std::string& str) {
  // Check if the string ends with a close bracket
  if (str.size() < 2 || str.back() != ']') {
    return {};
  }
  // Search for the open bracket, only allow digits between brackets
  const size_t closeBracket = str.size() - 1;
  size_t openBracket = closeBracket;
  for (;;) {
    char c = str[--openBracket];
    if (isdigit(c)) {
      if (openBracket <= 0) {
        // At the beginning of string without an open bracket
        return {};
      }
    } else if (c == '[') {
      // Found the open bracket
      break;
    } else {
      // Found a non-digit
      return {};
    }
  }

  // Ensure non-empty digit sequence
  size_t firstDigit = openBracket + 1;
  if (firstDigit >= closeBracket) {
    return {};
  }
  const auto index =
      std::stoull(str.substr(firstDigit, closeBracket - firstDigit));
  std::string name = str.substr(0, openBracket);
  return Some(webgl::IndexedName{name, index});
}

// ExplodeName("foo.bar[3].x") -> ["foo", ".", "bar", "[", "3", "]", ".", "x"]
static std::vector<std::string> ExplodeName(const std::string& str) {
  std::vector<std::string> ret;
  size_t curPos = 0;
  while (curPos < str.size()) {
    // Find the next separator
    size_t nextPos = str.find_first_of(".[]", curPos);
    if (nextPos == std::string::npos) {
      // If no separator found, add remaining substring
      ret.push_back(str.substr(curPos));
      break;
    }
    // Add string between separators, if not empty
    if (curPos < nextPos) {
      ret.push_back(str.substr(curPos, nextPos - curPos));
    }
    // Add the separator
    ret.push_back(str.substr(nextPos, 1));
    curPos = nextPos + 1;
  }
  return ret;
}

//-

// #define DUMP_MakeLinkResult

webgl::LinkActiveInfo GetLinkActiveInfo(
    gl::GLContext& gl, const GLuint prog, const bool webgl2,
    const std::unordered_map<std::string, std::string>& nameUnmap) {
  webgl::LinkActiveInfo ret;
  [&]() {
    const auto fnGetProgramui = [&](const GLenum pname) {
      GLint ret = 0;
      gl.fGetProgramiv(prog, pname, &ret);
      return static_cast<uint32_t>(ret);
    };

    std::vector<char> stringBuffer(1);
    const auto fnEnsureCapacity = [&](const GLenum pname) {
      const auto maxWithNull = fnGetProgramui(pname);
      if (maxWithNull > stringBuffer.size()) {
        stringBuffer.resize(maxWithNull);
      }
    };

    fnEnsureCapacity(LOCAL_GL_ACTIVE_ATTRIBUTE_MAX_LENGTH);
    fnEnsureCapacity(LOCAL_GL_ACTIVE_UNIFORM_MAX_LENGTH);
    if (webgl2) {
      fnEnsureCapacity(LOCAL_GL_ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH);
      fnEnsureCapacity(LOCAL_GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH);
    }

    // -

    const auto fnUnmapName = [&](const std::string& mappedName) {
      const auto parts = ExplodeName(mappedName);

      std::ostringstream ret;
      for (const auto& part : parts) {
        const auto maybe = MaybeFind(nameUnmap, part);
        if (maybe) {
          ret << *maybe;
        } else {
          ret << part;
        }
      }
      return ret.str();
    };

    // -

    {
      const auto count = fnGetProgramui(LOCAL_GL_ACTIVE_ATTRIBUTES);
      ret.activeAttribs.reserve(count);
      for (const auto i : IntegerRange(count)) {
        GLsizei lengthWithoutNull = 0;
        GLint elemCount = 0;  // `size`
        GLenum elemType = 0;  // `type`
        gl.fGetActiveAttrib(prog, i, stringBuffer.size(), &lengthWithoutNull,
                            &elemCount, &elemType, stringBuffer.data());
        if (!elemType) {
          const auto error = gl.fGetError();
          if (error != LOCAL_GL_CONTEXT_LOST) {
            gfxCriticalError() << "Failed to do glGetActiveAttrib: " << error;
          }
          return;
        }
        const auto mappedName =
            std::string(stringBuffer.data(), lengthWithoutNull);
        const auto userName = fnUnmapName(mappedName);

        auto loc = gl.fGetAttribLocation(prog, mappedName.c_str());
        if (mappedName.find("gl_") == 0) {
          // Bug 1328559: Appears problematic on ANGLE and OSX, but not Linux or
          // Win+GL.
          loc = -1;
        }

#ifdef DUMP_MakeLinkResult
        printf_stderr("[attrib %u/%u] @%i %s->%s\n", i, count, loc,
                      userName.c_str(), mappedName.c_str());
#endif
        webgl::ActiveAttribInfo info;
        info.elemType = elemType;
        info.elemCount = elemCount;
        info.name = userName;
        info.location = loc;
        info.baseType = webgl::ToAttribBaseType(info.elemType);
        ret.activeAttribs.push_back(std::move(info));
      }
    }

    // -

    {
      const auto count = fnGetProgramui(LOCAL_GL_ACTIVE_UNIFORMS);
      ret.activeUniforms.reserve(count);

      std::vector<GLint> blockIndexList(count, -1);
      std::vector<GLint> blockOffsetList(count, -1);
      std::vector<GLint> blockArrayStrideList(count, -1);
      std::vector<GLint> blockMatrixStrideList(count, -1);
      std::vector<GLint> blockIsRowMajorList(count, 0);

      if (webgl2 && count) {
        std::vector<GLuint> activeIndices;
        activeIndices.reserve(count);
        for (const auto i : IntegerRange(count)) {
          activeIndices.push_back(i);
        }

        gl.fGetActiveUniformsiv(
            prog, activeIndices.size(), activeIndices.data(),
            LOCAL_GL_UNIFORM_BLOCK_INDEX, blockIndexList.data());

        gl.fGetActiveUniformsiv(prog, activeIndices.size(),
                                activeIndices.data(), LOCAL_GL_UNIFORM_OFFSET,
                                blockOffsetList.data());

        gl.fGetActiveUniformsiv(
            prog, activeIndices.size(), activeIndices.data(),
            LOCAL_GL_UNIFORM_ARRAY_STRIDE, blockArrayStrideList.data());

        gl.fGetActiveUniformsiv(
            prog, activeIndices.size(), activeIndices.data(),
            LOCAL_GL_UNIFORM_MATRIX_STRIDE, blockMatrixStrideList.data());

        gl.fGetActiveUniformsiv(
            prog, activeIndices.size(), activeIndices.data(),
            LOCAL_GL_UNIFORM_IS_ROW_MAJOR, blockIsRowMajorList.data());
      }

      for (const auto i : IntegerRange(count)) {
        GLsizei lengthWithoutNull = 0;
        GLint elemCount = 0;  // `size`
        GLenum elemType = 0;  // `type`
        gl.fGetActiveUniform(prog, i, stringBuffer.size(), &lengthWithoutNull,
                             &elemCount, &elemType, stringBuffer.data());
        if (!elemType) {
          const auto error = gl.fGetError();
          if (error != LOCAL_GL_CONTEXT_LOST) {
            gfxCriticalError() << "Failed to do glGetActiveUniform: " << error;
          }
          return;
        }
        auto mappedName = std::string(stringBuffer.data(), lengthWithoutNull);

        // Get true name

        auto baseMappedName = mappedName;

        const bool isArray = [&]() {
          const auto maybe = webgl::ParseIndexed(mappedName);
          if (maybe) {
            MOZ_ASSERT(maybe->index == 0);
            baseMappedName = std::move(maybe->name);
            return true;
          }
          return false;
        }();

        const auto userName = fnUnmapName(mappedName);
        if (StartsWith(userName, "webgl_")) continue;

        // -

        webgl::ActiveUniformInfo info;
        info.elemType = elemType;
        info.elemCount = static_cast<uint32_t>(elemCount);
        info.name = userName;
        info.block_index = blockIndexList[i];
        info.block_offset = blockOffsetList[i];
        info.block_arrayStride = blockArrayStrideList[i];
        info.block_matrixStride = blockMatrixStrideList[i];
        info.block_isRowMajor = bool(blockIsRowMajorList[i]);

#ifdef DUMP_MakeLinkResult
        printf_stderr("[uniform %u/%u] %s->%s\n", i + 1, count,
                      userName.c_str(), mappedName.c_str());
#endif

        // Get uniform locations
        {
          auto locName = baseMappedName;
          const auto baseLength = locName.size();
          for (const auto i : IntegerRange(info.elemCount)) {
            if (isArray) {
              locName.erase(
                  baseLength);  // Erase previous [N], but retain capacity.
              locName += '[';
              locName += std::to_string(i);
              locName += ']';
            }
            const auto loc = gl.fGetUniformLocation(prog, locName.c_str());
            if (loc != -1) {
              info.locByIndex[i] = static_cast<uint32_t>(loc);
#ifdef DUMP_MakeLinkResult
              printf_stderr("   [%u] @%i\n", i, loc);
#endif
            }
          }
        }  // anon

        ret.activeUniforms.push_back(std::move(info));
      }  // for i
    }  // anon

    if (webgl2) {
      // -------------------------------------
      // active uniform blocks
      {
        const auto count = fnGetProgramui(LOCAL_GL_ACTIVE_UNIFORM_BLOCKS);
        ret.activeUniformBlocks.reserve(count);

        for (const auto i : IntegerRange(count)) {
          GLsizei lengthWithoutNull = 0;
          gl.fGetActiveUniformBlockName(prog, i, stringBuffer.size(),
                                        &lengthWithoutNull,
                                        stringBuffer.data());
          const auto mappedName =
              std::string(stringBuffer.data(), lengthWithoutNull);
          const auto userName = fnUnmapName(mappedName);

          // -

          auto info = webgl::ActiveUniformBlockInfo{userName};
          GLint val = 0;

          gl.fGetActiveUniformBlockiv(prog, i, LOCAL_GL_UNIFORM_BLOCK_DATA_SIZE,
                                      &val);
          info.dataSize = static_cast<uint32_t>(val);

          gl.fGetActiveUniformBlockiv(
              prog, i, LOCAL_GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS, &val);
          info.activeUniformIndices.resize(val);
          gl.fGetActiveUniformBlockiv(
              prog, i, LOCAL_GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES,
              reinterpret_cast<GLint*>(info.activeUniformIndices.data()));

          gl.fGetActiveUniformBlockiv(
              prog, i, LOCAL_GL_UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER,
              &val);
          info.referencedByVertexShader = bool(val);

          gl.fGetActiveUniformBlockiv(
              prog, i, LOCAL_GL_UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER,
              &val);
          info.referencedByFragmentShader = bool(val);

          ret.activeUniformBlocks.push_back(std::move(info));
        }  // for i
      }  // anon

      // -------------------------------------
      // active tf varyings
      {
        const auto count = fnGetProgramui(LOCAL_GL_TRANSFORM_FEEDBACK_VARYINGS);
        ret.activeTfVaryings.reserve(count);

        for (const auto i : IntegerRange(count)) {
          GLsizei lengthWithoutNull = 0;
          GLsizei elemCount = 0;  // `size`
          GLenum elemType = 0;    // `type`
          gl.fGetTransformFeedbackVarying(prog, i, stringBuffer.size(),
                                          &lengthWithoutNull, &elemCount,
                                          &elemType, stringBuffer.data());
          const auto mappedName =
              std::string(stringBuffer.data(), lengthWithoutNull);
          const auto userName = fnUnmapName(mappedName);

          ret.activeTfVaryings.push_back(
              {elemType, static_cast<uint32_t>(elemCount), userName});
        }
      }
    }  // if webgl2
  }();
  return ret;
}

nsCString ToCString(const std::string& s) {
  return nsCString(s.data(), s.size());
}

webgl::CompileResult WebGLContext::GetCompileResult(
    const WebGLShader& shader) const {
  webgl::CompileResult ret;
  [&]() {
    ret.pending = false;
    const auto& info = shader.CompileResults();
    if (!info) return;
    if (!info->mValid) {
      ret.log = info->mInfoLog.c_str();
      return;
    }
    // TODO: These could be large and should be made fallible.
    ret.translatedSource = ToCString(info->mObjectCode);
    ret.log = ToCString(shader.CompileLog());
    if (!shader.IsCompiled()) return;
    ret.success = true;
  }();
  return ret;
}

webgl::LinkResult WebGLContext::GetLinkResult(const WebGLProgram& prog) const {
  webgl::LinkResult ret;
  [&]() {
    ret.pending = false;  // Link status polling not yet implemented.
    ret.log = ToCString(prog.LinkLog());
    const auto& info = prog.LinkInfo();
    if (!info) return;
    ret.success = true;
    ret.active = info->active;
    ret.tfBufferMode = info->transformFeedbackBufferMode;
  }();
  return ret;
}

// -

GLint WebGLContext::GetFragDataLocation(const WebGLProgram& prog,
                                        const std::string& userName) const {
  const auto err = CheckGLSLVariableName(IsWebGL2(), userName);
  if (err) {
    GenerateError(err->type, "%s", err->info.c_str());
    return -1;
  }

  const auto& info = prog.LinkInfo();
  if (!info) return -1;
  const auto& nameMap = info->nameMap;

  const auto parts = ExplodeName(userName);

  std::ostringstream ret;
  for (const auto& part : parts) {
    const auto maybe = MaybeFind(nameMap, part);
    if (maybe) {
      ret << *maybe;
    } else {
      ret << part;
    }
  }
  const auto mappedName = ret.str();

  if (gl->WorkAroundDriverBugs() && gl->IsMesa()) {
    // Mesa incorrectly generates INVALID_OPERATION for gl_ prefixes here.
    if (mappedName.find("gl_") == 0) {
      return -1;
    }
  }

  return gl->fGetFragDataLocation(prog.mGLName, mappedName.c_str());
}

// -

WebGLContextBoundObject::WebGLContextBoundObject(WebGLContext* webgl)
    : mContext(webgl) {}

// -

Result<webgl::ExplicitPixelPackingState, std::string>
webgl::ExplicitPixelPackingState::ForUseWith(
    const webgl::PixelPackingState& stateOrZero, const GLenum target,
    const uvec3& subrectSize, const webgl::PackingInfo& pi,
    const Maybe<size_t> bytesPerRowStrideOverride) {
  auto state = stateOrZero;

  // Enforce the GLES alignmentInTypeElems invariant. ElemsPerRowStride below
  // assumes a in {1,2,4,8}. Callers at IPC entry points validate this but
  // alignmentInTypeElems is deserialized from IPC, so guard it here too.
  switch (state.alignmentInTypeElems) {
    case 1:
    case 2:
    case 4:
    case 8:
      break;
    default: {
      const auto text = nsPrintfCString(
          "PACK/UNPACK_ALIGNMENT must be one of [1,2,4,8], was %u.",
          state.alignmentInTypeElems);
      return Err(mozilla::ToString(text));
    }
  }

  if (!IsTexTarget3D(target)) {
    state.skipImages = 0;
    state.imageHeight = 0;
  }
  if (!state.rowLength) {
    state.rowLength = subrectSize.x;
  }
  if (!state.imageHeight) {
    state.imageHeight = subrectSize.y;
  }

  if (!std::in_range<GLint>(state.rowLength) ||
      !std::in_range<GLint>(state.imageHeight) ||
      !std::in_range<GLint>(state.skipPixels) ||
      !std::in_range<GLint>(state.skipRows) ||
      !std::in_range<GLint>(state.skipImages)) {
    return Err("pixelStorei params must be GLint.");
  }

  // -

  const auto mpii = PackingInfoInfo::For(pi);
  if (!mpii) {
    const auto text =
        nsPrintfCString("Invalid pi: { 0x%x, 0x%x}", pi.format, pi.type);
    return Err(mozilla::ToString(text));
  }
  const auto pii = *mpii;
  const auto bytesPerPixel = pii.BytesPerPixel();

  const auto ElemsPerRowStride = [&]() {
    // GLES 3.0.6 p116:
    // p: `Elem*` pointer to the first element of the first row
    // N: row number, starting at 0
    // l: groups (pixels) per row
    // n: elements per group (pixel) in [1,2,3,4]
    // s: bytes per element in [1,2,4,8]
    // a: UNPACK_ALIGNMENT in [1,2,4,8]
    // Pointer to first element of Nth row: p + N*k
    // k(s>=a): n*l
    // k(s<a): a/s * ceil(s*n*l/a)
    const auto n__elemsPerPixel = pii.elementsPerPixel;
    const auto l__pixelsPerRow = state.rowLength;
    const auto a__alignment = state.alignmentInTypeElems;
    const auto s__bytesPerElem = pii.bytesPerElement;

    const auto nl = CheckedInt<size_t>(n__elemsPerPixel) * l__pixelsPerRow;
    auto k__elemsPerRowStride = nl;
    if (s__bytesPerElem < a__alignment) {
      // k = a/s * ceil(s*n*l/a)
      k__elemsPerRowStride =
          a__alignment / s__bytesPerElem *
          ((nl * s__bytesPerElem + a__alignment - 1) / a__alignment);
    }
    return k__elemsPerRowStride;
  };

  // -

  if (bytesPerRowStrideOverride) {  // E.g. HTMLImageElement
    const size_t bytesPerRowStrideRequired = *bytesPerRowStrideOverride;
    // We have to reverse-engineer an ALIGNMENT and ROW_LENGTH for this.

    // GL does this in elems not bytes, so we should too.
    MOZ_RELEASE_ASSERT(bytesPerRowStrideRequired % pii.bytesPerElement == 0);
    const auto elemsPerRowStrideRequired =
        bytesPerRowStrideRequired / pii.bytesPerElement;

    state.rowLength = bytesPerRowStrideRequired / bytesPerPixel;
    state.alignmentInTypeElems = 8;
    while (true) {
      const auto elemPerRowStride = ElemsPerRowStride();
      if (elemPerRowStride.isValid() &&
          elemPerRowStride.value() == elemsPerRowStrideRequired) {
        break;
      }
      state.alignmentInTypeElems /= 2;
      if (!state.alignmentInTypeElems) {
        const auto text = nsPrintfCString(
            "No valid alignment found: pi: { 0x%x, 0x%x},"
            " bytesPerRowStrideRequired: %zu",
            pi.format, pi.type, bytesPerRowStrideRequired);
        return Err(mozilla::ToString(text));
      }
    }
  }

  // -

  const auto usedPixelsPerRow =
      CheckedInt<size_t>(state.skipPixels) + subrectSize.x;
  if (!usedPixelsPerRow.isValid() ||
      usedPixelsPerRow.value() > state.rowLength) {
    return Err("UNPACK_SKIP_PIXELS + width > UNPACK_ROW_LENGTH.");
  }

  if (subrectSize.y > state.imageHeight) {
    return Err("height > UNPACK_IMAGE_HEIGHT.");
  }
  // The spec doesn't bound SKIP_ROWS + height <= IMAGE_HEIGHT, unfortunately.

  // -

  auto metrics = Metrics{};

  metrics.usedSize = subrectSize;
  metrics.usedPixelsPerRow = usedPixelsPerRow.value();
  metrics.bytesPerPixel = BytesPerPixel(pi);

  // -

  const auto elemsPerRowStride = ElemsPerRowStride();
  const auto bytesPerRowStride = pii.bytesPerElement * elemsPerRowStride;
  const auto maxBytesPerRow = StaticPrefs::webgl_max_bytes_per_row();
  if (!bytesPerRowStride.isValid() ||
      (maxBytesPerRow > 0 && bytesPerRowStride.value() > maxBytesPerRow)) {
    return Err("ROW_LENGTH or width too large for packing.");
  }
  metrics.bytesPerRowStride = bytesPerRowStride.value();

  // -

  const auto firstImageTotalRows =
      CheckedInt<size_t>(state.skipRows) + metrics.usedSize.y;
  const auto totalImages =
      CheckedInt<size_t>(state.skipImages) + metrics.usedSize.z;
  auto totalRows = CheckedInt<size_t>(0);
  if (metrics.usedSize.y && metrics.usedSize.z) {
    totalRows = firstImageTotalRows + state.imageHeight * (totalImages - 1);
  }
  if (!totalRows.isValid()) {
    return Err(
        "SKIP_ROWS, height, IMAGE_HEIGHT, SKIP_IMAGES, or depth too large for "
        "packing.");
  }
  metrics.totalRows = totalRows.value();

  // -

  const auto totalBytesStrided = totalRows * metrics.bytesPerRowStride;
  if (!totalBytesStrided.isValid()) {
    return Err("Total byte count too large for packing.");
  }
  metrics.totalBytesStrided = totalBytesStrided.value();

  metrics.totalBytesUsed = metrics.totalBytesStrided;
  if (metrics.usedSize.x && metrics.usedSize.y && metrics.usedSize.z) {
    const auto usedBytesPerRow =
        usedPixelsPerRow.value() * metrics.bytesPerPixel;
    metrics.totalBytesUsed -= metrics.bytesPerRowStride;
    metrics.totalBytesUsed += usedBytesPerRow;
  }

  // -

  return {{state, metrics}};
}

GLuint WebGLContext::SamplerLinear() const {
  if (!mSamplerLinear) {
    mSamplerLinear = std::make_unique<gl::Sampler>(*gl);
    gl->fSamplerParameteri(mSamplerLinear->name, LOCAL_GL_TEXTURE_MAG_FILTER,
                           LOCAL_GL_LINEAR);
    gl->fSamplerParameteri(mSamplerLinear->name, LOCAL_GL_TEXTURE_MIN_FILTER,
                           LOCAL_GL_LINEAR);
    gl->fSamplerParameteri(mSamplerLinear->name, LOCAL_GL_TEXTURE_WRAP_S,
                           LOCAL_GL_CLAMP_TO_EDGE);
    gl->fSamplerParameteri(mSamplerLinear->name, LOCAL_GL_TEXTURE_WRAP_T,
                           LOCAL_GL_CLAMP_TO_EDGE);
    gl->fSamplerParameteri(mSamplerLinear->name, LOCAL_GL_TEXTURE_WRAP_R,
                           LOCAL_GL_CLAMP_TO_EDGE);
  }
  return mSamplerLinear->name;
}

}  // namespace mozilla
