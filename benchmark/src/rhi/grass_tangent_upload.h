/*
 * HeavenBench — Filament tangent-frame upload for procedural grass
 *
 * GrassVertex keeps an ordinary object-space normal so the CPU generator stays
 * renderer-independent. Filament consumes normals through a quaternion-packed
 * TANGENTS attribute, so this adapter builds one orthonormal frame per vertex
 * and uploads the packed SNORM16 quaternion into vertex-buffer slot 1.
 */
#ifndef HEAVENBENCH_SRC_RHI_GRASS_TANGENT_UPLOAD_H_
#define HEAVENBENCH_SRC_RHI_GRASS_TANGENT_UPLOAD_H_

#include "rhi/grass_tangent_frame.h"

#include <filament/Engine.h>
#include <filament/VertexBuffer.h>

#include <math/vec4.h>

#include <memory>
#include <span>

namespace heaven {

inline void upload_grass_tangent_frames(
        filament::Engine& engine,
        filament::VertexBuffer& vertex_buffer,
        std::span<const GrassVertex> vertices) {
    using filament::math::short4;

    auto frames = std::make_unique<short4[]>(vertices.size());
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        frames[i] = grass_tangent_frame(vertices[i]);
    }

    vertex_buffer.setBufferAt(
        engine, 1,
        filament::VertexBuffer::BufferDescriptor(
            frames.release(), vertices.size() * sizeof(short4),
            [](void* buffer, size_t, void*) {
                delete[] static_cast<short4*>(buffer);
            }));
}

} // namespace heaven

#endif // HEAVENBENCH_SRC_RHI_GRASS_TANGENT_UPLOAD_H_
