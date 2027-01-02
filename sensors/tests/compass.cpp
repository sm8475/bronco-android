// SPDX-License-Identifier: Apache-2.0
#include "../Compass.h"

#include <cassert>

using aidl::android::hardware::sensors::Compass;

int main() {
    Compass planar;
    for (int i = 0; i < 500; ++i) {
        Compass::Point field{50 * std::cos(float(i)), 50 * std::sin(float(i)), 0};
        assert(!planar.correct(field));
    }

    // A sphere with a known hard-iron offset, sampled in a Fibonacci spiral.
    Compass compass;
    for (int i = 0; i < 192; ++i) {
        float z = (2 * i + 1) / 192.f - 1.f;
        float angle = i * 2.399963f;
        float radius = 50 * std::sqrt(1 - z * z);
        Compass::Point field{100 + radius * std::cos(angle), -80 + radius * std::sin(angle),
                             60 + 50 * z};
        compass.correct(field);
    }
    Compass::Point north{100, -80, 110};
    assert(compass.correct(north));
    assert(std::abs(north[0]) < 2 && std::abs(north[1]) < 2 && std::abs(north[2] - 50) < 2);
    Compass::Point interference{1000, 0, 50};
    assert(!compass.correct(interference));
}
