#ifndef HEAVENBENCH_SRC_RHI_GRASS_TANGENT_FRAME_H_
#define HEAVENBENCH_SRC_RHI_GRASS_TANGENT_FRAME_H_

#include "engine/grass_cpu.h"

#include <math/mat3.h>
#include <math/norm.h>
#include <math/vec3.h>
#include <math/vec4.h>

#include <cmath>

namespace heaven {

// Pure adapter shared by the upload path and the GPU-free expanded-stream
// oracle. No normal map is used: only the frame's normal column affects grass.
[[nodiscard]] inline filament::math::short4 grass_tangent_frame(const GrassVertex& vertex) {
    using filament::math::float3;
    using filament::math::mat3f;
    using filament::math::packSnorm16;

    float3 normal{vertex.nx, vertex.ny, vertex.nz};
    if (dot(normal, normal) < 1.0e-8f) {
        normal = {0.0f, 0.0f, 1.0f};
    } else {
        normal = normalize(normal);
    }
    const float3 reference = std::abs(normal.z) < 0.999f
        ? float3{0.0f, 0.0f, 1.0f}
        : float3{0.0f, 1.0f, 0.0f};
    const float3 tangent = normalize(cross(reference, normal));
    const float3 bitangent = cross(normal, tangent);
    const auto quaternion = mat3f::packTangentFrame(mat3f{tangent, bitangent, normal});
    return packSnorm16(quaternion.xyzw);
}

} // namespace heaven
#endif // HEAVENBENCH_SRC_RHI_GRASS_TANGENT_FRAME_H_
