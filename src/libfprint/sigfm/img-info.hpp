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

#pragma once

#include <opencv2/core.hpp>
#include <vector>

// The Goodix 53xd sensor only sees 3.4 x 4.2 mm: SIFT keypoints of an almost
// parallel ridge texture all look alike and descriptor matching does not
// separate fingers. The print is therefore kept as an image, and matching is
// done by aligned correlation followed by elastic verification.
struct SigfmImgInfo {
    cv::Mat img;      // CV_32F, zero-mean
    int quality = 0;  // orientation coherence x100, 0 if unusable
};
