// Unit tests for frame interpolation's GX stream matching and blending (runtime/src/gx_match.cpp), on synthetic
// command streams.
#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

#include "gx_match.hpp"

using ntr::gx::Entry;

static int failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                   \
        }                                                                 \
    } while (0)

namespace {

struct Object {
    uint32_t attr;  // polygon attributes: tells objects apart
    int32_t x;      // translation
};

// A scene as the game sends it: the camera (a 4x3 load in position mode with identity rotation), then each object
// drawn after restoring the camera matrix, moved by a translate.
std::vector<Entry> scene(int32_t camera_x, const std::vector<Object>& objects) {
    std::vector<Entry> s;
    const auto add = [&](uint8_t op, uint32_t p) { s.push_back({op, p}); };
    add(0x10, 2);
    const uint32_t camera[12] = {0x1000, 0, 0, 0, 0x1000, 0, 0, 0, 0x1000, uint32_t(camera_x), 0, 0};
    for (uint32_t p : camera) add(0x17, p);
    add(0x13, 0);  // store the camera
    for (const Object& o : objects) {
        add(0x14, 0);  // restore the camera
        add(0x1C, uint32_t(o.x)), add(0x1C, 0), add(0x1C, 0);
        add(0x29, o.attr);
        add(0x40, 0);
        add(0x23, 0x00100010), add(0x23, 0x10);
        add(0x41, 0);
    }
    add(0x50, 0);
    return s;
}

// The parameter of the n-th command with opcode `op` (its first parameter + k).
uint32_t param(const std::vector<Entry>& s, uint8_t op, int n, int k = 0) {
    for (size_t i = 0; i < s.size(); i += ntr::gx::entry_count(s[i].op))
        if (s[i].op == op && n-- == 0) return s[i + k].param;
    return 0xDEADBEEF;
}

void test_param_counts() {
    CHECK(ntr::gx::param_count(0x16) == 16);
    CHECK(ntr::gx::param_count(0x17) == 12);
    CHECK(ntr::gx::param_count(0x1C) == 3);
    CHECK(ntr::gx::entry_count(0x15) == 1);  // no parameters, but one FIFO entry
    CHECK(ntr::gx::entry_count(0x34) == 32);
}

void test_same_opcodes_blend() {
    const auto a = scene(0, {{1, 0x1000}});
    const auto b = scene(0x2000, {{1, 0x3000}});
    auto out = b;
    const auto r = ntr::gx::blend(a, b, out, 1, 2);
    CHECK(!r.cut);
    CHECK(r.blended == 2);
    CHECK(param(out, 0x17, 0, 9) == 0x1000);  // camera halfway
    CHECK(param(out, 0x1C, 0) == 0x2000);     // object halfway
    CHECK(param(out, 0x17, 0, 0) == 0x1000);  // unchanged parameters stay
}

void test_blend_fraction() {
    const auto a = scene(0, {{1, 0}});
    const auto b = scene(0x3000, {{1, -0x3000}});
    auto out = b;
    ntr::gx::blend(a, b, out, 2, 3);  // two thirds of the way from a to b
    CHECK(param(out, 0x17, 0, 9) == 0x2000);
    CHECK(int32_t(param(out, 0x1C, 0)) == -0x2000);
}

void test_camera_cut() {
    const auto a = scene(0, {{1, 0x1000}});
    const auto b = scene(0x100000, {{1, 0x3000}});  // the camera moved 256 units: a cut
    auto out = b;
    const auto r = ntr::gx::blend(a, b, out, 1, 2);
    CHECK(r.cut);
    CHECK(r.blended == 0);
    CHECK(param(out, 0x1C, 0) == 0x3000);  // nothing blended
}

void test_teleport() {
    const auto a = scene(0, {{1, 0x1000}, {2, 0x1000}});
    const auto b = scene(0x2000, {{1, 0x41000}, {2, 0x3000}});  // object 1 jumped 64 units
    auto out = b;
    const auto r = ntr::gx::blend(a, b, out, 1, 2);
    CHECK(!r.cut);
    CHECK(param(out, 0x1C, 0) == 0x41000);  // snaps
    CHECK(param(out, 0x1C, 1) == 0x2000);   // the others still blend
    CHECK(param(out, 0x17, 0, 9) == 0x1000);
    // An NPC catching up with Link: 10 units in a scene is a jump too (it was drawn halfway, where it never was).
    const auto c = scene(0, {{1, 0x1000}, {2, 0x1000}});
    const auto d = scene(0, {{1, 0xB000}, {2, 0x2000}});
    auto out2 = d;
    ntr::gx::blend(c, d, out2, 1, 2);
    CHECK(param(out2, 0x1C, 0) == 0xB000);
    CHECK(param(out2, 0x1C, 1) == 0x1800);
}

void test_slot_reused() {
    // A forest as Link walks: object 1's slot stood still, then moved two units (another tree took it): not blended.
    // Object 2 was already moving that fast (an NPC running): blended.
    const auto older = scene(0, {{1, 0x1000}, {2, 0x1000}});
    const auto a = scene(0, {{1, 0x1000}, {2, 0x2800}});
    const auto b = scene(0, {{1, 0x3000}, {2, 0x4000}});
    const std::vector<size_t> map = ntr::gx::entry_map(older, a);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2, nullptr, &older, &map);
    CHECK(param(out, 0x1C, 0) == 0x3000);
    CHECK(param(out, 0x1C, 1) == 0x3400);
    auto plain = b;
    ntr::gx::blend(a, b, plain, 1, 2);  // (without the scene before: both blended)
    CHECK(param(plain, 0x1C, 0) == 0x2000);
    // A slot that is another tree every scene: it jumped before too, by another amount.
    const auto older2 = scene(0, {{1, 0x5000}});
    const auto a2 = scene(0, {{1, 0x1000}});
    const auto b2 = scene(0, {{1, 0x4000}});
    const std::vector<size_t> map2 = ntr::gx::entry_map(older2, a2);
    auto out2 = b2;
    ntr::gx::blend(a2, b2, out2, 1, 2, nullptr, &older2, &map2);
    CHECK(param(out2, 0x1C, 0) == 0x4000);
}

