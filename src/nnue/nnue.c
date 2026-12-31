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

#include <immintrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "accumulator.h"
#include "nnue.h"
#include "types.h"
#include "utils.h"

#include "../board.h"
#include "../thread.h"

#include "../incbin/incbin.h"

INCBIN(IncWeights, EVALFILE);

int NNUE_HIDDEN = 0;

ALIGN64 int16_t in_weights[NNUE_INPUTS * NNUE_MAX_HIDDEN];
ALIGN64 int16_t in_biases[NNUE_MAX_HIDDEN];
ALIGN64 int16_t out_weights[COLOUR_NB * NNUE_MAX_HIDDEN];
int16_t out_bias;

static void abort_nnue(const char *reason) {
    printf("info string %s\n", reason);
    fflush(stdout); exit(EXIT_FAILURE);
}

static size_t nnue_payload(size_t hidden) {
    return sizeof(int16_t) * ((NNUE_INPUTS + 1 + 2) * hidden + 1);
}

static const char* nnue_load(const unsigned char *data, size_t size) {

    // Load a network, and return an error message if anything is wrong. Files have no
    // header, so we look at the size, the padding, and also for any possible overflows

    int hidden = 0;

    for (int n = NNUE_CHUNK; n <= NNUE_MAX_HIDDEN; n += NNUE_CHUNK)
        if ((nnue_payload(n) + 63) / 64 * 64 == size)
            hidden = n;

    if (!hidden)
        return "NNUE File has the wrong size for (768 -> N)x2 -> 1";

    for (size_t i = nnue_payload(hidden); i < size; i++)
        if (data[i] != "bullet"[(i - nnue_payload(hidden)) % 6])
            return "NNUE File does not have the padding from Bullet";

    const int16_t *weights = (const int16_t*) data;
    const int16_t *biases  = weights + NNUE_INPUTS * hidden;
    const int16_t *outputs = biases + hidden;

    // Up to 32 pieces must fit inside of the 16-bit accumulators
    for (int i = 0; i < hidden; i++) {

        int largest = 0;
        for (int j = 0; j < NNUE_INPUTS; j++)
            largest = MAX(largest, abs(weights[j * hidden + i]));

        if (32 * largest + abs(biases[i]) > INT16_MAX)
            return "NNUE File has input weights which could overflow";
    }

    // Output weights are multiplied by up to QA, also with 16-bits
    for (int i = 0; i < 2 * hidden; i++)
        if (abs(outputs[i]) * NNUE_QA > INT16_MAX)
            return "NNUE File has output weights which could overflow";

    memcpy(in_weights , weights, sizeof(int16_t) * NNUE_INPUTS * hidden);
    memcpy(in_biases  , biases , sizeof(int16_t) * hidden);
    memcpy(out_weights, outputs, sizeof(int16_t) * 2 * hidden);
    out_bias = outputs[2 * hidden];

    NNUE_HIDDEN = hidden;
    return NULL;
}

static int64_t screlu_dot(const int16_t *accumulator, const int16_t *weights) {

    // Computes clamp(x)^2 * w as (clamp(x) * w) * clamp(x), where the first product
    // fits into 16-bits. The 32-bit sums are safe for up to 1024 neurons per side

    const vepi16 zero = vepi16_set1(0);
    const vepi16 one  = vepi16_set1(NNUE_QA);
    const vepi16 *inp = (const vepi16*) accumulator;
    const vepi16 *wgt = (const vepi16*) weights;

    vepi32 sums[4] = { vepi32_zero(), vepi32_zero(), vepi32_zero(), vepi32_zero() };

    for (int i = 0; i < NNUE_HIDDEN / vepi16_cnt; i += 4) {
        for (int j = 0; j < 4; j++) {
            const vepi16 clamped = vepi16_min(one, vepi16_max(zero, inp[i+j]));
            const vepi16 product = vepi16_mullo(clamped, wgt[i+j]);
            sums[j] = vepi32_add(sums[j], vepi16_madd(product, clamped));
        }
    }

    ALIGN64 int32_t values[4 * vepi16_cnt / 2];
    memcpy(values, sums, sizeof(values));

    int64_t total = 0;
    for (int i = 0; i < 4 * vepi16_cnt / 2; i++)
        total += values[i];
    return total;
}


void nnue_init(const char* fname) {

    // Reads an NNUE file specificed by a User, aborting if it is unusable

    FILE *fin = fopen(fname, "rb");
    if (fin == NULL)
        abort_nnue("Unable to open NNUE File");

    const size_t limit   = nnue_payload(NNUE_MAX_HIDDEN) + 128;
    unsigned char *data  = align_malloc(limit);
    const size_t size    = fread(data, 1, limit, fin);
    const char *error    = nnue_load(data, size);

    fclose(fin);
    align_free(data);

    if (error != NULL)
        abort_nnue(error);
}

void nnue_incbin_init() {

    // Inits from the NNUE file compiled into the binary
    const char *error = nnue_load(gIncWeightsData, gIncWeightsSize);
    if (error != NULL) abort_nnue(error);
}

int nnue_hidden_size() {
    return NNUE_HIDDEN;
}

int nnue_evaluate(Thread *thread, Board *board) {

    NNUEAccumulator *accum = thread->nnue->current;

    if (!accum->accurate)
        nnue_update_accumulator(accum);

    // Our neurons come first, followed by those of our opponent
    int64_t sum = (int64_t) out_bias * NNUE_QA;
    sum += screlu_dot(accum->values[ board->turn], &out_weights[0]);
    sum += screlu_dot(accum->values[!board->turn], &out_weights[NNUE_HIDDEN]);

    return sum * NNUE_SCALE / (NNUE_QA * NNUE_QA * NNUE_QB);
}

int evaluateBoard(Thread *thread, Board *board) {

    // Static evaluations should never be confused with a proven result
    const int eval = nnue_evaluate(thread, board);
    return MAX(-TBWIN_IN_MAX + 1, MIN(TBWIN_IN_MAX - 1, eval));
}
