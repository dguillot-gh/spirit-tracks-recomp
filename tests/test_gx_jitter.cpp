// How evenly the 3D's interpolated frames move while the camera turns: the camera turned round the train, or following
// it round a curve. Measured on synthetic scenes made the way Spirit Tracks makes them (NNS G3D loads the camera,
// MTX_LookAt in fx32, before every model and multiplies the model's place and heading onto it), run through
// ntr::gx::blend as the runtime runs them (runtime/src/gx_stream.cpp, smooth cuts on, the default): at 60 fps (each
// new scene blended halfway, then shown as it is) and in Free mode at 45, 50, 60 and 120 frames a second (each frame
// blended to its moment). Every frame shown is projected (256 x 192 pixels) and compared with the exact motion at its
// moment: the error, and how much it changes from one frame to the next (the jitter: what is seen as shaking). Each
// scenario is run near the world's origin and 720 units away from it: the train's overworld is hundreds of units from
// its origin, where the camera's translation as loaded (the origin's place in the view) moves by the distance times
// the turn.
//
//   test_gx_jitter   prints the table; fails when a scenario jitters, cuts, or starts a smooth-cut transition
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "gx_match.hpp"

using ntr::gx::Entry;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kVBlankHz = 59.8261;
constexpr int kVBlanks = 180;  // 3 seconds a run
constexpr int kWarmUp = 8;     // VBlanks left out of the measure: before there are scenes to blend

struct V3 {
    double x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, double k) { return {a.x * k, a.y * k, a.z * k}; }
double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 normalize(V3 a) { return a * (1 / std::sqrt(dot(a, a))); }

// ---- The game's world at a moment, and its command stream

struct Object {
    V3 at;
    double heading = 0;  // radians about y
    double size = 0.5;
};
struct State {
    V3 eye, target;
    std::vector<Object> objects;
};
using Scenario = std::function<State(double vblank)>;

int32_t fx(double v) { return int32_t(std::lround(v * 4096)); }
struct F3 {
    int32_t x, y, z;
};
F3 to_f3(V3 v) { return {fx(v.x), fx(v.y), fx(v.z)}; }
// The SDK's vector maths in fx32: each result rounded to 1/4096 (VEC_Normalize, VEC_CrossProduct, VEC_DotProduct).
F3 f_normalize(F3 v) {
    const double len = std::sqrt(double(int64_t(v.x) * v.x + int64_t(v.y) * v.y + int64_t(v.z) * v.z));
    return {int32_t(std::lround(v.x * 4096.0 / len)), int32_t(std::lround(v.y * 4096.0 / len)),
            int32_t(std::lround(v.z * 4096.0 / len))};
}
F3 f_cross(F3 a, F3 b) {
    return {int32_t((int64_t(a.y) * b.z - int64_t(a.z) * b.y + 0x800) >> 12),
            int32_t((int64_t(a.z) * b.x - int64_t(a.x) * b.z + 0x800) >> 12),
            int32_t((int64_t(a.x) * b.y - int64_t(a.y) * b.x + 0x800) >> 12)};
}
int32_t f_dot(F3 a, F3 b) { return int32_t((int64_t(a.x) * b.x + int64_t(a.y) * b.y + int64_t(a.z) * b.z + 0x800) >> 12); }
// An angle as the game keeps it (65536 to a turn) through the SDK's 4096-entry sine table.
int32_t f_sin(double rad) {
    const long idx = std::lround(rad / (2 * kPi) * 4096);
    return int32_t(std::lround(std::sin(double(idx) * 2 * kPi / 4096) * 4096));
}
int32_t f_cos(double rad) {
    const long idx = std::lround(rad / (2 * kPi) * 4096);
    return int32_t(std::lround(std::cos(double(idx) * 2 * kPi / 4096) * 4096));
}