void test_fast_steady_object() {
    // The train at full speed: 6 units a scene, as in the scene before. Faster than an object may jump (4 units), but
    // it keeps its speed: it is moving, and is blended (left a scene ahead, it went to and fro against the camera that
    // follows it). Something that stood still and then moved 6 units jumped: left as it is.
    const auto older = scene(0, {{9, 0}, {1, 0}, {2, 0x1000}});
    const auto a = scene(0, {{9, 0}, {1, 0x6000}, {2, 0x1000}});
    const auto b = scene(0, {{9, 0}, {1, 0xC000}, {2, 0x7000}});
    const std::vector<size_t> map = ntr::gx::entry_map(older, a);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2, nullptr, &older, &map);
    CHECK(param(out, 0x1C, 1) == 0x9000);  // blended halfway
    CHECK(param(out, 0x1C, 2) == 0x7000);  // jumped: as it is
    // Without the scene before, nothing tells the train from a jump: as it is.
    auto plain = b;
    ntr::gx::blend(a, b, plain, 1, 2);
    CHECK(param(plain, 0x1C, 1) == 0xC000);
}

void test_forest_slots() {
    // Three trees of the same model; as Link walks the first leaves and a fourth comes, and the game draws them in
    // the same slots: each slot is the next tree. Paired by where they stand, the trees that stay do not move at all.
    // (Object 9 first: the first object drawn shares the camera's chunk.)
    const auto a = scene(0, {{9, 0}, {1, 0x1000}, {1, 0x2000}, {1, 0x3000}});
    const auto b = scene(0, {{9, 0}, {1, 0x2000}, {1, 0x3000}, {1, 0x4000}});
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2);
    CHECK(param(out, 0x1C, 1) == 0x2000);
    CHECK(param(out, 0x1C, 2) == 0x3000);
    CHECK(param(out, 0x1C, 3) == 0x4000);  // (the new tree as it is)
}

void test_chunk_alignment() {
    // An object appears between two others: the opcode sequences differ, the common objects still line up.
    const auto a = scene(0, {{1, 0x1000}, {2, 0x1000}});
    const auto b = scene(0, {{1, 0x3000}, {3, 0x5000}, {2, 0x3000}});
    CHECK(!ntr::gx::same_opcodes(a, b));
    auto out = b;
    const auto r = ntr::gx::blend(a, b, out, 1, 2);
    CHECK(!r.cut);
    CHECK(r.blended == 2);
    CHECK(param(out, 0x1C, 0) == 0x2000);  // object 1
    CHECK(param(out, 0x1C, 1) == 0x5000);  // the new object as it is
    CHECK(param(out, 0x1C, 2) == 0x2000);  // object 2
}

void test_texture_change_still_blends() {
    // Object 2 changes texture (Link blinking) as object 3 appears: its chunk is not aligned, but it has the same shape
    // and size between the same neighbours, so it still blends.
    auto a = scene(0, {{1, 0x1000}, {2, 0x1000}, {4, 0x1000}});
    auto b = scene(0, {{1, 0x1000}, {3, 0x5000}, {2, 0x3000}, {4, 0x1000}});
    const auto retexture = [](std::vector<Entry>& s, uint32_t attr, uint32_t tex) {
        for (size_t i = 0; i < s.size(); i++)
            if (s[i].op == 0x29 && s[i].param == attr) s.insert(s.begin() + long(i) + 1, Entry{0x2A, tex});
    };
    retexture(a, 2, 0x111);
    retexture(b, 2, 0x222);
    retexture(b, 3, 0x111);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2);
    CHECK(param(out, 0x1C, 1) == 0x5000);  // the new object as it is
    CHECK(param(out, 0x1C, 2) == 0x2000);  // object 2, halfway
}

