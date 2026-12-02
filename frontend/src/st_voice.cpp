// Fan voice acting for the cutscenes (st_voice.hpp).

#include "st_voice.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace st::voice {
namespace {

constexpr char16_t kName = 0x0001;    // where the player's name goes in an indexed line
constexpr size_t kNameMax = 12;       // letters a name may have (the game allows fewer)
constexpr int kRate = 48000;          // the game's sound (main.cpp)
constexpr float kDuck = 0.55f;        // the game's sound while a line plays
constexpr float kVoiceGain = 1.0f;

struct Line {
    std::string id;
    size_t needed = 0;    // letters of the line to see before it can only be this one
    std::u16string text;  // no spaces; kName for the player's name
};

struct Box {
    std::u16string seen;   // letters drawn since the box was emptied (no spaces)
    int active = -1;       // the line playing for this box, until all of its letters are seen
};

std::mutex g_mutex;
std::atomic<uint64_t> g_letters{0};  // letters drawn so far, any box (letters_drawn)
std::filesystem::path g_dir;
std::vector<Line> g_lines;
std::unordered_map<uint32_t, Box> g_boxes;
std::vector<int16_t> g_clip;  // the playing line, 48 kHz stereo
size_t g_pos = 0;
std::vector<int16_t> g_next;      // the line that waits for the playing one's end (start)
constexpr double kWaitMax = 1.5;  // seconds left of a line that the next one waits for (more: it is cut)

// The playing line ended: the one waiting, if any, plays now.
void next_if_done() {
    if (g_pos < g_clip.size() || g_next.empty()) return;
    g_clip = std::move(g_next);
    g_next.clear();
    g_pos = 0;
}
float g_duck = 1.0f;          // the game's gain now (eased toward kDuck or 1)
bool g_debug = false;

bool is_space(char16_t c) { return c == u' ' || c == 0x00A0 || c == 0x3000 || c == u'\n' || c == u'\r'; }

std::u16string utf8_to_u16(const std::string& s) {
    std::u16string out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        size_t n = 1;
        if (c >= 0xF0) cp = c & 0x07, n = 4;
        else if (c >= 0xE0) cp = c & 0x0F, n = 3;
        else if (c >= 0xC0) cp = c & 0x1F, n = 2;
        for (size_t k = 1; k < n && i + k < s.size(); k++) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        i += n;
        if (cp < 0x10000) out.push_back(static_cast<char16_t>(cp));
    }
    return out;
}

std::string u16_to_utf8(const std::u16string& s) {
    std::string out;
    for (char16_t c : s) {
        if (c == kName) out += "{name}";
        else if (c < 0x80) out.push_back(char(c));
        else if (c < 0x800) out.push_back(char(0xC0 | (c >> 6))), out.push_back(char(0x80 | (c & 0x3F)));
        else out.push_back(char(0xE0 | (c >> 12))), out.push_back(char(0x80 | ((c >> 6) & 0x3F))), out.push_back(char(0x80 | (c & 0x3F)));
    }
    return out;
}

// How `seen` fits line `t`: ok when every letter seen so far agrees with the line (the player's name being any 1 to
// kNameMax letters); `used` = the line's letters matched, `full` when all of them were, `taken` = the letters of `seen`
// they took.
struct Fit {
    bool ok = false;
    size_t used = 0, taken = 0;
    bool full = false;
};

Fit fit(const std::u16string& t, size_t ti, const std::u16string& seen, size_t si) {
    while (ti < t.size() && si < seen.size()) {
        if (t[ti] == kName) {
            for (size_t k = 1; k <= kNameMax && si + k <= seen.size(); k++) {
                const Fit f = fit(t, ti + 1, seen, si + k);
                if (f.ok) return f;
            }
            if (seen.size() - si <= kNameMax) return {true, ti, seen.size(), false};  // (still in the name)
            return {};
        }
        if (t[ti] != seen[si]) return {};
        ti++, si++;
    }
    return {true, ti, si, ti == t.size()};
}

