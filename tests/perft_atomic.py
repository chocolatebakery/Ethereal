"""Compare Ethereal-Atomic against python-chess, using positions from random games.

    python tests/perft_atomic.py path/to/Ethereal [seed] [games]
"""
import random
import subprocess
import sys

import chess
import chess.variant

KNOWN = [ # The last three have Rooks on unusual squares
    ('rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1', [20, 400, 8902, 197326, 4864979]),
    ('rn2kb1r/1pp1p2p/p2q1pp1/3P4/2P3b1/4PN2/PP3PPP/R2QKB1R b KQkq - 0 1', [40, 1238, 45237, 1434825]),
    ('rn1qkb1r/p5pp/2p5/3p4/N3P3/5P2/PPP4P/R1BQK3 w Qkq - 0 1', [28, 833, 23353, 714499]),
    ('8/8/8/8/8/8/2k5/rR4KR w KQ - 0 1', [18, 180, 4364, 61401, 1603055]),
    ('r3k1rR/5K2/8/8/8/8/8/8 b kq - 0 1', [25, 282, 6753, 98729, 2587730]),
    ('Rr2k1rR/3K4/3p4/8/8/8/7P/8 w kq - 0 1', [21, 465, 10631, 241478, 5800275]),
]


class Engine:
    def __init__(self, path):
        self.process = subprocess.Popen([path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def ask(self, *commands):
        self.process.stdin.write('\n'.join(commands) + '\n')
        self.process.stdin.flush()
        return self.process.stdout.readline().strip()

    def fen(self):
        self.process.stdin.write('print\nisready\n')
        self.process.stdin.flush()
        lines = []
        while not lines or lines[-1] != 'readyok':
            lines.append(self.process.stdout.readline().strip())
        return next(x for x in lines if x.count('/') == 7 and x.count(' ') == 5)


def perft(board, depth):
    if board.is_variant_end():
        return 0
    if depth == 1:
        return board.legal_moves.count()
    total = 0
    for move in board.legal_moves:
        board.push(move)
        total += perft(board, depth - 1)
        board.pop()
    return total


def main():
    engine = Engine(sys.argv[1])
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    games = int(sys.argv[3]) if len(sys.argv) > 3 else 150
    rng = random.Random(seed)

    if seed == 1:
        for fen, counts in KNOWN:
            for depth, count in enumerate(counts, 1):
                found = int(engine.ask(f'position fen {fen}', f'perft {depth}'))
                assert found == count, (fen, depth, found, count)

    positions = 0
    for _ in range(games):
        start = rng.choice(KNOWN)[0]
        # Unusual castling setups use the rules and notation of Chess960
        frc = KNOWN.index(next(x for x in KNOWN if x[0] == start)) >= 3
        board = chess.variant.AtomicBoard(start, chess960=frc)
        moves = []
        while not board.is_variant_end() and len(moves) < 120:
            legal = list(board.legal_moves)
            if not legal:
                break
            # Prefer unusual moves, which would otherwise seldom be played
            rare = [m for m in legal if m.promotion or board.is_en_passant(m) or board.is_castling(m)]
            move = rng.choice(rare if rare and rng.random() < 0.5 else legal)
            board.push(move)
            moves.append(move.uci())

            position = f'position fen {start} moves ' + ' '.join(moves)
            expected = perft(board, 2)
            found = int(engine.ask(position, 'perft 2'))
            assert found == expected, (board.fen(), found, expected)

            # The en passant square depends on conventions, and is covered by perft
            found, expected = engine.fen().split(), (board.shredder_fen() if frc else board.fen()).split()
            assert [found[i] for i in (0, 1, 2, 4)] == [expected[i] for i in (0, 1, 2, 4)], (found, expected)
            positions += 1

    print(f'seed {seed}: {positions} positions match')


if __name__ == '__main__':
    main()