// MTX_LookAt: the columns are right, up and look (from the target to the eye); a point p is drawn at p R + t.
std::array<int32_t, 12> look_at_fx(F3 eye, F3 target) {
    const F3 z = f_normalize({eye.x - target.x, eye.y - target.y, eye.z - target.z});
    const F3 x = f_normalize(f_cross({0, 4096, 0}, z));
    const F3 y = f_cross(z, x);
    const F3 cols[3] = {x, y, z};
    std::array<int32_t, 12> m{};
    for (int k = 0; k < 3; k++) {
        m[size_t(k)] = cols[k].x, m[size_t(3 + k)] = cols[k].y, m[size_t(6 + k)] = cols[k].z;
        m[size_t(9 + k)] = -f_dot(eye, cols[k]);
    }
    return m;
}

// The projection: 40 degrees high, 4:3, w = -z.
std::array<std::array<double, 4>, 4> projection() {
    const double f = 1 / std::tan(20 * kPi / 180), n = 1, fa = 300;
    std::array<std::array<double, 4>, 4> p{};
    p[0][0] = f / (4.0 / 3), p[1][1] = f, p[2][2] = (fa + n) / (n - fa), p[2][3] = -1, p[3][2] = 2 * fa * n / (n - fa);
    return p;
}

std::vector<Entry> build(const State& s) {
    std::vector<Entry> e;
    const auto add = [&](uint8_t op, uint32_t p) { e.push_back({op, p}); };
    const auto p = projection();
    add(0x10, 0);
    for (size_t k = 0; k < 16; k++) add(0x16, uint32_t(fx(p[k / 4][k % 4])));
    add(0x10, 2);
    const auto cam = look_at_fx(to_f3(s.eye), to_f3(s.target));
    const auto camera = [&] {
        for (int32_t v : cam) add(0x17, uint32_t(v));
    };
    camera();
    for (const Object& o : s.objects) {
        camera();  // (NNS_G3dGlbFlush: before every model)
        const int32_t c = f_cos(o.heading), n = f_sin(o.heading);
        const F3 t = to_f3(o.at);
        const int32_t m[12] = {c, 0, -n, 0, 4096, 0, n, 0, c, t.x, t.y, t.z};
        for (int32_t v : m) add(0x19, uint32_t(v));
        add(0x29, 0x001F00C0);
        add(0x40, 1);
        const int16_t h = int16_t(fx(o.size));
        const int16_t corners[4][3] = {{int16_t(-h), 0, int16_t(-h)}, {h, 0, int16_t(-h)}, {h, h, h}, {int16_t(-h), h, h}};
        for (const auto& v : corners) {
            add(0x23, (uint32_t(uint16_t(v[1])) << 16) | uint16_t(v[0]));
            add(0x23, uint16_t(v[2]));
        }
        add(0x41, 0);
    }
    add(0x50, 0);
    return e;
}

// ---- On screen

struct Pt {
    double x = 0, y = 0, w = 0;
    bool on() const { return w > 0.5 && x >= 0 && x < 256 && y >= 0 && y < 192; }
};
Pt project(const double v[4], const std::array<std::array<double, 4>, 4>& proj) {
    double c[4] = {};
    for (int j = 0; j < 4; j++)
        for (int k = 0; k < 4; k++) c[j] += v[k] * proj[size_t(k)][size_t(j)];
    Pt o;
    o.w = c[3];
    if (std::abs(c[3]) > 1e-9) o.x = (c[0] / c[3] + 1) * 128, o.y = (1 - c[1] / c[3]) * 96;
    return o;
}