// Reads a WAV (16-bit PCM) into 48 kHz stereo.
bool load_wav(const std::filesystem::path& path, std::vector<int16_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::vector<char> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (d.size() < 12 || std::memcmp(d.data(), "RIFF", 4) || std::memcmp(d.data() + 8, "WAVE", 4)) return false;
    auto u16 = [&](size_t o) { uint16_t v; std::memcpy(&v, d.data() + o, 2); return v; };
    auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, d.data() + o, 4); return v; };
    int channels = 0, rate = 0, bits = 0;
    const int16_t* pcm = nullptr;
    size_t frames = 0;
    for (size_t o = 12; o + 8 <= d.size();) {
        const uint32_t size = u32(o + 4);
        if (!std::memcmp(d.data() + o, "fmt ", 4) && o + 24 <= d.size()) {
            if (u16(o + 8) != 1) return false;  // PCM only
            channels = u16(o + 10), rate = int(u32(o + 12)), bits = u16(o + 22);
        } else if (!std::memcmp(d.data() + o, "data", 4) && channels > 0) {
            const size_t bytes = std::min<size_t>(size, d.size() - (o + 8));
            pcm = reinterpret_cast<const int16_t*>(d.data() + o + 8);
            frames = bytes / (2u * size_t(channels));
            break;
        }
        o += 8 + size + (size & 1);
    }
    if (!pcm || bits != 16 || rate <= 0 || channels < 1 || channels > 2 || frames == 0) return false;
    const double step = double(rate) / kRate;
    const size_t n = size_t(double(frames) / step);
    out.resize(n * 2);
    for (size_t i = 0; i < n; i++) {
        const double at = double(i) * step;
        const size_t a = std::min(size_t(at), frames - 1), b = std::min(a + 1, frames - 1);
        const float w = float(at - double(a));
        for (int ch = 0; ch < 2; ch++) {
            const int src = channels == 2 ? ch : 0;
            const float s = float(pcm[a * channels + src]) * (1 - w) + float(pcm[b * channels + src]) * w;
            out[i * 2 + ch] = int16_t(std::clamp(s, -32768.0f, 32767.0f));
        }
    }
    return true;
}

void start(int line) {
    std::vector<int16_t> clip;
    const auto path = g_dir / (g_lines[line].id + ".wav");
    if (!load_wav(path, clip)) {
        std::fprintf(stderr, "voice: %s missing or not 16-bit PCM WAV\n", g_lines[line].id.c_str());
        return;
    }
    // The box before closed before its line ended (the game's own timing - the opening's storybook turns its pages
    // by itself - or the player): near its end, the new line waits for it rather than cut it off; else it is cut.
    const double left = double(g_clip.size() - std::min(g_pos, g_clip.size())) / 2.0 / kRate;
    if (left > 0 && left <= kWaitMax) {
        std::fprintf(stderr, "voice: %s (waits %.1f s for the line before)\n", g_lines[line].id.c_str(), left);
        g_next = std::move(clip);
        return;
    }
    if (left > 0)  // (worth knowing when recording)
        std::fprintf(stderr, "voice: %s (the line before cut at %.1f of %.1f s)\n", g_lines[line].id.c_str(),
                     g_pos / 2.0 / kRate, g_clip.size() / 2.0 / kRate);
    else
        std::fprintf(stderr, "voice: %s\n", g_lines[line].id.c_str());
    g_clip = std::move(clip);
    g_next.clear();
    g_pos = 0;
}

}  // namespace

