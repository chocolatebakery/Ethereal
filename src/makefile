# # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # #
#                                                                           #
#   Ethereal is a UCI chess playing engine authored by Andrew Grant.        #
#   <https://github.com/AndyGrant/Ethereal>     <andrew@grantnet.us>        #
#                                                                           #
#   Ethereal is free software: you can redistribute it and/or modify        #
#   it under the terms of the GNU General Public License as published by    #
#   the Free Software Foundation, either version 3 of the License, or       #
#   (at your option) any later version.                                     #
#                                                                           #
#   Ethereal is distributed in the hope that it will be useful,             #
#   but WITHOUT ANY WARRANTY; without even the implied warranty of          #
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the           #
#   GNU General Public License for more details.                            #
#                                                                           #
#   You should have received a copy of the GNU General Public License       #
#   along with this program.  If not, see <http://www.gnu.org/licenses/>.   #
#                                                                           #
# # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # # #

### =========================================================================
### Section 1. Flag Declarations. Detect NNUE/Classic and Release/Native
### =========================================================================

CC   = clang
LIBS = -lpthread -lm
EXE  = Ethereal

# Networks are always embedded. We start from random weights, without any training
EVALFILE = weights/atomic-random.nnue
NNFLAGS  = -DEVALFILE=\"$(EVALFILE)\"

# The original evaluation, tuner, and Syzygy code is not valid for Atomic. Those files
# are still in the repository, however they are not a part of the engine
SRC  = attacks.c bitboards.c board.c cmdline.c datagen.c history.c masks.c move.c \
       movegen.c movepicker.c process.c search.c thread.c timeman.c transposition.c \
       uci.c windows.c zobrist.c nnue/accumulator.c nnue/nnue.c

WFLAGS   = -std=gnu11 -Wall -Wextra -Wshadow
RFLAGS   = -O3 $(WFLAGS) -DNDEBUG -flto $(NNFLAGS) -static
CFLAGS   = -O3 $(WFLAGS) -DNDEBUG -flto $(NNFLAGS) -march=native
DFLAGS   = -O1 -g $(WFLAGS) $(NNFLAGS) -march=native
PGOFLAGS = -fno-asynchronous-unwind-tables

POPCNTFLAGS = -DUSE_POPCNT -mpopcnt
PEXTFLAGS   = -DUSE_PEXT -mbmi2 $(POPCNTFLAGS)

SSSE3FLAGS  = -DUSE_SSSE3 -msse -msse2 -msse3 -mssse3
AVXFLAGS    = -DUSE_AVX -mavx -msse4.1 $(SSSE3FLAGS)
AVX2FLAGS   = -DUSE_AVX2 -mavx2 -mfma $(AVXFLAGS)

### =========================================================================
### Section 2. Native Build Configuration [ Auto-Detection ]
### =========================================================================

PROPS = $(shell echo | $(CC) -march=native -E -dM -)

# Detect POPCNT and PEXT Instruction Support

ifneq ($(findstring __POPCNT__, $(PROPS)),)
	CFLAGS += -DUSE_POPCNT
endif

ifneq ($(findstring __BMI2__, $(PROPS)),)
	ifeq ($(findstring __znver1, $(PROPS)),)
		ifeq ($(findstring __znver2, $(PROPS)),)
			CFLAGS += -DUSE_PEXT
		endif
	endif
endif

# Detect AVX2, AVX, or otherwise SSSE3 Instruction Support

ifneq ($(findstring __AVX2__, $(PROPS)),)
	CFLAGS += -DUSE_AVX2
endif

ifneq ($(findstring __AVX__, $(PROPS)),)
	CFLAGS += -DUSE_AVX
endif

ifneq ($(findstring __SSSE3__, $(PROPS)),)
	CFLAGS += -DUSE_SSSE3
endif

# Determine whether we are using GCC or Clang for potential PGO

ifneq ($(findstring gcc, $(CC)),)
	PGOGEN   = -fprofile-generate
	PGOUSE   = -fprofile-use
endif

ifneq ($(findstring clang, $(CC)),)
	PGOMERGE = llvm-profdata merge -output=ethereal.profdata *.profraw
	PGOGEN   = -fprofile-instr-generate
	PGOUSE   = -fprofile-instr-use=ethereal.profdata
endif

### =========================================================================
### Section 3. Build Targets Optimized For Native Use
### =========================================================================

pgo:
	rm -f *.gcda nnue/*.gcda *.profdata *.profraw
	$(CC) $(PGOGEN) $(CFLAGS) $(PGOFLAGS) $(SRC) $(LIBS) -o $(EXE)
	./$(EXE) bench > /dev/null 2>&1
	$(PGOMERGE)
	$(CC) $(PGOUSE) $(CFLAGS) $(PGOFLAGS) $(SRC) $(LIBS) -o $(EXE)
	rm -f *.gcda nnue/*.gcda *.profdata *.profraw

basic:
	$(CC) $(CFLAGS) $(SRC) $(LIBS) -o $(EXE)

# Enables all of the assertions, used for testing
debug:
	$(CC) $(DFLAGS) $(SRC) $(LIBS) -o $(EXE)

# Rules, SEE, and NNUE invariants; then a comparison to python-chess, if installed
test:
	$(CC) $(DFLAGS) -DUSE_POPCNT $(filter-out uci.c, $(SRC)) ../tests/atomic.c $(LIBS) -o atomic-test
	./atomic-test 16
	$(MAKE) basic EXE=atomic-perft
	python ../tests/perft_atomic.py ./atomic-perft 1 20
	rm -f atomic-test atomic-test.exe atomic-perft atomic-perft.exe

### =========================================================================
### Section 4. Release Build Targets [ make release OWNER= OS= EXE= EXT= ]
### =========================================================================

builddir:
	mkdir -p ../$(OWNER)/$(OS)

ssse3-popcnt: builddir
	$(CC) $(RFLAGS) $(SRC) $(LIBS) $(POPCNTFLAGS) $(SSSE3FLAGS) -o $(EXE)-ssse3$(EXT)

ssse3-pext: builddir
	$(CC) $(RFLAGS) $(SRC) $(LIBS) $(PEXTFLAGS)	  $(SSSE3FLAGS) -o $(EXE)-pext-ssse3$(EXT)

avx-popcnt: builddir
	$(CC) $(RFLAGS) $(SRC) $(LIBS) $(POPCNTFLAGS) $(AVXFLAGS)	-o $(EXE)-avx$(EXT)

avx-pext: builddir
	$(CC) $(RFLAGS) $(SRC) $(LIBS) $(PEXTFLAGS)	  $(AVXFLAGS)	-o $(EXE)-pext-avx$(EXT)

avx2-popcnt: builddir
	$(CC) $(RFLAGS) $(SRC) $(LIBS) $(POPCNTFLAGS) $(AVX2FLAGS)	-o $(EXE)-avx2$(EXT)

avx2-pext: builddir
	$(CC) $(RFLAGS) $(SRC) $(LIBS) $(PEXTFLAGS)	  $(AVX2FLAGS)	-o $(EXE)-pext-avx2$(EXT)

release: ssse3-popcnt avx-popcnt avx2-popcnt ssse3-pext avx-pext avx2-pext
