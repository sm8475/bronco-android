#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace aidl::android::hardware::sensors {

// Estimate hard-iron bias from rotations in the current boot. Require samples
// near both poles of each axis and a consistent radius before accepting a fit.
class Compass {
  public:
    using Point = std::array<float, 3>;

    bool correct(Point& field) {
        if (!mCount || distance(field, mSamples[(mNext + kSize - 1) % kSize]) >= 3.f) {
            mSamples[mNext] = field;
            mNext = (mNext + 1) % kSize;
            if (mCount < kSize) ++mCount;
            if (mCount >= 24 && mNext % 8 == 0) estimate();
        }
        if (!mRadius) return false;
        for (int i = 0; i < 3; ++i) field[i] -= mBias[i];
        return std::abs(distance(field, {}) - mRadius) < 0.2f * mRadius;
    }

  private:
    static float distance(const Point& a, const Point& b) {
        return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
    }

    void estimate() {
        Point center;
        float radius = 0.f;
        for (int i = 0; i < 3; ++i) {
            auto [lo, hi] = std::minmax_element(mSamples.begin(), mSamples.begin() + mCount,
                [i](const Point& a, const Point& b) { return a[i] < b[i]; });
            center[i] = ((*lo)[i] + (*hi)[i]) / 2;
            radius += ((*hi)[i] - (*lo)[i]) / 6;
        }
        // Reject small arcs, planar motion and fields unlike the Earth's (uT).
        if (radius < 20 || radius > 75) return;
        unsigned poles = 0;
        for (size_t j = 0; j < mCount; ++j) {
            const Point& p = mSamples[j];
            if (std::abs(distance(p, center) - radius) > 0.15f * radius) return;
            for (int i = 0; i < 3; ++i) {
                float d = p[i] - center[i];
                if (std::abs(d) > 0.9f * radius)
                    poles |= 1u << (2 * i + (d > 0));
            }
        }
        if (poles == 0x3f) {
            mBias = center;
            mRadius = radius;
        }
    }

    static constexpr size_t kSize = 192;
    std::array<Point, kSize> mSamples{};
    size_t mNext = 0, mCount = 0;
    Point mBias{};
    float mRadius = 0;
};

}  // namespace aidl::android::hardware::sensors
