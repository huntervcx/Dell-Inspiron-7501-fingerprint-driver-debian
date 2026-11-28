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

#ifdef __cplusplus
extern "C" {
#endif
typedef unsigned char SigfmPix;
/**
 * @brief Contains information used by the sigfm algorithm for matching
 * @details Get one from sigfm_extract() and make sure to clean it up with sigfm_free_info()
 * @struct SigfmImgInfo
 */
typedef struct SigfmImgInfo SigfmImgInfo;

/**
 * @brief Extracts information from an image for later use sigfm_match_score
 *
 * @param pix Pixels of the image must be width * height in length
 * @param width Width of the image
 * @param height Height of the image
 * @return SigfmImgInfo* Info that can be used with the API
 */
SigfmImgInfo* sigfm_extract(const SigfmPix* pix, int width, int height);

/**
 * @brief Destroy an SigfmImgInfo
 * @warning Call this instead of free() or you will get UB!
 * @param info SigfmImgInfo to destroy
 */
void sigfm_free_info(SigfmImgInfo* info);

/**
 * @brief Score how closely a frame matches another
 *
 * @param frame Print to be checked
 * @param enrolled Canonical print to verify against
 * @return int Score of how closely they match, values <0 indicate error, 0 means always reject
 */
int sigfm_match_score(SigfmImgInfo* frame, SigfmImgInfo* enrolled);

/**
 * @brief Match one capture against n templates, in parallel on all cores.
 * @details scores[i] equals sigfm_match_score(enrolled[i], frame).
 */
void sigfm_match_many(SigfmImgInfo* const* enrolled, int n, SigfmImgInfo* frame,
                      int* scores);

/**
 * @brief Serialize an image info for storage
 *
 * @param info SigfmImgInfo to store
 * @param outlen output: Length of the returned byte array
 * @return unsigned* char byte array for storage, should be free'd by the callee
 */
unsigned char* sigfm_serialize_binary(SigfmImgInfo* info, int* outlen);
/**
 * @brief Deserialize an SigfmImgInfo from storage
 *
 * @param bytes Byte array to deserialize from
 * @param len Length of the byte array
 * @return SigfmImgInfo* Deserialized info, or NULL if deserialization failed
 */
SigfmImgInfo* sigfm_deserialize_binary(const unsigned char* bytes, int len);

/**
 * @brief Keypoints for an image. Low keypoints generally means the image is
 * low quality for matching
 *
 * @param info
 * @return int
 */

int sigfm_keypoints_count(SigfmImgInfo* info);

/**
 * @brief Copy an SigfmImgInfo
 *
 * @param info Source of copy
 * @return SigfmImgInfo* Newly allocated and copied version of info
 */
SigfmImgInfo* sigfm_copy_info(SigfmImgInfo* info);

/**
 * @brief In-place CLAHE (adaptive histogram equalization) on an 8-bit image.
 * @details Exposed for drivers whose sensors produce low-contrast images
 * after fixed-pattern removal (e.g. goodixtls 53xd): boosts local contrast
 * so that sigfm_extract() finds enough keypoints.
 *
 * @param pix Pixels, width * height bytes, modified in place
 * @param width Width of the image
 * @param height Height of the image
 */
void sigfm_clahe_8u(SigfmPix* pix, int width, int height);

/**
 * @brief Quality of an already preprocessed image, in [0, 100].
 * @details Orientation field coherence x100, or 0 when the energy in the
 * ridge frequency band is too low (soft touch, barely placed finger). Low
 * quality does not cause false accepts but false rejects, so it is better to
 * ask for the finger again.
 *
 * @param pix Pixels, width * height bytes
 * @param width Width
 * @param height Height
 * @return int Quality in [0, 100]
 */
int sigfm_quality_8u(const SigfmPix* pix, int width, int height);

/**
 * @brief Complete preprocessing chain for the 53xd sensor.
 * @details residual (frame minus reference) -> Gaussian band-pass 0.8/3.0
 * -> local normalisation -> oriented Gabor -> crop -> 8 bits. A 9x9 box
 * high-pass would destroy exactly the ridge period (~9-10 px); the band-pass
 * keeps it.
 *
 * Quality is measured BEFORE quantisation: quantisation clips at the
 * percentiles and inflates coherence (0.25 becomes 0.64), which would make
 * the filter useless.
 *
 * @param residual Float residual, width * height values
 * @param width Residual width
 * @param height Residual height
 * @param crop Margin cropped on each side
 * @param out 8-bit output, (width-2*crop) * (height-2*crop) bytes
 * @return int Quality in [0, 100]; low-quality captures should be retried
 * rather than used
 */
int sigfm_preprocess_residual(const float* residual, int width, int height,
                              int crop, SigfmPix* out);

/**
 * @brief Dump the alignment candidates, to compare with an offline
 * reference. Prints to stdout: rank, rotation, shift, overlap, correlation
 * peak and elastic score of each candidate.
 */
void sigfm_debug_candidates(SigfmImgInfo* frame, SigfmImgInfo* enrolled);

#ifdef __cplusplus
}
#endif
