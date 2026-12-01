# Audit integration notes — compiler optimisation audit (24 Oct 2026)

This document maps every recommendation of
`freshet_penstock_optimization_report.md` to what is now implemented in
the compiler, the acceptance evidence, and the deliberately deferred
work.  Section numbers below refer to the audit report.

## P0 — purity/effect soundness (§2) — DONE

**Problem.** The boolean purity walk in `sema.cpp` conflated "does not
write memory" with `memory(none)` (LLVM's read-none), let a user `@pure`
bypass validation entirely (`f->isPure = f->userPure`), and its builtin
allow-list treated `malloc` / `soa_new` / `freshet.threads` / `soa_len` /
`soa_field_ptr` as memory-free.  Result: a pointer-reading helper was
stamped `memory(none) willreturn` and the §2.2 reproducer printed `00`
instead of `12` at `-O3`.

**Implementation** (`src/effects.cpp`, new):

- `Effects` lattice on every `FnDecl`: `readsArg / readsOther /
  writesArg / writesOther / allocates / freesMem / io / unknownCall /
  mayNotReturn`, computed to a fixed point over the call graph.
  "argmem" = parameter-reachable memory; "other" = globals, heap,
  unknown.  Local allocas are not observable and do not count.
- Reads and writes are tracked **separately**: `return p[0]` is
  read-only (`memory(argmem: read)`), never `memory(none)`.
- `willreturn` needs a termination PROOF: no `while`, no
  arbitrary-condition `for`, no `parfor`, no `assert`, and no position
  on a call cycle (DFS cycle detection after the fixed point).
  Range-`for` loops are proven terminating (bounded, +1 step).
- `@pure` is validated against the spec §3.1 contract ("reads no memory
  and writes no memory") with hard `F0304` errors and precise notes
  ("writes memory through 'p'", "calls 'g', which reads memory", ...).
- Builtin effects are modelled individually: intrinsics are clean;
  `sin/cos/log2/log10` are clean in fast mode (intrinsics) but
  memory-touching under `@strictfp` (libm/errno); `tan` always touches
  memory (no LLVM intrinsic); `malloc`/`soa_new` allocate; `free`/
  `soa_free` free; prints are I/O; `assert` may not return;
  `freshet.threads`/`time_*`/`cycles` read runtime state; `memcpy`/
  `memset`/`soa_len`/`soa_field_ptr`/prefetch are classified through
  their argument roots.
- Argument-root refinement: passing memory rooted in the caller's
  locals/globals to a callee that touches argmem upgrades the caller's
  summary to "other" memory (sound over-approximation).

**IRgen** (`irgen.cpp` `fnAttrBody` / `attrGroupFor`): definition and
call sites share one canonical attribute body, so they can never
disagree (§2.3 rule 2).  Fixed groups #50–#53/#60/#61 keep their
historical meaning; effect-specific combinations (strictfp x effects,
inline x effects, `memory(argmem: ...)`, `memory(none)` without
termination proof) are allocated dynamically from #62 up.

**Evidence.** `tests/pos_effects_repro.fsht` prints `12` at -O0/-O3;
`read_first` carries `#62 = { noinline nounwind memory(argmem: read)
willreturn }` on both its definition and its call sites.  26 new
regression tests cover every §2.4 bullet.

## §3 — runtime IR at -O2 — DONE

- `runtimeLl` builds the cached runtime with `-O2` by default
  (`--runtime-opt=N` overrides, `0` = historical debug runtime); the
  cache key is now `frt_rt_<llvm-major>_o<level>.ll`.
- The `-O4` tuned runtime uses the same level (was hardcoded `-O0`).
- Fixed a latent concatenation bug this surfaced: the runtime `.ll`'s
  own `!llvm.module.flags` (carrying `!"Dwarf Version"`) collided with
  the user module's flags on modern clang ("module flag identifiers
  must be unique"); `stripRuntimeHeader` now drops the runtime's
  module-level named metadata.
- Evidence: `grep -c optnone build/frt_rt_*_o2.ll` = 0; runtime fns
  (`frt_malloc`, ...) now inline into user code (visible in
  `--opt-remarks` records).

## §5 — loop metadata policy — DONE

- No forced vectorisation metadata by default.  `@vectorize for ...`
  emits `vectorize.enable` **without** interleave count;
  `--force-vectorize` restores the historical blanket hint for
  differential testing; fusion propagates the hint to the fused loop;
  `--no-loop-opts` semantics unchanged.
- Report metric renamed: "vectorizable loops" is now "loops w/
  vectorise annotation **[static]**" (audit: an annotation count is not
  proof of vectorisation).

## §8 — vector math — DONE

- Fast FP (the default): `sin`/`cos`/`log2`/`log10` lower to
  `llvm.sin/.cos/.log2/.log10` intrinsics, f32 directly (the historical
  double detour is gone); `tan` keeps its libm call (no intrinsic);
  `@strictfp` functions keep scalar libm calls for everything here
  (errno is memory the strict contract must not hide).
- `--veclib=libmvec` appends `-fveclib=libmvec -fno-math-errno` to the
  backend.  Verified end-to-end: a sin/cos/log2 loop produces
  `_ZGVdN4v_sin`/`_ZGVdN4v_cos` (libmvec AVX2) and `llvm.log2.v4f64`
  in the final optimised IR.
- Accuracy policy documented here and in the language spec: fast mode
  = errno not part of the observable model; strict mode = IEEE +
  errno-visible libm.

## §6 — alias/bounds contracts — PARTIALLY DONE

