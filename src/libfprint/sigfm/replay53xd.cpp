// Offline replay of a raw capture session through the goodixtls53xd
// recognition pipeline: reference = fresh base + 0x1BB7, best of the frames
// of each touch (by quality), sigfm preprocessing + matcher, accept rule
// (best >= 970, or 3 templates >= 900), optional template learning.
//
// Usage: sigfm-replay53xd <session dir> [learn]
//
// Session layout (16-bit PGM, 64x80):
//   <set>-NN-<j>-dachXXX.pgm   finger frames of touch NN (j = 0, 1, ...)
//   <set>-NN-base.pgm          base taken just before that touch (optional)
//   base.pgm                   fallback base for touches without their own
// ("fond" is accepted in place of "base" in file names.)
// Touches whose <set> starts with "enrol" become the templates; every other
// set (e.g. "genuine", "impostor") is matched against them.
// Env CROP overrides the border crop (default 6, as in the driver).

#include "sigfm.h"

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr int W = 64, H = 80, OFFSET_HV = 0x1BB7;
static int CROP = getenv("CROP") ? atoi(getenv("CROP")) : 6;  /* = driver */

bool read_pgm16(const std::string& path, std::vector<float>& out)
{
    std::ifstream f(path, std::ios::binary);
    std::string magic;
    int w, h, maxval;
    if (!(f >> magic >> w >> h >> maxval) || magic != "P5" || w != W || h != H)
        return false;
    f.get();
    std::vector<unsigned char> b(W * H * 2);
    f.read(reinterpret_cast<char*>(b.data()), b.size());
    out.resize(W * H);
    for (int i = 0; i < W * H; i++)
        out[i] = static_cast<float>(b[2 * i] << 8 | b[2 * i + 1]);
    return true;
}

struct Pose {
    SigfmImgInfo* info = nullptr;
    int quality = 0;
};

// Preprocess a finger frame (HV mode) against the base of its touch.
Pose prepare(const std::vector<float>& img, const std::vector<float>& base)
{
    std::vector<float> res(W * H);
    for (int i = 0; i < W * H; i++)
        res[i] = img[i] - (base[i] + OFFSET_HV);
    std::vector<SigfmPix> u8((W - 2 * CROP) * (H - 2 * CROP));
    Pose p;
    p.quality = sigfm_preprocess_residual(res.data(), W, H, CROP, u8.data());
    p.info = sigfm_extract(u8.data(), W - 2 * CROP, H - 2 * CROP);
    return p;
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <session dir> [learn]\n", argv[0]);
        return 2;
    }
    const std::string dir = argv[1];
    const bool learn = argc > 2 && (!std::strcmp(argv[2], "learn") || !std::strcmp(argv[2], "etude"));

    std::map<std::string, std::vector<std::string>> images;
    for (const auto& e : fs::directory_iterator(dir)) {
        const std::string n = e.path().filename();
        const auto p = n.find("-dach");
        if (p == std::string::npos)
            continue;
        images[n.substr(0, p - 2)].push_back(e.path());
    }
    std::vector<float> base_global;
    if (!read_pgm16(dir + "/base.pgm", base_global))
        read_pgm16(dir + "/fond.pgm", base_global);

    std::map<std::string, Pose> poses;
    for (auto& [key, files] : images) {
        std::vector<float> base;
        if (!read_pgm16(dir + "/" + key + "-base.pgm", base) &&
            !read_pgm16(dir + "/" + key + "-fond.pgm", base))
            base = base_global;
        Pose best;
        for (const auto& f : files) {
            std::vector<float> img;
            if (!read_pgm16(f, img))
                continue;
            Pose p = prepare(img, base);
            if (!best.info || p.quality > best.quality)
                std::swap(best, p);
            if (p.info)
                sigfm_free_info(p.info);
        }
        poses[key] = best;
    }

    std::vector<SigfmImgInfo*> templates;
    std::vector<std::string> sets;
    for (auto& [key, p] : poses) {
        const std::string set = key.substr(0, key.rfind('-'));
        if (key.rfind("enrol", 0) == 0)
            templates.push_back(p.info);
        else if (std::find(sets.begin(), sets.end(), set) == sets.end())
            sets.push_back(set);
    }
    std::printf("%zu enroll touches\n", templates.size());

    for (const std::string& set : sets) {
        int ok = 0, n = 0;
        for (auto& [key, p] : poses) {
            if (key.substr(0, key.rfind('-')) != set)
                continue;
            n++;
            std::vector<int> s(templates.size());
            sigfm_match_many(templates.data(), templates.size(), p.info, s.data());
            std::sort(s.rbegin(), s.rend());
            const int chain = std::count_if(s.begin(), s.end(), [](int x) { return x >= 900; });
            const bool accepted = (!s.empty() && s[0] >= 970) || chain >= 3;
            const bool learned = learn && !s.empty() && s[0] >= 970 && chain >= 2 && s[0] < 995;
            ok += accepted;
            std::printf("%-12s q=%3d best=%4d chain=%d %s%s\n", key.c_str(), p.quality,
                        s.empty() ? 0 : s[0], chain, accepted ? "ACCEPTED" : "",
                        learned ? " +learned" : "");
            if (learned)
                templates.push_back(sigfm_copy_info(p.info));
        }
        std::printf("== %s: %d/%d accepted (templates: %zu)\n", set.c_str(), ok, n, templates.size());
    }
    return 0;
}
