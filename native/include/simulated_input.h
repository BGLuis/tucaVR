#pragma once

// Debug-only simulated controller/hand (docs/DEBUGGING.md, SIMULATE_INPUT): the pure part, which turns adb commands
// into the per-frame aim pose, buttons and hand joints that UpdateInteraction reads in place of the runtime's.

#include "hand_tracking.h"
#include "vk_math.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <openxr/openxr.h>

namespace vrplayer {

constexpr float kDegToRad = 3.14159265f / 180.0f;
constexpr float kRadToDeg = 180.0f / 3.14159265f;

enum class InputSource : int {
    None = 0,
    Controller = 1,
    Hand = 2,
};

inline const char *InputSourceName(InputSource source) {
    switch (source) {
    case InputSource::Controller:
        return "controller";
    case InputSource::Hand:
        return "hand";
    default:
        return "none";
    }
}

// Ray in the space the aim pose is located in. Positive yaw turns left and positive pitch turns up, as in
// SET_CAMERA_OFFSET; yaw 0 and pitch 0 point at -Z.
struct SimulatedRay {
    XrVector3f origin = {0.0f, 0.0f, 0.0f};
    float yawDeg = 0.0f;
    float pitchDeg = 0.0f;
};

struct SimulatedInputCommand {
    InputSource source = InputSource::None; // None gives input back to the real devices
    bool leftHand = false;
    SimulatedRay ray; // a NaN field keeps the value the simulated ray already has
    bool trigger = false;
    float grip = 0.0f;
    XrVector2f stick = {0.0f, 0.0f};
    int32_t glideMs = 0; // time the ray takes to reach `ray`; 0 jumps
    int32_t holdMs = 0;  // time after which trigger, grip and stick are released; 0 holds them until the next command
};

struct SimulatedInputSample {
    InputSource source = InputSource::None;
    bool leftHand = false;
    SimulatedRay ray;
    bool trigger = false;
    float grip = 0.0f;
    XrVector2f stick = {0.0f, 0.0f};
};

inline XrPosef SimulatedRayPose(const SimulatedRay &ray) {
    return {QuatFromMat4(Mat4Multiply(Mat4RotationY(ray.yawDeg * kDegToRad), Mat4RotationX(ray.pitchDeg * kDegToRad))),
            ray.origin};
}

// Yaw and pitch that make a ray from `origin` cross `target`.
inline SimulatedRay AimSimulatedRay(const XrVector3f &origin, const XrVector3f &target) {
    const XrVector3f d = Vec3Sub(target, origin);
    return {origin, atan2f(-d.x, -d.z) * kRadToDeg, atan2f(d.y, sqrtf(d.x * d.x + d.z * d.z)) * kRadToDeg};
}

class InputSimulator {
public:
    // `startOrigin` is where the ray starts when the simulation turns on and the command gives no origin.
    void Apply(const SimulatedInputCommand &command, int64_t nowNs, const XrVector3f &startOrigin) {
        if (command.source == InputSource::None) {
            *this = InputSimulator{};
            return;
        }
        const bool wasActive = m_command.source != InputSource::None;
        const SimulatedRay current = wasActive ? RayAt(nowNs) : SimulatedRay{startOrigin, 0.0f, 0.0f};

        m_command = command;
        m_command.ray.origin.x = KeepIfNaN(command.ray.origin.x, current.origin.x);
        m_command.ray.origin.y = KeepIfNaN(command.ray.origin.y, current.origin.y);
        m_command.ray.origin.z = KeepIfNaN(command.ray.origin.z, current.origin.z);
        m_command.ray.yawDeg = KeepIfNaN(command.ray.yawDeg, current.yawDeg);
        m_command.ray.pitchDeg = KeepIfNaN(command.ray.pitchDeg, current.pitchDeg);
        m_from = wasActive ? current : m_command.ray;
        m_startNs = nowNs;
    }