- `@alias`/`noalias` logic is unchanged (already sound: F0306
  detection suppresses unsound pairs).
- `getelementptr inbounds` emission is unchanged: out-of-object
  indexing is a language-level UB contract (documented), and no
  unproven `nsw/nuw/nonnull/dereferenceable` attributes were added.
  A per-access bounds proof (ownership-based) remains future work;
  nothing new was claimed to LLVM without proof.

## §10.1/§10.4 — runtime serial cutoff — DONE

- `frt_parfor` executes regions with `total <= FRT_SERIAL_CUTOFF`
  inline in the caller (one context, no queue/wake-ups/atomics);
  default 256, env override, `-O4` genome dimension,
  `-DFRT_TUNED_SERIAL_CUTOFF` baking.  Reductions keep exact serial
  semantics (nchunks = 1 through the existing combine loop).
- Scheduler counters (`ST <serial> <dispatched>`) in the `.frtiming`
  file, surfaced by the report as **[runtime]** data.
- Limitation (per the audit): the runtime knows iteration counts, not
  body cost; the threshold is tuned, not derived.  A compiler-side
  per-region cost estimate plumbed through the range struct is the
  natural next step.

## §11 — PGO and -O4 — DONE

- Custom counters are `atomicrmw add ... seq_cst` (thread-safe under
  `parfor`); the `.fprof` format and `--use-profile` flow are
  unchanged.
- LLVM IR PGO: `--llvm-pgo-generate` / `--llvm-pgo-use=<profraw|dir|
  list|profdata>` with automatic `llvm-profdata merge` (tool lookup:
  `--llvm-profdata` > `$LLVM_ROOT/bin` > `$PATH`), matching the
  documented Clang workflow.
- `-O4` (`evo.cpp`): warm-up + repeated samples with MEDIAN fitness
  (not the single fastest run); stdout captured and compared — any
  candidate whose output differs from the reference is rejected
  (checksum gate, also enforced during re-validation); genome gains
  `FRT_SERIAL_CUTOFF` and `veclib` dimensions; the 3% noise gate and
  alternating re-validation are kept.
- Note: the sandbox used for this integration (a clang-compatible
  wrapper without the bundled LLVM profile runtime) cannot link
  `-fprofile-generate` binaries; on stock LLVM 19-23 toolchains it
  works out of the box.

## §12 — target configuration — DONE

- Every build resolves the canonical triple + data layout by probing the
  backend clang (compiling an empty C file): `--target=<triple>` /
  `--portable` probe with `-target <want>` (normalised through the
  backend); a native build probes WITHOUT `-target` and scrapes the
  backend's own default triple.  The module header and the backend
  invocation therefore agree on ONE target by construction instead of a
  hard-coded x86-64 guess — which used to disagree with toolchains
  defaulting to `x86_64-unknown-linux-gnu` (upstream LLVM builds) and
  triggered clang's `[-Woverride-module]` "overriding the module target
  triple" warning on every `.ll` ingest.
- `--portable` selects the generic x86-64 baseline (no `-march=native`).
- The probe-failure path keeps the built-in `x86_64-pc-linux-gnu` header
  pair (a clear warning is printed).  Known limitation: the cached
  runtime `frt_rt_<N>_o<level>.ll` is always compiled with the backend's
  default triple (its header lines are stripped on merge), so genuinely
  cross-target builds inherit host-target runtime codegen.

## §13 — diagnostics and report — DONE

- `--report` labels metrics **[static]** / **[backend]** / **[runtime]**
  and parses the `--opt-remarks` optimisation-record YAML into a new
  layer [2b]: actual loops vectorised, misses with reasons, inlines.
- `--emit-final-ir[=<file>]` writes the final optimised IR the backend
  produced (distinct from `--emit-combined-ir`, which is the backend's
  INPUT).
- Fixed a latent quoting bug: the `-Rpass…=<regex>` flags contain `|`
  and were being shell-interpreted as pipelines.

## §2.4/§13.2/§13.4 — tests — DONE

`tests/run.sh` grew from 41 to 67 tests.  New: the §2.2 reproducer at
-O0/-O3, global-read, alias/rebind, malloc-wrapper, builtin-effect
(IR-attribute) checks, willreturn inspection, four F0304 negatives,
differential -O0-vs-OO3 checksum, runtime-optnone check, `@vectorize`
IR + output, `--force-vectorize`, atomic-PGO-counter check, serial
cutoff (inline/dispatch/default) + ST stats, transcendental intrinsic
lowering + `@strictfp` libm retention, `--emit-final-ir`.
CI policy adopted from the audit: no optimisation attribute ships
without a positive test for its legality and a negative test for the
case where it must not be applied.

## Deliberately deferred (with rationale)

These audit items need dedicated analysis passes and their own
benchmark evidence; none of them block the correctness work above:

1. **§4/§7 loop transforms** — partial unroll / interchange / tiling /
   distribution / unroll-and-jam beyond the existing fusion + full
   unroll.  The costed-transform scaffolding (footprints, alias maps,
   canon forms in `opt_util.cpp`) is in place; each transform needs a
   legality proof + benchmark gate per the audit's "what not to do
   first" guidance.
2. **§6.3 AoSoA** — extending `--soa=auto` with a tiled layout option
   and field-use-driven cost model.
3. **§10.2/§10.3** — per-worker context arenas/stealing and NUMA
   first-touch placement; the serial cutoff addresses the small-region
   dispatch overhead first (measurably the dominant term).