void test_placement_in_a_split_chunk() {
    // The train as Spirit Tracks draws it: its placement (a translate onto the camera) in the run of commands before
    // its body. In `b` a sparkle is drawn just before it, between a push and a pop: the pop starts a chunk of its own,
    // with the placement in it and no vertices, which pairs with nothing in `a`. The body is paired; its placement,
    // found through the body's matrix chain, is blended with it (left as in `b`, the train was drawn off the blended
    // camera's view, and jolted back on the next frame).
    const auto train = [](int32_t x, bool sparkle) {
        std::vector<Entry> s;
        const auto add = [&](uint8_t op, uint32_t p) { s.push_back({op, p}); };
        const auto draw = [&](uint32_t attr) {
            add(0x29, attr), add(0x40, 0), add(0x23, 0x00100010), add(0x23, 0x10), add(0x41, 0);
        };
        add(0x10, 2);
        const uint32_t camera[12] = {0x1000, 0, 0, 0, 0x1000, 0, 0, 0, 0x1000, 0, 0, 0};
        for (uint32_t p : camera) add(0x17, p);
        add(0x13, 0);
        add(0x14, 0);  // restore the camera
        draw(1);       // something before the train
        if (sparkle) {
            add(0x11, 0);
            add(0x1C, 0x800), add(0x1C, 0), add(0x1C, 0);
            draw(7);
            add(0x12, 1);
        }
        add(0x29, 2);
        add(0x1C, uint32_t(x)), add(0x1C, 0), add(0x1C, 0);  // the train's placement
        add(0x29, 3);
        add(0x10, 3), add(0x10, 2);  // (a matrix mode after other work: the body's chunk starts here)
        draw(4);                     // the train's body
        add(0x50, 0);
        return s;
    };
    const auto a = train(0x1000, false), b = train(0x3000, true);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2);
    CHECK(param(out, 0x1C, 0) == 0x800);   // the sparkle as it is
    CHECK(param(out, 0x1C, 1) == 0x2000);  // the train halfway
    // Its placement is mapped to a's (entry_map: where the object was the scene before, for its speed).
    size_t placement = 0;
    for (size_t i = 0, n = 0; i < b.size(); i += ntr::gx::entry_count(b[i].op))
        if (b[i].op == 0x1C && n++ == 1) placement = i;
    const auto to_a = ntr::gx::entry_map(a, b);
    CHECK(to_a[placement] < a.size() && a[to_a[placement]].op == 0x1C && a[to_a[placement]].param == 0x1000);
}

void test_chunk_alignment_sprites() {
    // Sprites as the game draws them: each wrapped in matrix mode switches, so nothing but a mode switch separates one
    // from the next. A sprite appears before the second one, whose polygon ID and alpha change as it fades: the
    // second still lines up.
    const auto sprites = [](const std::vector<std::pair<uint32_t, int32_t>>& objects) {
        std::vector<Entry> s;
        const auto add = [&](uint8_t op, uint32_t p) { s.push_back({op, p}); };
        for (const auto& [attr, x] : objects) {
            add(0x10, 2);
            const uint32_t m[12] = {0x1000, 0, 0, 0, 0x1000, 0, 0, 0, 0x1000, uint32_t(x), 0, 0};
            for (uint32_t p : m) add(0x17, p);
            add(0x29, attr);
            add(0x40, 0);
            add(0x23, 0x00100010), add(0x23, 0x10);
            add(0x41, 0);
            add(0x10, 0);
            add(0x15, 0);
        }
        add(0x50, 0);
        return s;
    };
    const auto a = sprites({{0x011F0001, 0x1000}, {0x021F0002, 0x1000}});
    const auto b = sprites({{0x011F0001, 0x3000}, {0x021F0003, 0x5000}, {0x030F0002, 0x7000}});
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2);
    CHECK(param(out, 0x17, 0, 9) == 0x2000);  // sprite 1
    CHECK(param(out, 0x17, 1, 9) == 0x5000);  // the new sprite as it is
    CHECK(param(out, 0x17, 2, 9) == 0x4000);  // sprite 2, fading
}

