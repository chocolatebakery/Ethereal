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

#include <assert.h>
#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "attacks.h"
#include "bitboards.h"
#include "board.h"
#include "masks.h"
#include "move.h"
#include "movegen.h"
#include "search.h"
#include "thread.h"
#include "timeman.h"
#include "transposition.h"
#include "types.h"
#include "uci.h"
#include "zobrist.h"

const char *PieceLabel[COLOUR_NB] = {"PNBRQK", "pnbrqk"};

static void clearBoard(Board *board) {

    // Wipe the entire board structure, and also set all of
    // the pieces on the board to be EMPTY. Ideally, before
    // this board is used again we will call boardFromFEN()

    memset(board, 0, sizeof(Board));
    memset(&board->squares, EMPTY, sizeof(board->squares));
}

static void setSquare(Board *board, int colour, int piece, int sq) {

    // Generate a piece on the given square. This serves as an aid
    // to setting up the board from a FEN. We make sure update any
    // related hash values

    assert(0 <= colour && colour < COLOUR_NB);
    assert(0 <= piece && piece < PIECE_NB);
    assert(0 <= sq && sq < SQUARE_NB);

    board->squares[sq] = makePiece(piece, colour);
    setBit(&board->colours[colour], sq);
    setBit(&board->pieces[piece], sq);

    board->hash ^= ZobristKeys[board->squares[sq]][sq];
}

static int stringToSquare(char *str) {

    // Helper for reading the enpass square from a FEN. If no square
    // is provided, Ethereal will use -1 to represent this internally

    return str[0] == '-' ? -1 : square(str[1] - '1', str[0] - 'a');
}

void squareToString(int sq, char *str) {

    // Helper for writing the enpass square, as well as for converting
    // a move into long algabraic notation. When there is not an enpass
    // square we will output a "-" as expected for a FEN

    assert(-1 <= sq && sq < SQUARE_NB);

    if (sq == -1)
        *str++ = '-';
    else {
        *str++ = fileOf(sq) + 'a';
        *str++ = rankOf(sq) + '1';
    }

    *str++ = '\0';
}

void boardFromFEN(Board *board, const char *fen, int chess960) {

    static const uint64_t StandardCastles = (1ull <<  0) | (1ull <<  7)
                                          | (1ull << 56) | (1ull << 63);

    int sq = 56;
    char ch;
    char *str = strdup(fen), *strPos = NULL;
    char *token = strtok_r(str, " ", &strPos);
    uint64_t rooks, kings, white, black;

    clearBoard(board); // Zero out, set squares to EMPTY

    // Piece placement
    while ((ch = *token++)) {
        if (isdigit(ch))
            sq += ch - '0';
        else if (ch == '/')
            sq -= 16;
        else {
            const bool colour = islower(ch);
            const char *piece = strchr(PieceLabel[colour], ch);

            if (piece)
                setSquare(board, colour, piece - PieceLabel[colour], sq++);
        }
    }

    // Turn of play
    token = strtok_r(NULL, " ", &strPos);
    board->turn = token[0] == 'w' ? WHITE : BLACK;
    if (board->turn == BLACK) board->hash ^= ZobristTurnKey;

    // Castling rights
    token = strtok_r(NULL, " ", &strPos);

    rooks = board->pieces[ROOK];
    kings = board->pieces[KING];
    white = board->colours[WHITE];
    black = board->colours[BLACK];

    while ((ch = *token++)) {
        if (ch == 'K') setBit(&board->castleRooks, getmsb(white & rooks & RANK_1));
        if (ch == 'Q') setBit(&board->castleRooks, getlsb(white & rooks & RANK_1));
        if (ch == 'k') setBit(&board->castleRooks, getmsb(black & rooks & RANK_8));
        if (ch == 'q') setBit(&board->castleRooks, getlsb(black & rooks & RANK_8));
        if ('A' <= ch && ch <= 'H') setBit(&board->castleRooks, square(0, ch - 'A'));
        if ('a' <= ch && ch <= 'h') setBit(&board->castleRooks, square(7, ch - 'a'));
    }

    for (sq = 0; sq < SQUARE_NB; sq++) {
        board->castleMasks[sq] = ~0ull;
        if (testBit(board->castleRooks, sq)) clearBit(&board->castleMasks[sq], sq);
        if (testBit(white & kings, sq)) board->castleMasks[sq] &= ~white;
        if (testBit(black & kings, sq)) board->castleMasks[sq] &= ~black;
    }

    rooks = board->castleRooks;
    while (rooks) board->hash ^= ZobristCastleKeys[poplsb(&rooks)];

    // En passant square
    token = strtok_r(NULL, " ", &strPos);
    board->epSquare = token == NULL ? -1 : stringToSquare(token);
    if (board->epSquare != -1)
        board->hash ^= ZobristEnpassKeys[fileOf(board->epSquare)];

    // Half & Full Move Counters, which are often missing from EPD books
    token = strtok_r(NULL, " ", &strPos);
    board->halfMoveCounter = token == NULL ? 0 : atoi(token);
    token = strtok_r(NULL, " ", &strPos);
    board->fullMoveCounter = token == NULL ? 1 : atoi(token);

    // Move count: ignore and use zero, as we count since root
    board->numMoves = 0;

    // Need king attackers for move generation
    board->kingAttackers = attackersToKingSquare(board);

    // Need squares attacked by the opposing player
    board->threats = allAttackedSquares(board, !board->turn);

    // We save the game mode in order to comply with the UCI rules for printing
    // moves. If chess960 is not enabled, but we have detected an unconventional
    // castle setup, then we set chess960 to be true on our own. Currently, this
    // is simply a hack so that FRC positions may be added to the bench.csv
    board->chess960 = chess960 || (board->castleRooks & ~StandardCastles);

    board->thread = NULL; // By default, a Board is not tied to any Thread

    free(str);
}

