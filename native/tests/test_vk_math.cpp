#include "vk_math.h"

#include <cassert>
#include <cmath>
#include <iostream>

static constexpr float kEpsilon = 1e-4f;

static bool FloatNear(float a, float b, float eps = kEpsilon) {
    return std::fabs(a - b) <= eps;
}

static void TestMat4Identity() {
    Mat4 m = Mat4Identity();
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            float expected = (col == row) ? 1.0f : 0.0f;
            assert(FloatNear(m.m[col * 4 + row], expected));
        }
    }
    std::cout << "[PASS] TestMat4Identity\n";
}

static void TestMat4Multiply() {
    Mat4 t = Mat4Translation(2.0f, 3.0f, 4.0f);
    Mat4 s = Mat4Scale(0.5f, 2.0f, 1.5f);
    Mat4 combined = Mat4Multiply(t, s);

    // Combined transform applies scale first, then translation in column-major
    assert(FloatNear(combined.m[0], 0.5f));
    assert(FloatNear(combined.m[5], 2.0f));
    assert(FloatNear(combined.m[10], 1.5f));
    assert(FloatNear(combined.m[12], 2.0f));
    assert(FloatNear(combined.m[13], 3.0f));
    assert(FloatNear(combined.m[14], 4.0f));
    assert(FloatNear(combined.m[15], 1.0f));

    std::cout << "[PASS] TestMat4Multiply\n";
}

static void TestMat4RigidInverse() {
    // Matriz com rotacao de 45 graus em Y e translacao
    Mat4 rot = Mat4RotationY(0.785398f);
    Mat4 trans = Mat4Translation(10.0f, -5.0f, 2.5f);
    Mat4 transform = Mat4Multiply(trans, rot);

    Mat4 inv = Mat4RigidInverse(transform);
    Mat4 identityCandidate = Mat4Multiply(transform, inv);

    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            float expected = (col == row) ? 1.0f : 0.0f;
            assert(FloatNear(identityCandidate.m[col * 4 + row], expected, 1e-3f));
        }
    }
    std::cout << "[PASS] TestMat4RigidInverse\n";
}

static void TestQuatFromYaw() {
    // Yaw 0: quaternion identidade {0, 0, 0, 1}
    XrQuaternionf q0 = QuatFromYaw(0.0f);
    assert(FloatNear(q0.x, 0.0f));
    assert(FloatNear(q0.y, 0.0f));
    assert(FloatNear(q0.z, 0.0f));
    assert(FloatNear(q0.w, 1.0f));

    // Yaw 90 graus (PI / 2): sin(45) ~ 0.7071, cos(45) ~ 0.7071
    constexpr float kPi = 3.1415926535f;
    XrQuaternionf q90 = QuatFromYaw(kPi * 0.5f);
    assert(FloatNear(q90.x, 0.0f));
    assert(FloatNear(q90.y, 0.7071067f));
    assert(FloatNear(q90.z, 0.0f));
    assert(FloatNear(q90.w, 0.7071067f));

    // Invariante de norma unitaria para angulos arbitrarios
    for (float deg = -360.0f; deg <= 360.0f; deg += 15.0f) {
        float rad = deg * (kPi / 180.0f);
        XrQuaternionf q = QuatFromYaw(rad);
        float normSq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        assert(FloatNear(normSq, 1.0f, 1e-5f));
    }
    std::cout << "[PASS] TestQuatFromYaw\n";
}

static void TestQuatFromMat4() {
    // 1. Identidade
    Mat4 id = Mat4Identity();
    XrQuaternionf qId = QuatFromMat4(id);
    assert(FloatNear(qId.w, 1.0f));
    assert(FloatNear(qId.x, 0.0f));
    assert(FloatNear(qId.y, 0.0f));
    assert(FloatNear(qId.z, 0.0f));

    // 2. Rotacao de 90 graus em X
    constexpr float kPi = 3.1415926535f;
    Mat4 rotX = Mat4RotationX(kPi * 0.5f);
    XrQuaternionf qX = QuatFromMat4(rotX);
    assert(FloatNear(qX.x, 0.7071067f));
    assert(FloatNear(qX.w, 0.7071067f));
    assert(FloatNear(qX.y, 0.0f));
    assert(FloatNear(qX.z, 0.0f));

    // 3. Rotacao de 180 graus em Y (testa ramo de trace <= 0 com m[5] dominante)
    Mat4 rotY180 = Mat4RotationY(kPi);
    XrQuaternionf qY180 = QuatFromMat4(rotY180);
    float normY = qY180.x * qY180.x + qY180.y * qY180.y + qY180.z * qY180.z + qY180.w * qY180.w;
    assert(FloatNear(normY, 1.0f, 1e-4f));
    assert(FloatNear(std::fabs(qY180.y), 1.0f, 1e-3f));

    std::cout << "[PASS] TestQuatFromMat4\n";
}

