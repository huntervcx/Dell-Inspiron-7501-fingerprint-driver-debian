// Unit tests for the sigfm matcher (synthetic images only: no fingerprint
// data is used anywhere in the test suite).
//
// Meant to be run under ASan/UBSan: see docs/TESTING.md.

#include "sigfm/sigfm.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

static int g_failures;
static int g_checks;

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failures++;                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,      \
                         __LINE__, #cond);                                   \
        }                                                                    \
    } while (0)

#define CHECK_MSG(cond, ...)                                                 \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failures++;                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s: ", __FILE__,      \
                         __LINE__, #cond);                                   \
            std::fprintf(stderr, __VA_ARGS__);                               \
            std::fputc('\n', stderr);                                        \
        }                                                                    \
    } while (0)

// Small deterministic PRNG (the test must not depend on libc rand()).
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
    uint32_t next()
    {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<uint32_t>(s >> 16);
    }
    double uniform() { return (next() & 0xffffff) / 16777216.0; }
};

constexpr double kPi = 3.14159265358979323846;

// Synthetic "finger": curved ridges of period ~9.5 px. The ridge phase is a
// smooth random field (two low-frequency warps) so that the image has no
// translation/rotation ambiguity, which pure parallel stripes would have.
// `seed` selects the pattern; (angle, dx, dy) move the sampling grid, i.e.
// the same pattern seen through a rotated / shifted window.
static std::vector<SigfmPix> ridges(int w, int h, unsigned seed, double angle_deg = 0,
                                    double dx = 0, double dy = 0, double warp_scale = 1.0,
                                    double period = 9.5)
{
    Rng r(seed);
    const double a0 = r.uniform() * kPi;
    const double fx1 = (r.uniform() - 0.5) * 0.06, fy1 = (r.uniform() - 0.5) * 0.06;
    const double fx2 = (r.uniform() - 0.5) * 0.11, fy2 = (r.uniform() - 0.5) * 0.11;
    const double p1 = r.uniform() * 2 * kPi, p2 = r.uniform() * 2 * kPi;
    const double c = std::cos(angle_deg * kPi / 180), s = std::sin(angle_deg * kPi / 180);
    std::vector<SigfmPix> out(static_cast<size_t>(w) * h);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            // window coordinates -> pattern coordinates
            const double u = (x - w / 2.0) * c - (y - h / 2.0) * s + w / 2.0 + dx;
            const double v = (x - w / 2.0) * s + (y - h / 2.0) * c + h / 2.0 + dy;
            const double warp = warp_scale * (2.6 * std::sin(fx1 * u * 20 + fy1 * v * 20 + p1) +
                                1.6 * std::sin(fx2 * u * 20 + fy2 * v * 20 + p2));
            const double ph = 2 * kPi * (u * std::cos(a0) + v * std::sin(a0)) / period + warp;
            out[static_cast<size_t>(y) * w + x] =
                static_cast<SigfmPix>(std::lround(127.5 + 110 * std::sin(ph)));
        }
    }
    return out;
}

static std::vector<SigfmPix> noise(int w, int h, unsigned seed)
{
    Rng r(seed);
    std::vector<SigfmPix> out(static_cast<size_t>(w) * h);
    for (auto& p : out)
        p = static_cast<SigfmPix>(r.next() & 0xff);
    return out;
}

constexpr int W = 52, H = 68; // size of a preprocessed 53xd capture

static SigfmImgInfo* extract(const std::vector<SigfmPix>& v, int w = W, int h = H)
{
    return sigfm_extract(v.data(), w, h);
}

static void test_self_match()
{
    auto a = ridges(W, H, 1);
    SigfmImgInfo* i = extract(a);
    CHECK(i != nullptr);
    if (!i)
        return;
    const int s = sigfm_match_score(i, i);
    CHECK_MSG(s >= 900, "self score %d", s);
    sigfm_free_info(i);
}

static void test_shift_rotation_match()
{
    auto base = ridges(W, H, 2);
    SigfmImgInfo* b = extract(base);
    struct { double deg, dx, dy; } cases[] = {{0, 4, 0}, {0, 0, -5}, {6, 0, 0}, {-9, 3, 2}};
    for (auto& c : cases) {
        auto moved = ridges(W, H, 2, c.deg, c.dx, c.dy);
        SigfmImgInfo* m = extract(moved);
        const int s = sigfm_match_score(m, b);
        CHECK_MSG(s >= 700, "rot %.0f shift (%.0f,%.0f): score %d", c.deg, c.dx, c.dy, s);
        sigfm_free_info(m);
    }
    sigfm_free_info(b);
}

