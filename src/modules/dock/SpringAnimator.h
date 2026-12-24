#pragma once

#include <algorithm>
#include <cmath>

namespace lg {

struct SpringValue {
    float value = 0.0f;
    float target = 0.0f;
    float velocity = 0.0f;

    // 半隐式欧拉：帧率无关但大 dt 下会过冲，保留给既有调用点
    bool Step(float dt, float stiffness = 360.0f, float damping = 32.0f) {
        float disp = value - target;
        float accel = -stiffness * disp - damping * velocity;
        velocity += accel * dt;
        value += velocity * dt;

        if (std::fabs(value - target) < 0.001f && std::fabs(velocity) < 0.005f) {
            value = target;
            velocity = 0.0f;
            return false;
        }
        return true;
    }

    // 闭式欠阻尼解：任意 dt 都稳定，改目标时保留速度，可在动画中途无缝重定向。
    // omega = 固有角频率(rad/s)，zeta = 阻尼比（<1 才振荡）。
    bool StepDamped(float dt, float omega, float zeta, float epsilon = 0.001f) {
        if (dt <= 0.0f) {
            return value != target;
        }
        const float z = std::clamp(zeta, 0.0f, 0.99f);
        const float decay = z * omega;
        const float frequency = omega * std::sqrt(std::max(0.0f, 1.0f - z * z));
        const float displacement = value - target;
        const float attenuation = std::exp(-decay * dt);
        const float v = velocity;

        if (frequency > 1e-4f) {
            const float cosine = std::cos(frequency * dt);
            const float sine = std::sin(frequency * dt);
            value = target + attenuation *
                (displacement * cosine + (v + decay * displacement) * sine / frequency);
            velocity = attenuation *
                (v * cosine - (decay * v + omega * omega * displacement) * sine / frequency);
        } else {
            value = target + attenuation * displacement;
            velocity = 0.0f;
        }

        if (std::fabs(value - target) <= epsilon && std::fabs(velocity) <= epsilon * omega) {
            value = target;
            velocity = 0.0f;
            return false;
        }
        return true;
    }

    void Snap(float v) {
        value = v;
        target = v;
        velocity = 0.0f;
    }
};

// 悬停放大的弹簧参数（对齐 Lume：放大有弹性、位移更稳）
inline constexpr float kMagnifyOmega = 24.0f;
inline constexpr float kMagnifyZeta = 0.68f;
inline constexpr float kSlideOmega = 26.0f;
inline constexpr float kSlideZeta = 0.78f;

} // namespace lg