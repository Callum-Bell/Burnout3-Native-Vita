// pad_gyro.h -- gyro steering (pad1). Pure (no SDL): src/b3replay/nativepad.cpp feeds it the pads' SDL sensor events
// (input_keys_sdl.h feed_gyro_event), tests/test_pad_motion.cpp synthetic ones.
//   Roll (tilt, like a steering wheel): the pad's sideways tilt against gravity
//   Yaw (turn, like aiming): the rate about gravity (w. a / |a|; the gyro's y without an accelerometer), integrated.
//   Counter-clockwise (the pad's left side down, or turned left) steers left: the stick's X negative.
#ifndef B3NATIVE_PAD_GYRO_H
#define B3NATIVE_PAD_GYRO_H

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace b3native::pad {

enum class GyroMode : std::uint8_t { Off = 0, Mix = 1, Replace = 2 };   // with the stick's steering / instead of it
enum class GyroAxis : std::uint8_t { Roll = 0, Yaw = 1 };

constexpr float kRollFullLock = 40.0f;   // degrees of tilt for full steering at 100 %
constexpr float kYawFullLock = 30.0f;    // degrees of turn
constexpr float kRollTau = 0.25f;        // seconds: the accelerometer's pull on the roll angle
constexpr int kSensitivityMin = 25, kSensitivityMax = 300, kSensitivityStep = 25, kSensitivityDefault = 100;
constexpr int kDeadZoneMax = 10, kDeadZoneDefault = 2;   // degrees
constexpr float kPi = 3.14159265358979f;

inline float wrap_pi(float a) {
    while (a > kPi) a -= 2 * kPi;
    while (a < -kPi) a += 2 * kPi;
    return a;
}

// The steering from an angle (radians, counter-clockwise positive): -1..1, right positive
inline float gyro_steer_of(float angle, GyroAxis axis, int sensitivity, int dead_zone) {
    const float deg = -angle * 180.0f / kPi;
    const float dz = float(std::clamp(dead_zone, 0, kDeadZoneMax));
    const float sens = float(std::clamp(sensitivity, kSensitivityMin, kSensitivityMax)) / 100.0f;
    const float full = std::max((axis == GyroAxis::Roll ? kRollFullLock : kYawFullLock) / sens, dz + 1.0f);
    const float m = std::clamp((std::fabs(deg) - dz) / (full - dz), 0.0f, 1.0f);
    return deg < 0 ? -m : m;
}

class GyroSteer {
public:
    // A gyroscope sample (rad/s, SDL's axes) at t_ns (the sensor's timestamp, nanoseconds)
    void gyro(const float w[3], std::uint64_t t_ns) {
        float dt = 0;
        if (have_gyro_ && t_ns > last_gyro_ns_) dt = std::min(float(double(t_ns - last_gyro_ns_) * 1e-9), 0.05f);
        have_gyro_ = true;
        last_gyro_ns_ = t_ns;
        if (have_accel_) {
            const float h = std::hypot(a_[1], a_[2]);
            const float n = std::sqrt(a_[0] * a_[0] + a_[1] * a_[1] + a_[2] * a_[2]);
            const float roll_rate = h > 1e-3f ? (w[2] * a_[1] - w[1] * a_[2]) / h : w[2];
            const float tilt = std::atan2(a_[0], h);
            if (!roll_init_) { roll_ = tilt; roll_init_ = true; }
            const float alpha = kRollTau / (kRollTau + dt);   // roll = alpha (roll + rate dt) + (1 - alpha) tilt
            roll_ = wrap_pi(tilt + alpha * wrap_pi(roll_ + roll_rate * dt - tilt));
            yaw_ += (n > 1e-3f ? (w[0] * a_[0] + w[1] * a_[1] + w[2] * a_[2]) / n : w[1]) * dt;
        } else {
            roll_ = wrap_pi(roll_ + w[2] * dt);
            roll_init_ = true;
            yaw_ += w[1] * dt;
        }
    }
    // An accelerometer sample (m/s^2, SDL's axes)
    void accel(const float a[3]) {
        if (!(a[0] * a[0] + a[1] * a[1] + a[2] * a[2] > 1.0f)) return;   // free fall / no reading: keep the last
        a_[0] = a[0];
        a_[1] = a[1];
        a_[2] = a[2];
        // no gyroscope (yet): the tilt is the accelerometer's alone; with one, its samples run the filter (gyro())
        if (!have_gyro_ || !roll_init_) { roll_ = std::atan2(a_[0], std::hypot(a_[1], a_[2])); roll_init_ = true; }
        have_accel_ = true;
    }
    // The pad's present pose is straight
    void recentre() {
        roll_centre_ = roll_;
        yaw_ = 0;
    }
    void zero_yaw() { yaw_ = 0; }
    void reset() { *this = GyroSteer{}; }
    // The angle from straight (radians, counter-clockwise positive)
    float angle(GyroAxis axis) const { return axis == GyroAxis::Roll ? wrap_pi(roll_ - roll_centre_) : yaw_; }
    float steer(GyroAxis axis, int sensitivity, int dead_zone) const { return gyro_steer_of(angle(axis), axis, sensitivity, dead_zone); }
    bool has_data() const { return have_gyro_ || have_accel_; }

private:
    bool have_gyro_ = false, have_accel_ = false, roll_init_ = false;
    std::uint64_t last_gyro_ns_ = 0;
    float a_[3] = {0, 9.80665f, 0};
    float roll_ = 0, roll_centre_ = 0, yaw_ = 0;
};

}  // namespace b3native::pad

#endif
