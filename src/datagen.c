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

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "attacks.h"
#include "bitboards.h"
#include "board.h"
#include "datagen.h"
#include "move.h"
#include "movegen.h"
#include "process.h"
#include "search.h"
#include "thread.h"
#include "timeman.h"
#include "transposition.h"
#include "types.h"
#include "uci.h"

#include "nnue/nnue.h"

/// Generates training data for Bullet, as bulletformat::ChessBoard records. Games are
/// played either against ourselves or against other UCI engines. The original command
/// starts one process per thread, each having its own Transposition Table, before
/// joining their outputs into a file with the exact number of positions requested.
///
/// Every position is scored by Ethereal, including those where the opponent is to move.
/// Were we to save only our own moves, then the results of playing against stronger
/// engines would teach the network that the side to move is always losing.

enum { MAX_OPPONENTS = 8, MAX_GAME_PLIES = 1024, MAX_SAVED_SCORE = 10000, MAX_ARGS = 128, OPPONENT_TIMEOUT = 60000 };

typedef struct BulletRecord {
    uint64_t occupied;       // From the perspective of the side to move
    uint8_t pieces[16];      // 4 bits each, in LSB order. The 4th bit marks enemy pieces
    int16_t score;           // Relative to the side to move
    uint8_t result;          // Relative to the side to move. Loss, Draw, Win
    uint8_t ourKing, theirKing;
    uint8_t extra[3];
} BulletRecord;

_Static_assert(sizeof(BulletRecord) == 32, "BulletRecord must match bulletformat");

typedef struct Opponent {
    const char *path, *options;
    uint64_t nodes;
    Process *process;
    uint64_t wins, losses, draws; // From the perspective of Ethereal
} Opponent;

typedef struct Options {
    const char *out, *network, *book;
    uint64_t seed, count, nodes, softNodes, openingNodes;
    int threads, depth, hash, randomPlies, openingLimit, maxPlies, worker;
    int opponents; Opponent opponent[MAX_OPPONENTS];
} Options;

typedef struct Game {
    char start[256], moves[MAX_GAME_PLIES * 6];
    BulletRecord records[MAX_GAME_PLIES];
    uint8_t colours[MAX_GAME_PLIES];
    int length;
} Game;

enum { ONGOING = -1, BLACK_WINS = 0, DRAWN = 1, WHITE_WINS = 2, TRUNCATED = 3, FAILED = 4 };