// A scene with one object turned by `yaw` degrees about y and scaled by `scale`, drawn through a 4x3 multiply. With
// `camera_yaw`, the camera load is turned instead.
std::vector<Entry> turning_scene(double yaw, double scale = 1, double camera_yaw = 0) {
    std::vector<Entry> s;
    const auto add = [&](uint8_t op, uint32_t p) { s.push_back({op, p}); };
    const auto fx = [](double v) { return uint32_t(int32_t(std::lround(v * 4096))); };
    const auto rot_y = [&](uint8_t op, double deg, double k) {
        const double r = deg * 3.14159265358979323846 / 180, c = std::cos(r) * k, n = std::sin(r) * k;
        const double m[12] = {c, 0, -n, 0, k, 0, n, 0, c, 0, 0, 0};
        for (double v : m) add(op, fx(v));
    };
    add(0x10, 2);
    rot_y(0x17, camera_yaw, 1);
    add(0x13, 0);
    add(0x14, 0);
    rot_y(0x19, yaw, scale);
    add(0x29, 1);
    add(0x40, 0);
    add(0x23, 0x00100010), add(0x23, 0x10);
    add(0x41, 0);
    add(0x50, 0);
    return s;
}

// The 3x3 part of the n-th command with opcode `op`, as doubles.
std::array<double, 9> linear(const std::vector<Entry>& s, uint8_t op, int n = 0) {
    std::array<double, 9> m{};
    for (int k = 0; k < 9; k++) m[k] = int32_t(param(s, op, n, k)) / 4096.0;
    return m;
}

double row_length(const std::array<double, 9>& m, int r) {
    return std::sqrt(m[r * 3] * m[r * 3] + m[r * 3 + 1] * m[r * 3 + 1] + m[r * 3 + 2] * m[r * 3 + 2]);
}

double yaw_of(const std::array<double, 9>& m) { return std::atan2(-m[2], m[0]) * 180 / 3.14159265358979323846; }

bool near(double a, double b, double eps = 0.01) { return std::abs(a - b) < eps; }

void test_rotation_slerp() {
    // A 90-degree turn at the midpoint is a 45-degree turn of the same size (element-wise it would shrink to 0.71).
    const auto a = turning_scene(0), b = turning_scene(90);
    auto out = b;
    const auto r = ntr::gx::blend(a, b, out, 1, 2);
    CHECK(!r.cut);
    CHECK(r.blended > 0);
    const auto m = linear(out, 0x19);
    CHECK(near(yaw_of(m), 45, 0.1));
    for (int row = 0; row < 3; row++) CHECK(near(row_length(m, row), 1));
}

void test_rotation_with_scale() {
    // A scaled object turning 60 degrees, a third of the way: 20 degrees, still twice the size.
    const auto a = turning_scene(0, 2), b = turning_scene(60, 2);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 3);
    const auto m = linear(out, 0x19);
    CHECK(near(yaw_of(m), 20, 0.1));
    CHECK(near(row_length(m, 0), 2));
    CHECK(near(row_length(m, 1), 2));
}

void test_rotation_snap() {
    // 150 degrees in one step is a snap, not a turn: the new matrix stays.
    const auto a = turning_scene(0), b = turning_scene(150);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2);
    CHECK(linear(out, 0x19) == linear(b, 0x19));
}

void test_degenerate_falls_back() {
    // An object growing from nothing cannot be decomposed: it is blended element-wise.
    const auto a = turning_scene(0, 0), b = turning_scene(0, 0.25);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2);
    CHECK(near(linear(out, 0x19)[0], 0.125, 0.001));
}

void test_camera_turns() {
    // A camera turning 20 degrees in place is 10 degrees halfway, with the world its size: cos 10, not the 0.97 of an
    // element-wise blend (which shrinks the picture while the camera turns).
    const auto a = turning_scene(0, 1, 0), b = turning_scene(0, 1, 20);
    auto out = b;
    const auto r = ntr::gx::blend(a, b, out, 1, 2);
    CHECK(!r.cut);
    const auto m = linear(out, 0x17);
    CHECK(near(m[0], std::cos(10 * 3.14159265358979323846 / 180), 0.001));
    CHECK(near(row_length(m, 0), 1, 0.001));
}