void boardToFEN(Board *board, char *fen) {

    int sq;
    char str[3];
    uint64_t castles;

    // Piece placement
    for (int r = RANK_NB-1; r >= 0; r--) {
        int cnt = 0;

        for (int f = 0; f < FILE_NB; f++) {
            const int s = square(r, f);
            const int p = board->squares[s];

            if (p != EMPTY) {
                if (cnt)
                    *fen++ = cnt + '0';

                *fen++ = PieceLabel[pieceColour(p)][pieceType(p)];
                cnt = 0;
            } else
                cnt++;
        }

        if (cnt)
            *fen++ = cnt + '0';

        *fen++ = r == 0 ? ' ' : '/';
    }

    // Turn of play
    *fen++ = board->turn == WHITE ? 'w' : 'b';
    *fen++ = ' ';

    // Castle rights for White
    castles = board->colours[WHITE] & board->castleRooks;
    while (castles) {
        sq = popmsb(&castles);
        if (board->chess960) *fen++ = 'A' + fileOf(sq);
        else if (testBit(FILE_H, sq)) *fen++ = 'K';
        else if (testBit(FILE_A, sq)) *fen++ = 'Q';
    }

    // Castle rights for Black
    castles = board->colours[BLACK] & board->castleRooks;
    while (castles) {
        sq = popmsb(&castles);
        if (board->chess960) *fen++ = 'a' + fileOf(sq);
        else if (testBit(FILE_H, sq)) *fen++ = 'k';
        else if (testBit(FILE_A, sq)) *fen++ = 'q';
    }

    // Check for empty Castle rights
    if (!board->castleRooks)
        *fen++ = '-';

    // En passant square, Half Move Counter, and Full Move Counter
    squareToString(board->epSquare, str);
    sprintf(fen, " %s %d %d", str, board->halfMoveCounter, board->fullMoveCounter);
}

void printBoard(Board *board) {

    char fen[256];

    // Print each row of the board, starting from the top
    for(int sq = square(RANK_NB-1, 0); sq >= 0; sq -= FILE_NB) {

        printf("\n     |----|----|----|----|----|----|----|----|\n");
        printf("   %d ", 1 + sq / 8);

        // Print each square in a row, starting from the left
        for(int i = 0; i < 8; i++) {

            int colour = pieceColour(board->squares[sq+i]);
            int type = pieceType(board->squares[sq+i]);

            switch(colour){
                case WHITE: printf("| *%c ", PieceLabel[colour][type]); break;
                case BLACK: printf("|  %c ", PieceLabel[colour][type]); break;
                default   : printf("|    "); break;
            }
        }

        printf("|");
    }

    printf("\n     |----|----|----|----|----|----|----|----|");
    printf("\n        A    B    C    D    E    F    G    H\n");

    // Print FEN
    boardToFEN(board, fen);
    printf("\n%s\n\n", fen);
}

