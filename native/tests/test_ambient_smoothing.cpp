#include "ambient_smoothing.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>

static float SimulateNinetyPercentSeconds(float tauSeconds, float sampleHz) {
    const float dt = 1.0f / sampleHz;
    const float blend = std::min(1.0f, dt / tauSeconds);
    float value = 0.0f;
    for (int step = 1; step <= 1000; ++step) {
        value += (1.0f - value) * blend;
        if (value >= 0.90f) {
            return static_cast<float>(step) * dt;
        }
    }
    return -1.0f;
}

static void TestIntensityFadeConstantPreserved() {
    assert(std::fabs(vrplayer::kAmbientColorSmoothSeconds - 0.6f) < 1e-6f);
    printf("[PASS] TestIntensityFadeConstantPreserved\n");
}

static void TestBlendClampingAndMonotonicity() {
    assert(vrplayer::ComputeAmbientColorBlend(-0.5f) == 0.0f);
    assert(vrplayer::ComputeAmbientColorBlend(0.0f) == 0.0f);
    assert(vrplayer::ComputeAmbientColorBlend(vrplayer::kAmbientColorBlendSeconds) == 1.0f);
    assert(vrplayer::ComputeAmbientColorBlend(5.0f) == 1.0f);

    float prev = 0.0f;
    const float blend = vrplayer::ComputeAmbientColorBlend(1.0f / 30.0f);
    for (int i = 0; i < 60; ++i) {
        const float next = prev + (1.0f - prev) * blend;
        assert(next >= prev && next <= 1.0f);
        prev = next;
    }
    assert(prev > 0.999f);
    printf("[PASS] TestBlendClampingAndMonotonicity\n");
}

static void TestStepResponseMeetsNinetyPercentBudget() {
    // Regression check: the old 0.6 s time constant needed > 1.1 s to reach 90% at 30 Hz.
    const float oldTime90 = SimulateNinetyPercentSeconds(vrplayer::kAmbientColorSmoothSeconds, 30.0f);
    assert(oldTime90 > 1.1f);

    for (float sampleHz : {24.0f, 30.0f, 40.0f}) {
        const float dt = 1.0f / sampleHz;
        const float blend = vrplayer::ComputeAmbientColorBlend(dt);
        float value = 0.0f;
        float time90 = -1.0f;
        for (int step = 1; step <= 1000; ++step) {
            value += (1.0f - value) * blend;
            if (value >= 0.90f) {
                time90 = static_cast<float>(step) * dt;
                break;
            }
        }
        assert(time90 > 0.0f && time90 <= 0.600f);
        printf("[PASS] TestStepResponseMeetsNinetyPercentBudget %.0f Hz -> %.3f s (old %.3f s)\n", sampleHz, time90,
               oldTime90);
    }
}

int main() {
    printf("--- Executing unit tests for ambient_smoothing.h ---\n");
    TestIntensityFadeConstantPreserved();
    TestBlendClampingAndMonotonicity();
    TestStepResponseMeetsNinetyPercentBudget();
    printf("--- All ambient_smoothing.h unit tests passed successfully! ---\n");
    return 0;
}