// A camera orbiting a target at (ox, 0, oz + 8): turned by `yaw` about y, always 10 units in front of it. The target
// (the object) is drawn there, in the middle of the picture, as Link or the train is.
std::vector<Entry> orbit_at(double yaw, double ox, double oz) {
    auto s = turning_scene(0, 1, yaw);
    // R (rows): (c, 0, -n), (0, 1, 0), (n, 0, c) as loaded (rounded); the target T drawn at (0, 0, 10): t = (0, 0, 10) -
    // T R, worked out from the rounded R as the game's MTX_LookAt does (far from the origin, the exact R would not draw
    // T where the rounded one does).
    const double r = yaw * 3.14159265358979323846 / 180;
    const double c = std::lround(std::cos(r) * 4096) / 4096.0, n = std::lround(std::sin(r) * 4096) / 4096.0;
    const double tz0 = oz + 8;
    const double t[3] = {-(ox * c + tz0 * n), 0, 10 - (-ox * n + tz0 * c)};
    const double target[3] = {ox, 0, tz0};
    int seen = 0, object = 0;
    for (auto& e : s) {
        if (e.op == 0x17 && seen++ >= 9) e.param = uint32_t(int32_t(std::lround(t[seen - 10] * 4096)));
        if (e.op == 0x19 && object++ >= 9) e.param = uint32_t(int32_t(std::lround(target[object - 10] * 4096)));
    }
    return s;
}
std::vector<Entry> orbit_scene(double yaw) { return orbit_at(yaw, 0, 0); }

// Where the n-th 0x17 load of `s` draws the world point p (x, y, z).
std::array<double, 3> drawn_at(const std::vector<Entry>& s, int n, double px, double py, double pz) {
    const auto m = linear(s, 0x17, n);
    std::array<double, 3> v;
    for (int k = 0; k < 3; k++) v[k] = px * m[k] + py * m[3 + k] + pz * m[6 + k] + int32_t(param(s, 0x17, n, 9 + k)) / 4096.0;
    return v;
}

void test_camera_orbit() {
    // Halfway through a 28-degree orbit the target is still 10 units straight ahead (a chord would bring it closer).
    const auto a = orbit_scene(0), b = orbit_scene(28);
    auto out = b;
    const auto r = ntr::gx::blend(a, b, out, 1, 2);
    CHECK(!r.cut);
    const auto m = linear(out, 0x17);
    double t[3];
    for (int k = 0; k < 3; k++) t[k] = int32_t(param(out, 0x17, 0, 9 + k)) / 4096.0;
    const double x = 8 * m[6] + t[0], y = 8 * m[7] + t[1], z = 8 * m[8] + t[2];
    CHECK(near(x, 0, 0.01));
    CHECK(near(y, 0, 0.01));
    CHECK(near(z, 10, 0.01));
    CHECK(near(yaw_of(m), 14, 0.1));
}

// A camera following a target that moves, at `yaw` about y and 10 units behind it: the target at (x, 0, 8).
std::vector<Entry> follow_scene(double yaw, double x) {
    auto s = turning_scene(0, 1, yaw);
    const double r = yaw * 3.14159265358979323846 / 180, c = std::cos(r), n = std::sin(r);
    // t = (0, 0, 10) - T R, with R rows (c, 0, -n), (0, 1, 0), (n, 0, c) and T = (x, 0, 8).
    const double t[3] = {-(x * c + 8 * n), 0, 10 - (-x * n + 8 * c)};
    int seen = 0;
    for (auto& e : s)
        if (e.op == 0x17 && seen++ >= 9) e.param = uint32_t(int32_t(std::lround(t[seen - 10] * 4096)));
    // The train drawn where it is: a translate to it after the camera is restored.
    for (size_t i = 0; i < s.size(); i++)
        if (s[i].op == 0x14) {
            const Entry tr[3] = {{0x1C, uint32_t(int32_t(std::lround(x * 4096)))}, {0x1C, 0}, {0x1C, 8 * 4096}};
            s.insert(s.begin() + long(i) + 1, tr, tr + 3);
            break;
        }
    return s;
}

void test_far_camera_turn_is_not_a_cut() {
    // On the train, hundreds of units from the world's origin: the camera turning 3 degrees round the train moves the
    // translation it is loaded with by some 37 units (the origin's place in the view), but its eye by half a unit. It is
    // not a cut: blended, and no smooth-cut transition starts.
    const auto a = orbit_at(0, 600, -400), b = orbit_at(3, 600, -400);
    CHECK(!ntr::gx::camera_cut(a, b));
    auto out = b;
    const auto r = ntr::gx::blend(a, b, out, 1, 2);
    CHECK(!r.cut);
    CHECK(r.blended > 0);
    // A real cut (the eye 40 units away) still is one.
    CHECK(ntr::gx::camera_cut(orbit_at(0, 600, -400), orbit_at(0, 640, -400)));
}

void test_scaled_camera_slide() {
    // A camera that does not turn is a cut exactly when its translation moves more than 16 units, as before, whatever
    // its scale: one that draws at 1/16 sliding 2 units in the view (32 in its world) is not a cut; 20 units is.
    const auto load = [](int32_t x) {
        std::vector<Entry> s;
        s.push_back({0x10, 2});
        const uint32_t m[12] = {0x100, 0, 0, 0, 0x100, 0, 0, 0, 0x100, uint32_t(x), 0, 0};
        for (uint32_t v : m) s.push_back({0x17, v});
        s.push_back({0x40, 0}), s.push_back({0x23, 0x00100010}), s.push_back({0x23, 0x10}), s.push_back({0x41, 0});
        s.push_back({0x50, 0});
        return s;
    };
    CHECK(!ntr::gx::camera_cut(load(0), load(0x2000)));
    CHECK(ntr::gx::camera_cut(load(0), load(0x14000)));
}

