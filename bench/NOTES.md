# Fast parser notes

Working notes for the `fast-parser` branch: what is done, how it is tested,
what was measured, and what is left. Not meant for upstream

## What the branch does

The flex lexer and Bison parser are replaced by a hand-written front end that
gives the same AST, doc comments and errors as Bison, byte for byte on the
test corpus

- `src/libexpr/lexer.cc`: a lexer that follows flex's rules (longest match,
  rule order, start conditions, `adjustLoc` and doc comment distances).
  Byte classification runs 64 bytes at a time through `lexer-simd.cc`, with
  scalar, SSE2, AVX2 and NEON backends picked at run time.
  `bench/simd-check` compares each backend against scalar
- Files of 2 MB and up are lexed in chunks on several threads. Each chunk
  after the first guesses that it starts in a default state. The merge
  checks each guess and lexes a chunk again when its guess was wrong
- `src/libexpr/parser.cc`: a state machine (`Parser::run`), one label per
  grammar rule, with frames on a vector instead of recursion. Nesting is
  only limited by memory, as with Bison
- Attribute sets of 128K tokens and more are parsed in pieces on several
  threads, and each piece is checked against where the serial parse got to.
  A piece that would print a warning gives up, so warnings print once and in
  order
- A thread-local cache sits in front of the symbol table, and each thread
  takes its own allocation chunks from the Expr bump allocator
- The parser takes a `ParseBuffer` (`parse-buffer.hh`): the text on a
  64-byte boundary with zero bytes to the end of its last block and for a
  block more, so the lexer reads whole blocks and looks ahead without end
  checks. Files are read straight into one, with io_uring where the
  kernel allows it: a per-thread ring opens, reads and closes each file
  as a linked chain on direct descriptors, so a batch of files costs one
  `io_uring_enter`. The accessor still stats each file, which keeps its
  allow lists and mtime tracking. Without io_uring, or for a failed or
  short read, the accessor's `readFile` reads the file. Buffers of 2 MB
  and up are mmapped with `MADV_HUGEPAGE`
- `EvalState` reads and parses imported files ahead of evaluation on two
  threads (`ImportPrefetcher` in `eval.cc`). Candidates are `import ./x.nix`
  calls and `.nix` path literals in lists. A file's paths are only queued
  once evaluation takes that file

## Knobs

| Variable | Default | Meaning |
|---|---|---|
| `NIX_LEXER_MIN_CHUNK` | 1 MiB | chunk size; files under twice this lex serially |
| `NIX_LEXER_THREADS` | 3/4 of cores | lexer chunks |
| `NIX_PARSER_MIN_PIECE` | 65536 tokens | sets under twice this parse serially |
| `NIX_PARSER_THREADS` | 3/4 of cores | pieces |
| `NIX_PREFETCH_IMPORTS` | 2 | prefetch threads, 0 turns it off |

Setting the sizes very low (chunk 64 bytes, piece 8 tokens) makes every file
go through the parallel paths. That is how the tests below exercise them

## How it is tested

Scripts in `bench/scripts`:

- `build.sh dev|asan|tsan|o3 [jobs]` builds this checkout into
  `build-<kind>` (`build` for dev) and installs into `outputs/<kind>`
  (`outputs/out` for dev). Set `NIX_DEVSHELL=native` on a host without
  ccache
- `build-bench.sh <prefix> <out> [flags]` builds `parse-bench` against an
  installed prefix
- `make-corpus.sh <dir> <list>` lists the `.nix` files of a source tree
- `check.sh <old-bench> <new-bench> <list>` compares dumps in eight
  configurations
- `nixos.nix` is the minimal NixOS system used for timing, and
  `eval-nixos.sh <lib-dir> [nix]` runs it. Pass nixpkgs as a string: as a
  path, the interpolation in `nixos.nix` copies it to the store, and
  hashing all of nixpkgs took 1.5 s of the 3.1 s every NixOS figure
  before 2026-10-25 included, for Bison and the branch alike
- `run-all.sh <base-tree> <list>` builds the branch and its base, checks
  the dumps, checks again under ASan and UBSan, and builds both with O3 and
  LTO

The corpus is a list of `.nix` files from store sources, one path per line.
The one used last had 5973 files (49 MB), including nixpkgs'
`hackage-packages.nix` (16.6 MB)

- `bench/parse-bench.cc` parses a file list and can dump every AST and doc
  comment (`--dump`) and parse on N threads (`--threads N`). Build it against
  an installed prefix: the old one gives the Bison baseline, the new one the
  branch. A changed `parseExprFromBuf` signature means the bench must be
  rebuilt, or it fails to load and a stale dump looks like a pass
- Compare `sha256sum` of the two dumps. A match is the pass condition
- `bench/fuzz.py <list> <out> <old-bench> <new-bench> [count] [seed]`
  mutates files and reports mutants whose AST or error differs.
  `bench/minimize.py` shrinks a difference
- Sanitizers: ASan+UBSan and TSan builds with `-Dlibexpr:gc=disabled`. Run
  the corpus with tiny chunk and piece sizes, serially and with
  `--threads 8`. For TSan, also run a nixpkgs `hello.drvPath` eval and a
  minimal NixOS toplevel eval with `NIX_PREFETCH_IMPORTS=4`. Run the
  sanitizer `nix` with `LD_LIBRARY_PATH` set to its own `lib`, since its
  rpath also finds the normal build

Results at the goto-parser commit (1fb393985) and the commit before it:

- Corpus: identical to Bison in every chunk and piece configuration and in
  thread mode
- Fuzzing: 50000 mutants, 0 differences (seeds 7 and 11)
- Deep nesting: a million nested parentheses, a 300000 term `++` chain,
  30000 nested lists and 100000 chained lambdas all give Bison's output
- TSan found one real race: speculative pieces read the parser's depth
  counter while the first piece changed it. It is fixed, and the counter is
  gone with the goto parser. TSan was then clean on the corpus and on both
  evals
- ASan+UBSan is clean on the goto parser (beryllium, all eight `check.sh`
  configurations, no reports)

## Measurements

helium (16 cores), -O2 debugoptimized builds, run back to back with the
performance profile. Absolute numbers move with the platform profile and
with other load, so only compare runs made together

| | Bison | branch |
|---|---|---|
| corpus, 1 thread, lex+parse | 1.30-1.37 s | 0.45 s |
| corpus, 12 threads, lex+parse+bindVars | 0.63 s | 0.21 s |
| hackage-packages.nix, lex+parse | 0.38 s | 0.10 s |
| nixpkgs `hello.drvPath` eval (hyperfine) | 251 ms | 217-221 ms |
| minimal NixOS toplevel eval | 3.74 s | 2.77-2.85 s |

The NixOS eval gives the same `.drv` with and without prefetching and with
Bison

Where the eval time goes:

- `hello.drvPath`: parsing is about 16% of the eval (lexing 4%, `bindVars`
  1.5%, file reads 1%)
- NixOS: parsing is 7.5%. Boehm GC marking dominates
- Prefetching saves nothing on `hello`, because most of the files it needs
  come from `callPackage` and are not literal imports. On NixOS it saves
  about 3% (2246 of the roughly 3400 files it needs come from the
  prefetcher), which is about the most there is to save. It costs 20-70 MB
  of memory
- File reading is about 1% of the NixOS eval and mostly happens on the
  prefetch threads now. An io_uring loader would save less than that, so it
  has not been written

### O3 and LTO on beryllium

beryllium (32 cores), `build.sh o3` of the branch at d765c1914 and of its
base 5533e016a, run back to back. The load average was around 17 from
other work, so treat small differences as noise

| | Bison | branch |
|---|---|---|
| corpus (5969 files), 1 thread, lex+parse | 0.86-0.88 s | 0.24 s |
| corpus, bindVars | 0.066 s | 0.067 s |
| corpus, 12 threads, lex+parse+bindVars | 0.45 s | 0.078 s |
| hackage-packages.nix, lex+parse | 0.26 s | 0.024-0.028 s |
| `hello.drvPath` eval (hyperfine) | 154 ms | 136 ms |
| minimal NixOS toplevel eval | 3.67 s, 671 MB | 3.08 s, 820-830 MB |

hackage-packages.nix against lexer and parser threads: 82 ms on 1, 37 ms
on 4, 28 ms on 8, 26 ms on 12, 24 ms on 24

The `nix` binaries that `build.sh` installs into `outputs/o3` and
`outputs/asan` have the devshell's `outputs/out/lib` in their rpath, so
they load the dev libraries unless `LD_LIBRARY_PATH` points at their own
`lib`. The parse-bench builds are not affected