int boardHasNonPawnMaterial(Board *board, int turn) {
    uint64_t friendly = board->colours[turn];
    uint64_t kings = board->pieces[KING];
    uint64_t pawns = board->pieces[PAWN];
    return (friendly & (kings | pawns)) != friendly;
}

int boardKingExploded(Board *board, int colour) {
    return !(board->pieces[KING] & board->colours[colour]);
}

int boardKingsTouch(Board *board) {

    // Neither King may ever be captured while the two are adjacent, since
    // the explosion would claim both. All checks are therefore void

    const uint64_t white = board->pieces[KING] & board->colours[WHITE];
    const uint64_t black = board->pieces[KING] & board->colours[BLACK];
    return white && black && (kingAttacks(getlsb(white)) & black);
}

int boardIsDrawn(Board *board, int height) {

    // Drawn if any of the three possible cases
    return boardDrawnByFiftyMoveRule(board)
        || boardDrawnByRepetition(board, height)
        || boardDrawnByInsufficientMaterial(board);
}

int boardDrawnByFiftyMoveRule(Board *board) {

    // Fifty move rule triggered, unless checkmate came first. An exploded
    // King also takes priority, but captures always reset the counter
    return board->halfMoveCounter > 99
        && (!board->kingAttackers || legalMoveCount(board));
}

int boardDrawnByRepetition(Board *board, int height) {

    int reps = 0;

    // Look through hash histories for our moves
    for (int i = board->numMoves - 2; i >= 0; i -= 2) {

        // No draw can occur before a zeroing move
        if (i < board->numMoves - board->halfMoveCounter)
            break;

        // Check for matching hash with a two fold after the root,
        // or a three fold which occurs in part before the root move
        if (    board->history[i] == board->hash
            && (i > board->numMoves - height || ++reps == 2))
            return 1;
    }

    return 0;
}

static int cannotWin(Board *board, int colour) {

    // Same rules as Lichess and python-chess, for one side only

    const uint64_t kings   = board->pieces[KING];
    const uint64_t bishops = board->pieces[BISHOP];
    const uint64_t knights = board->pieces[KNIGHT];
    const uint64_t us      = board->colours[ colour] & ~kings;
    const uint64_t them    = board->colours[!colour] & ~kings;

    // A bare King cannot win, as it is unable to capture
    if (!us) return 1;

    // The enemy's own pieces might explode next to their King, unless there
    // are only Bishops, which are never able to capture each other
    if (them) {

        const uint64_t white = bishops & board->colours[WHITE];
        const uint64_t black = bishops & board->colours[BLACK];

        if ((us | them) != bishops) return 0;
        if (!(white & BLACK_SQUARES)) return !(black & WHITE_SQUARES);
        if (!(white & WHITE_SQUARES)) return !(black & BLACK_SQUARES);
        return 0;
    }

    // Against a bare King we must deliver a real checkmate
    if (board->pieces[QUEEN] | board->pieces[PAWN]) return 0;
    return onlyOne(us) || (us == knights && popcount(knights) <= 2);
}

int boardDrawnByInsufficientMaterial(Board *board) {

    // Quickly rule out the vast majority of positions
    if (board->pieces[PAWN] | board->pieces[QUEEN])
        if (several(board->colours[WHITE]) && several(board->colours[BLACK]))
            return 0;

    return cannotWin(board, WHITE) && cannotWin(board, BLACK);
}

uint64_t perft(Board *board, int depth) {

    Undo undo[1];
    uint64_t found = 0ull;
    uint16_t moves[MAX_MOVES];

    if (depth == 0) return 1ull;

    // Exploded positions are leaves, and have no moves
    int size = genAllPerftMoves(board, moves);
    if (depth == 1) return size;

    for (size -= 1; size >= 0; size--) {
        applyMove(board, moves[size], undo);
        found += perft(board, depth-1);
        revertMove(board, moves[size], undo);
    }

    return found;
}