void test_far_small_turn_precise() {
    // A turn of 1 to 4 degrees a scene (most of the train's): the camera turns about the target, which stays 10 units
    // straight ahead, as precisely far from the origin as near it. (Blended element-wise, the 3x3 part's rounding times
    // the distance to the origin put the camera a tenth of a unit off in every blended frame: pixels of jitter.)
    for (double deg : {1.0, 2.5, 4.0}) {
        for (double far : {0.0, 700.0}) {
            const auto a = orbit_at(0, far, -far * 0.6), b = orbit_at(deg, far, -far * 0.6);
            auto out = b;
            CHECK(!ntr::gx::blend(a, b, out, 1, 2).cut);
            const auto v = drawn_at(out, 0, far, 0, -far * 0.6 + 8);
            CHECK(near(v[0], 0, 0.003));
            CHECK(near(v[1], 0, 0.003));
            CHECK(near(v[2], 10, 0.003));
            CHECK(near(yaw_of(linear(out, 0x17)), deg / 2, 0.05));
        }
    }
}

void test_far_view_precise() {
    // A view of our own (and a smooth cut's transition) far from the origin: the target lands where the view puts it,
    // within a 1/4096 step or so, whatever the rounding of the turned camera.
    auto s = orbit_at(10, 600, -400);
    const double k = 3.14159265358979323846 / 180, c = std::cos(7 * k), n = std::sin(7 * k);
    const double rot[3][3] = {{c, 0, -n}, {0, 1, 0}, {n, 0, c}};
    const double move[3] = {0.5, 0, 1};
    ntr::gx::apply_view(s, rot, move);
    // the target was at (0, 0, 10) in the view: now at (0, 0, 10) rot + move
    const auto v = drawn_at(s, 0, 600, 0, -392);
    CHECK(near(v[0], 10 * n + 0.5, 0.002));
    CHECK(near(v[1], 0, 0.002));
    CHECK(near(v[2], 10 * c + 1, 0.002));
}

void test_camera_follows_moving_target() {
    // The train moves 2 units while the camera behind it turns 24 degrees. Halfway, the train (at its halfway point)
    // is still dead ahead, 10 units away: the camera turned about what it looks at.
    const auto a = follow_scene(0, 0), b = follow_scene(24, 2);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2);
    const auto m = linear(out, 0x17);
    double t[3];
    for (int k = 0; k < 3; k++) t[k] = int32_t(param(out, 0x17, 0, 9 + k)) / 4096.0;
    const double x = 1 * m[0] + 8 * m[6] + t[0], z = 1 * m[2] + 8 * m[8] + t[2];
    CHECK(near(x, 0, 0.05));
    CHECK(near(z, 10, 0.05));
}

// The orbit scene with the camera loaded a second time (as the game does before groups of objects).
std::vector<Entry> orbit_twice(double yaw) {
    auto s = orbit_scene(yaw);
    std::vector<Entry> cam;
    for (const auto& e : s)
        if (e.op == 0x17) cam.push_back(e);
    auto at = s.end() - 1;  // (before the flush)
    s.insert(at, cam.begin(), cam.end());
    return s;
}

void test_camera_copies() {
    // Every copy of the camera is blended as the camera: the objects drawn after it stay with the world.
    const auto a = orbit_twice(0), b = orbit_twice(28);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2);
    for (int k = 0; k < 12; k++) CHECK(param(out, 0x17, 0, k) == param(out, 0x17, 1, k));
}

// The orbit scene with a copy of the camera before a group whose size changes between scenes (an object came): the
// run of commands with the copy does not line up.
std::vector<Entry> orbit_copy_then(double yaw, int vertices) {
    auto s = orbit_scene(yaw);
    std::vector<Entry> add;
    for (const auto& e : s)
        if (e.op == 0x17) add.push_back(e);
    add.push_back({0x29, 7});
    add.push_back({0x40, 0});
    for (int v = 0; v < vertices; v++) add.push_back({0x23, 0x00100010}), add.push_back({0x23, 0x10});
    add.push_back({0x41, 0});
    s.insert(s.end() - 1, add.begin(), add.end());
    return s;
}