Memory: each pool thread kept about 7 MB of caches and allocator heap,
which with 24 threads added 120 MB to the NixOS eval for no speedup. The
default is now at most 8 threads. What is left of the extra memory is
about 35 MB for prefetching, about 60 MB for 8 pool threads, and about 65
MB that is there even with 2 threads and no prefetching. That last part
has not been tracked down

### Tuning on beryllium

From a74d36456 to 9c82c80ed, one thread, the dev (-O2) build, corpus of
5969 files: lex+parse went from 0.320 s to 0.240 s and bindVars from
65 ms to 35 ms. Each step was timed with `ab.sh` against the libraries
before it

| Change | Gain |
|---|---|
| Symbol cache tail loads without a stack round trip | (in the 6% below) |
| Attribute sets and call arguments built in the Expr arena | bindVars 68 to 35 ms |
| Keyword lookup by packed word, `adjust` inlined | 5% |
| Whitespace lexed with the token after it | 1.7% |
| Token accessors inlined in the parser | 4% |
| Identifiers before `.` kept on the fast path | 3% |
| `{ } " = .` emitted directly | 2% |
| Comment ends found with the star mask | 1% |
| `stripIndentation` a run at a time | 3% |
| Symbol cache looked up once, Expr chunk TLS initial exec | 4% |
| Location offsets moved as one word | 1.5% |
| Direct returns for the commonest rules | 1% |
| String runs without escapes copied at once | 0.5% |

