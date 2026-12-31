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
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "attacks.h"
#include "bitboards.h"
#include "board.h"
#include "history.h"
#include "move.h"
#include "movegen.h"
#include "movepicker.h"
#include "nnue/nnue.h"
#include "search.h"
#include "thread.h"
#include "timeman.h"
#include "transposition.h"
#include "types.h"
#include "uci.h"
#include "windows.h"

int LMRTable[64][64];
int LateMovePruningCounts[2][11];

volatile int ABORT_SIGNAL; // Global ABORT flag for threads
volatile int IS_PONDERING; // Global PONDER flag for threads
volatile int ANALYSISMODE; // Whether to make some changes for Analysis


static void select_from_threads(Thread *threads, uint16_t *best, uint16_t *ponder, int *score) {

    /// A thread is better than another if any are true:
    /// [1] The thread has an equal depth and greater score.
    /// [2] The thread has a mate score and is closer to mate.
    /// [3] The thread has a greater depth without replacing a closer mate

    Thread *best_thread = &threads[0];

    for (int i = 1; i < threads->nthreads; i++) {

        const int best_depth = best_thread->completed;
        const int best_score = best_thread->pvs[best_depth].score;

        const int this_depth = threads[i].completed;
        const int this_score = threads[i].pvs[this_depth].score;

        if (   (this_depth == best_depth && this_score > best_score)
            || (this_score > MATE_IN_MAX && this_score > best_score))
            best_thread = &threads[i];

        if (    this_depth > best_depth
            && (this_score > best_score || best_score < MATE_IN_MAX))
            best_thread = &threads[i];
    }

    // Best and Ponder moves are simply the PV moves
    *best   = best_thread->pvs[best_thread->completed].line[0];
    *ponder = best_thread->pvs[best_thread->completed].line[1];
    *score  = best_thread->pvs[best_thread->completed].score;

    // Incomplete searches or low depth ones may result in a short PV
    if (best_thread->pvs[best_thread->completed].length < 2)
        *ponder = NONE_MOVE;

    // Report via UCI when our best thread is not the main thread
    if (best_thread != &threads[0]) {
        const int best_depth = best_thread->completed;
        best_thread->multiPV = 0;
        uciReport(best_thread, &best_thread->pvs[best_depth], -MATE, MATE);
    }
}

static void update_best_line(Thread *thread, PVariation *pv) {

    /// Upon finishing a depth, or reaching a fail-high, we update
    /// this Thread's line of best play for the newly completed depth.
    /// We store seperately the lines that we explore in multipv searches

    if (  !thread->multiPV
        || pv->score > thread->pvs[thread->completed].score) {

        thread->completed = thread->depth;
        memcpy(&thread->pvs[thread->depth], pv, sizeof(PVariation));
    }

    memcpy(&thread->mpvs[thread->multiPV], pv, sizeof(PVariation));
}

static void revert_best_line(Thread *thread) {

    /// A fail-low during occured during the search, and therefore we need
    /// to remove any fail-highs that we may have originally marked as best
    /// lines, since we now believe the line to much worse than before

    if (!thread->multiPV)
        thread->completed = thread->depth - 1;
}

static void report_multipv_lines(Thread *thread) {

    /// We've just finished a depth during a MultiPV search. Now we will
    /// once again report the lines, but this time ordering them based on
    /// their scores. It is possible, although generally unusual, for a
    /// move searched later to have a better score than an earlier move.

    for (int i = 0; i < thread->limits->multiPV; i++) {

        for (int j = i + 1; j < thread->limits->multiPV; j++) {

            if (thread->mpvs[j].score > thread->mpvs[i].score) {
                PVariation localpv;
                memcpy(&localpv,         &thread->mpvs[i], sizeof(PVariation));
                memcpy(&thread->mpvs[i], &thread->mpvs[j], sizeof(PVariation));
                memcpy(&thread->mpvs[j], &localpv        , sizeof(PVariation));
            }
        }
    }

    for (thread->multiPV = 0; thread->multiPV < thread->limits->multiPV; thread->multiPV++)
        uciReport(thread->threads, &thread->mpvs[thread->multiPV], -MATE, MATE);
}


void initSearch() {

    // Init Late Move Reductions Table
    for (int depth = 1; depth < 64; depth++)
        for (int played = 1; played < 64; played++)
            LMRTable[depth][played] = 0.7844 + log(depth) * log(played) / 2.4696;

    for (int depth = 1; depth <= 10; depth++) {
        LateMovePruningCounts[0][depth] = 2.0767 + 0.3743 * depth * depth;
        LateMovePruningCounts[1][depth] = 3.8733 + 0.7124 * depth * depth;
    }
}

