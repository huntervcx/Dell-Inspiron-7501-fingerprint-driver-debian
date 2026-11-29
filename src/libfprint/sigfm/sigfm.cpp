// SIGFM algorithm for libfprint

// Copyright (C) 2022 Matthieu CHARETTE <matthieu.charette@gmail.com>
// Copyright (c) 2022 Natasha England-Elbro <ashenglandelbro@protonmail.com>
// Copyright (c) 2022 Timur Mangliev <tigrmango@gmail.com>

// This library is free software; you can redistribute it and/or
// modify it under the terms of the GNU Lesser General Public
// License as published by the Free Software Foundation; either
// version 2.1 of the License, or (at your option) any later version.

// This library is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
// Lesser General Public License for more details.

// You should have received a copy of the GNU Lesser General Public
// License along with this library; if not, write to the Free Software
// Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
//

// ---------------------------------------------------------------------------
// Matching by aligned correlation + elastic verification.
//
// The original implementation (SIFT keypoints + angle agreement) does not
// separate fingers on a 3.4 x 4.2 mm sensor: descriptors of a texture of
// almost parallel ridges all look alike (measured mean matches: genuine 3.8,
// impostor 2.1, no separation).
//
// The approach used here, validated offline:
//   1. MASKED normalised cross-correlation (Padfield's formulation): each
//      shift is normalised over its own overlap area, so partial overlaps
//      are comparable;
//   2. keep the TOP-K distinct alignments instead of the single best one: on
//      a ridge texture the highest peak is often a chance alignment with a
//      small overlap, the right one is slightly lower;
//   3. each candidate is verified ELASTICALLY: skin deforms between touches
//      (a real 5 px displacement drops rigid correlation from 0.999 to
//      0.69), so each block re-aligns locally and the resulting displacement
//      field must be explained by an affine model. An impostor yields
//      uncorrelated displacements that no affine model explains.
//
// Scores are 1000 x the elastic index; impostors almost always score 0.
// ---------------------------------------------------------------------------

#include "sigfm.h"
#include "binary.hpp"
#include "img-info.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include <opencv2/opencv.hpp>

namespace bin {

template<>
struct serializer<SigfmImgInfo> : public std::true_type {
    static void serialize(const SigfmImgInfo& info, stream& out)
    {
        out << info.img << info.quality;
    }
};

template<>
struct deserializer<SigfmImgInfo> : public std::true_type {
    static SigfmImgInfo deserialize(stream& in)
    {
        SigfmImgInfo info;
        in >> info.img >> info.quality;
        return info;
    }
};
} // namespace bin

