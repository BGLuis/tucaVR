#pragma once
// Included inside the anonymous namespace of vr_player_app_vulkan.cpp.
// Do NOT add #include directives here: any header that opens a namespace (such as
// `namespace vrplayer`) would be nested under `(anonymous namespace)::vrplayer` and
// shadow `::vrplayer` for the rest of the translation unit. Add all includes at
// global scope at the top of vr_player_app_vulkan.cpp instead.

extern std::atomic<bool> g_requestControlsPanelVisible;
extern std::atomic<bool> g_resetScreenPositionRequested;
extern std::atomic<bool> g_setScreenTransformRequested;
extern std::atomic<bool> g_bedModeEnabled;
extern std::atomic<int32_t> g_dominantHandMode;
extern std::atomic<bool> g_recenterRequested;
extern std::atomic<float> g_screenCurvature;
extern std::atomic<bool> g_screenCurvatureDirty;
extern std::atomic<float> g_requestedScreenPosX;
extern std::atomic<float> g_requestedScreenPosY;
extern std::atomic<float> g_requestedScreenPosZ;
extern std::atomic<float> g_requestedScreenScaleX;
extern std::atomic<float> g_requestedScreenScaleY;
extern std::atomic<bool> g_secondScreenTransformRequested;
extern std::atomic<float> g_requestedSecondScreenPosX;
extern std::atomic<float> g_requestedSecondScreenPosY;
extern std::atomic<float> g_requestedSecondScreenPosZ;
extern std::atomic<float> g_requestedSecondScreenBoundWidth;
extern std::atomic<bool> g_simulatedInputEngaged;
extern std::mutex g_simulatedInputMutex;
extern std::deque<vrplayer::SimulatedInputCommand> g_simulatedInputCommands;
extern "C" bool get_hand_tracking_enabled();

// Aspect the video screen is shown with: the viewer's forced shape, else the video's display aspect (visible size,
// sample aspect ratio and stereo packing).
inline float VideoContentAspect(const AppState& state) {
    return vrplayer::ResolveScreenAspect(
        vrplayer::CalculateContentAspectRatio(state.videoWidth, state.videoHeight, state.screenMode, state.videoSar),
        state.screenAspect);
}

// Aspect of the content currently on the virtual screen (photo, else video, else 16:9).
inline float CurrentScreenContentAspect(const AppState& state) {
    if (state.photoActive && state.photoWidth > 0 && state.photoHeight > 0) {
        return vrplayer::CalculateContentAspectRatio(state.photoWidth, state.photoHeight, state.photoScreenMode);
    }
    if (state.videoWidth > 0 && state.videoHeight > 0) {
        return VideoContentAspect(state);
    }
    return vrplayer::kDefaultAspectRatio;
}

// The second screen is a flat companion of a flat main video: while a sphere or a photo is shown it is neither drawn
// nor aimable, so the laser and the grip cannot act on a quad the user does not see.
inline bool SecondScreenShown(const AppState& state) {
    return state.second.screen.IsOpen() && !IsSphereMode(state.screenMode) &&
           !(state.photoActive && state.photoTextureReady);
}

// Visible screen scale for the given content aspect: fitted inside the user's 16:9 bounding box when the
// user chose a size, otherwise inside the environment's default bounds.
inline vrplayer::ScreenScale ComputeScreenFit(const AppState& state, float aspect) {
    return state.userCustomScreenScale
        ? vrplayer::ComputeUserBoundFit(aspect, state.userScreenBoundWidth)
        : vrplayer::ComputeFitBounds(aspect, state.baseScaleX, state.baseScaleY);
}

// Persists the screen pose together with the bounding box width (never the aspect-fitted scale), so a
// vertical video does not overwrite the saved size with a shrunken fit. Skips during environment
// transitions and tags the payload with state.currentEnvironmentId so a previous room's scale/position
// can never leak into Void or another room.
inline void NotifyScreenTransformChanged(AppState& state, const XrVector3f& pos) {
    if (::g_environmentChangeRequested.load() ||
        state.envTransitionPhase != EnvironmentTransitionPhase::IDLE) {
        return;
    }
    const float scaleX = state.userCustomScreenScale ? state.userScreenBoundWidth : state.baseScaleX;
    const float scaleY = scaleX * (9.0f / 16.0f);
    if (!state.app || !state.app->activity || !state.app->activity->vm) return;
    JNIEnv* env = nullptr;
    state.app->activity->vm->AttachCurrentThread(&env, nullptr);
    if (!env) return;

    jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
    if (vrActivityClass) {
        jmethodID method = env->GetStaticMethodID(
            vrActivityClass,
            "onNativeScreenTransformChanged",
            "(Lcom/tucavr/VRActivity;Ljava/lang/String;FFFFF)V");
        if (method) {
            jstring jEnvId = env->NewStringUTF(state.currentEnvironmentId.c_str());
            env->CallStaticVoidMethod(
                vrActivityClass, method, state.app->activity->clazz, jEnvId,
                pos.x, pos.y, pos.z, scaleX, scaleY);
            if (jEnvId) env->DeleteLocalRef(jEnvId);
        }
        env->DeleteLocalRef(vrActivityClass);
    }
}

// Second-screen counterpart of NotifyScreenTransformChanged (same environment guard, bounding box width only).
inline void NotifySecondScreenTransformChanged(AppState& state) {
    if (::g_environmentChangeRequested.load() || state.envTransitionPhase != EnvironmentTransitionPhase::IDLE ||
        !state.second.screen.IsOpen()) {
        return;
    }
    if (!state.app || !state.app->activity || !state.app->activity->vm) return;
    JNIEnv* env = nullptr;
    state.app->activity->vm->AttachCurrentThread(&env, nullptr);
    if (!env) return;

    jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
    if (vrActivityClass) {
        jmethodID method = env->GetStaticMethodID(vrActivityClass, "onNativeSecondScreenTransformChanged",
                                                  "(Lcom/tucavr/VRActivity;Ljava/lang/String;FFFF)V");
        if (method) {
            const vrplayer::VirtualScreen& screen = state.second.screen;
            jstring jEnvId = env->NewStringUTF(state.currentEnvironmentId.c_str());
            env->CallStaticVoidMethod(vrActivityClass, method, state.app->activity->clazz, jEnvId, screen.position.x,
                                      screen.position.y, screen.position.z, screen.boundWidth);
            if (jEnvId) env->DeleteLocalRef(jEnvId);
        }
        env->DeleteLocalRef(vrActivityClass);
    }
}

// Values of VRActivity.onNativeSecondScreenUnavailable's reason argument.
enum class SecondScreenUnavailableReason : int { FormatMismatch = 0, LoadFailed = 1 };

// Tells Kotlin the second screen cannot show its source (see UpdateSecondScreenFrame), so it closes the screen,
// releasing the decoder, and says why instead of leaving an empty quad behind an engaged button.
inline void NotifySecondScreenUnavailable(AppState& state, SecondScreenUnavailableReason reason) {
    if (!state.app || !state.app->activity || !state.app->activity->vm) return;
    JNIEnv* env = nullptr;
    state.app->activity->vm->AttachCurrentThread(&env, nullptr);
    if (!env) return;

    jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
    if (vrActivityClass) {
        jmethodID method =
            env->GetStaticMethodID(vrActivityClass, "onNativeSecondScreenUnavailable", "(Lcom/tucavr/VRActivity;I)V");
        if (method) {
            env->CallStaticVoidMethod(vrActivityClass, method, state.app->activity->clazz, static_cast<jint>(reason));
        }
        env->DeleteLocalRef(vrActivityClass);
    }
}

inline void NotifyScreenTransformChangedFor(AppState& state, int screenIndex) {
    if (screenIndex == vrplayer::kSecondScreenIndex) {
        NotifySecondScreenTransformChanged(state);
    } else {
        NotifyScreenTransformChanged(state, state.screenPosition);
    }
}

// Places the second screen beside the main one (see vrplayer::PlaceSecondScreen), keeping its player handle.
inline void PlaceSecondScreenBesideMain(AppState& state) {
    const uint32_t handle = state.second.screen.handle;
    state.second.screen =
        vrplayer::PlaceSecondScreen(state.screenPosition, state.screenScaleX, state.second.contentAspect);
    state.second.screen.handle = handle;
}

// Position of the screen `screenIndex`, in scene (base) space.
inline XrVector3f& ScreenPositionFor(AppState& state, int screenIndex) {
    return screenIndex == vrplayer::kSecondScreenIndex ? state.second.screen.position : state.screenPosition;
}

// Grows or shrinks the screen's 16:9 bounding box by `deltaWidth` meters and refits its content inside it.
inline void ResizeScreen(AppState& state, int screenIndex, float deltaWidth) {
    if (screenIndex == vrplayer::kSecondScreenIndex) {
        vrplayer::VirtualScreen& screen = state.second.screen;
        screen.boundWidth = vrplayer::ClampScreenBoundWidth(screen.boundWidth + deltaWidth);
        screen.scale = vrplayer::ComputeUserBoundFit(state.second.contentAspect, screen.boundWidth);
        return;
    }
    const float currentBound = state.userCustomScreenScale ? state.userScreenBoundWidth : state.baseScaleX;
    state.userScreenBoundWidth = vrplayer::ClampScreenBoundWidth(currentBound + deltaWidth);
    state.userCustomScreenScale = true;
    const auto fit = ComputeScreenFit(state, CurrentScreenContentAspect(state));
    state.screenScaleX = fit.x;
    state.screenScaleY = fit.y;
}

// Notifies Kotlin that C++ recentered/reset the current environment's screen transform so
// ScreenTransformStore does not restore a stale custom offset on the next environment switch or launch.
inline void NotifyScreenTransformReset(AppState& state) {
    if (!state.app || !state.app->activity || !state.app->activity->vm) return;
    JNIEnv* env = nullptr;
    state.app->activity->vm->AttachCurrentThread(&env, nullptr);
    if (!env) return;

    jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
    if (vrActivityClass) {
        jmethodID method = env->GetStaticMethodID(
            vrActivityClass,
            "onNativeScreenTransformReset",
            "(Lcom/tucavr/VRActivity;Ljava/lang/String;)V");
        if (method) {
            jstring jEnvId = env->NewStringUTF(state.currentEnvironmentId.c_str());
            env->CallStaticVoidMethod(vrActivityClass, method, state.app->activity->clazz, jEnvId);
            if (jEnvId) env->DeleteLocalRef(jEnvId);
        }
        env->DeleteLocalRef(vrActivityClass);
    }
}

// Timings de auto-hide/recenter — mesmos valores do caminho GLES
// (vr_player_app.cpp: kUiAutoHideSeconds/kUiFadeDuration/kRecenterHoldSeconds).
constexpr float kUiAutoHideSeconds = 5.0f;
constexpr float kUiFadeDuration = 0.35f;
constexpr float kRecenterHoldSeconds = 0.6f;

inline float MoveTowards(float current, float target, float maxDelta) {
    if (fabs(target - current) <= maxDelta) return target;
    return current + (target > current ? maxDelta : -maxDelta);
}

inline void FireHaptic(AppState& state, XrPath hand, float amplitude, XrDuration durationNs) {
    if (state.hapticAction == XR_NULL_HANDLE) return;
    XrHapticVibration vibration{XR_TYPE_HAPTIC_VIBRATION};
    vibration.amplitude = amplitude;
    vibration.duration = durationNs;
    vibration.frequency = XR_FREQUENCY_UNSPECIFIED;
    XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
    info.action = state.hapticAction;
    info.subactionPath = hand;
    xrApplyHapticFeedback(state.session, &info, (const XrHapticBaseHeader*)&vibration);
}

// Posicoes/escalas "base" dos paineis — mesmos valores do caminho GLES
// (vr_player_app.cpp: baseUiPos/baseControlsPos em Update()), pra manter os
// dois caminhos comparaveis visualmente. Transformadas por
// sceneTranslationOffset/sceneYawOffset em ComputeSceneTransforms abaixo.
//
// As posições base e parâmetros cilíndricos de UI e Controles são definidos em controls_pose.h.
constexpr XrVector3f kBaseModalPos = {0.0f, 1.35f, -1.35f};
constexpr float kModalPanelScaleX = 1.2f;
constexpr float kModalPanelScaleY = 0.9f;
constexpr float kModalDockedDistance = 2.4f;

// Transforms de cena computados uma vez por frame e compartilhados entre
// UpdateInteraction (hit-test) e DrawUiQuads (render) — antes cada um
// recalculava isso de forma independente e ja tinham divergido (Estagio
// Camera, achado da revisao pos-migracao). Os *ModelNoScale sao rigidos
// (so rotacao+translacao) de proposito: Mat4RigidInverse usada no hit-test
// assume isso, entao a escala visual e aplicada separadamente (na hora de
// desenhar via Mat4Scale, na hora de testar dividindo o ponto local).
struct SceneTransforms {
    Mat4 uiModelNoScale;
    XrVector3f uiCenter;
    XrVector3f uiNormal;
    XrQuaternionf uiOrientation;

    Mat4 controlsModelNoScale;
    XrVector3f controlsCenter;
    XrVector3f controlsNormal;
    XrQuaternionf controlsOrientation;

    Mat4 modalModelNoScale;
    XrVector3f modalCenter;
    XrVector3f modalNormal;
    float modalYaw;
    XrQuaternionf modalOrientation;

    Mat4 screenModelNoScale;
    XrVector3f screenCenter;
    XrVector3f screenNormal;
    XrQuaternionf screenOrientation;

    // Second screen (#49): same orientation as the main screen, only its position differs.
    Mat4 secondScreenModelNoScale;
    XrVector3f secondScreenCenter;

    Mat4 browserModelNoScale;
    XrVector3f browserCenter;
    XrVector3f browserNormal;
    float browserYaw;
    XrQuaternionf browserOrientation;
};

