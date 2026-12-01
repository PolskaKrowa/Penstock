// Freshet — R4 source-level loop optimisation pass 4: post-reduction
// SLP re-alignment — the re-vectorisation feed.
//
// The cross-lane family REDUCES the work (uniform branches unswitched,
// predicates merged, invariant values extracted) and the Phase D
// transforms reshape what is left.  What remains is the RESIDUE: the
// per-lane arithmetic the loop vectoriser handles, plus SCALAR
// statements the loop vectoriser can never touch — cheap uniform lets
// the extractor left below its 3-node cost bar, per-iteration scalar
// chains, and the straight-line scalar work that surrounds the loops.
// A scalar statement is exactly one lane wide: the only way it can use
// a vector unit is SLP — the backend's superword-level (instruction-
// level) vectoriser packing ISOMORPHOUS, INDEPENDENT, ADJACENT scalar
// operations into one vector instruction.  Adjacency is the whole
// game: SLP never searches past a barrier (a statement with effects,
// control flow or an unprovable dependence), so isomorphic statements
// separated by one stay scalar forever — "a lot of scalar work that
// can be parallelised at the instruction level, but isn't".
//
//   let x0: f64 = k * 2.0 + 1.0;    \   isomorphic, independent,
//   print_str("sep");                >   separated by a barrier the
//   let x1: f64 = m * 2.0 + 1.0;    /   vectoriser cannot move
//     =>  let x0: f64 = ...;  let x1: f64 = ...;  print_str("sep");
//   x1 is re-ALIGNED past the barrier: x0 and x1 now sit adjacent and
//   the backend's SLP vectoriser re-vectorises them into one 2-wide
//   vector mul+add instead of two serialised scalar chains.
//
// --batch-ops (vector_plan.cpp) already reorders WITHIN a maximal run
// of movable statements, but its window BREAKS at the first
// non-movable statement — two packable lets with a print between them
// live in different windows and never meet.  This pass bridges that
// gap on the FINAL shapes: it runs after the whole loop family and
// Phase D (so extraction/unswitching/unrolling have already done
// their work) and BEFORE the mem stage (batch-ops then finds the
// aligned groups already adjacent and no-ops).  It builds ONE
// dependence DAG over the WHOLE statement list in which every
// non-movable statement is a PINNED node that never moves, and
// re-orders the movable ones (Kahn, groups anchored to their first
// member) so isomorphic groups coalesce.
//
// Legality ladder (every premise recorded per transform in
// --proof-log; the rewrite is reorder-ONLY — no statement is added,
// removed or duplicated, no new bindings, so IRgen's name-keyed
// allocas stay valid):
//   P1  PINNED SPINE.  Compound statements (IF/WHILE/FOR/PARFOR/MATCH/
//       BLOCK/DEFER/RETURN/BREAK/...) and effectful simple statements
//       (print, non-pure calls, wild pointers, give, `?` early-return)
//       NEVER move and keep their relative order (the spine) — control
//       flow, observable effects, and their interleaving are untouched
//       by construction.
//   P2  MOVABLE.  Only LET/ASSIGN/EXPR whose value expressions are
//       referentially transparent (pure builtins under the current FP
//       mode, @pure will-return callees; no I/O, allocation, give)
//       move at all — and only across statements they provably have no
//       dependence with: name-level read/write conflicts over the
//       conservative root sets (scalar names, memory roots, globals;
//       index/field distinctness is NOT assumed), unknown memory
//       effects veto.
//   P3  CROSSING.  A statement that passes a pinned barrier is an
//       IMMUTABLE, TOTAL (non-trapping: no division/shift by an
//       unproven amount, no dereference — hence no bounds-check
//       panic), referentially-transparent LET whose reads are disjoint
//       from the barrier's writes.  A barrier with control flow
//       (return/break/`?`) may change HOW OFTEN the statement executes
//       — a total pure let binding an immutable name is unobservable
//       in either direction (same inputs ⇒ same value; the binding is
//       only read where the source read it); anything that can trap
//       or write memory stays on its source side of the barrier.
//       PARFOR and give barriers are never crossed (v1: worker-chunk
//       capture and ownership transfer are out of scope).
//   P4  ISOMORPHISM.  Pack members match by shape signature (operator
//       tree with operand names and field names abstracted, types
//       kept — SLP packs only same-element-type operations), are
//       pairwise independent, and each carries >= 2 operator nodes
//       (trivial `a + b` shapes are left to LLVM's own SLP cost
//       model).  Group size is capped by --target-vector-width.
//
// Cost model (F0932 when it vetoes, never silent): the rewrite is
// applied only when it strictly INCREASES how many same-group members
// sit adjacent; a group blocked by an uncrossable barrier is
// reported, never forced.  Budgets: 8 lists rewritten per function,
// 64 statements per list (the dependence build is quadratic), 2 notes
// and 2 veto notes per function.
//
// Scope (v1): sequential statement lists — function bodies, if/match
// arms, while/for bodies; parfor bodies are not entered (their
// statements live inside worker chunk functions — same v1 exclusion
// as the extractor).  A pure AST reorder of sema'd nodes, post-sema
// pre-irgen, opt-in via --revectorise, skipped on --profile builds.
#include "opt_util.h"
#include <algorithm>

