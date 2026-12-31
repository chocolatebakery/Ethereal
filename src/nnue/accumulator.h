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

#include "types.h"
#include "utils.h"

#include "../board.h"
#include "../thread.h"
#include "../types.h"

extern int NNUE_HIDDEN;
extern ALIGN64 int16_t in_weights[NNUE_INPUTS * NNUE_MAX_HIDDEN];
extern ALIGN64 int16_t in_biases[NNUE_MAX_HIDDEN];

INLINE NNUEEvaluator* nnue_create_evaluator() {
    return align_malloc(sizeof(NNUEEvaluator));
}

INLINE void nnue_delete_evaluator(NNUEEvaluator* ptr) {
    align_free(ptr);
}

INLINE void nnue_pop(Board *board) {
    if (board->thread != NULL)
        --board->thread->nnue->current;
}

INLINE void nnue_push(Board *board) {
    if (board->thread != NULL) {
        NNUEAccumulator *accum = ++board->thread->nnue->current;
        accum->accurate = FALSE;
        accum->changes  = 0;
    }
}

INLINE void nnue_move_piece(Board *board, int piece, int from, int to) {
    if (board->thread != NULL) {
        NNUEAccumulator *accum = board->thread->nnue->current;
        accum->deltas[accum->changes++] = (NNUEDelta) { piece, from, to };
    }
}

INLINE void nnue_add_piece(Board *board, int piece, int sq) {
    nnue_move_piece(board, piece, SQUARE_NB, sq);
}

INLINE void nnue_remove_piece(Board *board, int piece, int sq) {
    nnue_move_piece(board, piece, sq, SQUARE_NB);
}

void nnue_reset_evaluator(NNUEEvaluator *nnue, Board *board);
void nnue_refresh_accumulator(NNUEAccumulator *accum, Board *board);
void nnue_update_accumulator(NNUEAccumulator *accum);