// Inicializa/reseta a pose do navegador. Deve rodar uma vez por frame antes de
// ComputeSceneTransforms, que apenas le o estado.
inline void UpdateBrowserPose(AppState& state) {
    if (!state.browserActive) {
        state.browserPoseInitialized = false;
        state.isBrowserGrabbed = false;
        return;
    }
    if (!state.browserPoseInitialized) {
        state.browserPosition = vrplayer::kBrowserSpawnLocalPosition;
        state.browserScaleX = kBrowserPanelScaleX;
        state.browserScaleY = kBrowserPanelScaleY;
        state.isBrowserGrabbed = false;
        state.browserPoseInitialized = true;
    }
}

inline SceneTransforms ComputeSceneTransforms(const AppState& state, const XrVector3f& headCenter) {
    SceneTransforms t{};

    // Anchor position: in Bed Mode (3DoF reclined), anchor is dynamically tracked to user's head position.
    // In standard cinema mode (bedModeEnabled == false), anchor is rigidly fixed at the recentered world position,
    // preserving natural 6DoF head parallax relative to the virtual theater room.
    const XrVector3f sceneAnchor = state.bedModeEnabled
        ? headCenter
        : Vec3Add(state.sceneTranslationOffset, {0.0f, 1.5f, 0.0f});

    // UI: billboard - always facing the head
    XrVector3f baseUiPos = {0.0f, 1.36f, -state.uiCylinderRadius};
    XrVector3f worldUiPos = vrplayer::BasePointToWorld(baseUiPos, sceneAnchor, state.sceneOrientationMatrix);
    XrVector3f toHead = Vec3Sub(headCenter, worldUiPos);
    toHead.y = 0.0f;
    float toHeadLen = sqrtf(toHead.x * toHead.x + toHead.z * toHead.z);
    float uiYaw = (toHeadLen > 1e-4f) ? atan2f(toHead.x / toHeadLen, toHead.z / toHeadLen) : state.sceneYawOffset;
    Mat4 uiRot = state.bedModeEnabled ? state.sceneOrientationMatrix : Mat4RotationY(uiYaw);
    t.uiModelNoScale = Mat4Multiply(Mat4Translation(worldUiPos.x, worldUiPos.y, worldUiPos.z), uiRot);
    t.uiCenter = worldUiPos;
    t.uiNormal = vrplayer::Mat4TransformVector(uiRot, {0.0f, 0.0f, 1.0f});
    t.uiOrientation = QuatFromMat4(uiRot);

    // Controls: follows scene orientation (recenter) plus fixed pitch
    XrVector3f worldControlsPos = vrplayer::ComputeControlsCenter3DoF(sceneAnchor, state.sceneOrientationMatrix, kBaseControlsPos);
    Mat4 controlsRot = vrplayer::ComputeControlsRotation3DoF(state.sceneOrientationMatrix, kControlsPitch);
    t.controlsModelNoScale = Mat4Multiply(Mat4Translation(worldControlsPos.x, worldControlsPos.y, worldControlsPos.z), controlsRot);
    t.controlsCenter = worldControlsPos;
    XrVector3f pitchedNormal = {0.0f, -sinf(kControlsPitch), cosf(kControlsPitch)};
    t.controlsNormal = vrplayer::Mat4TransformVector(state.sceneOrientationMatrix, pitchedNormal);
    t.controlsOrientation = QuatFromMat4(controlsRot);

    // Modal (3rd front quad): aligned with video screen and controls at scene center,
    // or docked at a lateral azimuth that clears the Home and the browser when modalDocked is active (#99, #298).
    XrVector3f localModalPos = kBaseModalPos;
    float modalYaw = state.sceneYawOffset;
    Mat4 modalRot = state.sceneOrientationMatrix;
    if (state.modalDocked) {
        float rad = state.modalDockedAzimuth * (3.14159265358979323846f / 180.0f);
        localModalPos = { kModalDockedDistance * sinf(rad), 1.35f, -kModalDockedDistance * cosf(rad) };
        modalYaw = state.sceneYawOffset - rad;
        modalRot = Mat4Multiply(state.sceneOrientationMatrix, Mat4RotationY(-rad));
    }
    XrVector3f worldModalPos = vrplayer::BasePointToWorld(localModalPos, sceneAnchor, state.sceneOrientationMatrix);
    t.modalModelNoScale = Mat4Multiply(
        Mat4Translation(worldModalPos.x, worldModalPos.y, worldModalPos.z),
        modalRot
    );
    t.modalCenter = worldModalPos;
    t.modalNormal = vrplayer::Mat4TransformVector(modalRot, {0.0f, 0.0f, 1.0f});
    t.modalYaw = modalYaw;
    t.modalOrientation = QuatFromMat4(modalRot);

    // Virtual screen: position and scale adjustable via thumbstick (Stage 6)
    XrVector3f worldScreenPos = vrplayer::BasePointToWorld(state.screenPosition, sceneAnchor, state.sceneOrientationMatrix);
    t.screenModelNoScale = Mat4Multiply(Mat4Translation(worldScreenPos.x, worldScreenPos.y, worldScreenPos.z), state.sceneOrientationMatrix);
    t.screenCenter = worldScreenPos;
    t.screenNormal = vrplayer::Mat4TransformVector(state.sceneOrientationMatrix, {0.0f, 0.0f, 1.0f});
    t.screenOrientation = state.sceneOrientation;

    const XrVector3f worldSecondPos =
        vrplayer::BasePointToWorld(state.second.screen.position, sceneAnchor, state.sceneOrientationMatrix);
    t.secondScreenModelNoScale = Mat4Multiply(Mat4Translation(worldSecondPos.x, worldSecondPos.y, worldSecondPos.z),
                                              state.sceneOrientationMatrix);
    t.secondScreenCenter = worldSecondPos;

    // Browser: position in scene coordinates (follows recenter)
    const XrVector3f browserLocal = state.browserPoseInitialized ? state.browserPosition : vrplayer::kBrowserSpawnLocalPosition;
    t.browserCenter = vrplayer::BrowserLocalToWorld3DoF(browserLocal, sceneAnchor, state.sceneOrientationMatrix);
    t.browserYaw = vrplayer::BillboardYaw(t.browserCenter, headCenter, state.sceneYawOffset);
    Mat4 browserRot = state.bedModeEnabled ? state.sceneOrientationMatrix : Mat4RotationY(t.browserYaw);
    t.browserModelNoScale = Mat4Multiply(Mat4Translation(t.browserCenter.x, t.browserCenter.y, t.browserCenter.z), browserRot);
    t.browserNormal = vrplayer::Mat4TransformVector(browserRot, {0.0f, 0.0f, 1.0f});
    t.browserOrientation = QuatFromMat4(browserRot);

    return t;
}

// Head distance to each panel's surface center: the key that orders the UI composition layers.
// UpdateInteraction and the layer submission both use it, so input and drawing agree on which panel
// is in front.
inline vrplayer::PerPanel PanelDistancesToHead(const SceneTransforms& scene, const XrVector3f& headCenter) {
    vrplayer::PerPanel d;
    d.ui = Vec3Length(Vec3Sub(scene.uiCenter, headCenter));
    d.controls = Vec3Length(Vec3Sub(scene.controlsCenter, headCenter));
    d.browser = Vec3Length(Vec3Sub(scene.browserCenter, headCenter));
    d.modal = Vec3Length(Vec3Sub(scene.modalCenter, headCenter));
    return d;
}

// Full Stats pins the Home panel up, so hiding the panels has to close it too or the Home fades back
// in on the next frame. The flag is cleared here at once; Kotlin removes the view and confirms it.
inline void DismissFullStatsFromNative(AppState& state) {
    state.statsFullActive = false;
    ::g_statsFullActive.store(false);
    if (!state.app || !state.app->activity || !state.app->activity->vm) return;
    JNIEnv* env = nullptr;
    state.app->activity->vm->AttachCurrentThread(&env, nullptr);
    if (!env) return;
    jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
    if (vrActivityClass) {
        jmethodID method = env->GetStaticMethodID(vrActivityClass, "dismissFullStatsFromNative", "(Lcom/tucavr/VRActivity;)V");
        if (method) {
            env->CallStaticVoidMethod(vrActivityClass, method, state.app->activity->clazz);
        } else {
            env->ExceptionClear();
        }
        env->DeleteLocalRef(vrActivityClass);
    }
}

// B/Y (when the Home did not consume it as back) and the Menu short press.
inline void ApplyPanelToggle(AppState& state, vrplayer::PanelToggle toggle) {
    if (toggle == vrplayer::PanelToggle::Hide) {
        if (state.statsFullActive) {
            DismissFullStatsFromNative(state);
        }
        state.uiIdleTime = kUiAutoHideSeconds;
        state.controlsIdleTime = kUiAutoHideSeconds;
        state.controlsAlpha = 0.0f;
        state.uiAlpha = 0.0f;
        state.controlsExplicitlyDismissed = true;
        state.dismissRayDir = state.lastRayDir;
    } else if (toggle == vrplayer::PanelToggle::Show) {
        state.uiIdleTime = 0.0f;
        state.uiAlpha = 1.0f;
        if (vrplayer::ControlsMayShow(state.hasActiveMedia, state.browserActive, state.statsFullActive)) {
            state.controlsIdleTime = 0.0f;
            state.controlsAlpha = 1.0f;
            state.controlsExplicitlyDismissed = false;
        }
    }
}

