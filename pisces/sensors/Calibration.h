// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

// Learn the centre of a sphere from a full set of orientations. Keep the
// estimate local to this phone and this HAL session. One pose is insufficient
// to distinguish gravity or the Earth's magnetic field from a fixed bias.
class SphereBias {
    using Vec = std::array<float, 3>;
    Vec samples[96]{}, bias{};
    int used = 0, next = 0;
    bool valid = false;
    float low, high, spacing, tolerance;
    static float distance(const Vec& a, const Vec& b) {
        float sum = 0;
        for (int i = 0; i < 3; i++) sum += (a[i] - b[i]) * (a[i] - b[i]);
        return std::sqrt(sum);
    }
    void fit() {
        Vec mean{};
        for (int n = 0; n < used; n++)
            for (int i = 0; i < 3; i++) mean[i] += samples[n][i] / used;
        // Centring eliminates the constant in |p|^2 = 2 p.b + c.
        double m[3][4]{};
        for (int n = 0; n < used; n++) {
            double d[3], norm = 0;
            for (int i = 0; i < 3; i++) {
                d[i] = samples[n][i] - mean[i];
                norm += d[i] * d[i];
            }
            for (int i = 0; i < 3; i++) {
                for (int j = 0; j < 3; j++) m[i][j] += d[i] * d[j];
                m[i][3] += d[i] * norm * .5;
            }
        }
        for (int i = 0; i < 3; i++) {
            // Reject stationary, planar and poorly conditioned data.
            if (m[i][i] < used * low * low * .06) return;
            double pivot = m[i][i];
            for (int j = i; j < 4; j++) m[i][j] /= pivot;
            for (int k = 0; k < 3; k++)
                if (k != i) {
                    double scale = m[k][i];
                    for (int j = i; j < 4; j++) m[k][j] -= scale * m[i][j];
                }
        }
        Vec centre = mean;
        for (int i = 0; i < 3; i++) centre[i] += m[i][3];
        float radius = 0, error = 0;
        for (int n = 0; n < used; n++) radius += distance(centre, samples[n]) / used;
        if (!(radius >= low && radius <= high)) return;
        if (low < 10 && distance(centre, Vec{}) > 2) return;
        for (int i = 0; i < 3; i++) {
            float min = 0, max = 0;
            for (int n = 0; n < used; n++) {
                float x = samples[n][i] - centre[i];
                min = std::min(min, x);
                max = std::max(max, x);
            }
            if (min > -.48f * radius || max < .48f * radius) return;
        }
        for (int n = 0; n < used; n++) {
            float delta = distance(centre, samples[n]) - radius;
            error += delta * delta;
        }
        if (error > used * tolerance * tolerance) return;
        bias = centre;
        valid = true;
    }

  public:
    SphereBias(float lo, float hi, float sep, float rms)
        : low(lo), high(hi), spacing(sep), tolerance(rms) {}
    bool apply(float* data, bool learn = true) {
        Vec p{data[0], data[1], data[2]};
        if (learn) {
            for (int n = 0; n < used; n++)
                if (distance(p, samples[n]) < spacing) {
                    learn = false;
                    break;
                }
        }
        if (learn) {
            samples[next] = p;
            next = (next + 1) % 96;
            used = std::min(used + 1, 96);
            if (used >= 24 && next % 4 == 0) fit();
        }
        for (int i = 0; i < 3; i++) data[i] -= bias[i];
        return valid;
    }
};