void *start_search_threads(void *arguments) {

    // Unpack the UCIGoStruct that was cast to void*
    Thread *threads =  ((UCIGoStruct*) arguments)->threads;
    Board  *board   =  ((UCIGoStruct*) arguments)->board;
    Limits *limits  = &((UCIGoStruct*) arguments)->limits;

    int score;
    char str[6];
    uint16_t best = NONE_MOVE, ponder = NONE_MOVE;

    // Execute search, setting best and ponder moves
    getBestMove(threads, board, limits, &best, &ponder, &score);

    // UCI spec does not want reports until out of pondering
    while (IS_PONDERING);

    // Report best move ( we should always have one )
    moveToString(best, str, board->chess960);
    printf("bestmove %s", str);

    // Report ponder move ( if we have one )
    if (ponder != NONE_MOVE) {
        moveToString(ponder, str, board->chess960);
        printf(" ponder %s", str);
    }

    // Make sure this all gets reported
    printf("\n"); fflush(stdout);

    return NULL;
}

void getBestMove(Thread *threads, Board *board, Limits *limits, uint16_t *best, uint16_t *ponder, int *score) {

    pthread_t pthreads[threads->nthreads];
    TimeManager tm = {0}; tm_init(limits, &tm);

    // Minor house keeping for starting a search
    tt_update(); // Table has an age component
    ABORT_SIGNAL = 0; // Otherwise Threads will exit
    newSearchThreadPool(threads, board, limits, &tm);

    // Create a new thread for each of the helpers and reuse the current
    // thread for the main thread, which avoids some overhead and saves
    // us from having the current thread eating CPU time while waiting
    for (int i = 1; i < threads->nthreads; i++)
        pthread_create(&pthreads[i], NULL, &iterativeDeepening, &threads[i]);
    iterativeDeepening((void*) &threads[0]);

    // When the main thread exits it should signal for the helpers to
    // shutdown. Wait until all helpers have finished before moving on
    ABORT_SIGNAL = 1;
    for (int i = 1; i < threads->nthreads; i++)
        pthread_join(pthreads[i], NULL);

    // Pick the best of our completed threads
    select_from_threads(threads, best, ponder, score);
}

void* iterativeDeepening(void *vthread) {

    Thread *const thread  = (Thread*) vthread;
    TimeManager *const tm = thread->tm;
    Limits *const limits  = thread->limits;
    const int mainThread  = thread->index == 0;

    // Bind when we expect to deal with NUMA
    if (thread->nthreads > 8)
        bindThisThread(thread->index);

    // Perform iterative deepening until exit conditions
    for (thread->depth = 1; thread->depth < MAX_PLY; thread->depth++) {

        // If we abort to here, we stop searching
        #if defined(_WIN32) || defined(_WIN64)
        if (_setjmp(thread->jbuffer, NULL)) break;
        #else
        if (setjmp(thread->jbuffer)) break;
        #endif

        // Perform a search for the current depth for each requested line of play
        for (thread->multiPV = 0; thread->multiPV < limits->multiPV; thread->multiPV++)
            aspirationWindow(thread);

        // Helper threads need not worry about time and search info updates
        if (!mainThread) continue;

        // We delay reporting during MultiPV searches
        if (limits->multiPV > 1) report_multipv_lines(thread);

        // Update clock based on score and pv changes
        tm_update(thread, limits, tm);

        // Don't want to exit while pondering
        if (IS_PONDERING) continue;

        // Check for termination by any of the possible limits
        if (   (limits->limitedBySelf  && tm_finished(thread, tm))
            || (limits->limitedByDepth && thread->depth >= limits->depthLimit)
            || (limits->softNodeLimit  && thread->nodes >= limits->softNodeLimit)
            || (limits->limitedByTime  && elapsed_time(tm) >= limits->timeLimit))
            break;
    }

    return NULL;
}

void aspirationWindow(Thread *thread) {

    PVariation pv;
    int depth  = thread->depth;
    int alpha  = -MATE, beta = MATE, delta = WindowSize;
    int report = !thread->index && thread->limits->multiPV == 1 && !thread->limits->silent;

    // After a few depths use a previous result to form the window
    if (thread->depth >= WindowDepth) {
        alpha = MAX(-MATE, thread->pvs[thread->completed].score - delta);
        beta  = MIN( MATE, thread->pvs[thread->completed].score + delta);
    }

    while (1) {

        // Perform a search and consider reporting results
        pv.score = search(thread, &pv, alpha, beta, MAX(1, depth), FALSE);
        if (   (report && pv.score > alpha && pv.score < beta)
            || (report && elapsed_time(thread->tm) >= WindowTimerMS))
            uciReport(thread->threads, &pv, alpha, beta);

        // Search returned a result within our window
        if (pv.score > alpha && pv.score < beta) {
            thread->bestMoves[thread->multiPV] = pv.line[0];
            update_best_line(thread, &pv);
            return;
        }

        // Search failed low, adjust window and reset depth
        if (pv.score <= alpha) {
            beta  = (alpha + beta) / 2;
            alpha = MAX(-MATE, alpha - delta);
            depth = thread->depth;
            revert_best_line(thread);
        }

        // Search failed high, adjust window and reduce depth
        else if (pv.score >= beta) {
            beta = MIN(MATE, beta + delta);
            depth = depth - (abs(pv.score) <= MATE / 2);
            update_best_line(thread, &pv);
        }

        // Expand the search window
        delta = delta + delta / 2;
    }
}

