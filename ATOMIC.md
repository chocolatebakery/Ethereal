# Ethereal-Atomic

An adaptation of Ethereal 14.41 to Atomic chess (Lichess rules). The search is still Ethereal's own. Only the parts that depend on the rules were changed, along with a few adjustments listed below.

## Building and testing

```sh
cd src
make                              # PGO, with the random network
make EVALFILE=/path/to/net.nnue   # PGO, with another embedded network
make test                         # invariants, and a comparison with python-chess
./Ethereal bench
```

`make test` needs the Python module `chess`. The bench depends on the embedded network. With `weights/atomic-random.nnue`, it should match the number given in the commit message.

## Changes to the search

| Part | Change |
|---|---|
| SEE | A capture explodes the capturing piece, so there are no exchange sequences. The value of a capture is exact: enemy pieces minus our own pieces in the explosion. Exploding the enemy king is worth mate. For a quiet move, the opponent's best explosion in reply is subtracted. |
| Immediate win | If a capture explodes the enemy king, the node ends at once with a mate in 1. |
| Quiescence | The shortcut that assumes the SEE value is not used if the opponent can explode our king. |
| Capture history | Ordered by the material won in the explosion. |
| Reverse futility pruning | Disabled when a piece next to our king is attacked, since the static evaluation does not see the explosion threat (+19 ±11 Elo over 3000 games at 1+0.01, using the Booot-Atomic network `gen02_v00_128`). |
| LMR re-search | The `value > best + 35` extension is only allowed up to twice the depth of the iteration. Without this limit, a random network could make the search hang. |
| Syzygy | Removed, since the standard tablebases are not valid for Atomic. |

## Network

Headerless Bullet format (`quantised.bin`): `(768 -> N)x2 -> 1`, SCReLU, QA 255, QB 64, scale 400, with N a multiple of 128 up to 1024. This is the same format as the Booot-Atomic networks. N is detected from the file size.

The first network, `src/weights/atomic-random.nnue`, has random weights (seed 20261231, N = 128). To create another one, from the Booot-Atomic workspace:

```sh
python tools/create_random_nnue.py --seed 1 --hidden 256 net.nnue
```

## Datagen

The command works both inside UCI and on the command line. It writes bulletformat `ChessBoard` records (32 bytes), ready for Bullet.

```sh
# Self-play
./Ethereal atomic_datagen seed 1 count 1000000 threads 10 network net.nnue out data.bin

# Against other engines (up to 8). Each opening is played with both colours
./Ethereal atomic_datagen seed 1 count 1000000 threads 10 network net.nnue out data.bin \
    opponent path/to/stockfish opponent_nodes 5000 opponent_options "Hash=16;Use NNUE=false" \
    opponent path/to/fairy opponent_nodes 2000
```

`./Ethereal atomic_datagen` without options prints the full list.

- The file has exactly `count` positions. In self-play, the same seed with the same number of threads gives the same file.
- Ethereal scores the positions of both sides, even when the opponent is to move. The opponent only chooses its moves.
- Positions in check, positions where the best move is a capture or promotion, and forced results are not saved.
- The opponent automatically receives `UCI_Variant=atomic`, `Threads=1`, and `Hash=16`.
- A much stronger opponent wins nearly every game, so the result says little about the position. Adjust `opponent_nodes` to keep the games balanced.

## Training

The Booot-Atomic trainer works unchanged for N = 128 or 256. From the Booot-Atomic workspace, with CUDA in the `PATH` as in `treino-gen02.cmd`:

```sh
build/bullet-gen02/release/booot-bullet-atomic-trainer.exe data.bin initial.nnue output_dir \
    16384 BATCHES SUPERBATCHES --wdl 0.6
```

## OpenBench

The engine is named `Ethereal-Atomic`. The `Adversarial` datagen preset looks for the opponent in `OpenBench/Client/Opponents/`, which must exist on every worker (`Opponents/opponent`, or `opponent.exe` on Windows).

To create a campaign using protocol v41, from the Booot-Atomic workspace:

```sh
python tools/openbench_datagen.py --engine ethereal --network-id XXXXXXXX --commit SHA --bench BENCH \
    --opponent Opponents/mv2018 --opponent-nodes 5000 --dry-run
```

`--bench` is the result of `Ethereal bench` when built with that network. `tools/openbench_bullet.py` imports the chunks and trains, just as for Booot.
