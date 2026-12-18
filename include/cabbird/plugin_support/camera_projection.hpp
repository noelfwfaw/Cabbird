#pragma once

#include <cmath>

namespace cabbird::plugins::camera_projection {
// Unity's documented Matrix4x4 value uses column-major storage
struct Matrix4 { float values[16]{}; };
static_assert(sizeof(Matrix4) == 64);
template<class Vector>
inline Vector ProjectPoint(Vector point, const Matrix4& view, const Matrix4& projection, float width, float height) {
    const auto& a = view.values;
    const auto& b = projection.values;
    const float x = a[0]*point.x + a[4]*point.y + a[8]*point.z + a[12];
    const float y = a[1]*point.x + a[5]*point.y + a[9]*point.z + a[13];
    const float z = a[2]*point.x + a[6]*point.y + a[10]*point.z + a[14];
    const float w = a[3]*point.x + a[7]*point.y + a[11]*point.z + a[15];
    const float cx = b[0]*x + b[4]*y + b[8]*z + b[12]*w;
    const float cy = b[1]*x + b[5]*y + b[9]*z + b[13]*w;
    const float cw = b[3]*x + b[7]*y + b[11]*z + b[15]*w;
    if (!std::isfinite(cw) || std::abs(cw) < 0.000001f) return {0, 0, -1};
    return {(cx/cw + 1)*width*0.5f, (cy/cw + 1)*height*0.5f, -z};
}

} // namespace cabbird::plugins::camera_projection