int search(Thread *thread, PVariation *pv, int alpha, int beta, int depth, bool cutnode) {

    Board *const board   = &thread->board;
    NodeState *const ns  = &thread->states[thread->height];

    const int PvNode     = (alpha != beta - 1);
    const int RootNode   = (thread->height == 0);

    int hist = 0, cmhist = 0, fmhist = 0;
    int movesSeen = 0, quietsPlayed = 0, capturesPlayed = 0, played = 0;
    int ttHit = 0, ttValue = 0, ttEval = VALUE_NONE, ttDepth = 0, ttBound = 0;
    int R, newDepth, rAlpha, rBeta, oldAlpha = alpha;
    int inCheck, blastThreat, isQuiet, improving, extension, singular, skipQuiets = 0;
    int eval, value, best = -MATE, seeMargin[2];
    uint16_t move, ttMove = NONE_MOVE, bestMove = NONE_MOVE;
    uint16_t quietsTried[MAX_MOVES], capturesTried[MAX_MOVES];
    bool doFullSearch;
    PVariation lpv;

    // Step 1. Quiescence Search. Perform a search using mostly tactical
    // moves to reach a more stable position for use as a static evaluation
    if (depth <= 0 && !board->kingAttackers)
        return qsearch(thread, pv, alpha, beta);

    // Ensure a fresh PV
    pv->length = 0;

    // Ensure positive depth
    depth = MAX(0, depth);

    // Updates for UCI reporting
    thread->seldepth = RootNode ? 0 : MAX(thread->seldepth, thread->height);
    thread->nodes++;

    // Step 2. Abort Check. Exit the search if signaled by main thread or the
    // UCI thread, or if the search time has expired outside pondering mode
    if (   (ABORT_SIGNAL && thread->depth > 1)
        || (tm_stop_early(thread) && !IS_PONDERING))
        longjmp(thread->jbuffer, 1);

    // Step 3. Check for early exit conditions. Don't take early exits in
    // the RootNode, since this would prevent us from having a best move
    if (!RootNode) {

        // Our King was exploded by the previous move, which ends the game
        if (boardKingExploded(board, board->turn)) return -MATE + thread->height;

        // Draw Detection. Check for the fifty move rule, repetition, or insufficient
        // material. Add variance to the draw score, to avoid blindness to 3-fold lines
        if (boardIsDrawn(board, thread->height)) return 1 - (thread->nodes & 2);

        // Check to see if we have exceeded the maxiumum search draft
        if (thread->height >= MAX_PLY)
            return board->kingAttackers ? 0 : evaluateBoard(thread, board);

        // Win on the spot if we can explode the enemy King. There is
        // no need to look at any other moves, nor any need to go deeper
        if ((move = kingExplosionMove(board)) != NONE_MOVE) {
            pv->length = 1;
            pv->line[0] = move;
            return MATE - thread->height - 1;
        }

        // Mate Distance Pruning. Check to see if this line is so
        // good, or so bad, that being mated in the ply, or  mating in
        // the next one, would still not create a more extreme line
        rAlpha = MAX(alpha, -MATE + thread->height);
        rBeta  = MIN(beta ,  MATE - thread->height - 1);
        if (rAlpha >= rBeta) return rAlpha;
    }

    // Don't probe the TT or TB during singluar searches
    if (ns->excluded != NONE_MOVE)
        goto search_init_goto;

    // Step 4. Probe the Transposition Table, adjust the value, and consider cutoffs
    if ((ttHit = tt_probe(board->hash, thread->height, &ttMove, &ttValue, &ttEval, &ttDepth, &ttBound))) {

        // Only cut with a greater depth search, and do not return
        // when in a PvNode, unless we would otherwise hit a qsearch
        if (    ttDepth >= depth
            && (depth == 0 || !PvNode)
            && (cutnode || ttValue <= alpha)) {

            // Table is exact or produces a cutoff
            if (    ttBound == BOUND_EXACT
                || (ttBound == BOUND_LOWER && ttValue >= beta)
                || (ttBound == BOUND_UPPER && ttValue <= alpha))
                return ttValue;
        }

        // An entry coming from one depth lower than we would accept for a cutoff will
        // still be accepted if it appears that failing low will trigger a research.
        if (   !PvNode
            &&  ttDepth >= depth - 1
            && (ttBound & BOUND_UPPER)
            && (cutnode || ttValue <= alpha)
            &&  ttValue + TTResearchMargin <= alpha)
            return alpha;
    }

    // Step 5. Syzygy probing was removed, as the tables are not valid for Atomic

    // Step 6. Initialize flags and values used by pruning and search methods
    search_init_goto:

    // We can grab in check based on the already computed king attackers bitboard
    inCheck = !!board->kingAttackers;

    // Our King may be exploded next move when a piece beside it is attacked. The
    // static evaluation has no idea of this, even though we are not in check
    blastThreat = !!(  board->threats & board->colours[board->turn]
                     & kingAttacks(getlsb(board->pieces[KING] & board->colours[board->turn])));

    // Save a history of the static evaluations when not checked
    eval = ns->eval = inCheck ? VALUE_NONE
         : ttEval != VALUE_NONE ? ttEval : evaluateBoard(thread, board);

    // Static Exchange Evaluation Pruning Margins
    seeMargin[0] = SEENoisyMargin * depth * depth;
    seeMargin[1] = SEEQuietMargin * depth;

    // Improving if our static eval increased in the last move
    improving = !inCheck && eval > (ns-2)->eval;

    // Reset Killer moves for our children
    thread->killers[thread->height+1][0] = NONE_MOVE;
    thread->killers[thread->height+1][1] = NONE_MOVE;

    // Track the # of double extensions in this line
    ns->dextensions = RootNode ? 0 : (ns-1)->dextensions;

    // Beta value for ProbCut Pruning
    rBeta = MIN(beta + ProbCutMargin, MATE - MAX_PLY - 1);

    // Toss the static evaluation into the TT if we won't overwrite something
    if (!ttHit && !inCheck && !ns->excluded)
        tt_store(board->hash, thread->height, NONE_MOVE, VALUE_NONE, eval, 0, BOUND_NONE);

    // ------------------------------------------------------------------------
    // All elo estimates as of Ethereal 11.80, @ 12s+0.12 @ 1.275mnps
    // ------------------------------------------------------------------------

    // Step 7 (~32 elo). Beta Pruning / Reverse Futility Pruning / Static
    // Null Move Pruning. If the eval is well above beta, defined by a depth
    // dependent margin, then we assume the eval will hold above beta
    if (   !PvNode
        && !inCheck
        && !blastThreat
        && !ns->excluded
        &&  depth <= BetaPruningDepth
        &&  eval - BetaMargin * MAX(0, (depth - improving)) >= beta)
        return eval;

    // Step 8 (~3 elo). Alpha Pruning for main search loop. The idea is
    // that for low depths if eval is so bad that even a large static
    // bonus doesn't get us beyond alpha, then eval will hold below alpha
    if (   !PvNode
        && !inCheck
        && !ns->excluded
        &&  depth <= AlphaPruningDepth
        &&  eval + AlphaMargin <= alpha)
        return eval;

    // Step 9 (~93 elo). Null Move Pruning. If our position is so strong
    // that giving our opponent a double move still allows us to maintain
    // beta, then we can prune early with some safety. Do not try NMP when
    // it appears that a TT entry suggests it will fail immediately
    if (   !PvNode
        && !inCheck
        && !ns->excluded
        &&  eval >= beta
        && (ns-1)->move != NULL_MOVE
        &&  depth >= NullMovePruningDepth
        &&  boardHasNonPawnMaterial(board, board->turn)
        && (!ttHit || !(ttBound & BOUND_UPPER) || ttValue >= beta)) {

        // Dynamic R based on Depth, Eval, and Tactical state
        R = 4 + depth / 5 + MIN(3, (eval - beta) / 191) + (ns-1)->tactical;

        apply(thread, board, NULL_MOVE);
        value = -search(thread, &lpv, -beta, -beta+1, depth-R, !cutnode);
        revert(thread, board, NULL_MOVE);

        // Don't return unproven TB-Wins or Mates
        if (value >= beta)
            return (value > TBWIN_IN_MAX) ? beta : value;
    }

    // Step 10 (~9 elo). Probcut Pruning. If we have a good capture that causes a
    // cutoff with an adjusted beta value at a reduced search depth, we expect that
    // it will cause a similar cutoff at this search depth, with a normal beta value
    if (   !PvNode
        && !inCheck
        && !ns->excluded
        &&  depth >= ProbCutDepth
        &&  abs(beta) < TBWIN_IN_MAX
        && (!ttHit || ttValue >= rBeta || ttDepth < depth - 3)) {

        // Try tactical moves which maintain rBeta.
        init_noisy_picker(&ns->mp, thread, ttMove, rBeta - eval);
        while ((move = select_next(&ns->mp, thread, 1)) != NONE_MOVE) {

            // Apply move, skip if move is illegal
            if (apply(thread, board, move)) {

                // For high depths, verify the move first with a qsearch
                if (depth >= 2 * ProbCutDepth)
                    value = -qsearch(thread, &lpv, -rBeta, -rBeta+1);

                // For low depths, or after the above, verify with a reduced search
                if (depth < 2 * ProbCutDepth || value >= rBeta)
                    value = -search(thread, &lpv, -rBeta, -rBeta+1, depth-4, !cutnode);

                // Revert the board state
                revert(thread, board, move);

                // Store an entry if we don't have a better one already
                if (value >= rBeta && (!ttHit || ttDepth < depth - 3))
                    tt_store(board->hash, thread->height, move, value, eval, depth-3, BOUND_LOWER);

                // Probcut failed high verifying the cutoff
                if (value >= rBeta) return value;
            }
        }
    }

    // Step 11. Internal Iterative Reductions. Artifically lower the depth on cutnodes
    // that are high enough up in the search tree that we would expect to have found
    // a Transposition. This is a modernized approach to Internal Iterative Deepening
    if (    depth >= 7
        && (PvNode || cutnode)
        && (ttMove == NONE_MOVE || ttDepth + 4 < depth))
        depth -= 1;

    // Step 12. Initialize the Move Picker and being searching through each
    // move one at a time, until we run out or a move generates a cutoff. We
    // reuse an already initialized MovePicker to verify Singular Extension
    if (!ns->excluded) init_picker(&ns->mp, thread, ttMove);
    while ((move = select_next(&ns->mp, thread, skipQuiets)) != NONE_MOVE) {

        const uint64_t starting_nodes = thread->nodes;

        // MultiPV and UCI searchmoves may limit our search options
        if (RootNode && moveExaminedByMultiPV(thread, move)) continue;
        if (RootNode &&    !moveIsInRootMoves(thread, move)) continue;

        // Track Moves Seen for Late Move Pruning
        movesSeen += 1;
        isQuiet = !moveIsTactical(board, move);

        // All moves have one or more History scores
        hist = !isQuiet ? get_capture_history(thread, move)
             : get_quiet_history(thread, move, &cmhist, &fmhist);

        // Step 13 (~80 elo). Late Move Pruning / Move Count Pruning. If we
        // have seen many moves in this position already, and we don't expect
        // anything from this move, we can skip all the remaining quiets
        if (   best > -TBWIN_IN_MAX
            && depth <= LateMovePruningDepth
            && movesSeen >= LateMovePruningCounts[improving][depth])
            skipQuiets = 1;

        // Step 14 (~175 elo). Quiet Move Pruning. Prune any quiet move that meets one
        // of the criteria below, only after proving a non mated line exists
        if (isQuiet && best > -TBWIN_IN_MAX) {

            // Base LMR reduced depth value that we expect to use later
            int lmrDepth = MAX(0, depth - LMRTable[MIN(depth, 63)][MIN(played, 63)]);
            int fmpMargin = FutilityMarginBase + lmrDepth * FutilityMarginPerDepth;

            // Step 14A (~3 elo). Futility Pruning. If our score is far below alpha,
            // and we don't expect anything from this move, we can skip all other quiets
            if (   !inCheck
                &&  eval + fmpMargin <= alpha
                &&  lmrDepth <= FutilityPruningDepth
                &&  hist < FutilityPruningHistoryLimit[improving])
                skipQuiets = 1;

            // Step 14B (~2.5 elo). Futility Pruning. If our score is not only far
            // below alpha but still far below alpha after adding the Futility Margin,
            // we can somewhat safely skip all quiet moves after this one
            if (   !inCheck
                &&  lmrDepth <= FutilityPruningDepth
                &&  eval + fmpMargin + FutilityMarginNoHistory <= alpha)
                skipQuiets = 1;

            // Step 14C (~10 elo). Continuation Pruning. Moves with poor counter
            // or follow-up move history are pruned near the leaf nodes of the search
            if (   ns->mp.stage > STAGE_COUNTER_MOVE
                && lmrDepth <= ContinuationPruningDepth[improving]
                && MIN(cmhist, fmhist) < ContinuationPruningHistoryLimit[improving])
                continue;
        }

        // Step 15 (~42 elo). Static Exchange Evaluation Pruning. Prune moves which fail
        // to beat a depth dependent SEE threshold. The use of the Move Picker's stage
        // is a speedup, which assumes that good noisy moves have a positive SEE
        if (    best > -TBWIN_IN_MAX
            &&  depth <= SEEPruningDepth
            &&  ns->mp.stage > STAGE_GOOD_NOISY
            && !staticExchangeEvaluation(board, move, seeMargin[isQuiet] - hist / 128))
            continue;

        // Apply move, skip if move is illegal
        if (!apply(thread, board, move))
            continue;

        played += 1;
        if (isQuiet) quietsTried[quietsPlayed++] = move;
        else capturesTried[capturesPlayed++] = move;

        // The UCI spec allows us to output information about the current move
        // that we are going to search. We only do this from the main thread,
        // and we wait a few seconds in order to avoid floiding the output
        if (RootNode && !thread->index && !thread->limits->silent && elapsed_time(thread->tm) > CurrmoveTimerMS)
            uciReportCurrentMove(board, move, played + thread->multiPV, thread->depth);

        // Identify moves which are candidate singular moves
        singular =  !RootNode
                 &&  depth >= 8
                 &&  move == ttMove
                 &&  ttDepth >= depth - 3
                 && (ttBound & BOUND_LOWER);

        // Step 16 (~60 elo). Extensions. Search an additional ply when the move comes from the
        // Transposition Table and appears to beat all other moves by a fair margin. Otherwise,
        // extend for any position where our King is checked.

        extension = singular ? singularity(thread, ttMove, ttValue, depth, PvNode, alpha, beta, cutnode) : inCheck;
        newDepth = depth + (!RootNode ? extension : 0);
        if (extension > 1) ns->dextensions++;

        // Step 17. MultiCut. Sometimes candidate Singular moves are shown to be non-Singular.
        // If this happens, and the rBeta used is greater than beta, then we have multiple moves
        // which appear to beat beta at a reduced depth. singularity() sets the stage to STAGE_DONE

        if (ns->mp.stage == STAGE_DONE)
            return MAX(ttValue - depth, -MATE);

        if (depth > 2 && played > 1) {

            // Step 18A (~249 elo). Quiet Late Move Reductions. Reduce the search depth
            // of Quiet moves after we've explored the main line. If a reduced search
            // manages to beat alpha, against our expectations, we perform a research

            if (isQuiet) {

                // Use the LMR Formula as a starting point
                R  = LMRTable[MIN(depth, 63)][MIN(played, 63)];

                // Increase for non PV, non improving
                R += !PvNode + !improving;

                // Increase for King moves that evade checks
                R += inCheck && pieceType(board->squares[MoveTo(move)]) == KING;

                // Reduce for Killers and Counters
                R -= ns->mp.stage < STAGE_QUIET;

                // Adjust based on history scores
                R -= hist / 6167;
            }

            // Step 18B (~3 elo). Noisy Late Move Reductions. The same as Step 18A, but
            // only applied to Tactical moves, based mostly on the Capture History scores

            else {

                // Initialize R based on Capture History
                R = 3 - (hist / 4952);

                // Reduce for moves that give check
                R -= !!board->kingAttackers;
            }

            // Don't extend or drop into QS
            R = MIN(depth - 1, MAX(R, 1));

            // Perform reduced depth search on a Null Window
            value = -search(thread, &lpv, -alpha-1, -alpha, newDepth-R, true);

            if (value > alpha && R > 1) {

                const int lmrDepth = newDepth - R;

                // Never go deeper far beyond the nominal depth, as untrained
                // Networks would otherwise trigger this again on every ply
                newDepth += value > best + 35 && thread->height < 2 * thread->depth;
                newDepth -= value < best + newDepth;

                if (newDepth - 1 > lmrDepth)
                    value = -search(thread, &lpv, -alpha-1, -alpha, newDepth-1, !cutnode);

                doFullSearch = false;
            }

            // Abandon searching here if we could not beat alpha
            else doFullSearch = value > alpha && R != 1;
        }

        else doFullSearch = !PvNode || played > 1;

        // Full depth search on a null window
        if (doFullSearch)
            value = -search(thread, &lpv, -alpha-1, -alpha, newDepth-1, !cutnode);

        // Full depth search on a full window for some PvNodes
        if (PvNode && (played == 1 || value > alpha))
            value = -search(thread, &lpv, -beta, -alpha, newDepth-1, FALSE);

        // Revert the board state
        revert(thread, board, move);

        // Reset the extension tracker
        if (extension > 1) ns->dextensions--;

        // Track where nodes were spent in the Main thread at the Root
        if (RootNode && !thread->index)
            thread->tm->nodes[move] += thread->nodes - starting_nodes;

        // Step 19. Update search stats for the best move and its value. Update
        // our lower bound (alpha) if exceeded, and also update the PV in that case
        if (value > best) {

            best = value;
            bestMove = move;

            if (value > alpha) {
                alpha = value;

                // Copy our child's PV and prepend this move to it
                pv->length = 1 + lpv.length;
                pv->line[0] = move;
                memcpy(pv->line + 1, lpv.line, sizeof(uint16_t) * lpv.length);

                // Search failed high
                if (alpha >= beta) break;
            }
        }
    }

    // Step 20 (~760 elo). Update History counters on a fail high for a quiet move.
    // We also update Capture History Heuristics, which augment or replace MVV-LVA.

    if (best >= beta && !moveIsTactical(board, bestMove))
        update_history_heuristics(thread, quietsTried, quietsPlayed, depth);

    if (best >= beta)
        update_capture_histories(thread, bestMove, capturesTried, capturesPlayed, depth);

    // Step 21. Stalemate and Checkmate detection. If no moves were found to
    // be legal then we are either mated or stalemated, For mates, return a
    // score based on how far or close the mate is to the root position
    if (played == 0) return inCheck ? -MATE + thread->height : 0;

    // Step 23. Store results of search into the Transposition Table. We do not overwrite
    // the Root entry from the first line of play we examined. We also don't store into the
    // Transposition Table while attempting to veryify singularities
    if (!ns->excluded && (!RootNode || !thread->multiPV)) {
        ttBound  = best >= beta    ? BOUND_LOWER
                 : best > oldAlpha ? BOUND_EXACT : BOUND_UPPER;
        bestMove = ttBound == BOUND_UPPER ? NONE_MOVE : bestMove;
        tt_store(board->hash, thread->height, bestMove, best, eval, depth, ttBound);
    }

    return best;
}

