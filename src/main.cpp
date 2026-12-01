// Penstock — the Freshet compiler driver.
//   penstock [options] file.fsht
// pipeline: preprocess -> lex -> parse -> sema -> strict checks -> ownership
//           -> irgen (.ll) -> [+ runtime.ll] -> clang -O3 -march -> binary
// R2 additions: --profile / --use-profile (PGO), soa support, nested parfor.
#include "irgen.h"
#include "loop_analysis.h"
#include "loop_transforms.h"
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <algorithm>
#include <fstream>
#include <vector>
#include <utility>
#include <sstream>
#include <cstring>
#include <cctype>

using namespace freshet;

static const char* USAGE =
    "Penstock " FRESHET_VERSION " — Freshet compiler\n"
    "usage: penstock [options] input.fsht [more.fsht ...]\n"
    "       penstock <subcommand> [args...]\n"
    "\n"
    "subcommands (Phase 3/4, report §6/§10):\n"
    "  build [--force] [dir]  compile the project in <dir> (penstock.toml;\n"
    "                    default .).  --force ignores the dependency\n"
    "                    cache and recompiles.\n"
    "  test <file.fsht>    run every @test fn in the file (report §10.3):\n"
    "                    per-test pass/fail lines, non-zero exit on failure\n"
    "  fmt <file.fsht>     format source in place (report §10.2)\n"
    "  fmt --check <f>    exit 1 when the file is not already formatted\n"
    "  lint <file.fsht>    diagnostics-only run (report §10.2)\n"
    "  run <file.fsht>     compile and immediately execute\n"
    "\n"
    "multi-file compilation (report §6.2): every .fsht input is a module\n"
    "of one program; `import geometry;` pulls a module's pub decls from\n"
    "<dir>/geometry.fsht (search: entry dir, -I dirs, builtin modules, cwd).\n"
    "\n"
    "  -o <file>          output file (default a.out; with -S: .ll, with -c: .o)\n"
    "  -S                 emit LLVM IR only (.ll)\n"
    "  -c                 emit object file (.o) only\n"
    "  -O<0..4>           optimisation level (default 3; 4 = wider SAT/SMT\n"
    "                    superoptimisation scope)\n"
    "  --superopt-budget=<s> solver budget (default 2s -O3, 10s -O4)\n"
    "  --no-superopt      disable embedded Freshet/Z3/Alive2 verified IR rewriting\n"
    "  --no-precompute    disable finite-domain mapping / algorithm rewriting\n"
    "  --evo-runtime-tune opt into the legacy execute-and-time -O4 tuner\n"
    "  -march=<target>    CPU target (default native)\n"
    "  --march-levels=l1,l2,...  function multi-versioning for the hot\n"
    "                    kernels (parfor chunk fns): one version per ISA\n"
    "                    rung + an ifunc resolver (CPUID dispatch at load).\n"
    "                    Rungs: x86-64 < x86-64-v2 < x86-64-v3 (AVX2) <\n"
    "                    x86-64-v4 (AVX-512); the first entry is the module\n"
    "                    baseline, so ONE binary runs on desktop and server.\n"
    "  --keep-ir          keep intermediate .ll next to the output\n"
    "  --ir-out=<file>    write IR to <file> and stop (like -S)\n"
    "  --run              run the produced binary (passes through argv)\n"
    "  --threads=<n>      default parfor thread count (0 = all cores)\n"
    "  --evo-budget=<s>   -O4: evolution time budget in seconds (default 10)\n"
    "  --evo-seed=<n>     -O4: evolution RNG seed (default time-derived)\n"
    "  --report           performance report mode (also runs binary w/ timing)\n"
    "  --profile          PGO: build instrumented binary (writes <exe>.fprof)\n"
    "  --use-profile=<f>  PGO: guide optimisation with profile <f>\n"
    "  --soa=<mode>       AoS->SoA: warn (default) | auto (transform hot arrays)\n"
    "                    | aosoa (advisory: frequency-weighted layout report)\n"
    "  --no-loop-opts     disable loop fusion/unrolling/cross-lane passes\n"
    "  --aggressive       enable all proof-gated source-level optimisation\n"
    "                    passes: SoA auto, LICM, loop shaping, cross-lane/SLP,\n"
    "                    memory reuse, move elimination, BCE, reduction shaping\n"
    "                    and independent-parfor SMT pairing. Strict FP and\n"
    "                    safety checks remain enabled; later --no-* flags win.\n"
    "\n"
    "  Optimisation-audit pass flags (opt-in; --no-* = differential hatch):\n"
    "  --licm             hoist invariant pure lets out of range loops\n"
    "  --lane-extract     cross-lane uniform-work extraction: hoist invariant\n"
    "                    subexpressions (values, not just branch predicates)\n"
    "                    out of vector loops into one binding computed once\n"
    "                    and reused by every lane; identical candidates in\n"
    "                    sibling loops share one binding (F0901/F0902)\n"
    "  --revectorise     post-reduction SLP re-alignment: after the cross-lane\n"
    "                    family and Phase D have reduced the work, re-order\n"
    "                    isomorphic independent scalar statements past\n"
    "                    barriers the vectoriser cannot move so the backend's\n"
    "                    SLP pass re-vectorises them as one pack\n"
    "                    (F0931/F0932)\n"
    "  --partial-unroll   constant-trip unroll by 2/4/8 + exact remainder\n"
    "  --peel             peel first iteration, resolve its guard statically\n"
    "  --interchange      swap perfect rectangular nests (stride-driven)\n"
    "  --tile[=I[,J]]     2-D blocking with imin-clamped boundary tiles\n"
    "  --distribute       fission independent statement groups\n"
    "  --unroll-and-jam   outer x2 + jammed inner bodies\n"
    "  --parfor-advisor   report loops that appear parallel-safe (no rewrite)\n"
    "  --proof-log[=<f>]  per-transform legality-premise log (<out>.prooflog)\n"
    "  --superopt-objective=<o>  latency | size | balanced (default latency)\n"
    "  --target-cache-line= / --target-l1= / --target-l2= /\n"
    "  --target-vector-width=    profitability-model target overrides\n"
    "\n"
    "  mem & vectorisation stage (opt-in; --no-* = differential hatch):\n"
    "  --mem-stage        enable all three sub-passes below at once\n"
    "  --mem-reuse        hoist alloc/free churn out of loops, fuse free +\n"
    "                    identical realloc into one reused buffer (F0919)\n"
    "  --mov-minimize     remove self-assignments, dead `let a = b` copies\n"
    "                    and forward immutable movs (incl. whole-aggregate\n"
    "                    copies that lower to memcpy) (F0918)\n"
    "  --batch-ops        reorder so isomorphic independent statements sit\n"
    "                    adjacent — SLP packs them into vector ops instead\n"
    "                    of lane-crossing shuffles (F0920)\n"
    "  --vector-plan      advisory: report each function's separable\n"
    "                    routines, their batchability and dataflow (F0921)\n"
    "  --smt-interleave   pair adjacent INDEPENDENT parfor regions with\n"
    "                    complementary memory/compute character: one\n"
    "                    frt_parfor_pair dispatch lets the runtime run the\n"
    "                    memory stream on one SMT sibling while the other\n"
    "                    keeps the shared ALU busy (F0922; runtime env\n"
    "                    FRT_SMT_INTERLEAVE=1 enables the lane routing)\n"
    "  --strict-performance  treat performance diagnostics (F0401-F0406: the\n"
    "                      arith-div-*, cache-* and loop-* family) as hard errors\n"
    "                      — the HPC mode\n"
    "                      (default: they are warnings; report §7)\n"
    "  --fast-math         opt the whole build into relaxed FP semantics\n"
    "                      (default: strict IEEE-754-like; report §8 Option A)\n"
    "  --checked           bounds-check Span/array indexing (also on at -O0/-O1;\n"
    "                      --no-bounds-check disables everywhere; report §4.1)\n"
    "\n"
    "  Stage A (optimisation observability):\n"
    "  --inline=<p>       inlining policy: default|conservative|off (Stage A1)\n"
    "                    default lets LLVM decide (NO blanket noinline)\n"
    "                    off reproduces the historical noinline-everything\n"
    "                    baseline for differential benchmarking.\n"
    "                    Per-fn @inline / @noinline attributes always win.\n"
    "  --emit-combined-ir[=<f>]  write the user+runtime IR module Clang sees\n"
    "                    (Stage A2 — fixes the -S gap from the report)\n"
    "  --save-temps       keep every intermediate (pp, .ll, opt-remarks YAML)\n"
    "  --opt-remarks[=c]  pass -Rpass*/-fsave-optimization-record to Clang\n"
    "                    categories: vectorize|inline|all (default all)\n"
    "  --legacy-S         -S writes only user IR (pre-report behaviour)\n"
    "\n"
    "  -I<dir>            add include search dir\n"
    "  --version          print version\n"
    "  -h | --help        print this help\n"
    "  --explain <code>   describe a diagnostic by ID or slug (e.g. F0402)\n"
    "\n"
    "  Audit integration (docs/optimization-integration.md):\n"
    "  --runtime-opt=<n>   cached runtime IR optimisation level (default 2;\n"
    "                    0 = historical -O0 debug runtime).  §3\n"
    "  --force-vectorize   restore the historical blanket vectorize.enable +\n"
    "                    interleave 4 loop hints (differential baseline).  §5\n"
    "  --veclib=<v>       vector math library: none (default) | libmvec\n"
    "                    (adds -fveclib=libmvec -fno-math-errno; fast-FP\n"
    "                    programs only).  §8\n"
    "  --llvm-pgo-generate LLVM IR PGO training build (-fprofile-generate;\n"
    "                    run with LLVM_PROFILE_FILE=<f>.profraw).  §11.2\n"
    "  --llvm-pgo-use=<f> LLVM IR PGO reuse (.profraw/.profdata/dir/list;\n"
    "                    profraw inputs are merged via llvm-profdata)\n"
    "  --llvm-profdata=<e> override the llvm-profdata executable path\n"
    "  --emit-final-ir[=<f>] write the final OPTIMISED IR (<out>.final.ll)\n"
    "                    the backend produced, for inspection.  §13.1\n"
    "  --emit-c-header[=<f>] generate a C header for the `export fn`\n"
    "                    surface (<input-stem>.h by default; library targets\n"
    "                    -- static-lib/shared-lib -- generate it\n"
    "                    automatically).  Prototypes mirror the emitted\n"
    "                    ABI exactly.  fsht tooling (registry 07.04.01)\n"
    "  --target=<triple>  cross-target the WHOLE pipeline — the triple\n"
    "                      and data layout AND the runtime (the runtime\n"
    "                      .ll is compiled with the requested triple; its\n"
    "                      cache key carries it — fsht-03:03).  Declared\n"
    "                      matrix: x86_64 / aarch64 linux, x86_64 windows,\n"
    "                      wasm32-wasi, wasm32-unknown-unknown; others are\n"
    "                      rejected with F0009.  §12 + fsht-03:03\n"
    "  --portable          portable baseline build: generic x86-64, no\n"
    "                    -march=native.  §12\n"
    "\n"
    "  Phase 3/4 flags:\n"
    "  -g / --debug      emit DWARF source-level debug info (report §10.3):\n"
    "                    line tables + fn symbols — `gdb <out>` gives source\n"
    "                    locations and backtraces\n"
    "  --project <f>     explicit project manifest (default: penstock.toml in\n"
    "                    the entry directory)\n";

// Launch a program without a shell.  Every item after argv[0] is passed as
// one literal argument, so source paths, output paths, triples and linker
// options can never become shell syntax.
enum class ChildStderr { Inherit, MergeToStdout, Discard };

static int runCmd(const std::vector<std::string>& command,
                  ChildStderr stderrMode = ChildStderr::Inherit,
                  const std::vector<std::pair<std::string, std::string>>& env = {}) {
  if (command.empty() || command.front().empty()) return 127;
  fflush(nullptr);

  std::vector<char*> argv;
  argv.reserve(command.size() + 1);
  for (const auto& arg : command)
    argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);

  const pid_t pid = fork();
  if (pid < 0) {
    fprintf(stderr, "penstock: fork failed: %s\n", strerror(errno));
    return 127;
  }
  if (pid == 0) {
    if (stderrMode == ChildStderr::MergeToStdout) {
      if (dup2(STDOUT_FILENO, STDERR_FILENO) < 0) _exit(126);
    } else if (stderrMode == ChildStderr::Discard) {
      const int nullFd = open("/dev/null", O_WRONLY);
      if (nullFd < 0 || dup2(nullFd, STDERR_FILENO) < 0) _exit(126);
      if (nullFd != STDERR_FILENO) close(nullFd);
    }
    for (const auto& item : env) {
      if (setenv(item.first.c_str(), item.second.c_str(), 1) != 0) _exit(126);
    }
    execvp(command.front().c_str(), argv.data());
    const int execError = errno;
    dprintf(STDERR_FILENO, "penstock: cannot execute '%s': %s\n",
            command.front().c_str(), strerror(execError));
    _exit(execError == ENOENT ? 127 : 126);
  }

  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno == EINTR) continue;
    fprintf(stderr, "penstock: waitpid failed: %s\n", strerror(errno));
    return 127;
  }
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return 127;
}

// §driver: run a command with the child's stderr redirected to a file, so
// the parent can show WHY a tool failed instead of an opaque one-liner
// ("cannot compile runtime library").  A file, not a pipe: a tool dumping a
// large diagnostic can never deadlock the parent, which never holds the
// descriptor open while the child runs.
static int runCmdStderrToFile(const std::vector<std::string>& command,
                              const std::string& errPath) {
  if (command.empty() || command.front().empty()) return 127;
  fflush(nullptr);

  std::vector<char*> argv;
  argv.reserve(command.size() + 1);
  for (const auto& arg : command)
    argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);

  const pid_t pid = fork();
  if (pid < 0) {
    fprintf(stderr, "penstock: fork failed: %s\n", strerror(errno));
    return 127;
  }
  if (pid == 0) {
    const int fd = open(errPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    // If the redirection itself fails (unwritable dir), let the tool's
    // diagnostics reach the terminal untouched rather than vanish.
    if (fd >= 0) {
      if (dup2(fd, STDERR_FILENO) < 0) _exit(126);
      if (fd != STDERR_FILENO) close(fd);
    }
    execvp(command.front().c_str(), argv.data());
    const int execError = errno;
    dprintf(STDERR_FILENO, "penstock: cannot execute '%s': %s\n",
            command.front().c_str(), strerror(execError));
    _exit(execError == ENOENT ? 127 : 126);
  }

  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno == EINTR) continue;
    fprintf(stderr, "penstock: waitpid failed: %s\n", strerror(errno));
    return 127;
  }
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return 127;
}