AVX-512 VBMI classifies a 64-byte block with one `vpermb` and eight
`vptestmb`, at 19 GB/s against 5.1 GB/s for AVX2. The escape finder
(`\`, `\r`, NUL) runs at about the same speed, ending with a masked load
instead of a scalar tail. Classification was only about 2% of a parse to
begin with, so most of the gains above are elsewhere

Tried and dropped, because they measured as noise:

- Threaded dispatch with computed gotos for the parser's returns. GCC
  merged the jumps again and branch misses did not move
- One 8-byte store of the location in `adjust` alone, before the stash
  was changed too
- Inlining `emit`, or the bump allocator into `Exprs::add`
- Skipping the cursed `or` checks gave nothing on its own, but is kept

About one branch miss per token remains (53M per five passes), almost all
of it the lexer choosing a rule and the parser choosing a continuation

LTO makes the parser slower. -O2 release without LTO matches the dev
build, while -O2 or -O3 with LTO is 3-4% slower on lex+parse. Under LTO
GCC stops inlining `emit`, `scan` and `sym` into the hot rules, and
forcing them inline did not win it back

### Memory on beryllium

NixOS minimal eval, dev builds, peak RSS: Bison 675 MB, branch 835 MB
with defaults, 709 MB with prefetching and pool threads off. Peak RSS
is stable to a few MB between runs, so these differences are real

- With everything off the branch is 34 MB over Bison. The token buffer
  of hackage-packages.nix, live while it is parsed (33 MB now that the
  lexer reserves one token per 8 bytes), and the symbol cache (8 MB for
  96k symbols) account for that
- The token pool used to keep that buffer for the rest of the process
  (63 MB, reserved at one token per 4 bytes). It now keeps buffers up to
  4 MB
- Lexer chunks add 23 MB and parser pieces 69 MB. Nearly all of that is
  mimalloc: each new thread heap commits and touches arena memory
  eagerly. With `MIMALLOC_ARENA_EAGER_COMMIT=0` the branch is at 724 MB
  and Bison at 652 MB, for 1-2% more eval time. parse-bench, which does
  not link mimalloc, shows only 6 MB for eight parser threads
- All pieces were accepted in both hackage and the NixOS eval, so none
  of the AST is built twice

### 2026-10-25 on beryllium

The NixOS benchmark without the nixpkgs hashing (see `eval-nixos.sh`),
dev builds, hyperfine: Bison 2.24 s and 652 MB, the branch 1.63 s and
792 MB, 27% faster. `hello.drvPath`: 160 ms against 138 ms

Where a corpus pass goes, one thread: 5.77M tokens in 0.205 s of lex and
parse, about 190 cycles a token at 5.4 GHz, and 1.7 branch misses a
token. The lexer is about a third, the parser's state machine a third,
and building the AST (symbols, the attribute `std::map`, arena
allocations, string copies) the rest

Mallocs per pass over the corpus (the second pass of two minus a single
pass), counted with an LD_PRELOAD shim that records callers with
`backtrace`: 628k before, 86k after these. The rest is mostly per file
(origins, `SourcePath` copies) and `ExprAttrs` inherit vectors

| Change | Effect |
|---|---|
| Parser stacks kept per thread across parses | 170k mallocs fewer |
| `stripIndentation` buffers kept per thread | 97k fewer |
| Path literals canonicalised in one buffer | 91k fewer |
| `bindVars` environments from a per-thread stack, insertion sort | 108k fewer, bindVars 6% faster |
| All of the above | lex+parse 3.5% faster |
| String bodies lexed with the `strStop`/`indStop` masks | 1.7% |
| Common tokens inlined into the lexer loop, the rest out of line | 3.2% |
| Default-state tokens in an inner loop on a local position | 1.8% |
| One walk down the attribute map per binding | 0.85% |
| `E` copied field by field (16-byte load stalled on store forwarding) | 0.6%, Parser::run 22% to 18% of samples |
| io_uring and padded buffers | within noise on time, 18 MB less memory on NixOS |

Tried and dropped: inlining `Parser::sym` (0.9% slower; the bigger
`run` costs more than the call)

`bindVars` recursion limits on a 16 MB stack, which the environment
stack must not lower: 300000 nested lambdas, 280000 `let`s, 390000
`with`s. Keeping its work out of line keeps the frames as small as
they were; with it inline the lambda frame grew from 0x98 to 0xc8 bytes
and the limit fell to 245000

Prefetching costs memory out of proportion to what it saves: `hello`
peaks at 123 MB without it, 161 MB with one thread and 175 MB with two,
for no gain in time; NixOS is 1.70 s and 772 MB without it, 1.60 s and
810 MB with two threads. Most of it is not mimalloc's eager commit
(with that off, `hello` with two threads is 121 MB), so something the
prefetch threads keep is worth finding

### 2026-10-26 on beryllium: attribute sets, keywords, symbols

The machine was on the power-saver profile, so absolute times are about 20%
above the ones of the day before. Only compare A/B runs made together

How the parser fills attribute sets, recorded from the corpus: 657k
lookups into 143k sets, 641k of them inserts. 98.6% of the sets have 16
names or fewer, and the biggest has 19437. Symbol ids follow interning
order, not source order, so 39% of the inserts land before the end of the
set. Kept sorted on every insert, a vector shifts 48M entries per corpus
pass

The candidates, replaying that trace (build every set the way `addAttr`
does, iterate each once as bindVars does, look each name up once as eval
does) over pre-faulted arena memory, best of 7, from
`bench/map-bench.cc`:

| map | build ms | iterate ms | find ms | total ms | MB requested |
|---|---|---|---|---|---|
| `std::pmr::map` (before) | 11.99 | 3.01 | 7.04 | 22.04 | 41.0 |
| `boost::container::flat_map` | 42.00 | 1.06 | 7.08 | 50.14 | 48.0 |
| same, 4 entries inline (`small_vector`) | 40.12 | 1.05 | 6.85 | 48.01 | 29.9 |
| `std::flat_map` (C++23, keys in their own array) | 23.34 | 0.96 | 7.01 | 31.31 | 42.0 |
| `absl::btree_map` 20260817 | 16.57 | 2.33 | 6.73 | 25.63 | 51.0 |
| `seq::flat_map` (tiered vector) | 15.52 | 2.11 | 8.88 | 26.51 | 59.3 |
| `seq::radix_map` | 15.52 | 2.78 | 4.56 | 22.86 | 70.9 |
| plain vector, linear lookups | 115.53 | 1.37 | 92.32 | 209.22 | 51.7 |
| vector, appended to and sorted when the set ends | 11.95 | 0.91 | 6.92 | 19.77 | 48.0 |
| same, keys in their own array | 16.49 | 0.91 | 6.64 | 24.04 | 57.3 |

The replay alone costs 1.4 ms. A drop-in `boost::container::flat_map` in
the real parser made lex+parse 10% slower and bindVars 8% faster

`ExprAttrs::AttrDefs` is now the appended-then-sorted vector, with the part
of the `std::map` interface the evaluator uses. While the parser builds a
set, a lookup is a binary search of the part in order and a scan of what
was appended since. Past √n appended entries a big set merges them in.
Each set is sorted when its bindings end, while it is still in the cache.
Sorting them all at the end of the parse instead cost 2% of lex+parse in
cache misses

| | before | after |
|---|---|---|
| corpus lex+parse | 0.250 s | 0.252 s |
| corpus bindVars | 0.037 s | 0.034 s |
| NixOS eval (hyperfine, 8 runs) | 1.965 s, 788 MiB | 1.936 s, 792 MiB |
| `hello.drvPath` eval (30 runs) | 168.1 ms, 170 MiB | 166.5 ms, 170 MiB |

NixOS gives the same `.drv` with Bison, the `std::map` build and this one

Keywords now go through a perfect hash. The identifier's bytes are loaded
as one word from the padded text and masked to its length. Multiplied by
0xcd613e30d8f16adf, the top 4 bits give each of the 10 keywords its own
slot of 16, and one compare settles it. That made lex+parse 1.2% faster

The symbol cache hashed names of up to 16 bytes with up to three
multiplies in a chain. Now each word has its own multiply and the index is
the top bits: 0.6% faster. CRC32 would be one instruction, but the build
targets baseline x86-64, which has no SSE4.2

Copying `AttrDef` a field at a time on append, against a store-forwarding
stall that perf shows there, gained nothing and was left out

Under ASan, attribute sets that fail to parse leak the `inheritFromExprs`
vectors of their `ExprAttrs`. The arena never destroys what it holds, and
a failed parse leaves nothing that reaches them. Bison's parser does the
same. ASan and UBSan found nothing else in the corpus check, 6000
attribute sets from `bench/gen-attrs.py` or 3000 fuzzed files

### 2026-11-18 on beryllium: symbol order (F0)

Symbol ids follow interning order and attribute sets are sorted by id, so
the pieces of big sets and the import prefetcher, which interned names on
their own threads, changed deepSeq, `==` and trace order from run to run.
Both now intern the names the table lacks into a `LocalSymbols`, with ids
that have the top bit set. The serial parse interns an accepted piece's
names when it reaches the piece, and `ImportPrefetcher::take` interns a
file's names before bindVars, where upstream parses it. Then
`Expr::remapSymbols` puts in the table's ids and sorts sets and formals
again. The order is Bison's by construction

- `parse-bench --dump` now ends with the symbol table in id order, and
  `check.sh` compares it on serial runs. Serial with one thread was already
  equal to Bison on the corpus (5991 files present here). Before the fix,
  the small-piece configuration differed in 120k symbol lines. After it,
  all eight `check.sh` configurations match, and so do eight more runs
  with chunk 64 and piece 8 on 8 threads
- Reproducers in `tests/functional/lang`: `eval-okay-symbol-order-pieces`
  (64 names in a set big enough to parse in pieces) and
  `eval-okay-symbol-order-imports` (the a.nix/b.nix case). Before: 3 of 6
  and 1 of 6 runs wrong. After: 200 runs each, none differ. A generated
  case of 200 files sharing new names, forced in shuffled order
  (`gen-prefetch.py` in the scratch dir), differed on every run before;
  after, 100 runs each of three seeds with `NIX_PREFETCH_IMPORTS=8` match
  base
- T0 quick suites (lang, hello, nixos) with `-r 5`: 0 of 500 differ. T0's
  lang suite reads its own checkout's tests, so it doesn't run the new ones
- TSan: no reports on the corpus with chunk 64 and piece 8, serial and
  `--threads 8`, on hello and minimal NixOS with `NIX_PREFETCH_IMPORTS=4`,
  and on the reproducers
- `tests/functional/lang` and `nix-expr-tests` pass

Instructions (`perf stat -e instructions:u`, three interleaved runs, all
threads, before is `fast-eval`):

| workload | before | after |
|---|---|---|
| `hello.drvPath` | 1.123-1.125 G | 1.129 G (+0.5%) |
| minimal NixOS | 19.96-20.02 G | 20.07-20.16 G (+0.6%) |
| real system, `--read-only`, rev 19709e05 | 71.06-71.25 G | 71.13-71.27 G |
| corpus parse-bench, serial | 2.823 G | 2.905 G (+2.9%) |
| hackage-packages.nix, 3 parses | 2.88 G | 3.03 G (+5%) |

With `NIX_PREFETCH_IMPORTS=0`, hello is 945 M both ways, so the cost is
the remap. On hello, sampling puts the main thread's share of it
(`remapSymbols`, `internLocalSymbols`) at about 0.5%. Big sets keep most
of their speedup: hackage-packages.nix lex+parse is 33.5 ms before, 36 ms
after, 64 ms serial. A piece of a parse that interns into the table may
use any symbol it finds there, since that is the id the parse would use;
counting only the static symbols as known made it 63 ms

### 2026-11-18 on beryllium: derivation text once (B1), batched writes (A4)

B1 renders each derivation's ATerm once and writes structured attrs as
JSON text without an nlohmann tree. Instructions (`perf stat -e
instructions:u`, `--read-only`, median of 3 interleaved runs, `fast-eval`
against the branch):

| Workload | fast-eval | B1 | Change |
|---|---|---|---|
| `hello.drvPath` | 1.116 G | 1.005 G | -9.9% |
| minimal NixOS (`nixos.nix`) | 20.02 G | 18.06 G | -9.8% |
| real system toplevel | 71.71 G | 59.56 G | -16.9% |

Checks for B1:

- T0 `eval-diff.sh -s all` against the base build: 0 of 1507 cases differ
- The `.drv` closures of `nixos.nix` (3656 files) and of the real system
  (17944 files), written by base and by B1 into two fresh chroot stores
  (`--store <dir>`): every file byte-identical
- `JSONTextWriter` against `dump()`: 50000 random trees, every one- and
  two-byte string, floats, int64 limits. Invalid UTF-8 throws the same
  error at the same point, in `builtins.toJSON` and in `derivationStrict`

A4 queues the derivation writes of a daemon client and sends them in
batches: the temp roots in one `AddTempRoots` (when the daemon has it),
the validity checks as pipelined `IsValidPath` in chunks of 256, then the
missing derivations in order. `QueryValidPaths` was tried first, but a
daemon serving a builder refuses it (`dep-built-drv-submitted`). The queue
is flushed before an operation on a queued path, before any operation that
could read one without naming it, before a direct file system read of a
queued path, at 4096 entries or 32 MB, at the end of `StoreCommand::run`
and `nix-instantiate`, and in `~EvalState`

Daemon round trips for the real system in write mode, counted with strace
against the system's 2.35.6 daemon: 39,877 with B1, 4,000 with A4. What
is left is source copies (2374 `AddToStore`), 1,367 `IsValidPath` (about
140 of them the chunks above) and 219 `QueryPathInfo`. Getting under 200
needs the source copies batched too, which A4 does not cover

Checks for A4: T0 `-s all` as above, a minimal NixOS with a fresh zlib
overlay written through the daemon (same drv path as base, closure of
4171 paths valid), and probes for IFD, `readFile` of a fresh drv with and
without context, `builtins.storePath` and `nix-instantiate` output that
exists after exit

### 2026-11-18 on beryllium: eval cache for target 1 (A1, A3)

`nix eval /etc/nixos#nixosConfigurations.beryllium.config.system.build.toplevel.drvPath`
now answers from the eval cache when nothing changed. Before, it evaluated
in full on every run (9-17 s): `nix eval` never read the cache, and a dirty
tree with a submodule had no fingerprint

| Build | Hit, instructions | Hit, wall |
|---|---|---|
| A1 (`fe-a1-evalcache~4`) | 273 M | |
| A1 and A3 | 157 M | 28.5 ms on `/etc/nixos`, 31.2 ms on a copy |
| `nix eval --expr 1`, same build | 81 M | 18.4 ms |

Wall times are hyperfine, 30 runs, at load 5. Instructions are
`perf stat -e instructions:u -r 10`. A3 took out `git status` (49 M) and
the libgit2 and OpenSSL init (46 M), which a ref name check in the lock
file's GitHub inputs pulled in

Where the 157 M go: ld.so 45% (A2's), lockFlake 18% (lock file JSON 5%),
the import prefetcher's two threads parsing what flake.nix imports 8%
(wasted on a hit), the workdir record 5%, the eval cache's SQLite 4%

How it was checked:

- Hits print what `--no-eval-cache` prints on stdout. On stderr they drop
  the evaluation's traces and warnings, as upstream's cache does. A cached
  failure evaluates again and prints the same error as the base build
- Edits on a copy of `/etc/nixos` (`edit-tests.sh` in the agent's scratch
  directory): appending to a module, a same-size edit of a module, a
  same-size edit of flake.lock and an edit in `secrets` with
  `?submodules=1` are misses, and the next answer equals a fresh eval.
  Without `submodules=1` the submodule is an empty directory to the flake,
  so an edit there is a hit and still equals a fresh eval
- `tests/functional/flakes/eval-cache.sh` gained cases for strings, paths,
  big integers, Booleans, a deleted `.drv`, dirty edits with the same size
  and mtime, `touch`, `git stash`, branch switches and submodule updates
- Suites flakes, git and git-hashing, lang, the fetchGit tests and the
  fetchers, expr and flake unit tests: 52 passed, 0 failed, lang-gc
  skipped. T0 quick suites against base: 0 of 500 differ

### 2026-11-18 on beryllium: build path (A6)

Full survey in `bench/BUILD-PATH.md`, probes in `bench/scripts/a6/`. The
97 M instructions per trivial local build were the host's cachix
post-build hook: Nix itself spends about 2.6 M user instructions and
10 ms of kernel time per build on a chroot store, the hook about 87 M.
A spooling hook for `/etc/nixos` is proposed in
`bench/a6-proposals/cachix-spool.patch`, not applied

- Substituters are asked for a path at once: `nix build --dry-run` with
  5 misses over 4 substituters went from 1165-1358 ms to 622-806 ms
- The post-build hook gets its environment through `execvpe`: 244.2 M to
  231.6 M instructions for 13 builds with an `exit 0` hook
- `loadDerivation` reads from the store it found the drv in: 384.4 M to
  373.5 M for a build with 800 built inputs

Tests: `meson test --suite main --suite ca --suite libstore-tests`,
152 passed, 4 failed, 6 skipped. The 3 HTTPS store tests in
`nix-store-tests` fail on the session's `HTTPS_PROXY` and pass without
it. `build-remote-trustless-should-fail-0`, `-should-pass-2` and
`-should-pass-3` fail on "File name too long" for a lock file named
after this worktree's path, before any of the changed code runs

### 2026-11-18 on beryllium: start-up (A2)

`static-nix-libraries` links the Nix libraries into `nix` from static
archives, which the libraries build next to the shared ones under
`default_library=both`. The packaging turns both on for Linux. C++
plugins that link the shared libraries then fail with "Already registered
store with name 'Dummy Store'". C API plugins still load

| Build | `--version` | `--expr 1` | cache hit | `--version` wall | hit wall |
|---|---|---|---|---|---|
| A1 (`fe-a1-evalcache`) | 79.9 M | 81.2 M | 231.9 M | 15.2 ms | 34.1 ms |
| A2, shared | 70.7 M | 71.9 M | 228.8 M | 13.4 ms | 34.0 ms |
| A2, static | 42.8 M | 44.0 M | 200.6 M | 11.0 ms | 30.8 ms |

The cache hit is `nix eval` of the system's drvPath on a clean
`/etc/nixos`. Instructions are `perf stat -e instructions:u -r 20`, wall
times hyperfine with 60 and 40 runs at load 7. These are dev builds,
whose libraries lack the `-Bsymbolic-functions` the packaging adds. The
packaged `nix-cli` (release, LTO) gains less:

| `nix-cli` package | `--version` | `--expr 1` | cache hit | `--version` wall | hit wall |
|---|---|---|---|---|---|
| `withStaticNixLibraries = false` | 53.8 M | 55.0 M | 208.6 M | 12.8 ms | 31.9 ms |
| static | 41.5 M | 42.7 M | 198.2 M | 10.9 ms | 29.5 ms |

The packaged static nix has the same T0 results (0 of 500 differ). Its
link needs the whole-archive dependencies in dependency order: with
`nix-fetchers-whole-archive` after `nix-expr-whole-archive`, ld.bfd
marked `libnixfetchers.so` as needed, both copies ran their static
initialisers, and `nix --version` crashed on exit

- Static linking cut the symbol relocations ld.so does at start from
  37.3k to 17.6k. ld.so is still 70% of `--version`. The rest bind the
  system libraries: the aws-c stack for S3 4.3k, libstdc++ 2.7k, curl
  and what it pulls in 2.3k, krb5 1.3k, libxml2 0.9k
- The earlier `-Bsymbolic-functions` trial (37,251 relocations) measured
  the wrong libraries: the dev shell puts `outputs/out/lib` first in the
  RUNPATH. With its own libraries it bound 25.3k
- GC_init read `/proc/self/maps` through pthread_getattr_np(), about 2 M.
  Setting flags built their descriptions with boost::format, about 0.5 M.
  Packed relative relocations saved 0.8 M
- On a clean `/etc/nixos` the hit opens the repo with libgit2
  (`getAccessorFromWorkdir`), and libgit2's OpenSSL init loads the CA
  bundle: 23% of the hit's samples. A3 measured 157 M on a dirty tree
- Not done: `computeLevels()` (libcpuid, 1.1 M) runs for the default of
  `extra-platforms`; a cheaper CPU check could compute other levels on
  odd CPUs. Making the setting flags lazy would save most of the
  remaining 2 M in `NixArgs`

Tests: lang, the util, store, fetchers, expr and flake unit tests and the
plugins suite pass on the shared build. On the static build the full
`meson test` gives 297 passed, 3 failed, 8 skipped. The 3 are
`build-remote-trustless-should-{pass-2,pass-3,fail-0}`, which fail the
same way on the shared build ("File name too long" for a lock file
path). T0 quick suites against base: 0 of 500 differ. The system
drvPath is the same as base's with `--no-eval-cache`

### 2026-11-18 on beryllium: eval cache hit path (A3b)

| Build | Clean hit | Dirty hit | `--version` | `--expr 1` | Clean wall | Dirty wall | `--version` wall |
|---|---|---|---|---|---|---|---|
| A2 static (`fe-a2-startup`) | 201.6 M | 92.0 M | 43.1 M | 44.3 M | 33.0 ms | 24.1 ms | 11.4 ms |
| A3b (`fe-a3b-hitpath`) | 74.2 M | 74.1 M | 29.9 M | 31.1 M | 21.1 ms | 21.3 ms | 9.6 ms |

The hits are `nix eval` of the system's drvPath on copies of `/etc/nixos`,
one with everything committed and one with an edited module. Instructions
are `perf stat -e instructions:u -r 20`, wall times hyperfine with 60 runs
at load 19, both builds static dev builds with their own `XDG_CACHE_HOME`.
Scripts: `measure.sh` and `hf.sh` in the agent's scratch directory

- A clean tree took the ref from libgit2, which loaded OpenSSL and the CA
  bundle and opened the repository. The workdir record now holds the ref,
  and the repository opens only to verify a commit
- The import prefetcher's threads start when the evaluator first asks for
  a queued import, so a hit starts none. A full eval of the system took
  8.5 s on A2 and 8.7 s here (5 runs each, within noise at that load)
- The eval cache fingerprint reuses the lock file JSON that lockFlake
  built for its comparison: 78.2 M to 74.2 M
- The AWS credential code is a module, `libnixstore-aws.so`, that
  libnixstore loads the first time it needs credentials. It links no Nix
  library, so it works the same with static and shared Nix libraries.
  `nix --version` on a shared build went from 70.7 M to 56.4 M. With
  `default_library=static` (pkgsStatic) the code is linked into
  libnixstore as before; that libnixstore compiles, but no fully static
  nix was linked or run here

Where the 74 M go: ld.so 37% (system libraries), lockFlake 32% (reading
the lock file 8%, the old lock file's JSON for the comparison 3%), the
workdir record 5%, SQLite 3%

Tests:

- `edit-tests.sh` (scratch directory) on copies of `/etc/nixos`: A1's
  dirty cases, then on a clean tree a commit, a commit that changes the
  drv, a checkout of an evaluated rev (a hit, equal to a fresh eval), a
  checkout of a new rev, a staged-only change, an amend and a branch
  switch. Edits miss, every cached answer equals `--no-eval-cache`, 0
  failures
- `eval-cache.sh` gained a ref check across a branch switch to the same
  commit and a detached HEAD
- Suites flakes, git and git-hashing, lang, the fetchGit tests and the
  fetchers, store, expr and flake unit tests: 52 passed, 0 failed,
  lang-gc skipped. T0 quick suites against base: 0 of 500 differ
- S3 against the A2 build: `nix config show`, `nix --help`, `nix store
  info --help` and `nix help-stores` print the same, as do bad `s3://`
  URLs. Credentials from the environment and the failing IMDS chain, with
  `-vvvvv` against an endpoint on 127.0.0.1, log the same lines on the
  static and the shared build. Configuring with `s3-aws-auth` disabled
  builds no module

### 2026-11-19 on beryllium: cheap path checks (B2)

`AllowListSourceAccessorImpl` keeps its allowed prefixes, with their
ancestors, in one flat hash map instead of a `std::set<CanonPath>`, and
`isAllowed` walks the path's ancestors down from the root until one is
missing or is a prefix. Instructions (`perf stat -e instructions:u`, 3
interleaved rounds, median, dev builds of `fast-eval` with and without
the change, each run with its own `LD_LIBRARY_PATH`):

| Workload | fast-eval | B2 | Change |
|---|---|---|---|
| real system toplevel, pure flake eval, `--no-eval-cache --read-only`, `/etc/nixos` at T0's pinned rev | 62.02 G | 57.66 G | -7.0% |
| `hello.drvPath`, `--impure` | 987.9 M | 987.7 M | 0.0% |

Only pure and restricted evals have an allow list, so `hello` and the
minimal NixOS (both `--impure`) do not change. Their path cost is lstat
and `readDir`, which B7 covers. In the base profile of the system,
`AllowListSourceAccessorImpl::isAllowed` was 2.6% of the main thread's
cycles. The rest of the plan's B2 list does not pay on these workloads:
`fetchToStore` on a `srcToStore` hit is about 0.4% (most of its 3% is
hashing source trees in read-only mode), and `CanonPath` comparisons
outside `isAllowed` are under 0.2%

Checks:

- T0 `eval-diff.sh -s all` against the base build: 0 of 1507 cases differ
- New `nix-fetchers-tests` cases: the map's verdict equals
  `CanonPath::isAllowed` on 20,000 random paths with prefixes added
  mid-run, plus empty and root allow lists, exact allowed paths and the
  denial error for `readFile`, `lstat`, `pathExists` and `maybeLstat`
- `restricted.sh` gained a store path that is denied, then allowed by a
  `"${./dir}"` copy mid-eval and read below, with a sibling still
  forbidden. The same expressions give the same output on the base build
- lang, restricted, pure-eval, impure-eval, the expr, flake, fetchers and
  util unit tests, and the flakes suite: 43 passed, 0 failed, lang-gc
  skipped (it always skips)
### 2026-11-19 on beryllium: attribute set iteration (B3)

| Build | hello | minimal NixOS | real system | real system RSS |
|---|---|---|---|---|
| `fast-eval` | 0.927 G | 17.55 G | 60.51 G | 1532 MB |
| B3 (`fe-b3-attriter`) | 0.929 G | 17.55 G | 58.84 G | 1548 MB |
| B3, flatten on the first walk | 0.929 G | 17.80 G | 64.90 G | 1700 MB |
| B3, flatten the base on the second walk | | 17.65 G | 63.87 G | 1540 MB |

Medians of 3 interleaved runs of `instructions:u`, `nix eval --read-only
--no-eval-cache` on hello.drvPath, `bench/scripts/nixos.nix` and the
system at `git+file:///etc/nixos?rev=19709e05`. RSS is the peak from
`getrusage`, which moves by 20 MB between runs. Script:
`bench/b3-variants/perf.py`. The drv paths equal base's

- A set with one layer walks as a pointer range. A layered set merges up
  to eight cursors with a linear scan instead of a heap
- `//` merges two one-layer sets from spans of `Attr`, and copies a
  one-layer right side into a new layer the same way
- The real system saves 2.8%. hello and the minimal NixOS barely use
  layered sets or big `//` merges and don't move
- Flattening a layered set when it is walked costs more than it saves.
  Layered sets are mostly walked once, and the copy of a large base such
  as `pkgs` is an extra walk plus a GC allocation. Flattening on the first
  walk needs a cache pointer in every `Bindings`, which grows its header from
  24 to 32 bytes, and adds
  10% instructions and 10% peak RSS. Flattening only the layers below the
  top on the second walk fits in the existing header (a 16-bit
  `numLayers` and a flag) and still adds 8.6%. Neither is kept, so
  `Bindings` keeps its layout and C1 starts from the same header. Both
  patches are in `bench/b3-variants/`

Tests: libexpr unit tests 398 passed, 0 failed, including
`BindingsTest` (5000 random stacks of 1 to 8 layers against a `std::map`
model). `tests/functional/lang` passed, lang-gc skipped. T0 `-s all`
against base: 0 of 1507 cases differ. Its two system cases were flaky in
base on the first run, which unpacked flake inputs into the Git cache, and
matched on a rerun of `-s system --no-cache`

### 2026-11-19 on beryllium: string contexts (B4)

`NixStringContext` is a class instead of a `std::set`. Elements copied
from a string value stay as that value's `StringData` pointers, in a
GC-scanned vector, and are parsed only when a caller reads the builder
element by element. Making a string sorts and dedupes the pointers with
`compareEncodedContextElems`, which orders encoded strings the way the
parsed elements compare, and reuses them, so no element is printed or
allocated again. A builder holding one value's context and nothing else
gives that context array back as is. Elements read back from values are
parsed with `parseValid`, which skips the store path checks

The callers keep their `NixStringContext &` signatures, so this is not the
L refactor the plan feared. The gain is smaller than its 3%: with B1 and
B2 in, context work was 3.0% of the system eval's main-thread cycles in
the `fast-eval` profile (copyContext 1.7%, the rest building and freeing
sets), and most of what is left is `derivationStrict`, which needs typed
elements for `drv.inputs`. Instructions (`perf stat -e instructions:u`, 3
interleaved rounds, median, dev builds of `fast-eval` with and without
the change):

| Workload | fast-eval | B4 | Change |
|---|---|---|---|
| real system toplevel, `--no-eval-cache --read-only`, `/etc/nixos` at T0's pinned rev | 56.16 G | 55.70 G | -0.8% |
| `hello.drvPath`, `--impure` | 925.2 M | 910.9 M | -1.5% |

The first commit alone gave -0.5% and -1.2%. Sorting the elements by
content before parsing them in `derivationStrict` made it slower (56.16 G),
since pointer dedupe already catches most repeats, so it was dropped.
In the B4 profile `derivationStrict` parsing its context is 1.2% of the
main thread, 40% of it store path checks, which `parseValid` removes

Checks:

- T0 `eval-diff.sh -s all` against the base build: 0 of 1507 cases differ
- New `nix-expr-tests` cases: `compareEncodedContextElems` against
  `NixStringContextElem::operator<=>` on every pair of 148 elements (two
  levels of nested outputs, names that are prefixes of each other, empty
  output names) and on random pairs, and `parseValid` against `parse` on
  random elements
- A probe of `getContext`, `appendContext`, `hasContext`,
  `unsafeDiscardOutputDependency`, `addDrvOutputDependencies`,
  `substring`, `match`, `split`, `replaceStrings`, `concatStringsSep`,
  `toJSON` and derivations with structured attrs, plus seven context
  errors, written into chroot stores: output identical to the base build
- nix-expr-tests, lang, eval, readfile-context, structured-attrs,
  derivation-advanced-attributes, derivation-json,
  import-from-derivation, impure-derivations, eval-store, pure-eval,
  impure-eval, eval-cache, and the dynamic derivation tests eval-outputOf,
  dep-built-drv, build-built-drv, text-hashed-output, recursive-mod-json:
  22 passed, lang-gc skipped (it always skips). nix-store-tests passes
  with `HTTPS_PROXY` unset and fails its 3 HTTPS cases with it set, as
  A6 found
### 2026-11-20 on beryllium: small interpreter fixes (B6)

| Build | hello | minimal NixOS | real system |
|---|---|---|---|
| `fast-eval` | 0.868 G | 16.95 G | 53.06 G |
| B6 (`fe-b6-interp`) | 0.854 G | 16.63 G | 52.25 G |
| Change | -1.6% | -1.8% | -1.5% |

Medians of 3 interleaved runs of `instructions:u`, `nix eval --read-only
--no-eval-cache`, same workloads and pinned `/etc/nixos` rev as B3, with
`bench/b6-variants/measure.sh 3 "hello nixos sys" base=<prefix>
new=<prefix>`. Both builds are `build.sh dev` from this worktree, so both
link the Nix libraries into `nix` statically. Peak RSS does not move

Each fix measured against the step before it:

| Fix | hello | minimal NixOS | real system | Kept |
|---|---|---|---|---|
| Value and size-1 env caches as `EvalMemory` members | -0.9% | -1.4% | -0.9% | yes |
| Free lists for envs of 2 to 8 slots | -0.1% | -0.1% | -0.2% | yes |
| libexpr with `-fno-plt` | -0.6% | -0.4% | -0.4% | yes |
| plus `-fvisibility-inlines-hidden` | | | no further change | no |
| Formals matched by a merge with a small one-layer set | 0.0% | +0.2% | -0.1% | no |
| Skip the profiler hooks in an outer `callFunction` | +0.3% | +0.9% | +0.5% | no |
| `ExprLambda::maybeThunk` returns the closure | -0.1% | -0.25% | -0.15% | no, changes output |

- The caches were `thread_local std::shared_ptr` behind a TLS init
  check. The list heads now sit in a `GC_MALLOC_UNCOLLECTABLE` block owned
  by `EvalMemory`, which the collector scans. No other thread allocates
  values, since the prefetch and parse threads only build ASTs
- Binary search per formal is already cheap. Most argument sets are
  small and the set's array is hot after `forceAttrs`
- Moving the call body into its own function costs more than the
  `Finally` and the two hook tests it skips
- A lambda or `{ }` without a thunk shows up in output:
  `nix-instantiate --eval -E '{ f = x: x; e = {}; }'` prints
  `{ e = <CODE>; f = <CODE>; }` on base, and `builtins.trace` prints
  `«thunk»` for an unforced attribute, where both would print the
  value. The plan said only the stats change, which is wrong, so the
  shared `{ }` was not built. Upstream already does this for strings,
  numbers and paths, so it is the owner's call
- The plan's 2.6% for PLT stubs and `__tls_get_addr` came from a build
  that linked libexpr as a shared library. With the static link they are
  0.4% of cycles on the minimal NixOS, which is why `-fno-plt` saves
  less than that and hidden inlines save nothing

The dropped variants are in `bench/b6-variants/`

Checks: T0 `eval-diff.sh -s all` against base, 0 of 1507 cases differ.
libexpr unit tests 398 passed, 0 failed. `tests/functional/lang` passed,
lang-gc skipped. hello and the minimal NixOS with `GC_INITIAL_HEAP_SIZE=2000000
GC_FREE_SPACE_DIVISOR=50` (54 and 159 collections) give base's drv paths
### 2026-11-19 on beryllium: symbols, readDir, GC heap (B5, B7, B9)

Instructions from `perf stat -e instructions:u`, all threads, with
`measure.sh` and `ab.sh` in `work/scratch/` of `fe-b579`, builds
interleaved. The real system is `$SYS` with `--read-only
--no-eval-cache`, at load 13 to 60

| Step | hello | minimal NixOS | real system |
|---|---|---|---|
| `fast-eval` | 927.3 M | 17.55 G | 60.72 G |
| B5, symbols through the thread's cache | 927.3 M | 17.43 G | 60.29 G |
| B7, one listing of a store directory | 890.6 M | 17.35 G | 60.28 G |
| B9, `gc-initial-heap-size` 512 MiB (default) | | 16.04 G | 63.03 G |
| B9, `gc-initial-heap-size` 2 GiB | 892.1 M | 14.41 G | 50.76 G |

- B5: `SymbolTable::create` goes through the parser's thread-local cache
  and interns in the table on a miss, so ids keep their order. hello
  gains nothing, since its readDir names are new to the table, and the
  cache's insert path is now 3.4% of its samples
- B7: impure evaluation reads through a union of the root file system
  and the store, and a store directory was listed by both and merged.
  The store accessor now skips the second listing when it is the same
  physical directory, after its usual checks. On hello, readDir went
  from 16.4% to 10.7% of samples and task clock from 176.6 to 162.3 ms
  (`-r 10`, three rounds). Most of what is left is the one listing and
  interning names the table has not seen. Reading with `getdents64`
  would save part of `readdir`'s 0.8%, so it was left out
- B9: the initial heap is the `gc-initial-heap-size` setting, 512 MiB
  by default, at most a quarter of RAM or of the cgroup's `memory.max` or
  `memory.high`. `GC_INITIAL_HEAP_SIZE` still wins. Medians of five
  interleaved runs against the old 384 MiB heap:

  | Workload | Heap | Instructions | User | Peak RSS |
  |---|---|---|---|---|
  | minimal NixOS | 384 MiB | 17.34 G | 2.24 s | 800 MB |
  | minimal NixOS | 512 MiB | 16.04 G | 1.91 s | 933 MB |
  | minimal NixOS | 2 GiB | 14.41 G | 1.58 s | 1004 MB |
  | real system | 384 MiB | 60.39 G | 7.62 s | 1561 MB |
  | real system | 512 MiB | 63.03 G | 8.25 s | 1487 MB |
  | real system | 2 GiB | 50.76 G | 5.11 s | 2042 MB |

  The real system is 4% worse at 512 MiB than at 384 MiB: it collects at
  other points and ends with a smaller heap. Wall times are within noise
  for all three (system 5.96 to 6.01 s, NixOS 1.86 to 1.91 s), since GC
  marking runs on idle cores. An earlier sweep with the environment
  variable: 1 GiB saves 11% on the system with no RSS change, 1.5 GiB and
  up 16%. Under `systemd-run -p MemoryMax=1G` the minimal NixOS starts
  at 256 MiB and collects 4 times, at 600M 5 times

Tests: readDir cases in `work/scratch/rd/cases.sh` (symlinks to a file,
a directory and nowhere, a FIFO, a socket, missing paths, a file,
`/nix/store` itself, store paths through `/run/current-system`) print
the same as base. T0 `eval-diff.sh -s all` against base: 0 of 1507
cases differ, with the two system cases flaky in base (first-run Git
cache messages); base, new and base again print the same system drv.
Suites lang, toString-path, restricted and the expr, util and store unit
tests: 6 passed, 0 failed, lang-gc skips itself. The store tests' HTTPS
cases need the sandbox's `HTTPS_PROXY` unset

### 2026-11-20 on beryllium: store and start-up follow-ups

Round trips are the system eval in write mode, `--no-eval-cache`,
through a 2.35.6 daemon (`nix daemon --force-untrusted`) over a chroot
store that already holds the closure, counted with strace as reads on
the socket after a write. Instructions and wall are medians of 3
interleaved runs at load 2 to 4, static dev builds of each commit:

| Commit | Round trips | hello | minimal NixOS | system, write mode | system wall |
|---|---|---|---|---|---|
| fast-eval | 3,869 | 840.5 M | 16.53 G | 52.43 G | 5.68 s |
| flush and fail (`fe-store-fu~4`) | 3,869 | 840.2 M | 16.53 G | 52.45 G | 5.70 s |
| queued sources (`fe-store-fu~3`) | 132 | 840.2 M | 16.53 G | 53.04 G | 5.51 s |
| valid paths cached (`fe-store-fu~2`) | 125 | 840.2 M | 16.53 G | 53.00 G | 5.49 s |
| prefetcher gate (`fe-store-fu~1`) | 125 | 662.8 M | 16.54 G | 53.03 G | 5.54 s |

- A failed queued write now fails the command with the daemon's message
  and exit status, also when an evaluation error came after it, and
  `nix eval`, `nix-instantiate` and `nix-env -q` print nothing. The
  evaluation trace above the message is gone, since the write fails
  after the evaluator left the derivation. Test:
  `tests/functional/derivation-write-errors.sh` (read-only store dir
  behind a daemon)
- What the 3,869 were: 2,180 AddToStore of `builtins.toFile`, 40 of
  sources without a fetcher cache key, 1,437 IsValidPath of sources
  with one. Text files and small sources now go in one
  AddMultipleToStore per flush (sent whether valid or not, as
  AddToStore does, with the daemon's temp root); cached sources are
  checked with the derivations and copied at the flush if gone. The
  client hashes the text files, 1.2% more instructions
- Into fresh chroot stores, fast-eval and the branch write the same
  19,428 paths, and `nix path-info --all --json` agrees on NAR hash,
  size, content address, references, deriver and signatures
- Positive `isValidPath` answers: a build with 800 built inputs
  (`bench/scripts/a6/wide.nix` in a chroot store) went from 492 M to
  445 M instructions. The entry goes when a GC in this process deletes
  the path, as queryPathInfo's does
- Prefetcher gate: the threads start once 512 imports are queued. hello
  queues 122, minimal NixOS 2,486, the system 2,822. On hello, task
  clock 155 to 129 ms and max RSS 162 to 110 MB; the system holds
  (52.06 to 52.05 G, 4.97 to 4.98 s, 1563 to 1557 MB, read-only)
- The lock file cache was not done. On the hit (88.6 M through the
  daemon) the lock file costs 4.0% of the samples: JSON parse 2.2%,
  building the nodes 1.5%. A disk cache would still have to build the
  nodes, so it saves at most about 2%

Tests: T0 `eval-diff.sh -s all` against the base build, 0 of 1507 cases
differ. `meson test` suites main, flakes, ca and the store, expr, flake
and fetchers unit tests, without `HTTPS_PROXY`: 192 passed, 3 failed, 6
skipped. The 3 are `build-remote-trustless-should-{pass-2,pass-3,fail-0}`,
the "File name too long" lock file of long worktree paths seen before

### fe-mem landing check, 2026-11-27

Rebased onto fast-eval with fe-io-quick (13932b00e), built, and gated:
`meson test` nix-expr-tests, nix-util-tests, lang, lang-gc, gc-initial-heap-size,
config, eval, flakes, remote-store gave 9 passed, 0 failed, 1 skipped (lang-gc,
exit 77). T0 `-s all`: 0 of 1507 cases differ

Held back because of the first commit's effect on beryllium. The system nix.conf
has `gc-initial-heap-size = 2G`, which this fix applies for the first time.
Interleaved medians on a quiet machine, `work/scratch/land-1/ab.py` in the
fast-eval worktree (t2 is the system extended with `pkgs.hello`, writing):

| Run | fe-io-quick | fe-mem (2G applies) | fe-mem at 1G |
|---|---|---|---|
| t2, 5 runs | 44.54 G, 4.97 s, 1691 MB | 41.51 G, 5.33 s, 2030 MB | 44.55 G, 5.08 s, 1576 MB |
| system eval, writing, 5 runs | 44.78 G, 4.99 s, 1683 MB | 41.70 G, 5.32 s, 2053 MB | 44.78 G, 5.13 s, 1580 MB |
| system eval, read-only, 3 runs | 43.78 G, 4.01 s, 1677 MB | 40.72 G, 4.21 s, 2033 MB | 43.78 G, 4.05 s, 1543 MB |

The 2G heap saves 6.8% of instructions but adds 20% peak RSS and about 7% wall
time, mostly sys time for the bigger heap's page faults. mimalloc without THP
advice and divisor 2 (the 1G column) cost the same instructions, 7% less RSS
and 1 to 2% more wall, which is within noise here. Their gains in the commits
were measured at load 30 to 90, where THP compaction stalls

Rerun on 2026-12-02, 12 interleaved runs per size through `NIX_CONFIG`
(`--option` comes too late, `initGC` runs before the command line is parsed):

| Heap | wall | user / sys | instructions:u | faults | peak RSS | GCs |
|---|---|---|---|---|---|---|
| 1G | 5.53 s | 4.82 / 0.93 s | 45.25 G | 384 k | 1505 MB | 2 |
| 1536M | 5.70 s | 4.40 / 1.13 s | 41.90 G | 493 k | 1934 MB | 1 |
| 2G | 5.74 s | 4.32 / 1.13 s | 41.94 G | 496 k | 1933 MB | 1 |

The bigger heap skips one collection, whose marking ran on the parallel marker
threads, so the saved CPU doesn't shorten the eval. Its 112 k extra first-touch
faults land on the main thread and are the whole wall gap. Cache and TLB misses
drop at 2G, so locality isn't the cause. Stock mimalloc at 2G gave sys 1.89 s
and wall 6.12 s against 1.09 s and 5.74 s, so the no-THP commit helps

Owner decision: land all of fe-mem and drop the 2G line from /etc/nixos, so
beryllium keeps the 1G default

### fe-build landing check, 2026-12-02

Rebased onto fast-eval c53c257ad with no conflicts. Gates: nix-store-tests and
nix-util-tests 2 passed; functional suites main, ca and local-overlay-store 169
passed, 0 failed, 7 skipped (exit 77). T0 `-s all`: 0 of 1507 cases differ. The
beryllium system drvPath matches base

Build side, `work/scratch/land-2/` in the fast-eval worktree, medians of 3
interleaved runs on the mirror store of the 13 switch builds (`b13.sh`). "Root"
runs Nix as root of a user namespace with the nixbld users, the only setup
where the stub reuse applies (beryllium's daemon builds)

| Run | tip | fe-build |
|---|---|---|
| 13 builds, rootless | 7.53 s task, 7.36 s wall, 21.57 G | 7.31 s, 7.02 s, 22.00 G |
| 13 builds, root | 7.84 s task, 7.70 s wall, 21.58 G | 6.70 s, 6.56 s, 22.11 G |
| one build, 2,216 inputs, fresh process | 221 ms task, 277 ms wall, 512 M | 159 ms, 215 ms, 317 M |

Outputs (NAR hash, size, references) are identical across all 18 runs. As
root, mkdirat drops from 32,858 to 8,343 and unlinkat from 35,200 to 10,675,
and no `.chroot` or `.chroot.spare` directory is left after the process exits.
Instructions rise by 0.43 G over 13 builds: the recursive CTE costs about 1 G
against 0.7 G for the walk it replaces once the path info cache is warm, and
the bind changes add about 0.27 G of path handling. CPU time still drops, and a
build without the SQL commit was 30 to 100 ms slower than with it

Substituters (`subst.sh`, beryllium's three, fresh narinfo cache, 8 rounds):
dry run of figlet's closure 1.29 s to 0.33 s, substituting figlet alone 536 to
334 ms. Same output and the same chosen cache. Target 2 eval unchanged (41.64
G, 5.18 s both)

### fe-drv landing check, 2026-12-02

Rebased onto fast-eval. Two conflicts, both with fe-daemon: `~RemoteStore`
now stops the writer thread, then waits for the connection opened ahead, and
`inputMasked` reads the in-memory memo in place and falls back to the
persistent drv-hash memo. Gates: nix-store-tests, nix-util-tests and
nix-expr-tests 3 passed; functional suites main, ca and dyn-drv 169 passed,
0 failed, 7 skipped (exit 77). T0 `-s all`: 0 of 1507 cases differ. The
beryllium system drvPath matches base

TSan build (`build.sh tsan`): a client writing 3,000 chained derivations with
text inputs through a private daemon, new and then all valid, and the
functional tests derivation-write-errors and remote-store gave no reports.
TSan aborts forking daemons unless `die_after_fork=0`

Against the fe-build tip build, `work/scratch/land-2/` in the fast-eval
worktree, interleaved medians:

| Run | tip | fe-drv |
|---|---|---|
| system eval, read-only, 5 runs | 40.82 G, 4.35 s, 2004 MB | 37.64 G, 4.28 s, 2017 MB |
| hello, read-only, 15 runs | 0.635 G, 135 ms | 0.608 G, 130 ms |
| t2 with a new package, private daemon, 5 runs | 41.63 G, 4.77 s | 38.42 G, 4.21 s |
| system eval, all written, private daemon, 5 runs | 41.82 G, 4.60 s | 38.59 G, 4.18 s |

The daemon runs (`drv-daemon.sh`) use a tip daemon on fe-build's mirror
store; the system daemon was left alone. Peak RSS in write mode, one run each:
t2 2012 to 2001 MB, system 1961 to 2003 MB. A write-mode eval that queues 512
derivations now opens a second daemon connection for the writer thread

### fe-interp landing check, 2026-12-02

Clean rebase onto fast-eval 7a1b29650. Gates: nix-expr-tests and lang 2
passed, 0 failed, on the dev build and on an ASan and UBSan build (no
reports). T0 `-s all`: 0 of 1507 cases differ. The beryllium system drvPath
matches base. The packaged build (`.#nix-expr .#nix-cli`) compiles

Interleaved medians, `work/scratch/land-3/` in the fast-eval worktree. The
packaged builds are what the system runs, against the system's own 7a1b296
package. The dev builds (debugoptimized, frame pointers) use fe-drv's build
as the tip, which differs from 7a1b29650 by one renamed static:

| Run | packaged tip | packaged fe-interp | dev tip | dev fe-interp |
|---|---|---|---|---|
| system, read-only, 7 runs | 41.28 G, 20.42 G cycles, 3.85 s | 39.59 G, 19.86 G, 3.76 s | 40.81 G, 20.29 G, 3.85 s | 41.55 G, 20.53 G, 3.90 s |
| t2 read-only, 7 runs | 41.05 G, 20.31 G, 3.85 s | 39.50 G, 19.86 G, 3.77 s | 40.57 G, 20.09 G, 3.83 s | 41.45 G, 20.45 G, 3.90 s |
| hello, read-only, 15 runs | 0.615 G, 0.307 G, 132 ms | 0.576 G, 0.299 G, 126 ms | 0.608 G, 0.308 G, 132 ms | 0.592 G, 0.303 G, 127 ms |

Instructions:u, cycles:u, wall. The packaged build gains 4.1% instructions,
2.8% cycles and 2.5% wall on the system eval. The dev build loses 1.8%
instructions and 1.2% cycles there: in an instructions:u profile
callFunction, ExprVar::eval and the layered iterator shrink and ExprCall::eval,
eqValues and GC_push_contents_hdr grow, so in the dev build inlining moves the work
more than it removes it. Peak RSS is within 0.5% (1551 to 1555 MB)

### fe-prim landing check, 2026-12-03

Twelve commits on fast-eval 7e3ed89d1 (prim-1 to prim-9, `work/ocean/land-5.md`
has the per-commit micro numbers). Gates on the branch tip: nix-expr-tests and
lang 2 passed, 0 failed, on the dev build and on an ASan and UBSan build (no
reports). T0 `-s all`: 0 of 1507 cases differ. The beryllium system drvPath
matches base. fromTOML differential test: 401 files and 7,980 mutants, 0
mismatches, table order included. builtins.match differential test: the 79
eval regexes on their 34,854 real subjects, 193 nixpkgs regexes, and 1,926
random patterns on 1.26 M strings, 0 mismatches

Interleaved medians, `work/scratch/prim/` in the fe-prim worktree. Packaged
builds against the packaged f4d5da4 (7e3ed89d1 minus NOTES); dev builds against
fe-interp's build of 7e3ed89d1:

| Run | packaged tip | packaged fe-prim | dev tip | dev fe-prim |
|---|---|---|---|---|
| system, read-only, 7 runs | 40.98 G, 21.45 G cycles, 4.19 s | 37.59 G, 19.73 G, 3.90 s | 41.66 G | 37.99 G |
| t2 read-only, 7 runs | 40.91 G, 22.48 G, 4.54 s | 37.48 G, 21.01 G, 4.28 s | 41.60 G | 37.93 G |
| hello, read-only, 15 runs | 0.576 G, 0.342 G, 145 ms | 0.547 G, 0.316 G, 137 ms | 0.592 G | 0.560 G |

Instructions:u, cycles:u, wall. The packaged build drops 8.3% instructions and
8.0% cycles on the system eval and 5.0% instructions on hello. Wall and cycles
ran at load 14 to 25, so read them loosely. Peak RSS: system 1548 to 1550 MB,
hello 93 to 87 MB

### fe-t2 landing check, 2026-12-03

Three commits on fast-eval c1843bbd9: t2-6 checks Git object hashes per
repository instead of turning on libgit2's process-wide check, a test file for
canonicalisePathMetaData, and t2-7, which canonicalises an output through
directory descriptors (`work/ocean/land-6.md` and `land-7.md`). Gates on the
branch tip: unit tests and the main, flakes, git, git-hashing, ca and
local-overlay-store functional suites, 216 passed, 0 failed, 7 skipped. T0
`-s all`: 0 of 1507 cases differ. The beryllium system drvPath matches base

Interleaved medians, `work/scratch/t2/` in the fe-t2 worktree. Packaged builds
against the packaged f712ee9 (c1843bbd9 minus NOTES); dev builds against
fe-prim's build of c1843bbd9:

| Run | packaged tip | packaged fe-t2 | dev tip | dev fe-t2 |
|---|---|---|---|---|
| system with hello added, 5 and 3 runs | 56.09 G, 34.09 G cycles | 54.05 G, 33.53 G | 57.65 G | 55.60 G |
| system-path copy build in a private store, 5 runs | 2.069 G, 2.97 s task-clock | 1.929 G, 2.94 s | 2.050 G | 1.911 G |

Instructions:u, the build row for the whole process tree. The eval drops 3.6%
instructions, since SHA1DCUpdate leaves the profile. The output build drops
6.8%; strace of the main thread shows the same syscall counts. narHash, narSize
and references of the built output match across 29 tip and fe-t2 builds,
dev and packaged, rootless and as root of a user namespace. Cycles and wall
ran at load 10 to 20

### fe-t2b landing check, 2026-12-03

Seven commits on fast-eval 4c2b2e4fd that cut the cost of registering a built
output (`work/ocean/land-9.md`): a 32 KiB buffer in front of the reference
scan's tee, the inodes seen in a flat hash set, euid and egid read once per
walk, a test for stripping extended attributes, `listxattrat` and
`removexattrat` with a path fallback so the walk builds an entry's path only
for errors, and two dumpPath trims (no second name map without the case hack,
one filter path per entry). Gates on the branch tip: nix-store-tests and both
nix-util-tests, 3 passed; the main and local-overlay-store functional suites,
145 passed, 0 failed, 6 skipped. T0 `-s all`: 0 of 1507 cases differ. The
beryllium system drvPath matches base. The packaged build of nix-store,
nix-util, nix-cli and their tests passes

System-path copy build in a private store (`work/scratch/t2b/` in the fe-t2b
worktree), instructions:u of the whole process tree, interleaved medians
against the tip (fe-t2's dev build and the packaged 0f06d75):

| Run | tip | fe-t2b | change |
|---|---|---|---|
| dev, user namespace, 5 runs | 1.9114 G | 1.1753 G | -38.5% |
| dev, rootless, 5 runs | 1.9113 G | 1.1755 G | -38.5% |
| packaged, rootless, 5 runs | 1.9291 G, 2.97 s task-clock | 1.1763 G, 2.84 s | -39.0% |
| packaged, user namespace, 3 runs | 1.9293 G | 1.1764 G | -39.0% |

Per commit, user namespace, dev: buffer -22.1%, flat set -1.1%, euid -0.07%,
listxattrat and lazy paths -16.3%, name map -3.3%, filter path -1.5% (each
against the one before). narHash, narSize and references match across 102 tip
and fe-t2b builds

### fe-t2c landing check, 2026-12-03

Four commits and a test on fast-eval 05685a8bb that cut the NAR dump's cost
when a built output is registered (`work/ocean/land-10.md`): the dump gathers
its framing in a local buffer instead of three sink calls per string, reuses
one accessor path and one filter path per directory, reads symlinks without a
CanonPath or a zeroed 1 KiB vector, and skips lstat for entries that readdir
typed as symlinks or directories when the accessor says its types are exact
(only PosixDirectorySourceAccessor without mtime tracking). Gates on the branch
tip: nix-util-tests (both), nix-store-tests, nix-fetchers-tests and
nix-expr-tests, 5 passed; the main and local-overlay-store functional suites,
145 passed, 0 failed, 6 skipped. T0 `-s all`: 0 of 1507 cases differ. The
beryllium system drvPath matches base. The packaged build of nix-util,
nix-store, nix-cli and nix-util-tests passes

System-path copy build in a private store, instructions:u of the whole process
tree, interleaved medians against the tip:

| Run | tip | fe-t2c | change |
|---|---|---|---|
| dev, user namespace, 5 runs | 1.1850 G | 1.0119 G | -14.6% |
| dev, rootless, 5 runs | 1.1852 G | 1.0108 G | -14.7% |
| packaged, rootless, 5 runs | 1.1763 G, 2.94 s task-clock | 1.0001 G, 2.89 s | -15.0% |

Per commit, user namespace, dev: framing -8.5%, paths -0.75%, readLink -3.2%,
lstat skip -2.9% and 44,873 fewer fstatat calls (each against the one before).
narHash, narSize and references match across 45 tip and fe-t2c builds

## Left to do

- Decide on mimalloc eager commit, which is most of the memory the
  pool threads cost
- Time the goto parser against the recursive one on a quiet machine
- Find what the prefetch threads keep: 38 MB for the first one on `hello`
- Keep the lexer's location and output pointer in registers across the
  inner loop; `adjust` and `emit` load and store them every token
- Shrink the parser's symbol cache or its entries: the probe misses
  cache on 37% of its samples once the table outgrows L2
- Build and test NEON under qemu-aarch64
- Decide on the cachix spool hook (`bench/a6-proposals/cachix-spool.patch`)
- Reading the 55 KB lock file is 4% of an eval cache hit, of which a
  parse cache could save about half; not done (see store follow-ups)
- Kernel time per sandboxed build (10 ms) and per input path (0.07-0.13
  ms) need kernel profiles, which `perf_event_paranoid` 2 rules out
