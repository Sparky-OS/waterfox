/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_dom_XRSession_h_
#define mozilla_dom_XRSession_h_

#include <array>

#include "gfxVR.h"
#include "mozilla/DOMEventTargetHelper.h"
#include "mozilla/dom/WebXRBinding.h"
#include "nsRefreshObservers.h"

class nsIDOMEventListener;
class nsRefreshDriver;

namespace mozilla {
namespace gfx {
class VRDisplayClient;
class VRDisplayPresentation;
}  // namespace gfx
namespace dom {

class Event;
class HTMLCanvasElement;
class XRSystem;
enum class XREye : uint8_t;
enum class XRReferenceSpaceType : uint8_t;
enum class XRSessionMode : uint8_t;
enum class XRVisibilityState : uint8_t;
class XRFrame;
class XRFrameRequestCallback;
class XRInputSource;
class XRInputSourceArray;
class XRLayer;
struct XRReferenceSpaceOptions;
class XRRenderState;
struct XRRenderStateInit;
class XRSpace;
class XRViewerPose;

class XRSession final : public DOMEventTargetHelper, public nsARefreshObserver {
 public:
  NS_DECL_ISUPPORTS_INHERITED
  NS_DECL_CYCLE_COLLECTION_CLASS_INHERITED(XRSession, DOMEventTargetHelper)

 private:
  explicit XRSession(
      nsPIDOMWindowInner* aWindow, XRSystem* aXRSystem,
      nsRefreshDriver* aRefreshDriver, gfx::VRDisplayClient* aClient,
      uint32_t aPresentationGroup,
      const nsTArray<XRReferenceSpaceType>& aEnabledReferenceSpaceTypes);

 public:
  static already_AddRefed<XRSession> CreateInlineSession(
      nsPIDOMWindowInner* aWindow, XRSystem* aXRSystem,
      const nsTArray<XRReferenceSpaceType>& aEnabledReferenceSpaceTypes);
  static already_AddRefed<XRSession> CreateImmersiveSession(
      nsPIDOMWindowInner* aWindow, XRSystem* aXRSystem,
      gfx::VRDisplayClient* aClient, uint32_t aPresentationGroup,
      const nsTArray<XRReferenceSpaceType>& aEnabledReferenceSpaceTypes);

  // WebIDL Boilerplate
  JSObject* WrapObject(JSContext* aCx,
                       JS::Handle<JSObject*> aGivenProto) override;

  // WebIDL Attributes
  XRVisibilityState VisibilityState() const;
  XRRenderState* RenderState();
  XRInputSourceArray* InputSources();
  Nullable<float> GetFrameRate();
  void GetSupportedFrameRates(JSContext* aJSContext,
                              JS::MutableHandle<JSObject*> aRetval);

  // WebIDL Methods
  void UpdateRenderState(const XRRenderStateInit& aNewState, ErrorResult& aRv);
  already_AddRefed<Promise> RequestReferenceSpace(
      const XRReferenceSpaceType& aReferenceSpaceType, ErrorResult& aRv);
  int32_t RequestAnimationFrame(XRFrameRequestCallback& aCallback,
                                mozilla::ErrorResult& aError);
  void CancelAnimationFrame(int32_t aHandle, mozilla::ErrorResult& aError);
  already_AddRefed<Promise> End(ErrorResult& aRv);
  already_AddRefed<Promise> UpdateTargetFrameRate(float aRate,
                                                  ErrorResult& aRv);

  // WebIDL Events
  IMPL_EVENT_HANDLER(end);
  IMPL_EVENT_HANDLER(inputsourceschange);
  IMPL_EVENT_HANDLER(select);
  IMPL_EVENT_HANDLER(selectstart);
  IMPL_EVENT_HANDLER(selectend);
  IMPL_EVENT_HANDLER(squeeze);
  IMPL_EVENT_HANDLER(squeezestart);
  IMPL_EVENT_HANDLER(squeezeend);
  IMPL_EVENT_HANDLER(visibilitychange);

  // Non WebIDL Members
  gfx::VRDisplayClient* GetDisplayClient() const;
  XRRenderState* GetActiveRenderState() const;
  bool IsEnded() const;
  bool IsImmersive() const;
  MOZ_CAN_RUN_SCRIPT
  void StartFrame();
  void ExitPresent();
  RefPtr<XRViewerPose> PooledViewerPose(const gfx::Matrix4x4Double& aTransform,
                                        bool aEmulatedPosition);
  bool CanReportPoses() const;

  // The flat stereo display (gfx/vr/service/FlatSession) and inline-stereo:
  // each eye looks through a window from the viewer's seat, the screen for an
  // immersive session and the output canvas for an inline-stereo one. The
  // frustums share that window, the screen plane, and each eye sits half the
  // separation to its side (WebXR is in metres).
  struct WindowViews {
    std::array<gfx::VRFieldOfView, gfx::VRDisplayState::NumEyes> mFieldOfView;
    std::array<gfx::Point3D, gfx::VRDisplayState::NumEyes> mOffset;
    gfx::IntSize mEyeResolution;
    // False until the display's depth has been read (a pose is not reported
    // before: WebXR 5.1 XRFrame.getViewerPose may return null).
    bool mReady = true;
  };
  bool IsFlat() const;
  bool IsInlineStereo() const { return mInlineStereo; }
  void SetInlineStereo(bool aInlineStereo) { mInlineStereo = aInlineStereo; }
  WindowViews GetWindowViews() const;
  double FlatScenePlaneMm(double aDefault) const;
  // An immersive session on the flat display: this frame's separation and
  // screen plane, in millimetres, fitted to the person's depth limits from
  // the depth of the frames the page drew (FitFlatViews).
  bool FlatFit(double aWidthMm, double aViewerMm, double* aSeparationMm,
               double* aPlaneMm) const;
  // With no controllers, the viewer turns with the mouse and moves with the
  // keys and the wheel; this is the viewer's pose in the session's space.
  gfx::QuaternionDouble FlatOrientation() const;
  const gfx::PointDouble3D& FlatPosition() const { return mFlatPosition; }
  void HandleFlatInput(Event& aEvent);

