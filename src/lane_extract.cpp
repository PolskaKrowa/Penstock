// Freshet — R4 source-level loop optimisation pass 3: cross-lane
// uniform-work extraction for the vectoriser.
//
// The cross-lane family so far looked at vector lanes and hoisted out
// what could be cached — but only for DECISIONS: uniform branches are
// unswitched (one scalar evaluation decides for every lane) and
// recomputed predicates are merged.  The same lane-redundancy argument
// applies to VALUES: a loop-invariant subexpression is recomputed by
// EVERY LANE OF EVERY ITERATION — W x N evaluations of one value that is
// bit-identical in all of them.  LLVM's GVN/LICM catch much of this at
// the IR level, but the source-level pass proves invariance for shapes
// the IR level cannot: @pure calls whose footprints the effect lattice
// summarises, soa descriptor reads under element writes, and expressions
// that feed the source-level passes themselves — extraction happens
// BEFORE lane_analysis, so hoisted uniform values expose further
// unswitchable branches and canon-identical (mergeable) predicates.
//
//   for (i in 0..n) { b[i] = a[i] * (1.0 / (n as f64)); }
//     =>  let __lh.0: f64 = 1.0 / (n as f64);
//         for (i in 0..n) { b[i] = a[i] * __lh.0; }
//
// Legality ladder (the audit's unswitch rules, value edition — every
// premise is recorded per transform in --proof-log):
//   L1  REFERENTIAL TRANSPARENCY (§4.1): the candidate subtree evaluates
//       to the same value at every evaluation point — pure builtins
//       under the current FP mode, @pure will-return callees, no I/O,
//       allocation or unknown call.
//   L2  INVARIANCE: the subtree mentions no induction variable (this
//       loop's, or any nested loop's), reads no scalar name and no
//       memory root the loop body writes, and when the body has unknown
//       memory effects reads no memory and no escaped name.
//   L3  EVALUATION COUNT (§4.2, zero-trip): the subtree's evaluation is
//       UNCONDITIONAL in every iteration — a direct-child statement, an
//       `if` CONDITION (always evaluated), a nested loop's bounds, never
//       an arm body or the right operand of `&&`/`||` (short circuit) —
//       and either the loop trip is provably >= 1 or the subtree is
//       TOTAL (non-trapping: no division/shift by an unproven amount, no
//       dereference, no may-not-return call).  A zero-trip loop must not
//       gain an evaluation the source program never performed.
//   L4  LANE TYPE: the result is a scalar number/bool — the vector-lane
//       currency.  Aggregates (by-address ABI, drop machinery) and
//       pairs stay where they are.
//
// Sharing: identical canonical candidates inside ONE loop share a single
// hoisted binding; the same candidate in SIBLING loops (same statement
// list) is hoisted ONCE before the first loop when provably total —
// nothing between the loops may write what it reads — so two passes over
// the same invariant tolerance/table compute it exactly once.
//
// Cost model (reported when it vetoes, F0902): the subtree carries >= 3
// expression nodes, or any call, or any memory read (INDEX/soa_len) —
// trivial `x + y` shapes are left to LLVM's own LICM once the loop
// reaches IR.  Budgets: 16 bindings per function, 64 nodes per candidate.
//
// Scope (v1): plain sequential `for (iv in lo..hi)` loops with an
// i64-family induction variable (the analysis keys on 64-bit ivars);
// parfor BODIES are not rewritten — hoisting out of a worker chunk
// function would need the capture machinery to see the new binding, and
// extraction from a plain loop that merely CONTAINS a parfor is safe
// (substitution never enters the parfor subtree).  A pure AST restructure
// plus new immutable bindings, run post-sema pre-irgen, skipped on
// --profile builds (same gate as the whole family).
#include "opt_util.h"
#include <algorithm>

