#pragma once
// PC VR cabin shake (docs/VR.md): the player's car moves a little on the picture, the world and the head stay still. The math is pure
// (the move of a batch's vertices); core2_renderer.cpp finds the player's car in the draw stream (research 2026-11-26: the cars are
// one block of draws between two full-screen multiply draws, the player's car the last group of it).

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "../frontend/hw_batch.hpp"

namespace hwgs::core2 {

// The move of the picture: a shift in native pixels and a turn (radians, about the picture's centre cx, cy in pixels). A sprite only
// shifts (an axis-aligned rectangle cannot turn); every other primitive turns and shifts.
struct CabinMove {
    float shiftX = 0.0f, shiftY = 0.0f;
    float roll = 0.0f;
    float centreX = 320.0f, centreY = 224.0f;
    bool Any() const { return shiftX != 0.0f || shiftY != 0.0f || roll != 0.0f; }
};

// Moves the batch's vertices (12.4 window coordinates) and keeps the primitives' rectangles, the batch's draw rectangle and its vertex
// trace in step (each rectangle gets one pixel of margin). Z, colour and texture coordinates stay.
inline void MoveBatchVertices(Batch &batch, const CabinMove &move) {
    if (!move.Any() || batch.prims.empty()) return;
    const float c = std::cos(move.roll), s = std::sin(move.roll);
    std::int32_t least_x = INT32_MAX, least_y = INT32_MAX, most_x = INT32_MIN, most_y = INT32_MIN;
    PixelRect total;
    bool first_rect = true;
    for (PrimRecord &record : batch.prims) {
        const bool turns = record.type != PrimType::Sprite && move.roll != 0.0f;
        std::int32_t lx = INT32_MAX, ly = INT32_MAX, mx = INT32_MIN, my = INT32_MIN;
        for (std::uint32_t i = record.first; i < record.first + record.count && i < batch.vertices.size(); ++i) {
            Vertex &v = batch.vertices[i];
            const float x = static_cast<float>(v.x4) * (1.0f / 16.0f), y = static_cast<float>(v.y4) * (1.0f / 16.0f);
            float nx = x, ny = y;
            if (turns) {
                const float dx = x - move.centreX, dy = y - move.centreY;
                nx = move.centreX + dx * c - dy * s;
                ny = move.centreY + dx * s + dy * c;
            }
            v.x4 = static_cast<std::int32_t>(std::lround((nx + move.shiftX) * 16.0f));
            v.y4 = static_cast<std::int32_t>(std::lround((ny + move.shiftY) * 16.0f));
            lx = std::min(lx, v.x4), ly = std::min(ly, v.y4), mx = std::max(mx, v.x4), my = std::max(my, v.y4);
        }
        if (lx > mx) continue;
        record.rect.x0 = (lx >> 4) - 1;
        record.rect.y0 = (ly >> 4) - 1;
        record.rect.x1 = (mx >> 4) + 1;
        record.rect.y1 = (my >> 4) + 1;
        total = first_rect ? record.rect : UnionRects(total, record.rect);
        first_rect = false;
        least_x = std::min(least_x, lx), least_y = std::min(least_y, ly), most_x = std::max(most_x, mx), most_y = std::max(most_y, my);
    }
    if (first_rect) return;
    batch.drawRect = total;
    batch.trace.xMin = least_x >> 4;
    batch.trace.yMin = least_y >> 4;
    batch.trace.xMax = most_x >> 4;
    batch.trace.yMax = most_y >> 4;
}

}  // namespace hwgs::core2
