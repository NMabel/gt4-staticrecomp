// CTest hw_core2_cabin: the vertex move of the PC VR cabin shake (core2_cabin.hpp).
#include "core2_cabin.hpp"

#include <cmath>
#include <cstdio>

namespace {

int failures = 0;

void check(bool condition, const char *what) {
    if (!condition) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

hwgs::Vertex vertex(float x, float y, std::uint32_t z = 1000) {
    hwgs::Vertex v;
    v.x4 = static_cast<std::int32_t>(x * 16.0f);
    v.y4 = static_cast<std::int32_t>(y * 16.0f);
    v.z = z;
    v.r = 10, v.g = 20, v.b = 30, v.a = 40;
    return v;
}

hwgs::Batch triangle() {
    hwgs::Batch b;
    b.vertices = {vertex(100, 100), vertex(140, 100), vertex(100, 140)};
    hwgs::PrimRecord r;
    r.type = hwgs::PrimType::Triangle;
    r.first = 0;
    r.count = 3;
    r.rect = {100, 100, 140, 140};
    b.prims = {r};
    b.drawRect = r.rect;
    return b;
}

}  // namespace

int main() {
    using namespace hwgs;
    using namespace hwgs::core2;
    {
        Batch b = triangle();
        MoveBatchVertices(b, CabinMove{});
        check(b.vertices[0].x4 == 100 * 16 && b.vertices[1].x4 == 140 * 16 && b.prims[0].rect.x0 == 100, "no move leaves the batch exactly as it was");
    }
    {
        Batch b = triangle();
        CabinMove m;
        m.shiftX = 5.0f, m.shiftY = -3.0f;
        MoveBatchVertices(b, m);
        check(b.vertices[0].x4 == 105 * 16 && b.vertices[0].y4 == 97 * 16 && b.vertices[2].y4 == 137 * 16, "a shift moves every vertex");
        check(b.vertices[0].z == 1000 && b.vertices[0].r == 10 && b.vertices[0].a == 40, "depth and colour stay");
        check(b.prims[0].rect.x0 <= 105 && b.prims[0].rect.x1 >= 145 && b.prims[0].rect.y0 <= 97 && b.prims[0].rect.y1 >= 137,
              "the primitive's rectangle follows (with a pixel of margin)");
        check(b.drawRect.x0 == b.prims[0].rect.x0 && b.drawRect.y1 == b.prims[0].rect.y1, "the batch's draw rectangle follows");
        check(b.trace.xMin == 105 && b.trace.yMax == 137, "the vertex trace follows");
    }
    {
        Batch b = triangle();
        CabinMove m;
        m.roll = 3.14159265f / 2.0f;  // a quarter turn about (320, 224)
        MoveBatchVertices(b, m);
        // (100, 100) is (-220, -124) from the centre; a quarter turn (cos 0, sin 1) gives (124, -220): (444, 4)
        check(std::abs(b.vertices[0].x4 - 444 * 16) <= 2 && std::abs(b.vertices[0].y4 - 4 * 16) <= 2, "a roll turns a vertex about the picture's centre");
        const float a = static_cast<float>(b.vertices[1].x4 - b.vertices[0].x4) / 16.0f, c = static_cast<float>(b.vertices[1].y4 - b.vertices[0].y4) / 16.0f;
        check(std::abs(std::sqrt(a * a + c * c) - 40.0f) < 0.1f, "a turn keeps an edge's length");
    }
    {
        Batch b;
        b.vertices = {vertex(100, 100), vertex(140, 140)};
        PrimRecord r;
        r.type = PrimType::Sprite;
        r.first = 0;
        r.count = 2;
        r.rect = {100, 100, 140, 140};
        b.prims = {r};
        b.drawRect = r.rect;
        CabinMove m;
        m.roll = 0.5f;
        m.shiftX = 2.0f;
        MoveBatchVertices(b, m);
        check(b.vertices[0].x4 == 102 * 16 && b.vertices[0].y4 == 100 * 16 && b.vertices[1].x4 == 142 * 16 && b.vertices[1].y4 == 140 * 16,
              "a sprite only shifts (a rectangle cannot turn)");
    }
    {
        Batch b;
        MoveBatchVertices(b, CabinMove{1.0f, 1.0f, 0.1f, 320.0f, 224.0f});
        check(b.prims.empty() && b.vertices.empty(), "an empty batch stays empty");
    }
    if (failures == 0) std::printf("hw_core2_cabin: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