    SimulatedInputSample Sample(int64_t nowNs) const {
        SimulatedInputSample sample;
        if (m_command.source == InputSource::None) {
            return sample;
        }
        sample.source = m_command.source;
        sample.leftHand = m_command.leftHand;
        sample.ray = RayAt(nowNs);
        const bool released = m_command.holdMs > 0 && nowNs - m_startNs >= m_command.holdMs * kNsPerMs;
        if (!released) {
            sample.trigger = m_command.trigger;
            sample.grip = m_command.grip;
            sample.stick = m_command.stick;
        }
        return sample;
    }

    // Where the ray of the current command settles, once its glide ends.
    const SimulatedRay &TargetRay() const { return m_command.ray; }

private:
    static constexpr int64_t kNsPerMs = 1000000;

    static float KeepIfNaN(float value, float kept) { return std::isnan(value) ? kept : value; }

    SimulatedRay RayAt(int64_t nowNs) const {
        const SimulatedRay &to = m_command.ray;
        if (m_command.glideMs <= 0) {
            return to;
        }
        const float t = static_cast<float>(static_cast<double>(nowNs - m_startNs) /
                                           static_cast<double>(m_command.glideMs * kNsPerMs));
        if (t >= 1.0f) {
            return to;
        }
        const float s = std::max(0.0f, t);
        return {Vec3Add(m_from.origin, Vec3Scale(Vec3Sub(to.origin, m_from.origin), s)),
                m_from.yawDeg + std::remainder(to.yawDeg - m_from.yawDeg, 360.0f) * s,
                m_from.pitchDeg + (to.pitchDeg - m_from.pitchDeg) * s};
    }

    SimulatedInputCommand m_command;
    SimulatedRay m_from;
    int64_t m_startNs = 0;
};

// Joints of a hand pointing along `ray`, for HandTrackingFilter::Process: the index tip is the ray origin and the thumb
// tip sits clearly on either side of the pinch hysteresis. The palm faces sideways, so it is neither up nor down and
// triggers no palm gesture. Every joint is valid, as XR_EXT_hand_tracking requires while isActive is true.
inline void SynthesizeHandJoints(const SimulatedRay &ray, bool leftHand, bool pinch,
                                 XrHandJointLocationEXT (&joints)[XR_HAND_JOINT_COUNT_EXT]) {
    constexpr float kIndexDistalLength = 0.025f;
    constexpr float kPalmBehindTip = 0.10f;
    constexpr float kPinchedDistance = 0.5f * kPinchStartThresholdMeters;
    constexpr float kOpenDistance = 2.0f * kPinchEndThresholdMeters;
    constexpr float kQuarterTurn = 90.0f * kDegToRad;

    const Mat4 aim = Mat4FromXrPose(SimulatedRayPose(ray));
    const XrVector3f backward = {aim.m[8], aim.m[9], aim.m[10]};
    const XrVector3f down = {-aim.m[4], -aim.m[5], -aim.m[6]};

    XrHandJointLocationEXT joint{};
    joint.locationFlags = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                          XR_SPACE_LOCATION_POSITION_TRACKED_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    joint.pose.orientation = QuatFromMat4(Mat4Multiply(aim, Mat4RotationZ(leftHand ? kQuarterTurn : -kQuarterTurn)));
    joint.pose.position = Vec3Add(ray.origin, Vec3Scale(backward, kPalmBehindTip));
    joint.radius = 0.01f;
    std::fill(std::begin(joints), std::end(joints), joint);

    joints[XR_HAND_JOINT_INDEX_TIP_EXT].pose.position = ray.origin;
    joints[XR_HAND_JOINT_INDEX_DISTAL_EXT].pose.position = Vec3Add(ray.origin, Vec3Scale(backward, kIndexDistalLength));
    joints[XR_HAND_JOINT_THUMB_TIP_EXT].pose.position =
        Vec3Add(ray.origin, Vec3Scale(down, pinch ? kPinchedDistance : kOpenDistance));
}

} // namespace vrplayer