void test_camera_copy_not_aligned() {
    const auto a = orbit_copy_then(0, 3), b = orbit_copy_then(28, 6);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2);
    CHECK(param(out, 0x17, 0, 0) != param(b, 0x17, 0, 0));  // the camera is blended,
    for (int k = 0; k < 12; k++) CHECK(param(out, 0x17, 0, k) == param(out, 0x17, 1, k));  // and its copy with it
}

// The orbit scene, then a billboard at world point (3, 0, 8): a whole 4x3 load facing the view (no rotation) at
// where the camera draws that point.
std::vector<Entry> orbit_billboard(double yaw) {
    auto s = orbit_scene(yaw);
    const double r = yaw * 3.14159265358979323846 / 180, c = std::cos(r), n = std::sin(r);
    // p R + t with R rows (c, 0, -n), (0, 1, 0), (n, 0, c), t = (-8n, 0, 10 - 8c); p = (3, 0, 8).
    const double x = 3 * c + 8 * n - 8 * n, z = -3 * n + 8 * c + 10 - 8 * c;
    const double m[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, x, 0, z};
    std::vector<Entry> add;
    for (double v : m) add.push_back({0x17, uint32_t(int32_t(std::lround(v * 4096)))});
    s.insert(s.end() - 1, add.begin(), add.end());
    return s;
}

void test_billboard_stays_in_the_world() {
    // Halfway through the orbit, the billboard is where the blended camera draws its world point (not on the chord
    // between its two places in the view).
    const auto a = orbit_billboard(0), b = orbit_billboard(28);
    auto out = b;
    ntr::gx::blend(a, b, out, 1, 2);
    const auto m = linear(out, 0x17, 0);
    double t[3];
    for (int k = 0; k < 3; k++) t[k] = int32_t(param(out, 0x17, 0, 9 + k)) / 4096.0;
    const double want_x = 3 * m[0] + 8 * m[6] + t[0], want_z = 3 * m[2] + 8 * m[8] + t[2];
    CHECK(near(int32_t(param(out, 0x17, 1, 9)) / 4096.0, want_x, 0.01));
    CHECK(near(int32_t(param(out, 0x17, 1, 11)) / 4096.0, want_z, 0.01));
}

void test_apply_view() {
    // A view of our own: the camera (and the objects after it) followed by a turn of 90 degrees and a move.
    auto s = scene(0, {{1, 0x1000}});
    const double rot[3][3] = {{0, 0, -1}, {0, 1, 0}, {1, 0, 0}};
    const double move[3] = {1, 2, 3};
    ntr::gx::apply_view(s, rot, move);
    CHECK(int32_t(param(s, 0x17, 0, 0)) == 0);        // the camera's x row turned
    CHECK(int32_t(param(s, 0x17, 0, 2)) == -0x1000);
    CHECK(int32_t(param(s, 0x17, 0, 9)) == 0x1000);   // its translation moved
    CHECK(int32_t(param(s, 0x17, 0, 10)) == 0x2000);
    CHECK(int32_t(param(s, 0x17, 0, 11)) == 0x3000);
    CHECK(param(s, 0x1C, 0) == 0x1000);              // what is multiplied onto it is the game's
}

void test_cut_transition() {
    // A cut from behind the target to 90 degrees round it: halfway through the transition the camera is 45 degrees
    // round, the target still straight ahead 10 units away; the view that makes the game's camera into it does so.
    const auto a = orbit_scene(0), b = orbit_scene(90);
    CHECK(ntr::gx::camera_cut(a, b));
    ntr::gx::Camera ca, cb;
    CHECK(ntr::gx::scene_camera(a, ca) && ntr::gx::scene_camera(b, cb));
    const ntr::gx::Camera mid = ntr::gx::camera_between(ca, 10, cb, 10, 0.5);
    CHECK(near(mid.r[0][0], std::cos(45 * 3.14159265358979323846 / 180), 0.01));
    const double x = 8 * mid.r[2][0] + mid.t[0], z = 8 * mid.r[2][2] + mid.t[2];
    CHECK(near(x, 0, 0.01));
    CHECK(near(z, 10, 0.01));
    double rot[3][3], move[3];
    ntr::gx::view_from(cb, mid, rot, move);
    auto v = b;
    ntr::gx::apply_view(v, rot, move);
    ntr::gx::Camera got;
    CHECK(ntr::gx::scene_camera(v, got));
    CHECK(near(got.r[0][0], mid.r[0][0], 0.001));
    CHECK(near(got.t[2], mid.t[2], 0.001));
    // The same place: the target is found again where it was.
    CHECK(ntr::gx::same_place(a, b) > 0.5);
}