// Where each draw's first vertex is on screen, the matrix stacks run as the geometry engine runs them.
std::vector<Pt> screen(const std::vector<Entry>& e) {
    using M4 = std::array<std::array<double, 4>, 4>;
    const auto ident = [] {
        M4 m{};
        for (size_t i = 0; i < 4; i++) m[i][i] = 1;
        return m;
    };
    const auto mul = [](const M4& a, const M4& b) {
        M4 r{};
        for (size_t i = 0; i < 4; i++)
            for (size_t j = 0; j < 4; j++)
                for (size_t k = 0; k < 4; k++) r[i][j] += a[i][k] * b[k][j];
        return r;
    };
    M4 proj = ident(), pos = ident();
    int mode = 0;
    bool want = false;
    std::vector<Pt> out;
    for (size_t i = 0; i < e.size();) {
        const uint8_t op = e[i].op;
        const auto prm = [&](size_t k) { return int32_t(e[i + k].param) / 4096.0; };
        M4 m = ident();
        bool load = false, mult = false;
        if (op == 0x10) mode = int(e[i].param & 3);
        if (op == 0x16) {
            for (size_t k = 0; k < 16; k++) m[k / 4][k % 4] = prm(k);
            load = true;
        } else if (op == 0x17 || op == 0x19) {
            for (size_t k = 0; k < 12; k++) m[k / 3][k % 3] = prm(k);
            (op == 0x17 ? load : mult) = true;
        } else if (op == 0x40) {
            want = true;
        } else if (op == 0x23 && want) {
            want = false;
            const double v[4] = {int16_t(e[i].param & 0xFFFF) / 4096.0, int16_t(e[i].param >> 16) / 4096.0,
                                 int16_t(e[i + 1].param & 0xFFFF) / 4096.0, 1};
            double vw[4] = {};
            for (size_t j = 0; j < 4; j++)
                for (size_t k = 0; k < 4; k++) vw[j] += v[k] * pos[k][j];
            out.push_back(project(vw, proj));
        }
        if (load || mult) {
            if (mode == 0) proj = load ? m : mul(m, proj);
            else pos = load ? m : mul(m, pos);
        }
        i += size_t(ntr::gx::entry_count(op));
    }
    return out;
}

// The exact picture of a moment: the camera and the objects in double precision.
std::vector<Pt> exact(const State& s) {
    const V3 z = normalize(s.eye - s.target), x = normalize(cross({0, 1, 0}, z)), y = cross(z, x);
    const auto proj = projection();
    std::vector<Pt> out;
    for (const Object& o : s.objects) {
        const double c = std::cos(o.heading), n = std::sin(o.heading);
        const V3 v{-o.size, 0, -o.size};
        const V3 w = V3{v.x * c + v.z * n, v.y, -v.x * n + v.z * c} + o.at - s.eye;
        const double view[4] = {dot(w, x), dot(w, y), dot(w, z), 1};
        out.push_back(project(view, proj));
    }
    return out;
}

// ---- Scenarios (VBlanks), placed at `origin` in the world

double smoothstep(double a, double b, double x) {
    const double s = std::clamp((x - a) / (b - a), 0.0, 1.0);
    return s * s * (3 - 2 * s);
}

// The engine and two cars behind it, along the heading (0: towards -z).
void add_train(State& s, V3 at, double heading) {
    const V3 back{std::sin(heading), 0, std::cos(heading)};
    for (int k = 0; k < 3; k++) s.objects.push_back({at + back * (3.2 * k), heading, 0.7});
}
// The ground: a fixed grid of small objects (drawn every scene, so the streams keep their opcodes).
void add_ground(State& s, V3 origin) {
    for (int gx = -4; gx <= 4; gx++)
        for (int gz = -4; gz <= 4; gz++) s.objects.push_back({origin + V3{gx * 12.0 + 0.5, 0, gz * 12.0 + 0.5}, 0, 0.4});
}
// A ring of posts 30 units round `at`, and nothing else: the middle of the picture empty.
void add_posts(State& s, V3 at) {
    for (int k = 0; k < 24; k++) s.objects.push_back({at + V3{std::sin(k * kPi / 12) * 30, 0, std::cos(k * kPi / 12) * 30}, 0, 0.4});
}
// The camera 14 units from the train, 22 degrees above it, at `yaw` round it; looking at the train, or `ahead` units in
// front of it.
void camera_on(State& s, V3 train, double yaw, double heading, double ahead = 0) {
    const double p = 22 * kPi / 180;
    s.target = train + V3{0, 1.5, 0} + V3{-std::sin(heading), 0, -std::cos(heading)} * ahead;
    s.eye = train + V3{0, 1.5, 0} + V3{std::cos(p) * std::sin(yaw), std::sin(p), std::cos(p) * std::cos(yaw)} * 14;
}