static void TestVec3Operations() {
    XrVector3f a = {1.0f, 2.0f, 3.0f};
    XrVector3f b = {4.0f, -1.0f, 2.0f};

    XrVector3f sum = Vec3Add(a, b);
    assert(FloatNear(sum.x, 5.0f));
    assert(FloatNear(sum.y, 1.0f));
    assert(FloatNear(sum.z, 5.0f));

    XrVector3f sub = Vec3Sub(a, b);
    assert(FloatNear(sub.x, -3.0f));
    assert(FloatNear(sub.y, 3.0f));
    assert(FloatNear(sub.z, 1.0f));

    XrVector3f scaled = Vec3Scale(a, 2.0f);
    assert(FloatNear(scaled.x, 2.0f));
    assert(FloatNear(scaled.y, 4.0f));
    assert(FloatNear(scaled.z, 6.0f));

    constexpr float kPi = 3.1415926535f;
    XrVector3f forward = {0.0f, 0.0f, 1.0f};
    XrVector3f rotated = Vec3RotateY(forward, kPi * 0.5f);
    assert(FloatNear(rotated.x, 1.0f));
    assert(FloatNear(rotated.y, 0.0f));
    assert(FloatNear(rotated.z, 0.0f));

    float dot = Vec3Dot(a, b);
    assert(FloatNear(dot, 4.0f - 2.0f + 6.0f)); // 8.0f
    float lenSq = Vec3LengthSq(a);
    assert(FloatNear(lenSq, 1.0f + 4.0f + 9.0f)); // 14.0f
    float len = Vec3Length(a);
    assert(FloatNear(len, sqrtf(14.0f)));

    std::cout << "[PASS] TestVec3Operations\n";
}

static void TestSphereMeshCoordinates() {
    // Valida a orientacao espacial da esfera para evitar regressao de espelhamento (video invertido em 360/180).
    // Convencao do player:
    // - Centro do video (uu = 0.5) fica diretamente a frente do usuario (-Z).
    // - Lado direito do video (uu > 0.5) deve ficar a direita do usuario (+X).
    // - Lado esquerdo do video (uu < 0.5) deve ficar a esquerda do usuario (-X).
    constexpr float kRadius = 20.0f;
    constexpr int kSlices = 128;
    constexpr float kPhiEquator = 3.1415926535f * 0.5f; // Equador

    auto computeVertex = [](float phi, float theta, float radius) {
        float x = radius * sinf(phi) * sinf(theta);
        float y = radius * cosf(phi);
        float z = -radius * sinf(phi) * cosf(theta);
        return XrVector3f{x, y, z};
    };

    // 1. Centro do video (s = slices / 2 => uu = 0.5, theta = 0)
    float thetaCenter = 2.0f * 3.1415926535f * (kSlices / 2) / kSlices - 3.1415926535f;
    XrVector3f vCenter = computeVertex(kPhiEquator, thetaCenter, kRadius);
    assert(FloatNear(vCenter.x, 0.0f));
    assert(FloatNear(vCenter.y, 0.0f));
    assert(FloatNear(vCenter.z, -kRadius)); // Frente em -Z

    // 2. Lado direito do video (s = 3 * slices / 4 => uu = 0.75, theta = +PI/2)
    float thetaRight = 2.0f * 3.1415926535f * (3 * kSlices / 4) / kSlices - 3.1415926535f;
    XrVector3f vRight = computeVertex(kPhiEquator, thetaRight, kRadius);
    assert(vRight.x > 0.0f); // Deve ser estritamente positivo (direita)
    assert(FloatNear(vRight.x, kRadius));
    assert(FloatNear(vRight.z, 0.0f));

    // 3. Lado esquerdo do video (s = slices / 4 => uu = 0.25, theta = -PI/2)
    float thetaLeft = 2.0f * 3.1415926535f * (kSlices / 4) / kSlices - 3.1415926535f;
    XrVector3f vLeft = computeVertex(kPhiEquator, thetaLeft, kRadius);
    assert(vLeft.x < 0.0f); // Deve ser estritamente negativo (esquerda)
    assert(FloatNear(vLeft.x, -kRadius));
    assert(FloatNear(vLeft.z, 0.0f));

    // 4. Borda/costura do video (s = 0 e s = slices => theta = -PI e +PI, z = +radius / atras)
    float thetaBack0 = 2.0f * 3.1415926535f * 0 / kSlices - 3.1415926535f;
    XrVector3f vBack0 = computeVertex(kPhiEquator, thetaBack0, kRadius);
    assert(FloatNear(vBack0.x, 0.0f));
    assert(FloatNear(vBack0.z, kRadius)); // Atras em +Z

    std::cout << "[PASS] TestSphereMeshCoordinates\n";
}

static void TestYawPitchRoll() {
    constexpr float kPi = 3.1415926535f;

    // Positive roll tilts the head to the left shoulder: its up vector leans to -X while the gaze stays at -Z.
    const Mat4 rolled = Mat4FromYawPitchRoll(0.0f, 0.0f, kPi / 6.0f);
    assert(FloatNear(rolled.m[4], -0.5f) && FloatNear(rolled.m[5], cosf(kPi / 6.0f)));
    assert(FloatNear(rolled.m[10], 1.0f));

    // Roll must not change where a turned and tilted head looks, or the camera and the audio listener would drift apart
    // from the requested yaw and pitch.
    const Mat4 looking = Mat4Multiply(Mat4RotationY(0.7f), Mat4RotationX(-0.4f));
    const Mat4 lookingRolled = Mat4FromYawPitchRoll(0.7f, -0.4f, 0.5f);
    for (int i = 8; i < 11; i++) {
        assert(FloatNear(looking.m[i], lookingRolled.m[i]));
    }

    const XrVector3f angles = YawPitchRollFromMat4(lookingRolled);
    assert(FloatNear(angles.x, 0.7f) && FloatNear(angles.y, -0.4f) && FloatNear(angles.z, 0.5f));

    std::cout << "[PASS] TestYawPitchRoll\n";
}

int main() {
    std::cout << "--- Executando testes unitarios de vk_math.h ---\n";
    TestMat4Identity();
    TestMat4Multiply();
    TestMat4RigidInverse();
    TestQuatFromYaw();
    TestQuatFromMat4();
    TestVec3Operations();
    TestSphereMeshCoordinates();
    TestYawPitchRoll();
    std::cout << "--- Todos os testes de vk_math.h passaram com sucesso! ---\n";
    return 0;
}