int qsearch(Thread *thread, PVariation *pv, int alpha, int beta) {

    Board *const board  = &thread->board;
    NodeState *const ns = &thread->states[thread->height];

    int eval, value, best, oldAlpha = alpha;
    int ttHit, ttValue = 0, ttEval = VALUE_NONE, ttDepth = 0, ttBound = 0;
    uint16_t move, ttMove = NONE_MOVE, bestMove = NONE_MOVE;
    PVariation lpv;

    // Ensure a fresh PV
    pv->length = 0;

    // Updates for UCI reporting
    thread->seldepth = MAX(thread->seldepth, thread->height);
    thread->nodes++;

    // Step 1. Abort Check. Exit the search if signaled by main thread or the
    // UCI thread, or if the search time has expired outside pondering mode
    if (   (ABORT_SIGNAL && thread->depth > 1)
        || (tm_stop_early(thread) && !IS_PONDERING))
        longjmp(thread->jbuffer, 1);

    // Our King was exploded by the previous move, which ends the game
    if (boardKingExploded(board, board->turn)) return -MATE + thread->height;

    // Step 2. Draw Detection. Check for the fifty move rule, repetition, or insufficient
    // material. Add variance to the draw score, to avoid blindness to 3-fold lines
    if (boardIsDrawn(board, thread->height)) return 1 - (thread->nodes & 2);

    // Win on the spot if we can explode the enemy King
    if (thread->height < MAX_PLY && (move = kingExplosionMove(board)) != NONE_MOVE) {
        pv->length = 1;
        pv->line[0] = move;
        return MATE - thread->height - 1;
    }

    // Step 3. Max Draft Cutoff. If we are at the maximum search draft,
    // then end the search here with a static eval of the current board
    if (thread->height >= MAX_PLY)
        return evaluateBoard(thread, board);

    // Step 4. Probe the Transposition Table, adjust the value, and consider cutoffs
    if ((ttHit = tt_probe(board->hash, thread->height, &ttMove, &ttValue, &ttEval, &ttDepth, &ttBound))) {

        // Table is exact or produces a cutoff
        if (    ttBound == BOUND_EXACT
            || (ttBound == BOUND_LOWER && ttValue >= beta)
            || (ttBound == BOUND_UPPER && ttValue <= alpha))
            return ttValue;
    }

    // Save a history of the static evaluations
    eval = ns->eval = ttEval != VALUE_NONE
                    ? ttEval : evaluateBoard(thread, board);

    // Toss the static evaluation into the TT if we won't overwrite something
    if (!ttHit && !board->kingAttackers)
        tt_store(board->hash, thread->height, NONE_MOVE, VALUE_NONE, eval, 0, BOUND_NONE);

    // Step 5. Eval Pruning. If a static evaluation of the board will
    // exceed beta, then we can stop the search here. Also, if the static
    // eval exceeds alpha, we can call our static eval the new alpha
    best = eval;
    alpha = MAX(alpha, eval);
    if (alpha >= beta) return eval;

    // Step 6. Delta Pruning. Even the best possible capture and or promotion
    // combo, with a minor boost for pawn captures, would still fail to cover
    // the distance between alpha and the evaluation. Playing a move is futile.
    if (MAX(QSDeltaMargin, moveBestCaseValue(board)) < alpha - eval)
        return eval;

    // Step 7. Move Generation and Looping. Generate all tactical moves
    // and return those which are winning via SEE, and also strong enough
    // to beat the margin computed in the Delta Pruning step found above
    init_noisy_picker(&ns->mp, thread, NONE_MOVE, MAX(1, alpha - eval - QSSeeMargin));
    while ((move = select_next(&ns->mp, thread, 1)) != NONE_MOVE) {

        // Captures have an exact outcome. For the remaining promotions,
        // use the worst case where we immediately lose our piece
        int pessimism = moveIsCapture(board, move) ? moveCaptureGain(board, move)
                      : -SEEPieceValues[PAWN];

        // Search the next ply if the move is legal
        if (!apply(thread, board, move)) continue;

        // Short-circuit QS and assume a stand-pat matches the SEE,
        // unless our opponent is able to explode our King in return
        if (    eval + pessimism > beta
            &&  abs(eval + pessimism) < MATE / 2
            && !boardKingExploded(board, board->turn)
            &&  kingExplosionMove(board) == NONE_MOVE) {
            revert(thread, board, move);
            pv->length = 1;
            pv->line[0] = move;
            return beta;
        }

        value = -qsearch(thread, &lpv, -beta, -alpha);
        revert(thread, board, move);

        // Improved current value
        if (value > best) {

            best = value;
            bestMove = move;

            // Improved current lower bound
            if (value > alpha) {
                alpha = value;

                // Update the Principle Variation
                pv->length = 1 + lpv.length;
                pv->line[0] = move;
                memcpy(pv->line + 1, lpv.line, sizeof(uint16_t) * lpv.length);
            }

            // Search has failed high
            if (alpha >= beta)
                break;
        }
    }

    // Step 8. Store results of search into the Transposition Table.
    ttBound = best >= beta    ? BOUND_LOWER
            : best > oldAlpha ? BOUND_EXACT : BOUND_UPPER;
    tt_store(board->hash, thread->height, bestMove, best, eval, 0, ttBound);

    return best;
}