  // nsARefreshObserver
  MOZ_CAN_RUN_SCRIPT
  void WillRefresh(mozilla::TimeStamp aTime) override;

 protected:
  virtual ~XRSession();
  void LastRelease() override;
  void DisconnectFromOwner() override;
  void Shutdown();
  void ExitPresentInternal();
  void ApplyPendingRenderState();
  void StartFlatPresentation(HTMLCanvasElement* aCanvas);
  void StopFlatPresentation();
  RefPtr<XRFrame> PooledFrame();
  RefPtr<XRSystem> mXRSystem;
  bool mShutdown;
  bool mEnded;
  RefPtr<nsRefreshDriver> mRefreshDriver;
  RefPtr<gfx::VRDisplayClient> mDisplayClient;
  RefPtr<gfx::VRDisplayPresentation> mDisplayPresentation;
  RefPtr<XRRenderState> mActiveRenderState;
  RefPtr<XRRenderState> mPendingRenderState;
  RefPtr<XRInputSourceArray> mInputSources;

  struct XRFrameRequest {
    XRFrameRequest(mozilla::dom::XRFrameRequestCallback& aCallback,
                   int32_t aHandle)
        : mCallback(&aCallback), mHandle(aHandle) {}
    MOZ_CAN_RUN_SCRIPT
    void Call(const DOMHighResTimeStamp& aTimeStamp, XRFrame& aFrame);

    // Comparator operators to allow RemoveElementSorted with an
    // integer argument on arrays of XRFrameRequest
    bool operator==(int32_t aHandle) const { return mHandle == aHandle; }
    bool operator<(int32_t aHandle) const { return mHandle < aHandle; }

    RefPtr<mozilla::dom::XRFrameRequestCallback> mCallback;
    int32_t mHandle;
  };

  int32_t mFrameRequestCallbackCounter;
  nsTArray<XRFrameRequest> mFrameRequestCallbacks;
  mozilla::TimeStamp mStartTimeStamp;
  nsTArray<XRReferenceSpaceType> mEnabledReferenceSpaceTypes;
  nsTArray<RefPtr<XRViewerPose>> mViewerPosePool;
  uint32_t mViewerPosePoolIndex;
  nsTArray<RefPtr<XRFrame>> mFramePool;
  uint32_t mFramePoolIndex;

  bool mInlineStereo = false;
  // The canvas an immersive session on the flat display shows full screen.
  RefPtr<HTMLCanvasElement> mFlatCanvas;
  bool mFlatFullscreen = false;
  // The session's canvas was not in the page: the browser put it there.
  bool mFlatCanvasInserted = false;
  RefPtr<nsIDOMEventListener> mFlatInput;
  double mFlatYaw = 0.0;
  double mFlatPitch = 0.0;
  gfx::PointDouble3D mFlatPosition;

  // The display's depth for the mode, size and strength it was asked for,
  // read by libstereo-policy in the parent process (the one source the
  // desktop reads too); the key tells what it answers.
  struct FlatDepth {
    bool mReady = false;
    uint64_t mKey = 0;
    double mSunkPx = 0;
    double mPoppedPx = 0;
    int32_t mViewingDistanceMm = 0;
  };
  mutable FlatDepth mFlatDepth;
  mutable uint64_t mFlatDepthAsked = 0;
  mutable double mFlatScenePlaneMm = 0;
  mutable bool mFlatSizeNoticed = false;
  // What the fit of an immersive session on the flat display starts from,
  // taken once a frame (FitFlatViews) and read by GetWindowViews: the nearest
  // and the farthest pixel of the last frame looked at, in millimetres along
  // the view (the farthest as its inverse, 0 for a pixel at the far plane, at
  // infinity), and the person's limits for the window. A frame that shows
  // nothing nearer than the far plane keeps the one before.
  struct FlatFitState {
    bool mFitted = false;
    double mNearestMm = 0;
    double mFarthestInverse = 0;
    double mSunkPx = 0;
    double mPoppedPx = 0;
  };
  FlatFitState mFlatFit;
  bool mFlatUnfittedTold = false;
  void FitFlatViews();
  void AskFlatDepth(int32_t aKind, int32_t aWidthMm, int32_t aHeightMm,
                    uint32_t aStrength, uint64_t aKey) const;
  // Tells the page's document (the browser's own UI listens) that the flat
  // display's immersive session began or ended.
  void NotifyFlatSession(bool aStarted);
};

}  // namespace dom
}  // namespace mozilla

#endif  // mozilla_dom_XRSession_h_
