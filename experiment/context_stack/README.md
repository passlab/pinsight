# context_stack — experiment for the S2 context-stack design

Prototype + validation for the design in
`pinsight-eval/docs/design/s2_cct_impl_plan.md` §3 (rev 14/15): keep the
last call stack per thread in TLS as (CFA, IP) pairs; at each record,
unwind step-wise (`_Unwind_Backtrace`, libgcc — no new dependency) only
until the live stack connects with the cached one; the record carries a
delta (`ctx_popped` + `ctx_entered[]` + `ctx_seq` + periodic resync)
instead of a full 256 B backtrace; full paths are rebuilt offline by
replay.

Files:
- `context_connect.{c,h}` — the core, written to be lifted into the
  library: cached TLS stack, step-wise connect with early stop,
  cut-by-truncation, tool-frame skip, delta + resync + stats.
- `replay.h` — the offline reader logic: delta replay + `ctx_seq` gap
  detection (lost record → context *unknown*, never silently wrong, until
  the next resync).
- `test_correctness.c` — validates cache == truth and replay == truth at
  every record (truth = full walk at the same instant): deepen/regrow,
  recursion, stack-slot reuse (equal-CFA case confirmed exercised),
  randomized call tree with `alloca`-varied frames and lexgion-style
  region markers, drop/resync recovery, a trace that begins in the middle,
  two threads.
- `bench.c` — cost per record vs today's full `backtrace()` copy.

`make run` builds and runs both. Status 2026-10-19: **ALL PASS**.

## Finding 1 — the ABA hazard is real and systematic (and fixed)

A plain single-frame (CFA, IP) match is NOT safe. The test's random tree
reproduced it deterministically: a frame's resume-IP legitimately moves
when the same activation calls from a different call site (gcc had
unrolled a loop into two call sites); its old child returned and the NEW
child reoccupied the same CFA at the same internal call site — (CFA, IP)
collide with the dead activation, the walk stopped there, and the stale
parent IP survived below the connect point (wrong call site, correct
function; healed at the next resync — all observed before the fix).

**Fix: confirmation depth K** (`CTX_CONFIRM_K`, default 3): a candidate
connect must be followed by K−1 further consecutive cached matches before
the walk stops. The frame that advanced its call site is by definition a
mismatch and sits directly below the rebuilt subtree, so small K kills the
systematic case. Cost: +(K−1) unwind steps per record. Residual ABA
(K-deep aligned rebuilds) remains theoretically possible; it is bounded by
resync (≤ N records), and is a wrong call site inside the correct
function, never a wrong function at the matched frame. With K=3 all tests
pass including the adversarial tree.

## Finding 2 — cost (this box, gcc -O2, 200k reps)

| ns/record            | depth 8 | depth 32 | depth 128 |
|----------------------|--------:|---------:|----------:|
| glibc backtrace (full copy, today) | 1687 | 4571 | 16538 |
| full `_Unwind` walk  | 1928 | 4705 | 16724 |
| connect, steady state | 976 | 980 | **978** |
| connect, 2-frame churn | 1065 | 1080 | 1101 |

- Connect is **depth-independent** (~1 µs flat); full backtrace is
  O(depth) — 4.7× cheaper at depth 32, 17× at depth 128. Plus the record
  payload drops from 256 B to ~4 B steady state.
- The ~1 µs floor is mostly fixed cost: `_Unwind` context init + the
  `dladdr`-based tool-frame skip (2 calls/record in the experiment).
  Production should replace `dladdr` with an address-range compare
  (libpinsight's own .so range) — expected to cut several hundred ns.
- `full _Unwind walk ≈ glibc backtrace` confirms `_Unwind_Backtrace` is
  the right basis (it is what glibc uses internally); early termination is
  where all the win comes from.

## Finding 3 (2026-12-19) — a trace that begins in the middle

The replay began in the state "valid" with an empty stack. A trace need not
begin with a thread's first record (a session that starts while the program
runs, a rotated chunk, a live reader): its first record is then a delta, it
was applied to the empty stack, and the path was wrong with no gap to detect
it by (923 failed checks over 30 starting points of the N=32 log). The
replay now begins as "unknown" and becomes valid at the first resync record
(`late_start_test`, C6b: unknown for at most N records, then replay ==
truth). Found while step 3.3 of the hybrid review fixed the same error for
the names of sampled Python functions; the rules that follow for the
integration are in the plan, section 3.7.

## Finding 4 (2026-12-19) — a node id per record in place of the delta

The user's question when phase 4 began: can the tree be written by records
of its own (as the manifest is), so that no thread has to write its full
stack every N records? The experiment got a second variant to answer it,
`ctx_connect_node()`: the same walk and the same cache, and next to each
cached frame the node of that frame in a tree the thread keeps. A node is
(parent, return address). The record carries the id of the node of its
innermost frame, 4 bytes. The definition of a node (id, parent id, address)
is written before the first record that uses it, and once more after each
"epoch change", which stands for a manifest burst: this is the rule the
Python sampler follows for the names of code objects. Ids are taken in
blocks from one counter of the process and are never used again, so a
definition found anywhere in a trace holds for every record of that id.
There is no periodic full walk; the cache is rebuilt from a full walk at a
thread's first record of each epoch.