int staticExchangeEvaluation(Board *board, uint16_t move, int threshold) {

    /// Captures explode the capturing piece, so there are no sequences of captures on a
    /// square as there are in the original game. We only need to see one explosion: either
    /// that of our own capture, or that of the best reply to a quiet move. The idea is from
    /// MultiVariant-Stockfish and Atomic-Stockfish, with the addition of all move types

    const int from = MoveFrom(move), to = MoveTo(move), type = MoveType(move);

    // Our own explosion is all there is to a capture
    if (moveIsCapture(board, move))
        return moveCaptureGain(board, move) >= threshold;

    // Assume that Castling is always a safe move
    if (type == CASTLE_MOVE)
        return threshold <= 0;

    // The opponent may ignore our piece, so we never gain more than a promotion
    const int piece = type == PROMOTION_MOVE ? MovePromoPiece(move) : pieceType(board->squares[from]);
    const int base  = type == PROMOTION_MOVE ? SEEPieceValues[piece] - SEEPieceValues[PAWN] : 0;
    if (base < threshold) return 0;

    // Let occupied suppose that the move was actually made
    const uint64_t kings    = board->pieces[KING];
    const uint64_t us       = board->colours[ board->turn];
    const uint64_t them     = board->colours[!board->turn];
    const uint64_t occupied = ((us | them) ^ (1ull << from)) | (1ull << to);

    // Everything that would explode alongside the piece which we've just moved
    const uint64_t ring = kingAttacks(to) & occupied & ~board->pieces[PAWN];

    // Our piece is immune while next to the enemy King
    if (ring & them & kings) return 1;

    // Find all of the pieces that are able to capture us
    uint64_t attackers = allAttackersToSquare(board, occupied, to) & occupied & them & ~kings;
    if (!attackers) return 1;

    // Anything next to our King is a target for a decisive explosion. A King can
    // never be captured directly, as that would have been an illegal move anyway
    if (piece != KING && (ring & us & kings)) return 0;

    // Start with everything that explodes regardless of the attacker
    int loss = SEEPieceValues[piece];
    for (int pt = KNIGHT; pt <= QUEEN; pt++)
        loss += SEEPieceValues[pt] * ( popcount(ring & us   & board->pieces[pt])
                                     - popcount(ring & them & board->pieces[pt]));

    // Attackers inside of the explosion are already part of the loss. Otherwise,
    // our opponent also has to give up their least valuable attacker
    if (!(attackers & ring))
        for (int pt = PAWN; pt <= QUEEN; pt++)
            if (attackers & board->pieces[pt])
              { loss -= SEEPieceValues[pt]; break; }

    return base - MAX(0, loss) >= threshold;
}

