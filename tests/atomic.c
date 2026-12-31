/// Checks the invariants of the Atomic rules during random games. See `make test`

#include <stddef.h>

#define main ethereal_main
#include "../src/uci.c"
#undef main

#include "../src/bitboards.h"

#define CHECK(x) do { if (!(x)) { \
    printf("FAILED %s:%d %s\n", __FILE__, __LINE__, #x); printBoard(board); exit(1); } } while (0)

static uint64_t seed = 1;

static uint64_t rng() {
    seed ^= seed >> 12, seed ^= seed << 25, seed ^= seed >> 27;
    return seed * 2685821657736338717ull;
}

static int material(Board *board, int colour) {
    int total = 0;
    for (int pt = PAWN; pt <= QUEEN; pt++)
        total += SEEPieceValues[pt] * popcount(board->pieces[pt] & board->colours[colour]);
    return total;
}

static int find(const uint16_t *moves, int size, uint16_t move) {
    for (int i = 0; i < size; i++) if (moves[i] == move) return 1;
    return 0;
}

static int best_reply(Board *board, int to) {

    // Largest gain of any legal capture on the given square, or zero to decline
    uint16_t moves[MAX_MOVES]; int best = 0, size = genAllLegalMoves(board, moves);
    for (int i = 0; i < size; i++)
        if (moveIsCapture(board, moves[i]) && MoveTo(moves[i]) == to && MoveType(moves[i]) != ENPASS_MOVE)
            best = MAX(best, moveCaptureGain(board, moves[i]) + 1);
    return best;
}

static void check_position(Board *board, uint64_t *counts) {

    static Board copy, fresh;
    static NNUEAccumulator accum;
    char fen[256]; Undo undo[1];
    uint16_t moves[MAX_MOVES];
    int explodes = 0, size = genAllLegalMoves(board, moves);
    const int turn = board->turn;

    // Everything computed incrementally must match a new Board
    boardToFEN(board, fen);
    boardFromFEN(&fresh, fen, board->chess960);
    CHECK(fresh.hash == board->hash && fresh.threats == board->threats);
    CHECK(fresh.kingAttackers == board->kingAttackers && fresh.castleRooks == board->castleRooks);
    CHECK(!memcmp(fresh.squares, board->squares, sizeof(fresh.squares)));
    CHECK(!memcmp(fresh.pieces, board->pieces, sizeof(fresh.pieces)));
    CHECK(!memcmp(fresh.colours, board->colours, sizeof(fresh.colours)));

    // Moves from the TT are only verified using moveIsPseudoLegal()
    for (int i = 0; i < 65536; i += 1 + (rng() & 15)) {
        const uint16_t move = i;
        const int under = MoveType(move) == PROMOTION_MOVE && MovePromoPiece(move) != QUEEN;
        const int legal = moveIsLegal(board, move);
        if (legal && under && moveIsCapture(board, move)) continue;
        CHECK(legal == find(moves, size, move));
    }

    for (int i = 0; i < size; i++) {

        const int capture  = moveIsCapture(board, moves[i]);
        const int gain     = capture ? moveCaptureGain(board, moves[i]) : 0;
        const int before   = material(board, turn) - material(board, !turn);
        const int promo    = MoveType(moves[i]) == PROMOTION_MOVE;
        const int kingMove = pieceType(board->squares[MoveFrom(moves[i])]) == KING;

        CHECK(moveIsPseudoLegal(board, moves[i]));

        int low = -MATE - 1, high = MATE + 1; // Find the exact SEE
        while (low + 1 < high) {
            const int mid = (low + high) / 2;
            if (staticExchangeEvaluation(board, moves[i], mid)) low = mid; else high = mid;
        }

        memcpy(&copy, board, sizeof(Board));
        applyMove(board, moves[i], undo);
        CHECK(!boardKingExploded(board, turn));

        const int after = material(board, turn) - material(board, !turn);
        const int won   = boardKingExploded(board, !turn);
        explodes |= won;

        if (capture) CHECK(low == gain && (won ? gain == MATE : gain == after - before - 1));

        // Pins are ignored by the SEE, so it might be too pessimistic, never optimistic
        else if (MoveType(moves[i]) != CASTLE_MOVE && !kingMove) {
            const int reply = best_reply(board, MoveTo(moves[i]));
            const int exact = reply > MATE_IN_MAX ? -MATE - 1 : (promo ? after - before : 0) - reply;
            CHECK(low <= exact);
            counts[3] += low == exact, counts[4]++;
        }

        CHECK(board->thread->nnue->current->changes <= NNUE_MAX_DELTAS);
        if (!won) {
            nnue_refresh_accumulator(&accum, board);
            const int score = nnue_evaluate(board->thread, board);
            for (int c = WHITE; c <= BLACK; c++)
                CHECK(!memcmp(accum.values[c], board->thread->nnue->current->values[c], sizeof(int16_t) * NNUE_HIDDEN));
            (void) score;
        }

        revertMove(board, moves[i], undo);
        CHECK(!memcmp(&copy, board, offsetof(Board, history))); // Entries above numMoves are unused
        CHECK(!memcmp(copy.history, board->history, sizeof(uint64_t) * board->numMoves));
        counts[1]++;
    }

    const uint16_t move = kingExplosionMove(board);
    CHECK((move != NONE_MOVE) == explodes);
    CHECK(move == NONE_MOVE || (find(moves, size, move) && moveCaptureGain(board, move) == MATE));
    counts[0]++; counts[2] += explodes;
}

int main(int argc, char **argv) {

    static const char *Positions[] = {
        "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
        "r3k2r/pppq1ppp/2n1bn2/3pp3/3PP3/2N1BN2/PPPQ1PPP/R3K2R w KQkq - 0 1",
        "8/PPP4k/8/2Kpr3/8/3b4/4pppp/5R2 w - - 0 1",
        "4k3/2p1p1p1/8/1P1P1P1P/p1p1p1p1/8/1P1P1P1P/4K3 b - - 0 1",
    };

    static Board boards; Board *board = &boards;
    uint64_t counts[5] = {0};
    Undo undo[1]; uint16_t moves[MAX_MOVES];

    const int games = argc > 1 ? atoi(argv[1]) : 100;
    if (argc > 2) seed = strtoull(argv[2], NULL, 10);
    for (int i = 0; i < 8; i++) rng();

    initAttacks(); initMasks(); initSearch(); initZobrist(); tt_init(1, 2); nnue_incbin_init();
    Thread *thread = createThreadPool(1);

    for (int game = 0; game < games; game++) {

        boardFromFEN(board, Positions[game % 4], 0);
        board->thread = thread;

        for (int ply = 0; ply < 120; ply++) {
            nnue_reset_evaluator(thread->nnue, board);
            const int size = genAllLegalMoves(board, moves);
            if (size == 0) break;
            check_position(board, counts);
            applyMove(board, moves[rng() % size], undo);
        }
    }

    printf("%"PRIu64" positions, %"PRIu64" moves, %"PRIu64" with a winning explosion, "
           "SEE of quiets exact for %.2f%%\n", counts[0], counts[1], counts[2], 100.0 * counts[3] / counts[4]);
    return 0;
}