static void test_unrelated_rejected()
{
    auto base = ridges(W, H, 3);
    SigfmImgInfo* b = extract(base);
    for (unsigned seed = 100; seed < 106; seed++) {
        auto other = ridges(W, H, seed);
        SigfmImgInfo* o = extract(other);
        const int s = sigfm_match_score(o, b);
        // A decision needs >= 900 on several templates (or >= 970): an
        // unrelated pattern must stay far below.
        CHECK_MSG(s < 500, "unrelated ridges seed %u: score %d", seed, s);
        sigfm_free_info(o);
    }
    for (unsigned seed = 1; seed < 4; seed++) {
        auto n = noise(W, H, seed);
        SigfmImgInfo* o = extract(n);
        const int s = sigfm_match_score(o, b);
        CHECK_MSG(s < 300, "noise seed %u: score %d", seed, s);
        sigfm_free_info(o);
    }
    sigfm_free_info(b);
}

static void test_serialization()
{
    auto a = ridges(W, H, 4);
    SigfmImgInfo* i = extract(a);
    int len = 0;
    unsigned char* raw = sigfm_serialize_binary(i, &len);
    CHECK(raw != nullptr);
    CHECK(len > W * H);
    SigfmImgInfo* j = sigfm_deserialize_binary(raw, len);
    CHECK(j != nullptr);
    if (j) {
        CHECK(sigfm_keypoints_count(i) == sigfm_keypoints_count(j));
        int len2 = 0;
        unsigned char* raw2 = sigfm_serialize_binary(j, &len2);
        CHECK(len2 == len);
        CHECK(len2 == len && std::memcmp(raw, raw2, len) == 0);
        std::free(raw2);
        CHECK(sigfm_match_score(i, j) == sigfm_match_score(i, i));
        sigfm_free_info(j);
    }
    SigfmImgInfo* c = sigfm_copy_info(i);
    CHECK(c != nullptr);
    if (c) {
        CHECK(sigfm_match_score(c, i) == sigfm_match_score(i, i));
        sigfm_free_info(c);
    }
    std::free(raw);
    sigfm_free_info(i);
}

// Garbage / truncated serialized data must be rejected, not crash or read
// out of bounds (the learned-pose store is read back from disk).
static void test_deserialize_garbage()
{
    auto a = ridges(W, H, 5);
    SigfmImgInfo* i = extract(a);
    int len = 0;
    unsigned char* raw = sigfm_serialize_binary(i, &len);

    CHECK(sigfm_deserialize_binary(raw, 0) == nullptr);
    for (int cut : {1, 3, 4, 8, 11, 12, 13, 100, len / 2, len - 5, len - 4, len - 1}) {
        if (cut >= len)
            continue;
        SigfmImgInfo* t = sigfm_deserialize_binary(raw, cut);
        CHECK_MSG(t == nullptr, "truncated to %d of %d bytes accepted", cut, len);
        sigfm_free_info(t);
    }

    // Corrupt the header (type, rows, cols) in various ways.
    struct { int type, rows, cols; } bad[] = {
        {5, -1, 10}, {5, 10, -1}, {5, 0, 0}, {5, 1 << 30, 1 << 30}, {5, 65535, 65535},
        {1234567, 10, 10}, {-1, 10, 10}, {0, 52, 68}, {5, 52, 69}, {5, 53, 68},
    };
    for (auto& b : bad) {
        std::vector<unsigned char> m(raw, raw + len);
        std::memcpy(&m[0], &b.type, 4);
        std::memcpy(&m[4], &b.rows, 4);
        std::memcpy(&m[8], &b.cols, 4);
        SigfmImgInfo* t = sigfm_deserialize_binary(m.data(), static_cast<int>(m.size()));
        CHECK_MSG(t == nullptr, "bad header type=%d rows=%d cols=%d accepted", b.type, b.rows, b.cols);
        sigfm_free_info(t);
    }

    // Random bytes.
    Rng r(77);
    for (int k = 0; k < 200; k++) {
        std::vector<unsigned char> m(r.next() % 600);
        for (auto& c : m)
            c = static_cast<unsigned char>(r.next());
        SigfmImgInfo* t = sigfm_deserialize_binary(m.data(), static_cast<int>(m.size()));
        sigfm_free_info(t); // either nullptr or a valid object: must not crash
    }
    std::free(raw);
    sigfm_free_info(i);
}