int singularity(Thread *thread, uint16_t ttMove, int ttValue, int depth, int PvNode, int alpha, int beta, bool cutnode) {

    Board *const board  = &thread->board;
    NodeState *const ns = &thread->states[thread->height-1];

    PVariation lpv; lpv.length = 0;
    int value, rBeta = MAX(ttValue - depth, -MATE);

    // Table move was already applied
    revert(thread, board, ttMove);

    // Search on a null rBeta window, excluding the tt-move
    ns->excluded = ttMove;
    value = search(thread, &lpv, rBeta-1, rBeta, (depth - 1) / 2, cutnode);
    ns->excluded = NONE_MOVE;

    // We reused the Move Picker, so make sure we cleanup
    ns->mp.stage = STAGE_TABLE + 1;

    // MultiCut. We signal the Move Picker to terminate the search
    if (value >= rBeta && rBeta >= beta)
        ns->mp.stage = STAGE_DONE;

    // Reapply the table move we took off
    else applyLegal(thread, board, ttMove);

    bool double_extend = !PvNode
                      &&  value < rBeta - 16
                      && (ns-1)->dextensions <= 6;

    return double_extend    ?  2 // Double extension in some non-pv nodes
         : value < rBeta    ?  1 // Singular due to no cutoffs produced
         : ttValue >= beta  ? -1 // Potential multi-cut even at current depth
         : ttValue <= alpha ? -1 // Negative extension if ttValue was already failing-low
         : 0;                    // Not singular, and unlikely to produce a cutoff
}