namespace freshet {

using namespace optutil;

namespace {

// ------------------------------------------------------------ helpers
bool isInt64KindE(Type* t) { return t && t->isInt() && t->bits() == 64; }

// L4: the vector-lane currency — scalar numbers and bools
bool scalarLaneTy(Type* t) { return t && (t->isNum() || t->k == Type::BOOL); }

// fresh binding minting (bcFreshVar/srFreshVar conventions: "__" prefix,
// ".<counter>" suffix, allSyms registration so IRgen's entry-block alloca
// walk sees the slot, name unique against every binding + global)
Sym* leFreshVar(FnDecl* fn, Type* ty, std::string* nameOut) {
  static int counter = 0;
  FnSema* fs = semaForFn(fn);
  std::set<std::string> taken;
  if (fs)
    for (auto& s : fs->allSyms) taken.insert(s.name);
  std::string nm;
  do {
    nm = "__lh." + std::to_string(counter++);
  } while (taken.count(nm) || lookupGlobal(nm));
  *nameOut = nm;
  Sym* heapSym = new Sym();
  heapSym->k = Sym::VAR;
  heapSym->name = nm;
  heapSym->ty = ty;
  if (fs) {
    Sym vs;
    vs.k = Sym::VAR;
    vs.name = nm;
    vs.ty = ty;
    fs->allSyms.push_back(vs);
  }
  return heapSym;
}

Expr* mkIdent(const std::string& name, Sym* sym, Type* ty, const SrcLoc& loc) {
  Expr* id = new Expr(Expr::IDENT, loc);
  id->name = name;
  id->ty = ty;
  id->sym = sym;
  return id;
}

Stmt* mkLet(const std::string& name, Type* ty, Expr* init, FnDecl* fn,
            const SrcLoc& loc) {
  Stmt* L = new Stmt(Stmt::LET, loc);
  L->var = name;
  L->annTy = ty;
  L->hasAnn = true;
  L->mut = false;
  L->init = init;
  L->fn = fn;
  return L;
}

// ---------------------------------------------------------- candidate shape
struct Cand {
  std::string key;                 // canon | type
  Expr* node = nullptr;            // first occurrence's node (moved into LET)
  std::vector<Expr**> slots;       // every occurrence site
  int nodes = 0;
  bool hasCall = false;
  bool hasMem = false;
  bool hasSC = false;              // contains a short-circuit && / ||
  bool hasTryq = false;            // contains an early-return `?`
  bool total = false;
  SrcLoc loc;
};

static void candShape(Expr* e, int* nodes, bool* hasCall, bool* hasMem,
                      bool* hasSC, bool* hasTryq) {
  *nodes = 0;
  *hasCall = false;
  *hasMem = false;
  *hasSC = false;
  *hasTryq = false;
  std::function<void(Expr*)> w = [&](Expr* x) {
    if (!x) return;
    switch (x->k) {
      case Expr::BIN:
        ++*nodes;
        if (x->op == "&&" || x->op == "||") *hasSC = true;
        break;
      case Expr::UN: case Expr::CAST: case Expr::FIELD:
        ++*nodes;
        break;
      case Expr::CALL:
        ++*nodes;
        *hasCall = true;
        if (!x->callee && x->name == "soa_len") *hasMem = true;
        break;
      case Expr::INDEX:
        ++*nodes;
        *hasMem = true;
        break;
      case Expr::TRYQ:
        *hasTryq = true;
        break;
      default: break;
    }
    for (auto* a : x->args) w(a);
    w(x->lhs);
    w(x->rhs);
    w(x->base);
  };
  w(e);
}

// ---------------------------------------------------------------- L2
// invariance of E inside this loop body: no ivar mention (this loop's or
// any nested loop's), nothing E reads (scalar name or memory root) is
// written by the body, unknown memory writes veto memory reads and
// reads of escaped names.
bool exprInvariantIn(Expr* e, const std::string& ivar, const BodyInfo& info,
                     const std::set<std::string>& nestedIvars) {
  if (!e) return false;
  std::set<std::string> names;
  collectIdents(e, names);
  if (names.count(ivar)) return false;
  for (auto& n : nestedIvars)
    if (names.count(n)) return false;
  if (!exprReferentiallyTransparent(e)) return false;

  std::set<std::string> wr = writeRoots(info);
  for (auto& n : names)
    if (wr.count(n)) return false;
  std::set<std::string> rr;
  exprReadRoots(e, rr);
  for (auto& r : rr)
    if (wr.count(r)) return false;
  if (info.unknownWrite) {
    if (!rr.empty()) return false;
    for (auto& n : names)
      if (info.escapedNames.count(n)) return false;
  }
  return true;
}

// collect the ivars bound by loops nested inside `body` (the processed
// loop's own ivar is checked separately)
void collectNestedIvars(Stmt* s, std::set<std::string>& out) {
  if (!s) return;
  switch (s->k) {
    case Stmt::FOR:
      if (!s->ivar.empty()) out.insert(s->ivar);
      collectNestedIvars(s->body, out);
      break;
    case Stmt::PARFOR:
      if (!s->pvar.empty()) out.insert(s->pvar);
      collectNestedIvars(s->body, out);
      break;
    case Stmt::WHILE:
      collectNestedIvars(s->body, out);
      break;
    case Stmt::IF:
      collectNestedIvars(s->thenB, out);
      collectNestedIvars(s->elseB, out);
      break;
    case Stmt::MATCH:
      for (auto& arm : s->matchArms) collectNestedIvars(arm.body, out);
      break;
    case Stmt::BLOCK:
      for (auto* c : s->stmts) collectNestedIvars(c, out);
      break;
    default: break;
  }
}

// ------------------------------------------------------------- discovery
// one candidate-bearing expression site of a direct-child statement.
// (ASSIGN lhs is an lvalue — substituting a VALUE ident for an address
// is meaningless, so only right-hand sides, LET inits, bare
// expressions, `if` conditions, nested loop bounds and `match`
// scrutineeds are sites.  DEFER/RETURN are conditional/timing-sensitive
// and are never sites.)
void collectSites(Stmt* s, std::vector<Expr**>& out) {
  switch (s->k) {
    case Stmt::LET:
      if (s->init) out.push_back(&s->init);
      break;
    case Stmt::ASSIGN:
      if (s->rhs) out.push_back(&s->rhs);
      break;
    case Stmt::EXPR:
      if (s->expr) out.push_back(&s->expr);
      break;
    case Stmt::IF:
      if (s->cond) out.push_back(&s->cond);
      break;
    case Stmt::FOR:
      if (s->rangeLo) out.push_back(&s->rangeLo);
      if (s->rangeHi) out.push_back(&s->rangeHi);
      break;
    case Stmt::MATCH:
      if (s->matchOn) out.push_back(&s->matchOn);
      break;
    default: break;
  }
}

// near-miss record for the F0902 veto note
struct Veto { std::string reason; SrcLoc loc; };

// top-down maximal-subtree discovery: an invariant, costy, scalar-typed
// node is extracted whole (its children cannot be more invariant); a
// node failing any gate is descended into so nested candidates (e.g. a
// scalar operand of a struct-typed field chain) can still be found.
void discover(Expr** slot, bool conditional, const std::string& ivar,
              const BodyInfo& info, const std::set<std::string>& nestedIvars,
              const TripInfo& ti, std::map<std::string, Cand>& byKey,
              std::vector<Veto>& vetoes) {
  Expr* e = *slot;
  if (!e) return;
  if (e->k == Expr::TRYQ) return;   // control flow (early return), never a candidate

  if (scalarLaneTy(e->ty) &&
      exprInvariantIn(e, ivar, info, nestedIvars)) {
    Cand shape;
    candShape(e, &shape.nodes, &shape.hasCall, &shape.hasMem, &shape.hasSC,
              &shape.hasTryq);
    const bool costy =
        shape.nodes >= 3 || shape.hasCall || shape.hasMem;
    if (costy && !shape.hasTryq) {
      // `?` is control flow (early return): its subtree is never a
      // candidate, and discovery never descends into one either.
      const bool total = exprTotalAndPure(e);
      // L3: an unconditional site may ride a proven non-empty trip — but
      // ONLY when every operation in the subtree really does execute per
      // iteration: a short-circuit `&&`/`||` inside the candidate makes
      // its right operand CONDITIONALLY evaluated, so a non-total such
      // subtree must stay inside the loop no matter what the trip count
      // says.  Conditional sites (arm bodies, short-circuit right
      // operands) always need totality.
      const bool evalOk = total ||
          (!conditional && !shape.hasSC && ti.known && !ti.empty);
      if (evalOk && shape.nodes <= 64) {
        std::string key = canon(e) + "|" + typeToString(e->ty);
        Cand& c = byKey[key];
        if (c.slots.empty()) {
          c.key = key;
          c.node = e;
          c.nodes = shape.nodes;
          c.hasCall = shape.hasCall;
          c.hasMem = shape.hasMem;
          c.total = total;
          c.loc = e->loc;
        }
        c.slots.push_back(slot);
        return;   // maximal: do not extract below an extracted node
      }
      if (!evalOk)
        vetoes.push_back({"evaluation-count: the computation is not "
                          "provably total (division/dereference/call could "
                          "trap) and either the loop range may be empty or "
                          "the evaluation is conditional (an arm body, or "
                          "the right operand of a short-circuit &&/||) — "
                          "the source may never run it",
                          e->loc});
      else if (shape.nodes > 64)
        vetoes.push_back({"size: candidate exceeds the 64-node budget",
                          e->loc});
    }
  }

  // descend; the right operand of a short-circuit operator is a
  // CONDITIONAL evaluation context (L3)
  if (e->k == Expr::BIN && (e->op == "&&" || e->op == "||")) {
    discover(&e->lhs, conditional, ivar, info, nestedIvars, ti, byKey,
             vetoes);
    discover(&e->rhs, /*conditional=*/true, ivar, info, nestedIvars, ti,
             byKey, vetoes);
    return;
  }
  for (size_t i = 0; i < e->args.size(); ++i)
    discover(&e->args[i], conditional, ivar, info, nestedIvars, ti, byKey,
             vetoes);
  discover(&e->lhs, conditional, ivar, info, nestedIvars, ti, byKey, vetoes);
  discover(&e->rhs, conditional, ivar, info, nestedIvars, ti, byKey, vetoes);
  discover(&e->base, conditional, ivar, info, nestedIvars, ti, byKey, vetoes);
}

// ------------------------------------------------------- cross-loop span
// the shared candidate is evaluated once before the FIRST loop: nothing
// the subtree reads (scalar or memory) may be written anywhere between
// the two loops (both bodies included — they were already proven
// invariant individually, the between-statements are the new premise).
bool spanSafe(Expr* e, std::vector<Stmt*>& list, size_t a, size_t b,
              FnDecl* fn) {
  Stmt holder(Stmt::BLOCK, SrcLoc{});
  holder.fn = fn;
  holder.stmts.assign(list.begin() + a, list.begin() + b + 1);
  BodyInfo si;
  collectBody(&holder, "", fn, &si);
  std::set<std::string> names;
  collectIdents(e, names);
  std::set<std::string> rr;
  exprReadRoots(e, rr);
  std::set<std::string> wr = writeRoots(si);
  for (auto& n : names)
    if (wr.count(n)) return false;
  for (auto& r : rr)
    if (wr.count(r)) return false;
  if (si.unknownWrite) {
    if (!rr.empty()) return false;
    for (auto& n : names)
      if (si.escapedNames.count(n)) return false;
  }
  return true;
}

// ---------------------------------------------------------------- rewrite
// hoist `cand` out of `loop` (list position recomputed at splice time —
// earlier rewrites shift indices), replacing every recorded slot with an
// IDENT of the fresh binding
bool hoistCand(std::vector<Stmt*>& list, Stmt* loop, Cand& cand, FnDecl* fn,
               bool shared, int sharedLoops) {
  std::string nm;
  Sym* sym = leFreshVar(fn, cand.node->ty, &nm);
  Stmt* L = mkLet(nm, cand.node->ty, cand.node, fn, cand.loc);
  for (auto** slot : cand.slots)
    *slot = mkIdent(nm, sym, cand.node->ty, cand.loc);
  auto it = std::find(list.begin(), list.end(), loop);
  if (it == list.end()) return false;   // loop not in this list (defensive)
  L->parent = loop->parent;
  list.insert(it, L);

  if (shared) {
    diag(Diag::Note, Code::Lane,
         "cross-lane: extracted a uniform computation shared by " +
             std::to_string(sharedLoops) +
             " sibling loops (line " + std::to_string(cand.loc.line) +
             ", fn " + fn->name + ") — the invariant expression was "
             "recomputed by every lane of every iteration in both loops; "
             "it is now computed once, scalar, before the first loop and "
             "reused by all lanes of both",
         cand.loc,
         "kind=extract-shared,fn=" + fn->name + ",ops=" +
             std::to_string(cand.nodes) + ",uses=" +
             std::to_string(cand.slots.size()) + ",loops=" +
             std::to_string(sharedLoops));
    proofLogLine("lane-extract",
                 "L1:referentially-transparent;L2:invariant-in-both-loops+"
                 "span-no-write-of-reads;L3:total-non-trapping(shared);"
                 "L4:scalar-lane-type",
                 fn, cand.loc);
  } else {
    diag(Diag::Note, Code::Lane,
         "cross-lane: extracted uniform computation (line " +
             std::to_string(cand.loc.line) + ", fn " + fn->name +
             ") out of the vector loop — the invariant expression was "
             "recomputed by every lane of every iteration; it is now "
             "computed once, scalar (one lane's worth of work) and every "
             "lane reuses the broadcast value",
         cand.loc,
         "kind=extract,fn=" + fn->name + ",ops=" +
             std::to_string(cand.nodes) + ",uses=" +
             std::to_string(cand.slots.size()));
    proofLogLine("lane-extract",
                 "L1:referentially-transparent;L2:invariant+no-body-write-"
                 "of-reads;L3:" +
                     std::string(cand.total ? "total-non-trapping"
                                            : "unconditional-eval+trip>=1-"
                                              "proven") +
                     ";L4:scalar-lane-type",
                 fn, cand.loc);
  }
  return true;
}

// ------------------------------------------------------------- per list
struct LoopInfoLE {
  Stmt* loop = nullptr;
  TripInfo ti;
  BodyInfo info;
  std::set<std::string> nestedIvars;
  std::map<std::string, Cand> cands;   // key -> candidate (this loop)
};

int extractInList(std::vector<Stmt*>& list, FnDecl* fn, int* budget,
                  int* skipNotes) {
  // ---- 1. loops in this list (plain i64 range-fors, like the unswitcher)
  std::vector<LoopInfoLE> loops;
  for (Stmt* s : list) {
    if (!(s->k == Stmt::FOR && s->forRange && !s->ivar.empty())) continue;
    Type* ivTy = nullptr;
    if (s->rangeLo && s->rangeHi && s->rangeLo->ty && s->rangeHi->ty)
      ivTy = commonType(s->rangeLo->ty, s->rangeHi->ty);
    if (ivTy && ivTy->k == Type::USIZE) ivTy = Type::simple(Type::U64);
    if (!isInt64KindE(ivTy)) continue;
    LoopInfoLE li;
    li.loop = s;
    li.ti = tripCountOf(s);
    collectBody(s->body, s->ivar, fn, &li.info);
    collectNestedIvars(s->body, li.nestedIvars);
    loops.push_back(std::move(li));
  }
  if (loops.empty()) return 0;

  // ---- 2. per-loop candidate discovery from direct-child sites
  for (auto& li : loops) {
    std::vector<Stmt*>* bodyList = stmtsOf(li.loop->body);
    if (bodyList) {
      for (Stmt* st : *bodyList) {
        std::vector<Expr**> sites;
        collectSites(st, sites);
        for (Expr** site : sites) {
          std::vector<Veto> vetoes;
          discover(site, /*conditional=*/false, li.loop->ivar, li.info,
                   li.nestedIvars, li.ti, li.cands, vetoes);
          for (auto& v : vetoes)
            if (*skipNotes < 2) {
              ++*skipNotes;
              diag(Diag::Note, Code::LaneSkip,
                   "cross-lane: uniform computation (line " +
                       std::to_string(v.loc.line) + ", fn " + fn->name +
                       ") NOT hoisted out of the vector loop — " + v.reason,
                   v.loc, "kind=extract-skip,fn=" + fn->name);
            }
        }
      }
    } else if (li.loop->body) {
      // single-statement body (still a BLOCK per the parser, but be safe)
      std::vector<Veto> vetoes;
      std::vector<Expr**> sites;
      collectSites(li.loop->body, sites);
      for (Expr** site : sites)
        discover(site, /*conditional=*/false, li.loop->ivar, li.info,
                 li.nestedIvars, li.ti, li.cands, vetoes);
      for (auto& v : vetoes)
        if (*skipNotes < 2) {
          ++*skipNotes;
          diag(Diag::Note, Code::LaneSkip,
               "cross-lane: uniform computation (line " +
                   std::to_string(v.loc.line) + ", fn " + fn->name +
                   ") NOT hoisted out of the vector loop — " + v.reason,
               v.loc, "kind=extract-skip,fn=" + fn->name);
        }
    }
  }

  // ---- 3. cross-loop sharing (T2): the same canonical candidate in two
  // or more sibling loops, provably total, span-interference-free
  int applied = 0;
  std::map<std::string, std::vector<size_t>> shared;
  for (size_t li = 0; li < loops.size(); ++li)
    for (auto& kv : loops[li].cands)
      shared[kv.first].push_back(li);
  for (auto& kv : shared) {
    if (kv.second.size() < 2) continue;
    if (*budget <= 0) break;
    const std::string& key = kv.first;
    Cand& first = loops[kv.second[0]].cands[key];
    if (!first.total) continue;   // shared hoists ride totality only
    size_t a = (size_t)-1, b = 0;
    for (size_t idx : kv.second) {
      size_t pos = (size_t)(std::find(list.begin(), list.end(),
                                      loops[idx].loop) - list.begin());
      if (pos < a) a = pos;
      if (pos > b) b = pos;
    }
    if (!spanSafe(first.node, list, a, b, fn)) continue;
    // merge every loop's slots into one candidate, hoist before the first
    Cand merged = first;
    for (size_t i = 1; i < kv.second.size(); ++i) {
      Cand& other = loops[kv.second[i]].cands[key];
      for (auto** slot : other.slots) merged.slots.push_back(slot);
    }
    if (!hoistCand(list, loops[kv.second[0]].loop, merged, fn,
                   /*shared=*/true, (int)kv.second.size()))
      continue;
    --*budget;
    ++applied;
    for (size_t idx : kv.second) loops[idx].cands.erase(key);
  }

  // ---- 4. per-loop extraction (T1) for the remaining candidates
  for (auto& li : loops) {
    for (auto it = li.cands.begin(); it != li.cands.end(); ++it) {
      if (*budget <= 0) break;
      Cand& c = it->second;
      if (!hoistCand(list, li.loop, c, fn, /*shared=*/false, 1)) continue;
      --*budget;
      ++applied;
    }
    if (*budget <= 0) break;
  }
  return applied;
}

// walk every statement list: process this list, then recurse.  Only real
// BLOCK lists are entered — the parser wraps every brace-less body in a
// BLOCK, and rewriting through a COPY of a list (as a single-statement
// fallback would) would splice the hoisted `let` into a temporary and
// leave substituted idents with no declaration.  PARFOR bodies are not
// entered (v1 scope — see the file header).
void walkExtractLists(std::vector<Stmt*>& list, FnDecl* fn, int* budget,
                      int* skipNotes, int* total) {
  *total += extractInList(list, fn, budget, skipNotes);
  for (Stmt* s : list) {
    switch (s->k) {
      case Stmt::BLOCK:
        walkExtractLists(s->stmts, fn, budget, skipNotes, total);
        break;
      case Stmt::IF:
        if (s->thenB && s->thenB->k == Stmt::BLOCK)
          walkExtractLists(s->thenB->stmts, fn, budget, skipNotes, total);
        if (s->elseB && s->elseB->k == Stmt::BLOCK)
          walkExtractLists(s->elseB->stmts, fn, budget, skipNotes, total);
        break;
      case Stmt::MATCH:
        for (auto& arm : s->matchArms)
          if (arm.body && arm.body->k == Stmt::BLOCK)
            walkExtractLists(arm.body->stmts, fn, budget, skipNotes, total);
        break;
      case Stmt::WHILE:
        if (s->body && s->body->k == Stmt::BLOCK)
          walkExtractLists(s->body->stmts, fn, budget, skipNotes, total);
        break;
      case Stmt::FOR:
        if (s->body && s->body->k == Stmt::BLOCK)
          walkExtractLists(s->body->stmts, fn, budget, skipNotes, total);
        break;
      default: break;   // PARFOR: v1 scope, no rewriting inside
    }
  }
}

}  // namespace

int runLaneExtractPass(Program* p) {
  if (!g_opts.laneExtractOn) return 0;
  computeFootprints(p);
  int total = 0;
  for (auto* fn : p->fns) {
    if (!fn->body || fn->isGeneric) continue;
    int budget = 16;      // code-growth bound per function
    int skipNotes = 0;    // bounded F0902 vetoes per function
    walkExtractLists(fn->body->stmts, fn, &budget, &skipNotes, &total);
  }
  return total;
}

}  // namespace freshet
