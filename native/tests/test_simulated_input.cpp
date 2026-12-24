#include "simulated_input.h"

#include <cassert>
#include <cmath>
#include <iostream>
#include <limits>

using namespace vrplayer;

static constexpr float kKeep = std::numeric_limits<float>::quiet_NaN();
static constexpr int64_t kMs = 1000000;
static constexpr XrVector3f kHead = {0.1f, 1.2f, -0.3f};

static bool Near(float a, float b, float epsilon = 1e-4f) {
    return fabsf(a - b) < epsilon;
}

static bool Near(const XrVector3f &a, const XrVector3f &b, float epsilon = 1e-4f) {
    return Near(a.x, b.x, epsilon) && Near(a.y, b.y, epsilon) && Near(a.z, b.z, epsilon);
}

// Written out from the documented convention (positive yaw left, positive pitch up), not from the code under test.
static XrVector3f ExpectedDirection(float yawDeg, float pitchDeg) {
    const float yaw = yawDeg * kDegToRad;
    const float pitch = pitchDeg * kDegToRad;
    return {-sinf(yaw) * cosf(pitch), sinf(pitch), -cosf(yaw) * cosf(pitch)};
}

static SimulatedInputCommand Command(InputSource source, const SimulatedRay &ray) {
    SimulatedInputCommand command;
    command.source = source;
    command.ray = ray;
    return command;
}

static void TestControllerPoseAimsAlongRequestedAngles() {
    for (float yaw : {0.0f, 35.0f, -70.0f, 150.0f}) {
        for (float pitch : {0.0f, 25.0f, -40.0f}) {
            const XrPosef pose = SimulatedRayPose({{1.0f, 2.0f, 3.0f}, yaw, pitch});
            const Mat4 rot = Mat4FromXrPose(pose);
            assert(Near({-rot.m[8], -rot.m[9], -rot.m[10]}, ExpectedDirection(yaw, pitch)));
            assert(Near(pose.position, {1.0f, 2.0f, 3.0f}));
        }
    }
    std::cout << "[PASS] TestControllerPoseAimsAlongRequestedAngles\n";
}

static void TestSynthesizedJointsPinchAndReleaseThroughTheRealFilter() {
    for (bool leftHand : {false, true}) {
        for (float yaw : {0.0f, 35.0f, -70.0f, 150.0f}) {
            for (float pitch : {0.0f, 25.0f, -60.0f}) {
                const SimulatedRay ray{{0.2f, 1.1f, -0.4f}, yaw, pitch};
                XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT]{};
                HandTrackingFilter filter;
                for (bool pinch : {false, true, true, false}) {
                    SynthesizeHandJoints(ray, leftHand, pinch, joints);
                    HandGestureOutput out{};
                    assert(filter.Process(joints, XR_HAND_JOINT_COUNT_EXT, out));
                    assert(out.hasRay);
                    assert(out.isPinching == pinch);
                    assert(Near(out.rayOrigin, ray.origin));
                    assert(Near(out.rayDirection, ExpectedDirection(yaw, pitch)));
                    // A palm gesture would show or hide the controls behind the tester's back.
                    assert(!out.isPalmUp && !out.isPalmDown);
                }
            }
        }
    }
    std::cout << "[PASS] TestSynthesizedJointsPinchAndReleaseThroughTheRealFilter\n";
}