namespace freshet {

using namespace optutil;

namespace {

// ------------------------------------------------------------ signatures
// shape of an expression with operand NAMES and FIELD names abstracted
// (types kept — packing needs matching element types).  Field names
// are abstracted so `b[i].x = a[i].x * s; b[i].y = a[i].y * s`-style
// SoA pairs group (their addresses stay distinct for the dependence
// test via the conservative root rule below).
static void sigExpr(Expr* e, std::string* out) {
  if (!e) { *out += "_"; return; }
  switch (e->k) {
    case Expr::IDENT:
      *out += "v<" + (e->ty ? typeToString(e->ty) : "?") + ">";
      return;
    case Expr::INT: case Expr::FLT: case Expr::BOOL:
      *out += "c";
      return;
    case Expr::STR: *out += "s"; return;
    case Expr::BIN:
      *out += "(" + e->op + " ";
      sigExpr(e->lhs, out);
      *out += " ";
      sigExpr(e->rhs, out);
      *out += ")";
      return;
    case Expr::UN:
      *out += "(" + e->op + " ";
      sigExpr(e->rhs, out);
      *out += ")";
      return;
    case Expr::CALL:
      *out += (e->callee ? ("@" + e->callee->name) : ("@" + e->name)) + "(";
      for (size_t i = 0; i < e->args.size(); ++i) {
        if (i) *out += ",";
        sigExpr(e->args[i], out);
      }
      *out += ")";
      return;
    case Expr::INDEX:
      *out += "[";
      sigExpr(e->base, out);
      *out += ";";
      sigExpr(e->rhs, out);
      *out += "]";
      return;
    case Expr::FIELD:
      *out += ".f(";
      sigExpr(e->base, out);
      *out += ")";
      return;
    case Expr::CAST:
      *out += "cast<" + e->castTyName + ">(";
      sigExpr(e->base, out);
      *out += ")";
      return;
    default:
      *out += "?";
      return;
  }
}

static std::string stmtSig(Stmt* s) {
  std::string sig;
  switch (s->k) {
    case Stmt::ASSIGN:
      sig = "A";
      sigExpr(s->lhs, &sig);
      sig += "=";
      sigExpr(s->rhs, &sig);
      return sig;
    case Stmt::LET:
      sig = "L<" + (s->annTy ? typeToString(s->annTy)
                              : (s->init && s->init->ty
                                     ? typeToString(s->init->ty)
                                     : "?")) + ">";
      sigExpr(s->init, &sig);
      return sig;
    case Stmt::EXPR:
      sig = "E";
      sigExpr(s->expr, &sig);
      return sig;
    default: return "";
  }
}

// ---------------------------------------------------------------- facts
// per-statement conservative footprint.  `reads`/`writes` are NAME
// sets that deliberately MIX scalar names and memory roots: the
// dependence test is the plain set intersection, which is sound for
// both (a shared root with a write on either side is a conflict, even
// when the elements differ — v1 does not prove index distinctness).
struct Facts {
  bool simple = false;      // LET / ASSIGN / EXPR
  bool movable = false;     // simple + effect-free + control-free
  std::string sig;
  std::set<std::string> reads, writes;
  bool unknownWrite = false;
  std::set<std::string> escaped;
  bool hasCtrl = false;     // return / break / continue / `?` in subtree
  bool hasGive = false;
  bool hasParfor = false;   // parfor in subtree
  bool isParfor = false;    // this statement IS a parfor
  SrcLoc loc;
};

// complete read over-approximation of an expression subtree: every
// identifier name plus the root of every INDEX/FIELD/SLICE chain.
// collectBody's readAcc skips TRYQ/SLICE/ARRLIT children, so the
// reordering pass collects reads itself — over-approximate but never
// under-approximate.
static void collectReadsFull(Expr* e, std::set<std::string>* out) {
  if (!e) return;
  switch (e->k) {
    case Expr::IDENT:
      if (e->ty && (e->ty->isPtr() || e->ty->k == Type::SOA)) {
        // pointer/soa name used bare: it denotes memory, record the
        // root name itself (conservative: the whole binding)
        out->insert(e->name);
      } else {
        out->insert(e->name);
      }
      return;
    case Expr::INDEX: case Expr::FIELD: {
      Expr* r = e;
      while (r && (r->k == Expr::INDEX || r->k == Expr::FIELD)) r = r->base;
      if (r && r->k == Expr::IDENT) out->insert(r->name);
      else collectReadsFull(r, out);
      for (Expr* n = e; n; n = n->base) {
        if (n->k == Expr::INDEX) collectReadsFull(n->rhs, out);
        if (n->k == Expr::SLICE) {
          collectReadsFull(n->lhs, out);
          collectReadsFull(n->rhs, out);
        }
      }
      return;
    }
    default: break;
  }
  for (auto* a : e->args) collectReadsFull(a, out);
  collectReadsFull(e->lhs, out);
  collectReadsFull(e->rhs, out);
  collectReadsFull(e->base, out);
}

// every expression node of a statement subtree (value expressions,
// conditions, bounds, defer bodies — everything)
static void eachExprOf(Stmt* s, const std::function<void(Expr*)>& f) {
  if (!s) return;
  switch (s->k) {
    case Stmt::LET: f(s->init); break;
    case Stmt::ASSIGN: f(s->lhs); f(s->rhs); break;
    case Stmt::EXPR: f(s->expr); break;
    case Stmt::RETURN: f(s->retVal); break;
    case Stmt::DEFER: f(s->deferExpr); break;
    case Stmt::IF: f(s->cond); eachExprOf(s->thenB, f); eachExprOf(s->elseB, f); break;
    case Stmt::WHILE: f(s->cond); eachExprOf(s->body, f); break;
    case Stmt::FOR:
      f(s->forInit); f(s->forCond); f(s->forStep);
      f(s->rangeLo); f(s->rangeHi); eachExprOf(s->body, f);
      break;
    case Stmt::PARFOR:
      f(s->plo); f(s->phi); f(s->pstep); eachExprOf(s->body, f);
      break;
    case Stmt::MATCH:
      f(s->matchOn);
      for (auto& arm : s->matchArms) eachExprOf(arm.body, f);
      break;
    case Stmt::BLOCK:
      for (auto* c : s->stmts) eachExprOf(c, f);
      break;
    default: break;
  }
}

// does the subtree contain an early-return `?` (TRYQ)?  Its reads are
// handled by collectReadsFull; its CONTROL FLOW makes the statement
// unmovable (P1) and marks the facts for the crossing gate.
static bool containsTryq(Expr* e) {
  if (!e) return false;
  if (e->k == Expr::TRYQ) return true;
  for (auto* a : e->args) if (containsTryq(a)) return true;
  return containsTryq(e->lhs) || containsTryq(e->rhs) ||
         containsTryq(e->base);
}

// operator-node count of the statement's value expression — the
// "carries real scalar work" bar for pack formation (P4)
static int valueWork(Stmt* s) {
  int n = 0;
  Expr* e = s->k == Stmt::LET ? s->init
           : s->k == Stmt::ASSIGN ? s->rhs
                                  : s->expr;
  std::function<void(Expr*)> w = [&](Expr* x) {
    if (!x) return;
    switch (x->k) {
      case Expr::BIN: case Expr::UN: case Expr::CAST: case Expr::INDEX:
        ++n;
        break;
      default: break;
    }
    for (auto* a : x->args) w(a);
    w(x->lhs); w(x->rhs); w(x->base);
  };
  w(e);
  return n;
}

static void factsOf(Stmt* s, FnDecl* fn, const std::string& iv, Facts* f) {
  f->loc = s->loc;
  f->isParfor = s->k == Stmt::PARFOR;

  // write side + effect flags via the shared collector (statement
  // level: every nested statement's writes are recorded)
  BodyInfo bi;
  collectBody(s, iv, fn, &bi);
  for (auto& kv : bi.writes) f->writes.insert(kv.first);
  f->unknownWrite = bi.unknownWrite;
  f->escaped = bi.escapedNames;
  f->hasGive = bi.hasGive;
  f->hasParfor = bi.hasParfor;
  f->hasCtrl = bi.hasReturn || bi.hasBreak;

  // read side: complete conservative collection (see collectReadsFull)
  eachExprOf(s, [&](Expr* e) { collectReadsFull(e, &f->reads); });

  // movability + signature (simple statements only; everything else
  // is pinned by construction)
  f->simple = s->k == Stmt::LET || s->k == Stmt::ASSIGN || s->k == Stmt::EXPR;
  if (!f->simple) return;
  f->sig = stmtSig(s);
  if (f->sig.empty()) return;
  if (f->hasGive || f->unknownWrite || f->hasParfor || f->hasCtrl) return;

  bool pure = true;
  bool tryq = false;
  auto check = [&](Expr* e) {
    if (!e) return;
    if (!exprReferentiallyTransparent(e)) pure = false;
    if (containsTryq(e)) { tryq = true; pure = false; }
  };
  if (s->k == Stmt::LET) check(s->init);
  else if (s->k == Stmt::ASSIGN) check(s->rhs);
  else check(s->expr);
  (void)tryq;
  f->movable = pure;
}

// P3: may immutable-total-pure LET `a` cross pinned statement `b`?
static bool crossingOk(const Facts& a, const Stmt* sa, const Facts& b) {
  if (!a.movable) return false;
  if (sa->k != Stmt::LET || sa->mut) return false;   // not a fresh
                                                     // immutable binding
  if (b.isParfor || b.hasParfor || b.hasGive) return false;   // v1 scope
  if (!exprReferentiallyTransparent(sa->init)) return false;
  if (!exprTotalAndPure(sa->init)) return false;     // no traps (P3)
  // RAW: a reads nothing b writes
  for (auto& r : a.reads)
    if (b.writes.count(r)) return false;
  // WAW/WAR: a writes only its own fresh binding — but a barrier that
  // mentions the same name still vetoes (conservative shadow rule)
  for (auto& w : a.writes) {
    if (b.reads.count(w)) return false;
    if (b.writes.count(w)) return false;
  }
  // unknown memory writes in the barrier: only escaped scalars could
  // be hit; a's reads must avoid them
  if (b.unknownWrite)
    for (auto& r : a.reads)
      if (b.escaped.count(r)) return false;
  return true;
}

// conservative dependence between two MOVABLE statements (P2)
static bool movableConflict(const Facts& a, const Facts& b) {
  for (auto& w : a.writes)
    if (b.reads.count(w) || b.writes.count(w)) return true;
  for (auto& w : b.writes)
    if (a.reads.count(w)) return true;
  return false;
}

// ---------------------------------------------------------------- list
struct Veto { std::string reason; SrcLoc loc; };

int processList(std::vector<Stmt*>& list, FnDecl* fn, const std::string& iv,
                int* budget, int* notes, int* vetoes) {
  const size_t n = list.size();
  if (n < 3 || n > 64) return 0;

  std::vector<Facts> F(n);
  for (size_t i = 0; i < n; ++i)
    factsOf(list[i], fn, iv, &F[i]);

  const int widthCap = g_opts.targetVectorWidth > 0 ? g_opts.targetVectorWidth
                                                    : 8;

  // ---- pack groups: same signature, movable, pairwise independent,
  // each member carrying >= 2 operator nodes (P4)
  std::vector<int> group(n, -1);
  std::vector<std::vector<size_t>> groups;
  for (size_t i = 0; i < n; ++i) {
    if (!F[i].movable || F[i].sig.empty()) continue;
    if (valueWork(list[i]) < 2) continue;
    bool placed = false;
    for (auto& g : groups) {
      if ((int)g.size() >= widthCap) continue;
      if (F[g[0]].sig != F[i].sig) continue;
      bool ok = true;
      for (size_t m : g)
        if (movableConflict(F[i], F[m]) ||
            movableConflict(F[m], F[i])) { ok = false; break; }
      if (!ok) continue;
      g.push_back(i);
      placed = true;
      break;
    }
    if (!placed) groups.push_back({i});
  }
  // keep only real groups
  {
    std::vector<std::vector<size_t>> real;
    for (auto& g : groups)
      if (g.size() >= 2) real.push_back(g);
    groups = real;
  }
  if (groups.empty()) return 0;
  for (size_t gi = 0; gi < groups.size(); ++gi)
    for (size_t m : groups[gi]) group[m] = (int)gi;

  // ---- dependence DAG over the WHOLE list
  //  * pinned-pinned: spine chain (never reorder among themselves)
  //  * movable-movable: conflict edge in source order (P2)
  //  * movable-pinned: edge in source order UNLESS the movable is a
  //    total pure immutable LET that provably has no dependence with
  //    the barrier (P3) — then it may cross
  std::vector<std::vector<size_t>> succ(n);
  std::vector<int> indeg(n, 0);
  auto edge = [&](size_t a, size_t b) {
    succ[a].push_back(b);
    ++indeg[b];
  };
  auto isPinned = [&](size_t i) { return !F[i].movable; };

  // spine: consecutive pinned statements chain
  {
    int lastPinned = -1;
    for (size_t i = 0; i < n; ++i)
      if (isPinned(i)) {
        if (lastPinned >= 0) edge((size_t)lastPinned, i);
        lastPinned = (int)i;
      }
  }
  for (size_t i = 0; i < n; ++i) {
    for (size_t j = i + 1; j < n; ++j) {
      if (isPinned(i) && isPinned(j)) continue;   // spine covers these
      if (isPinned(i) || isPinned(j)) {
        const size_t m = isPinned(i) ? j : i;     // the movable one
        const size_t p = isPinned(i) ? i : j;     // the barrier
        const Stmt* sm = list[m];
        if (!crossingOk(F[m], sm, F[p])) edge(i, j);   // source order
        continue;
      }
      if (movableConflict(F[i], F[j]) || movableConflict(F[j], F[i]))
        edge(i, j);
    }
  }

  // ---- Kahn with (group anchor, original index) priority
  std::vector<int> anchor(n);
  for (size_t i = 0; i < n; ++i)
    anchor[i] = group[i] >= 0 ? (int)groups[(size_t)group[i]][0] : (int)i;

  std::set<size_t> ready;
  for (size_t i = 0; i < n; ++i)
    if (indeg[i] == 0) ready.insert(i);
  std::vector<size_t> order;
  order.reserve(n);
  while (!ready.empty()) {
    size_t best = *ready.begin();
    for (size_t r : ready)
      if (anchor[r] < anchor[best] ||
          (anchor[r] == anchor[best] && r < best))
        best = r;
    ready.erase(best);
    order.push_back(best);
    for (size_t v : succ[best])
      if (--indeg[v] == 0) ready.insert(v);
  }
  if (order.size() != n) return 0;   // cycle (cannot happen) — bail

  // identity?
  bool changed = false;
  for (size_t i = 0; i < n; ++i)
    if (order[i] != i) { changed = true; break; }

  // adjacency gain: same-group members sitting next to each other
  auto adjacency = [&](const std::vector<size_t>& ord) {
    int adj = 0;
    for (size_t k = 0; k + 1 < ord.size(); ++k)
      if (group[ord[k]] >= 0 && group[ord[k]] == group[ord[k + 1]]) ++adj;
    return adj;
  };
  std::vector<size_t> src(n);
  for (size_t i = 0; i < n; ++i) src[i] = i;
  const int adjSrc = adjacency(src);
  const int adjNew = adjacency(order);

  if (!changed || adjNew <= adjSrc) {
    // blocked groups: report the bridge that could not be made (F0932)
    for (auto& g : groups) {
      if (*vetoes >= 2) break;
      bool bridged = false;
      for (size_t m : g) {
        for (size_t k = g[0] + 1; k < m; ++k) {
          // a blocker is a pinned barrier, or a movable statement one
          // of the members has a dependence with
          if (isPinned(k) || movableConflict(F[m], F[k]) ||
              movableConflict(F[k], F[m]))
            { bridged = true; break; }
        }
        if (bridged) break;
      }
      if (!bridged) continue;
      ++*vetoes;
      diag(Diag::Note, Code::RevecSkip,
           "re-vectorise: " + std::to_string(g.size()) +
               " isomorphic scalar operations (line " +
               std::to_string(list[g[0]]->loc.line) + ", fn " + fn->name +
               ") NOT re-aligned past the statements between them — "
               "either a barrier reads or writes what they touch, or "
               "they are not provably total (a memory read, division, "
               "or call can trap, and reordering could observe the "
               "trap or stale values where the source does not)",
           list[g[0]]->loc,
           "kind=realign-skip,fn=" + fn->name + ",ops=" +
               std::to_string(g.size()));
    }
    return 0;
  }

  // ---- splice (reorder-only rewrite)
  if (*budget <= 0) return 0;
  --*budget;
  std::vector<Stmt*> perm(n);
  for (size_t i = 0; i < n; ++i) perm[i] = list[order[i]];
  for (size_t i = 0; i < n; ++i) list[i] = perm[i];

  // count packed statements + barriers crossed
  int packed = 0, crossed = 0;
  std::string widths;
  for (size_t gi = 0; gi < groups.size(); ++gi) {
    if (gi) widths += "+";
    widths += std::to_string(groups[gi].size());
    packed += (int)groups[gi].size();
  }
  std::vector<size_t> finalPos(n);
  for (size_t i = 0; i < n; ++i) finalPos[order[i]] = i;
  for (size_t i = 0; i < n; ++i) {
    if (group[i] < 0) continue;
    for (size_t p = 0; p < n; ++p) {
      if (!isPinned(p)) continue;
      if ((i < p) != (finalPos[i] < finalPos[p])) ++crossed;
    }
  }

  if (*notes < 2) {
    ++*notes;
    diag(Diag::Note, Code::Revec,
         "re-vectorise: re-aligned " + std::to_string(packed) +
             " isomorphic scalar operations (" + widths +
             " wide, line " + std::to_string(list[order[0]]->loc.line) +
             ", fn " + fn->name + ") past " + std::to_string(crossed) +
             " statement(s) the vectoriser cannot move — they now sit "
             "adjacent as one pack, so the backend's SLP vectoriser "
             "can re-vectorise them into vector instructions instead "
             "of " + std::to_string(packed) +
             " separated scalar chains (the cross-lane passes reduced "
             "this region's loop work; this is the scalar residue)",
         list[order[0]]->loc,
         "kind=realign,fn=" + fn->name + ",ops=" +
             std::to_string(packed) + ",widths=" + widths +
             ",crossed=" + std::to_string(crossed));
  }
  proofLogLine("re-vectorise",
               "P1:pinned-spine-never-reorders;P2:movables-effect-free+"
               "name/root-conflicts-respected;P3:crossing-members-"
               "immutable-total-pure-lets-disjoint-from-barrier;"
               "P4:isomorphic-independent-same-type-groups;Kahn-"
               "topological-reorder-only-no-new-bindings",
               fn, list[order[0]]->loc);
  return 1;
}

// walk every sequential statement list; parfor bodies are not entered
// (v1 scope — see the file header)
void walkLists(std::vector<Stmt*>& list, FnDecl* fn, const std::string& iv,
               int* budget, int* notes, int* vetoes, int* total) {
  *total += processList(list, fn, iv, budget, notes, vetoes);
  for (Stmt* s : list) {
    switch (s->k) {
      case Stmt::BLOCK:
        walkLists(s->stmts, fn, iv, budget, notes, vetoes, total);
        break;
      case Stmt::IF:
        if (s->thenB && s->thenB->k == Stmt::BLOCK)
          walkLists(s->thenB->stmts, fn, iv, budget, notes, vetoes, total);
        if (s->elseB && s->elseB->k == Stmt::BLOCK)
          walkLists(s->elseB->stmts, fn, iv, budget, notes, vetoes, total);
        break;
      case Stmt::MATCH:
        for (auto& arm : s->matchArms)
          if (arm.body && arm.body->k == Stmt::BLOCK)
            walkLists(arm.body->stmts, fn, iv, budget, notes, vetoes, total);
        break;
      case Stmt::WHILE:
        if (s->body && s->body->k == Stmt::BLOCK)
          walkLists(s->body->stmts, fn, "", budget, notes, vetoes, total);
        break;
      case Stmt::FOR:
        if (s->body && s->body->k == Stmt::BLOCK)
          walkLists(s->body->stmts, fn, s->forRange ? s->ivar : "",
                    budget, notes, vetoes, total);
        break;
      default: break;   // PARFOR: v1 scope, no rewriting inside
    }
  }
}

}  // namespace

int runRevectorisePass(Program* p) {
  if (!g_opts.revectoriseOn) return 0;
  computeFootprints(p);
  int total = 0;
  for (auto* fn : p->fns) {
    if (!fn->body || fn->isGeneric) continue;
    int budget = 8;    // code-churn bound per function (lists)
    int notes = 0;     // bounded F0931 notes per function
    int vetoes = 0;    // bounded F0932 veto notes per function
    walkLists(fn->body->stmts, fn, "", &budget, &notes, &vetoes, &total);
  }
  return total;
}

}  // namespace freshet
