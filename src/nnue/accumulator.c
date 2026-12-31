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
#include <string.h>

#include "accumulator.h"
#include "nnue.h"
#include "types.h"

#include "../bitboards.h"
#include "../thread.h"
#include "../types.h"


static int nnue_index(int piece, int colour, int sq) {

    // Matches Chess768 from Bullet. Each perspective sees its own pieces in
    // the first half, while looking at the board from its own side of it

    const int theirs = pieceColour(piece) != colour;
    return 384 * theirs + 64 * pieceType(piece) + (colour == WHITE ? sq : sq ^ 56);
}

static void apply_features(int16_t *output, const int16_t *input, const int *add, int adds, const int *sub, int subs) {

    vepi16 registers[NUM_REGS];

    for (int offset = 0; offset < NNUE_HIDDEN; offset += NNUE_CHUNK) {

        const vepi16 *inputs = (const vepi16*) &input[offset];
        vepi16 *outputs      = (vepi16*) &output[offset];

        for (int i = 0; i < NUM_REGS; i++)
            registers[i] = inputs[i];

        for (int i = 0; i < adds; i++) {
            const vepi16 *weights = (const vepi16*) &in_weights[add[i] * NNUE_HIDDEN + offset];
            for (int j = 0; j < NUM_REGS; j++)
                registers[j] = vepi16_add(registers[j], weights[j]);
        }

        for (int i = 0; i < subs; i++) {
            const vepi16 *weights = (const vepi16*) &in_weights[sub[i] * NNUE_HIDDEN + offset];
            for (int j = 0; j < NUM_REGS; j++)
                registers[j] = vepi16_sub(registers[j], weights[j]);
        }

        for (int i = 0; i < NUM_REGS; i++)
            outputs[i] = registers[i];
    }
}

void nnue_reset_evaluator(NNUEEvaluator *nnue, Board *board) {

    // With an accurate root, updating is possible from everywhere in the tree
    nnue->current = &nnue->stack[0];
    nnue_refresh_accumulator(nnue->current, board);
}

void nnue_refresh_accumulator(NNUEAccumulator *accum, Board *board) {

    for (int colour = WHITE; colour <= BLACK; colour++) {

        int add[SQUARE_NB], adds = 0;
        uint64_t pieces = board->colours[WHITE] | board->colours[BLACK];

        while (pieces) {
            const int sq = poplsb(&pieces);
            add[adds++] = nnue_index(board->squares[sq], colour, sq);
        }

        apply_features(accum->values[colour], in_biases, add, adds, NULL, 0);
    }

    accum->changes  = 0;
    accum->accurate = TRUE;
}

void nnue_update_accumulator(NNUEAccumulator *accum) {

    // Recurse and update all of our out of date parents
    if (!(accum-1)->accurate)
        nnue_update_accumulator(accum-1);

    for (int colour = WHITE; colour <= BLACK; colour++) {

        int add[NNUE_MAX_DELTAS], sub[NNUE_MAX_DELTAS], adds = 0, subs = 0;

        for (int i = 0; i < accum->changes; i++) {
            const NNUEDelta *x = &accum->deltas[i];
            if (x->to   != SQUARE_NB) add[adds++] = nnue_index(x->piece, colour, x->to);
            if (x->from != SQUARE_NB) sub[subs++] = nnue_index(x->piece, colour, x->from);
        }

        apply_features(accum->values[colour], (accum-1)->values[colour], add, adds, sub, subs);
    }

    accum->accurate = TRUE;
}