// One shell-copyable line for a failed command: quote only the arguments
// that need it, so the user can paste it straight into a terminal and
// reproduce the failure exactly as the driver saw it.
static std::string quoteCmd(const std::vector<std::string>& command) {
  std::string out;
  for (size_t i = 0; i < command.size(); ++i) {
    if (i) out += " ";
    const std::string& a = command[i];
    bool plain = !a.empty();
    for (char c : a) {
      if (isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' ||
          c == '/' || c == '-' || c == '+' || c == '=' || c == ':')
        continue;
      plain = false;
      break;
    }
    if (plain) { out += a; continue; }
    out += '\'';
    for (char c : a) {
      if (c == '\'') out += "'\\''";
      else out += c;
    }
    out += '\'';
  }
  return out;
}

// Capture stdout from a directly-executed program.  stderr can be inherited
// or discarded; no shell or command-string parsing is involved.
static int captureCmd(const std::vector<std::string>& command,
                      std::string& output,
                      ChildStderr stderrMode = ChildStderr::Discard) {
  output.clear();
  if (command.empty() || command.front().empty()) return 127;
  int pipeFds[2];
  if (pipe(pipeFds) != 0) return 127;

  std::vector<char*> argv;
  argv.reserve(command.size() + 1);
  for (const auto& arg : command)
    argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);

  const pid_t pid = fork();
  if (pid < 0) {
    close(pipeFds[0]);
    close(pipeFds[1]);
    return 127;
  }
  if (pid == 0) {
    close(pipeFds[0]);
    if (dup2(pipeFds[1], STDOUT_FILENO) < 0) _exit(126);
    close(pipeFds[1]);
    if (stderrMode == ChildStderr::Discard) {
      const int nullFd = open("/dev/null", O_WRONLY);
      if (nullFd < 0 || dup2(nullFd, STDERR_FILENO) < 0) _exit(126);
      if (nullFd != STDERR_FILENO) close(nullFd);
    }
    execvp(command.front().c_str(), argv.data());
    _exit(errno == ENOENT ? 127 : 126);
  }

  close(pipeFds[1]);
  char buffer[4096];
  for (;;) {
    const ssize_t n = read(pipeFds[0], buffer, sizeof(buffer));
    if (n > 0) {
      output.append(buffer, static_cast<size_t>(n));
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  close(pipeFds[0]);

  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno == EINTR) continue;
    return 127;
  }
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return 127;
}

static std::string findExecutable(const std::string& name) {
  if (name.empty()) return {};
  auto isExecutable = [](const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
           access(path.c_str(), X_OK) == 0;
  };
  if (name.find('/') != std::string::npos)
    return isExecutable(name) ? name : std::string();
  const char* pathEnv = getenv("PATH");
  if (!pathEnv) return {};
  std::string path(pathEnv);
  size_t begin = 0;
  for (;;) {
    const size_t end = path.find(':', begin);
    const std::string dir = path.substr(begin,
        end == std::string::npos ? std::string::npos : end - begin);
    const std::string candidate = (dir.empty() ? "." : dir) + "/" + name;
    if (isExecutable(candidate)) return candidate;
    if (end == std::string::npos) break;
    begin = end + 1;
  }
  return {};
}

// Stage A2: build the Clang `-Rpass*` / `-fsave-optimization-record` argument
// string corresponding to `g_opts.optRemarks`.  Returns "" when --opt-remarks
// was not requested.  Clang's optimisation-remark flags are:
//   -Rpass=<regex>          remarks for transformations that succeed
//   -Rpass-missed=<regex>   remarks for transformations that failed
//   -Rpass-analysis=<regex>  analysis remarks (alias info, IV, etc.)
//   -fsave-optimization-record=<format>  machine-readable record file
// We scope by category so a vectorisation-focused investigation doesn't have
// to wade through every inline remark in the module.  The user picks:
//   --opt-remarks               -> all categories
//   --opt-remarks=vectorize     -> only loop/SLP vectorisation
//   --opt-remarks=inline        -> only inlining decisions
//   --opt-remarks=vectorize,inline  -> both
// The YAML record file is always named <out>.opt-records.yaml when enabled.
static std::vector<std::string> optRemarksArgs(const std::string& outPath) {
  std::vector<std::string> args;
  if (!g_opts.optRemarksEnabled) return args;
  const std::string cats = g_opts.optRemarks.empty() ? "all" : g_opts.optRemarks;
  auto has = [&](const char* k) {
    return cats == "all" || cats.find(k) != std::string::npos;
  };
  auto addRpass = [&](const char* kind, const char* regex) {
    std::string flag = "-Rpass";
    if (kind && *kind) { flag += "-"; flag += kind; }
    flag += "=";
    flag += regex;
    args.push_back(std::move(flag));
  };
  if (has("vectorize")) {
    addRpass("missed", "loop-vectorize|slp-vectorizer");
    addRpass("", "loop-vectorize|slp-vectorizer");
    addRpass("analysis", "loop-vectorize|slp-vectorizer");
  }
  if (has("inline")) {
    addRpass("missed", "inline|cgscc-inline|always-inline");
    addRpass("", "inline|cgscc-inline|always-inline");
    addRpass("analysis", "inline");
  }
  if (cats == "all") {
    args = {"-Rpass-missed", "-Rpass", "-Rpass-analysis"};
  }
  args.push_back("-fsave-optimization-record");
  args.push_back("-foptimization-record-file=" + outPath + ".opt-records.yaml");
  return args;
}

static void appendTargetArgs(std::vector<std::string>& args) {
  if (!g_targetTriple.empty()) {
    args.push_back("-target");
    args.push_back(g_targetTriple);
  }
}

// fsht-03:03 (registry 10.03.02, ch. 25 §1): link lines are
// PLATFORM-CONDITIONAL — -lpthread is requested by the LINUX platform
// layer only; -lm by the libc platforms.  wasm targets link with no
// thread/math library (the linker's own defaults), the freestanding
// fallback likewise.  No unconditional POSIX assumption exists.
static bool targetIsLinux() {
  const std::string& t = g_targetTriple;
  return t.empty() ||
         t.find("linux") != std::string::npos ||
         t.find("gnu") != std::string::npos;
}
static bool targetIsWasm() {
  return g_targetTriple.rfind("wasm32", 0) == 0 ||
         g_targetTriple.rfind("wasm64", 0) == 0;
}
static void appendPlatformLinkLibs(std::vector<std::string>& args) {
  if (targetIsWasm()) return;            // no -lm/-lpthread on wasm
  args.push_back("-lm");
  if (targetIsLinux()) args.push_back("-lpthread");   // linux layer only
}

static void appendVeclibArgs(std::vector<std::string>& args) {
  if (g_opts.veclib == "libmvec") {
    args.push_back("-fveclib=libmvec");
    args.push_back("-fno-math-errno");
  }
}

static void appendPgoArgs(std::vector<std::string>& args) {
  if (g_opts.llvmPgoGenerate) args.push_back("-fprofile-generate");
  if (!g_opts.llvmPgoUse.empty())
    args.push_back("-fprofile-use=" + g_opts.llvmPgoUse);
}

static void appendOptRemarkArgs(std::vector<std::string>& args,
                                const std::string& outPath) {
  std::vector<std::string> extra = optRemarksArgs(outPath);
  args.insert(args.end(), extra.begin(), extra.end());
}

static std::string readFile(const std::string& p) {
  FILE* f = fopen(p.c_str(), "rb");
  if (!f) return "";
  std::string s;
  char buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
  fclose(f);
  return s;
}

static bool writeFile(const std::string& p, const std::string& s) {
  FILE* f = fopen(p.c_str(), "wb");
  if (!f) return false;
  fwrite(s.data(), 1, s.size(), f);
  fclose(f);
  return true;
}

static std::string dirNameOf(const std::string& p) {
  size_t s = p.find_last_of('/');
  return (s == std::string::npos) ? "." : p.substr(0, s);
}

static std::string exeDir() {
  static std::string d;
  if (d.empty()) {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return ".";
    buf[n] = 0;
    std::string s(buf);
    size_t slash = s.rfind('/');
    d = slash == std::string::npos ? "." : s.substr(0, slash);
  }
  return d;
}

// ---------------- runtime .ll production (cached per LLVM major) ------------
// The cache key includes the LLVM major version: a runtime .ll compiled by
// one LLVM must not be reused after switching toolchains (auto-upgraded IR
// carries version-specific intrinsic/attribute syntax).
//
// §driver: on failure this path NEVER just prints the opaque "cannot compile
// runtime library" — it replays clang's captured stderr and the exact
// command, because a failed runtime compile is almost always an environment
// fault (incomplete clang, unsupported --target, unwritable cache dir) the
// user cannot see otherwise.
static std::string runtimeLl(const std::string& clangBin,
                             const std::string& cacheDir,
                             const std::string& rtSrc,
                             const std::string& llvmMajor) {
  struct stat st;
  time_t srcMtime = stat(rtSrc.c_str(), &st) == 0 ? st.st_mtime : 0;
  // §3: the cache key now encodes the LLVM major AND the runtime
  // optimisation level, so an -O2 runtime can never be reused when
  // --runtime-opt=0 (debug) is requested or vice versa.  The historical
  // key was LLVM-major only, which baked -O0's optnone/noinline into
  // every cached runtime and blocked the final -O3 pipeline from
  // optimising or inlining the runtime's hot paths.
  // fsht-03:03 (registry 10.03.02, ch. 25 §1): the runtime cache key
  // includes the LLVM major, the optimisation level AND the TARGET
  // TRIPLE — the runtime object code linked into a program MUST have
  // been compiled for the program's exact target, so the requested
  // triple reaches the runtime compile (-target) and a triple switch
  // can never reuse a cache built for another target.
  std::string tripleKey = g_targetTriple;
  for (auto& c : tripleKey)
    if (c == '/' || c == '-' || c == ' ') c = '_';
  std::string cache = cacheDir + "/frt_rt" +
      (llvmMajor.empty() ? "" : "_" + llvmMajor) +
      "_o" + std::to_string(g_opts.runtimeOpt) +
      (tripleKey.empty() ? "" : "_t" + tripleKey) + ".ll";
  struct stat cst;
  if (stat(cache.c_str(), &cst) == 0 && cst.st_mtime >= srcMtime) {
    // A zero-byte leftover is NOT a hit: a failed runtime compile can
    // leave an empty output file behind, and serving it would poison the
    // next run with an undiagnosable "cannot compile" — recompile
    // instead.
    std::string cached = readFile(cache);
    if (!cached.empty()) return cached;
  }
  std::vector<std::string> cmd = {
      clangBin, "-S", "-emit-llvm", "-O" + std::to_string(g_opts.runtimeOpt),
      "-g0", "-x", "c", "-I" + dirNameOf(rtSrc), rtSrc, "-o", cache};
  // the platform layer selection needs the triple's predefined macros
  if (!g_targetTriple.empty()) {
    cmd.push_back("-target");
    cmd.push_back(g_targetTriple);
  }
  // capture the toolchain's own diagnostic instead of discarding it: the
  // driver's error must point at the actual fault, not hide it
  std::string errPath = cache + ".err";
  const int rc = runCmdStderrToFile(cmd, errPath);
  std::string clangErr = readFile(errPath);
  unlink(errPath.c_str());
  if (rc != 0 || readFile(cache).empty()) {
    fprintf(stderr, "penstock: cannot compile runtime library\n"
                    "  command: %s\n", quoteCmd(cmd).c_str());
    if (clangErr.empty()) {
      // rc==0 with an empty cache file, or the stderr capture itself could
      // not be created (unwritable cache dir — clang then already told the
      // terminal directly, and execvp failures print their own line).
      if (rc == 0)
        fprintf(stderr, "  clang exited 0 but the output file is empty or "
                        "unreadable: %s\n", cache.c_str());
    } else {
      fprintf(stderr, "  clang reported:\n");
      // replay enough to point at the fault, never a wall of text
      bool truncated = false;
      int lines = 0;
      size_t printed = 0, pos = 0;
      const int kMaxLines = 40;
      const size_t kMaxChars = 4000;
      while (pos < clangErr.size()) {
        if (lines == kMaxLines || printed >= kMaxChars) {
          truncated = true;
          break;
        }
        const size_t e = clangErr.find('\n', pos);
        const std::string line = clangErr.substr(
            pos, e == std::string::npos ? clangErr.size() - pos : e - pos);
        fprintf(stderr, "    %s\n", line.c_str());
        printed += line.size() + 1;
        ++lines;
        pos = (e == std::string::npos) ? clangErr.size() : e + 1;
      }
      if (truncated)
        fprintf(stderr, "    ... (truncated)\n");
    }
    // targeted hints for the signatures this failure actually takes: the
    // fix lands on the same screen as the error
    const std::string maj =
        llvmMajor.empty() ? std::string("NN") : llvmMajor;
    static const char* const kBuiltinHeaders[] = {
        "stddef.h", "stdint.h", "stdbool.h", "stdarg.h",
        "float.h", "limits.h", "iso646.h"};
    for (const char* h : kBuiltinHeaders) {
      const std::string sig =
          std::string("'") + h + "' file not found";
      if (clangErr.find(sig) != std::string::npos) {
        fprintf(stderr,
                "  hint: '%s' is a clang BUILTIN header, shipped in the "
                "resource dir,\n"
                "        not with libc. The selected clang is incomplete "
                "— install the\n"
                "        matching libclang-common-%s-dev (Debian/Ubuntu) or "
                "point LLVM_ROOT\n"
                "        at an LLVM prefix whose lib/clang/%s/include "
                "contains it.\n",
                h, maj.c_str(), maj.c_str());
        break;
      }
    }
    if (clangErr.find("unknown target triple") != std::string::npos ||
        clangErr.find("no available target is compatible") !=
            std::string::npos) {
      fprintf(stderr, "  hint: the selected clang does not support the "
                      "requested target\n"
                      "        ('%s') — build with a toolchain that does\n",
              g_targetTriple.c_str());
    }
    if (clangErr.find("no such file or directory") != std::string::npos &&
        clangErr.find(rtSrc) != std::string::npos) {
      fprintf(stderr, "  hint: the runtime source is missing from this "
                      "penstock tree:\n"
                      "        %s\n"
                      "        reinstall or build from a complete checkout "
                      "(runtime/ must ship with the driver)\n",
              rtSrc.c_str());
    }
    // fsht-03:03 (registry 10.03.02): the runtime is a TREE — the umbrella
    // frt_rt.c #includes its platform layer and common/ support from beside
    // itself.  An install that shipped only frt_rt.c (pre-fsht-03:03 install
    // rules) fails exactly here, on the first program compile.
    if ((clangErr.find("'platforms/") != std::string::npos ||
         clangErr.find("'common/") != std::string::npos) &&
        clangErr.find("file not found") != std::string::npos) {
      fprintf(stderr,
              "  hint: the installed runtime tree is incomplete — frt_rt.c\n"
              "        #includes its platform layer and common/ support from\n"
              "        beside itself, and they are missing from:\n"
              "          %s\n"
              "        reinstall with the fixed install rules (cmake --install)\n"
              "        or copy the whole runtime/ directory from a checkout\n"
              "        over it (runtime/{frt_rt.c,common,platforms})\n",
              dirNameOf(rtSrc).c_str());
    }
    if (clangErr.find("unable to open output file") != std::string::npos ||
        (clangErr.empty() && rc != 0 && rc != 127)) {
      fprintf(stderr, "  hint: the cache directory may be unwritable; set "
                      "PENSTOCK_CACHE_DIR\n        to a writable path\n");
    }
    return "";
  }
  return readFile(cache);
}