// The player turns the view round the train (a touch, or the right stick): 150 degrees in 1.5 s, eased, the train
// standing or going straight at `speed` units a VBlank.
Scenario turn_round(V3 origin, double speed, bool empty_middle = false) {
    return [=](double tau) {
        State s;
        const V3 train = origin + V3{0, 0, -speed * tau};
        add_train(s, train, 0);
        if (empty_middle) add_posts(s, train);
        else add_ground(s, origin);
        camera_on(s, train, 150 * kPi / 180 * smoothstep(20, 110, tau), 0, empty_middle ? 40 : 0);
        return s;
    };
}

// The train goes straight for 20 VBlanks, then round a curve of radius `r` to the right, at `speed` units a VBlank;
// the camera behind it follows its heading with a lag of `lag` VBlanks (first order).
Scenario curve(V3 origin, double speed, double r, double lag) {
    return [=](double tau) {
        State s;
        const double d0 = std::min(tau, 20.0) * speed, u = std::max(0.0, tau - 20);
        const double heading = -u * speed / r;
        const V3 train = origin + (tau <= 20 ? V3{0, 0, -d0} : V3{r - r * std::cos(heading), 0, -d0 + r * std::sin(heading)});
        add_train(s, train, heading);
        add_ground(s, origin);
        const double k = speed / r, cam = -k * (u - lag * (1 - std::exp(-u / lag)));
        camera_on(s, train, cam, heading);
        return s;
    };
}

// ---- The runtime's smooth cuts (Streams::check_cut and Streams::viewed in gx_stream.cpp, which needs melonDS)

struct SmoothCuts {
    struct Cut {
        bool on = false;
        double start = 0;
        ntr::gx::Camera from, last;
        double from_depth = 0, to_depth = 0, last_depth = 0;
    } cut;
    int started = 0;
    void check(const std::vector<Entry>& prev, const std::vector<Entry>& scene, double vblank) {
        if (!ntr::gx::camera_cut(prev, scene)) return;
        ntr::gx::Camera from, to;
        if (ntr::gx::same_place(prev, scene) < 0.15 || !ntr::gx::scene_camera(prev, from) || !ntr::gx::scene_camera(scene, to)) {
            cut.on = false;
            return;
        }
        double fd = ntr::gx::middle_depth_of(prev), td = ntr::gx::middle_depth_of(scene);
        if (std::isnan(fd)) fd = -12;
        if (std::isnan(td)) td = fd;
        if (cut.on) from = cut.last, fd = cut.last_depth;
        cut.on = true, cut.start = vblank, cut.from = from, cut.from_depth = fd, cut.to_depth = td;
        ++started;
    }
    std::vector<Entry> viewed(const std::vector<Entry>& e, double now) {
        std::vector<Entry> out = e;
        if (!cut.on) return out;
        const double s = std::clamp((now - cut.start) / 42, 0.0, 1.0);
        ntr::gx::Camera game;
        if (s >= 1 || !ntr::gx::scene_camera(e, game)) {
            cut.on = false;
            return out;
        }
        const double ease = s * s * (3 - 2 * s);
        const ntr::gx::Camera want = ntr::gx::camera_between(cut.from, cut.from_depth, game, cut.to_depth, ease);
        cut.last = want;
        cut.last_depth = cut.from_depth + (cut.to_depth - cut.from_depth) * ease;
        double rot[3][3], move[3];
        ntr::gx::view_from(game, want, rot, move);
        ntr::gx::apply_view(out, rot, move);
        return out;
    }
};

// ---- Runs