static void test_match_many()
{
    const int n = 5;
    std::vector<SigfmImgInfo*> tpl;
    for (int k = 0; k < n; k++) {
        // some similar to the probe, some not
        auto img = (k % 2 == 0) ? ridges(W, H, 6, 0, 2.0 * k, 0) : ridges(W, H, 200 + k);
        tpl.push_back(extract(img));
    }
    auto probe = ridges(W, H, 6, 3, 1, 1);
    SigfmImgInfo* p = extract(probe);

    int scores[n];
    sigfm_match_many(tpl.data(), n, p, scores);
    for (int k = 0; k < n; k++) {
        const int one = sigfm_match_score(tpl[k], p);
        const int rev = sigfm_match_score(p, tpl[k]);
        CHECK_MSG(scores[k] == one, "match_many[%d]=%d, match_score(tpl,probe)=%d", k, scores[k], one);
        CHECK_MSG(scores[k] == rev, "match_many[%d]=%d, match_score(probe,tpl)=%d", k, scores[k], rev);
    }
    CHECK(scores[0] >= 600);

    // n == 0 must be a no-op
    sigfm_match_many(tpl.data(), 0, p, scores);

    // Mixed sizes: match_many must not crash on templates of another size
    auto small = ridges(20, 20, 9);
    SigfmImgInfo* sm = extract(small, 20, 20);
    SigfmImgInfo* mixed[] = {tpl[0], sm};
    int ms[2];
    sigfm_match_many(mixed, 2, p, ms);
    CHECK(ms[0] == scores[0]);
    CHECK(ms[1] <= 1000);

    sigfm_free_info(sm);
    sigfm_free_info(p);
    for (auto* t : tpl)
        sigfm_free_info(t);
}

// Degenerate inputs: no crash, no UB; the result is "no match" or an error.
static void test_degenerate()
{
    std::vector<SigfmPix> zero(W * H, 0), flat(W * H, 128), full(W * H, 255);
    for (auto* v : {&zero, &flat, &full}) {
        SigfmImgInfo* i = extract(*v);
        CHECK(i != nullptr);
        if (!i)
            continue;
        CHECK(sigfm_keypoints_count(i) == 0);
        auto ok = ridges(W, H, 7);
        SigfmImgInfo* o = extract(ok);
        const int s = sigfm_match_score(i, o);
        CHECK_MSG(s <= 100, "constant image scored %d", s);
        CHECK(sigfm_match_score(o, i) <= 100);
        CHECK(sigfm_match_score(i, i) <= 100);
        sigfm_free_info(o);
        sigfm_free_info(i);
    }

    // Tiny sizes (smaller than a matching block, a Gaussian kernel or a
    // Sobel window).
    for (int w : {1, 2, 3, 5, 8, 20}) {
        for (int h : {1, 2, 3, 5, 8, 20}) {
            auto img = ridges(w, h, 8);
            SigfmImgInfo* i = sigfm_extract(img.data(), w, h);
            if (!i)
                continue;
            SigfmImgInfo* big = extract(ridges(W, H, 8));
            (void) sigfm_match_score(i, big);
            (void) sigfm_match_score(big, i);
            (void) sigfm_match_score(i, i);
            int n = 0;
            free(sigfm_serialize_binary(i, &n));
            sigfm_free_info(big);
            sigfm_free_info(i);
        }
    }

    // Invalid arguments
    for (auto wh : {std::make_pair(0, 0), std::make_pair(-3, 5), std::make_pair(5, -3)}) {
        // either refused or an empty/unusable info; never a crash
        SigfmImgInfo* e = sigfm_extract(zero.data(), wh.first, wh.second);
        if (e) {
            CHECK(sigfm_match_score(e, e) <= 0);
            int n = 0;
            std::free(sigfm_serialize_binary(e, &n));
        }
        sigfm_free_info(e);
    }
    CHECK(sigfm_match_score(nullptr, nullptr) < 0);
    SigfmImgInfo* i = extract(ridges(W, H, 9));
    CHECK(sigfm_match_score(i, nullptr) < 0);
    CHECK(sigfm_match_score(nullptr, i) < 0);
    sigfm_free_info(i);
    sigfm_free_info(nullptr);
}

static void test_quality()
{
    // ridges: reasonable quality; flat: 0; noise: low
    auto r = ridges(W, H, 10, 0, 0, 0, 0.0); // plain stripes
    const int qr = sigfm_quality_8u(r.data(), W, H);
    CHECK_MSG(qr >= 30 && qr <= 100, "ridge quality %d", qr);
    std::vector<SigfmPix> flat(W * H, 90);
    CHECK(sigfm_quality_8u(flat.data(), W, H) == 0);
    auto n = noise(W, H, 5);
    const int qn = sigfm_quality_8u(n.data(), W, H);
    CHECK_MSG(qn >= 0 && qn <= 100 && qn < qr, "noise quality %d vs ridges %d", qn, qr);
}