static uint64_t next_random(uint64_t *state) {

    // SplitMix64, which gives unrelated sequences even for consecutive seeds
    uint64_t z = (*state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static void pack_position(const Board *board, int score, BulletRecord *record) {

    const int flip = board->turn == WHITE ? 0 : 56;
    int count = 0;

    memset(record, 0, sizeof(BulletRecord));

    for (int sq = 0; sq < SQUARE_NB; sq++) {

        const int piece = board->squares[sq ^ flip];
        if (piece == EMPTY) continue;

        const int theirs = pieceColour(piece) != board->turn;
        record->occupied |= 1ull << sq;
        record->pieces[count / 2] |= (pieceType(piece) | (theirs << 3)) << (4 * (count & 1));
        count++;

        // The enemy King is stored from the perspective of the enemy
        if (pieceType(piece) == KING && !theirs) record->ourKing   = sq;
        if (pieceType(piece) == KING &&  theirs) record->theirKing = sq ^ 56;
    }

    record->score = score;
}

static void play_move(Board *board, uint16_t move) {

    Undo undo[1];
    applyMove(board, move, undo);

    // Same as uciPosition(), keep only what is needed to detect repetitions
    if (board->halfMoveCounter == 0)
        board->numMoves = 0;
}

static int game_result(Board *board, int size) {

    const int loss = board->turn == WHITE ? BLACK_WINS : WHITE_WINS;

    if (boardKingExploded(board, board->turn)) return loss;
    if (size == 0) return board->kingAttackers ? loss : DRAWN;

    // With a height of zero, this only looks for threefold repetitions
    return boardIsDrawn(board, 0) ? DRAWN : ONGOING;
}

static int search_position(Thread *thread, Board *board, const Options *options, uint64_t soft, uint64_t hard, uint16_t *best) {

    static TimeManager tm;
    Limits limits = {0};

    limits.multiPV        = 1;
    limits.silent         = 1;
    limits.limitedByNodes = 1;
    limits.nodeLimit      = hard;
    limits.softNodeLimit  = soft;
    limits.limitedByDepth = 1;
    limits.depthLimit     = options->depth;
    limits.start          = get_real_time();

    tm_init(&limits, &tm);
    tt_update();
    newSearchThreadPool(thread, board, &limits, &tm);
    iterativeDeepening(thread);

    *best = thread->pvs[thread->completed].line[0];
    return thread->pvs[thread->completed].score;
}


static bool opponent_command(Opponent *opponent, const char *command, const char *reply, char *line, size_t size) {

    // Send a command, and then wait until there is a line which starts with the reply
    if (!process_write(opponent->process, command)) return false;
    while (process_read_line(opponent->process, line, size, OPPONENT_TIMEOUT))
        if (!strncmp(line, reply, strlen(reply))) return true;
    return false;
}

static bool opponent_start(Opponent *opponent) {

    char line[8192], command[4096], options[4096];
    char *argv[] = { (char*) opponent->path, NULL };

    if ((opponent->process = process_spawn(argv, true)) == NULL) return false;
    if (!opponent_command(opponent, "uci\n", "uciok", line, sizeof(line))) return false;

    process_write(opponent->process, "setoption name UCI_Variant value atomic\n");
    process_write(opponent->process, "setoption name Threads value 1\nsetoption name Hash value 16\n");

    // Options are written as Name=Value;Name=Value
    snprintf(options, sizeof(options), "%s", opponent->options ? opponent->options : "");
    for (char *option = strtok(options, ";"); option != NULL; option = strtok(NULL, ";")) {
        char *value = strchr(option, '=');
        if (value == NULL) return false;
        *value++ = '\0';
        snprintf(command, sizeof(command), "setoption name %s value %s\n", option, value);
        if (!process_write(opponent->process, command)) return false;
    }

    return opponent_command(opponent, "isready\n", "readyok", line, sizeof(line));
}

static uint16_t opponent_move(Opponent *opponent, const Game *game, Board *board) {

    static char command[sizeof(Game)];
    char line[8192], moveStr[6];
    uint16_t moves[MAX_MOVES];

    snprintf(command, sizeof(command), "position fen %s%s%s\ngo nodes %"PRIu64"\n",
        game->start, game->moves[0] ? " moves" : "", game->moves, opponent->nodes);

    if (!opponent_command(opponent, command, "bestmove ", line, sizeof(line)))
        return NONE_MOVE;

    char *token = strtok(line + strlen("bestmove "), " ");
    const int size = genAllPerftMoves(board, moves);

    for (int i = 0; token != NULL && i < size; i++) {
        moveToString(moves[i], moveStr, board->chess960);
        if (strEquals(token, moveStr)) return moves[i];
    }

    printf("info string opponent %s played an illegal move %s\n", opponent->path, token ? token : "");
    return NONE_MOVE;
}

static bool create_opening(Thread *thread, Board *board, const Options *options, char **book, int lines, uint64_t *rng) {

    uint16_t moves[MAX_MOVES], best;
    const char *fen = lines ? book[next_random(rng) % lines]
                    : "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1";

    // Play an extra move half of the time, for both sides to be first out of the book
    int plies = options->randomPlies ? options->randomPlies + (int) (next_random(rng) & 1) : 0;

    boardFromFEN(board, fen, 0);

    for (int i = 0; i <= plies; i++) {
        const int size = genAllLegalMoves(board, moves);
        if (game_result(board, size) != ONGOING) return false;
        if (i < plies) play_move(board, moves[next_random(rng) % size]);
    }

    // Verify that neither side is already winning
    resetThreadPool(thread); tt_clear(1);
    const int score = search_position(thread, board, options, options->openingNodes, options->openingNodes, &best);
    return options->openingLimit < 0 ? abs(score) < TBWIN_IN_MAX : abs(score) <= options->openingLimit;
}

static int play_game(Thread *thread, Board *board, Game *game, const Options *options, Opponent *opponent, int ourColour) {

    uint16_t moves[MAX_MOVES], move, best;
    char line[256];

    game->length = 0;
    game->moves[0] = '\0';
    boardToFEN(board, game->start);
    size_t written = 0;

    resetThreadPool(thread); tt_clear(1);

    if (opponent && !opponent_command(opponent, "ucinewgame\nisready\n", "readyok", line, sizeof(line)))
        return FAILED;

    for (int ply = 0; ; ply++) {

        const int size   = genAllLegalMoves(board, moves);
        const int result = game_result(board, size);

        if (result != ONGOING) return result;
        if (ply >= options->maxPlies) return TRUNCATED;

        const int score = search_position(thread, board, options, options->softNodes, options->nodes, &best);

        // Only save quiet positions, without any forced results. Aspiration Windows
        // may report one of their bounds, rather than the mate that is beyond it
        if (   !board->kingAttackers
            && !moveIsTactical(board, best)
            &&  abs(score) < MAX_SAVED_SCORE) {
            pack_position(board, score, &game->records[game->length]);
            game->colours[game->length++] = board->turn;
        }

        move = best;
        if (opponent && board->turn != ourColour)
            if ((move = opponent_move(opponent, game, board)) == NONE_MOVE)
                return FAILED;

        game->moves[written++] = ' ';
        moveToString(move, &game->moves[written], board->chess960);
        written += strlen(&game->moves[written]);

        play_move(board, move);
    }
}


static char** load_book(const char *path, int *lines) {

    char line[512], **book = NULL;
    int capacity = 0;

    *lines = 0;
    FILE *fin = fopen(path, "r");
    if (fin == NULL) return NULL;

    while (fgets(line, sizeof(line), fin)) {

        line[strcspn(line, "\r\n;")] = '\0';
        if (strlen(line) < 16) continue;

        if (*lines == capacity)
            book = realloc(book, sizeof(char*) * (capacity = MAX(1024, 2 * capacity)));
        book[(*lines)++] = strdup(line);
    }

    fclose(fin);
    return book;
}

static int run_worker(Options *options) {

    char name[4096];
    Board *board = malloc(sizeof(Board)), *opening = malloc(sizeof(Board));
    Game *game = malloc(sizeof(Game));
    char **book = NULL; int lines = 0;
    uint64_t saved = 0, rejected = 0, results[4] = {0};

    // Give each worker its own sequence, unrelated to those of the other seeds
    uint64_t rng = options->seed;
    rng = next_random(&rng) + options->worker;
    rng = next_random(&rng);

    if (options->book && (book = load_book(options->book, &lines)) == NULL)
        return printf("info string unable to read the book %s\n", options->book), 1;

    snprintf(name, sizeof(name), "%s.worker-%d", options->out, options->worker);
    FILE *fout = fopen(name, "wb");
    if (fout == NULL) return printf("info string unable to write to %s\n", name), 1;

    nnue_init(options->network);
    tt_init(1, options->hash);
    Thread *thread = createThreadPool(1);

    while (saved < options->count) {

        int attempts = 1;
        while (!create_opening(thread, opening, options, book, lines, &rng))
            if (rejected++, ++attempts > 10000)
                return printf("info string no opening is within the limits\n"), 1;

        // Play once with each colour when we have an opponent
        Opponent *opponent = options->opponents == 0 ? NULL
                           : &options->opponent[next_random(&rng) % options->opponents];

        for (int side = WHITE; side <= (opponent ? BLACK : WHITE) && saved < options->count; side++) {

            if (opponent && opponent->process == NULL && !opponent_start(opponent))
                return printf("info string unable to start the opponent %s\n", opponent->path), 1;

            memcpy(board, opening, sizeof(Board));
            const int result = play_game(thread, board, game, options, opponent, side);

            if (result == FAILED)
                return printf("info string the opponent %s has failed\n", opponent->path), 1;

            // Games that we do not know the result of are useless
            results[result]++;
            if (result == TRUNCATED) continue;

            if (opponent) {
                if      (result == DRAWN)                                   opponent->draws++;
                else if (result == (side == WHITE ? WHITE_WINS : BLACK_WINS)) opponent->wins++;
                else                                                        opponent->losses++;
            }

            for (int i = 0; i < game->length; i++)
                game->records[i].result = game->colours[i] == WHITE ? result : 2 - result;

            const size_t length = MIN((uint64_t) game->length, options->count - saved);
            if (fwrite(game->records, sizeof(BulletRecord), length, fout) != length)
                return printf("info string unable to write to %s\n", name), 1;
            saved += length;
        }
    }

    if (fclose(fout)) return printf("info string unable to write to %s\n", name), 1;

    printf("info string worker %d positions %"PRIu64" white %"PRIu64" black %"PRIu64" draws %"PRIu64
           " truncated %"PRIu64" rejected openings %"PRIu64"\n", options->worker, saved,
           results[WHITE_WINS], results[BLACK_WINS], results[DRAWN], results[TRUNCATED], rejected);

    for (int i = 0; i < options->opponents; i++) {
        Opponent *opponent = &options->opponent[i];
        printf("info string worker %d against %s wins %"PRIu64" losses %"PRIu64" draws %"PRIu64"\n",
            options->worker, opponent->path, opponent->wins, opponent->losses, opponent->draws);
        if (opponent->process) process_kill(opponent->process);
    }

    fflush(stdout);
    return 0;
}

static int run_parent(Options *options, int argc, char **argv) {

    char self[4096], name[4096], partial[4096], (*numbers)[2][32];
    static char buffer[1 << 16];
    bool okay = true;

    snprintf(partial, sizeof(partial), "%s.partial", options->out);
    if (!process_self_path(self, sizeof(self)))
        return printf("info string unable to find our own executable\n"), 1;

    FILE *fout = fopen(options->out, "rb");
    if (fout != NULL) return fclose(fout), printf("info string %s already exists\n", options->out), 1;

    // Never have a worker without anything to do
    const int workers = (int) MIN((uint64_t) options->threads, options->count);
    Process **processes = calloc(workers, sizeof(Process*));
    numbers = calloc(workers, sizeof(*numbers));

    for (int i = 0; i < workers; i++) {

        // Workers use the original options, followed by their own share of the work
        char *args[MAX_ARGS + 8]; int size = 0;
        const uint64_t share = options->count / workers + ((uint64_t) i < options->count % workers);

        snprintf(numbers[i][0], 32, "%d", i);
        snprintf(numbers[i][1], 32, "%"PRIu64, share);

        args[size++] = self;
        args[size++] = "atomic_datagen_worker";
        for (int j = 1; j < argc; j++) args[size++] = argv[j];
        args[size++] = "worker_index"; args[size++] = numbers[i][0];
        args[size++] = "worker_count"; args[size++] = numbers[i][1];
        args[size++] = NULL;

        if ((processes[i] = process_spawn(args, false)) == NULL)
            okay = false;
    }

    for (int i = 0; i < workers; i++)
        okay = processes[i] != NULL && process_wait(processes[i]) == 0 && okay;

    if (okay && (fout = fopen(partial, "wb")) == NULL) okay = false;

    for (int i = 0; i < workers; i++) {

        snprintf(name, sizeof(name), "%s.worker-%d", options->out, i);

        FILE *fin = okay ? fopen(name, "rb") : NULL;
        size_t length;

        if (fin != NULL) {
            while ((length = fread(buffer, 1, sizeof(buffer), fin)) > 0)
                okay = fwrite(buffer, 1, length, fout) == length && okay;
            fclose(fin);
        }

        else okay = false;

        remove(name);
    }

    if (fout != NULL) {
        okay = ftell(fout) >= 0 && okay;
        okay = fclose(fout) == 0 && okay;
        okay = okay && rename(partial, options->out) == 0;
        if (!okay) remove(partial);
    }

    free(processes); free(numbers);
    if (okay) printf("info string datagen finished with %"PRIu64" positions\n", options->count);
    else      printf("info string datagen failed\n");
    fflush(stdout);
    return okay ? 0 : 1;
}

static int datagen_usage(const char *error, const char *value) {

    printf("info string %s%s\n", error, value);
    printf("atomic_datagen [option value]...\n"
           "  seed N             Seed for the openings. Required\n"
           "  count N            Exact number of positions to save. Required\n"
           "  out FILE           File to be created. Required\n"
           "  network FILE       Network for Ethereal. Required\n"
           "  threads N          Number of games to play at once [1]\n"
           "  book FILE          Book with FENs, or NONE for the initial position [NONE]\n"
           "  random_plies N     Random moves per opening, sometimes plus one [8, or 0 with a book]\n"
           "  soft_nodes N       Do not start a new depth after N nodes [5000]\n"
           "  nodes N            Always stop after N nodes [20000]\n"
           "  depth N            Maximum depth [127]\n"
           "  hash N             Megabytes for each thread [16]\n"
           "  opening_nodes N    Nodes used to verify an opening [10000]\n"
           "  opening_limit N    Highest score for an opening. -1 to only reject mates [1000]\n"
           "  max_plies N        Discard longer games [400]\n"
           "  opponent FILE      Play against an UCI engine. Repeat it to add more engines\n"
           "  opponent_nodes N   Nodes per move for the previous opponent [5000]\n"
           "  opponent_options S Options for the previous opponent, as Name=Value;Name=Value\n");
    fflush(stdout);
    return 1;
}

static bool parse_number(const char *str, int64_t low, int64_t high, int64_t *value) {
    char *end;
    if (*str == '\0') return false;
    *value = strtoll(str, &end, 10);
    return *end == '\0' && low <= *value && *value <= high;
}

int runDatagen(int argc, char **argv) {

    const bool isWorker = strEquals(argv[0], "atomic_datagen_worker");

    // Identities from OpenBench, which are already verified by its worker
    static const char *Ignored[] = { "network_sha256", "book_sha256", "producer_sha256", "base_seed" };

    Options options = {
        .nodes = 20000, .softNodes = 5000, .openingNodes = 10000, .threads = 1, .depth = MAX_PLY - 1,
        .hash = 16, .randomPlies = -1, .openingLimit = 1000, .maxPlies = 400, .worker = -1
    };

    bool seeded = false;

    if (argc % 2 == 0 || argc > MAX_ARGS)
        return datagen_usage("options must have a value", "");

    for (int i = 1; i < argc; i += 2) {

        char *key = argv[i], *value = argv[i+1];
        Opponent *last = options.opponents ? &options.opponent[options.opponents-1] : NULL;
        int64_t number = 0; bool okay = true, ignored = false;

        for (size_t j = 0; j < sizeof(Ignored) / sizeof(Ignored[0]); j++)
            ignored |= strEquals(key, (char*) Ignored[j]);

        if (ignored) continue;

        else if (strEquals(key, "out"    )) options.out     = value;
        else if (strEquals(key, "network")) options.network = value;
        else if (strEquals(key, "book"   )) options.book    = strEquals(value, "NONE") ? NULL : value;

        else if (strEquals(key, "seed"          )) okay = parse_number(value, 0, INT64_MAX, &number), options.seed = number, seeded = true;
        else if (strEquals(key, "count"         )) okay = parse_number(value, 1, INT64_MAX, &number), options.count = number;
        else if (strEquals(key, "threads"       )) okay = parse_number(value, 1, 1024, &number), options.threads = number;
        else if (strEquals(key, "nodes"         )) okay = parse_number(value, 1, INT64_MAX, &number), options.nodes = number;
        else if (strEquals(key, "soft_nodes"    )) okay = parse_number(value, 1, INT64_MAX, &number), options.softNodes = number;
        else if (strEquals(key, "depth"         )) okay = parse_number(value, 1, MAX_PLY - 1, &number), options.depth = number;
        else if (strEquals(key, "hash"          )) okay = parse_number(value, 2, 65536, &number), options.hash = number;
        else if (strEquals(key, "random_plies"  )) okay = parse_number(value, 0, 64, &number), options.randomPlies = number;
        else if (strEquals(key, "opening_nodes" )) okay = parse_number(value, 1, INT64_MAX, &number), options.openingNodes = number;
        else if (strEquals(key, "opening_limit" )) okay = parse_number(value, -1, 30000, &number), options.openingLimit = number;
        else if (strEquals(key, "max_plies"     )) okay = parse_number(value, 1, MAX_GAME_PLIES, &number), options.maxPlies = number;

        else if (strEquals(key, "opponent")) {
            if (options.opponents == MAX_OPPONENTS) return datagen_usage("too many opponents", "");
            options.opponent[options.opponents++] = (Opponent) { .path = value, .nodes = 5000 };
        }

        else if (strEquals(key, "opponent_nodes") && last)
            okay = parse_number(value, 1, INT64_MAX, &number), last->nodes = number;

        else if (strEquals(key, "opponent_options") && last)
            last->options = value;

        else if (strEquals(key, "worker_index") && isWorker)
            okay = parse_number(value, 0, 1023, &number), options.worker = number;

        else if (strEquals(key, "worker_count") && isWorker)
            okay = parse_number(value, 1, INT64_MAX, &number), options.count = number;

        else return datagen_usage("unknown option ", key);

        if (!okay) return datagen_usage("invalid value for ", key);
    }

    if (!seeded || !options.count || !options.out || !options.network || strEquals((char*) options.network, "NONE"))
        return datagen_usage("seed, count, out and network are required", "");

    if (options.softNodes > options.nodes)
        return datagen_usage("soft_nodes cannot be larger than nodes", "");

    if (options.randomPlies < 0)
        options.randomPlies = options.book ? 0 : 8;

    if (!isWorker)
        return run_parent(&options, argc, argv);

    if (options.worker < 0)
        return datagen_usage("workers are only started by atomic_datagen", "");

    return run_worker(&options);
}

int runDatagenCommand(char *str) {

    // Split a command from the UCI interface, where quotes allow for paths with spaces

    char *argv[MAX_ARGS + 2]; int argc = 0;

    while (*str) {

        while (*str == ' ' || *str == '\t') str++;
        if (*str == '\0') break;
        if (argc > MAX_ARGS) return datagen_usage("too many options", "");

        const bool quoted = *str == '"';
        if (quoted) str++;

        argv[argc++] = str;
        while (*str && (quoted ? *str != '"' : *str != ' ' && *str != '\t')) str++;
        if (*str) *(str++) = '\0';
        else if (quoted) return datagen_usage("missing quote", "");
    }

    return runDatagen(argc, argv);
}