Checked (`test_correctness.c`, the same programs as for the delta):

- C9: with the whole trace read in order, the path a reader builds from
  the definitions is the truth at every record (deepen/regrow, recursion,
  slot reuse, the random tree with and without epoch changes, two threads;
  the two threads never define the same id).
- C10: a trace that begins in the middle. From the first epoch change on
  every record has its path at once. Of the 204 records before it, 135
  have their path from definitions written later; the other 69 are
  unknown (their nodes were not used again). None is wrong.
- C11: 14 of 735 definitions lost at random: 33 of 384 records are
  unknown, none is wrong. A lost record of another kind changes nothing
  for any other record.

Cost, ns per record, the minimum of 7 runs on one core. The machine was in
use and every row is about twice the October table above, the backtrace
rows too, so the rows are to be compared with each other:

| ns/record | depth 8 | depth 32 | depth 128 |
|---|--:|--:|--:|
| glibc backtrace (full copy) | 3,122 | 9,118 | 32,428 |
| delta, steady state, no periodic full stack | 2,114 | 2,016 | 2,023 |
| delta, steady state, full stack every 256 records | 1,981 | 2,134 | 2,151 |
| delta, steady state, full stack every 32 records | 2,131 | 2,250 | 3,010 |
| delta, 2 frames change, every 32 | 2,464 | 2,520 | 3,237 |
| delta, 8 frames change, every 32 | 3,601 | 3,753 | 4,398 |
| tree, steady state | 2,105 | 2,051 | 2,037 |
| tree, 2 frames change | 2,309 | 2,369 | 2,410 |
| tree, 8 frames change | 3,412 | 3,549 | 3,548 |

- The tree costs what the delta costs without its periodic full stack. The
  lookup of a child node is not visible (1.28 children looked at per
  lookup; the child found is moved to the front of its parent's list).
- The periodic full stack is what costs: every 32 records it adds nothing
  at depth 8, about 10 % at depth 32 and about 50 % at depth 128. Every
  256 records it adds 5 % at depth 128.
- The tree of the benchmark has 270 nodes of 40 bytes. A tree grows with
  the number of different paths, and a path is a chain of call sites, not
  of functions: the same random program called from a second place in
  `main` made 694 new nodes next to the 750 it had. The integration needs
  a limit on the number of nodes of a thread.

Also changed: the walk's work area was cleared at every record (8 KB, an
initializer); the fields are now set one by one.

## Finding 5 (2026-12-20) — the confirmation over K frames is not enough

Found when the tree variant went into the library (`src/calling_context.c`,
`test/calling_context`): Finding 1's remedy does not hold in general. Take a
function that calls the same chain of calls from two of its call sites,
`f(); f();` with a record at the bottom of `f`'s chain. The frames of the
second chain lie where those of the first lay and have the same return
addresses; the one frame that differs is the caller's, which has moved on to
its second call site. If the chain is K frames or more, the walk from the
innermost frame finds K matching frames, stops, and keeps the caller's old
call site. The same happens after a deep recursion is entered again from
another place. This experiment's programs did not have the pattern (its
recursion is always entered from the same place); the library's test has it
three ways and K = 3 gave wrong paths in each (1 of 3,297 records with eight
threads on a random call tree, and every record after a recursion entered
from a second call site).

What the library does instead: a match counts as the meeting point only if
every remembered frame below it is still what the stack holds, and that is
checked without unwinding. The unwinder reports a frame's return address
together with the address just above the place where the return address is
stored, so on x86-64 a remembered frame's `ip` must be at its `cfa - 8`: one
load and one comparison per remembered frame (measured there: under 1 ns
per frame). Where one differs, the walk goes on to that frame. The check is
exact for frames of a fixed size; the library's head comment has the one
case left (a frame that changes its size, entered again from another
caller). On another architecture the library walks the whole stack at every
record until it has a rule for it.

The experiment's code keeps K = 3: it is the record of what was tried. The
numbers of Finding 2 and Finding 4 compare variants that share the walk, so
they hold; the library's own numbers are in the plan, section 3.10.

## Validated properties

- cache == ground truth after every connect; replay == ground truth at
  every record (384-record adversarial tree × resync N ∈ {4, 32, 256};
  recursion; slot reuse with confirmed equal CFA; 2 threads).
- Drops: every gap detected via `ctx_seq`; replay context is *unknown*,
  never wrong; recovery exactly at the next resync; unknown window ≤ N.
- Region interleave (delta-before-region-op rule): nesting + anchors
  consistent across all records.
- Steady-state delta: ~2–3 unwind steps + K−1 confirm steps, 0 popped,
  0–2 entered.

## Carry into the integration (plan §3)

1. `CTX_CONFIRM_K` (default 3) goes into the design — single-frame match
   is not acceptable.
2. Tool-frame skip by address range of libpinsight.so, not dladdr.
3. Everything else lifts as prototyped: the merge, flush-on-failed-
   confirmation, forced resync on no-connect, resync semantics
   (replace, popped = whole previous path), ctx_seq.