namespace {

// --- tuning, all from offline measurements -------------------------------
// +-18 deg: same recognitions and same worst impostor as +-24 deg on the
// reference sessions, 20 % faster.
constexpr double kDegMax = 18.0;   // explored rotation, degrees
constexpr double kDegStep = 3.0;
constexpr double kMinOverlap = 0.30; // minimal overlap for a shift to be
                                     // evaluated at all
constexpr double kMinFrac = 0.45;    // ... and to be verified
constexpr int kTopK = 8;             // alignment candidates verified
constexpr int kNms = 8;              // suppression radius between candidates
constexpr int kBlock = 20;           // elastic block size
constexpr int kStride = 6;
constexpr int kSearch = 6;           // local search range of a block, px
constexpr double kFieldTol = 2.5;    // tolerated deviation from affine model, px
constexpr double kStrictMeanAtMin = 0.93;
constexpr int kMinBlocks = 8;   // a chance alignment never locks more than
                                // 6 blocks: going from 6 to 8 dropped the
                                // worst impostor from 0.644 to 0.000

// Ridge frequency band: period 6 to 14 px (measured ~9-10 px).
constexpr double kRidgeMinPeriod = 6.0;
constexpr double kRidgeMaxPeriod = 14.0;
constexpr double kBandMin = 0.30;    // minimal energy in that band (0.35
                                     // rejected 13/39 real captures; matches
                                     // exist from 0.36 and impostors stay at
                                     // 0 without any filter)
constexpr int kQualityMin = 45;      // minimal coherence x100

struct Candidate {
    double peak = 0;
    double deg = 0;
    int dy = 0, dx = 0;
    double frac = 0;
};

struct Elastic {
    double block_mean = 0;
    double field = 0;
    double elastic = 0;
    int n = 0;
};

// The correlation stage works in DOUBLE: candidate selection depends on tiny
// differences between peaks, and in single precision the ranking diverges
// from the offline reference (206/210 identical pairs in single, 210/210 in
// double). Block matching stays in single precision, like the reference,
// which uses cv::matchTemplate on 32-bit floats.
cv::Mat forward_dft(const cv::Mat& m, cv::Size s)
{
    cv::Mat padded = cv::Mat::zeros(s, CV_64F);
    cv::Mat src = m;
    if (src.type() != CV_64F)
        m.convertTo(src, CV_64F);
    src.copyTo(padded(cv::Rect(0, 0, m.cols, m.rows)));
    cv::Mat spec;
    cv::dft(padded, spec, cv::DFT_COMPLEX_OUTPUT);
    return spec;
}

// out[dy, dx] = sum_{y,x} a[y,x] * b[y-dy, x-dx], wrapped on s.
cv::Mat xcorr(const cv::Mat& fa, const cv::Mat& fb)
{
    cv::Mat prod, out;
    cv::mulSpectrums(fa, fb, prod, 0, true); // fa * conj(fb)
    cv::idft(prod, out, cv::DFT_SCALE | cv::DFT_REAL_OUTPUT);
    return out;
}

// Unroll the circular correlation into a map indexed by shift:
// out(jj, ii) is dy = jj - (hB-1), dx = ii - (wB-1).
cv::Mat unwrap(const cv::Mat& raw, int hA, int wA, int hB, int wB)
{
    const int H = hA + hB - 1, W = wA + wB - 1;
    const int s0 = raw.rows, s1 = raw.cols;
    cv::Mat out(H, W, CV_64F);
    for (int jj = 0; jj < H; ++jj) {
        const int dy = jj - (hB - 1);
        const int r = ((dy % s0) + s0) % s0;
        const double* src = raw.ptr<double>(r);
        double* dst = out.ptr<double>(jj);
        for (int ii = 0; ii < W; ++ii) {
            const int dx = ii - (wB - 1);
            dst[ii] = src[((dx % s1) + s1) % s1];
        }
    }
    return out;
}

void rotate_img(const cv::Mat& img, const cv::Mat& mask, double deg,
                cv::Mat& out_img, cv::Mat& out_mask)
{
    if (deg == 0.0) {
        out_img = img;
        out_mask = mask;
        return;
    }
    const cv::Point2f c(img.cols / 2.0f - 0.5f, img.rows / 2.0f - 0.5f);
    const cv::Mat M = cv::getRotationMatrix2D(c, deg, 1.0);
    cv::warpAffine(img, out_img, M, img.size(), cv::INTER_LINEAR,
                   cv::BORDER_CONSTANT, cv::Scalar(0));
    cv::warpAffine(mask, out_mask, M, mask.size(), cv::INTER_NEAREST,
                   cv::BORDER_CONSTANT, cv::Scalar(0));
}

// Masked normalised correlation: each shift is normalised over ITS overlap
// area. Otherwise a small-overlap shift is not comparable to a large one.
void masked_ncc(const cv::Mat& A, const cv::Mat& MA, const cv::Mat& B,
                const cv::Mat& MB, const cv::Mat& fAM, const cv::Mat& fA2M,
                const cv::Mat& fMA, cv::Size s, double full, cv::Mat& ncc,
                cv::Mat& N)
{
    cv::Mat B64, MB64;
    B.convertTo(B64, CV_64F);
    MB.convertTo(MB64, CV_64F);
    cv::Mat BM = B64.mul(MB64);
    cv::Mat fBM = forward_dft(BM, s);
    cv::Mat fB2M = forward_dft(BM.mul(B64), s);
    cv::Mat fMB = forward_dft(MB64, s);

    const int hA = A.rows, wA = A.cols, hB = B.rows, wB = B.cols;
    cv::Mat SAB = unwrap(xcorr(fAM, fBM), hA, wA, hB, wB);
    cv::Mat SA = unwrap(xcorr(fAM, fMB), hA, wA, hB, wB);
    cv::Mat SB = unwrap(xcorr(fMA, fBM), hA, wA, hB, wB);
    cv::Mat SAA = unwrap(xcorr(fA2M, fMB), hA, wA, hB, wB);
    cv::Mat SBB = unwrap(xcorr(fMA, fB2M), hA, wA, hB, wB);
    N = unwrap(xcorr(fMA, fMB), hA, wA, hB, wB);

    ncc.create(N.size(), CV_64F);
    const double floor_n = kMinOverlap * full;
    for (int j = 0; j < N.rows; ++j) {
        const double* pn = N.ptr<double>(j);
        const double* pab = SAB.ptr<double>(j);
        const double* pa = SA.ptr<double>(j);
        const double* pb = SB.ptr<double>(j);
        const double* paa = SAA.ptr<double>(j);
        const double* pbb = SBB.ptr<double>(j);
        double* po = ncc.ptr<double>(j);
        for (int i = 0; i < N.cols; ++i) {
            const double n = std::max<double>(pn[i], 1e-6);
            if (pn[i] < floor_n) {
                po[i] = -1.0;
                continue;
            }
            const double num = pab[i] - pa[i] * pb[i] / n;
            const double dA = std::max(paa[i] - pa[i] * pa[i] / n, 0.0);
            const double dB = std::max(pbb[i] - pb[i] * pb[i] / n, 0.0);
            const double den = std::sqrt(dA * dB);
            po[i] = den > 1e-9 ? num / den : 0.0;
        }
    }
}

std::vector<Candidate> match_topk(const cv::Mat& A, const cv::Mat& MA,
                                  const cv::Mat& B, const cv::Mat& MB)
{
    const int hA = A.rows, wA = A.cols, hB = B.rows, wB = B.cols;
    const cv::Size s(cv::getOptimalDFTSize(wA + wB),
                     cv::getOptimalDFTSize(hA + hB));
    const double full = std::min(cv::sum(MA)[0], cv::sum(MB)[0]);

    // Side A does not rotate: its transforms are computed once.
    cv::Mat A64, MA64;
    A.convertTo(A64, CV_64F);
    MA.convertTo(MA64, CV_64F);
    cv::Mat AM = A64.mul(MA64);
    cv::Mat fAM = forward_dft(AM, s);
    cv::Mat fA2M = forward_dft(AM.mul(A64), s);
    cv::Mat fMA = forward_dft(MA64, s);

    std::vector<cv::Mat> cube, counts;
    std::vector<double> degrees;
    for (double deg = -kDegMax; deg <= kDegMax + 1e-9; deg += kDegStep) {
        cv::Mat Br, Mr, ncc, N;
        rotate_img(B, MB, deg, Br, Mr);
        masked_ncc(A, MA, Br, Mr, fAM, fA2M, fMA, s, full, ncc, N);
        cube.push_back(ncc);
        counts.push_back(N);
        degrees.push_back(deg);
    }

    std::vector<cv::Mat> work;
    for (const auto& m : cube)
        work.push_back(m.clone());

    std::vector<Candidate> out;
    for (int it = 0; it < kTopK; ++it) {
        double best = -1e18;
        int bk = -1, bj = 0, bi = 0;
        for (std::size_t k = 0; k < work.size(); ++k) {
            double mx;
            cv::Point loc;
            cv::minMaxLoc(work[k], nullptr, &mx, nullptr, &loc);
            if (mx > best) {
                best = mx;
                bk = static_cast<int>(k);
                bj = loc.y;
                bi = loc.x;
            }
        }
        if (bk < 0 || best <= -1.0)
            break;
        Candidate c;
        c.peak = best;
        c.deg = degrees[bk];
        c.dy = bj - (hB - 1);
        c.dx = bi - (wB - 1);
        c.frac = counts[bk].at<double>(bj, bi) / full;
        out.push_back(c);

        const int y0 = std::max(0, bj - kNms);
        const int y1 = std::min(work[bk].rows - 1, bj + kNms);
        const int x0 = std::max(0, bi - kNms);
        const int x1 = std::min(work[bk].cols - 1, bi + kNms);
        const cv::Rect roi(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
        for (auto& m : work)
            m(roi).setTo(-1e9);
    }
    return out;
}

// Bring B into A's frame using the given rigid alignment.
void warp_onto(const cv::Mat& A, const cv::Mat& B, const cv::Mat& MB,
               const Candidate& c, cv::Mat& out, cv::Mat& msk)
{
    cv::Mat Br, Mr;
    rotate_img(B, MB, c.deg, Br, Mr);
    out = cv::Mat::zeros(A.size(), CV_32F);
    msk = cv::Mat::zeros(A.size(), CV_32F);
    const int h = A.rows, w = A.cols;
    const int ys0 = std::max(0, c.dy), ys1 = std::min(h, Br.rows + c.dy);
    const int xs0 = std::max(0, c.dx), xs1 = std::min(w, Br.cols + c.dx);
    if (ys1 <= ys0 || xs1 <= xs0)
        return;
    const cv::Rect dst(xs0, ys0, xs1 - xs0, ys1 - ys0);
    const cv::Rect src(xs0 - c.dx, ys0 - c.dy, xs1 - xs0, ys1 - ys0);
    Br(src).copyTo(out(dst));
    Mr(src).copyTo(msk(dst));
}

// Elastic verification: each block looks for its own match, and the
// resulting displacement field must be affine.
Elastic block_match(const cv::Mat& A, const cv::Mat& MA, const cv::Mat& B,
                    const cv::Mat& MB, const Candidate& c)
{
    Elastic res;
    cv::Mat Bw, Mw;
    warp_onto(A, B, MB, c, Bw, Mw);
    const int h = A.rows, w = A.cols;

    std::vector<double> peaks;
    std::vector<cv::Point2d> disp, pos;
    for (int y = 0; y + kBlock <= h; y += kStride) {
        for (int x = 0; x + kBlock <= w; x += kStride) {
            const int y0 = y - kSearch, y1 = y + kBlock + kSearch;
            const int x0 = x - kSearch, x1 = x + kBlock + kSearch;
            if (y0 < 0 || x0 < 0 || y1 > h || x1 > w)
                continue;
            const cv::Rect tr(x, y, kBlock, kBlock);
            const cv::Rect sr(x0, y0, x1 - x0, y1 - y0);
            double mn;
            cv::minMaxLoc(MA(tr), &mn, nullptr);
            if (mn < 1.0)
                continue;
            cv::minMaxLoc(Mw(sr), &mn, nullptr);
            if (mn < 1.0)
                continue;
            cv::Mat tmpl = A(tr);
            cv::Scalar mean, stddev;
            cv::meanStdDev(tmpl, mean, stddev);
            if (stddev[0] < 1e-4)
                continue;
            cv::Mat corr;
            cv::matchTemplate(Bw(sr), tmpl, corr, cv::TM_CCOEFF_NORMED);
            double mx;
            cv::Point loc;
            cv::minMaxLoc(corr, nullptr, &mx, nullptr, &loc);
            peaks.push_back(mx);
            disp.emplace_back(loc.x - kSearch, loc.y - kSearch);
            pos.emplace_back(x, y);
        }
    }
    res.n = static_cast<int>(peaks.size());
    if (res.n < kMinBlocks)
        return res;

    // Affine fit of the displacement field, with iterative rejection.
    std::vector<char> keep(res.n, 1);
    for (int iter = 0; iter < 3; ++iter) {
        const int nk = std::count(keep.begin(), keep.end(), 1);
        if (nk < 4)
            break;
        cv::Mat G(nk, 3, CV_64F), D(nk, 2, CV_64F);
        for (int i = 0, r = 0; i < res.n; ++i) {
            if (!keep[i])
                continue;
            G.at<double>(r, 0) = pos[i].x;
            G.at<double>(r, 1) = pos[i].y;
            G.at<double>(r, 2) = 1.0;
            D.at<double>(r, 0) = disp[i].x;
            D.at<double>(r, 1) = disp[i].y;
            ++r;
        }
        cv::Mat C;
        if (!cv::solve(G, D, C, cv::DECOMP_SVD))
            break;
        std::vector<char> next(res.n, 0);
        for (int i = 0; i < res.n; ++i) {
            const double px = pos[i].x * C.at<double>(0, 0) +
                              pos[i].y * C.at<double>(1, 0) +
                              C.at<double>(2, 0);
            const double py = pos[i].x * C.at<double>(0, 1) +
                              pos[i].y * C.at<double>(1, 1) +
                              C.at<double>(2, 1);
            const double r = std::hypot(disp[i].x - px, disp[i].y - py);
            next[i] = r <= kFieldTol ? 1 : 0;
        }
        if (next == keep)
            break;
        keep = next;
    }

    const int nk = std::count(keep.begin(), keep.end(), 1);
    /* The minimum applies to COHERENT blocks (consistent with the affine
     * model), not to found blocks. This is the key anti-collision lock: a
     * past false accept had 7 coherent blocks out of 8 found. */
    if (nk < kMinBlocks)
        return res;
    double sum = 0;
    for (int i = 0; i < res.n; ++i)
        if (keep[i])
            sum += peaks[i];
    res.field = static_cast<double>(nk) / res.n;
    res.block_mean = sum / nk;
    /* Combined rule: at the MINIMUM number of coherent blocks, require a
     * near-perfect match. Right x left finger alignments reach 0.94 with
     * 4-7 coherent blocks, and the only collision seen above the floor
     * (8/8 blocks) peaked at 0.886 while genuine 8-block matches score
     * 0.946-0.967. Less evidence => stronger evidence. */
    if (nk == kMinBlocks && res.block_mean < kStrictMeanAtMin)
        return res;
    res.elastic = res.block_mean * res.field;
    return res;
}

} // namespace

SigfmImgInfo* sigfm_copy_info(SigfmImgInfo* info)
{
    return new SigfmImgInfo{info->img.clone(), info->quality};
}

int sigfm_keypoints_count(SigfmImgInfo* info) { return info->quality; }

unsigned char* sigfm_serialize_binary(SigfmImgInfo* info, int* outlen)
{
    bin::stream s;
    s << *info;
    *outlen = s.size();
    return s.copy_buffer();
}

SigfmImgInfo* sigfm_deserialize_binary(const unsigned char* bytes, int len)
{
    try {
        /* Validate the layout BEFORE decoding: the generic cv::Mat reader
         * trusts the size fields and does not check that the data is there
         * (truncated or corrupted input read past the buffer, or allocated
         * whatever the header asked for). Layout: type, rows, cols (int32),
         * rows*cols float32, quality (int32). */
        if (!bytes || len < 16)
            return nullptr;
        int type, rows, cols;
        std::memcpy(&type, bytes, 4);
        std::memcpy(&rows, bytes + 4, 4);
        std::memcpy(&cols, bytes + 8, 4);
        constexpr int kMaxSide = 4096;
        if (type != CV_32F || rows < 1 || cols < 1 || rows > kMaxSide ||
            cols > kMaxSide)
            return nullptr;
        const int64_t expected = 12 + int64_t{rows} * cols * 4 + 4;
        if (int64_t{len} != expected)
            return nullptr;

        bin::stream s{bytes, bytes + len};
        auto info = std::make_unique<SigfmImgInfo>();
        s >> *info;
        return info.release();
    }
    catch (const std::exception&) {
        return nullptr;
    }
}

void sigfm_clahe_8u(SigfmPix* pix, int width, int height)
{
    cv::Mat img{height, width, CV_8UC1, pix};
    const auto clahe = cv::createCLAHE(3.0, cv::Size{8, 8});
    clahe->apply(img, img);
}

namespace {

// Orientation field coherence (structure tensor): a real ridge area is
// locally very directional, a soft touch is not. Measured: 0.23-0.42 for
// blurry touches, 0.45-0.67 for good ones.
double coherence_of(const cv::Mat& img)
{
    cv::Mat gx, gy;
    cv::Sobel(img, gx, CV_32F, 1, 0, 3);
    cv::Sobel(img, gy, CV_32F, 0, 1, 3);
    cv::Mat gxx, gyy, gxy;
    cv::GaussianBlur(gx.mul(gx), gxx, cv::Size(0, 0), 4.0);
    cv::GaussianBlur(gy.mul(gy), gyy, cv::Size(0, 0), 4.0);
    cv::GaussianBlur(gx.mul(gy), gxy, cv::Size(0, 0), 4.0);
    double sum = 0;
    for (int j = 0; j < img.rows; ++j) {
        for (int i = 0; i < img.cols; ++i) {
            const double a = gxx.at<float>(j, i), b = gyy.at<float>(j, i);
            const double d = gxy.at<float>(j, i);
            const double c = std::sqrt((a - b) * (a - b) + 4 * d * d) /
                             (a + b + 1e-9);
            sum += std::min(std::max(c, 0.0), 1.0);
        }
    }
    return sum / (img.rows * img.cols);
}

// Fraction of energy in the ridge frequency band (period 6-14 px). A barely
// touching finger gives a smooth image: high coherence but no energy in the
// band. This catches the "grazing" touch that coherence alone let through.
double band_energy_of(const cv::Mat& img)
{
    cv::Mat win(img.size(), CV_32F);
    for (int j = 0; j < img.rows; ++j) {
        const double wy = 0.5 - 0.5 * std::cos(2 * M_PI * j / (img.rows - 1));
        for (int i = 0; i < img.cols; ++i) {
            const double wx =
                0.5 - 0.5 * std::cos(2 * M_PI * i / (img.cols - 1));
            win.at<float>(j, i) = static_cast<float>(wy * wx);
        }
    }
    cv::Mat spec;
    cv::dft(img.mul(win), spec, cv::DFT_COMPLEX_OUTPUT);
    double total = 0, band = 0;
    for (int j = 0; j < spec.rows; ++j) {
        const double fy = (j <= spec.rows / 2 ? j : j - spec.rows) /
                          static_cast<double>(spec.rows);
        for (int i = 0; i < spec.cols; ++i) {
            const double fx = (i <= spec.cols / 2 ? i : i - spec.cols) /
                              static_cast<double>(spec.cols);
            const cv::Vec2f v = spec.at<cv::Vec2f>(j, i);
            const double mag = std::hypot(v[0], v[1]);
            total += mag;
            const double rad = std::hypot(fy, fx);
            if (rad > 1.0 / kRidgeMaxPeriod && rad < 1.0 / kRidgeMinPeriod)
                band += mag;
        }
    }
    return band / (total + 1e-9);
}

// Gabor filtering aligned on the local orientation field: rebuilds ridges
// along their direction and suppresses anything that is not a stripe at the
// right period. Essential here: without it the worst impostor goes from
// 0.000 to 0.591 and recognised genuine pairs drop from 11 to 5.
cv::Mat gabor_enhance(const cv::Mat& img)
{
    constexpr int kOrients = 16;
    constexpr double kPeriod = 9.5;  // ridge period, measured 9-10 px
    constexpr double kSigma = 3.5;
    constexpr double kGamma = 0.8;
    constexpr int kKsize = 21;

    // Gradient direction (perpendicular to ridges) from the structure
    // tensor: this is the angle expected by cv::getGaborKernel.
    cv::Mat gx, gy;
    cv::Sobel(img, gx, CV_32F, 1, 0, 3);
    cv::Sobel(img, gy, CV_32F, 0, 1, 3);
    cv::Mat gxx, gyy, gxy;
    cv::GaussianBlur(gx.mul(gx), gxx, cv::Size(0, 0), 4.0);
    cv::GaussianBlur(gy.mul(gy), gyy, cv::Size(0, 0), 4.0);
    cv::GaussianBlur(gx.mul(gy), gxy, cv::Size(0, 0), 4.0);

    std::vector<cv::Mat> bank(kOrients);
    for (int k = 0; k < kOrients; ++k) {
        const double a = k * M_PI / kOrients;
        const cv::Mat kern = cv::getGaborKernel(
            cv::Size(kKsize, kKsize), kSigma, a, kPeriod, kGamma, 0, CV_32F);
        cv::filter2D(img, bank[k], CV_32F, kern);
    }

    cv::Mat out(img.size(), CV_32F);
    for (int j = 0; j < img.rows; ++j) {
        for (int i = 0; i < img.cols; ++i) {
            const double theta =
                0.5 * std::atan2(2.0 * gxy.at<float>(j, i),
                                 gxx.at<float>(j, i) - gyy.at<float>(j, i));
            double t = std::fmod(theta, M_PI);
            if (t < 0)
                t += M_PI;
            int idx = static_cast<int>(std::lround(t / (M_PI / kOrients)));
            idx = ((idx % kOrients) + kOrients) % kOrients;
            out.at<float>(j, i) = bank[idx].at<float>(j, i);
        }
    }
    return out;
}

// 8-bit quantisation using the 0.5 / 99.5 percentiles: one outlier pixel
// must not crush the whole dynamic range.
void quantize8(const cv::Mat& img, SigfmPix* out)
{
    std::vector<float> v;
    v.reserve(img.total());
    for (int j = 0; j < img.rows; ++j)
        for (int i = 0; i < img.cols; ++i)
            v.push_back(img.at<float>(j, i));
    std::vector<float> s = v;
    std::sort(s.begin(), s.end());
    const auto pick = [&s](double p) {
        const double idx = p * (s.size() - 1);
        const std::size_t lo = static_cast<std::size_t>(idx);
        const std::size_t hi = std::min(lo + 1, s.size() - 1);
        return s[lo] + (idx - lo) * (s[hi] - s[lo]);
    };
    const double lo = pick(0.005), hi = pick(0.995);
    const double span = std::max(hi - lo, 1e-6);
    for (std::size_t k = 0; k < v.size(); ++k) {
        const double t = (v[k] - lo) / span * 255.0;
        out[k] = static_cast<SigfmPix>(
            std::lround(std::min(std::max(t, 0.0), 255.0)));
    }
}

} // namespace

int sigfm_preprocess_residual(const float* residual, int width, int height,
                              int crop, SigfmPix* out)
{
    try {
        const cv::Mat res(height, width, CV_32F,
                          const_cast<float*>(residual));

        // Band-pass: a 9x9 box high-pass would cancel exactly the ridge
        // period (~9-10 px).
        cv::Mat lo, hi;
        cv::GaussianBlur(res, lo, cv::Size(0, 0), 0.8);
        cv::GaussianBlur(res, hi, cv::Size(0, 0), 3.0);
        cv::Mat bp = lo - hi;

        // Local normalisation: evens out contrast between the centre of the
        // touch (strong) and the edges (weak).
        cv::Mat mu, d, var;
        cv::GaussianBlur(bp, mu, cv::Size(0, 0), 6.0);
        d = bp - mu;
        cv::GaussianBlur(d.mul(d), var, cv::Size(0, 0), 6.0);
        const double var_mean = cv::mean(var)[0];
        cv::Mat den;
        cv::sqrt(var + 1e-3 * var_mean + 1e-9, den);
        cv::Mat ln;
        cv::divide(d, den, ln);

        if (crop > 0 && (width - 2 * crop < 8 || height - 2 * crop < 8))
            return 0;
        const cv::Rect roi(crop, crop, width - 2 * crop, height - 2 * crop);

        // Quality is measured BEFORE Gabor and BEFORE quantisation: Gabor
        // rebuilds ideal ridges everywhere and quantisation clips at the
        // percentiles; both inflate coherence (0.25 would become 0.64) and
        // would make the filter useless.
        cv::Mat ln_crop = crop > 0 ? ln(roi).clone() : ln;
        const double coh = coherence_of(ln_crop);
        const double band = band_energy_of(ln_crop);

        cv::Mat enh = gabor_enhance(ln);
        if (crop > 0)
            enh = enh(roi).clone();
        quantize8(enh, out);
        if (band < kBandMin)
            return 0;
        return static_cast<int>(std::lround(coh * 100));
    }
    catch (...) {
        return 0;
    }
}

int sigfm_quality_8u(const SigfmPix* pix, int width, int height)
{
    try {
        cv::Mat u8(height, width, CV_8UC1, const_cast<unsigned char*>(pix));
        cv::Mat img;
        u8.convertTo(img, CV_32F);
        img -= cv::mean(img)[0];
        if (band_energy_of(img) < kBandMin)
            return 0;
        return static_cast<int>(std::lround(coherence_of(img) * 100));
    }
    catch (...) {
        return 0;
    }
}

SigfmImgInfo* sigfm_extract(const SigfmPix* pix, int width, int height)
{
    try {
        cv::Mat u8(height, width, CV_8UC1, const_cast<unsigned char*>(pix));
        auto info = std::make_unique<SigfmImgInfo>();  // freed if OpenCV throws
        u8.convertTo(info->img, CV_32F);
        info->img -= cv::mean(info->img)[0];
        // The meaningful quality is the one measured by
        // sigfm_preprocess_residual; recomputed here on the quantised image
        // it is only a safeguard for callers that skip preprocessing.
        info->quality = sigfm_quality_8u(pix, width, height);
        return info.release();
    }
    catch (...) {
        return nullptr;
    }
}

namespace {

double match_one_way(const cv::Mat& A, const cv::Mat& B)
{
    cv::Mat MA = cv::Mat::ones(A.size(), CV_32F);
    cv::Mat MB = cv::Mat::ones(B.size(), CV_32F);
    double best = 0.0;
    for (const Candidate& c : match_topk(A, MA, B, MB)) {
        if (c.frac < kMinFrac)
            continue;
        const Elastic e = block_match(A, MA, B, MB, c);
        best = std::max(best, e.elastic);
    }
    return best;
}

} // namespace

int sigfm_match_score(SigfmImgInfo* frame, SigfmImgInfo* enrolled)
{
    try {
        if (!frame || !enrolled || frame->img.empty() || enrolled->img.empty())
            return -1;
        /* BOTH directions: matching is not symmetric (top-k ranking and
         * block templates depend on the direction), and a real alignment can
         * be 8th one way and 9th the other. Measured: 10 genuine pairs match
         * both ways, 5 only one way -> taking the max gains +36 %
         * recognitions, while impostors stay at 0 both ways. */
        const double s1 = match_one_way(frame->img, enrolled->img);
        const double s2 = match_one_way(enrolled->img, frame->img);
        return static_cast<int>(std::lround(std::max(s1, s2) * 1000.0));
    }
    catch (...) {
        return -1;
    }
}

void sigfm_match_many(SigfmImgInfo* const* enrolled, int n, SigfmImgInfo* frame,
                      int* scores)
{
    // Both directions of each comparison are separate tasks: 2n tasks spread
    // better over the cores than n (e.g. 29 templates on 12 cores). Same
    // result as sigfm_match_score (max of both directions).
    std::vector<double> sens(2 * static_cast<size_t>(n), -1.0);
    cv::parallel_for_(cv::Range(0, 2 * n), [&](const cv::Range& r) {
        for (int t = r.start; t < r.end; ++t) {
            const int i = t / 2;
            try {
                const cv::Mat& A = enrolled[i]->img;
                const cv::Mat& B = frame->img;
                if (A.empty() || B.empty())
                    continue;
                sens[t] = (t % 2 == 0) ? match_one_way(A, B) : match_one_way(B, A);
            }
            catch (...) {
            }
        }
    });
    for (int i = 0; i < n; ++i) {
        const double a = sens[2 * i], b = sens[2 * i + 1];
        scores[i] = (a < 0 || b < 0) ? -1
                                     : static_cast<int>(std::lround(std::max(a, b) * 1000.0));
    }
}

void sigfm_debug_candidates(SigfmImgInfo* frame, SigfmImgInfo* enrolled)
{
    const cv::Mat& A = frame->img;
    const cv::Mat& B = enrolled->img;
    cv::Mat MA = cv::Mat::ones(A.size(), CV_32F);
    cv::Mat MB = cv::Mat::ones(B.size(), CV_32F);
    int rank = 0;
    for (const Candidate& c : match_topk(A, MA, B, MB)) {
        const Elastic e = block_match(A, MA, B, MB, c);
        std::printf("  c++ #%d deg=%+5.1f d=(%+4d,%+4d) frac=%.3f "
                    "peak=%.4f blocks=%.3f field=%.3f elast=%.3f n=%d%s\n",
                    rank++, c.deg, c.dx, c.dy, c.frac, c.peak, e.block_mean,
                    e.field, e.elastic, e.n,
                    c.frac < kMinFrac ? "  (skipped: overlap)" : "");
    }
}

void sigfm_free_info(SigfmImgInfo* info) { delete info; }