static void TestDragGlidesWhileGripIsHeldThenReleases() {
    InputSimulator simulator;
    simulator.Apply(Command(InputSource::Controller, {{0.0f, 1.0f, 0.0f}, 10.0f, 0.0f}), 0, kHead);

    SimulatedInputCommand drag = Command(InputSource::Controller, {{0.4f, 1.0f, 0.0f}, -30.0f, 20.0f});
    drag.grip = 1.0f;
    drag.stick = {0.0f, 0.5f};
    drag.glideMs = 1000;
    drag.holdMs = 1200;
    const int64_t start = 5000 * kMs;
    simulator.Apply(drag, start, kHead);

    // The log announces where the ray settles, not where the glide starts.
    assert(Near(simulator.TargetRay().yawDeg, -30.0f) && Near(simulator.TargetRay().origin.x, 0.4f));

    // The grab starts where the ray already was, so it takes hold of the screen aimed at before the drag.
    SimulatedInputSample sample = simulator.Sample(start);
    assert(sample.grip == 1.0f && Near(sample.ray.yawDeg, 10.0f) && Near(sample.ray.origin.x, 0.0f));

    sample = simulator.Sample(start + 500 * kMs);
    assert(sample.grip == 1.0f && Near(sample.stick.y, 0.5f));
    assert(Near(sample.ray.yawDeg, -10.0f) && Near(sample.ray.pitchDeg, 10.0f) && Near(sample.ray.origin.x, 0.2f));

    sample = simulator.Sample(start + 1100 * kMs);
    assert(sample.grip == 1.0f && Near(sample.ray.yawDeg, -30.0f));

    // Released, but still aiming: the source only goes away with an explicit "off".
    sample = simulator.Sample(start + 1200 * kMs);
    assert(sample.source == InputSource::Controller);
    assert(sample.grip == 0.0f && sample.stick.y == 0.0f && Near(sample.ray.yawDeg, -30.0f));
    std::cout << "[PASS] TestDragGlidesWhileGripIsHeldThenReleases\n";
}

static void TestClickLastsAtLeastOneFrameAndHoldZeroNeverReleases() {
    InputSimulator simulator;
    SimulatedInputCommand click = Command(InputSource::Controller, {});
    click.trigger = true;
    click.holdMs = 1;
    simulator.Apply(click, 100 * kMs, kHead);
    assert(simulator.Sample(100 * kMs).trigger);
    assert(!simulator.Sample(111 * kMs).trigger);

    click.holdMs = 0;
    simulator.Apply(click, 200 * kMs, kHead);
    assert(simulator.Sample(3600000 * kMs).trigger);
    std::cout << "[PASS] TestClickLastsAtLeastOneFrameAndHoldZeroNeverReleases\n";
}

static void TestOmittedFieldsKeepTheRay() {
    InputSimulator simulator;
    // First command without an origin: the ray starts at the head.
    simulator.Apply(Command(InputSource::Controller, {{kKeep, kKeep, kKeep}, 15.0f, kKeep}), 0, kHead);
    assert(Near(simulator.Sample(0).ray.origin, kHead));
    assert(Near(simulator.Sample(0).ray.yawDeg, 15.0f) && simulator.Sample(0).ray.pitchDeg == 0.0f);

    // Switching to a hand keeps aiming at the same point, wherever the head is by now.
    simulator.Apply(Command(InputSource::Hand, {{kKeep, kKeep, kKeep}, kKeep, -5.0f}), 10 * kMs, {9.0f, 9.0f, 9.0f});
    const SimulatedInputSample sample = simulator.Sample(10 * kMs);
    assert(sample.source == InputSource::Hand);
    assert(Near(sample.ray.origin, kHead) && Near(sample.ray.yawDeg, 15.0f) && Near(sample.ray.pitchDeg, -5.0f));
    assert(Near(simulator.TargetRay().origin, kHead) && Near(simulator.TargetRay().yawDeg, 15.0f));
    std::cout << "[PASS] TestOmittedFieldsKeepTheRay\n";
}

static void TestRetargetDuringGlideDoesNotJump() {
    InputSimulator simulator;
    simulator.Apply(Command(InputSource::Controller, {{0.0f, 1.0f, 0.0f}, 0.0f, 0.0f}), 0, kHead);
    SimulatedInputCommand glide = Command(InputSource::Controller, {{0.0f, 1.0f, 0.0f}, 40.0f, 0.0f});
    glide.glideMs = 1000;
    simulator.Apply(glide, 0, kHead);
    glide.ray.yawDeg = 0.0f;
    simulator.Apply(glide, 250 * kMs, kHead);
    assert(Near(simulator.Sample(250 * kMs).ray.yawDeg, 10.0f));
    assert(Near(simulator.Sample(750 * kMs).ray.yawDeg, 5.0f));

    // A command without angles in the middle of a glide stops the ray where it is.
    simulator.Apply(Command(InputSource::Controller, {{kKeep, kKeep, kKeep}, kKeep, kKeep}), 750 * kMs, kHead);
    assert(Near(simulator.Sample(750 * kMs).ray.yawDeg, 5.0f) && Near(simulator.Sample(2000 * kMs).ray.yawDeg, 5.0f));
    std::cout << "[PASS] TestRetargetDuringGlideDoesNotJump\n";
}