struct Frame {
    std::vector<Pt> shown, want;
};
struct Run {
    std::vector<Frame> frames;
    size_t skip = 0;  // frames left out of the measure
    int cuts = 0, transitions = 0;
};

// The game's scenes, one every 2 VBlanks, and where each scene's entries are in the one before (blend's `older`).
struct Scenes {
    std::vector<std::vector<Entry>> scene;
    std::vector<std::vector<size_t>> to_before;  // to_before[k] = entry_map(scene[k - 1], scene[k])
    explicit Scenes(const Scenario& sc) {
        for (int v = 0; v <= kVBlanks + 2; v += 2) scene.push_back(build(sc(v)));
        to_before.resize(scene.size());
        for (size_t k = 1; k < scene.size(); k++) to_before[k] = ntr::gx::entry_map(scene[k - 1], scene[k]);
    }
    // Scene k blended back towards k - 1 by (den - num) / den.
    std::vector<Entry> blend(size_t k, int num, int den, ntr::gx::Blend& r) const {
        std::vector<Entry> out = scene[k];
        r = ntr::gx::blend(scene[k - 1], scene[k], out, num, den, nullptr, k >= 2 ? &scene[k - 2] : nullptr,
                           k >= 2 ? &to_before[k - 1] : nullptr);
        return out;
    }
};

// 60 fps: at the VBlank of a new scene, the blend halfway from the one before (the moment one VBlank before it), then
// the scene itself.
Run run_60(const Scenario& sc, const Scenes& s) {
    Run run;
    SmoothCuts cuts;
    for (int vb = 0; vb < kVBlanks; vb++) {
        const size_t k = size_t(vb / 2);
        Frame f;
        f.want = exact(sc(vb - 1));
        if (vb % 2 == 0 && k >= 1) {
            cuts.check(s.scene[k - 1], s.scene[k], vb);
            ntr::gx::Blend r;
            const auto out = s.blend(k, 1, 2, r);
            run.cuts += r.cut;
            f.shown = screen(r.blended ? cuts.viewed(out, vb) : cuts.viewed(s.scene[k], vb));
        } else {
            f.shown = screen(cuts.viewed(s.scene[k], vb));
        }
        run.frames.push_back(std::move(f));
    }
    run.skip = kWarmUp;
    run.transitions = cuts.started;
    return run;
}

// Free: frames at `hz`, each blended to its moment: from the scene before the latest at the VBlank the latest came,
// to the latest a scene later (Streams::render_between); two VBlanks behind the game.
Run run_free(const Scenario& sc, const Scenes& s, double hz) {
    Run run;
    SmoothCuts cuts;
    int checked = 0;
    for (int j = 0;; j++) {
        const double at = j / hz * kVBlankHz;
        const int vb = int(at);
        if (vb >= kVBlanks) break;
        const double x = std::min(at - vb, 0.999);
        const size_t k = size_t(vb / 2);
        for (; checked <= vb; checked++)  // (at each VBlank that brought a scene)
            if (checked % 2 == 0 && checked >= 2) cuts.check(s.scene[size_t(checked / 2) - 1], s.scene[size_t(checked / 2)], checked);
        Frame f;
        f.want = exact(sc(at - 2));
        if (k >= 1) {
            const double since = double(vb % 2) + x;
            ntr::gx::Blend r;
            const auto out = s.blend(k, int(since / 2 * 4096), 4096, r);
            run.cuts += r.cut;
            f.shown = screen(!r.cut && r.blended ? cuts.viewed(out, vb + x) : cuts.viewed(s.scene[k], vb + x));
        } else {
            f.shown = screen(s.scene[k]);
        }
        run.frames.push_back(std::move(f));
    }
    run.skip = size_t(std::ceil(kWarmUp * hz / kVBlankHz));
    run.transitions = cuts.started;
    return run;
}