static void test_clahe()
{
    auto r = ridges(W, H, 11);
    sigfm_clahe_8u(r.data(), W, H);
    std::vector<SigfmPix> flat(W * H, 7);
    sigfm_clahe_8u(flat.data(), W, H);
    std::vector<SigfmPix> tiny(3 * 3, 7);
    sigfm_clahe_8u(tiny.data(), 3, 3);
}

// Raw sensor residual (float, 64x80) -> 8-bit image (52x68, crop 6).
static void test_preprocess()
{
    const int w = 64, h = 80, crop = 6, ow = w - 2 * crop, oh = h - 2 * crop;
    // ridges as a residual: zero mean, +-300 counts
    auto img = ridges(w, h, 12);
    std::vector<float> res(w * h);
    for (int i = 0; i < w * h; i++)
        res[i] = (img[i] - 127.5f) * 2.5f;
    std::vector<SigfmPix> out(ow * oh, 0xCD);
    const int q = sigfm_preprocess_residual(res.data(), w, h, crop, out.data());
    CHECK_MSG(q > 0 && q <= 100, "ridge residual quality %d", q);

    // The output must be fully written and not constant.
    int mn = 255, mx = 0;
    for (auto p : out) {
        mn = std::min<int>(mn, p);
        mx = std::max<int>(mx, p);
    }
    CHECK(mx - mn > 100);

    // The preprocessed image matches a shifted capture of the same pattern
    // and not another pattern.
    auto img2 = ridges(w, h, 12, 0, 3, 2);
    std::vector<float> res2(w * h);
    for (int i = 0; i < w * h; i++)
        res2[i] = (img2[i] - 127.5f) * 2.5f;
    std::vector<SigfmPix> out2(ow * oh);
    CHECK(sigfm_preprocess_residual(res2.data(), w, h, crop, out2.data()) > 0);
    auto img3 = ridges(w, h, 13);
    std::vector<float> res3(w * h);
    for (int i = 0; i < w * h; i++)
        res3[i] = (img3[i] - 127.5f) * 2.5f;
    std::vector<SigfmPix> out3(ow * oh);
    sigfm_preprocess_residual(res3.data(), w, h, crop, out3.data());
    SigfmImgInfo *a = sigfm_extract(out.data(), ow, oh), *b = sigfm_extract(out2.data(), ow, oh),
                 *c = sigfm_extract(out3.data(), ow, oh);
    const int same = sigfm_match_score(a, b), diff = sigfm_match_score(a, c);
    CHECK_MSG(same >= 600, "same pattern after preprocessing: %d", same);
    CHECK_MSG(diff < 500, "other pattern after preprocessing: %d", diff);
    sigfm_free_info(a);
    sigfm_free_info(b);
    sigfm_free_info(c);

    // Degenerate residuals: zeros, constant, huge, NaN, Inf. Output buffer
    // must stay in bounds (canary after the buffer).
    struct { const char* name; float v; } fills[] = {
        {"zero", 0}, {"const", 123.f}, {"huge", 3e38f}, {"nan", NAN}, {"inf", INFINITY},
    };
    for (auto& f : fills) {
        std::vector<float> d(w * h, f.v);
        std::vector<SigfmPix> o(ow * oh + 16, 0xA5);
        const int qq = sigfm_preprocess_residual(d.data(), w, h, crop, o.data());
        CHECK_MSG(qq >= 0 && qq <= 100, "%s residual: quality %d", f.name, qq);
        bool canary = true;
        for (int k = 0; k < 16; k++)
            canary &= o[ow * oh + k] == 0xA5;
        CHECK_MSG(canary, "%s residual: wrote past the output buffer", f.name);
    }

    // Crop too large for the image: rejected with quality 0, nothing written.
    {
        std::vector<float> d(10 * 10, 1.f);
        std::vector<SigfmPix> o(64, 0xA5);
        CHECK(sigfm_preprocess_residual(d.data(), 10, 10, 5, o.data()) == 0);
        CHECK(sigfm_preprocess_residual(d.data(), 10, 10, 1, o.data()) >= 0);
    }
    // Sizes smaller than the filter kernels
    for (int s : {1, 2, 4, 9, 16}) {
        std::vector<float> d(s * s);
        for (int i = 0; i < s * s; i++)
            d[i] = static_cast<float>(i % 7) - 3;
        std::vector<SigfmPix> o(s * s);
        const int qq = sigfm_preprocess_residual(d.data(), s, s, 0, o.data());
        CHECK(qq >= 0 && qq <= 100);
    }
}

int main()
{
    test_self_match();
    test_shift_rotation_match();
    test_unrelated_rejected();
    test_serialization();
    test_deserialize_garbage();
    test_match_many();
    test_degenerate();
    test_quality();
    test_clahe();
    test_preprocess();
    std::printf("test-sigfm: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
