/*
  Ethereal is a UCI chess playing engine authored by Andrew Grant.
  <https://github.com/AndyGrant/Ethereal>     <andrew@grantnet.us>

  Ethereal is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Ethereal is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#include <stdint.h>

#include "attacks.h"
#include "board.h"
#include "bitboards.h"
#include "masks.h"
#include "move.h"
#include "movegen.h"
#include "types.h"


typedef uint64_t (*JumperFunc)(int);
typedef uint64_t (*SliderFunc)(int, uint64_t);

uint16_t* buildEnpassMoves(uint16_t *moves, uint64_t attacks, int epsq) {

    while (attacks)
        *(moves++) = MoveMake(poplsb(&attacks), epsq, ENPASS_MOVE);

    return moves;
}

uint16_t* buildPawnMoves(uint16_t *moves, uint64_t attacks, int delta) {

    while (attacks) {
        int sq = poplsb(&attacks);
        *(moves++) = MoveMake(sq + delta, sq, NORMAL_MOVE);
    }

    return moves;
}

uint16_t* buildPawnPromotions(uint16_t *moves, uint64_t attacks, int delta) {

    while (attacks) {
        int sq = poplsb(&attacks);
        *(moves++) = MoveMake(sq + delta, sq,  QUEEN_PROMO_MOVE);
        *(moves++) = MoveMake(sq + delta, sq,   ROOK_PROMO_MOVE);
        *(moves++) = MoveMake(sq + delta, sq, BISHOP_PROMO_MOVE);
        *(moves++) = MoveMake(sq + delta, sq, KNIGHT_PROMO_MOVE);
    }

    return moves;
}

uint16_t* buildPawnPromotionCaptures(uint16_t *moves, uint64_t attacks, int delta) {

    // The Pawn explodes, and thus the promotion piece makes no difference
    while (attacks) {
        int sq = poplsb(&attacks);
        *(moves++) = MoveMake(sq + delta, sq, QUEEN_PROMO_MOVE);
    }

    return moves;
}

uint16_t* buildNormalMoves(uint16_t *moves, uint64_t attacks, int sq) {

    while (attacks)
        *(moves++) = MoveMake(sq, poplsb(&attacks), NORMAL_MOVE);

    return moves;
}

uint16_t* buildJumperMoves(JumperFunc F, uint16_t *moves, uint64_t pieces, uint64_t targets) {

    while (pieces) {
        int sq = poplsb(&pieces);
        moves = buildNormalMoves(moves, F(sq) & targets, sq);
    }

    return moves;
}

uint16_t* buildSliderMoves(SliderFunc F, uint16_t *moves, uint64_t pieces, uint64_t targets, uint64_t occupied) {

    while (pieces) {
        int sq = poplsb(&pieces);
        moves = buildNormalMoves(moves, F(sq, occupied) & targets, sq);
    }

    return moves;
}


static uint64_t evasionCaptures(Board *board) {

    // Captures are the only way to remove a checking piece. We may either catch
    // each checker in the explosion, or explode the enemy King to win at once.
    // Pawns are immune to explosions, and must instead be captured directly

    uint64_t checkers = board->kingAttackers;
    uint64_t targets  = kingAttacks(getlsb(board->pieces[KING] & board->colours[!board->turn]));

    while (checkers) {
        const int sq = poplsb(&checkers);
        targets |= 1ull << sq;
        if (pieceType(board->squares[sq]) != PAWN)
            targets |= kingAttacks(sq);
    }

    return targets & board->colours[!board->turn];
}

static int squareIsSafeForCastle(Board *board, int king, int sq) {

    // Castling is allowed through any square touching the enemy King. Remove
    // our own King to see x-rays, which exist when the Kings already touch

    const uint64_t enemy    = board->colours[!board->turn];
    const uint64_t occupied = (board->colours[board->turn] | enemy) ^ (1ull << king);

    return (kingAttacks(sq) & enemy & board->pieces[KING])
        || !(allAttackersToSquare(board, occupied, sq) & enemy);
}

int castleIsPseudoLegal(Board *board, int king, int rook) {

    // Figure out which pieces are moving to which squares
    const uint64_t occupied = board->colours[WHITE] | board->colours[BLACK];
    const int rookTo = castleRookTo(king, rook);
    const int kingTo = castleKingTo(king, rook);
    uint64_t mask;

    // Castle is illegal if we would go over a piece
    mask  = bitsBetweenMasks(king, kingTo) | (1ull << kingTo);
    mask |= bitsBetweenMasks(rook, rookTo) | (1ull << rookTo);
    mask &= ~((1ull << king) | (1ull << rook));
    if (occupied & mask) return 0;

    // Castle is illegal if we move through a checking threat
    mask = bitsBetweenMasks(king, kingTo);
    while (mask)
        if (!squareIsSafeForCastle(board, king, poplsb(&mask)))
            return 0;

    return 1;
}

int genAllLegalMoves(Board *board, uint16_t *moves) {

    Undo undo[1];
    int size = 0, pseudo = 0;
    uint16_t pseudoMoves[MAX_MOVES];

    // The game is over once a King has been exploded
    if (boardKingExploded(board, WHITE) || boardKingExploded(board, BLACK))
        return 0;

    // Call genAllNoisyMoves() & genAllNoisyMoves()
    pseudo  = genAllNoisyMoves(board, pseudoMoves);
    pseudo += genAllQuietMoves(board, pseudoMoves + pseudo);

    // Check each move for legality before copying
    for (int i = 0; i < pseudo; i++) {
        applyMove(board, pseudoMoves[i], undo);
        if (moveWasLegal(board)) moves[size++] = pseudoMoves[i];
        revertMove(board, pseudoMoves[i], undo);
    }

    return size;
}

int genAllPerftMoves(Board *board, uint16_t *moves) {

    // The search only looks at Queens when capturing with a promotion. The
    // rules still have four different moves, needed for perft and for UCI

    int size = genAllLegalMoves(board, moves);

    for (int i = size - 1; i >= 0; i--) {
        if (MoveType(moves[i]) == PROMOTION_MOVE && moveIsCapture(board, moves[i])) {
            const int from = MoveFrom(moves[i]), to = MoveTo(moves[i]);
            moves[size++] = MoveMake(from, to,   ROOK_PROMO_MOVE);
            moves[size++] = MoveMake(from, to, BISHOP_PROMO_MOVE);
            moves[size++] = MoveMake(from, to, KNIGHT_PROMO_MOVE);
        }
    }

    return size;
}

int genAllNoisyMoves(Board *board, uint16_t *moves) {

    const uint16_t *start = moves;

    const int Left    = board->turn == WHITE ? -7 : 7;
    const int Right   = board->turn == WHITE ? -9 : 9;
    const int Forward = board->turn == WHITE ? -8 : 8;

    uint64_t destinations, pawnEnpass, pawnLeft, pawnRight;
    uint64_t pawnPromoForward, pawnPromoLeft, pawnPromoRight;

    uint64_t us       = board->colours[board->turn];
    uint64_t them     = board->colours[!board->turn];
    uint64_t occupied = us | them;

    uint64_t pawns   = us & (board->pieces[PAWN  ]);
    uint64_t knights = us & (board->pieces[KNIGHT]);
    uint64_t bishops = us & (board->pieces[BISHOP]);
    uint64_t rooks   = us & (board->pieces[ROOK  ]);

    // Merge together duplicate piece ideas
    bishops |= us & board->pieces[QUEEN];
    rooks   |= us & board->pieces[QUEEN];

    // Even double checks may be evaded with a single explosion
    destinations = board->kingAttackers ? evasionCaptures(board) : them;

    // Compute bitboards for each type of Pawn movement
    pawnEnpass       = pawnEnpassCaptures(pawns, board->epSquare, board->turn);
    pawnLeft         = pawnLeftAttacks(pawns, them, board->turn);
    pawnRight        = pawnRightAttacks(pawns, them, board->turn);
    pawnPromoForward = pawnAdvance(pawns, occupied, board->turn) & PROMOTION_RANKS;
    pawnPromoLeft    = pawnLeft & PROMOTION_RANKS; pawnLeft &= ~PROMOTION_RANKS;
    pawnPromoRight   = pawnRight & PROMOTION_RANKS; pawnRight &= ~PROMOTION_RANKS;

    // Generate moves for all the Pawns, so long as they are noisy
    moves = buildEnpassMoves(moves, pawnEnpass, board->epSquare);
    moves = buildPawnMoves(moves, pawnLeft & destinations, Left);
    moves = buildPawnMoves(moves, pawnRight & destinations, Right);
    moves = buildPawnPromotions(moves, pawnPromoForward, Forward);
    moves = buildPawnPromotionCaptures(moves, pawnPromoLeft & destinations, Left);
    moves = buildPawnPromotionCaptures(moves, pawnPromoRight & destinations, Right);

    // Generate moves for the remainder of the pieces, so long as they are noisy.
    // The King is unable to capture, since it would be the first to explode
    moves = buildJumperMoves(&knightAttacks, moves, knights, destinations);
    moves = buildSliderMoves(&bishopAttacks, moves, bishops, destinations, occupied);
    moves = buildSliderMoves(&rookAttacks, moves, rooks, destinations, occupied);

    return moves - start;
}

int genAllQuietMoves(Board *board, uint16_t *moves) {

    const uint16_t *start = moves;

    const int Forward = board->turn == WHITE ? -8 : 8;
    const uint64_t Rank3Relative = board->turn == WHITE ? RANK_3 : RANK_6;

    int rook, king;
    uint64_t destinations, pawnForwardOne, pawnForwardTwo;

    uint64_t us       = board->colours[board->turn];
    uint64_t occupied = us | board->colours[!board->turn];
    uint64_t castles  = us & board->castleRooks;

    uint64_t pawns   = us & (board->pieces[PAWN  ]);
    uint64_t knights = us & (board->pieces[KNIGHT]);
    uint64_t bishops = us & (board->pieces[BISHOP]);
    uint64_t rooks   = us & (board->pieces[ROOK  ]);
    uint64_t kings   = us & (board->pieces[KING  ]);

    // Merge together duplicate piece ideas
    bishops |= us & board->pieces[QUEEN];
    rooks   |= us & board->pieces[QUEEN];

    // Double checks can only be quietly evaded by moving the King
    if (several(board->kingAttackers))
        return buildJumperMoves(&kingAttacks, moves, kings, ~occupied) - start;

    // When checked, we must block the checker with non-King pieces
    destinations = !board->kingAttackers ? ~occupied
                 : bitsBetweenMasks(getlsb(kings), getlsb(board->kingAttackers));

    // Compute bitboards for each type of Pawn movement
    pawnForwardOne = pawnAdvance(pawns, occupied, board->turn) & ~PROMOTION_RANKS;
    pawnForwardTwo = pawnAdvance(pawnForwardOne & Rank3Relative, occupied, board->turn);

    // Generate moves for all the pawns, so long as they are quiet
    moves = buildPawnMoves(moves, pawnForwardOne & destinations, Forward);
    moves = buildPawnMoves(moves, pawnForwardTwo & destinations, Forward * 2);

    // Generate moves for the remainder of the pieces, so long as they are quiet
    moves = buildJumperMoves(&knightAttacks, moves, knights, destinations);
    moves = buildSliderMoves(&bishopAttacks, moves, bishops, destinations, occupied);
    moves = buildSliderMoves(&rookAttacks, moves, rooks, destinations, occupied);
    moves = buildJumperMoves(&kingAttacks, moves, kings, ~occupied);

    // Attempt to generate a castle move for each rook
    while (castles && !board->kingAttackers) {

        rook = poplsb(&castles), king = getlsb(kings);
        if (!castleIsPseudoLegal(board, king, rook)) continue;

        // All conditions have been met. Identify which side we are castling to
        *(moves++) = MoveMake(king, rook, CASTLE_MOVE);
    }

    return moves - start;
}