// strip module-level header lines; drop the runtime half's `declare`
// lines for symbols the user module already owns (one declare per symbol
// must survive the concatenation — the rule below).
//
// §3 fix: ALSO drop the runtime's own named module metadata —
// `!llvm.module.flags` (which on modern clang carries !"Dwarf Version",
// !"uwtable", ... and COLLIDES with the user module's module flags:
// LLVM requires module-flag identifiers to be unique, so concatenating
// both broke the backend with "module flag identifiers must be unique")
// and `!llvm.ident`.  The user module is the owner of module-level flags;
// the runtime IR inherits them.  Numbered metadata nodes are kept because
// runtime instructions reference them (!llvm.loop, !prof).
//
// fsht-data crash fix: the declare-drop rule is now GENERAL, not
// @llvm.*-only.  The user module emits a plain `declare <ty> @name(...)`
// for every `extern fn` (libc: fopen, malloc, fputs ...), and the runtime
// half — compiled by clang from frt_rt.c against real libc headers —
// declares the SAME symbols with clang's full attribute decoration
// (`declare noalias noundef ptr @fopen(ptr noundef readonly ...) #N`).
// LLVM's textual parser rejects ANY second declaration of one symbol,
// even a textually identical or merely attribute-differing one, with
// "invalid redefinition of function 'fopen'" — the whole build died at
// object emit.  One declare per symbol must survive, and the USER's is
// the right one: it is the prototype sema type-checked user calls
// against, and attributes are optimisation hints only — dropping the
// runtime's noundef/readonly/captures hints cannot change the function
// TYPE, so the runtime's already-emitted call sites stay valid against
// the user's plain declare (a genuinely mismatched prototype is C-level
// UB that sema cannot see and LLVM rejects at the call sites).
// Symbols the user module only DEFINES (not declares) also suppress the
// runtime's declare — a declare of a defined symbol is a second
// declaration of the same kind of collision.
static std::string stripRuntimeHeader(const std::string& ll,
                                       const std::set<std::string>& userOwned) {
  std::istringstream in(ll);
  std::ostringstream out;
  std::string line;
  while (std::getline(in, line)) {
    std::string t = line;
    size_t a = t.find_first_not_of(" \t");
    if (a != std::string::npos) t = t.substr(a);
    if (t.rfind("; ModuleID", 0) == 0) continue;
    if (t.rfind("source_filename", 0) == 0) continue;
    if (t.rfind("target datalayout", 0) == 0) continue;
    if (t.rfind("target triple", 0) == 0) continue;
    if (t.rfind("!llvm.module.flags", 0) == 0) continue;
    if (t.rfind("!llvm.ident", 0) == 0) continue;
    if (t.rfind("declare ", 0) == 0) {
      // the FIRST '@' of a declare line is the callee symbol; '(' ends it
      size_t at = t.find('@');
      if (at != std::string::npos) {
        size_t e = t.find('(', at);
        if (e != std::string::npos) {
          std::string name = t.substr(at + 1, e - at - 1);
          // user module owns this symbol's prototype — exactly one
          // declare per symbol survives the concatenation
          if (userOwned.count(name)) continue;
        }
      }
    }
    out << line << "\n";
  }
  return out.str();
}

// checklist-audit fix (PGO guided builds): the combined module is a
// textual concatenation, and the two halves' numbered metadata ids are
// only convention-separated (user !100+/!200+/!300+/!900+, runtime a
// dense clang-allocated !0..!N). A user module with !prof metadata
// (branch_weights / function_entry_count land at !100+) collides with
// the runtime's dense range and clang rejects the module with
// "Metadata id is already used". Shifting every numeric metadata id of
// the RUNTIME half above the user half's maximum makes the
// concatenation valid by construction, whatever either side allocates.
static int maxMetadataId(const std::string& ll) {
  int max = -1;
  bool inStr = false, inLineComment = false;
  for (size_t i = 0; i < ll.size(); ++i) {
    char c = ll[i];
    if (inLineComment) { if (c == '\n') inLineComment = false; continue; }
    if (inStr) {
      if (c == '\\') { ++i; continue; }
      if (c == '"') inStr = false;
      continue;
    }
    if (c == ';') { inLineComment = true; continue; }
    if (c == '"') { inStr = true; continue; }
    if (c != '!') continue;
    size_t j = i + 1;
    if (j >= ll.size() || !isdigit((unsigned char)ll[j])) continue;  // !name
    long v = 0;
    while (j < ll.size() && isdigit((unsigned char)ll[j])) {
      v = v * 10 + (ll[j] - '0');
      ++j;
    }
    if (v > max) max = v;
    i = j - 1;
  }
  return max;
}

// ATTRIBUTE-GROUP ids get exactly the same treatment (this was the
// fsht-data crash: "'allocsize' element size argument must refer to an
// integer parameter ... Broken module found"). The two halves' numbered
// attribute groups `#N` are only convention-separated — the user module's
// irgen numbers from #50 up, the runtime .ll's clang numbering is dense
// from #0 (a plain clang -O2 of frt_rt.c reaches #50 already — the margin
// is gone on current toolchains, and a bigger/clang-24 runtime crosses it).
// On collision the module carries TWO definitions of `attributes #N`, and
// the LATER (runtime) definition silently REPLACES the user's for every
// reference — so a runtime group carrying clang-generated `allocsize(...)`
// (calloc/malloc/realloc wrappers) lands on user functions and call sites,
// where LLVM >= 24's parser validates allocsize arguments against the
// callee signature and aborts the backend on "Broken module"; older LLVM
// attaches the wrong attributes without a diagnostic (e.g. memory(none) on
// a storing function — a miscompile, not an error).  Shifting every numeric
// attribute-group id of the RUNTIME half above the user half's maximum
// makes the concatenation collision-free by construction, whatever either
// side allocates.
static long maxAttrGroupId(const std::string& ll) {
  long max = -1;
  bool inStr = false, inLineComment = false;
  for (size_t i = 0; i < ll.size(); ++i) {
    char c = ll[i];
    if (inLineComment) { if (c == '\n') inLineComment = false; continue; }
    if (inStr) {
      if (c == '\\') { ++i; continue; }
      if (c == '"') inStr = false;
      continue;
    }
    if (c == ';') { inLineComment = true; continue; }
    if (c == '"') { inStr = true; continue; }
    if (c != '#') continue;
    size_t j = i + 1;
    if (j >= ll.size() || !isdigit((unsigned char)ll[j])) continue;
    long v = 0;
    while (j < ll.size() && isdigit((unsigned char)ll[j])) {
      v = v * 10 + (ll[j] - '0');
      ++j;
    }
    if (v > max) max = v;
    i = j - 1;
  }
  return max;
}

// rewrite every "#<digits>" token of the runtime IR to "#<digits+base>",
// quote- and comment-aware so ids inside strings/comments stay literal
// (attribute-group references are the ONLY `#N` tokens in textual LLVM IR;
// definitions and references shift together).
static std::string shiftAttrGroupIds(const std::string& ll, long base) {
  if (base <= 0) return ll;
  std::string out;
  out.reserve(ll.size() + 256);
  bool inStr = false, inLineComment = false;
  for (size_t i = 0; i < ll.size(); ++i) {
    char c = ll[i];
    if (inLineComment) {
      if (c == '\n') inLineComment = false;
      out += c;
      continue;
    }
    if (inStr) {
      out += c;
      if (c == '\\') { if (i + 1 < ll.size()) out += ll[++i]; continue; }
      if (c == '"') inStr = false;
      continue;
    }
    if (c == ';') { inLineComment = true; out += c; continue; }
    if (c == '"') { inStr = true; out += c; continue; }
    if (c != '#') { out += c; continue; }
    size_t j = i + 1;
    if (j >= ll.size() || !isdigit((unsigned char)ll[j])) { out += c; continue; }
    long v = 0;
    size_t k = j;
    while (k < ll.size() && isdigit((unsigned char)ll[k])) {
      v = v * 10 + (ll[k] - '0');
      ++k;
    }
    out += '#';
    out += std::to_string(v + base);
    i = k - 1;
  }
  return out;
}

// rewrite every "!<digits>" token of the runtime IR to "!<digits+base>",
// quote- and comment-aware so ids inside strings/comments stay literal.
// Definitions and references shift together, so `!N = ... !N` distinct
// self-references and named lists (`!llvm.dbg.cu = !{!0}`) stay coherent.
static std::string shiftMetadataIds(const std::string& ll, long base) {
  if (base <= 0) return ll;
  std::string out;
  out.reserve(ll.size() + 256);
  bool inStr = false, inLineComment = false;
  for (size_t i = 0; i < ll.size(); ++i) {
    char c = ll[i];
    if (inLineComment) {
      if (c == '\n') inLineComment = false;
      out += c;
      continue;
    }
    if (inStr) {
      out += c;
      if (c == '\\') { if (i + 1 < ll.size()) out += ll[++i]; continue; }
      if (c == '"') inStr = false;
      continue;
    }
    if (c == ';') { inLineComment = true; out += c; continue; }
    if (c == '"') { inStr = true; out += c; continue; }
    if (c != '!') { out += c; continue; }
    size_t j = i + 1;
    if (j >= ll.size() || !isdigit((unsigned char)ll[j])) { out += c; continue; }
    long v = 0;
    size_t k = j;
    while (k < ll.size() && isdigit((unsigned char)ll[k])) {
      v = v * 10 + (ll[k] - '0');
      ++k;
    }
    out += '!';
    out += std::to_string(v + base);
    i = k - 1;
  }
  return out;
}

// collect every symbol name the user module DECLARES or DEFINES: the
// `@name` of each `declare`/`define` line up to its parameter list.  This
// is the ownership set for the combine stage — the runtime half drops its
// own `declare` for any of them (stripRuntimeHeader), so exactly one
// declaration of each shared symbol survives.  The historical
// @llvm.*-only variant left every NON-intrinsic shared symbol duplicated:
// an `extern fn fopen` in the user module met the runtime's clang-
// decorated `declare @fopen`, and the backend aborted with "invalid
// redefinition of function 'fopen'".
static std::set<std::string> userDeclaredSymbols(const std::string& ll) {
  std::set<std::string> s;
  std::istringstream in(ll);
  std::string line;
  while (std::getline(in, line)) {
    size_t a = line.find_first_not_of(" \t");
    if (a == std::string::npos) continue;
    bool isDeclare = line.compare(a, 8, "declare ") == 0;
    bool isDefine = !isDeclare && line.compare(a, 7, "define ") == 0;
    if (!isDeclare && !isDefine) continue;
    // the FIRST '@' of a declare/define line is the symbol itself (no
    // textual type or attribute before the name contains '@')
    size_t at = line.find('@', a);
    if (at == std::string::npos) continue;
    size_t e = line.find('(', at);
    if (e == std::string::npos) continue;
    s.insert(line.substr(at + 1, e - at - 1));
  }
  return s;
}

// strip declares that the runtime defines (frt_*), and the external
// __frt_env_threads placeholder — after concat the runtime part defines them.
static std::string stripUserRtDecls(const std::string& ll) {
  std::istringstream in(ll);
  std::ostringstream out;
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("declare ", 0) == 0 && line.find("@frt_") != std::string::npos)
      continue;
    if (line.rfind("@__frt_env_threads = external global i32", 0) == 0)
      continue;
    out << line << "\n";
  }
  return out.str();
}

// ---------------- diagnostics printing (rustc-style) -----------------------
//   error[F0214]: division by zero
//    --> prog.fsht:5:20
//     |
//   5 |     let r: i64 = x / 0;
//     |                    ^
//     |
//     = help: <text after " — " in the message>
// Colour: only when stderr is a tty (or CLICOLOR_FORCE); NO_COLOR disables.
static std::string paint(const char* sgr, const std::string& s) {
  // CLICOLOR_FORCE=0 is NOT a force (the historical check treated any
  // non-null value as one, so CLICOLOR_FORCE=0 overrode NO_COLOR and
  // colourised redirected stderr — breaking greps anchored at column 0).
  static const bool on = [] {
    const char* f = getenv("CLICOLOR_FORCE");
    if (f && *f && strcmp(f, "0") != 0) return true;
    return !getenv("NO_COLOR") && isatty(2);
  }();
  return on ? std::string("\x1b[") + sgr + "m" + s + "\x1b[0m" : s;
}
static const std::vector<std::string>& srcLines(const std::string& f) {
  static std::map<std::string, std::vector<std::string>> cache;
  auto& v = cache[f];
  if (v.empty()) { std::ifstream in(f); for (std::string l; std::getline(in, l);) { if (!l.empty() && l.back() == '\r') l.pop_back(); v.push_back(l); } }
  return v;
}
static std::string detab(const std::string& s) { std::string o; for (char c : s) o += c == '\t' ? "    " : std::string(1, c); return o; }
static size_t cols(const std::string& s) { size_t n = 0; for (unsigned char c : s) n += (c & 0xC0) != 0x80; return n; }  // display columns (UTF-8 aware)

