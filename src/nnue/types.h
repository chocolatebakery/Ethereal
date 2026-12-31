/******************************************************************************/
/*                                                                            */
/*    Ethereal is a UCI chess playing engine authored by Andrew Grant.        */
/*    <https://github.com/AndyGrant/Ethereal>     <andrew@grantnet.us>        */
/*                                                                            */
/*    Ethereal is free software: you can redistribute it and/or modify        */
/*    it under the terms of the GNU General Public License as published by    */
/*    the Free Software Foundation, either version 3 of the License, or       */
/*    (at your option) any later version.                                     */
/*                                                                            */
/*    Ethereal is distributed in the hope that it will be useful,             */
/*    but WITHOUT ANY WARRANTY; without even the implied warranty of          */
/*    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the           */
/*    GNU General Public License for more details.                            */
/*                                                                            */
/*    You should have received a copy of the GNU General Public License       */
/*    along with this program.  If not, see <http://www.gnu.org/licenses/>    */
/*                                                                            */
/******************************************************************************/

#pragma once

#include <immintrin.h>
#include <stdint.h>

#include "../types.h"

/// Networks are the quantised.bin files saved by Bullet for (768 -> N)x2 -> 1 with
/// SCReLU activations, without any headers. The value of N comes from the file size.
///
///     int16_t in_weights [768][N];  Quantised by QA
///     int16_t in_biases  [N];       Quantised by QA
///     int16_t out_weights[2][N];    Quantised by QB. Side to move, then opponent
///     int16_t out_bias;             Quantised by QA * QB
///
/// Followed by "bullet" repeated until the size is a multiple of 64 bytes

#define NNUE_INPUTS     768
#define NNUE_MAX_HIDDEN 1024

#define NNUE_QA    255
#define NNUE_QB    64
#define NNUE_SCALE 400

#if defined(__AVX2__)

    #define vepi16 __m256i
    #define vepi32 __m256i

    #define vepi16_cnt   16
    #define vepi16_add   _mm256_add_epi16
    #define vepi16_sub   _mm256_sub_epi16
    #define vepi16_min   _mm256_min_epi16
    #define vepi16_max   _mm256_max_epi16
    #define vepi16_set1  _mm256_set1_epi16
    #define vepi16_mullo _mm256_mullo_epi16
    #define vepi16_madd  _mm256_madd_epi16
    #define vepi32_add   _mm256_add_epi32
    #define vepi32_zero  _mm256_setzero_si256

#else

    #define vepi16 __m128i
    #define vepi32 __m128i

    #define vepi16_cnt   8
    #define vepi16_add   _mm_add_epi16
    #define vepi16_sub   _mm_sub_epi16
    #define vepi16_min   _mm_min_epi16
    #define vepi16_max   _mm_max_epi16
    #define vepi16_set1  _mm_set1_epi16
    #define vepi16_mullo _mm_mullo_epi16
    #define vepi16_madd  _mm_madd_epi16
    #define vepi32_add   _mm_add_epi32
    #define vepi32_zero  _mm_setzero_si128

#endif

// Networks must have a multiple of NNUE_CHUNK neurons
#define NNUE_CHUNK 128
#define NUM_REGS   (NNUE_CHUNK / vepi16_cnt)

// A capture removes itself, its victim, and up to eight neighbours
#define NNUE_MAX_DELTAS 12

typedef struct NNUEDelta {
    int piece, from, to;
} NNUEDelta;

typedef struct NNUEAccumulator {
    int changes, accurate;
    NNUEDelta deltas[NNUE_MAX_DELTAS];
    ALIGN64 int16_t values[COLOUR_NB][NNUE_MAX_HIDDEN];
} NNUEAccumulator;

typedef struct NNUEEvaluator {
    NNUEAccumulator stack[MAX_PLY + 4]; // Each ply of search
    NNUEAccumulator *current;           // Pointer of the current stack location
} NNUEEvaluator;