void test_cut_transition_aimed() {
    // The aimed transition: at its ends the game's cameras exactly; halfway, the point both look at (10 ahead, the same
    // point) still straight ahead.
    const auto a = orbit_scene(0), b = orbit_scene(90);
    ntr::gx::Camera ca, cb;
    CHECK(ntr::gx::scene_camera(a, ca) && ntr::gx::scene_camera(b, cb));
    CHECK(ntr::gx::camera_look_fits(ca, 10, cb, 10));
    for (double s : {0.0, 1.0}) {
        const ntr::gx::Camera c = ntr::gx::camera_look_between(ca, 10, cb, 10, s), &want = s == 0 ? ca : cb;
        for (int i = 0; i < 3; i++) {
            CHECK(near(c.t[i], want.t[i], 0.001));
            for (int j = 0; j < 3; j++) CHECK(near(c.r[i][j], want.r[i][j], 0.001));
        }
    }
    const ntr::gx::Camera mid = ntr::gx::camera_look_between(ca, 10, cb, 10, 0.5);
    const double x = 8 * mid.r[2][0] + mid.t[0], y = 8 * mid.r[2][1] + mid.t[1];
    CHECK(near(x, 0, 0.01));
    CHECK(near(y, 0, 0.01));
    // A turn about the same spot does not fit: the point looked at would pass by the eye.
    CHECK(!ntr::gx::camera_look_fits(ca, 10, ca, -10));
}

void test_identical_scenes() {
    const auto a = scene(0x1000, {{1, 0x1000}});
    auto out = a;
    const auto r = ntr::gx::blend(a, a, out, 1, 2);
    CHECK(r.blended == 0);  // nothing to interpolate
    CHECK(!r.cut);
}

// A scene with a projection first: a 4x4 load in projection mode, [0][0] = x, [1][1] = y (perspective).
std::vector<Entry> projected(int32_t x, int32_t y, int32_t camera_x, int32_t object_x) {
    std::vector<Entry> s;
    s.push_back({0x10, 0});
    const uint32_t proj[16] = {uint32_t(x), 0, 0, 0, 0, uint32_t(y), 0, 0, 0, 0, uint32_t(-0x1000), uint32_t(-0x1000),
                               0, 0, uint32_t(-0x200), 0};
    for (uint32_t p : proj) s.push_back({0x16, p});
    const auto rest = scene(camera_x, {{1, object_x}});
    s.insert(s.end(), rest.begin(), rest.end());
    return s;
}

void test_projection_aspect_cut() {
    // Widescreen switched on between the scenes: [0][0] narrower by 3/4, the camera and object barely moved.
    const auto a = projected(0x1800, 0x2000, 0, 0x1000);
    const auto b = projected(0x1200, 0x2000, 0x100, 0x1100);
    auto out = b;
    const auto r = ntr::gx::blend(a, b, out, 1, 2);
    CHECK(r.cut);
    CHECK(param(out, 0x1C, 0) == 0x1100);  // shown as it is
}

void test_projection_fov_cut() {
    const auto a = projected(0x1800, 0x2000, 0, 0x1000);
    const auto b = projected(0x2400, 0x3000, 0, 0x1000);  // same aspect, field of view much narrower: another camera
    auto out = b;
    CHECK(ntr::gx::blend(a, b, out, 1, 2).cut);
}

void test_projection_zoom_blended() {
    const auto a = projected(0x1800, 0x2000, 0, 0x1000);
    const auto b = projected(0x1830, 0x2040, 0, 0x1000);  // a slow zoom, same aspect
    auto out = b;
    const auto r = ntr::gx::blend(a, b, out, 1, 2);
    CHECK(!r.cut);
    CHECK(param(out, 0x16, 0, 0) == 0x1818);
    CHECK(param(out, 0x16, 0, 5) == 0x2020);
}

}  // namespace

int main() {
    test_param_counts();
    test_same_opcodes_blend();
    test_blend_fraction();
    test_camera_cut();
    test_teleport();
    test_slot_reused();
    test_fast_steady_object();
    test_forest_slots();
    test_chunk_alignment();
    test_chunk_alignment_sprites();
    test_texture_change_still_blends();
    test_placement_in_a_split_chunk();
    test_rotation_slerp();
    test_rotation_with_scale();
    test_rotation_snap();
    test_degenerate_falls_back();
    test_camera_turns();
    test_camera_orbit();
    test_far_camera_turn_is_not_a_cut();
    test_scaled_camera_slide();
    test_far_small_turn_precise();
    test_far_view_precise();
    test_camera_follows_moving_target();
    test_camera_copies();
    test_camera_copy_not_aligned();
    test_billboard_stays_in_the_world();
    test_apply_view();
    test_cut_transition();
    test_cut_transition_aimed();
    test_identical_scenes();
    test_projection_aspect_cut();
    test_projection_fov_cut();
    test_projection_zoom_blended();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::puts("all tests passed");
    return 0;
}