// `penstock --explain <ID|slug>`: registry entry plus docs/errors/<ID>.md, found in the
// source tree (<root>/docs/errors) or an install (<prefix>/share/penstock/errors).
static int explainCode(const std::string& key) {
  const CodeInfo* c = findCode(key);
  if (!c) { fprintf(stderr, "penstock: unknown diagnostic '%s' (IDs look like F0402; slugs like arith-div-runtime)\n", key.c_str()); return 1; }
  for (const std::string& dir : {exeDir() + "/../docs/errors", exeDir() + "/../share/penstock/errors"})
    if (std::ifstream in{dir + "/" + c->id + ".md"}) { std::ostringstream o; o << in.rdbuf(); fputs(o.str().c_str(), stdout); return 0; }
  printf("%s (%s): %s\n\nNo extended explanation has been written for this diagnostic yet.\n", c->id, c->slug, c->title);
  return 0;
}

static void printDiags() {
  int nerr = 0, nwarn = 0;
  for (auto& d : g_diags) {
    const bool err = d.sev == Diag::Error, warn = d.sev == Diag::Warning;
    nerr += err; nwarn += warn;
    const char* sgr = err ? "1;31" : warn ? "1;33" : "1;32";
    // headline = text up to the first " — " or newline; the rest is the help/note body
    static const std::string kDash = " \xe2\x80\x94 ";
    size_t cut = std::min(d.msg.find(kDash), d.msg.find('\n'));
    std::string head = d.msg.substr(0, cut), body = cut == std::string::npos ? "" : d.msg.substr(cut + (d.msg[cut] == '\n' ? 1 : kDash.size()));
    fprintf(stderr, "%s%s\n", paint(sgr, std::string(err ? "error" : warn ? "warning" : "note") + "[" + d.code + "]").c_str(), paint("1", ": " + head).c_str());

    const size_t w = std::to_string(std::max(d.line, 1)).size();
    const std::string pad(w + 1, ' '), bar = paint("1;34", "|");
    bool snip = false;
    if (!d.file.empty()) {
      fprintf(stderr, "%s%s %s%s%s\n", std::string(w, ' ').c_str(), paint("1;34", "-->").c_str(), d.file.c_str(), d.line > 0 ? (":" + std::to_string(d.line)).c_str() : "", d.col > 0 ? (":" + std::to_string(d.col)).c_str() : "");
      // snippet + underline; optimisation remarks (N-*) stay compact so they don't flood the output
      auto& src = srcLines(d.file);
      const CodeInfo* ci = findCode(d.code);
      if (!(ci && ci->remark) && d.line > 0 && (size_t)d.line <= src.size()) {
        snip = true;
        const std::string& ln = src[d.line - 1];
        fprintf(stderr, "%s%s\n%s %s %s\n", pad.c_str(), bar.c_str(), paint("1;34", std::to_string(d.line)).c_str(), bar.c_str(), detab(ln).c_str());
        if (d.col > 0) {
          size_t i = std::min((size_t)d.col - 1, ln.size()), j = i;
          auto id = [](unsigned char c) { return isalnum(c) || c == '_' || c == '@' || c >= 0x80; };
          if (j < ln.size() && id(ln[j])) while (j < ln.size() && id(ln[j])) ++j; else j = std::min(i + 1, ln.size());
          fprintf(stderr, "%s%s %s%s\n", pad.c_str(), bar.c_str(), std::string(cols(detab(ln.substr(0, i))), ' ').c_str(), paint(sgr, std::string(std::max<size_t>(cols(detab(ln.substr(i, j - i))), 1), '^')).c_str());
        }
      }
    }
    if (!body.empty()) {   // first body line after the label, the rest aligned under it
      if (snip) fprintf(stderr, "%s%s\n", pad.c_str(), bar.c_str());
      std::istringstream in(body); std::string l;
      for (bool first = true; std::getline(in, l); first = false)
        fprintf(stderr, "%s%s %s\n", pad.c_str(), first ? paint("1;34", "=").c_str() : " ", (first ? paint("1", d.sev == Diag::Note ? "note:" : "help:") + " " + l : "      " + l).c_str());
    }
    fputc('\n', stderr);
  }
  auto n = [](int k, const char* w) { return std::to_string(k) + " " + w + (k == 1 ? "" : "s"); };
  const std::string warns = nwarn ? n(nwarn, "warning") + " emitted" : "";
  if (nerr) fprintf(stderr, "%s: aborting due to %s%s\n", paint("1;31", "error").c_str(), n(nerr, "previous error").c_str(), nwarn ? ("; " + warns).c_str() : "");
  else if (nwarn) fprintf(stderr, "%s: %s\n", paint("1;33", "warning").c_str(), warns.c_str());
}

// Create a directory and any missing parents. This is used only for the
// compiler's private scratch/cache directory; files are not shared between
// users and the cache is not part of the installed read-only payload.
static void makeDirs(const std::string& path) {
  if (path.empty()) return;
  size_t begin = path[0] == '/' ? 1 : 0;
  for (size_t i = begin; i <= path.size(); ++i) {
    if (i != path.size() && path[i] != '/') continue;
    if (i == 0) continue;
    std::string part = path.substr(0, i);
    if (part.empty()) continue;
    if (mkdir(part.c_str(), 0700) != 0 && errno != EEXIST) {
      // A later write will produce the concrete diagnostic if this prevents
      // creation; don't fail merely because an intermediate already exists.
    }
  }
}

static bool readableFile(const std::string& path) {
  return access(path.c_str(), R_OK) == 0;
}

// Development builds keep their cache in <checkout>/build, as before.
// Installed builds instead use a user-writable per-user cache and resolve
// the immutable runtime source from <prefix>/share/penstock/runtime.
static std::string cacheDirectory() {
  static std::string d;
  if (!d.empty()) return d;

  const char* overrideDir = getenv("PENSTOCK_CACHE_DIR");
  if (overrideDir && *overrideDir) {
    d = overrideDir;
  } else if (readableFile(exeDir() + "/../runtime/frt_rt.c")) {
    d = exeDir() + "/../build";
  } else {
    const char* xdg = getenv("XDG_CACHE_HOME");
    const char* home = getenv("HOME");
    const char* tmp = getenv("TMPDIR");
    if (xdg && *xdg) d = std::string(xdg) + "/penstock";
    else if (home && *home) d = std::string(home) + "/.cache/penstock";
    else d = std::string((tmp && *tmp) ? tmp : "/tmp") +
             "/penstock-" + std::to_string((unsigned long)getuid());
  }
  makeDirs(d);
  return d;
}

static std::string runtimeSourcePath() {
  // Source checkout / build-tree layout.
  std::string dev = exeDir() + "/../runtime/frt_rt.c";
  if (readableFile(dev)) return dev;

  // Installed layout. CMake embeds a relative GNUInstallDirs location by
  // default, so a normal prefix relocation remains supported.
#ifdef PENSTOCK_INSTALL_DATADIR
  std::string dataDir = PENSTOCK_INSTALL_DATADIR;
  std::string base = (!dataDir.empty() && dataDir[0] == '/')
      ? dataDir : exeDir() + "/../" + dataDir;
  std::string installed = base + "/runtime/frt_rt.c";
  if (readableFile(installed)) return installed;
#endif
  // Keep the standard layout as a useful fallback for non-CMake/manual builds.
  std::string fallback = exeDir() + "/../share/penstock/runtime/frt_rt.c";
  if (readableFile(fallback)) return fallback;
  return dev;
}

// scratch dir for driver-owned temp files (target probes, merged profdata)
static std::string scratchDir() {
  return cacheDirectory();
}