inline void SetupOpenXrInputs(AppState& state) {
    XrActionSetCreateInfo actionSetInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(actionSetInfo.actionSetName, "gameplay");
    strcpy(actionSetInfo.localizedActionSetName, "Gameplay");
    OXR(xrCreateActionSet(state.instance, &actionSetInfo, &state.actionSet));

    XrPath handPaths[2];
    xrStringToPath(state.instance, "/user/hand/left", &handPaths[0]);
    xrStringToPath(state.instance, "/user/hand/right", &handPaths[1]);

    XrActionCreateInfo actionInfo{XR_TYPE_ACTION_CREATE_INFO};
    actionInfo.actionType = XR_ACTION_TYPE_POSE_INPUT;
    strcpy(actionInfo.actionName, "aim_pose");
    strcpy(actionInfo.localizedActionName, "Aim Pose");
    actionInfo.countSubactionPaths = 2;
    actionInfo.subactionPaths = handPaths;
    OXR(xrCreateAction(state.actionSet, &actionInfo, &state.aimAction));

    actionInfo.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
    strcpy(actionInfo.actionName, "trigger");
    strcpy(actionInfo.localizedActionName, "Trigger");
    actionInfo.countSubactionPaths = 2;
    actionInfo.subactionPaths = handPaths;
    OXR(xrCreateAction(state.actionSet, &actionInfo, &state.triggerAction));

    // Paridade com o caminho GLES (Estagio 6) — ver AppState pro que cada
    // action controla.
    actionInfo.countSubactionPaths = 0;
    actionInfo.subactionPaths = nullptr;

    actionInfo.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
    strcpy(actionInfo.actionName, "a_click");
    strcpy(actionInfo.localizedActionName, "A Button");
    OXR(xrCreateAction(state.actionSet, &actionInfo, &state.aButtonAction));

    strcpy(actionInfo.actionName, "x_click");
    strcpy(actionInfo.localizedActionName, "X Button");
    OXR(xrCreateAction(state.actionSet, &actionInfo, &state.xButtonAction));

    strcpy(actionInfo.actionName, "b_click");
    strcpy(actionInfo.localizedActionName, "B Button");
    OXR(xrCreateAction(state.actionSet, &actionInfo, &state.bButtonAction));

    strcpy(actionInfo.actionName, "y_click");
    strcpy(actionInfo.localizedActionName, "Y Button");
    OXR(xrCreateAction(state.actionSet, &actionInfo, &state.yButtonAction));

    strcpy(actionInfo.actionName, "menu_click");
    strcpy(actionInfo.localizedActionName, "Menu Button");
    OXR(xrCreateAction(state.actionSet, &actionInfo, &state.menuAction));

    actionInfo.actionType = XR_ACTION_TYPE_FLOAT_INPUT;
    strcpy(actionInfo.actionName, "squeeze");
    strcpy(actionInfo.localizedActionName, "Squeeze");
    OXR(xrCreateAction(state.actionSet, &actionInfo, &state.squeezeAction));

    actionInfo.actionType = XR_ACTION_TYPE_VECTOR2F_INPUT;
    strcpy(actionInfo.actionName, "thumbstick");
    strcpy(actionInfo.localizedActionName, "Thumbstick");
    actionInfo.countSubactionPaths = 2;
    actionInfo.subactionPaths = handPaths;
    OXR(xrCreateAction(state.actionSet, &actionInfo, &state.thumbstickAction));

    actionInfo.actionType = XR_ACTION_TYPE_VIBRATION_OUTPUT;
    strcpy(actionInfo.actionName, "haptic");
    strcpy(actionInfo.localizedActionName, "Haptic");
    actionInfo.countSubactionPaths = 2;
    actionInfo.subactionPaths = handPaths;
    OXR(xrCreateAction(state.actionSet, &actionInfo, &state.hapticAction));

    XrPath selectPath[2];
    xrStringToPath(state.instance, "/user/hand/left/input/aim/pose", &selectPath[0]);
    xrStringToPath(state.instance, "/user/hand/right/input/aim/pose", &selectPath[1]);
    XrPath triggerPath[2];
    xrStringToPath(state.instance, "/user/hand/left/input/trigger/value", &triggerPath[0]);
    xrStringToPath(state.instance, "/user/hand/right/input/trigger/value", &triggerPath[1]);
    XrPath aPath, xPath, bPath, yPath, menuPath, squeezePath;
    xrStringToPath(state.instance, "/user/hand/right/input/a/click", &aPath);
    xrStringToPath(state.instance, "/user/hand/left/input/x/click", &xPath);
    xrStringToPath(state.instance, "/user/hand/right/input/b/click", &bPath);
    xrStringToPath(state.instance, "/user/hand/left/input/y/click", &yPath);
    xrStringToPath(state.instance, "/user/hand/left/input/menu/click", &menuPath);
    xrStringToPath(state.instance, "/user/hand/right/input/squeeze/value", &squeezePath);
    XrPath thumbstickPath[2];
    xrStringToPath(state.instance, "/user/hand/left/input/thumbstick", &thumbstickPath[0]);
    xrStringToPath(state.instance, "/user/hand/right/input/thumbstick", &thumbstickPath[1]);
    XrPath hapticPath[2];
    xrStringToPath(state.instance, "/user/hand/left/output/haptic", &hapticPath[0]);
    xrStringToPath(state.instance, "/user/hand/right/output/haptic", &hapticPath[1]);

    XrActionSuggestedBinding bindings[14];
    bindings[0]  = {state.aimAction, selectPath[0]};
    bindings[1]  = {state.aimAction, selectPath[1]};
    bindings[2]  = {state.triggerAction, triggerPath[0]};
    bindings[3]  = {state.triggerAction, triggerPath[1]};
    bindings[4]  = {state.aButtonAction, aPath};
    bindings[5]  = {state.xButtonAction, xPath};
    bindings[6]  = {state.bButtonAction, bPath};
    bindings[7]  = {state.yButtonAction, yPath};
    bindings[8]  = {state.menuAction, menuPath};
    bindings[9]  = {state.squeezeAction, squeezePath};
    bindings[10] = {state.thumbstickAction, thumbstickPath[0]};
    bindings[11] = {state.thumbstickAction, thumbstickPath[1]};
    bindings[12] = {state.hapticAction, hapticPath[0]};
    bindings[13] = {state.hapticAction, hapticPath[1]};

    XrPath profilePath;
    xrStringToPath(state.instance, "/interaction_profiles/oculus/touch_controller", &profilePath);
    XrInteractionProfileSuggestedBinding suggestedBindings{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    suggestedBindings.interactionProfile = profilePath;
    suggestedBindings.suggestedBindings = bindings;
    suggestedBindings.countSuggestedBindings = 14;
    OXR(xrSuggestInteractionProfileBindings(state.instance, &suggestedBindings));
}

inline void AttachInputsToSession(AppState& state) {
    if (state.actionSetsAttached) {
        return;
    }
    XrSessionActionSetsAttachInfo attachInfo{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attachInfo.countActionSets = 1;
    attachInfo.actionSets = &state.actionSet;
    OXR(xrAttachSessionActionSets(state.session, &attachInfo));
    state.actionSetsAttached = true;

    XrPath handPaths[2];
    xrStringToPath(state.instance, "/user/hand/left", &handPaths[0]);
    xrStringToPath(state.instance, "/user/hand/right", &handPaths[1]);

    XrActionSpaceCreateInfo actionSpaceInfo{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    actionSpaceInfo.action = state.aimAction;
    actionSpaceInfo.poseInActionSpace.orientation.w = 1.0f;
    actionSpaceInfo.subactionPath = handPaths[0];
    OXR(xrCreateActionSpace(state.session, &actionSpaceInfo, &state.aimSpaces[0]));
    actionSpaceInfo.subactionPath = handPaths[1];
    OXR(xrCreateActionSpace(state.session, &actionSpaceInfo, &state.aimSpaces[1]));
}

// State of the simulated controller or hand for this frame; its source is None while real input drives the app.
// `commandApplied` reports that a new SIMULATE_INPUT command took effect. Commands are applied one per frame, so a
// press followed at once by a release still lasts a frame.
inline vrplayer::SimulatedInputSample SampleSimulatedInput(AppState& state, XrTime now, const XrVector3f& headCenter,
                                                           bool& commandApplied) {
    if (!::g_simulatedInputEngaged.load(std::memory_order_acquire)) {
        return {};
    }
    std::lock_guard<std::mutex> lock(::g_simulatedInputMutex);
    const bool wasActive = state.inputSimulator.Sample(now).source != vrplayer::InputSource::None;
    if (!::g_simulatedInputCommands.empty()) {
        state.inputSimulator.Apply(::g_simulatedInputCommands.front(), now, headCenter);
        ::g_simulatedInputCommands.pop_front();
        commandApplied = true;
    }
    const vrplayer::SimulatedInputSample sample = state.inputSimulator.Sample(now);
    const bool active = sample.source != vrplayer::InputSource::None;
    if (active != wasActive) {
        // Neither the real nor the simulated hand may inherit the other's smoothing or pinch.
        state.leftHandFilter.Reset();
        state.rightHandFilter.Reset();
    }
    if (!active && ::g_simulatedInputCommands.empty()) {
        ::g_simulatedInputEngaged.store(false, std::memory_order_release);
    }
    return sample;
}

// Logs a SIMULATE_INPUT command that just took effect: the ray it settles on after any glide, and the yaw and pitch that
// would aim that ray at the centre of each panel and screen, since whoever drives the app over adb cannot see them.
inline void LogSimulatedInputCommand(const AppState& state, const SceneTransforms& scene,
                                     const vrplayer::SimulatedInputSample& simulated) {
    if (simulated.source == vrplayer::InputSource::None) {
        LOGI("SimInput: off, real input restored");
        return;
    }
    const vrplayer::SimulatedRay& ray = state.inputSimulator.TargetRay();
    LOGI("SimInput: source=%s side=%s ray=(%.2f, %.2f, %.2f) yaw=%.1f pitch=%.1f trigger=%d grip=%.2f "
         "stick=(%.2f, %.2f) handTracking=%d",
         vrplayer::InputSourceName(simulated.source), simulated.leftHand ? "left" : "right", ray.origin.x, ray.origin.y,
         ray.origin.z, ray.yawDeg, ray.pitchDeg, static_cast<int>(simulated.trigger), simulated.grip, simulated.stick.x,
         simulated.stick.y, static_cast<int>(state.handTrackingEnabled));

    std::string targets;
    auto addTarget = [&](const char* name, const XrVector3f& center) {
        const vrplayer::SimulatedRay aim = vrplayer::AimSimulatedRay(ray.origin, center);
        char text[64];
        snprintf(text, sizeof(text), " %s=(%.1f, %.1f)", name, aim.yawDeg, aim.pitchDeg);
        targets += text;
    };
    addTarget("home", scene.uiCenter);
    addTarget("controls", scene.controlsCenter);
    addTarget("mainScreen", scene.screenCenter);
    if (SecondScreenShown(state)) addTarget("secondScreen", scene.secondScreenCenter);
    if (state.modalActive) addTarget("modal", scene.modalCenter);
    if (state.browserActive) addTarget("browser", scene.browserCenter);
    LOGI("SimInput: centres as (yaw, pitch) from the ray origin:%s", targets.c_str());
}

// Logs input transitions, never per frame: the active source always (#45), and what a simulated ray hits, presses and
// grabs while SIMULATE_INPUT drives the app.
inline void TraceInput(AppState& state, bool simulated, int hitPanel, int aimedScreen) {
    InputTrace& trace = state.inputTrace;
    const vrplayer::InputSource source = !state.hasRay              ? vrplayer::InputSource::None
                                         : state.handTrackingActive ? vrplayer::InputSource::Hand
                                                                    : vrplayer::InputSource::Controller;
    if (source != trace.source) {
        LOGI("Input: source %s -> %s%s", vrplayer::InputSourceName(trace.source), vrplayer::InputSourceName(source),
             simulated ? " (simulated)" : "");
        trace.source = source;
    }

    // The frame that turns the simulation off is still traced: it releases whatever the simulation held.
    if (simulated || trace.simulated) {
        constexpr int kMainScreenTarget = 5;
        constexpr int kSecondScreenTarget = 6;
        static constexpr const char* kTargetNames[] = {"nothing", "home",        "controls",     "modal",
                                                       "browser", "main screen", "second screen"};
        int target = hitPanel;
        if (target == 0 && aimedScreen == vrplayer::kSecondScreenIndex) {
            target = kSecondScreenTarget;
        } else if (target == 0 && (aimedScreen == vrplayer::kMainScreenIndex || state.isHoveringScreen)) {
            target = kMainScreenTarget;
        }
        if (target != trace.target) {
            LOGI("Input: ray %s -> %s", kTargetNames[trace.target], kTargetNames[target]);
            trace.target = target;
        }

        const int touchedPanel = state.isTouchDown ? state.activePanel : 0;
        if (touchedPanel != trace.touchedPanel) {
            LOGI("Input: touch %s on %s uv=(%.3f, %.3f)", touchedPanel != 0 ? "down" : "up",
                 kTargetNames[touchedPanel != 0 ? touchedPanel : trace.touchedPanel], state.lastUvX, state.lastUvY);
            trace.touchedPanel = touchedPanel;
        }

        const int grabbedScreen = state.isScreenGrabbed ? state.grabbedScreen : vrplayer::kNoScreen;
        if (grabbedScreen != trace.grabbedScreen) {
            const bool started = grabbedScreen != vrplayer::kNoScreen;
            const int screen = started ? grabbedScreen : trace.grabbedScreen;
            const bool second = screen == vrplayer::kSecondScreenIndex;
            const XrVector3f& position = ScreenPositionFor(state, screen);
            const float mainWidth = state.userCustomScreenScale ? state.userScreenBoundWidth : state.baseScaleX;
            LOGI("Input: grab %s on %s pos=(%.2f, %.2f, %.2f) boundWidth=%.2f", started ? "started" : "released",
                 kTargetNames[second ? kSecondScreenTarget : kMainScreenTarget], position.x, position.y, position.z,
                 second ? state.second.screen.boundWidth : mainWidth);
            trace.grabbedScreen = grabbedScreen;
        }
    }
    if (!simulated) {
        trace.target = 0;
        trace.touchedPanel = 0;
        trace.grabbedScreen = vrplayer::kNoScreen;
    }
    trace.simulated = simulated;
}

inline void UpdateInteraction(AppState& state, XrTime predictedDisplayTime, XrVector3f headCenter,
                               const XrQuaternionf& headOrientation) {
    XrActiveActionSet activeActionSet{};
    activeActionSet.actionSet = state.actionSet;
    activeActionSet.subactionPath = XR_NULL_PATH;

    XrActionsSyncInfo syncInfo{XR_TYPE_ACTIONS_SYNC_INFO};
    syncInfo.countActiveActionSets = 1;
    syncInfo.activeActionSets = &activeActionSet;
    xrSyncActions(state.session, &syncInfo);

    XrPath leftPath = XR_NULL_PATH, rightPath = XR_NULL_PATH;
    xrStringToPath(state.instance, "/user/hand/left", &leftPath);
    xrStringToPath(state.instance, "/user/hand/right", &rightPath);

    XrActionStateGetInfo triggerInfoL{XR_TYPE_ACTION_STATE_GET_INFO};
    triggerInfoL.action = state.triggerAction;
    triggerInfoL.subactionPath = leftPath;
    XrActionStateBoolean triggerL{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(state.session, &triggerInfoL, &triggerL);

    XrActionStateGetInfo triggerInfoR{XR_TYPE_ACTION_STATE_GET_INFO};
    triggerInfoR.action = state.triggerAction;
    triggerInfoR.subactionPath = rightPath;
    XrActionStateBoolean triggerR{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(state.session, &triggerInfoR, &triggerR);

    XrSpaceLocation locL{XR_TYPE_SPACE_LOCATION};
    XrSpaceLocation locR{XR_TYPE_SPACE_LOCATION};
    xrLocateSpace(state.aimSpaces[0], state.localSpace, predictedDisplayTime, &locL);
    xrLocateSpace(state.aimSpaces[1], state.localSpace, predictedDisplayTime, &locR);
    bool leftTracked = (locL.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
    bool rightTracked = (locR.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;

    // Simulated input replaces what the runtime reported, before anything below reads it. Controllers left on a table
    // still count as tracked, so the side that is not simulated is dropped too.
    bool simulatedCommandApplied = false;
    const vrplayer::SimulatedInputSample simulated =
        SampleSimulatedInput(state, predictedDisplayTime, headCenter, simulatedCommandApplied);
    const bool isSimulated = simulated.source != vrplayer::InputSource::None;
    if (isSimulated) {
        const bool controller = simulated.source == vrplayer::InputSource::Controller;
        leftTracked = controller && simulated.leftHand;
        rightTracked = controller && !simulated.leftHand;
        triggerL.currentState = (leftTracked && simulated.trigger) ? XR_TRUE : XR_FALSE;
        triggerR.currentState = (rightTracked && simulated.trigger) ? XR_TRUE : XR_FALSE;
        if (controller) {
            XrSpaceLocation& location = simulated.leftHand ? locL : locR;
            location.pose = vrplayer::SimulatedRayPose(simulated.ray);
            location.locationFlags = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                                     XR_SPACE_LOCATION_POSITION_TRACKED_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
        }
    }

    bool controllerActive = leftTracked || rightTracked;
    bool currTrigger = false;
    bool useLeft = false;

    bool prevHandTrackingEnabled = state.handTrackingEnabled;
    state.handTrackingEnabled = get_hand_tracking_enabled();
    if (prevHandTrackingEnabled && !state.handTrackingEnabled) {
        state.leftHandFilter.Reset();
        state.rightHandFilter.Reset();
        state.handTrackingActive = false;
    }

    if (controllerActive) {
        state.handTrackingActive = false;
        // A hand that comes back must start from its current ray and pinch: a grab begun on the smoothed ray of its last
        // use would drag the screen while the ray catches up.
        state.leftHandFilter.Reset();
        state.rightHandFilter.Reset();
        const auto dominantMode = vrplayer::SanitizeDominantHandMode(::g_dominantHandMode.load());
        useLeft = vrplayer::ShouldUseLeftPointer(dominantMode, leftTracked, rightTracked,
                                                 triggerL.currentState == XR_TRUE);
        const XrSpaceLocation& spaceLocation = useLeft ? locL : locR;
        currTrigger = (useLeft ? triggerL.currentState : triggerR.currentState) == XR_TRUE;

        state.hasRay = (spaceLocation.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
        if (state.hasRay) {
            state.lastRayOrigin = spaceLocation.pose.position;
            Mat4 rot = Mat4FromXrPose(spaceLocation.pose);
            state.lastRayDir = {-rot.m[8], -rot.m[9], -rot.m[10]}; // -Z axis
        }
    } else if (state.supportsHandTracking && state.handTrackingEnabled && state.pfnLocateHandJointsEXT != nullptr) {
        // T5.2: Leitura de juntas das mãos via XR_EXT_hand_tracking a cada frame
        XrHandJointLocationEXT jointLocationsL[XR_HAND_JOINT_COUNT_EXT];
        XrHandJointLocationsEXT locationsL{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
        locationsL.jointCount = XR_HAND_JOINT_COUNT_EXT;
        locationsL.jointLocations = jointLocationsL;

        XrHandJointLocationEXT jointLocationsR[XR_HAND_JOINT_COUNT_EXT];
        XrHandJointLocationsEXT locationsR{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
        locationsR.jointCount = XR_HAND_JOINT_COUNT_EXT;
        locationsR.jointLocations = jointLocationsR;

        XrHandJointsLocateInfoEXT locateInfo{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
        locateInfo.baseSpace = state.localSpace;
        locateInfo.time = predictedDisplayTime;

        if (isSimulated) {
            vrplayer::SynthesizeHandJoints(simulated.ray, simulated.leftHand, simulated.trigger,
                                           simulated.leftHand ? jointLocationsL : jointLocationsR);
            (simulated.leftHand ? locationsL : locationsR).isActive = XR_TRUE;
        } else {
            if (state.leftHandTracker != XR_NULL_HANDLE) {
                state.pfnLocateHandJointsEXT(state.leftHandTracker, &locateInfo, &locationsL);
            }
            if (state.rightHandTracker != XR_NULL_HANDLE) {
                state.pfnLocateHandJointsEXT(state.rightHandTracker, &locateInfo, &locationsR);
            }
        }

        vrplayer::HandGestureOutput handOutL{};
        vrplayer::HandGestureOutput handOutR{};
        // An inactive hand passes no joints, which resets its filter for the same reason.
        bool validL = state.leftHandFilter.Process(jointLocationsL, locationsL.isActive ? locationsL.jointCount : 0, handOutL);
        bool validR = state.rightHandFilter.Process(jointLocationsR, locationsR.isActive ? locationsR.jointCount : 0, handOutR);

        if (validL || validR) {
            state.handTrackingActive = true;
            // Only a controller's grip can hold the browser, and only the controller code below ends that grab.
            state.isBrowserGrabbed = false;
            const auto dominantMode = vrplayer::SanitizeDominantHandMode(::g_dominantHandMode.load());
            bool useLeftHand = vrplayer::ShouldUseLeftPointer(dominantMode, validL, validR, handOutL.isPinching);
            const auto& activeHandOut = useLeftHand ? handOutL : handOutR;

            state.hasRay = activeHandOut.hasRay;
            if (state.hasRay) {
                state.lastRayOrigin = activeHandOut.rayOrigin;
                state.lastRayDir = activeHandOut.rayDirection;
            }
            currTrigger = activeHandOut.isPinching;

            // T5.5: Mapeamento de gestos de palma (Palm Up = mostrar controles, Palm Down = ocultar)
            if (activeHandOut.isPalmUp) {
                if (vrplayer::ControlsMayShow(state.hasActiveMedia, state.browserActive, state.statsFullActive)) {
                    state.controlsIdleTime = 0.0f;
                    state.controlsAlpha = 1.0f;
                    state.controlsExplicitlyDismissed = false;
                }
            } else if (activeHandOut.isPalmDown) {
                if (state.controlsAlpha > 0.5f) {
                    state.controlsIdleTime = kUiAutoHideSeconds;
                    state.controlsAlpha = 0.0f;
                    state.controlsExplicitlyDismissed = true;
                    state.dismissRayDir = state.lastRayDir;
                }
            }
        } else {
            // T5.6: Fallback graceful — mão fora do campo de visão ou sem tracking válido
            state.handTrackingActive = false;
            state.hasRay = false;
            currTrigger = false;
        }
    } else {
        state.handTrackingActive = false;
        state.hasRay = false;
        currTrigger = false;
    }

    bool prevTrigger = state.isTriggerPressed;
    state.isTriggerPressed = currTrigger;

    // T5.6: Fallback graceful — se perdeu o raio enquanto segurava toque/pinch, soltar para evitar drag preso
    if (!state.hasRay && state.isTouchDown) {
        state.isTouchDown = false;
        int targetPanel = state.activePanel;
        if (targetPanel != 0) {
            JNIEnv* env = nullptr;
            state.app->activity->vm->AttachCurrentThread(&env, nullptr);
            if (env) {
                jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
                const char* methodName = (targetPanel == 4) ? "dispatchBrowserTouch"
                                       : ((targetPanel == 3) ? "dispatchModalVRTouch"
                                       : ((targetPanel == 2) ? "dispatchControlsVRTouch" : "dispatchVRTouch"));
                jmethodID touchMethod = env->GetStaticMethodID(vrActivityClass, methodName, "(Lcom/tucavr/VRActivity;FFI)V");
                if (touchMethod) {
                    env->CallStaticVoidMethod(vrActivityClass, touchMethod, state.app->activity->clazz, state.lastUvX, state.lastUvY, 1 /* UP */);
                }
                env->DeleteLocalRef(vrActivityClass);
            }
        }
        state.activePanel = 0;
    }

    state.statsFullActive = ::g_statsFullActive.load();
    state.uiCylinderRadius = ::g_uiCylinderRadius.load();
    state.uiCylinderCentralAngle = ::g_uiCylinderCentralAngle.load();
    state.modalDocked = ::g_modalDocked.load();
    // The docked panel (Compact Stats) moves out past the Home's configurable width and the browser's
    // spawn width, so neither covers it nor is covered by it.
    state.modalDockedAzimuth = vrplayer::ClearDockedAzimuthDeg(
        ::g_modalDockedAzimuth.load(), kModalPanelScaleX, kModalDockedDistance,
        0.5f * std::max(state.uiCylinderCentralAngle, kBrowserCylinderCentralAngle));
    state.byButtonAsBack = ::g_byButtonAsBack.load();
    state.hoverHapticsEnabled = ::g_hoverHapticsEnabled.load();

    if (::g_modalPanelShowRequested.exchange(false)) {
        state.modalActive = true;
    }
    if (::g_modalPanelHideRequested.exchange(false)) {
        state.modalActive = false;
    }
    ::g_modalPanelActive.store(state.modalActive);

    SceneTransforms scene = ComputeSceneTransforms(state, headCenter);
    if (simulatedCommandApplied) {
        LogSimulatedInputCommand(state, scene, simulated);
    }

    float uu = 0, vu = 0, uc = 0, vc = 0, um = 0, vm = 0, ub = 0, vb = 0;
    float tUi = (state.hasRay && vrplayer::ResolvePanelLayerFade(state.uiAlpha, state.supportsColorScaleBias).submit)
        ? rayHitsCylinder(scene.uiModelNoScale, state.uiCylinderRadius, state.uiCylinderCentralAngle,
                          (float)kUiTexWidth / (float)kUiTexHeight,
                          uu, vu, state.lastRayOrigin, state.lastRayDir)
        : -1.0f;
    float tControls = (state.hasRay && vrplayer::ResolvePanelLayerFade(state.controlsAlpha, state.supportsColorScaleBias).submit)
        ? rayHitsCylinder(scene.controlsModelNoScale, kControlsCylinderRadius, kControlsCylinderCentralAngle,
                          (float)kControlsTexWidth / (float)kControlsTexHeight,
                          uc, vc, state.lastRayOrigin, state.lastRayDir)
        : -1.0f;
    float tModal = (state.hasRay && vrplayer::ResolvePanelLayerFade(state.modalAlpha, state.supportsColorScaleBias).submit)
        ? rayHitsQuad(scene.modalModelNoScale, scene.modalNormal, scene.modalCenter,
                      kModalPanelScaleX, kModalPanelScaleY, um, vm, state.lastRayOrigin, state.lastRayDir)
        : -1.0f;
    float tBrowser = -1.0f;
    if (state.hasRay && state.browserHasFrame && state.browserActive) {
        float browserScaleFactor = state.browserScaleX / kBrowserPanelScaleX;
        if (g_browserCurvedGeometry.load()) {
            tBrowser = rayHitsCylinder(scene.browserModelNoScale, kBrowserCylinderRadius * browserScaleFactor, kBrowserCylinderCentralAngle,
                                      (float)kBrowserTexWidth / (float)kBrowserTexHeight,
                                      ub, vb, state.lastRayOrigin, state.lastRayDir);
        } else {
            tBrowser = rayHitsQuad(scene.browserModelNoScale, scene.browserNormal, scene.browserCenter,
                                   state.browserScaleX, state.browserScaleY,
                                   ub, vb, state.lastRayOrigin, state.lastRayDir);
        }
    }

    int currentHitPanel = 0; // 0=none, 1=ui, 2=controls, 3=modal, 4=browser
    float hitU = 0, hitV = 0;
    state.lastHitDist = -1.0f;

    // Foco exclusivo no modal se estiver ativo, visível e NÃO acoplado (modal centralizado de bloqueio)
    if (state.modalActive && !state.modalDocked && state.modalAlpha > 0.5f) {
        if (tModal > 0.0f) {
            currentHitPanel = 3; hitU = um; hitV = vm;
            state.lastHitDist = tModal;
        } else {
            currentHitPanel = 0;
            state.lastHitDist = -1.0f;
        }
    } else {
        float effectiveModalT = (state.modalActive && state.modalDocked) ? tModal : -1.0f;
        const vrplayer::PanelLayerOrder order =
            vrplayer::OrderPanelsBackToFront(PanelDistancesToHead(scene, headCenter));
        switch (vrplayer::PickFrontmostPanel(order, {tUi, tControls, tBrowser, effectiveModalT})) {
            case vrplayer::Panel::Browser:
                currentHitPanel = 4; hitU = ub; hitV = vb;
                state.lastHitDist = tBrowser;
                break;
            case vrplayer::Panel::Modal:
                currentHitPanel = 3; hitU = um; hitV = vm;
                state.lastHitDist = tModal;
                break;
            case vrplayer::Panel::Controls:
                currentHitPanel = 2; hitU = uc; hitV = vc;
                state.lastHitDist = tControls;
                break;
            case vrplayer::Panel::Ui:
                currentHitPanel = 1; hitU = uu; hitV = vu;
                state.lastHitDist = tUi;
                break;
            default:
                break;
        }
    }
    if (currentHitPanel != 0 && (!state.isTouchDown || currentHitPanel == state.activePanel)) {
        state.lastUvX = hitU;
        state.lastUvY = hitV;
    }
    // Delta de tempo entre frames — XrTime e nanosegundos desde uma epoca
    // arbitraria do runtime; convertido pra segundos pra alimentar o
    // auto-hide/thumbsticks/seek abaixo (equivalente a in.DeltaSeconds do
    // caminho GLES, que so existe la porque vem do OVRFW).
    float dt = 0.0f;
    if (state.lastPredictedDisplayTime != 0) {
        int64_t deltaNs = predictedDisplayTime - state.lastPredictedDisplayTime;
        if (deltaNs > 0) dt = static_cast<float>(deltaNs) / 1e9f;
    }
    state.lastPredictedDisplayTime = predictedDisplayTime;

    // Detecção de repouso: verifica se o controle está apoiado imóvel em uma superfície.
    // O tremor fisiológico natural da mão humana viva gera jitter angular e espacial contínuo;
    // um controle descansando numa mesa ou sofá apresenta apenas ruído infinitesimal de sensor
    // (posDeltaSq < 2e-6 m² e dirDot > 0.9999f).
    if (state.hasRay) {
        float posDeltaSq = Vec3LengthSq(Vec3Sub(state.lastRayOrigin, state.prevRayOrigin));
        float dirDot = Vec3Dot(state.lastRayDir, state.prevRayDir);
        // A simulated ray is perfectly still between commands, but stands for a held controller, not a resting one.
        bool isStill = !isSimulated && (posDeltaSq < 2e-6f) && (dirDot > 0.9999f);

        if (isStill) {
            state.controllerStationaryTime += dt;
            if (state.controllerStationaryTime >= 1.0f) {
                state.isControllerStationary = true;
            }
        } else {
            state.controllerStationaryTime = 0.0f;
            state.isControllerStationary = false;
        }

        // Se os controles foram explicitamente dispensados por botão (B/Y/Menu), movimento intencional
        // da mão (> 10° de deflexão angular do raio) limpa o estado de dispensa para permitir reabertura.
        if (state.controlsExplicitlyDismissed) {
            float dismissDot = Vec3Dot(state.lastRayDir, state.dismissRayDir);
            if (dismissDot < 0.985f) {
                state.controlsExplicitlyDismissed = false;
            }
        }
    } else {
        state.controllerStationaryTime = 0.0f;
        state.isControllerStationary = false;
        state.controlsExplicitlyDismissed = false;
    }
    state.prevRayOrigin = state.lastRayOrigin;
    state.prevRayDir = state.lastRayDir;

    // Auto-hide com fade (Estagio 6, paridade com GLES kUiAutoHideSeconds/
    // kUiFadeDuration): aponta pro Home -> mantem visivel; aponta pra tela
    // ou pros controles -> mantem os controles visiveis; sem atividade por
    // kUiAutoHideSeconds -> fade out. Suprime o auto-hide do Home enquanto o
    // teclado nativo estiver ativo — mesmo motivo do GLES: com o teclado
    // aberto o raio aponta pro overlay do sistema, nao mais pro quad.
    const bool screenActive = vrplayer::IsScreenInteractive(state.hasActiveMedia, state.photoActive);
    float su = 0, sv = 0;
    float tScreen = -1.0f;
    bool hitScreen = false;
    if (screenActive) {
        if (IsSphereMode(state.screenMode)) {
            // In spherical mode (180 deg SBS / 360 deg), any forward-pointing controller ray keeps controls visible
            const Mat4 sphereRot = state.bedModeEnabled ?
                Mat4Multiply(state.sceneOrientationMatrix, Mat4RotationY(state.videoSphereYawOffset)) :
                Mat4RotationY(state.sceneYawOffset + state.videoSphereYawOffset);
            XrVector3f sphereFwd = vrplayer::ExtractForwardVector(sphereRot);
            hitScreen = state.hasRay && (Vec3Dot(state.lastRayDir, sphereFwd) > 0.1f);
        } else {
            if (state.hasRay) {
                const float effectiveCurvature = state.photoActive ? 0.0f : state.screenCurvature;
                tScreen = rayHitsScreen(scene.screenModelNoScale, scene.screenNormal, scene.screenCenter,
                                      state.screenScaleX, state.screenScaleY, effectiveCurvature, su, sv,
                                      state.lastRayOrigin, state.lastRayDir);
                hitScreen = (tScreen > 0.0f);
            }
        }
    }
    state.isHoveringScreen = hitScreen && (currentHitPanel == 0) && !state.modalActive;

    // The grip acts on the nearest screen under the laser (#49). The main screen counts only where it is grabbable:
    // interactive and not a sphere, which surrounds the viewer instead of being a quad.
    float tSecondScreen = -1.0f;
    if (SecondScreenShown(state) && state.hasRay) {
        float u2 = 0.0f;
        float v2 = 0.0f;
        tSecondScreen = rayHitsQuad(scene.secondScreenModelNoScale, scene.screenNormal, scene.secondScreenCenter,
                                    state.second.screen.scale.x, state.second.screen.scale.y, u2, v2,
                                    state.lastRayOrigin, state.lastRayDir);
    }
    const bool mainScreenGrabbable = screenActive && !IsSphereMode(state.screenMode);
    const float screenHits[vrplayer::kMaxScreens] = {mainScreenGrabbable ? tScreen : -1.0f, tSecondScreen};
    const int aimedScreen = (currentHitPanel == 0 && !state.modalActive) ? vrplayer::SelectScreenByRayHit(screenHits)
                                                                         : vrplayer::kNoScreen;
    const float tAimedScreen = (aimedScreen == vrplayer::kNoScreen) ? -1.0f : screenHits[aimedScreen];
    state.isHoveringSecondScreen = (aimedScreen == vrplayer::kSecondScreenIndex);
    bool keyboardActive = get_keyboard_active() != 0;
    if (::g_requestUiPanelVisible.exchange(false)) {
        state.uiIdleTime = 0.0f;
        state.controlsExplicitlyDismissed = false;
    }
    if (::g_requestUiPanelHidden.exchange(false)) {
        state.uiAlpha = 0.0f;
        state.uiIdleTime = kUiAutoHideSeconds;
        if (currentHitPanel == 1) {
            currentHitPanel = 0;
            state.lastHitDist = -1.0f;
        }
    }
    if (::g_requestControlsPanelVisible.exchange(false)) {
        if (vrplayer::ControlsMayShow(state.hasActiveMedia, state.browserActive, state.statsFullActive)) {
            state.controlsIdleTime = 0.0f;
            state.controlsAlpha = 1.0f;
            state.controlsExplicitlyDismissed = false;
        }
    }

    bool isPlaying = get_playback_is_playing() != 0;
    if (isPlaying && !state.prevIsPlaying) {
        state.uiIdleTime = kUiAutoHideSeconds;
        state.uiAlpha = 0.0f;
    }
    state.prevIsPlaying = isPlaying;

    // Auto-hide da UI principal:
    // Suprimido completamente quando não há vídeo tocando (ex: na Home, navegando arquivos,
    // ou com o vídeo pausado). Só faz auto-hide por inatividade se o vídeo estiver
    // ativamente reproduzindo em segundo plano (hasActiveMedia && isPlaying).
    bool isVideoPlaying = state.hasActiveMedia && isPlaying;
    if (!isVideoPlaying) {
        if (state.uiAlpha > 0.01f) {
            state.uiIdleTime = 0.0f;
        }
    } else {
        if (state.uiAlpha > 0.01f && (currentHitPanel == 1 || keyboardActive)) {
            state.uiIdleTime = 0.0f;
        } else {
            state.uiIdleTime += dt;
        }
    }

    // Interação ativa com a tela ou painel de controles:
    // - Se o controle estiver em repouso sobre uma mesa (isControllerStationary) ou se os controles
    //   foram explicitamente dispensados (controlsExplicitlyDismissed), apontar para a tela (hitScreen)
    //   NÃO reseta o idle time.
    // - Se o vídeo estiver pausado, mantém visível a menos que o usuário tenha dispensado explicitamente.
    vrplayer::ControlsActivity controlsActivity;
    controlsActivity.hasActiveMedia = state.hasActiveMedia;
    controlsActivity.isPlaying = isPlaying;
    controlsActivity.hitScreen = hitScreen;
    controlsActivity.hoveringControls = (currentHitPanel == 2);
    controlsActivity.touchHeldOnControls = state.isTouchDown && state.activePanel == 2;
    controlsActivity.controllerStationary = state.isControllerStationary;
    controlsActivity.explicitlyDismissed = state.controlsExplicitlyDismissed;

    if (vrplayer::ControlsInteractionActive(controlsActivity)) {
        state.controlsIdleTime = 0.0f;
    } else {
        state.controlsIdleTime += dt;
    }

    // Quando o controle for solto em repouso sobre uma superfície durante a reprodução,
    // o auto-hide dos controles e da UI acelera para 1.0s (somando ~1.35s total com o fade-out).
    constexpr float kUiAutoHideStationarySeconds = 1.0f;
    float effectiveControlsTimeout =
        vrplayer::ControlsAutoHideTimeout(controlsActivity, kUiAutoHideSeconds, kUiAutoHideStationarySeconds);
    float effectiveUiTimeout = (state.isControllerStationary && isVideoPlaying) ? kUiAutoHideStationarySeconds : kUiAutoHideSeconds;

    vrplayer::PanelVisibilityInput visibility;
    visibility.uiAwake = state.uiIdleTime < effectiveUiTimeout;
    visibility.controlsAwake = state.controlsIdleTime < effectiveControlsTimeout;
    visibility.hasActiveMedia = state.hasActiveMedia;
    visibility.browserActive = state.browserActive;
    visibility.statsFullActive = state.statsFullActive;
    visibility.colorScaleBiasSupported = state.supportsColorScaleBias;
    const vrplayer::PanelAlphaTargets alphaTargets = vrplayer::ResolvePanelAlphaTargets(visibility);
    float uiTargetAlpha = alphaTargets.ui;
    float controlsTargetAlpha = alphaTargets.controls;
    if (!state.hasActiveMedia) {
        state.controlsIdleTime = kUiAutoHideSeconds;
        state.controlsAlpha = 0.0f;
    }
    float modalTargetAlpha = state.modalActive ? 1.0f : 0.0f;
    float fadeStep = (kUiFadeDuration > 0.0f) ? dt / kUiFadeDuration : 1.0f;
    state.uiAlpha = alphaTargets.snap ? uiTargetAlpha : MoveTowards(state.uiAlpha, uiTargetAlpha, fadeStep);
    state.controlsAlpha =
        alphaTargets.snap ? controlsTargetAlpha : MoveTowards(state.controlsAlpha, controlsTargetAlpha, fadeStep);
    state.modalAlpha = MoveTowards(state.modalAlpha, modalTargetAlpha, fadeStep);

    // Overlay de feedback (paridade com o GLES): mesmo fade dos paineis acima,
    // so que o alvo cai sozinho por tempo. Qualquer mudanca na sequencia do
    // bridge conta como evento novo — nao ha relogio compartilhado com o Rust.
    {
        uint64_t feedbackEvent = get_playback_feedback_event();
        uint32_t feedbackSeq = static_cast<uint32_t>(feedbackEvent >> 32);
        if (feedbackSeq != state.feedbackSeq) {
            state.feedbackSeq = feedbackSeq;
            state.feedbackKind = static_cast<vrplayer::FeedbackKind>(feedbackEvent & 0xFFFFFFFFu);
            state.feedbackHoldTime = 0.0f;
        } else {
            state.feedbackHoldTime += dt;
        }
        // Pause fica parado na tela (nao desaparece sozinho) — so some quando um
        // novo evento troca state.feedbackKind (ex: play). Play/seek continuam
        // com hold+fade normal, sao acoes pontuais, nao um estado persistente.
        float feedbackTargetAlpha = 0.0f;
        if (state.feedbackKind == vrplayer::FeedbackKind::Pause) {
            feedbackTargetAlpha = 1.0f;
        } else if (state.feedbackKind != vrplayer::FeedbackKind::None &&
                   state.feedbackHoldTime < vrplayer::kFeedbackHoldSeconds) {
            feedbackTargetAlpha = 1.0f;
        }
        state.feedbackAlpha = MoveTowards(state.feedbackAlpha, feedbackTargetAlpha, fadeStep);
    }

    // Modo Ambiente (halo no Void) e Reactive Screen Glow (salas 3D) — independentes e suavizados
    // via MoveTowards para evitar pops em trocas de ambiente, toggles ou cortes.
    {
        const bool isSphereOrCubemap = IsSphereMode(state.screenMode) || IsCubemapMode(state.screenMode);
        const bool isVoidEnv = (state.currentEnvironmentId == "void" || state.currentEnvironmentId.empty());
        const auto targets = vrplayer::ResolveAmbientAndGlowIntensities(
            get_ambient_mode_enabled() != 0,
            get_screen_glow_intensity(),
            vrplayer::kAmbientMaxIntensity,
            isSphereOrCubemap,
            state.thermalLevel,
            state.activeVideoFrame != nullptr,
            state.passthroughActive,
            isVoidEnv,
            state.envMeshLoaded);

        const float haloRef = std::max(targets.voidHaloTarget, vrplayer::kAmbientMaxIntensity);
        const float haloFadeStep =
            (vrplayer::kAmbientColorSmoothSeconds > 0.0f)
                ? (dt / vrplayer::kAmbientColorSmoothSeconds) * haloRef
                : haloRef;
        state.ambientIntensity = MoveTowards(state.ambientIntensity, targets.voidHaloTarget, haloFadeStep);

        const float glowRef = std::max(targets.roomGlowTarget, vrplayer::kAmbientMaxIntensity);
        const float glowFadeStep =
            (vrplayer::kAmbientColorSmoothSeconds > 0.0f)
                ? (dt / vrplayer::kAmbientColorSmoothSeconds) * glowRef
                : glowRef;
        state.roomScreenGlowIntensity = MoveTowards(state.roomScreenGlowIntensity, targets.roomGlowTarget, glowFadeStep);
    }

    // So despacha toque/hover pra um painel de fato visivel (evita "clique
    // invisivel" num painel escondido pelo auto-hide); a deteccao geometrica
    // acima continua sempre ativa pra poder trazer o painel de volta.
    bool uiVisible = state.uiAlpha > vrplayer::kPanelLayerSwitchAlpha;
    bool controlsVisible = state.controlsAlpha > vrplayer::kPanelLayerSwitchAlpha;
    bool modalVisible = state.modalAlpha > vrplayer::kPanelLayerSwitchAlpha;
    bool browserVisible = state.browserHasFrame && state.browserActive;
    int dispatchHitPanel = 0;
    if (currentHitPanel == 3 && modalVisible) {
        dispatchHitPanel = 3;
    } else if (currentHitPanel == 4 && browserVisible) {
        dispatchHitPanel = 4;
    } else if (currentHitPanel == 1 && uiVisible) {
        dispatchHitPanel = 1;
    } else if (currentHitPanel == 2 && controlsVisible) {
        dispatchHitPanel = 2;
    }

    int action = -1;
    if (currTrigger && !prevTrigger && dispatchHitPanel != 0 && !state.isBrowserGrabbed) {
        action = 0; // DOWN
        state.isTouchDown = true;
        state.activePanel = dispatchHitPanel;
    } else if (!currTrigger && prevTrigger && state.isTouchDown) {
        action = 1; // UP
        state.isTouchDown = false;
    } else if (currTrigger && state.isTouchDown && !state.isBrowserGrabbed) {
        action = 2; // MOVE
    } else if (dispatchHitPanel != 0 && !state.isTouchDown && !state.isBrowserGrabbed) {
        action = 7; // HOVER_MOVE
        state.activePanel = dispatchHitPanel;
    }

    if (action >= 0) {
        int targetPanel = (action == 7) ? dispatchHitPanel : state.activePanel;
        if (targetPanel != 0) {
            float sendU = (currentHitPanel == targetPanel) ? hitU : state.lastUvX;
            float sendV = (currentHitPanel == targetPanel) ? hitV : state.lastUvY;
            JNIEnv* env = nullptr;
            state.app->activity->vm->AttachCurrentThread(&env, nullptr);
            if (env) {
                jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
                const char* methodName = (targetPanel == 4) ? "dispatchBrowserTouch"
                                       : ((targetPanel == 3) ? "dispatchModalVRTouch"
                                       : ((targetPanel == 2) ? "dispatchControlsVRTouch" : "dispatchVRTouch"));
                jmethodID touchMethod = env->GetStaticMethodID(vrActivityClass, methodName, "(Lcom/tucavr/VRActivity;FFI)V");
                if (touchMethod) {
                    env->CallStaticVoidMethod(vrActivityClass, touchMethod, state.app->activity->clazz, sendU, sendV, action);
                }
                env->DeleteLocalRef(vrActivityClass);
            }
        }
        if (action == 1) {
            state.activePanel = 0;
        }
    }

    // Cursor/reticulo no ponto de acerto — desenhado por DrawUiQuads. GLES
    // usa 2 segmentos que compartilham o StartPos pra parecer um disco
    // solido (o BeamRenderer dele desvanece a opacidade ao longo do
    // segmento); o pipeline de beam deste caminho usa cor solida
    // (quad.frag), entao um unico segmento curto ja basta.
    state.cursorDotVisible = dispatchHitPanel != 0;
    if (state.cursorDotVisible) {
        state.cursorDotPos = {
            state.lastRayOrigin.x + state.lastRayDir.x * state.lastHitDist,
            state.lastRayOrigin.y + state.lastRayDir.y * state.lastHitDist,
            state.lastRayOrigin.z + state.lastRayDir.z * state.lastHitDist,
        };
    }
    // O laser só é visível se estiver mirando em um painel interativo visível ou manipulando a tela via grab
    state.beamVisible = state.hasRay && ((dispatchHitPanel != 0 && state.lastHitDist > 0.0f) || state.isScreenGrabbed);

    // Haptics follow the active pointer hand so left-dominant users feel hover/click pulses.
    const XrPath activeHapticPath = useLeft ? leftPath : rightPath;
    if (dispatchHitPanel != 0 && dispatchHitPanel != state.lastHoverPanel) {
        if (state.hoverHapticsEnabled) {
            FireHaptic(state, activeHapticPath, 0.25f, XR_MIN_HAPTIC_DURATION);
        }
    }
    state.lastHoverPanel = dispatchHitPanel;
    if (action == 0) {
        FireHaptic(state, activeHapticPath, 0.6f, 20000000 /* 20ms */);
    }

    // --- A/X/B/Y/Menu (Estagio 6, paridade com GLES T4.4) ---
    XrActionStateGetInfo aInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    aInfo.action = state.aButtonAction;
    XrActionStateBoolean aState{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(state.session, &aInfo, &aState);

    XrActionStateGetInfo xInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    xInfo.action = state.xButtonAction;
    XrActionStateBoolean xState{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(state.session, &xInfo, &xState);

    XrActionStateGetInfo bInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    bInfo.action = state.bButtonAction;
    XrActionStateBoolean bState{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(state.session, &bInfo, &bState);

    XrActionStateGetInfo yInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    yInfo.action = state.yButtonAction;
    XrActionStateBoolean yState{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(state.session, &yInfo, &yState);

    XrActionStateGetInfo menuInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    menuInfo.action = state.menuAction;
    XrActionStateBoolean menuState{XR_TYPE_ACTION_STATE_BOOLEAN};
    xrGetActionStateBoolean(state.session, &menuInfo, &menuState);

    bool currA = aState.currentState == XR_TRUE;
    bool currX = xState.currentState == XR_TRUE;
    bool currB = bState.currentState == XR_TRUE;
    bool currY = yState.currentState == XR_TRUE;
    bool currMenu = menuState.currentState == XR_TRUE;

    // Se o modal estiver ativo e NÃO acoplado, fechar modal ao clicar fora ou ao pressionar B/Y (se habilitado)
    if (state.modalActive && !state.modalDocked) {
        if (((currTrigger && !prevTrigger && dispatchHitPanel == 0) ||
             (((currB && !state.prevB) || (currY && !state.prevY)) && state.byButtonAsBack)) && !keyboardActive) {
            state.modalActive = false;
            ::g_modalPanelActive.store(false);
            JNIEnv* env = nullptr;
            state.app->activity->vm->AttachCurrentThread(&env, nullptr);
            if (env) {
                jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
                jmethodID dismissMethod = env->GetStaticMethodID(vrActivityClass, "dismissModalFromNative", "(Lcom/tucavr/VRActivity;)V");
                if (dismissMethod) {
                    env->CallStaticVoidMethod(vrActivityClass, dismissMethod, state.app->activity->clazz);
                }
                env->DeleteLocalRef(vrActivityClass);
            }
        }
    } else {
        // A (direita) ou X (esquerda) = Play/Pause.
        // Trigger fora de qualquer painel de UI (dispatchHitPanel == 0) funciona como atalho de Play/Pause
        // tanto em vídeos 2D planos quanto em vídeos esféricos (180° SBS / 360°).
        // No Hand Tracking, o pinch na tela 2D é reservado exclusivamente para Grab & Drag.
        bool triggerOutsideUi = currTrigger && !prevTrigger && (dispatchHitPanel == 0);
        bool handTrackingGrabPinch = state.handTrackingActive &&
                                     ((state.isHoveringScreen && !IsSphereMode(state.screenMode)) ||
                                      state.isHoveringSecondScreen);
        bool triggerPlayPause = triggerOutsideUi && !handTrackingGrabPinch;
        bool buttonPlayPause = (currA && !state.prevA) || (currX && !state.prevX);

        // Limpa a dispensa explícita quando uma ação intencional do usuário ocorrer
        if ((currA && !state.prevA) || (currX && !state.prevX) || (currTrigger && !prevTrigger)) {
            state.controlsExplicitlyDismissed = false;
        }

        if ((buttonPlayPause || triggerPlayPause) && !keyboardActive) {
            if (isSimulated && triggerPlayPause) {
                LOGI("Input: trigger outside the panels toggled play/pause");
            }
            toggle_play_pause();
            if (vrplayer::ControlsMayShow(state.hasActiveMedia, state.browserActive, state.statsFullActive)) {
                state.controlsIdleTime = 0.0f;
                state.controlsAlpha = 1.0f;
                state.controlsExplicitlyDismissed = false;
            }
        }

        // B (direita) ou Y (esquerda) = navegação hierárquica para trás (Issue #87, controlada por byButtonAsBack).
        // 1. Se o teclado virtual estiver ativo ou byButtonAsBack estiver desativado, B/Y não altera visibilidade.
        // 2. Se a UI principal estiver visível, chama handleBackFromNative: se tratado, mantém a UI visível.
        // 3. Se não foi tratado pela UI (ou já está na raiz), oculta os painéis (dispensa rápida).
        // 4. Se os painéis estavam ocultos, reabre-os instantaneamente.
        // With the browser open, Home is hidden behind it, so B/Y must not navigate it back either.
        if (((currB && !state.prevB) || (currY && !state.prevY)) && !keyboardActive && state.byButtonAsBack &&
            !state.browserActive) {
            bool controlsVisible = (state.controlsAlpha > 0.05f) || (state.controlsIdleTime < kUiAutoHideSeconds);
            bool uiVisible = (state.uiAlpha > 0.05f) || (state.uiIdleTime < kUiAutoHideSeconds);

            bool backHandled = false;
            if (uiVisible) {
                JNIEnv* env = nullptr;
                state.app->activity->vm->AttachCurrentThread(&env, nullptr);
                if (env) {
                    jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
                    jmethodID backMethod = env->GetStaticMethodID(vrActivityClass, "handleBackFromNative", "(Lcom/tucavr/VRActivity;)Z");
                    if (backMethod) {
                        jboolean res = env->CallStaticBooleanMethod(vrActivityClass, backMethod, state.app->activity->clazz);
                        backHandled = (res == JNI_TRUE);
                    }
                    env->DeleteLocalRef(vrActivityClass);
                }
            }

            if (!backHandled) {
                ApplyPanelToggle(state, vrplayer::ResolvePanelToggle(state.browserActive, controlsVisible || uiVisible));
            }
        }
    }
    state.prevA = currA;
    state.prevX = currX;
    state.prevB = currB;
    state.prevY = currY;

    // Menu: long-press = recenter da cena inteira; short-press (no RELEASE,
    // e so se o long-press nao tiver disparado durante o hold) = alterna
    // controles e Home da mesma forma que B/Y.
    if (currMenu) {
        state.menuHoldTime += dt;
        if (!state.recenterFiredThisHold && state.menuHoldTime >= kRecenterHoldSeconds) {
            const auto res = vrplayer::ComputeRecenter(
                state.bedModeEnabled, headOrientation, headCenter, 1.5f);
            vrplayer::ApplyRecenter(state, res);
            state.screenPosition = state.defaultScreenPosition;
            state.screenScaleX = state.defaultScreenScaleX;
            state.screenScaleY = state.defaultScreenScaleY;
            state.userCustomScreenScale = false;
            ::g_resetScreenPositionRequested.store(true);
            state.isScreenGrabbed = false;
            state.screenGrabOffsetBase = {0.0f, 0.0f, 0.0f};
            NotifyScreenTransformReset(state);
            if (state.second.screen.IsOpen()) {
                PlaceSecondScreenBesideMain(state);
            }
            state.browserPosition = vrplayer::kBrowserSpawnLocalPosition;
            state.isBrowserGrabbed = false;
            state.recenterFiredThisHold = true;
            FireHaptic(state, rightPath, 0.5f, 30000000 /* 30ms */);
        }
    } else {
        if (state.prevMenu && !state.recenterFiredThisHold && !keyboardActive) {
            bool controlsVisible = (state.controlsAlpha > 0.05f) || (state.controlsIdleTime < kUiAutoHideSeconds);
            bool uiVisible = (state.uiAlpha > 0.05f) || (state.uiIdleTime < kUiAutoHideSeconds);
            ApplyPanelToggle(state, vrplayer::ResolvePanelToggle(state.browserActive, controlsVisible || uiVisible));
        }
        state.menuHoldTime = 0.0f;
        state.recenterFiredThisHold = false;
    }
    state.prevMenu = currMenu;

    // Progresso de reproducao -> UI Kotlin, throttled (~10x/seg a 60fps,
    // mesmo throttle do GLES — seek() e uma operacao pesada).
    state.frameCount++;
    if (state.frameCount % 6 == 0) {
        get_video_progress(&state.lastKnownProgressCurrent, &state.lastKnownProgressTotal);
        if (state.lastKnownProgressTotal > 0.0f) {
            JNIEnv* env = nullptr;
            state.app->activity->vm->AttachCurrentThread(&env, nullptr);
            if (env) {
                jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
                jmethodID updateMethod = env->GetStaticMethodID(
                    vrActivityClass, "updateMediaProgress", "(Lcom/tucavr/VRActivity;FF)V");
                if (updateMethod) {
                    env->CallStaticVoidMethod(vrActivityClass, updateMethod, state.app->activity->clazz,
                        state.lastKnownProgressCurrent, state.lastKnownProgressTotal);
                }
                env->DeleteLocalRef(vrActivityClass);
            }
        }

        // "Buffer estilo YouTube" (ver media_logic::buffer_gate): segundos
        // ja bufferizados a frente do ponteiro, pro indicador visual
        // (secondaryProgress do SeekBar). Chamada JNI separada em vez de
        // ampliar a assinatura de updateMediaProgress acima — nao mexe no
        // metodo existente nem no call site dele.
        {
            float bufferedAheadSec = get_buffered_ahead_sec();
            JNIEnv* env = nullptr;
            state.app->activity->vm->AttachCurrentThread(&env, nullptr);
            if (env) {
                jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
                jmethodID bufferedMethod = env->GetStaticMethodID(
                    vrActivityClass, "updateBufferedProgress", "(Lcom/tucavr/VRActivity;F)V");
                if (bufferedMethod) {
                    env->CallStaticVoidMethod(vrActivityClass, bufferedMethod, state.app->activity->clazz,
                        bufferedAheadSec);
                }
                env->DeleteLocalRef(vrActivityClass);
            }
        }

        // Feedback de loading/play-pause (T-seek-ux), paridade com o
        // caminho GLES — NAO gated por progressTotal>0: precisa disparar
        // ja no primeiro load, antes de qualquer duracao ser conhecida.
        {
            uint32_t isLoading = get_playback_is_loading();
            uint32_t isPlaying = get_playback_is_playing();
            JNIEnv* env = nullptr;
            state.app->activity->vm->AttachCurrentThread(&env, nullptr);
            if (env) {
                jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
                jmethodID stateMethod = env->GetStaticMethodID(
                    vrActivityClass, "updateMediaState", "(Lcom/tucavr/VRActivity;ZZ)V");
                if (stateMethod) {
                    env->CallStaticVoidMethod(vrActivityClass, stateMethod, state.app->activity->clazz,
                        (jboolean)(isLoading != 0), (jboolean)(isPlaying != 0));
                }
                env->DeleteLocalRef(vrActivityClass);
            }
        }

        // HUD de debug (docs/DEBUGGING.md)
        if (g_debugStatsEnabled.load(std::memory_order_relaxed)) {
            StereoParams spHud = GetStereoParams(state.screenMode, 0);
            const char* upscaleStr = "OFF";
            if (state.upscalingMode == 1) upscaleStr = "QUAL";
            else if (state.upscalingMode == 2) upscaleStr = "PERF";
            else if (state.upscalingMode == 3) upscaleStr = "AUTO";

            DebugStats stats;
            stats.backend = "VULKAN";
            stats.screenMode = ScreenModeName(state.screenMode);
            stats.stereoLayout = spHud.stereoLayout;
            stats.polar180 = spHud.polar180;
            stats.swapEyes = spHud.swapEyes;
            stats.hasActiveFrame = (state.activeVideoFrame != nullptr) ? 1 : 0;
            stats.msSinceLastVideoFrame = state.msSinceLastVideoFrame;
            stats.videoFps = state.videoFps;
            stats.decodedFps = state.decodedFps;
            stats.outputFps = state.outputFps;
            stats.droppedFps = state.droppedFps;
            stats.videoJitterMs = state.videoJitterMs;
            stats.netMBs = state.netMBs;
            stats.videoQueueDepth = state.videoQueueDepth;
            stats.videoPresentationPending = state.videoPresentationPending;
            stats.bufferedAheadSec = get_buffered_ahead_sec();
            stats.seekLatencyMs = get_last_seek_latency_ms();
            stats.smoothedFps = state.smoothedFps;
            stats.lastFrameMs = state.lastFrameMs;
            stats.gpuTimeMs = state.lastGpuTimeMs;
            stats.smoothedGpuTimeMs = state.smoothedGpuTimeMs;
            stats.upscalingMode = upscaleStr;
            stats.upscalingSharpness = state.upscalingSharpness;
            stats.mqsrEnabled = (int)(state.supportsMqsr && state.upscalingEnabled);

            const char* qualityLevelStr = "HIGH";
            switch (state.qualityLevel) {
                case 0: qualityLevelStr = "ULTRA"; break;
                case 1: qualityLevelStr = "HIGH"; break;
                case 2: qualityLevelStr = "MEDIUM"; break;
                case 3: qualityLevelStr = "LOW"; break;
                case 4: qualityLevelStr = "EMERGENCY"; break;
                default: qualityLevelStr = "HIGH"; break;
            }
            stats.qualityLevel = qualityLevelStr;

            const char* qualityReasonStr = "NONE";
            switch (state.qualityReason) {
                case 1: qualityReasonStr = "THERMAL"; break;
                case 2: qualityReasonStr = "GPU_OVERLOAD"; break;
                case 3: qualityReasonStr = "PACING_LAG"; break;
                case 4: qualityReasonStr = "DROPPED_FRAMES"; break;
                case 5: qualityReasonStr = "RECOVERY"; break;
                case 6: qualityReasonStr = "MANUAL"; break;
                default: qualityReasonStr = "NONE"; break;
            }
            stats.qualityReason = qualityReasonStr;

            stats.drawCallCount = state.lastFrameDrawCallCount;
            stats.triangleCount = state.lastFrameTriangleCount;

            stats.stutterCount = state.stutterCount;
            stats.freezeCount = state.freezeCount;
            stats.thermalLevel = state.thermalLevel;
            stats.renderResolutionScale = state.renderResolutionScale;
            stats.displayRefreshRate = state.displayRefreshRate;
            stats.avDriftMs = get_last_av_drift_ms();
            stats.netLastFetchMs = get_network_last_block_fetch_ms();
            stats.netBlockMBs = get_network_last_block_mibs();
            stats.netBlocksFetched = get_network_blocks_fetched();
            stats.netBlocksDiscarded = get_network_blocks_discarded();
            stats.foveationEnabled = (int)get_foveation_enabled();
            stats.spatialAudioMode = (int)get_spatial_audio_mode();
            stats.spatialHeadTracking = (int)get_spatial_audio_head_tracking();
            stats.playbackSpeed = get_playback_speed();
            stats.audioVolume = get_video_volume();
            stats.audioTrackIndex = (int)get_audio_track_index();
            stats.audioTrackCount = (int)get_audio_track_count();
            stats.subtitleTrackIndex = get_subtitle_track();
            stats.subtitleOffsetMs = (int32_t)get_subtitle_offset_ms();

            // F1: D-02 e D-04.
            stats.videoStallCount = state.videoStallCount;
            auto freshnessNow = std::chrono::steady_clock::now();
            stats.videoStatsAgeMs = state.videoFreshness.UpdateAndGetAgeMs(state.lastDecodedFrameCount, freshnessNow);
            stats.networkStatsAgeMs = state.networkFreshness.UpdateAndGetAgeMs(stats.netBlocksFetched, freshnessNow);
            // F4: coleta nova na origem.
            stats.networkFetchFailures = get_network_fetch_failures();
            stats.networkSequentialStreak = get_network_sequential_streak();
            stats.networkThrottled = get_network_throttled();
            stats.audioQueueDepth = get_audio_queue_depth();
            stats.decodeErrorCount = get_decode_error_count();
            stats.demuxCorruptPacketCount = get_demux_corrupt_packet_count();
            stats.audioUnderrunCount = get_audio_underrun_count();
            stats.loadPhaseDemuxOpenMs = get_load_phase_demux_open_ms();
            stats.loadPhaseDecoderReadyMs = get_load_phase_decoder_ready_ms();
            stats.loadPhaseAudioReadyMs = get_load_phase_audio_ready_ms();

            // F3: XR_META_performance_metrics — amostrado a 1Hz por PollPerformanceMetrics
            // (chamado no mesmo bloco de RenderFrame), lido aqui a cada populate do HUD.
            stats.perfMetricsValidMask = state.perfMetricsValidMask;
            stats.perfAppCpuFrametimeMs = state.perfAppCpuFrametimeMs;
            stats.perfAppGpuFrametimeMs = state.perfAppGpuFrametimeMs;
            stats.perfMotionToPhotonLatencyMs = state.perfMotionToPhotonLatencyMs;
            stats.perfCompositorCpuFrametimeMs = state.perfCompositorCpuFrametimeMs;
            stats.perfCompositorGpuFrametimeMs = state.perfCompositorGpuFrametimeMs;
            stats.perfCompositorDroppedFrameCount = state.perfCompositorDroppedFrameCount;
            stats.perfCompositorSpacewarpMode = state.perfCompositorSpacewarpMode;
            stats.perfDeviceCpuUtilAverage = state.perfDeviceCpuUtilAverage;
            stats.perfDeviceCpuUtilWorst = state.perfDeviceCpuUtilWorst;
            stats.perfDeviceGpuUtil = state.perfDeviceGpuUtil;

            // F5 G2: histograma de frame time (contadores cumulativos desde o inicio do video atual).
            stats.histBucket0 = state.frameTimeHistogram[0];
            stats.histBucket1 = state.frameTimeHistogram[1];
            stats.histBucket2 = state.frameTimeHistogram[2];
            stats.histBucket3 = state.frameTimeHistogram[3];
            stats.histBucket4 = state.frameTimeHistogram[4];
            stats.histBucket5 = state.frameTimeHistogram[5];
            stats.histBucket6 = state.frameTimeHistogram[6];
            stats.histBucket7 = state.frameTimeHistogram[7];
            // audioUnderrunCount NAO serve de sinal de frescor (zero avancos e o caminho
            // saudavel esperado, ao contrario de netBlocksFetched/frames decodificados) —
            // continua 0 ate um contador de audio genuinamente continuo existir no wire.
            stats.audioStatsAgeMs = 0;
            stats.renderStatsAgeMs = 0; // computado a cada frame no loop de render — sempre atual

            // 4096 (era 2048): F1/F3/F4 somam ~20 campos aos 44 originais; ver g_debugStatsTruncated em debug_stats.h.
            char hudBuffer[4096];
            SerializeDebugStats(stats, hudBuffer, sizeof(hudBuffer));

            JNIEnv* env = nullptr;
            state.app->activity->vm->AttachCurrentThread(&env, nullptr);
            if (env) {
                jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
                jmethodID hudMethod = env->GetStaticMethodID(
                    vrActivityClass, "updateDebugHud", "(Lcom/tucavr/VRActivity;Ljava/lang/String;)V");
                if (hudMethod) {
                    jstring hudStr = env->NewStringUTF(hudBuffer);
                    env->CallStaticVoidMethod(vrActivityClass, hudMethod, state.app->activity->clazz, hudStr);
                    env->DeleteLocalRef(hudStr);
                }
                env->DeleteLocalRef(vrActivityClass);
            }
        }
    }

    // --- Thumbsticks (Estagio 6, paridade com GLES T3.6/T4.4) ---
    XrActionStateGetInfo rightStickInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    rightStickInfo.action = state.thumbstickAction;
    rightStickInfo.subactionPath = rightPath;
    XrActionStateVector2f rightStick{XR_TYPE_ACTION_STATE_VECTOR2F};
    xrGetActionStateVector2f(state.session, &rightStickInfo, &rightStick);

    XrActionStateGetInfo leftStickInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    leftStickInfo.action = state.thumbstickAction;
    leftStickInfo.subactionPath = leftPath;
    XrActionStateVector2f leftStick{XR_TYPE_ACTION_STATE_VECTOR2F};
    xrGetActionStateVector2f(state.session, &leftStickInfo, &leftStick);

    XrActionStateGetInfo squeezeInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    squeezeInfo.action = state.squeezeAction;
    XrActionStateFloat squeezeState{XR_TYPE_ACTION_STATE_FLOAT};
    xrGetActionStateFloat(state.session, &squeezeInfo, &squeezeState);
    if (isSimulated) {
        const bool controller = simulated.source == vrplayer::InputSource::Controller;
        const bool rightController = controller && !simulated.leftHand;
        const XrVector2f idle = {0.0f, 0.0f};
        rightStick.currentState = rightController ? simulated.stick : idle;
        leftStick.currentState = (controller && simulated.leftHand) ? simulated.stick : idle;
        // The squeeze action is bound to the right controller only.
        squeezeState.currentState = rightController ? simulated.grip : 0.0f;
    }

    // Transformation loading requested via JNI (persistence). Kotlin sends it right after requesting the
    // environment, so it waits for the swap: ApplyLoadedEnvironment would overwrite it with the defaults.
    const bool environmentSettled = !::g_environmentChangeRequested.load() &&
                                    state.envTransitionPhase == EnvironmentTransitionPhase::IDLE;
    if (environmentSettled && ::g_setScreenTransformRequested.exchange(false)) {
        state.screenPosition.x = ::g_requestedScreenPosX.load();
        state.screenPosition.y = ::g_requestedScreenPosY.load();
        state.screenPosition.z = ::g_requestedScreenPosZ.load();
        const float reqScaleX = ::g_requestedScreenScaleX.load();
        state.userCustomScreenScale = true;
        state.userScreenBoundWidth = reqScaleX > 0.001f ? reqScaleX : vrplayer::kDefaultBaseScreenWidth;

        const auto fit = ComputeScreenFit(state, CurrentScreenContentAspect(state));
        state.screenScaleX = fit.x;
        state.screenScaleY = fit.y;
        state.isScreenGrabbed = false;
        LOGI("Screen: position and scale loaded via JNI: pos={%.2f, %.2f, %.2f}, scale={%.2f, %.2f}",
             state.screenPosition.x, state.screenPosition.y, state.screenPosition.z,
             state.screenScaleX, state.screenScaleY);
    }
    // Applied after the main screen's, since the default placement is relative to it.
    if (environmentSettled && state.second.screen.IsOpen() && ::g_secondScreenTransformRequested.exchange(false)) {
        vrplayer::VirtualScreen& second = state.second.screen;
        const float boundWidth = ::g_requestedSecondScreenBoundWidth.load();
        if (boundWidth > 0.0f) {
            second.position = vrplayer::ClampScreenPosition({::g_requestedSecondScreenPosX.load(),
                                                             ::g_requestedSecondScreenPosY.load(),
                                                             ::g_requestedSecondScreenPosZ.load()});
            second.boundWidth = vrplayer::ClampScreenBoundWidth(boundWidth);
            second.scale = vrplayer::ComputeUserBoundFit(state.second.contentAspect, second.boundWidth);
        } else {
            PlaceSecondScreenBesideMain(state);
        }
        if (state.grabbedScreen == vrplayer::kSecondScreenIndex) {
            state.isScreenGrabbed = false;
        }
        LOGI("Second screen: transform %s via JNI: pos={%.2f, %.2f, %.2f}, boundWidth=%.2f",
             boundWidth > 0.0f ? "loaded" : "reset beside the main screen", second.position.x, second.position.y,
             second.position.z, second.boundWidth);
    }

    // Screen position reset requested via JNI or Reset
    if (::g_resetScreenPositionRequested.exchange(false)) {
        state.screenPosition = state.defaultScreenPosition;
        state.screenScaleX = state.defaultScreenScaleX;
        state.screenScaleY = state.defaultScreenScaleY;
        state.userCustomScreenScale = false;
        state.isScreenGrabbed = false;
        // As in recenter: a second screen left at its old spot could end up overlapping the reset main screen.
        if (state.second.screen.IsOpen()) {
            PlaceSecondScreenBesideMain(state);
        }
        LOGI("Screen: position and scale reset to current environment defaults: pos={%.2f, %.2f, %.2f}, scale={%.2f, %.2f}",
             state.screenPosition.x, state.screenPosition.y, state.screenPosition.z,
             state.screenScaleX, state.screenScaleY);
    }

    // Bed Mode synchronization requested via JNI
    bool reqBedMode = ::g_bedModeEnabled.load();
    if (reqBedMode != state.bedModeEnabled) {
        state.bedModeEnabled = reqBedMode;
        if (state.bedModeEnabled) {
            const auto res = vrplayer::ComputeRecenter(
                true, headOrientation, headCenter, 1.5f);
            vrplayer::ApplyRecenter(state, res);
        } else {
            state.sceneOrientation = QuatFromYaw(state.sceneYawOffset);
            state.sceneOrientationMatrix = Mat4RotationY(state.sceneYawOffset);
        }
        LOGI("Bed Mode: %s", state.bedModeEnabled ? "ENABLED (3DoF reclined)" : "DISABLED (Yaw-only)");
    }

    // Screen curvature synchronization requested via JNI
    if (::g_screenCurvatureDirty.exchange(false)) {
        state.screenCurvature = ::g_screenCurvature.load();
        LOGI("Screen: Curvature updated via JNI -> %.2f", state.screenCurvature);
    }

    // Recenter requested explicitly via JNI / UI
    if (::g_recenterRequested.exchange(false)) {
        const auto res = vrplayer::ComputeRecenter(
            state.bedModeEnabled, headOrientation, headCenter, 1.5f);
        vrplayer::ApplyRecenter(state, res);
        state.screenPosition = state.defaultScreenPosition;
        state.screenScaleX = state.defaultScreenScaleX;
        state.screenScaleY = state.defaultScreenScaleY;
        state.userCustomScreenScale = false;
        state.isScreenGrabbed = false;
        state.screenGrabOffsetBase = {0.0f, 0.0f, 0.0f};
        NotifyScreenTransformReset(state);
        if (state.second.screen.IsOpen()) {
            PlaceSecondScreenBesideMain(state);
        }
        state.browserPosition = vrplayer::kBrowserSpawnLocalPosition;
        state.isBrowserGrabbed = false;
        LOGI("Recenter executed via JNI: bedMode=%d, yaw=%.2f deg, pitch=%.2f deg",
             (int)state.bedModeEnabled, res.yawOffset * (180.0f / 3.14159265f),
             res.pitchOffset * (180.0f / 3.14159265f));
    }

    // Thumbstick scrolling on the UI (Home/Files), modal, or browser panel
    if ((dispatchHitPanel == 1 || dispatchHitPanel == 3 || dispatchHitPanel == 4) && !state.isScreenGrabbed && !state.isBrowserGrabbed && !state.isTouchDown) {
        float stickY = (fabsf(rightStick.currentState.y) > 0.15f)
            ? rightStick.currentState.y
            : ((useLeft && fabsf(leftStick.currentState.y) > 0.15f) ? leftStick.currentState.y : 0.0f);
        if (stickY != 0.0f && dt > 0.0f) {
            const float kScrollSpeedPixelsPerSec = 1200.0f;
            float scrollDeltaY = -stickY * kScrollSpeedPixelsPerSec * dt;
            JNIEnv* env = nullptr;
            state.app->activity->vm->AttachCurrentThread(&env, nullptr);
            if (env) {
                jclass vrActivityClass = env->GetObjectClass(state.app->activity->clazz);
                const char* methodName = (dispatchHitPanel == 4) ? "dispatchBrowserScroll"
                                       : ((dispatchHitPanel == 3) ? "dispatchModalVRScroll" : "dispatchVRScroll");
                jmethodID scrollMethod = env->GetStaticMethodID(vrActivityClass, methodName, "(Lcom/tucavr/VRActivity;FFF)V");
                if (scrollMethod) {
                    env->CallStaticVoidMethod(vrActivityClass, scrollMethod, state.app->activity->clazz, state.lastUvX, state.lastUvY, scrollDeltaY);
                }
                env->DeleteLocalRef(vrActivityClass);
            }
        }
    }

    // Thumbstick direito e Grab & Drag (T2.5 com Trava de Intenção T3.6)
    {
        const float kDeadzone = 0.15f;
        float sx = (fabsf(rightStick.currentState.x) < kDeadzone) ? 0.0f : rightStick.currentState.x;
        float sy = (fabsf(rightStick.currentState.y) < kDeadzone) ? 0.0f : rightStick.currentState.y;
        if (sx != 0.0f || sy != 0.0f) {
            state.controlsExplicitlyDismissed = false;
        }
        bool gripHeld = squeezeState.currentState > 0.5f;
        bool prevGrabbed = state.isScreenGrabbed;
        static bool s_prevDirectAdjustActive = false;

        const XrVector3f sceneAnchor = state.bedModeEnabled
            ? headCenter
            : Vec3Add(state.sceneTranslationOffset, {0.0f, 1.5f, 0.0f});

        // Grab & Drag acts on one screen at a time: the one the laser selected when the grab started (#49).
        auto beginScreenGrab = [&]() {
            state.isScreenGrabbed = true;
            state.grabbedScreen = aimedScreen;
            state.screenGrabbedByHand = state.handTrackingActive;
            state.grabDistance = vrplayer::ClampGrabDistance(tAimedScreen);
            if (state.hasRay) {
                const XrVector3f hitWorld = Vec3Add(state.lastRayOrigin, Vec3Scale(state.lastRayDir, state.grabDistance));
                const XrVector3f hitBase = vrplayer::WorldPointToBase(hitWorld, sceneAnchor, state.sceneOrientationMatrix);
                state.screenGrabOffsetBase = Vec3Sub(ScreenPositionFor(state, aimedScreen), hitBase);
            } else {
                state.screenGrabOffsetBase = {0.0f, 0.0f, 0.0f};
            }
        };
        auto dragGrabbedScreen = [&]() {
            XrVector3f targetWorld = Vec3Add(state.lastRayOrigin, Vec3Scale(state.lastRayDir, state.grabDistance));
            XrVector3f targetBase = vrplayer::WorldPointToBase(targetWorld, sceneAnchor, state.sceneOrientationMatrix);
            ScreenPositionFor(state, state.grabbedScreen) =
                vrplayer::ClampScreenPosition(Vec3Add(targetBase, state.screenGrabOffsetBase));
        };
        auto grabbedScreenPresent = [&]() {
            return (state.grabbedScreen == vrplayer::kSecondScreenIndex) ? SecondScreenShown(state) : screenActive;
        };
        // Losing the ray ends the grab here, after prevGrabbed was sampled, so the release below saves the position.
        // So does a controller/hand switch: grabDistance and screenGrabOffsetBase belong to the other source's ray.
        const bool grabSourceChanged = state.isScreenGrabbed && state.screenGrabbedByHand != state.handTrackingActive;
        if (state.isScreenGrabbed && (!state.hasRay || grabSourceChanged || !grabbedScreenPresent())) {
            state.isScreenGrabbed = false;
        }
        // The new source may grab only from the next frame, or this frame's release would go unnoticed and unsaved.
        const bool isAimingScreen = (aimedScreen != vrplayer::kNoScreen) && !grabSourceChanged;

        if (state.handTrackingActive) {
            // Hand Tracking: pinching and holding aiming at a virtual screen (outside UI panels) triggers Grab & Drag
            if (!state.isScreenGrabbed && currTrigger && isAimingScreen) {
                beginScreenGrab();
            } else if (state.isScreenGrabbed) {
                if (currTrigger && state.hasRay) {
                    dragGrabbedScreen();
                } else {
                    state.isScreenGrabbed = false;
                }
            }
            if (prevGrabbed && !state.isScreenGrabbed && grabbedScreenPresent()) {
                NotifyScreenTransformChangedFor(state, state.grabbedScreen);
            }
        } else {
            // Controller Touch Plus (Option B):
            bool directAdjustCombo = screenActive && gripHeld && currTrigger && (currentHitPanel == 0) && !state.modalActive;
            // Screen the grip+trigger adjustment moves, chosen when the combo starts.
            static int s_directAdjustScreen = vrplayer::kMainScreenIndex;

            bool isAimingBrowser = (currentHitPanel == 4 && tBrowser > 0.0f && !state.modalActive);
            bool directBrowserCombo = gripHeld && currTrigger && (currentHitPanel == 4 || state.isBrowserGrabbed) && !state.modalActive;

            if (directAdjustCombo) {
                state.isScreenGrabbed = false;
                if (!s_prevDirectAdjustActive) {
                    s_directAdjustScreen = (aimedScreen == vrplayer::kSecondScreenIndex) ? vrplayer::kSecondScreenIndex
                                                                                         : vrplayer::kMainScreenIndex;
                    FireHaptic(state, rightPath, 0.4f, 25000000 /* 25ms */);
                }
                if (sy != 0.0f || sx != 0.0f) {
                    const float kMoveSpeedMetersPerSec = 1.5f;
                    XrVector3f& position = ScreenPositionFor(state, s_directAdjustScreen);
                    position.z -= sy * kMoveSpeedMetersPerSec * dt;
                    position.y += sx * kMoveSpeedMetersPerSec * dt;
                    position = vrplayer::ClampScreenPosition(position);
                }
            } else if (gripHeld && ((state.isScreenGrabbed && (state.grabbedScreen == vrplayer::kSecondScreenIndex ||
                                                                !IsSphereMode(state.screenMode))) ||
                                    isAimingScreen)) {
                if (!state.isScreenGrabbed && isAimingScreen) {
                    beginScreenGrab();
                    FireHaptic(state, rightPath, 0.4f, 20000000 /* 20ms */);
                }

                if (state.isScreenGrabbed) {
                    if (sy != 0.0f) {
                        const float kResizeSpeedMetersPerSec = 1.2f;
                        ResizeScreen(state, state.grabbedScreen, sy * kResizeSpeedMetersPerSec * dt);
                    }

                    if (sx != 0.0f) {
                        const float kPushPullSpeed = 1.5f;
                        state.grabDistance = vrplayer::ClampGrabDistance(state.grabDistance - sx * kPushPullSpeed * dt);
                    }

                    if (state.hasRay) {
                        dragGrabbedScreen();
                    }
                }
            } else {
                state.isScreenGrabbed = false;
            }

            // Grab & Drag / direct adjustment of the web browser
            if (directBrowserCombo) {
                state.isBrowserGrabbed = false;
                if (sy != 0.0f || sx != 0.0f) {
                    const float kMoveSpeedMetersPerSec = 1.5f;
                    state.browserPosition.z -= sy * kMoveSpeedMetersPerSec * dt;
                    state.browserPosition.y += sx * kMoveSpeedMetersPerSec * dt;
                    state.browserPosition.z = std::min(-0.8f, std::max(state.browserPosition.z, -10.0f));
                    state.browserPosition.y = std::max(0.3f, std::min(state.browserPosition.y, 3.5f));
                    state.browserPosition.x = std::max(-4.0f, std::min(state.browserPosition.x, 4.0f));
                }
            } else if (gripHeld && (state.isBrowserGrabbed || isAimingBrowser)) {
                if (!state.isBrowserGrabbed && isAimingBrowser) {
                    state.isBrowserGrabbed = true;
                    state.browserGrabDistance = std::max(0.8f, std::min(tBrowser, 8.0f));
                    FireHaptic(state, rightPath, 0.4f, 20000000 /* 20ms */);
                }

                if (state.isBrowserGrabbed) {
                    if (sy != 0.0f) {
                        const float kResizeSpeedMetersPerSec = 1.2f;
                        float newWidth = state.browserScaleX + sy * kResizeSpeedMetersPerSec * dt;
                        newWidth = std::max(0.8f, std::min(newWidth, 8.0f));
                        state.browserScaleX = newWidth;
                        state.browserScaleY = newWidth * kBrowserTexAspect;
                    }

                    if (sx != 0.0f) {
                        const float kPushPullSpeed = 1.5f;
                        state.browserGrabDistance -= sx * kPushPullSpeed * dt;
                        state.browserGrabDistance = std::max(0.8f, std::min(state.browserGrabDistance, 8.0f));
                    }

                    if (state.hasRay) {
                        XrVector3f targetWorld = Vec3Add(state.lastRayOrigin, Vec3Scale(state.lastRayDir, state.browserGrabDistance));
                        state.browserPosition = vrplayer::BrowserWorldToLocal3DoF(targetWorld, sceneAnchor, state.sceneOrientationMatrix);
                        state.browserPosition.z = std::min(-0.8f, std::max(state.browserPosition.z, -10.0f));
                        state.browserPosition.y = std::max(0.3f, std::min(state.browserPosition.y, 3.5f));
                        state.browserPosition.x = std::max(-4.0f, std::min(state.browserPosition.x, 4.0f));
                    }
                }
            } else {
                state.isBrowserGrabbed = false;
            }

            if (prevGrabbed && !state.isScreenGrabbed && grabbedScreenPresent()) {
                FireHaptic(state, rightPath, 0.2f, 15000000 /* 15ms */);
                NotifyScreenTransformChangedFor(state, state.grabbedScreen);
            }
            if (s_prevDirectAdjustActive && !directAdjustCombo && screenActive) {
                FireHaptic(state, rightPath, 0.2f, 15000000 /* 15ms */);
                NotifyScreenTransformChangedFor(state, s_directAdjustScreen);
            }
            s_prevDirectAdjustActive = directAdjustCombo;
        }
    }

    // Thumbstick esquerdo: X = seek (com cooldown, seek() e pesado), Y = volume.
    {
        const float kDeadzone = 0.2f;
        float lx = (fabsf(leftStick.currentState.x) < kDeadzone) ? 0.0f : leftStick.currentState.x;
        float ly = (fabsf(leftStick.currentState.y) < kDeadzone) ? 0.0f : leftStick.currentState.y;

        if (lx != 0.0f || ly != 0.0f) {
            if (vrplayer::ControlsMayShow(state.hasActiveMedia, state.browserActive, state.statsFullActive)) {
                state.controlsIdleTime = 0.0f;
                state.controlsAlpha = 1.0f;
                state.controlsExplicitlyDismissed = false;
            }
        }

        bool leftAimingUi = useLeft && (dispatchHitPanel == 1 || dispatchHitPanel == 3);
        if (ly != 0.0f && !leftAimingUi) {
            float vol = get_video_volume();
            vol = std::max(0.0f, std::min(1.0f, vol + ly * 0.5f * dt));
            set_video_volume(vol);
        }

        state.seekRepeatCooldown = std::max(0.0f, state.seekRepeatCooldown - dt);
        if (lx != 0.0f && state.seekRepeatCooldown <= 0.0f && state.lastKnownProgressTotal > 0.0f) {
            const float kSeekJumpSeconds = 10.0f;
            float target = state.lastKnownProgressCurrent + (lx > 0.0f ? kSeekJumpSeconds : -kSeekJumpSeconds);
            target = std::max(0.0f, std::min(target, state.lastKnownProgressTotal));
            seek_video_playback(target);
            state.seekRepeatCooldown = 0.5f;
        }
    }

    TraceInput(state, isSimulated, dispatchHitPanel, aimedScreen);
}