4. **§14 benchmark suite** — a geometric-mean multi-workload harness
   for `-O4`; the checksum gate + median fitness are the measurement
   foundation it needs.
5. **Body-cost-aware serial cutoff** — plumb a per-region cost estimate
   from the front end through `frt_range_t` so the cutoff can react to
   "1000 iterations of expensive work" vs "1000 increments".

---

# Optimisation & proof audit integration (31 Oct 2026)

This part maps every recommendation of
`Freshet_Penstock_Optimisation_Proof_Report.md` (the optimisation and
Lean-proof audit) to the implementation.  Section numbers refer to that
report.  The audit's own order (§13) was followed: correctness hardening
first, then the analysis foundation, then the new passes.

## §4.1–§4.6 — P0/P1 legality hardening — DONE

| Audit item | Fix | Evidence |
|---|---|---|
| §4.1 predicate merge removes impure call | `mergeScan` now requires the shared condition to be referentially transparent (`exprReferentiallyTransparent`: effect-lattice-backed builtin model + pure will-return callees, strict-FP aware) | `tests/neg_lane_merge_impure.fsht` (16 calls preserved), `tests/pos_lane_merge_pure.fsht` (merge still fires) |
| §4.2 unswitch evaluates condition on zero-trip loops | hoist requires proven trip ≥ 1 (`tripCountOf`) OR a provably total condition (`exprTotalAndPure`: no div/rem/shift by non-constant, no dereference, no may-not-return call); same rule in the deep unswitcher | `tests/neg_lane_unswitch_zero_trip.fsht` (prints 0, no trap) |
| §4.3 unrolling does not veto `return` | `unrollInList` vetoes `info.hasReturn`; the clone-safety contract for defer/give/parfor is written out explicitly in the source | `tests/neg_unroll_return.fsht` |
| §4.4 signed-overflow/cast hazards in const eval | new typed bit-vector evaluator `evalConstTyped` (width+signedness, wrapping ops, truncating casts, refuse-to-fold traps); `__int128`-checked trip distances; unroll literals computed mathematically then wrapped | `tests/neg_const_overflow_fold.fsht` |
| §4.5 canon is not a typed normal form | canon literals now carry value+type tags, constant folding in the key is typed and wrapping, commutativity is decided by the typed contract (no float `+`/`*` or `&&`/`\|\|` reordering) | full suite + difftest |
| §4.6 fusion unknown-effect gap | unknown-write now rejects against ANY effect of the other loop (reads AND writes — the output-dependence case the audit called out); dependence classes documented per rule | `tests/neg_fuse_unknown_effect.fsht` (no F0908), `tests/pos_fuse_disjoint_regions.fsht` |

## §6.1/§6.3 — typed const fold + range analysis — DONE

`src/loop_analysis.cpp`:
- **TypedConstFold** (`runTypedConstFoldPass`, default at -O2+): folds
  integer/bool expressions at exact source width; short-circuit `&&`/`||`
  fold without evaluating the unreachable operand; division never folds
  with a zero divisor.  Plus the §6.2 "modest" immutable-constant
  propagation for unique-name non-mut `let`s (NOT a full SCCP — LLVM owns
  that after IRgen).
- **Range/induction analysis**: `Affine` (`a*iv+b`, generalising
  `affineIvarLiteral`), `Interval` (with sound cast-range clamping and
  `imin`/`imax` rules), consumed by every Phase D pass.

## §6.4–§6.9 — Phase D loop transforms — DONE (opt-in)

All in `src/loop_transforms.cpp`, each behind an opt-in flag with a
`--no-*` differential hatch, each emitting an N-* note and a
`--proof-log` premise line; legality premises are documented per pass:

| Pass | Flag | Legality (summary) | Test |
|---|---|---|---|
| FreshetLICM | `--licm` | P1 immutable+unique binding, P2 no inner bindings in init, P3 referentially transparent, P4 nothing read is written by the loop, P5 non-empty trip or total init | `pos_licm.fsht` |
| PartialUnroll | `--partial-unroll` | constant trip in (16,4096], no return/break/ivar-write; domain partitioned exactly into `lo + t*F + k` blocks plus an exact remainder loop | `pos_partial_unroll.fsht` |
| LoopPeel | `--peel` | guard decidable at k=0 and provably constant for k≥1 (injectivity); peeled copy + remainder loop start at lo+1 | `pos_peel.fsht` |
| LoopInterchange | `--interchange` | R1 perfect rectangular nest, R2 bounds RT+total (evaluation counts change both ways), R3 iterations independent, R4 no observable effects, R5 bounds read nothing the body writes; profitability = transposed-stride votes | `pos_interchange.fsht` |
| LoopTile | `--tile[=I[,J]]` | R1–R5 + interval proof bounds ∈ [0,2^62] so the synthesised ceil-shift and tile arithmetic are exact; boundary tiles `imin`-clamped (exact domain) | `pos_tile.fsht` |
| LoopDistribution | `--distribute` | D1 no cross-group flow/anti/output dependence, D2 no unknown effects, D3 no observable effects, D4 bounds RT+total (evaluated twice) | `pos_distribute.fsht` |
| UnrollAndJam | `--unroll-and-jam` | R1–R5 + J1 writes affine in exactly one ivar (either orientation), J2 constant-trip partition | `pos_unrolljam.fsht` |

Pass order (dependency-analysed): LICM → interchange → tile →
unroll-and-jam → peel → partial-unroll → distribute.  Two `imin`/`imax`
integer builtins were added (sema + icmp/select lowering) for exact tile
boundary clamping.