// §11.2: turn --llvm-pgo-use=<profraw|dir|comma-list|profdata> into a
// .profdata path, merging raw profiles with llvm-profdata on the way —
// the documented Clang workflow.  Returns "" (with a diagnostic) when
// the tool is unavailable; passing an already-merged .profdata never
// needs the tool.
static std::string resolveLlvmPgoUse(const std::string& llvmRoot,
                                    const std::string& scratch) {
  std::string in = g_opts.llvmPgoUse;
  struct stat st;
  if (in.size() >= 8 && in.substr(in.size() - 8) == ".profdata" &&
      stat(in.c_str(), &st) == 0)
    return in;   // already merged

  // gather .profraw inputs: single file, comma list, or directory
  std::vector<std::string> raws;
  auto addEntry = [&](const std::string& e) {
    if (e.empty()) return;
    if (stat(e.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      DIR* d = opendir(e.c_str());
      if (!d) return;
      while (dirent* de = readdir(d)) {
        std::string n = de->d_name;
        if (n.size() > 7 && n.substr(n.size() - 7) == ".profraw")
          raws.push_back(e + "/" + n);
      }
      closedir(d);
    } else {
      raws.push_back(e);
    }
  };
  size_t pos = 0;
  while (pos != std::string::npos) {
    size_t comma = in.find(',', pos);
    addEntry(in.substr(pos, comma == std::string::npos ? comma : comma - pos));
    pos = (comma == std::string::npos) ? std::string::npos : comma + 1;
  }
  raws.erase(std::remove_if(raws.begin(), raws.end(),
                            [](const std::string& r) {
                              return r.size() < 8 ||
                                     r.substr(r.size() - 7) != ".profraw";
                            }),
             raws.end());
  if (raws.empty()) {
    fprintf(stderr, "penstock: --llvm-pgo-use found no .profraw inputs in "
                    "'%s' (and it is not a .profdata file)\n", in.c_str());
    return "";
  }

  // locate llvm-profdata: --llvm-profdata > $LLVM_ROOT/bin > $PATH
  std::string tool = g_opts.llvmProfdata;
  if (tool.empty()) {
    const std::string bundled = llvmRoot + "/bin/llvm-profdata";
    tool = access(bundled.c_str(), X_OK) == 0
        ? bundled : findExecutable("llvm-profdata");
  }
  if (tool.empty()) {
    fprintf(stderr, "penstock: llvm-profdata not found — merge the .profraw "
                    "files yourself (llvm-profdata merge -output=x.profdata "
                    "...) and pass the .profdata, or point --llvm-profdata "
                    "at the tool\n");
    return "";
  }
  std::string out = scratch + "/pgo_" + std::to_string(getpid()) + ".profdata";
  std::vector<std::string> cmd{tool, "merge", "-output=" + out};
  cmd.insert(cmd.end(), raws.begin(), raws.end());
  if (runCmd(cmd, ChildStderr::MergeToStdout) != 0 ||
      stat(out.c_str(), &st) != 0) {
    fprintf(stderr, "penstock: llvm-profdata merge failed\n");
    return "";
  }
  fprintf(stderr, "penstock: merged %zu profile(s) into %s\n",
          raws.size(), out.c_str());
  return out;
}

int main(int argc, char** argv) {
  if (argc < 2) { fputs(USAGE, stderr); return 1; }

  // ------------------------------------------- Phase 3/4 subcommands
  // `penstock build|test|fmt|lint|run ...` — a file literally named like
  // a subcommand still compiles fine (`./build` or any path), because the
  // dispatch below only fires for a bare word that is NOT an existing file.
  std::vector<std::string> argList(argv, argv + argc);
  // Phase 3 (§6.2): set when a project manifest was loaded (build
  // subcommand or auto-detected penstock.toml) — drives the output name
  // derivation, library targets and the whole-program build cache
  bool manifestLoaded = false;
  {
    std::string a1 = argList[1];
    struct stat st;
    // only a REGULAR file named like a subcommand suppresses dispatch
    // (the source tree's build/ directory must not shadow `penstock build`)
    bool isFile = stat(a1.c_str(), &st) == 0 && S_ISREG(st.st_mode);
    if (!isFile && (a1 == "build" || a1 == "test" || a1 == "fmt" ||
                    a1 == "lint" || a1 == "run")) {
      if (a1 == "fmt") {
        // ---- fmt: source formatter (report §10.2)
        bool check = false;
        std::string file;
        for (size_t i = 2; i < argList.size(); ++i) {
          const std::string& a = argList[i];
          if (a == "--check") { check = true; continue; }
          if (!a.empty() && a[0] == '-') {
            fprintf(stderr, "penstock fmt: unknown flag %s\n", a.c_str());
            return 1;
          }
          file = a;
        }
        if (file.empty()) {
          fprintf(stderr, "usage: penstock fmt [--check] <file.fsht>\n");
          return 1;
        }
        return formatSourceFile(file, check) ? 0 : 1;
      }
      if (a1 == "test") {
        // ---- test: run @test fns through the generated harness (§10.3).
        // Remaining flags + files are handled by the normal loop below.
        g_opts.testMode = true;
        g_opts.output = "penstock_test";
        argList.erase(argList.begin() + 1);
      } else if (a1 == "lint") {
        // ---- lint: diagnostics-only run (§10.2)
        g_opts.lintMode = true;
        argList.erase(argList.begin() + 1);
      } else if (a1 == "run") {
        // ---- run: compile then execute
        g_opts.run = true;
        argList.erase(argList.begin() + 1);
      } else if (a1 == "build") {
        // ---- build: project manifest (§6.2).  The manifest owns the
        // input list; any remaining arguments must be flags.
        std::string dir = ".";
        for (size_t i = 2; i < argList.size(); ++i) {
          const std::string& a = argList[i];
          if (a == "--force") { g_opts.forceRebuild = true; continue; }
          if (!a.empty() && a[0] == '-') continue;   // flags parsed below
          if (dir == ".") { dir = a; argList.erase(argList.begin() + i); --i; }
          else {
            fprintf(stderr, "penstock build: unexpected argument '%s' "
                            "(only one project directory)\n", a.c_str());
            return 1;
          }
        }
        std::string manifest = dir == "." ? "penstock.toml"
                                          : dir + "/penstock.toml";
        if (!loadProjectManifest(manifest)) {
          printDiags();
          return 1;
        }
        manifestLoaded = true;
        argList.erase(argList.begin() + 1);   // drop the subcommand
      }
    }
  }

  for (size_t i = 1; i < argList.size(); ++i) {
    const std::string& a = argList[i];
    if (a == "--version") {
      printf("Penstock %s\n", FRESHET_VERSION);
      return 0;
    }
    if (a == "-h" || a == "--help") { fputs(USAGE, stderr); return 0; }
    if (a == "--explain") {
      if (i + 1 >= argList.size()) { fprintf(stderr, "usage: penstock --explain <ID|slug>   (e.g. F0402)\n"); return 1; }
      return explainCode(argList[i + 1]);
    }
    if (a.rfind("-o", 0) == 0 && a.size() > 2 && a[2] != '=') {
      g_opts.output = a.substr(2);
      continue;
    }
    if (a == "-o" && i + 1 < argList.size()) { g_opts.output = argList[++i]; continue; }
    if (a == "-S") { g_opts.irOut = "a.ll"; g_opts.emitObj = false; continue; }
    if (a == "-c") { g_opts.emitObj = true; continue; }
    if (a.rfind("-O", 0) == 0 && a.size() == 3 && isdigit(a[2]) && a[2] <= '4') {
      g_opts.optLevel = a[2] - '0';
      continue;
    }
    if (a.rfind("-march=", 0) == 0) { g_opts.march = a.substr(7); continue; }
    // --march-levels=l1,l2,... — one artefact, many machines: the
    // parfor chunk fns (hot kernels) are emitted once per ISA rung and
    // dispatched through an ifunc resolver backed by the runtime's CPUID
    // ladder probe.  Entries must be strictly ascending on the ladder
    // x86-64 < x86-64-v2 < x86-64-v3 < x86-64-v4; validated (and the
    // x86-ness of the target checked) after the target probe resolves.
    if (a.rfind("--march-levels=", 0) == 0) {
      std::string spec = a.substr(15);
      g_opts.marchLevels.clear();
      std::stringstream ss(spec);
      std::string item;
      while (std::getline(ss, item, ','))
        if (!item.empty()) g_opts.marchLevels.push_back(item);
      continue;
    }
    if (a == "--keep-ir") { g_opts.keepIr = true; continue; }
    if (a.rfind("--ir-out=", 0) == 0) { g_opts.irOut = a.substr(9); continue; }
    if (a == "--run") { g_opts.run = true; continue; }
    if (a.rfind("--threads=", 0) == 0) {
      g_opts.threads = atoi(a.c_str() + 10);
      continue;
    }
    if (a.rfind("--evo-budget=", 0) == 0) {
      g_opts.evoBudgetSec = atoi(a.c_str() + 13);
      if (g_opts.evoBudgetSec < 1) g_opts.evoBudgetSec = 1;
      continue;
    }
    if (a.rfind("--evo-seed=", 0) == 0) {
      g_opts.evoSeed = (unsigned)strtoul(a.c_str() + 11, nullptr, 10);
      continue;
    }
    if (a.rfind("--superopt-budget=", 0) == 0) {
      g_opts.superoptBudgetSec = atoi(a.c_str() + 18);
      if (g_opts.superoptBudgetSec < 1) g_opts.superoptBudgetSec = 1;
      continue;
    }
    if (a == "--no-superopt") { g_opts.noSuperopt = true; continue; }
    if (a == "--no-precompute") { g_opts.noPrecompute = true; continue; }
    if (a == "--evo-runtime-tune") { g_opts.evoRuntimeTune = true; continue; }
    if (a == "--report") { g_opts.report = true; continue; }
    if (a == "--profile") { g_opts.profile = true; continue; }
    if (a.rfind("--use-profile=", 0) == 0) {
      g_opts.useProfile = a.substr(14);
      continue;
    }
    if (a.rfind("--soa=", 0) == 0) {
      std::string mode = a.substr(6);
      g_opts.soaAuto = (mode == "auto");
      // optimisation-audit §6.11: AoSoA is advisory — the frequency-
      // weighted layout comparison is reported, the code is not
      // transformed (a full AoSoA lowering needs new runtime types)
      g_opts.soaAosoa = (mode == "aosoa");
      continue;
    }
    if (a == "--no-loop-opts") { g_opts.noLoopOpts = true; continue; }
    // One deliberately conservative umbrella profile.  Every source-level
    // transform below retains its own legality/profitability checks; this
    // option only opts the build into considering those transforms.  It
    // does NOT enable fast-math, disable bounds checks, force-vectorise
    // unprofitable loops, or opt into the experimental runtime tuner.
    // As with the individual options, parsing is left-to-right, so a later
    // --no-* flag remains an effective per-pass differential hatch.
    if (a == "--aggressive") {
      g_opts.noLoopOpts = false;
      g_opts.soaAuto = true;
      g_opts.licmOn = true;
      g_opts.laneExtractOn = true;
      g_opts.revectoriseOn = true;
      g_opts.partialUnrollOn = true;
      g_opts.peelOn = true;
      g_opts.interchangeOn = true;
      g_opts.tileOn = true;
      g_opts.distributeOn = true;
      g_opts.unrollJamOn = true;
      g_opts.memReuseOn = true;
      g_opts.movMinOn = true;
      g_opts.batchOpsOn = true;
      g_opts.vectorPlanOn = true;
      g_opts.smtInterleaveOn = true;
      g_opts.sumRedOn = true;
      g_opts.basecaseOn = true;
      g_opts.bceOn = true;
      continue;
    }
    // ---- optimisation-audit integration: Phase C/D pass flags (opt-in,
    // each with a --no-* escape hatch for differential testing §10.2)
    if (a == "--licm")               { g_opts.licmOn = true; continue; }
    if (a == "--no-licm")            { g_opts.licmOn = false; continue; }
    if (a == "--lane-extract")       { g_opts.laneExtractOn = true; continue; }
    if (a == "--no-lane-extract")    { g_opts.laneExtractOn = false; continue; }
    if (a == "--revectorise")        { g_opts.revectoriseOn = true; continue; }
    if (a == "--no-revectorise")     { g_opts.revectoriseOn = false; continue; }
    if (a == "--partial-unroll")     { g_opts.partialUnrollOn = true; continue; }
    if (a == "--no-partial-unroll")  { g_opts.partialUnrollOn = false; continue; }
    if (a == "--peel")               { g_opts.peelOn = true; continue; }
    if (a == "--no-peel")            { g_opts.peelOn = false; continue; }
    if (a == "--interchange")        { g_opts.interchangeOn = true; continue; }
    if (a == "--no-interchange")     { g_opts.interchangeOn = false; continue; }
    if (a.rfind("--tile=", 0) == 0) {
      // --tile=I[,J]  (either may be 0 = choose from the target profile)
      std::string v = a.substr(7);
      g_opts.tileOn = true;
      size_t c = v.find(',');
      g_opts.tileI = atoi(v.substr(0, c == std::string::npos ? v.size() : c).c_str());
      if (c != std::string::npos) g_opts.tileJ = atoi(v.substr(c + 1).c_str());
      continue;
    }
    if (a == "--tile")               { g_opts.tileOn = true; continue; }
    if (a == "--no-tile")            { g_opts.tileOn = false; continue; }
    if (a == "--distribute")         { g_opts.distributeOn = true; continue; }
    if (a == "--no-distribute")      { g_opts.distributeOn = false; continue; }
    if (a == "--unroll-and-jam")     { g_opts.unrollJamOn = true; continue; }
    if (a == "--no-unroll-and-jam")  { g_opts.unrollJamOn = false; continue; }
    if (a == "--parfor-advisor")     { g_opts.parforAdvisorOn = true; continue; }
    // ---- mem & vectorisation stage (opt-in, --no-* differential hatches)
    if (a == "--mem-stage")          { g_opts.memReuseOn = true;
                                       g_opts.movMinOn = true;
                                       g_opts.batchOpsOn = true; continue; }
    if (a == "--no-mem-stage")       { g_opts.memReuseOn = false;
                                       g_opts.movMinOn = false;
                                       g_opts.batchOpsOn = false; continue; }
    if (a == "--mem-reuse")          { g_opts.memReuseOn = true; continue; }
    if (a == "--no-mem-reuse")       { g_opts.memReuseOn = false; continue; }
    if (a == "--mov-minimize")       { g_opts.movMinOn = true; continue; }
    if (a == "--no-mov-minimize")    { g_opts.movMinOn = false; continue; }
    if (a == "--batch-ops")          { g_opts.batchOpsOn = true; continue; }
    if (a == "--no-batch-ops")       { g_opts.batchOpsOn = false; continue; }
    if (a == "--vector-plan")        { g_opts.vectorPlanOn = true; continue; }
    if (a == "--no-vector-plan")     { g_opts.vectorPlanOn = false; continue; }
    if (a == "--smt-interleave")     { g_opts.smtInterleaveOn = true; continue; }
    if (a == "--no-smt-interleave")  { g_opts.smtInterleaveOn = false; continue; }
    // ---- goose-ported passes (bce / data stacks / sumred / basecase)
    if (a == "--bce")              { g_opts.bceOn = true; continue; }
    if (a == "--no-bce")           { g_opts.bceOn = false; continue; }
    if (a == "--bce-lines")        { g_opts.bceLinesOn = true; continue; }
    if (a == "--stacks")           { g_opts.dstkReportOn = true; continue; }
    if (a == "--sum-reduction")    { g_opts.sumRedOn = true; continue; }
    if (a == "--no-sum-reduction") { g_opts.sumRedOn = false; continue; }
    if (a == "--basecase")         { g_opts.basecaseOn = true; continue; }
    if (a == "--no-basecase")      { g_opts.basecaseOn = false; continue; }
    if (a.rfind("--proof-log=", 0) == 0) {
      g_opts.proofLogOn = true;
      g_opts.proofLogPath = a.substr(12);
      continue;
    }
    if (a == "--proof-log") { g_opts.proofLogOn = true; continue; }
    // §7.1: superoptimiser objective
    if (a.rfind("--superopt-objective=", 0) == 0) {
      std::string v = a.substr(21);
      if (v != "latency" && v != "size" && v != "balanced") {
        fprintf(stderr, "penstock: unknown --superopt-objective '%s' "
                        "(latency|size|balanced)\n", v.c_str());
        return 1;
      }
      g_opts.superoptObjective = v;
      continue;
    }
    // §8: target profile overrides for the shared profitability model
    if (a.rfind("--target-cache-line=", 0) == 0) {
      g_opts.targetCacheLine = atoi(a.c_str() + 20);
      continue;
    }
    if (a.rfind("--target-l1=", 0) == 0) {
      g_opts.targetL1 = atoi(a.c_str() + 12);
      continue;
    }
    if (a.rfind("--target-l2=", 0) == 0) {
      g_opts.targetL2 = atoi(a.c_str() + 12);
      continue;
    }
    if (a.rfind("--target-vector-width=", 0) == 0) {
      g_opts.targetVectorWidth = atoi(a.c_str() + 22);
      continue;
    }
    // ---- report §7: performance-diagnostics policy (warn-first default)
    if (a == "--strict-performance") { g_opts.strictPerformance = true; continue; }
    // ---- report §8 Option A: strict FP is the default; --fast-math opts in
    if (a == "--fast-math") { g_opts.fastMathGlobal = true; continue; }
    // ---- report §4.1/§4.5: bounds-check policy for Span/array indexing
    if (a == "--checked") { g_opts.checked = true; continue; }
    if (a == "--no-bounds-check") { g_opts.noBoundsCheck = true; continue; }
    // ---- Stage A1: inlining policy
    if (a.rfind("--inline=", 0) == 0) {
      std::string v = a.substr(9);
      if (v == "default")      g_opts.inlinePolicy = InlinePolicy::Default;
      else if (v == "conservative")
        g_opts.inlinePolicy = InlinePolicy::Conservative;
      else if (v == "off")    g_opts.inlinePolicy = InlinePolicy::Off;
      else {
        fprintf(stderr, "penstock: unknown --inline= value '%s' "
                        "(default|conservative|off)\n", v.c_str());
        return 1;
      }
      continue;
    }
    // ---- Stage A2: optimisation observability loop
    if (a.rfind("--emit-combined-ir=", 0) == 0) {
      g_opts.emitCombinedIr = a.substr(19);
      continue;
    }
    if (a == "--emit-combined-ir") {
      g_opts.emitCombinedIr = "<auto>";  // resolved to <out>.combined.ll
      continue;
    }
    if (a == "--save-temps") { g_opts.saveTemps = true; g_opts.keepIr = true; continue; }
    if (a.rfind("--opt-remarks", 0) == 0) {
      g_opts.optRemarksEnabled = true;
      if (a.size() > 13 && a[13] == '=') g_opts.optRemarks = a.substr(14);
      else                              g_opts.optRemarks = "all";
      continue;
    }
    // ---- Stage A3: opt out of emitting combined IR on -S
    if (a == "--legacy-S") { g_opts.emitCombinedOnS = false; continue; }
    // ---- audit integration flags
    if (a.rfind("--runtime-opt=", 0) == 0) {
      int v = atoi(a.c_str() + 14);
      if (v < 0 || v > 3) {
        fprintf(stderr, "penstock: --runtime-opt must be 0..3\n");
        return 1;
      }
      g_opts.runtimeOpt = v;
      continue;
    }
    if (a == "--force-vectorize") { g_opts.forceVectorize = true; continue; }
    if (a.rfind("--veclib=", 0) == 0) {
      g_opts.veclib = a.substr(9);
      if (g_opts.veclib != "none" && g_opts.veclib != "libmvec") {
        fprintf(stderr, "penstock: unknown --veclib value '%s' (none|libmvec)\n",
                g_opts.veclib.c_str());
        return 1;
      }
      continue;
    }
    if (a == "--llvm-pgo-generate") { g_opts.llvmPgoGenerate = true; continue; }
    if (a.rfind("--llvm-pgo-use=", 0) == 0) {
      g_opts.llvmPgoUse = a.substr(15);
      continue;
    }
    if (a.rfind("--llvm-profdata=", 0) == 0) {
      g_opts.llvmProfdata = a.substr(16);
      continue;
    }
    if (a == "--emit-final-ir") { g_opts.emitFinalIr = "<auto>"; continue; }
    if (a.rfind("--emit-final-ir=", 0) == 0) {
      g_opts.emitFinalIr = a.substr(16);
      continue;
    }
    if (a == "--emit-c-header") { g_opts.emitCHeader = "<auto>"; continue; }
    if (a.rfind("--emit-c-header=", 0) == 0) {
      g_opts.emitCHeader = a.substr(16);
      continue;
    }
    if (a.rfind("--target=", 0) == 0) { g_opts.targetTriple = a.substr(9); continue; }
    if (a == "--portable") { g_opts.portable = true; continue; }
    if (a.rfind("-I", 0) == 0 && a.size() > 2) {
      g_opts.includeDirs.push_back(a.substr(2));
      continue;
    }
    // Phase 3c/4 new flags ---------------------------------------------
    if (a == "-g" || a == "--debug") { g_opts.debugInfo = true; continue; }
    if (a.rfind("--project=", 0) == 0) { g_opts.projectFile = a.substr(10); continue; }
    if (a.rfind("-", 0) == 0) {
      fprintf(stderr, "penstock: unknown option %s\n", a.c_str());
      return 1;
    }
    // Phase 3a (report §6.2): every .fsht argument is a module of this
    // compilation — the FIRST one is the entry module
    if (g_opts.input.empty()) { g_opts.input = a; continue; }
    g_opts.inputs.push_back(a);
  }
  // project manifest (explicit --project, or auto-detected penstock.toml
  // beside the entry file)
  {
    std::string manifest = g_opts.projectFile;
    if (manifest.empty() && !g_opts.input.empty()) {
      std::string d = g_opts.input;
      size_t s = d.find_last_of('/');
      d = (s == std::string::npos) ? "." : d.substr(0, s);
      std::string cand = d == "." ? "penstock.toml" : d + "/penstock.toml";
      struct stat st;
      if (stat(cand.c_str(), &st) == 0) manifest = cand;
    }
    if (!manifest.empty()) {
      // an explicit --project replaces any CLI input list
      if (!g_opts.projectFile.empty()) { g_opts.inputs.clear(); g_opts.input.clear(); }
      if (loadProjectManifest(manifest)) manifestLoaded = true;
      else { printDiags(); return 1; }
    }
  }
  if (g_opts.inputs.empty() && g_opts.input.empty()) {
    fputs(USAGE, stderr); return 1;
  }
  // entry module first, then any extra CLI modules, then manifest modules
  if (!g_opts.input.empty()) g_opts.inputs.insert(g_opts.inputs.begin(), g_opts.input);
  // `build` without -o: output = <manifest dir>/<project name> (or the
  // entry-module stem when the manifest has no [project] name)
  if (manifestLoaded && g_opts.output == "a.out") {
    std::string stem = g_opts.projectName.empty() ? g_opts.inputs[0]
                                                  : g_opts.projectName;
    size_t s = stem.find_last_of('/');
    if (s != std::string::npos) stem = stem.substr(s + 1);
    if (g_opts.projectTarget == "static-lib") stem = "lib" + stem + ".a";
    else if (g_opts.projectTarget == "shared-lib") stem = stem + ".so";
    g_opts.output = stem;   // relative — resolved below against projectDir
    if (!g_opts.projectDir.empty() && g_opts.projectDir != ".")
      g_opts.output = g_opts.projectDir + "/" + stem;
  }
  g_opts.input = g_opts.inputs[0];
  // project library targets: build as an object first, then archive /
  // shared-link (the pipeline below sees emitObj semantics)
  bool libTarget = manifestLoaded && (g_opts.projectTarget == "static-lib" ||
                                      g_opts.projectTarget == "shared-lib");
  std::string libOut = g_opts.output;
  if (libTarget) {
    g_opts.emitObj = true;
    g_opts.output = g_opts.output + ".o";
    // fsht tooling (registry 07.04.01): a library target's C consumers get
    // the header automatically — the "automatic" of automatic C header
    // generation.  --emit-c-header=<f> still overrides the name.
    if (g_opts.emitCHeader.empty()) g_opts.emitCHeader = "<auto>";
  }
  if (g_opts.irOut == "a.ll" && g_opts.output != "a.out")
    g_opts.irOut = g_opts.output;  // -S -o f.ll

  // Locate the backend toolchain.  Precedence:
  //   1. $LLVM_ROOT — explicit override, always wins
  //   2. PENSTOCK_DEFAULT_LLVM_ROOT — the backend CMake resolved (and
  //      smoke-tested) when building this binary; also the toolchain the
  //      prewarmed build/frt_rt_<N>.ll cache belongs to
  //   3. autodetect — tools/llvmNN beside the compiler or a system
  //      prefix /usr/lib/llvm-NN, newest supported first (23 .. 19)
  std::string llvmRoot = getenv("LLVM_ROOT") ? getenv("LLVM_ROOT") : "";
  struct stat tst;
  bool found = false;
  if (!llvmRoot.empty() && stat((llvmRoot + "/bin/clang").c_str(), &tst) == 0)
    found = true;
#ifdef PENSTOCK_DEFAULT_LLVM_ROOT
  if (!found) {
    llvmRoot = PENSTOCK_DEFAULT_LLVM_ROOT;
    if (stat((llvmRoot + "/bin/clang").c_str(), &tst) == 0)
      found = true;
  }
#endif
  if (!found) {
    static const int kMajors[] = {23, 22, 21, 20, 19};
    for (int maj : kMajors) {
      std::string m = std::to_string(maj);
      const std::string cands[] = {
        exeDir() + "/../../tools/llvm" + m + "/usr/lib/llvm-" + m,
        "/usr/lib/llvm-" + m,
      };
      for (auto& fb : cands)
        if (stat((fb + "/bin/clang").c_str(), &tst) == 0) {
          llvmRoot = fb; found = true; break;
        }
      if (found) break;
    }
  }
  if (!found) {
#ifdef PENSTOCK_DEFAULT_LLVM_ROOT
    fprintf(stderr, "penstock: the backend this penstock was built against\n"
                    "  " PENSTOCK_DEFAULT_LLVM_ROOT "\n"
                    "is missing bin/clang, and no supported LLVM (19-23) was "
                    "found either;\nset LLVM_ROOT to an install prefix with "
                    "bin/clang\n");
#else
    fprintf(stderr, "penstock: no supported LLVM toolchain found (19-23); "
                    "set LLVM_ROOT to an install prefix with bin/clang\n");
#endif
    return 1;
  }
  std::string clang = llvmRoot + "/bin/clang";

  // resolve backend version once: cache key + report description
  std::string llvmMajor, llvmVer;
  {
    std::string versionText;
    if (captureCmd({clang, "--version"}, versionText) == 0) {
      std::istringstream lines(versionText);
      std::string line;
      while (std::getline(lines, line)) {
        const size_t p = line.find("clang version ");
        if (p == std::string::npos) continue;
        const std::string rest = line.substr(p + 14);
        const size_t e = rest.find_first_not_of("0123456789.");
        llvmVer = rest.substr(0, e == std::string::npos ? rest.size() : e);
        const size_t dot = llvmVer.find('.');
        llvmMajor = llvmVer.substr(0, dot == std::string::npos ? llvmVer.size() : dot);
        break;
      }
    }
  }
  g_backend = "LLVM " + (llvmVer.empty() ? "<unknown>" : llvmVer) + " (" + llvmRoot + ")";
  // backend-matrix spellings (common.h llvmFminBase/llvmFmaxBase): corrected
  // the historical belief that LLVM 20+ renamed llvm.minnum —
  // the intrinsic is llvm.minnum/llvm.maxnum on the whole 19..23 matrix
  // (g_backendLlvmMajor stays scraped for the runtime IR cache key and
  // the report); record the major before IRgen runs
  g_backendLlvmMajor = atoi(llvmMajor.c_str());

  // ---------------------------------------- 0.4 fsht-03:03 target matrix
  // registry 10.03.02 (ch. 25 §2/§6): the ratified five-target matrix.
  // Which targets the implementation DECLARES is implementer choice —
  // Penstock declares exactly these — and it MUST reject --target
  // values it cannot build with a driver diagnostic naming the
  // unsupported triple (F0009).  The tested-before-declared gate lives
  // in the standards repository's target-matrix workflow; a target
  // whose row is not green is not supported whatever the compiler
  // accepts.
  if (!g_opts.targetTriple.empty()) {
    const std::string& t = g_opts.targetTriple;
    auto starts = [&](const char* p) { return t.rfind(p, 0) == 0; };
    bool linuxX64 = (starts("x86_64") || starts("amd64")) &&
                    (t.find("linux") != std::string::npos ||
                     t.find("gnu") != std::string::npos);
    bool linuxArm = starts("aarch64") &&
                    (t.find("linux") != std::string::npos ||
                     t.find("gnu") != std::string::npos);
    bool winX64 = (starts("x86_64") || starts("amd64") || starts("x86-64")) &&
                  (t.find("windows") != std::string::npos ||
                   t.find("win32") != std::string::npos ||
                   t.find("mingw") != std::string::npos ||
                   t.find("msvc") != std::string::npos);
    bool wasi = t == "wasm32-wasi" ||
               (starts("wasm32-") &&
                t.find("wasi") != std::string::npos);
    bool wasmStandalone = starts("wasm32-unknown-unknown") ||
                           t == "wasm32";
    bool ok = linuxX64 || linuxArm || winX64 || wasi || wasmStandalone;
    if (!ok) {
      diag(Diag::Error, Code::UnsupportedTarget,
           "--target " + t + " is not a target this build declares — the "
           "ratified matrix (ch. 25 §2) is: x86_64/aarch64 linux, "
           "x86_64 windows, wasm32-wasi, wasm32-unknown-unknown.  A "
           "target whose row is not green is not supported (see the "
           "standards repository's target-matrix workflow)",
           "", 0, 0);
      printDiags();
      return 1;
    }
  }

  // --------------------------------------------- 0.5 §12 target config
  // Resolve the canonical triple + data layout by compiling an empty C
  // file with the backend clang and scraping the module header — the
  // strings stay exact for whatever LLVM build is in use instead of
  // being hard-coded guesses.  This runs for EVERY build:
  //   * --target=<triple> / --portable probe WITH `-target <want>` so
  //     the requested triple is normalised through the backend itself;
  //   * a native build probes WITHOUT -target and scrapes the backend's
  //     OWN default triple.  The historical hard-coded module header
  //     (x86_64-pc-linux-gnu, irgen.cpp) disagreed with toolchains that
  //     default to x86_64-unknown-linux-gnu (upstream LLVM builds) and
  //     made clang warn on every .ll ingest:
  //       warning: overriding the module target triple with
  //       x86_64-unknown-linux-gnu [-Woverride-module]
  // The IR module (irgen.cpp) and the backend invocation (appendTargetArgs)
  // then agree on ONE target by construction; -march alone could not
  // change front-end assumptions already baked into the module.
  {
    bool cross = !g_opts.targetTriple.empty() || g_opts.portable;
    std::string want = g_opts.portable ? "x86_64-pc-linux-gnu"
                                       : g_opts.targetTriple;
    std::string probe = scratchDir() + "/tgt_probe_" +
                        std::to_string(getpid()) + ".ll";
    std::vector<std::string> cmd{clang, "-S", "-emit-llvm", "-O0", "-g0",
                                 "-x", "c", "/dev/null"};
    if (cross) {
      cmd.push_back("-target");
      cmd.push_back(want);
    }
    cmd.push_back("-o");
    cmd.push_back(probe);
    std::string tr, dl;
    if (runCmd(cmd, ChildStderr::Discard) == 0) {
      std::string ll = readFile(probe);
      size_t t = ll.find("target triple = \"");
      if (t != std::string::npos) {
        size_t e = ll.find('"', t + 17);   // past the opening quote
        tr = ll.substr(t + 17, e - t - 17);
      }
      size_t d = ll.find("target datalayout = \"");
      if (d != std::string::npos) {
        size_t e = ll.find('"', d + 21);   // past the opening quote
        dl = ll.substr(d + 21, e - d - 21);
      }
      unlink(probe.c_str());
    } else {
      unlink(probe.c_str());
    }
    if (tr.empty() || dl.empty()) {
      // Emergency fallback only: the built-in native-host header pair
      // (irgen.cpp).  A broken backend (e.g. one built with an empty
      // baked-in default triple) also lands here — with a clear warning
      // instead of an obscure later codegen failure.
      fprintf(stderr, "penstock: warning: backend target probe failed; "
                      "keeping the built-in module header "
                      "(x86_64-pc-linux-gnu)\n");
    } else {
      g_targetTriple = tr;
      g_dataLayout = dl;
      // native builds stay silent: the scraped triple IS the backend
      // default, so there is nothing the user needs to confirm
      if (cross)
        fprintf(stderr, "penstock: target %s (data layout from backend)\n",
                tr.c_str());
    }
    if (g_opts.portable && g_opts.march == "native") g_opts.march = "x86-64";
    // validation: rung spellings, strict ascent, x86-ness of the
    // resolved target; the module-level march becomes the BASELINE rung
    // so every non-versioned function stays compatible with the weakest
    // machine the artefact targets.
    if (!g_opts.marchLevels.empty()) {
      static const std::map<std::string, int> ladder = {
        {"x86-64", 1}, {"x86-64-v2", 2}, {"x86-64-v3", 3}, {"x86-64-v4", 4},
      };
      int prev = 0;
      bool ok = true;
      for (auto& lvl : g_opts.marchLevels) {
        auto it = ladder.find(lvl);
        if (it == ladder.end()) {
          diag(Diag::Error, Code::UnsupportedTarget,
               "unknown --march-levels entry '" + lvl + "' — the ladder is "
               "x86-64, x86-64-v2, x86-64-v3 (AVX2+FMA), x86-64-v4 "
               "(AVX-512)", "", 0, 0);
          ok = false;
          break;
        }
        if (it->second <= prev) {
          diag(Diag::Error, Code::UnsupportedTarget,
               "--march-levels must be strictly ascending on the ladder "
               "(got '" + lvl + "' after a higher/equal rung)", "", 0, 0);
          ok = false;
          break;
        }
        prev = it->second;
      }
      bool x86 = g_targetTriple.rfind("x86_64", 0) == 0 ||
                 g_targetTriple.rfind("x86-64", 0) == 0 ||
                 g_targetTriple.find("amd64") != std::string::npos;
      if (!x86) {
        diag(Diag::Error, Code::UnsupportedTarget,
             "--march-levels is an x86-64 facility (CPUID dispatch); target "
             "is '" + g_targetTriple + "'", "", 0, 0);
        ok = false;
      }
      if (!ok) { printDiags(); return 1; }
      g_opts.march = g_opts.marchLevels.front();
    }
  }

  // --------------------------------------------- 0.6 §11.2 LLVM IR PGO
  // Resolve --llvm-pgo-use into a .profdata path: raw .profraw inputs (or
  // a directory / comma-separated list) are merged with llvm-profdata
  // first, exactly the workflow the Clang user manual documents
  // (-fprofile-generate -> run -> llvm-profdata merge -> -fprofile-use).
  if (!g_opts.llvmPgoUse.empty()) {
    g_opts.llvmPgoUse = resolveLlvmPgoUse(llvmRoot, scratchDir());
    if (g_opts.llvmPgoUse.empty()) return 1;   // diagnostic already printed
  }
  if (g_opts.llvmPgoGenerate) {
    fprintf(stderr, "penstock: LLVM IR PGO training build — run the binary "
                    "with LLVM_PROFILE_FILE=<name>.profraw, then rebuild "
                    "with --llvm-pgo-use=<name>.profraw\n");
  }

  // ---------------------------------------------------------- 1. modules
  // Phase 3a (report §6.1/§6.2): preprocess + parse every input file,
  // resolve `import`s transitively (cycle-checked) and merge everything
  // into ONE program whose decls carry their originating module tags.
  std::vector<std::string> linkLibs;
  for (auto& l : g_opts.projectLinkLibs)
    if (std::find(linkLibs.begin(), linkLibs.end(), l) == linkLibs.end())
      linkLibs.push_back(l);
  Program* prog = loadProgramWithInputs(g_opts.inputs, linkLibs);
  if (!prog || errorCount()) { printDiags(); return 1; }

  // Phase 3 (§6.2) dependency tracking: project builds are cached at the
  // whole-program level — the key covers the compiler version, the build
  // flags and the CONTENT of every module in the import closure, so any
  // change anywhere rebuilds (and only then).  `--force` overrides.
  uint64_t buildKey = 0;
  std::string cachePath;
  if (manifestLoaded && !g_opts.forceRebuild && !g_opts.testMode) {
    std::set<std::string> srcFiles;
    for (auto* f : prog->fns) if (!f->loc.file.empty()) srcFiles.insert(f->loc.file);
    for (auto* s : prog->structs) if (!s->loc.file.empty()) srcFiles.insert(s->loc.file);
    for (auto* e : prog->enums) if (!e->loc.file.empty()) srcFiles.insert(e->loc.file);
    for (auto* g : prog->globals) if (!g->loc.file.empty()) srcFiles.insert(g->loc.file);
    std::string key = std::string("penstock|") + FRESHET_VERSION +
                      "|O" + std::to_string(g_opts.optLevel) +
                      "|m=" + g_opts.march +
                      (g_opts.marchLevels.empty() ? "" : "|lv=" +
                       [&]{ std::string s; for (auto& l : g_opts.marchLevels)
                              s += (s.empty() ? "" : ",") + l; return s; }()) +
                      "|t=" + g_targetTriple +   // §12: --target switch = rebuild
                      "|out=" + g_opts.output +
                      (g_opts.debugInfo ? "|g" : "") +
                      (g_opts.fastMathGlobal ? "|fm" : "") +
                      (g_opts.strictPerformance ? "|sp" : "");
    for (auto& f : srcFiles)
      key += "|" + f + ":" + std::to_string(hashName(readFile(f)));
    buildKey = hashName(key);
    cachePath = g_opts.output + ".pbcache";
    struct stat cst;
    if (stat(g_opts.output.c_str(), &cst) == 0 &&
        stat(cachePath.c_str(), &cst) == 0) {
      std::string cached = readFile(cachePath);
      if (!cached.empty() && cached == std::to_string(buildKey)) {
        fprintf(stderr, "penstock: %s is up to date (%zu module(s), --force "
                        "to rebuild)\n", g_opts.output.c_str(), srcFiles.size());
        return 0;
      }
    }
  }

  // Phase 4 (report §10.3): `penstock test` — replace main with the
  // generated @test harness BEFORE sema so it type-checks like user code
  if (g_opts.testMode) {
    if (!synthesizeTestMain(prog)) { printDiags(); return 1; }
  }

  // ---------------------------------------------------------- 2.5 soa=auto
  // Pre-sema AST transform: rewrites *S arrays that F0408 would flag
  // into soa(S) planes. Must run before sema binds struct names.
  // --soa=aosoa runs the same analysis but stays ADVISORY (§6.11).
  if (g_opts.soaAuto || g_opts.soaAosoa) applySoaAutoTransform(prog);

  // ---------------------------------------------------------- 3. sema
  if (!semaProgram(prog) || errorCount()) { printDiags(); return 1; }

  // ---------------------------------------------------------- 4. checks
  runStrictChecks(prog);
  runParforChecks(prog);
  runOwnershipAnalysis(prog);
  // fsht-03:02: the borrow discipline (F0310/F0311) — after the ownership
  // state machine, over the same typed AST
  runBorrowAnalysis(prog);

  // fsht tooling (registry 07.04.01): --emit-c-header / automatic header
  // for library targets.  Emitted from the post-checks, pre-transform
  // AST — the header describes the SOURCE surface, not the optimiser's
  // rewrite of it.
  if (!g_opts.emitCHeader.empty() && !errorCount()) {
    std::string headerPath = g_opts.emitCHeader;
    if (headerPath == "<auto>") {
      std::string stem = g_opts.inputs.empty() ? "out" : g_opts.inputs[0];
      size_t slash = stem.find_last_of("/");
      if (slash != std::string::npos) stem = stem.substr(slash + 1);
      if (stem.size() > 5 && stem.compare(stem.size() - 5, 5, ".fsht") == 0)
        stem = stem.substr(0, stem.size() - 5);
      headerPath = stem + ".h";
    }
    if (emitCHeader(prog, headerPath)) {
      fprintf(stderr, "penstock: wrote C header %s\n", headerPath.c_str());
    } else {
      fprintf(stderr, "penstock: warning: could not write C header %s\n",
              headerPath.c_str());
    }
  }

  // ------------------------------------ 4.5 R4 loop optimisation passes
  // Post-sema, post-checks, pre-irgen AST transforms.  Enabled at -O2+;
  // skipped on --profile builds so instrumented profiles are measured
  // on the same structure that gets optimised in the --use-profile build.
  //
  // Pipeline order follows the optimisation-audit §9 table:
  //   (1-2) typed AST normalisation + typed constant folding — exact
  //         bit-vector literals feed every later analysis;
  //   (3-4) effect summaries + alias/footprints — computed by the passes
  //         themselves (computeEffects/computeFootprints);
  //   (5-6) range/induction + dependence info — embedded in the
  //         transform legality checks (loop_analysis.cpp);
  //   (7-8) fusion / full unrolling / cross-lane, then the Phase D
  //         opt-in transforms (LICM, partial unroll, peel, interchange,
  //         tiling, distribution, unroll-and-jam) and the parfor advisor.
  // The AoS->SoA selection runs pre-sema (step 2.5) by necessity: it
  // rewrites struct declarations before names are bound.
  int nConstFold = 0, nFuseUnroll = 0, nLane = 0, nAdvise = 0;
  LoopXformCounts nXform;
  MemStageCounts nMemStage;
  int nBatched = 0;
  if (g_opts.optLevel >= 2 && !g_opts.noLoopOpts && !g_opts.profile) {
    // goose basecase port runs FIRST: it pattern-matches the body as
    // written, exactly like goose records the base case BEFORE its own
    // optimiser touches the body (Optimizer::SetupBaseCase).
    int nBasecase = g_opts.basecaseOn ? runBasecasePass(prog) : 0;
    nConstFold = runTypedConstFoldPass(prog);
    // goose sumred port runs after const folding (so `s += 2.0 * a[i]`
    // folds first) but before fusion/unrolling, which would obscure the
    // single-statement body shape it matches.
    int nSumRed = g_opts.sumRedOn ? runFpReductionPass(prog) : 0;
    nFuseUnroll = runFuseUnrollPasses(prog);
    // cross-lane uniform-work extraction BEFORE the branch-level lane
    // pass: fusion has produced its final bodies, and hoisted uniform
    // values expose further unswitchable conditions and canon-identical
    // (mergeable) predicates to lane_analysis below.
    if (g_opts.laneExtractOn) nLane += runLaneExtractPass(prog);
    nLane += runLaneAnalysisPass(prog);
    nXform = runLoopTransformPasses(prog);
    // ---- post-reduction SLP re-alignment (the re-vectorisation
    // feed): AFTER the whole loop family + Phase D have reduced and
    // reshaped the work (it re-orders the scalar residue on the
    // final shapes), BEFORE the mem stage — batch-ops then finds the
    // aligned groups already adjacent inside its movable windows
    // and no-ops instead of duplicating the reorder.  See
    // revectorise.cpp for the legality ladder.
    int nRevec = g_opts.revectoriseOn ? runRevectorisePass(prog) : 0;
    // ---- mem & vectorisation stage (4.6): post-Phase-D, pre-advisor.
    // mem-reuse first (its fused free/alloc introduces movs), then
    // mov-minimise (forwards them + the source's own copies), then the
    // separable-routine analysis: advisory first (reports the
    // opportunities), the batching transform second (applies them).
    // SMT pairing last: it marks adjacent independent parfors for the
    // paired dispatch IRgen emits.
    nMemStage = runMemStagePasses(prog);
    if (g_opts.vectorPlanOn || g_opts.batchOpsOn)
      nBatched = runVectorPlanPass(prog, /*applyBatching=*/true);
    int nSmtPairs = runSmtInterleavePass(prog);
    nMemStage.smtPairs = nSmtPairs;
    if (g_opts.parforAdvisorOn) nAdvise = runParforAdvisorPass(prog);
    if (nConstFold + nFuseUnroll + nLane + nXform.total() + nAdvise > 0) {
      fprintf(stderr, "penstock: loop-opts: %d const-fold, %d fusion/unroll, "
                      "%d cross-lane, %d phase-D transform(s)"
                      " (%d licm, %d punroll, %d peel, %d interchange, "
                      "%d tile, %d distribute, %d unroll-jam)"
                      "%s applied\n",
              nConstFold, nFuseUnroll, nLane, nXform.total(),
              nXform.licm, nXform.partialUnroll, nXform.peel,
              nXform.interchange, nXform.tile, nXform.distribute,
              nXform.unrollJam,
              nAdvise > 0 ? ", +parfor advice" : "");
    }
    if (nRevec > 0) {
      fprintf(stderr, "penstock: revectorise: %d list(s) re-aligned for "
                      "the SLP vectoriser\n", nRevec);
    }
    if (nMemStage.total() > 0 || nBatched > 0) {
      int nVecNotes = 0;
      for (auto& d : g_diags)
        if (d.code == "F0921") ++nVecNotes;
      fprintf(stderr, "penstock: mem-stage: %d reuse, %d mov-min, "
                      "%d batched list(s), %d vector-plan note(s), "
                      "%d smt pair(s) applied\n",
              nMemStage.memReuse, nMemStage.movMin, nBatched,
              nVecNotes, nMemStage.smtPairs);
    }
    if (nBasecase + nSumRed > 0) {
      fprintf(stderr, "penstock: goose-ports: %d basecase inline(s), "
                      "%d sum-reduction(s) applied\n", nBasecase, nSumRed);
    }
  }

  // ---- bounds-check elimination (goose bce port): the LAST pass before
  // IRgen, exactly where goose runs BCE (once, after its whole optimiser,
  // before codegen).  Off at -O0 (no optimisation there, checks stay) and
  // under --no-bce (the differential hatch: checks all stay).
  if (g_opts.optLevel >= 1 && g_opts.bceOn && !g_opts.profile) {
    BceCounts nBce = runBcePass(prog);
    if (nBce.idxTotal + nBce.slTotal > 0)
      fprintf(stderr, "penstock: bce: %d/%d index, %d/%d slice checks "
                      "proven safe%s\n",
              nBce.idxElided, nBce.idxTotal, nBce.slElided, nBce.slTotal,
              nBce.entrySeeded > 0 ? "; entry facts seeded into "
                                     "callee(s) from all-analyzed call "
                                     "sites" : "");
  }
  // ---- data-stack memory model (goose port): scope/escape analysis of
  // stack_alloc sites, the per-function stack-index layout and the
  // F0925/F0926/F0927 diagnostics IRgen and the ownership rules need.
  if (!g_opts.profile) runDstkAnalysis(prog);

  printDiags();
  if (errorCount()) return 1;

  // Phase 4 (report §10.2): lint mode stops here — the diagnostics above
  // (E-* correctness + W-* performance/style) are the deliverable
  if (g_opts.lintMode) {
    int warns = 0;
    for (auto& d : g_diags) if (d.sev != Diag::Error) ++warns;
    fprintf(stderr, "penstock lint: %d error(s), %d warning(s)\n",
            errorCount(), warns);
    return errorCount() ? 1 : 0;
  }
  std::string base = g_opts.output;
  size_t dot = base.rfind('.');
  if (dot != std::string::npos && dot > base.rfind('/'))
    base = base.substr(0, dot);
  std::string buildDir = cacheDirectory();
  makeDirs(buildDir);

  // -S / --ir-out: emit self-contained IR (runtime decls kept) and stop.
  //
  // Stage A3 (report §1.3): historically `-S` stopped after writing user IR,
  // so optimisation analysis saw a DIFFERENT module from the one Clang
  // actually optimised (user IR lacks the runtime bodies, has different
  // attribute groups, etc.).  With `emitCombinedOnS` (default true) the
  // -S path now produces the combined module the way the full pipeline
  // does.  `--legacy-S` restores the old behaviour for differential tests.
  bool irOnly = !g_opts.irOut.empty();
  std::string userLl = irOnly ? g_opts.irOut
      : buildDir + "/user_" + std::to_string(getpid()) + ".ll";

  if (!irgenProgram(prog, userLl) || errorCount()) {
    printDiags();
    return 1;
  }

  // Resolve --emit-combined-ir target.  "<auto>" => <out>.combined.ll
  std::string combinedOutPath;
  if (!g_opts.emitCombinedIr.empty()) {
    combinedOutPath = g_opts.emitCombinedIr;
    if (combinedOutPath == "<auto>") {
      combinedOutPath = base + ".combined.ll";
    }
  }

  // Stage A3: when -S is given and the user did not opt out, treat the
  // requested .ll as the COMBINED module (write runtime IR into it).  This
  // is the right default for analysis — but we still write the user-only
  // IR to <out>.user.ll if --save-temps was requested, so diffing is easy.
  bool emitCombinedForS = irOnly && g_opts.emitCombinedOnS;

  if (irOnly && !emitCombinedForS) {
    printf("penstock: IR written to %s\n", userLl.c_str());
    return 0;
  }

  // ---------------------------------------------------------- 6. combine
  std::string rtSrc = runtimeSourcePath();
  std::string rtLl = runtimeLl(clang, buildDir, rtSrc, llvmMajor);
  if (rtLl.empty()) {
    // -S with no available clang to compile the runtime: fall back to the
    // user-only IR rather than fail hard, but warn loudly.
    if (irOnly) {
      fprintf(stderr, "penstock: warning: --emit-combined-ir requested but "
                      "runtime .ll could not be produced (no working clang); "
                      "writing user IR only to %s\n", userLl.c_str());
      printf("penstock: IR written to %s\n", userLl.c_str());
      return 0;
    }
    return 1;
  }

  std::string out = g_opts.output;
  std::string finalLl;
  if (emitCombinedForS) {
    // -S mode: write combined IR to the user-supplied path (userLl).
    finalLl = userLl;
  } else {
    finalLl = buildDir + "/combined_" + std::to_string(getpid()) + ".ll";
  }
  // If --save-temps, keep the user-only IR alongside.
  if (g_opts.saveTemps && !irOnly) {
    writeFile(base + ".user.ll", readFile(userLl));
  }
  std::string userIr = stripUserRtDecls(readFile(userLl));
  // checklist-audit fix: shift the runtime's numeric metadata ids above
  // the user module's maximum before concatenating (see the comment on
  // shiftMetadataIds) — otherwise a user module carrying !prof metadata
  // (PGO branch_weights at !100+) collides with the runtime's dense
  // clang-allocated ids and the backend rejects the module.
  // fsht-data crash fix: the runtime's numeric ATTRIBUTE-GROUP ids shift the
  // same way (maxAttrGroupId/shiftAttrGroupIds above) — the historical
  // "user #50+ / runtime #0..#9" convention no longer holds (a clang -O2 of
  // the runtime alone reaches #50), and on collision the runtime's later
  // `attributes #N` definition replaces the user's, attaching e.g.
  // allocsize to user functions where the LLVM >= 24 parser aborts with
  // "Broken module found".
  //
  // The same combine now owns declare uniqueness (userDeclaredSymbols /
  // stripRuntimeHeader): the runtime half drops its `declare` for every
  // symbol the user module declares or defines — the user's plain
  // `declare ptr @fopen(ptr, ptr)` from `extern fn fopen` and the runtime's
  // clang-decorated duplicate cannot coexist (LLVM rejects any second
  // declare, "invalid redefinition of function 'fopen'").
  std::string rtPart = shiftAttrGroupIds(
      shiftMetadataIds(
          stripRuntimeHeader(rtLl, userDeclaredSymbols(userIr)),
          (long)maxMetadataId(userIr) + 1),
      (long)maxAttrGroupId(userIr) + 1);
  std::string combined = userIr +
                         "\n; ---- freshet runtime (libfreshet) ----\n" +
                         rtPart;
  if (!writeFile(finalLl, combined)) {
    fprintf(stderr, "penstock: cannot write %s\n", finalLl.c_str());
    return 1;
  }

  // Stage A2: --emit-combined-ir = always also drop a copy at the
  // requested path (separate from the build/ scratch file).
  if (!combinedOutPath.empty() && combinedOutPath != finalLl) {
    if (!writeFile(combinedOutPath, combined)) {
      fprintf(stderr, "penstock: warning: cannot write --emit-combined-ir "
                      "target %s\n", combinedOutPath.c_str());
    } else {
      fprintf(stderr, "penstock: combined IR written to %s\n",
              combinedOutPath.c_str());
    }
  }

  // Stage A3: -S now returns here, having written the COMBINED IR to userLl.
  if (irOnly) {
    printf("penstock: combined IR written to %s\n", userLl.c_str());
    if (g_opts.saveTemps) {
      std::string userOnly = base + ".user.ll";
      writeFile(userOnly, userIr);
      printf("penstock: user-only IR kept at %s\n", userOnly.c_str());
    }
    return 0;
  }

  if (g_opts.profile) {
    fprintf(stderr, "penstock: PGO instrumented build — after running, "
                    "profile lands in <exe>.fprof (or $FRT_PROF_OUT)\n");
  }

  // Stage 6.4: exhaustive finite-domain algorithm rewriting. For small pure
  // integer functions, build a complete input/output map (including inverse
  // search routines whose input is a desired output), propose a constant-table
  // replacement, and install it only after Alive2 proves the whole-module
  // rewrite. -O3 is deliberately tiny; -O4 permits a larger finite domain.
  // Solver/tool failures and evaluation timeouts always leave the IR unchanged.
  if (g_opts.optLevel >= 3 && !g_opts.profile && !g_opts.noPrecompute) {
    bool changed = runPrecomputeRewriter(
        clang, llvmRoot, finalLl, g_opts.optLevel, g_opts.superoptBudgetSec);
    if (changed && !combinedOutPath.empty())
      writeFile(combinedOutPath, readFile(finalLl));
  }

  // Stage 6.5: Freshet-hosted, in-process instruction superoptimisation.
  // The Freshet control loop is compiled during the CMake bootstrap; its
  // native bridge uses embedded Z3 for bit-vector obligations and Alive2 for
  // LLVM refinement validation. No Souper pass or alive-tv executable is
  // required at runtime.
  if (g_opts.optLevel >= 3 && !g_opts.profile && !g_opts.noSuperopt) {
    bool changed = runVerifiedSuperoptimizer(
        llvmRoot, finalLl, g_opts.optLevel, g_opts.superoptBudgetSec);
    if (changed && !combinedOutPath.empty())
      writeFile(combinedOutPath, readFile(finalLl));
  }

  // ---------------------------------------------------------- 7. backend
  // Phase 3c (report §10.3): -g / --debug adds DWARF emission — the IR
  // already carries !dbg line locations + DISubprograms, so the backend
  // only needs the flag to materialise them
  // Project library targets compile to one object, then archive (static) or
  // link shared. All compiler/tool invocations use argv directly, never sh.
  if (g_opts.emitObj) {
    const int clangO = g_opts.optLevel > 3 ? 3 : g_opts.optLevel;
    std::vector<std::string> cmd{clang, "-O" + std::to_string(clangO),
                                 "-march=" + g_opts.march};
    appendTargetArgs(cmd);
    appendVeclibArgs(cmd);
    appendPgoArgs(cmd);
    if (g_opts.debugInfo) cmd.push_back("-g");
    cmd.insert(cmd.end(), {"-c", finalLl, "-o", out});
    appendOptRemarkArgs(cmd, out);
    const int rc = runCmd(cmd, ChildStderr::MergeToStdout);
    if (!g_opts.keepIr) { unlink(finalLl.c_str()); unlink(userLl.c_str()); }
    if (rc) { fprintf(stderr, "penstock: clang failed on object emit\n"); return 1; }
    if (libTarget) {
      if (g_opts.projectTarget == "static-lib") unlink(libOut.c_str());
      std::vector<std::string> lcmd =
          g_opts.projectTarget == "static-lib"
              ? std::vector<std::string>{"ar", "rcs", libOut, out}
              : std::vector<std::string>{clang, "-shared", "-o", libOut, out};
      if (g_opts.projectTarget != "static-lib")
        appendPlatformLinkLibs(lcmd);   // fsht-03:03
      if (runCmd(lcmd, ChildStderr::MergeToStdout) == 0) {
        fprintf(stderr, "penstock: wrote %s\n", libOut.c_str());
        return 0;
      }
      fprintf(stderr, "penstock: library link failed (%s)\n",
              g_opts.projectTarget.c_str());
      return 1;
    }
    return 0;
  }

  {
    // -O4 = -O3 codegen + evolution pass (run after link below); clang
    // itself caps at -O3.
    const int clangO = g_opts.optLevel > 3 ? 3 : g_opts.optLevel;
    std::vector<std::string> cmd{clang, "-O" + std::to_string(clangO),
                                 "-march=" + g_opts.march};
    appendTargetArgs(cmd);
    appendVeclibArgs(cmd);
    appendPgoArgs(cmd);
    if (g_opts.debugInfo) cmd.push_back("-g");
    cmd.push_back(finalLl);
    cmd.push_back("-o");
    cmd.push_back(out);
    // #link declarations become individual linker arguments. No whitespace
    // splitting or shell expansion is performed on source-controlled text.
    if (!linkLibs.empty()) cmd.push_back("-L.");
    for (const auto& lib : linkLibs) {
      if (lib.empty()) continue;
      cmd.push_back(lib[0] == '-' ? lib : "-l" + lib);
    }
    appendPlatformLinkLibs(cmd);   // fsht-03:03: platform-conditional
    appendOptRemarkArgs(cmd, out);
    const int rc = runCmd(cmd, ChildStderr::MergeToStdout);
    if (rc) {
      fprintf(stderr, "penstock: backend failed; IR kept at %s\n",
              finalLl.c_str());
      return 1;
    }
  }

  // §13.1: --emit-final-ir — drop the final OPTIMISED IR next to the
  // binary.  This is the artefact the backend actually produced (unlike
  // --emit-combined-ir, which is the INPUT to the backend), so vectorised
  // loops, inlined bodies and lowered intrinsics are visible for
  // inspection / -Rpass cross-checks.
  if (!g_opts.emitFinalIr.empty()) {
    std::string finalIrPath = g_opts.emitFinalIr;
    if (finalIrPath == "<auto>") finalIrPath = base + ".final.ll";
    int clangO = g_opts.optLevel > 3 ? 3 : g_opts.optLevel;
    std::vector<std::string> cmd{clang, "-S", "-emit-llvm",
                                 "-O" + std::to_string(clangO),
                                 "-march=" + g_opts.march};
    appendTargetArgs(cmd);
    appendVeclibArgs(cmd);
    cmd.insert(cmd.end(), {finalLl, "-o", finalIrPath});
    if (runCmd(cmd, ChildStderr::MergeToStdout) == 0)
      fprintf(stderr, "penstock: final optimised IR written to %s\n",
              finalIrPath.c_str());
    else
      fprintf(stderr, "penstock: warning: --emit-final-ir backend pass "
                      "failed\n");
  }

  // -------------------------------------------- 7.5 -O4 evolution engine
  if (g_opts.optLevel == 4 && !g_opts.profile && g_opts.evoRuntimeTune) {
    EvoWinner w;
    if (evoOptimize(clang, finalLl, out, g_opts.evoBudgetSec, g_opts.evoSeed, &w) &&
        w.improved) {
      // bake: relink the final binary with the winning clang flags and a
      // runtime compiled with -DFRT_TUNED_* defaults so the tuning holds
      // without env vars
      std::string tunedRt = buildDir + "/frt_rt_tuned_" +
                            std::to_string(getpid()) + ".ll";
      // §3: the tuned runtime uses the SAME optimisation level as the
      // cached runtime (default -O2), not the historical -O0
      std::vector<std::string> dcmd{
          clang, "-S", "-emit-llvm", "-O" + std::to_string(g_opts.runtimeOpt),
          "-g0", "-x", "c",
          "-DFRT_TUNED_THREADS=" + std::to_string(w.threads),
          "-DFRT_TUNED_AFFINITY=" + std::to_string(w.pin),
          "-DFRT_TUNED_CHUNK=" + std::to_string(w.chunk)};
      if (w.serialCutoff >= 0)
        dcmd.push_back("-DFRT_TUNED_SERIAL_CUTOFF=" +
                       std::to_string(w.serialCutoff));
      dcmd.insert(dcmd.end(), {rtSrc, "-o", tunedRt});
      if (runCmd(dcmd, ChildStderr::Discard) != 0 || readFile(tunedRt).empty()) {
        fprintf(stderr, "evo: tuned runtime compile failed — keeping "
                        "default binary (set env vars instead: "
                        "FRT_THREADS=%d FRT_AFFINITY=%d FRT_CHUNK=%ld)\n",
                w.threads, w.pin, w.chunk);
      } else {
        std::string userIr2 = stripUserRtDecls(readFile(userLl));
        // same two-sided collision immunity as the main combine: shift the
        // tuned runtime's metadata AND attribute-group ids above the user
        // module's maxima, and drop its declares for symbols the user
        // module owns (see the comments there)
        std::string rtPart2 = shiftAttrGroupIds(
            shiftMetadataIds(
                stripRuntimeHeader(readFile(tunedRt), userDeclaredSymbols(userIr2)),
                (long)maxMetadataId(userIr2) + 1),
            (long)maxAttrGroupId(userIr2) + 1);
        std::string combined2 = userIr2 +
            "\n; ---- freshet runtime (libfreshet, -O4 tuned) ----\n" +
            rtPart2;
        std::string final2 = buildDir + "/combined_tuned_" +
                             std::to_string(getpid()) + ".ll";
        if (!writeFile(final2, combined2)) {
          fprintf(stderr, "penstock: cannot write %s\n", final2.c_str());
        } else {
          std::vector<std::string> cmd2{
              clang, "-O" + std::to_string(w.clangOpt), "-march=" + w.march};
          appendTargetArgs(cmd2);
          if (w.veclib) {
            cmd2.push_back("-fveclib=libmvec");
            cmd2.push_back("-fno-math-errno");
          }
          cmd2.insert(cmd2.end(), {final2, "-o", out});
          appendPlatformLinkLibs(cmd2);   // fsht-03:03
          if (runCmd(cmd2, ChildStderr::MergeToStdout) == 0) {
            fprintf(stderr, "evo: tuning baked into %s (reproduce with: "
                            "FRT_THREADS=%d FRT_AFFINITY=%d FRT_CHUNK=%ld "
                            "FRT_SERIAL_CUTOFF=%ld%s)\n",
                    out.c_str(), w.threads, w.pin, w.chunk, w.serialCutoff,
                    w.veclib ? " + --veclib=libmvec" : "");
            if (g_opts.keepIr) {
              std::string keep = out + ".evo.ll";
              writeFile(keep, combined2);
              fprintf(stderr, "evo: tuned IR kept at %s\n", keep.c_str());
            }
          } else {
            fprintf(stderr, "evo: tuned relink failed — keeping default "
                            "binary; reproduce with: FRT_THREADS=%d "
                            "FRT_AFFINITY=%d FRT_CHUNK=%ld\n",
                    w.threads, w.pin, w.chunk);
          }
          unlink(final2.c_str());
        }
      }
      unlink(tunedRt.c_str());
    }
  } else if (g_opts.optLevel == 4 && g_opts.profile) {
    fprintf(stderr, "penstock: -O4 runtime timing search skipped on --profile "
                    "builds (instrumented timing is meaningless)\n");
  } else if (g_opts.optLevel == 4) {
    fprintf(stderr, "evo: legacy execute-and-time runtime tuning is disabled "
                    "by default; use --evo-runtime-tune to opt in. The -O4 "
                    "superoptimisation stage uses solver-synthesised IR "
                    "rewrites with Alive2 validation instead.\n");
  }

  // ---------------------------------------------------------- 8. run/report
  // record the successful build in the project cache (§6.2)
  if (!cachePath.empty())
    writeFile(cachePath, std::to_string(buildKey));
  // sh needs an explicit path for outputs without a directory component
  auto runPath = [](const std::string& o) {
    return o.find('/') == std::string::npos ? "./" + o : o;
  };
  if (g_opts.report) {
    runCmd({runPath(out)}, ChildStderr::Inherit, {{"FRT_TIMING", "1"}});
    mergeAndPrintReport(prog, finalLl, out);
  }
  if (g_opts.run) runCmd({runPath(out)});
  // Phase 4 (§10.3): `penstock test` executes the harness and mirrors its
  // exit code (0 = all tests passed, 1 = at least one failure).
  if (g_opts.testMode) {
    fflush(stdout);
    return runCmd({runPath(out)});
  }

  if (!g_opts.keepIr) { unlink(finalLl.c_str()); unlink(userLl.c_str()); }
  return 0;
}
