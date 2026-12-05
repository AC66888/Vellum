#pragma once

#include <cmath>

namespace lg {

struct SpringValue {
    float value = 0.0f;
    float target = 0.0f;
    float velocity = 0.0f;

    // 临界阻尼附近参数，兼顾丝滑与干脆手感（60/120/144/240Hz 帧率无关）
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

    void Snap(float v) {
        value = v;
        target = v;
        velocity = 0.0f;
    }
};

} // namespace lg