int init(const std::filesystem::path& dir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_lines.clear();
    g_dir = dir;
    g_debug = std::getenv("ST_VOICE_DEBUG") != nullptr;
    std::ifstream f(dir / "index.txt", std::ios::binary);
    if (!f) return 0;
    std::string row;
    while (std::getline(f, row)) {
        if (!row.empty() && row.back() == '\r') row.pop_back();
        if (row.empty() || row[0] == '#') continue;
        const size_t t1 = row.find('\t'), t2 = row.find('\t', t1 + 1);
        if (t1 == std::string::npos || t2 == std::string::npos) continue;
        Line l;
        l.id = row.substr(0, t1);
        l.needed = size_t(std::atoi(row.substr(t1 + 1, t2 - t1 - 1).c_str()));
        for (char16_t c : utf8_to_u16(row.substr(t2 + 1)))
            if (!is_space(c)) l.text.push_back(c);
        if (!l.text.empty()) g_lines.push_back(std::move(l));
    }
    std::fprintf(stderr, "voice: %zu recorded lines in %s\n", g_lines.size(), dir.string().c_str());
    return int(g_lines.size());
}

bool enabled() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return !g_lines.empty();
}

uint64_t letters_drawn() { return g_letters.load(std::memory_order_relaxed); }

bool speaking() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_pos < g_clip.size() || !g_next.empty();
}

void reset() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_boxes.clear();
    g_clip.clear();
    g_next.clear();
    g_pos = 0;
}

void on_clear(uint32_t canvas) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_lines.empty()) return;
    auto it = g_boxes.find(canvas);
    if (it == g_boxes.end()) return;
    if (g_debug && !it->second.seen.empty()) std::fprintf(stderr, "voice: box %08X: %s\n", canvas, u16_to_utf8(it->second.seen).c_str());
    g_boxes.erase(it);
}

void on_char(uint32_t canvas, uint16_t codepoint) {
    g_letters.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_lines.empty() || is_space(char16_t(codepoint))) return;
    Box& box = g_boxes[canvas];
    if (box.seen.size() > 600) box.seen.clear();  // (a box that is never emptied: keep it small)
    box.seen.push_back(char16_t(codepoint));

    // The line playing for this box: once all of it has been drawn, what follows (the box's next page, drawn without
    // emptying it) may be the next line.
    if (box.active >= 0) {
        const Fit f = fit(g_lines[box.active].text, 0, box.seen, 0);
        if (!f.ok) box.active = -1;  // (not that line after all: forget it, the sound plays on)
        else if (f.full) box.seen.erase(0, f.taken), box.active = -1;
        if (box.active >= 0 || box.seen.empty()) return;
    }
    int best = -1;
    size_t best_used = 0;
    bool any = false;
    for (int pass = 0; pass < 2 && !any; pass++) {
        // Nothing recorded starts like this: the box's text is someone else's, or it was emptied in a way not seen
        // (a box cleared by area, a page skipped): start again from this letter.
        if (pass == 1) box.seen.assign(1, char16_t(codepoint));
        for (size_t i = 0; i < g_lines.size(); i++) {
            const Fit f = fit(g_lines[i].text, 0, box.seen, 0);
            if (!f.ok) continue;
            any = true;
            if (!(f.full || f.used >= g_lines[i].needed)) continue;
            if (best < 0 || f.used > best_used) best = int(i), best_used = f.used;
        }
    }
    if (best < 0) return;
    box.active = best;
    start(best);
    const Fit f = fit(g_lines[best].text, 0, box.seen, 0);
    if (f.full) box.seen.erase(0, f.taken), box.active = -1;
}

void mix(int16_t* samples, size_t frames) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_lines.empty()) return;
    const float step = 1.0f / (kRate * 0.15f);  // the music eases down or up over 150 ms
    for (size_t i = 0; i < frames; i++) {
        next_if_done();
        const bool playing = g_pos < g_clip.size();
        g_duck += playing ? std::max(-step, kDuck - g_duck) : std::min(step, 1.0f - g_duck);
        for (int ch = 0; ch < 2; ch++) {
            float s = float(samples[i * 2 + ch]) * g_duck;
            if (playing) s += float(g_clip[g_pos + ch]) * kVoiceGain;
            samples[i * 2 + ch] = int16_t(std::clamp(s, -32768.0f, 32767.0f));
        }
        if (playing) g_pos += 2;
    }
}

void skip(size_t frames) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pos = std::min(g_clip.size(), g_pos + frames * 2);
    next_if_done();
}

}  // namespace st::voice