## §6.10–§6.12 — advisor, SoA costs, parfor body cost — DONE

- **AutoParforAdvisor** (`--parfor-advisor`, analysis-only): F0905
  for provably parallel-safe loops (injective writes, same-iteration
  same-root reads, no observable effects) and separate reduction
  candidates.  Never rewrites.
- **SoA frequency weighting + AoSoA advisory** (§6.11): the auto metric
  is now trip-count × access-count weighted; `--soa=aosoa` reports the
  frequency-weighted layout verdict (SoA / AoS / AoSoA band) without
  transforming (a real AoSoA lowering needs new runtime container types —
  the audit's own "best next step" was the measured cost model).
- **Body-cost-aware parfor cutoff** (§6.12, Phase F): the compiler fills
  `frt_range_t.body_cost` (ops/memory/call census); the runtime inlines
  when `trip × body_cost ≤ FRT_WORK_CUTOFF` (default 2048, env override,
  overflow-safe division) — 100 cheap and 100 expensive iterations now
  make different dispatch decisions.  Legacy ranges keep the iteration
  cutoff.

## §7.1/§7.2/§7.4 — superoptimiser & precompute — DONE

- **Cost-vector acceptance** (`--superopt-objective=latency|size|balanced`,
  default latency): instruction count alone no longer accepts a rewrite —
  the decision uses (instructions, weighted latency, memOps, branchOps)
  with per-opcode weights (documented static approximation; target-specific
  scheduling costs are not yet queried from LLVM's TargetTransformInfo). A shorter
  sequence that introduces a divide or extra load is rejected under the
  latency objective; the +25% code-growth cap guards register pressure.
- **Bounded minimum extraction** (§7.2): acceptance is now phrased as
  minimum-cost over the verified candidate list {incumbent, Freshet candidate}
  — the C++ mirror of the Lean kernel's `selectMinCost` — and emits a
  `--proof-log` certificate line with both cost vectors.
- **Precompute profitability** (§7.4): a VERIFIED mapping is installed
  only when it is expected to pay (≥ 8 instructions in the original body;
  table ≤ 4 KiB at -O3 / 64 KiB at -O4); the rejection message says
  "verified but NOT profitable", never conflating it with "not verified".

## §5 / Phase B — Lean semantic kernel — PROVIDED (CI-gated)

`lean/PenstockProofs.lean` (Lean 4 core, dependency-light):
- BitVec identities (§5.4) — `x+0`, `0+x`, `x*1`, `1*x`, `x*0`, `x-x`;
  the unsigned-div-by-2^k identity is an explicitly OPEN obligation
  (never claimed unchecked);
- typed expression semantics + evaluator + folder and the equational
  theorem `eval_fold : eval env (fold e) = eval env e` (§6.1's proof
  obligation);
- `CertifiedCandidate` + `selectMinCost` + membership/minimum-cost
  theorems (§5.5/§7.2);
- `FusionPremises`/`UnswitchPremises` contract structures naming exactly
  what the C++ passes prove (and what `--proof-log` records).

**Honest status** (matching the audit's own §2/§5.6 caveat): this
environment has no Lean toolchain, so the theorems are NOT kernel-checked
here; `scripts/check-lean.sh` runs the file in CI and FAILS on any
`sorry`.  The `--proof-log` artefact makes every applied transform's
premises auditable and diffable in the meantime.

## §8 / §9 — profitability model + pipeline — DONE

`src/profit_model.{h,cpp}`: one shared target profile
(`--target-cache-line=`, `--target-l1=`, `--target-l2=`,
`--target-vector-width=`) and cost features (ops/mem/calls/bytes-per-iter
per loop body) feeding every Phase D decision — legality and
profitability are separate stages everywhere.  The pipeline order follows
§9: const-fold → (effects/alias) → fusion/unroll/lane → Phase D →
advisor → IRgen → LLVM -O3 → superopt/precompute → PGO.

## §10 — validation — DONE

- §10.1: all eight audit-named regression tests exist
  (`neg_lane_merge_impure`, `neg_lane_unswitch_zero_trip`,
  `neg_unroll_return`, `neg_const_overflow_fold`,
  `neg_fuse_unknown_effect`, `pos_fuse_disjoint_regions`,
  `pos_unroll_simple`, `pos_lane_merge_pure`) plus per-pass feature
  tests — 117 tests total, all passing.
- §10.2 `scripts/difftest.sh`: every positive test compiled at -O0, -O2,
  -O2 --no-loop-opts, -O3 and -O2+all-Phase-D; FULL stdout compared —
  60 programs, zero disagreement.
- §10.3 `scripts/property_test.py`: seeded random-program generator
  biased to the audit's adversarial shapes (0/1-trip loops, negative
  bounds, casts, peel guards, unroll windows, transposed nests) —
  **it found a real bug** (non-zero lower bounds in partial unroll /
  unroll-and-jam value reconstruction), which is fixed and covered; 230
  programs across two seeds now agree.
- §10.4: pass remarks (N-* notes) state premises; `--proof-log` writes
  the per-transform JSON lines; static estimates are labelled as such,
  never presented as measurements.

## Latent defects found and fixed along the way

1. `fn ... -> bool` return ABI: bool values are i1 registers but the
   signature used i8 — `ret i8 <i1>` was rejected by LLVM (pre-existing,
   reproduced on the original snapshot; fixed at the ret and call
   boundaries, mirroring the earlier bool-parameter fix).
2. Non-zero lower bounds in PartialUnroll / UnrollAndJam value
   reconstruction (`t*F+k` assumed lo=0) — found by the §10.3 property
   tests, fixed with explicit `lo + t*F + k` reconstruction.
3. `imin`/`imax` mixed-sign literal typing: `-5` defaulted to an unsigned
   type, silently flipping `imin(-5, 2)` to 2 — sign-sensitive typing now
   forces the signed interpretation when an operand is syntactically
   negated; the select/predicate direction in the lowering was corrected.
4. `tests/pos_ringbuf.fsht` had stopped parsing (pre-`[reduction(+:x)]`
   clause syntax) and was silently excluded from the suite — refreshed
   and re-covered by the differential run.

## Deliberately deferred (with rationale)

- **AoSoA code generation** — needs new runtime container types; the
  audit's requested measured cost model + advisory IS implemented.
- **Dynamic-trip partial unrolling** — synthesised bound arithmetic is
  only exact with an interval proof of `hi ≥ lo`; deferred until the
  range analysis is interval-complete over identifiers (constant trips
  are exact today).
- **General polyhedral transforms, blanket fast-math, speculative
  `noalias`/`nsw`/`nuw`, auto-prefetch from static strides** — §12's
  "would not implement yet" list is respected verbatim.

---

# Mem & vectorisation stage integration (14 Nov 2026)

This part maps the requested "optimisation stage" (expensive `mov`
minimisation incl. vectorised variants, unnecessary `free` elimination
via memory reuse, operation batching for vectorisation), the
"vectorisation helper" (separable-routine detection, batchability,
dataflow-driven optimisation) and the SMT memory/compute interleave to
the implementation.  Everything is opt-in with `--no-*` differential
hatches, runs post-sema/post-checks/post-Phase-D/pre-IRgen at `-O2+`,
emits N-notes (F0918–F0922) and `--proof-log` premise lines.

## Part A — the optimisation stage (`src/mem_stage.cpp`)

**`--mem-reuse` (F0919).**  Loop-churn hoisting: a sequential loop
(never `parfor` — concurrent iterations would share the hoisted buffer)
that `malloc`/`soa_new`s a fresh buffer per iteration and frees it at
iteration end keeps ONE allocation (alloc hoisted before the loop, one
free after).  Escape analysis: every access must be direct `b[...]`
indexing or `soa_len(b)` — a bare `b` in any call arg, `&b[..]`,
`give`, an aliasing re-binding LET or any unknown-effect call vetoes;
the pointer must never be rebound; the count expression must be
loop-invariant; and every read index must be matched by a write index
(or a write-only fill loop) — documented as a quality gate over the
"unspecified contents" contract (malloc does not zero).  Free/alloc
fuse: `free(p)` immediately followed by an identical-shape binding
becomes `let q = p;`.

**`--mov-minimize` (F0918).**  Self-assignment removal (incl. the
aggregate memcpy-to-self; INDEX chains excluded — they can trap under
`--checked`/null deref), dead mov removal, and immutable mov forwarding
with typed gates: aggregate movs (the by-address ABI copies that lower
to `llvm.memcpy`) require no writes through either binding and no
whole-binding call args; span/str pairs may reach borrowed calls;
scalar/pointer movs ride on the F0208 immutability diagnostics.  The
"vectorised mov" half of the family — mis-grouped scalar ops that
become lane-crossing shuffles after vectorisation — is handled by the
batching pass below.

## Part B — the vectorisation helper (`src/vector_plan.cpp`)

Per statement list / loop body: a def-use + memory-dependence DAG
(scalar names; (root, canon-index + field-path) access keys; distinct
address proofs via field disjointness or equal-coefficient affine
indices in the loop ivar), split into **separable routines**
(undirected components = independent strands), grouped into
**batchable** sets (isomorphic shapes, pairwise independent, matching
types — the SLP-packable sets).  `--vector-plan` (F0921) reports the
strands, batch groups and per-strand dataflow (inputs incl. memory read
roots / outputs) and never rewrites; `--batch-ops` (F0920) reorders by
Kahn's algorithm over the same DAG with (group-anchor, source-order)
priority — batch members pulled adjacent, every other statement keeps
its relative order, only effect-free statements may move (pure
builtins / `@pure` will-return callees; I/O, give, defer, unknown
memory are barriers).

## Part C — SMT memory/compute interleave

- *Compiler* (`--smt-interleave`, F0922): every parfor body gets a
  memory/compute census class (1/2/3) baked into
  `frt_range_t.mem_class` (offset 72; the `%frt.range` type grows a
  12th i32 field).  Adjacent, outermost, non-`@reproducible` parfors
  with complementary classes AND proven region independence (no shared
  write/read roots in either direction, the later region's bounds read
  nothing the earlier writes, no unknown effects) are marked as a pair;
  `genParfor` (refactored into prep/chunk-fn/combine phases) emits ONE
  `frt_parfor_pair(rangeA, ctxoutA, rangeB, ctxoutB, MAXCTX)` returning
  `(nB << 32) | nA`, with each region's chunk partition and combine
  order unchanged.
- *Runtime* (`runtime/frt_rt.c`): sysfs topology detection
  (`thread_siblings_list`, pure `frt_parse_cpu_list` parser),
  class-tagged tasks (`frt_task_t.cls`), lane-preference pop
  (`pop_locked`: bounded 16-slot scan for the worker's preferred class
  — compute on the lower sibling, memory on the higher — falling back
  to the head so the pool stays work-conserving; class 0 degenerates to
  the historical FIFO), and `frt_parfor_pair` implementing the paired
  dispatch: serial-cutoff regions run inline in source order (an
  inline-B even overlaps with in-flight A chunks on the pool), both
  dispatched regions queue before the caller helps, and the caller
  drains both.  `FRT_SMT_INTERLEAVE=1` enables topology probing + lane
  routing + pinning (best effort); default runs are untouched (probe
  skipped, all tasks class 0).  `SI <paired> <memLane> <compLane>` in
  the timing file surfaces the statistics.
- *libfsh ABI*: the `fsh_frt_range` mirror is extended with
  `body_cost` + `mem_class` and zero-initialised — fixing a latent
  out-of-bounds stack read (the mirror was 8 bytes shorter than the
  struct `frt_parfor` reads) predating this change.

## Evidence

- `tests/pos_mem_reuse.fsht` (+F0919, one `frt_malloc` before the loop /
  one `frt_free` after in the IR); `tests/neg_mem_reuse_readfirst.fsht`
  (never-written read vetoes, !F0919).
- `tests/pos_mov_min.fsht` (4 rewrites: self-assign, aggregate-memcpy
  forward, scalar forward, dead mov; the forwarding is visible as the
  dropped `llvm.memcpy`).
- `tests/pos_batch.fsht` (+F0920, 2+2 wide de-interleave) and
  `tests/pos_vector_plan.fsht` (+F0921 with strand/group/dataflow
  report).
- `tests/pos_smt_pair.fsht` (+F0922 clsA=1/clsB=2; IR shows one
  `frt_parfor_pair` call, 3 chunk fns, mem_class stores at offsets
  72); `tests/neg_smt_pair_alias.fsht` (flow dependence between regions
  vetoes, !F0922).
- `scripts/rt_smt_test.c`: pure-C runtime tests — the sysfs cpu-list
  parser, and paired dispatch matching the sequential reference for
  every inline/dispatch combination; wired into `tests/run.sh`.
- `scripts/fecheck.cpp` (`bin/fecheck`): frontend-only driver
  (parse → sema → checks → loop+mem passes → IRgen) for no-LLVM
  environments; the full positive suite compiles through it at `-O2`
  with every new pass enabled (75/76; the one exclusion needs the
  `penstock test` harness synthesiser).

## Known limitations (deliberate)

- Loop-churn hoisting is sequential loops only (`for`/`while`); a
  `parfor` body churning buffers would need per-iteration privatisation
  analysis.
- Mov forwarding is name-unique bindings only (shadowing vetoes);
  read-before-write of buffer elements rides the documented
  "unspecified contents" contract (malloc is not zeroed) rather than a
  positional coverage proof.
- SMT pairing covers adjacent outermost parfors in v1; nested-region
  pairing (legal, but subtler concurrency reasoning) and a
  runtime-side fallback that pairs *any* two concurrent regions by
  class (not just compiler-marked pairs) are future work.
- The lane preference is a static census (ops vs memory-op counts);
  PGO-driven class refinement would improve the routing decisions.

---

# Cross-lane uniform-work extraction (30 Nov 2026)

Requested expansion of the cross-lane family: the concept behind the
pass — "look at vector lanes and hoist out what can be cached" — was
previously applied only to DECISIONS (uniform branches unswitched,
recomputed predicates merged).  This increment generalises it to VALUES
and to the code *around* the loop, so vector lanes do no redundant work
at all.

## What landed (`src/lane_extract.cpp`, `--lane-extract` / `--no-lane-extract`)

A loop-invariant subexpression is recomputed by every lane of every
iteration — `W × N` evaluations of one bit-identical value.  The pass
extracts the maximal such subtree into a fresh pre-loop binding
(`__lh.*`, minted through the `bcFreshVar`/`srFreshVar` convention:
`FnSema::allSyms` registration, unique against every binding and
global, so IRgen's entry-block alloca walk allocates it) computed once,
scalar, and substitutes an identifier at every occurrence.

```
for (i in 0..n) { b[i] = a[i] * (1.0 / (n as f64)); }
  =>  let __lh.0: f64 = 1.0 / (n as f64);
      for (i in 0..n) { b[i] = a[i] * __lh.0; }
```

- **L1 referential transparency** (audit §4.1, `exprReferentiallyTrans`-
  `parent`): pure builtins under the current FP mode, `@pure`
  will-return callees; strict-FP-aware.
- **L2 invariance** (the unswitcher's condition analysis applied to
  values, plus every *nested* loop's ivar): no ivar mention, nothing
  the loop writes (scalar name or memory root) is read, unknown memory
  effects veto memory reads / reads of escaped names.
- **L3 evaluation count** (audit §4.2, value edition — the rule that
  makes the pass sound for traps): the subtree must be evaluated
  *unconditionally* every iteration (direct-child statements, `if`
  conditions, nested-loop bounds — never an arm body or the right
  operand of `&&`/`||`), and either the trip is provably ≥ 1 or the
  subtree is total (non-trapping: `exprTotalAndPure`).  A non-total
  subtree containing a short-circuit operator is never hoisted on the
  strength of the trip count — its right operand is conditionally
  evaluated (`flag && (1/d) > 0` with a constant non-empty trip would
  otherwise gain a division the source never performs).
- **L4 lane type**: scalar numbers/bools only — no aggregates (by-
  address ABI, drop machinery) and no pairs.  `?` (TRYQ) subtrees are
  never candidates (control flow).
- **Sharing**: identical canonical candidates in one loop share one
  binding; the same candidate in SIBLING loops is hoisted once before
  the first (total only, plus a span-interference check over the
  statements between the loops).
- **Cost model** (F0902 when it vetoes, never silent): ≥ 3 nodes, or
  any call, or any memory read (`a[j]`, `soa_len`); 16 bindings per
  function; 64 nodes per candidate.  Trivial shapes are left to LLVM's
  GVN/LICM at IR level — the pass targets what the source level can
  prove and the IR level sees only as attributes after lowering
  (`@pure` calls, soa descriptor reads under element writes), plus the
  pass-pipeline interactions below.
- **Pipeline position**: after fusion (final bodies), BEFORE
  `runLaneAnalysisPass` — extracted uniform conditions become bare
  identifiers the unswitcher hoists and canon-identical predicates the
  merger merges.  On `tests/pos_lane_merge_pure.fsht` the composition
  is end-to-end visible: `pure_helper(2)` is extracted once for BOTH
  occurrences, then the two `if (__lh.0)` merge — one call and one
  compare replace 16 calls and 16 compares.
- **Scope (v1)**: plain sequential `for (iv in lo..hi)` loops with
  i64-family ivars (the analysis keys on 64-bit ivars, like the
  unswitcher); `parfor` bodies are not rewritten (a hoisted binding
  would cross the worker chunk-function boundary — deferred), while
  extraction from an enclosing plain loop around a `parfor` rides the
  ordinary interference analysis and never substitutes inside the
  parfor subtree, so the capture machinery never sees a new name.
- Remarks: `F0901` `kind=extract` / `kind=extract-shared`;
  `F0902` `kind=extract-skip` for the evaluation-count veto;
  `--proof-log` premise lines per applied transform
  (L1/L2/L3-with-which-branch/L4).

## Evidence

- `tests/pos_lane_extract.fsht` — two extractions incl. a `@pure` call;
  IR shows the call and the arithmetic before the loop, loads inside.
- `tests/pos_lane_extract_shared.fsht` — one binding, `uses=2,loops=2`,
  loaded by both sibling loops.
- `tests/neg_lane_extract_zero_trip.fsht` — `1 / d` on a possibly-empty
  range: vetoed (F0902), prints `0.00`, no trap (the §4.2 value rule).
- `tests/neg_lane_extract_shortcircuit.fsht` — `flag && (1/d)*2 > 0`
  with a constant non-empty trip: the short-circuit rule vetoes, prints
  `32`, no trap.  (This test pins the bug found while writing the
  pass: the naive "unconditional site + trip ≥ 1" rule would have
  hoisted the division.)
- `tests/neg_lane_extract_write.fsht` — a 3-node candidate reading a
  loop-written operand: invariance vetoes (only L2 can reject it),
  prints `4972.50`.
- `tests/run.sh`: five new blocks in the R4 cross-lane section
  (note-greps + output-vs-`--no-loop-opts` comparisons + hard goldens
  where the arithmetic is exactly predictable).
- `scripts/difftest.sh`: new `laneextract` configuration
  (`-O2 --lane-extract`) compared against `-O0`/`-O2`/`-O3`/phaseD/
  memstage for every positive test.
- `tests/bench_extract.fsht` + a `tests/bench.sh` section: uniform
  work behind a `@pure` call over 4M elements, extraction on vs
  `--no-loop-opts` baseline (needs a runnable clang; the sandbox that
  produced this change validated at IR level through
  `scripts/fecheck.cpp` — the whole positive suite compiles at `-O2
  --lane-extract` with zero new diagnostics beyond the intended
  F0901/F0902 notes).

## Known limitations (deliberate)

- `parfor` bodies are not extraction hosts in v1 (chunk-fn capture
  reasoning deferred); extraction *around* a parfor is covered.
- Candidates under `match` arms, `while` conditions and `defer`
  bodies are not discovered (arm = conditional context; the direct-
  child site set is deliberately conservative).
- Cross-loop sharing requires provable totality (the shared binding is
  evaluated before the FIRST loop, which may run when a later sibling
  is zero-trip); non-total shared shapes fall back to per-loop
  extraction.
- The dedup key is `canon(expr) | type` — structurally different
  expressions that happen to canonicalise alike are treated as one
  candidate (conservative: they share a binding only when every
  legality premise holds for both occurrences).

---

# Post-reduction SLP re-alignment (30 Nov 2026)

Requested follow-up to the extraction pass: an extra pass that runs
*after* the cross-lane work to see whether the reduced work can be
re-aligned and re-vectorised — for the case where "there is still a lot
of scalar work that can be parallelised at the instruction level".

## What landed (`src/revectorise.cpp`, `--revectorise` / `--no-revectorise`)

The whole loop family *reduces* work: unswitching, predicate merging,
uniform-value extraction, then Phase D reshapes. What remains besides
the per-lane arithmetic is the **scalar residue** — statements the loop
vectoriser can never vectorise because they are not loop streams: cheap
uniform lets below the extractor's 3-node cost bar, per-iteration
scalar chains, straight-line scalar work around the loops. A scalar
statement is exactly one lane wide; its only route to a vector unit is
**SLP** (instruction-level packing), and the backend's SLP vectoriser
only packs isomorphic, independent, *adjacent* operations — it never
searches past a barrier. Two packable `let`s with a `print` (or an
`if`, or an unprovable dependence) between them therefore stay two
serialised scalar chains forever.

```
let x0: f64 = k * 2.0 + 1.0;
print("sep");                      =>  let x0: f64 = ...;
let x1: f64 = m * 2.0 + 1.0;           let x1: f64 = ...;
                                       print("sep");
```

`--batch-ops` reorders *within* a maximal run of movable statements,
but its window breaks at the first non-movable statement, so it cannot
bridge a barrier. This pass can: it builds ONE dependence DAG over the
whole statement list in which every non-movable statement is PINNED
(never moves; relative order kept — the spine), and re-orders the
movable statements (Kahn's algorithm, pack groups anchored to their
first member) so isomorphic independent groups coalesce across the
barriers. It runs after Phase D (final reduced shapes; unrolling has
already multiplied the isomorphic statements) and before the mem stage,
so `--batch-ops` afterwards finds the groups already aligned and
no-ops instead of duplicating the reorder.

Legality ladder (reorder-only — nothing is added, removed or
duplicated; premises per transform in `--proof-log`):

- **P1 pinned spine**: compound statements (if/while/for/parfor/match/
  block/defer/return) and effectful simple statements (print,
  non-pure calls, wild pointers, `give`, `?` early-return) never move
  and keep their relative order — control flow, observable effects and
  their interleaving are untouched by construction.
- **P2 movable**: only let/assign/expression statements whose value
  expressions are referentially transparent move at all, and only
  across statements with no name/root read-write conflict (index and
  field distinctness is NOT assumed — shared root + write = edge);
  unknown memory effects veto. Reads are collected by a complete
  conservative walker (idents + chain roots), because
  `collectBody`'s readAcc skips TRYQ/SLICE/ARRLIT children — that gap
  is exactly what would make a reorder unsound, so the pass collects
  its own read sets.
- **P3 crossing**: a statement may pass a pinned barrier only if it
  is an immutable, total (`exprTotalAndPure`: no division/shift by an
  unproven amount, no dereference — hence no bounds-check panic),
  referentially-transparent `let` whose reads are disjoint from the
  barrier's writes. A barrier with control flow may change how often
  the statement executes — a total pure let binding an immutable name
  is unobservable in either direction (same inputs, same value, uses
  stay in place); anything that can trap or write memory stays on its
  source side, which also preserves trap ordering (bounds-check
  panics are observable in this language — the same §4.2 discipline
  the extractor's L3 applies). `parfor` and `give` barriers are never
  crossed; `parfor` bodies are not entered (v1, same as the
  extractor).
- **P4 isomorphism**: pack members match by shape signature (operand
  names and field names abstracted, types kept — SLP packs
  same-element-type operations), are pairwise independent, and each
  carries ≥ 2 operator nodes (trivial shapes are left to LLVM's own
  SLP cost model); group size capped by `--target-vector-width`.

The rewrite is emitted only when it strictly increases the number of
same-group members sitting adjacent; blocked groups are reported via
`F0932` (never silent). Budgets: 8 lists per function, 64 statements
per list (quadratic dependence build), 2 notes + 2 vetoes per
function. Remarks: `F0931` `kind=realign` / `F0932`
`kind=realign-skip`; `--proof-log` premise lines per applied
transform.

## Evidence

- `tests/pos_revec.fsht` — three isomorphic chains across two prints:
  F0931 `ops=3,widths=3,crossed=3`; output identical to baseline.
- `tests/pos_revec_loop.fsht` — the loop-body residue: two isomorphic
  per-iteration chains across a per-lane branch; the accumulator's
  update order (hence the strict-FP result) is unchanged — verified in
  the emitted IR, where the sequence of `%s.addr` loads/stores is
  identical.
- `tests/neg_revec_barrier.fsht` — a barrier writes what a member
  reads: F0932, no reorder.
- `tests/neg_revec_trap.fsht` — a member with a bounds-checked memory
  read cannot cross the print (P3 totality): F0932, no reorder.
- `tests/run.sh`: four new blocks in the R4 cross-lane section
  (note-greps + output-vs-`--no-loop-opts` comparisons).
- `scripts/difftest.sh`: new `revec` configuration
  (`-O2 --revectorise`) compared against every other configuration.
- `scripts/revec-verify.sh` — sandbox verification used while
  developing (no LLVM toolchain available there): every positive test
  compiles at `-O2 --revectorise`, and the emitted IR is either
  byte-identical to the `-O2` baseline (pass did not fire) or a PURE
  REORDER (identical instruction multiset after normalising SSA
  temporary numbering). Result: 124 ok, 0 failed — 118 baseline tests
  byte-identical (no regressions), the new tests reorders.
- `tests/bench_revec.fsht` + a `tests/bench.sh` section: three
  isomorphic scalar chains across two per-lane branches over 4M
  iterations, re-aligned into one 3-wide pack with the branches after
  it (one branch block instead of three interleaved ones), on vs
  `--no-loop-opts` baseline (needs a runnable clang).

## Known limitations (deliberate)

- `parfor` bodies are not re-alignment hosts in v1 (chunk-fn capture
  reasoning, same as the extractor); re-alignment *around* a parfor is
  covered by treating it as a never-crossed barrier.
- Dependence testing is name/root-level only — `a[i]` vs `a[j]` on the
  same root conflict even when provably distinct (conservative; the
  affine proof exists in vector_plan and can be wired in later).
- A movable statement that is not a total immutable `let` (assigns,
  memory reads) may reorder among other movables but never crosses a
  barrier — deliberate conservatism (the same trade `--batch-ops`
  accepts for trap ordering among movables, plus a hard gate for
  barrier crossing).
- Only statements inside one list participate; packable statements in
  sibling branches of the same `if` are in different control contexts
  and never merge.