// The logged centres come from atan2 within +-180 degrees, so two targets behind the origin can sit on either side of
// that seam although they are close together.
static void TestGlideAcrossTheYawSeamTakesTheShorterWay() {
    for (float direction : {1.0f, -1.0f}) {
        InputSimulator simulator;
        simulator.Apply(Command(InputSource::Controller, {{0.0f, 1.0f, 0.0f}, -170.0f * direction, 0.0f}), 0, kHead);
        SimulatedInputCommand glide = Command(InputSource::Controller, {{0.0f, 1.0f, 0.0f}, 150.0f * direction, 0.0f});
        glide.glideMs = 1000;
        simulator.Apply(glide, 0, kHead);

        auto directionAt = [&](int64_t ms) {
            const Mat4 rot = Mat4FromXrPose(SimulatedRayPose(simulator.Sample(ms * kMs).ray));
            return XrVector3f{-rot.m[8], -rot.m[9], -rot.m[10]};
        };
        assert(Near(directionAt(0), ExpectedDirection(-170.0f * direction, 0.0f)));
        assert(Near(directionAt(500), ExpectedDirection(170.0f * direction, 0.0f)));
        assert(Near(directionAt(999), ExpectedDirection(150.0f * direction, 0.0f), 1e-2f));
        assert(Near(directionAt(1000), ExpectedDirection(150.0f * direction, 0.0f)));
    }
    std::cout << "[PASS] TestGlideAcrossTheYawSeamTakesTheShorterWay\n";
}

static void TestOffReleasesEverythingAndForgetsTheRay() {
    InputSimulator simulator;
    SimulatedInputCommand held = Command(InputSource::Controller, {{1.0f, 1.0f, 1.0f}, 45.0f, 0.0f});
    held.trigger = true;
    held.grip = 1.0f;
    simulator.Apply(held, 0, kHead);
    simulator.Apply(SimulatedInputCommand{}, 10 * kMs, kHead);
    const SimulatedInputSample sample = simulator.Sample(10 * kMs);
    assert(sample.source == InputSource::None && !sample.trigger && sample.grip == 0.0f);

    simulator.Apply(Command(InputSource::Controller, {{kKeep, kKeep, kKeep}, kKeep, kKeep}), 20 * kMs, kHead);
    assert(Near(simulator.Sample(20 * kMs).ray.origin, kHead) && simulator.Sample(20 * kMs).ray.yawDeg == 0.0f);
    std::cout << "[PASS] TestOffReleasesEverythingAndForgetsTheRay\n";
}

static void TestLoggedAimAnglesHitTheTarget() {
    for (const XrVector3f &target :
         {XrVector3f{0.5f, 0.4f, -2.0f}, XrVector3f{-1.5f, 2.6f, -1.0f}, XrVector3f{0.3f, 1.2f, 2.0f}}) {
        const SimulatedRay ray = AimSimulatedRay(kHead, target);
        const Mat4 rot = Mat4FromXrPose(SimulatedRayPose(ray));
        const float distance = Vec3Length(Vec3Sub(target, kHead));
        const XrVector3f direction = {-rot.m[8], -rot.m[9], -rot.m[10]};
        assert(Near(Vec3Add(ray.origin, Vec3Scale(direction, distance)), target, 1e-3f));
    }
    std::cout << "[PASS] TestLoggedAimAnglesHitTheTarget\n";
}

int main() {
    TestControllerPoseAimsAlongRequestedAngles();
    TestSynthesizedJointsPinchAndReleaseThroughTheRealFilter();
    TestDragGlidesWhileGripIsHeldThenReleases();
    TestClickLastsAtLeastOneFrameAndHoldZeroNeverReleases();
    TestOmittedFieldsKeepTheRay();
    TestRetargetDuringGlideDoesNotJump();
    TestGlideAcrossTheYawSeamTakesTheShorterWay();
    TestOffReleasesEverythingAndForgetsTheRay();
    TestLoggedAimAnglesHitTheTarget();
    return 0;
}