struct Measure {
    double error_rms = 0, jitter_rms = 0, jitter_max = 0;
};
Measure measure(const Run& run) {
    Measure m;
    double se = 0, sj = 0;
    size_t n = 0, nj = 0;
    for (size_t f = run.skip; f < run.frames.size(); f++) {
        const Frame& fr = run.frames[f];
        for (size_t i = 0; i < fr.shown.size() && i < fr.want.size(); i++) {
            if (!fr.shown[i].on() || !fr.want[i].on()) continue;
            const double ex = fr.shown[i].x - fr.want[i].x, ey = fr.shown[i].y - fr.want[i].y;
            se += ex * ex + ey * ey, ++n;
            if (f == run.skip) continue;
            const Frame& pr = run.frames[f - 1];
            if (i >= pr.shown.size() || !pr.shown[i].on() || !pr.want[i].on()) continue;
            const double j = std::hypot(ex - (pr.shown[i].x - pr.want[i].x), ey - (pr.shown[i].y - pr.want[i].y));
            sj += j * j, ++nj, m.jitter_max = std::max(m.jitter_max, j);
        }
    }
    m.error_rms = n ? std::sqrt(se / double(n)) : 0;
    m.jitter_rms = nj ? std::sqrt(sj / double(nj)) : 0;
    return m;
}

// A scenario jitters when the change of its frames' error, from one frame to the next, is over these (pixels at 1x;
// the game's own fx32 scenes are some 0.05 off the exact picture). Before the fixes the turn round the train far from
// the origin measured 3.7 rms and 24 max.
constexpr double kJitterRms = 0.25, kJitterMax = 1.5;

}  // namespace

int main() {
    struct Case {
        const char* name;
        std::function<Scenario(V3)> make;
    };
    const Case cases[] = {
        {"turning round the standing train", [](V3 o) { return turn_round(o, 0); }},
        {"turning round the moving train", [](V3 o) { return turn_round(o, 0.25); }},
        {"turning, the middle of the picture empty", [](V3 o) { return turn_round(o, 0.25, true); }},
        {"a curve, the camera following", [](V3 o) { return curve(o, 0.5, 30, 20); }},
        {"a curve at full speed (5 units a scene)", [](V3 o) { return curve(o, 2.5, 80, 20); }},
    };
    const double rates[] = {45, 50, 60, 120};
    int failures = 0;
    std::printf("jitter (pixels at 1x, the change of the error from one frame shown to the next): rms / max\n");
    std::printf("%-44s %-15s %-15s %-15s %-15s %-15s\n", "", "60 fps", "Free 45", "Free 50", "Free 60", "Free 120");
    for (const Case& c : cases) {
        std::printf("%s\n", c.name);
        for (const V3 origin : {V3{0, 0, 0}, V3{600, 0, -400}}) {
            const Scenario sc = c.make(origin);
            const Scenes scenes(sc);
            std::vector<Run> runs;
            runs.push_back(run_60(sc, scenes));
            for (double hz : rates) runs.push_back(run_free(sc, scenes, hz));
            std::printf("  %-42s", origin.x == 0 ? "near the origin" : "720 units from the origin");
            int cuts = 0, transitions = 0;
            bool bad = false;
            for (const Run& r : runs) {
                const Measure m = measure(r);
                std::printf(" %5.2f / %5.2f  ", m.jitter_rms, m.jitter_max);
                cuts += r.cuts, transitions += r.transitions;
                bad |= m.jitter_rms > kJitterRms || m.jitter_max > kJitterMax;
            }
            if (cuts || transitions) std::printf(" %d camera cuts, %d smooth-cut transitions", cuts, transitions);
            std::printf("\n");
            if (bad || cuts || transitions) {
                std::fprintf(stderr, "FAIL: %s, %s: jitters (over %.2f rms or %.2f max), or cut\n", c.name,
                             origin.x == 0 ? "near the origin" : "far from it", kJitterRms, kJitterMax);
                ++failures;
            }
        }
    }
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::puts("no jitter");
    return 0;
}
