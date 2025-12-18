//===--- ModulesDriver.cpp - Driver managed module builds -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file defines functionality to support driver managed builds for
/// compilations which use Clang modules or standard C++20 named modules.
///
//===----------------------------------------------------------------------===//

#include "clang/Driver/ModulesDriver.h"
#include "clang/Basic/LangOptions.h"
#include "clang/DependencyScanning/DependencyScanningUtils.h"
#include "clang/Driver/Compilation.h"
#include "clang/Driver/Driver.h"
#include "clang/Driver/Tool.h"
#include "clang/Frontend/StandaloneDiagnostic.h"
#include "llvm/ADT/DirectedGraph.h"
#include "llvm/ADT/GraphTraits.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallBitVector.h"
#include "llvm/ADT/TypeSwitch.h"
#include "llvm/Option/ArgList.h"
#include "llvm/Support/DOTGraphTraits.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/GraphWriter.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/PrettyStackTrace.h"
#include "llvm/Support/ThreadPool.h"
#include "llvm/Support/VirtualFileSystem.h"
#include <optional>

using namespace llvm::opt;

using namespace clang;
using namespace driver;
using namespace modules;

namespace deps = clang::dependencies;

using JobVector = JobList::list_type;
using StandaloneDiagList = SmallVector<StandaloneDiagnostic, 0>;

namespace clang::driver::modules {

static bool fromJSON(const llvm::json::Value &Params,
                     StdModuleManifest::LocalModuleArgs &LocalArgs,
                     llvm::json::Path P) {
  llvm::json::ObjectMapper O(Params, P);
  return O.mapOptional("system-include-directories",
                       LocalArgs.SystemIncludeDirs);
}

static bool fromJSON(const llvm::json::Value &Params,
                     StdModuleManifest::Module &ModuleEntry,
                     llvm::json::Path P) {
  llvm::json::ObjectMapper O(Params, P);
  return O.map("is-std-library", ModuleEntry.IsStdlib) &&
         O.map("logical-name", ModuleEntry.LogicalName) &&
         O.map("source-path", ModuleEntry.SourcePath) &&
         O.mapOptional("local-arguments", ModuleEntry.LocalArgs);
}

static bool fromJSON(const llvm::json::Value &Params,
                     StdModuleManifest &Manifest, llvm::json::Path P) {
  llvm::json::ObjectMapper O(Params, P);
  return O.map("modules", Manifest.ModuleEntries);
}

} // namespace clang::driver::modules

/// Parses the Standard library module manifest from \c Buffer.
///
/// The source file paths listed in the manifest are relative to its own
/// path.
static Expected<StdModuleManifest> parseStdModuleManifest(StringRef Buffer) {
  auto ParsedJsonOrErr = llvm::json::parse(Buffer);
  if (!ParsedJsonOrErr)
    return ParsedJsonOrErr.takeError();

  StdModuleManifest Manifest;
  llvm::json::Path::Root Root;
  if (!fromJSON(*ParsedJsonOrErr, Manifest, Root))
    return Root.getError();

  return Manifest;
}

/// Converts all file paths in \c Manifest from paths relative to
/// \c ManifestPath (the manifest's location itself) to absolute.
static void makeStdModuleManifestPathsAbsolute(StdModuleManifest &Manifest,
                                               StringRef ManifestPath) {
  SmallString<124> ManifestDir(ManifestPath);
  llvm::sys::path::remove_filename(ManifestDir);

  SmallString<256> TempPath;
  auto ensureAbsolutePath = [&](std::string &Path) {
    if (llvm::sys::path::is_absolute(Path))
      return;
    TempPath = ManifestDir;
    llvm::sys::path::append(TempPath, Path);
    llvm::sys::path::remove_dots(TempPath, true);
    Path = std::string(TempPath);
  };

  for (auto &ModuleEntry : Manifest.ModuleEntries) {
    ensureAbsolutePath(ModuleEntry.SourcePath);
    if (!ModuleEntry.LocalArgs)
      continue;
    for (auto &IncludeDir : ModuleEntry.LocalArgs->SystemIncludeDirs)
      ensureAbsolutePath(IncludeDir);
  }
}

Expected<StdModuleManifest>
driver::modules::readStdModuleManifest(StringRef ManifestPath,
                                       llvm::vfs::FileSystem &VFS) {
  auto MemBufOrErr = VFS.getBufferForFile(ManifestPath);
  if (!MemBufOrErr)
    return llvm::createFileError(ManifestPath, MemBufOrErr.getError());
  const auto MemBuf = std::move(*MemBufOrErr);

  auto ManifestOrErr = parseStdModuleManifest(MemBuf->getBuffer());
  if (!ManifestOrErr)
    return ManifestOrErr.takeError();
  auto Manifest = std::move(*ManifestOrErr);

  // All paths in the manifest are relative to \c ManifestPath.
  // Make them absolute.
  makeStdModuleManifestPathsAbsolute(Manifest, ManifestPath);

  return Manifest;
}

/// Appends a compilation input for the given \c Entry of the Standard library
/// module manifest.
static void
appendStdModuleManifestInput(const StdModuleManifest::Module &ModuleEntry,
                             Compilation &C, InputList &Inputs) {
  auto &Args = C.getArgs();
  const auto &Opts = C.getDriver().getOpts();

  C.getDriver().DiagnoseInputExistence(Args, ModuleEntry.SourcePath,
                                       types::TY_CXXModule,
                                       /*TypoCorrect=*/false);

  auto *A = new Arg(Opts.getOption(options::OPT_INPUT), ModuleEntry.SourcePath,
                    Args.getBaseArgs().MakeIndex(ModuleEntry.SourcePath),
                    Args.getBaseArgs().MakeArgString(ModuleEntry.SourcePath));
  Args.AddSynthesizedArg(A);
  A->claim();
  Inputs.emplace_back(types::TY_CXXModule, A);
}

void driver::modules::buildStdModuleManifestInputs(
    const StdModuleManifest &Manifest, Compilation &C, InputList &Inputs) {
  for (const auto &Module : Manifest.ModuleEntries)
    appendStdModuleManifestInput(Module, C, Inputs);
}

/// Returns true if the driver \c Job is eligible as a dependency scan
/// input.
///
/// A job is eligible if it is a clang \c -cc1 invocation and all its inputs
/// are source files.
static bool isJobForDependencyScan(const Command &Job) {
  if (StringRef(Job.getCreator().getName()) != "clang")
    return false;
  auto IsSrcInput = [](const InputInfo &II) {
    return types::isSrcFile(II.getType());
  };
  return llvm::all_of(Job.getInputInfos(), IsSrcInput);
}

/// Splits driver jobs into those eligible for dependency scanning and the rest.
///
/// Non-eligible jobs are either not \c -cc1 jobs or depend on outputs from
/// eligible jobs. The original order of jobs is preserved.
///
/// \returns the pair: (dependency scan input jobs, rest jobs).
static std::pair<JobVector, JobVector>
splitCommandsByScanEligibility(JobVector &&Jobs) {
  std::pair<JobVector, JobVector> Out;
  auto &[ScanInputJobs, OtherJobs] = Out;
  for (auto &Job : Jobs) {
    if (isJobForDependencyScan(*Job))
      ScanInputJobs.push_back(std::move(Job));
    else
      OtherJobs.push_back(std::move(Job));
  }
  return Out;
}

namespace {

/// The full dependencies for a single compilation input.
struct InputDependencies {
  /// The identifier of the C++20 module this translation unit exports.
  ///
  /// If the translation unit is not a module then \c ID.ModuleName is empty.
  deps::ModuleID ID;

  /// Whether this is a "system" module.
  bool IsSystem;

  /// A collection of absolute paths to files that this translation unit
  /// directly depends on, not including transitive dependencies.
  std::vector<std::string> FileDeps;

  /// A list of modules this translation unit directly depends on, not including
  /// transitive dependencies.
  ///
  /// This may include modules with a different context hash when it can be
  /// determined that the differences are benign for this compilation.
  std::vector<deps::ModuleID> ClangModuleDeps;

  /// A list of the C++20 named modules this translation unit depends on.
  std::vector<std::string> NamedModuleDeps;

  /// The compiler invocation with modifications to properly import all Clang
  /// module dependencies. Does not include argv[0].
  std::vector<std::string> BuildArgs;
};

/// The full dependencies for each compilation input and for all discovered
/// Clang modules.
struct DependencyScanResult {
  /// The full dependencies for each compilation input, in the same order as the
  /// inputs.
  ///
  /// System modules inputs that are not imported are represented as
  /// std::nullopt.
  llvm::SmallVector<std::optional<InputDependencies>, 0> InputDeps;

  /// The full Clang module dependenies for this compilation.
  SmallVector<deps::ModuleDeps, 0> ClangModuleDeps;
};

/// Merges and deterministically orders scan results from multiple threads
/// into a single DependencyScanResult.
class ScanResultCollector {
public:
  explicit ScanResultCollector(size_t NumInputs)
      : InputDeps(NumInputs), ClangModuleGraphs(NumInputs) {}

  /// Adds the dependency scan result for the input at \c InputIndex.
  ///
  /// Thread safe, given that each index is written to exactly once.
  void handleTUResult(deps::TranslationUnitDeps &&TUDeps, bool IsSystem,
                      size_t InputIndex);

  /// Finalizes and takes the aggregated results.
  ///
  /// Not thread-safe.
  DependencyScanResult takeScanResults();

private:
  SmallVector<std::optional<InputDependencies>, 0> InputDeps;
  llvm::SmallVector<std::vector<deps::ModuleDeps>, 0> ClangModuleGraphs;
};

} // anonymous namespace

void ScanResultCollector::handleTUResult(deps::TranslationUnitDeps &&TUDeps,
                                         bool IsSystem, size_t InputIndex) {
  assert(!InputDeps[InputIndex].has_value() &&
         "Each slot should be written to at most once.");
  InputDeps[InputIndex].emplace();
  auto &NewInputDep = InputDeps[InputIndex].value();
  NewInputDep.ID = std::move(TUDeps.ID);
  NewInputDep.IsSystem = IsSystem;
  NewInputDep.FileDeps = std::move(TUDeps.FileDeps);
  NewInputDep.NamedModuleDeps = std::move(TUDeps.NamedModuleDeps);
  NewInputDep.ClangModuleDeps = std::move(TUDeps.ClangModuleDeps);
  assert(TUDeps.Commands.size() == 1 && "Expected exactly one command");
  NewInputDep.BuildArgs = TUDeps.Commands.front().Arguments;

  assert(ClangModuleGraphs[InputIndex].empty() &&
         "Each slot should be written to at most once.");
  ClangModuleGraphs[InputIndex] = std::move(TUDeps.ModuleGraph);
}

DependencyScanResult ScanResultCollector::takeScanResults() {
  DependencyScanResult Out;

  // Record each module only once, from its first importing input.
  // This keeps the output deterministic.
  llvm::DenseSet<deps::ModuleID> AlreadySeen;
  for (auto &ModuleGraph : ClangModuleGraphs) {
    for (auto &MD : ModuleGraph) {
      auto [It, Inserted] = AlreadySeen.insert(MD.ID);
      if (!Inserted)
        continue;
      Out.ClangModuleDeps.push_back(std::move(MD));
    }
  }

  Out.InputDeps = std::move(InputDeps);
  return Out;
}

namespace {

/// Pool of reusable dependency scanning workers and their contexts, with RAII
/// acquire/release semantics.
class ScanningWorkerPool {
public:
  ScanningWorkerPool(size_t NumWorkers, deps::DependencyScanningService &S,
                     llvm::vfs::FileSystem &FS);

  /// Acquires a unique pointer to a dependency scanning worker and its
  /// context.
  ///
  /// The worker bundle automatically released back to the pool when the
  /// pointer is destroyed. The pool has to outlive the leased worker bundle.
  [[nodiscard]] auto scopedAcquire();

private:
  /// Releases the worker bundle at \c Index back into the pool.
  void release(size_t Index);

  /// A scanning worker with its associated context.
  struct WorkerBundle {
    WorkerBundle(deps::DependencyScanningService &S, llvm::vfs::FileSystem &FS)
        : Worker(std::make_unique<deps::DependencyScanningWorker>(S, &FS)) {}

    std::unique_ptr<deps::DependencyScanningWorker> Worker = nullptr;
    llvm::DenseSet<deps::ModuleID> SeenModules;
  };

  std::mutex Lock;
  std::condition_variable CV;
  SmallVector<size_t> AvailableSlots;
  SmallVector<WorkerBundle, 0> Slots;
};

} // anonymous namespace

ScanningWorkerPool::ScanningWorkerPool(size_t NumWorkers,
                                       deps::DependencyScanningService &S,
                                       llvm::vfs::FileSystem &FS) {
  Slots.reserve(NumWorkers);
  for (size_t I = 0; I < NumWorkers; ++I)
    Slots.emplace_back(S, FS);

  AvailableSlots.resize(NumWorkers);
  std::iota(AvailableSlots.begin(), AvailableSlots.end(), 0);
}

[[nodiscard]] auto ScanningWorkerPool::scopedAcquire() {
  std::unique_lock<std::mutex> UL(Lock);
  CV.wait(UL, [&] { return !AvailableSlots.empty(); });
  const size_t Index = AvailableSlots.pop_back_val();
  auto ReleaseHandle = [&, Index](WorkerBundle *) { release(Index); };
  return std::unique_ptr<WorkerBundle, decltype(ReleaseHandle)>(&Slots[Index],
                                                                ReleaseHandle);
}

void ScanningWorkerPool::release(size_t Index) {
  {
    std::scoped_lock<std::mutex> SL(Lock);
    AvailableSlots.push_back(Index);
  }
  CV.notify_one();
}

namespace {

/// Thread-safe registry of system modules.
///
/// Records which system modules have been scheduled, and provides lookup for
/// input indices of system modules that have not yet been seen.
class SystemInputRegistry {
public:
  SystemInputRegistry(size_t FirstSystemInputIndex,
                      const StdModuleManifest &Manifest);

  /// Returns the indices of systems inputs that have not yet been seen.
  SmallVector<size_t> getNewSystemInputs(ArrayRef<std::string> NamedDeps);

private:
  size_t FirstSystemInputIndex;
  std::mutex Lock;
  llvm::DenseMap<llvm::StringRef, size_t> NameToManifestIndex;
  llvm::SmallBitVector ScheduledSystemModules;
};

} // anonymous namespace

SystemInputRegistry::SystemInputRegistry(size_t FirstSystemInputIndex,
                                         const StdModuleManifest &Manifest)
    : FirstSystemInputIndex(FirstSystemInputIndex),
      ScheduledSystemModules(Manifest.ModuleEntries.size(), false) {
  // Build the mapping from module names to their manifest index.
  NameToManifestIndex.reserve(Manifest.ModuleEntries.size());
  for (const auto &[Index, M] : llvm::enumerate(Manifest.ModuleEntries))
    NameToManifestIndex.try_emplace(M.LogicalName, Index);
}

SmallVector<size_t>
SystemInputRegistry::getNewSystemInputs(ArrayRef<std::string> NamedDeps) {
  SmallVector<size_t, 8> ToSchedule;
  {
    std::scoped_lock<std::mutex> SL(Lock);
    for (const auto &ModuleName : NamedDeps) {
      const auto It = NameToManifestIndex.find(ModuleName);
      if (It == NameToManifestIndex.end())
        continue;
      const auto ManifestIndex = It->second;
      if (ScheduledSystemModules[ManifestIndex])
        continue;
      ScheduledSystemModules[ManifestIndex] = true;
      ToSchedule.push_back(FirstSystemInputIndex + ManifestIndex);
    }
  }
  return ToSchedule;
}

/// Construct a path for the explicitly built PCM.
static std::string constructPCMPath(deps::ModuleID ID, StringRef OutputDir) {
  assert(!ID.ModuleName.empty() && !ID.ContextHash.empty() &&
         "Invalid ModuleID");
  SmallString<256> ExplicitPCMPath(OutputDir);
  llvm::sys::path::append(ExplicitPCMPath, ID.ContextHash,
                          ID.ModuleName + "-" + ID.ContextHash + ".pcm");
  return std::string(ExplicitPCMPath);
}

namespace {

/// A simple dependency action controller that only provides module lookup for
/// Clang modules.
class ModuleLookupController : public deps::DependencyActionController {
public:
  ModuleLookupController(StringRef OutputDir) : OutputDir(OutputDir) {}

  std::string lookupModuleOutput(const deps::ModuleDeps &MD,
                                 deps::ModuleOutputKind Kind) override {
    if (Kind == deps::ModuleOutputKind::ModuleFile)
      return constructPCMPath(MD.ID, OutputDir);

    // Driver command lines that trigger lookups for unsupported
    // ModuleOutputKinds are not supported by the modules driver. Those command
    // lines should probably be adjusted or rejected in Driver::handleArguments
    // or Driver::HandleImmediateArgs.
    llvm::reportFatalInternalError(
        "call to lookupModuleOutput with unexpected ModuleOutputKind");
  }

private:
  std::string OutputDir;
};

} // anonymous namespace

namespace {

/// RAII utility to report StandaloneDiagnostics through a DiagnosticsEngine.
///
/// The driver's DiagnosticsEngine usually does not have a SourceManager at this
/// point in building the compilation, in which case StandaloneDiagReporter
/// supplies its own.
class StandaloneDiagReporter {
public:
  explicit StandaloneDiagReporter(DiagnosticsEngine &Diags) : Diags(Diags) {
    if (!Diags.hasSourceManager()) {
      FileSystemOptions Opts;
      Opts.WorkingDir = ".";
      OwnedFileMgr = llvm::makeIntrusiveRefCnt<FileManager>(std::move(Opts));
      OwnedSrcMgr =
          llvm::makeIntrusiveRefCnt<SourceManager>(Diags, *OwnedFileMgr);
    }
  }

  /// Emits all diagnostics in \c StandaloneDiags using the associated
  /// DiagnosticsEngine.
  void Report(SmallVectorImpl<StandaloneDiagnostic> &&StandaloneDiags) const {
    llvm::StringMap<SourceLocation> SourceLocCache;
    LangOptions LangOpts{};

    for (auto &StandaloneDiag : StandaloneDiags) {
      const auto StoredDiag = translateStandaloneDiag(
          getFileManager(), getSourceManager(), StandaloneDiag, SourceLocCache);
      Diags.getClient()->BeginSourceFile(LangOpts, nullptr);
      Diags.Report(StoredDiag);
      Diags.getClient()->EndSourceFile();
    }
  }

private:
  DiagnosticsEngine &Diags;
  IntrusiveRefCntPtr<FileManager> OwnedFileMgr;
  IntrusiveRefCntPtr<SourceManager> OwnedSrcMgr;

  FileManager &getFileManager() const {
    if (OwnedFileMgr)
      return *OwnedFileMgr;
    return Diags.getSourceManager().getFileManager();
  }

  SourceManager &getSourceManager() const {
    if (OwnedSrcMgr)
      return *OwnedSrcMgr;
    return Diags.getSourceManager();
  }
};

/// Collects diagnostics in a form that can be retained until after their
/// associated SourceManager is destroyed.
class StandaloneDiagCollector : public DiagnosticConsumer {
public:
  void BeginSourceFile(const LangOptions &LangOpts,
                       const Preprocessor *PP = nullptr) override {
    this->LangOpts = &LangOpts;
  }

  void HandleDiagnostic(DiagnosticsEngine::Level Level,
                        const Diagnostic &Info) override {
    StoredDiagnostic StoredDiag(Level, Info);
    StandaloneDiags.emplace_back(*LangOpts, StoredDiag);
    DiagnosticConsumer::HandleDiagnostic(Level, Info);
  }

  void EndSourceFile() override {}

  StandaloneDiagList takeDiagnostics() { return std::move(StandaloneDiags); }

private:
  const LangOptions *LangOpts = nullptr;
  StandaloneDiagList StandaloneDiags;
};

} // anonymous namespace

/// Performs a full dependency scan of the given compilation inputs.
///
/// Diagnostics are emitted through the driver's diagnostic engine.
///
/// \returns A \c DependencyScanResult on success, or \c std::nullopt on
/// failure. The returned \c DependencyScanResult is deterministic for the given
/// compilation inputs.
static std::optional<DependencyScanResult> scanDependencies(
    const JobVector &ScanInputJobs, const StdModuleManifest &Manifest,
    size_t FirstSystemInputIndex, Compilation &C, StringRef ModuleDir) {
  llvm::PrettyStackTraceString CrashInfo("Performing module dependency scan.");

  deps::DependencyScanningService ScanningService(
      deps::ScanningMode::DependencyDirectivesScan,
      deps::ScanningOutputFormat::Full);

  const size_t NumInputs = ScanInputJobs.size();

  // TODO: Benchmark: Determine the optimal number of worker threads for a given
  // number of inputs. How many inputs are required for multi-threading to be
  // beneficial? How many inputs should each thread scan?
  std::unique_ptr<llvm::ThreadPoolInterface> ThreadPool;
  size_t WorkerCount;

#if LLVM_ENABLE_THREADS
  const bool HasSystemInputs = !Manifest.ModuleEntries.empty();

  if (NumInputs <= 2) {
    auto S = llvm::optimal_concurrency(1);
    ThreadPool = std::make_unique<llvm::SingleThreadExecutor>(std::move(S));
    WorkerCount = 1;
  } else {
    auto S = llvm::optimal_concurrency(NumInputs -
                                       static_cast<size_t>(HasSystemInputs));
    ThreadPool = std::make_unique<llvm::DefaultThreadPool>(std::move(S));
    const size_t MaxConcurrency = ThreadPool->getMaxConcurrency();
    WorkerCount = std::min(
        MaxConcurrency,
        NumInputs - (HasSystemInputs && NumInputs < MaxConcurrency ? 1 : 0));
  }
#else
  ThreadPool = std::make_unique<llvm::SingleThreadExecutor>();
  WorkerCount = 1;
#endif

  ScanningWorkerPool WorkerPool(WorkerCount, ScanningService,
                                C.getDriver().getVFS());

  SystemInputRegistry SysInputRegistry(FirstSystemInputIndex, Manifest);
  ModuleLookupController LookupController(ModuleDir);
  ScanResultCollector ResultCollector(NumInputs);
  SmallVector<StandaloneDiagList, 0> DiagLists(NumInputs);
  std::atomic<bool> HasError = false;

  std::function<void(size_t, bool)> ScanFn;
  ScanFn = [&](size_t InputIndex, bool IsSystem) {
    auto CC1CommandLine = buildCommandLine(*ScanInputJobs[InputIndex]);
    StandaloneDiagCollector DiagConsumer;

    std::optional<deps::TranslationUnitDeps> TUDeps;
    {
      auto WorkerHandle = WorkerPool.scopedAcquire();
      deps::FullDependencyConsumer FullDepsConsumer(WorkerHandle->SeenModules);
      if (WorkerHandle->Worker->computeDependencies(
              ".", CC1CommandLine, FullDepsConsumer, LookupController,
              DiagConsumer))
        TUDeps = FullDepsConsumer.takeTranslationUnitDeps();
    }

    // Always capture diagnostics, since even successful scans may produce
    // warnings or notes.
    DiagLists[InputIndex] = DiagConsumer.takeDiagnostics();

    if (!TUDeps) {
      HasError.store(true, std::memory_order_relaxed);
      return;
    }

    // Enqueue scans for newly seen system modules required by this TU.
    for (auto SysInputIndex :
         SysInputRegistry.getNewSystemInputs(TUDeps->NamedModuleDeps))
      ThreadPool->async(
          [&ScanFn, SysInputIndex]() { ScanFn(SysInputIndex, true); });

    ResultCollector.handleTUResult(std::move(*TUDeps), IsSystem, InputIndex);
  };

  // Initiate the dependency scan with all user inputs.
  for (size_t I = 0; I < FirstSystemInputIndex; ++I)
    ThreadPool->async([&ScanFn, I]() { ScanFn(I, /*IsSystem*/ false); });
  ThreadPool->wait();

  // Report the diagnostics for each dependency scan.
  StandaloneDiagReporter DiagReporter(C.getDriver().getDiags());
  for (auto &DiagsList : DiagLists)
    DiagReporter.Report(std::move(DiagsList));

  if (HasError)
    return std::nullopt;

  return ResultCollector.takeScanResults();
}

namespace {

class MDGNode;
class MDGEdge;
using MDGNodeBase = llvm::DGNode<MDGNode, MDGEdge>;
using MDGEdgeBase = llvm::DGEdge<MDGNode, MDGEdge>;
using ModuleDependencyGraphBase = llvm::DirectedGraph<MDGNode, MDGEdge>;

/// Abstract base class for all node kinds in the module dependency graph.
class MDGNode : public MDGNodeBase {
public:
  enum class NodeKind {
    Root,
    ClangModule,
    NamedModule,
    NonModule,
  };

  explicit MDGNode(NodeKind Kind) : Kind(Kind) {}
  virtual ~MDGNode() = 0;

  /// Returns this node's kind.
  NodeKind getKind() const { return Kind; }

  /// Returns this node's Clang module dependencies.
  virtual ArrayRef<deps::ModuleID> getClangDeps() const { return {}; }

  /// Returns this node's C++ named module dependencies.
  virtual ArrayRef<std::string> getNamedDeps() const { return {}; }

private:
  const NodeKind Kind;
};

MDGNode::~MDGNode() {}

/// Represents the root node of the module dependency graph.
///
/// The root node only serves as an entry point for graph traversal.
/// It should have an edge to each node that would otherwise have no incoming
/// edges, ensuring there is always a path from the root to any node in the
/// graph.
/// There should be exactly one such root node in a given graph.
class RootMDGNode final : public MDGNode {
public:
  /// Define classof to be able to use isa<>, cast<>, dyn_cast<>, etc.
  static bool classof(const MDGNode *N) {
    return N->getKind() == NodeKind::Root;
  }

private:
  // Only allow the graph itself to creates its own single root node.
  friend class ModuleDependencyGraph;

  RootMDGNode() : MDGNode(NodeKind::Root) {}
};

class TranslationUnitMDGNode : public MDGNode {
protected:
  TranslationUnitMDGNode(NodeKind K, const InputDependencies &D)
      : MDGNode(K), InputDeps(D) {}

public:
  StringRef getFilename() const {
    assert(!InputDeps.FileDeps.empty() &&
           "Expected input itself to be the first file dependency.");
    return InputDeps.FileDeps.front();
  }

  ArrayRef<deps::ModuleID> getClangDeps() const final {
    return InputDeps.ClangModuleDeps;
  }

  ArrayRef<std::string> getNamedDeps() const final {
    return InputDeps.NamedModuleDeps;
  }

  const InputDependencies &InputDeps;
};

/// Subclass of MDGNode representing a translation unit that provides no
/// module of any kind.
class NonModuleMDGNode final : public TranslationUnitMDGNode {
public:
  explicit NonModuleMDGNode(const InputDependencies &InputDeps)
      : TranslationUnitMDGNode(NodeKind::NonModule, InputDeps) {}

  /// Define classof to be able to use isa<>, cast<>, dyn_cast<>, etc.
  static bool classof(const MDGNode *N) {
    return N->getKind() == NodeKind::NonModule;
  }
};

/// Subclass of MDGNode representing a translation unit that provides a C++20
/// named module interface unit.
class CXXNamedModuleMDGNode final : public TranslationUnitMDGNode {
public:
  explicit CXXNamedModuleMDGNode(const InputDependencies &InputDeps)
      : TranslationUnitMDGNode(NodeKind::NamedModule, InputDeps) {}

  const deps::ModuleID &getModuleID() const { return InputDeps.ID; };

  /// Define classof to be able to use isa<>, cast<>, dyn_cast<>, etc.
  static bool classof(const MDGNode *N) {
    return N->getKind() == NodeKind::NamedModule;
  }
};

/// Subclass of MDGNode representing a Clang module unit.
class ClangModuleMDGNode final : public MDGNode {
public:
  explicit ClangModuleMDGNode(const deps::ModuleDeps &ClangModuleDeps)
      : MDGNode(NodeKind::ClangModule), ModuleDeps(ClangModuleDeps) {}

  /// Define classof to be able to use isa<>, cast<>, dyn_cast<>, etc.
  static bool classof(const MDGNode *N) {
    return N->getKind() == NodeKind::ClangModule;
  }
  const deps::ModuleID &getModuleID() const { return ModuleDeps.ID; }

  ArrayRef<deps::ModuleID> getClangDeps() const override {
    return ModuleDeps.ClangModuleDeps;
  }

  const deps::ModuleDeps &ModuleDeps;
};

/// Represents an import relation in the module dependency graph, directed
/// from the importer to the imported module.
class MDGEdge : public MDGEdgeBase {
public:
  explicit MDGEdge(MDGNode &N) : MDGEdgeBase(N) {}
  MDGEdge() = delete;
};

/// A directed graph describing the full dependency relations of this
/// compilation.
///
/// The graph owns all of its nodes and edges.
/// The graph's root node is initialized on construction.
class ModuleDependencyGraph : public ModuleDependencyGraphBase {
public:
  ModuleDependencyGraph() {
    Root = new (Alloc.Allocate(sizeof(RootMDGNode), alignof(RootMDGNode)))
        RootMDGNode();
    addNode(*Root);
  }

  MDGNode *getRoot() { return Root; }
  const MDGNode *getRoot() const { return Root; }

  llvm::BumpPtrAllocator &getAllocator() { return Alloc; }

private:
  llvm::BumpPtrAllocator Alloc;
  RootMDGNode *Root = nullptr;
};

} // anonymous namespace

/// Allocation helper using the graph's allocator.
template <typename MDGComponent, typename... Args>
static MDGComponent *makeWithAlloc(llvm::BumpPtrAllocator &Alloc,
                                   Args &&...args) {
  return new (Alloc.Allocate(sizeof(MDGComponent), alignof(MDGComponent)))
      MDGComponent(std::forward<Args>(args)...);
}

/// Builds all Clang module nodes from \c ClangModuleDeps for \c Graph and
/// registers them in \c ClangModuleMap.
static void buildClangModuleNodes(
    ModuleDependencyGraph &Graph, ArrayRef<deps::ModuleDeps> ClangModuleDeps,
    llvm::DenseMap<deps::ModuleID, ClangModuleMDGNode *> &ClangModuleMap) {
  auto &Alloc = Graph.getAllocator();
  for (auto &M : ClangModuleDeps) {
    auto *Node = makeWithAlloc<ClangModuleMDGNode>(Alloc, M);
    Graph.addNode(*Node);
    const auto [It, Inserted] = ClangModuleMap.try_emplace(M.ID, Node);
    assert(Inserted && "Duplicate Clang module in scan result.");
  }
}

/// Builds translation unit nodes from \c InputDeps for \c Graph and registers
/// all named module nodes in \c NamedModuleMap.
///
/// \returns true on success, if no duplicate modules are detected.
static bool buildTranslationUnitNodes(
    ModuleDependencyGraph &Graph,
    ArrayRef<std::optional<InputDependencies>> InputDeps,
    llvm::DenseMap<StringRef, CXXNamedModuleMDGNode *> &NamedModuleMap,
    DiagnosticsEngine &Diags) {
  auto &Alloc = Graph.getAllocator();
  bool HasDuplicate = false;

  for (auto &Dep : InputDeps) {
    if (!Dep)
      continue;

    MDGNode *Node = nullptr;
    if (Dep->ID.ModuleName.empty()) {
      // If there is no module name, this is a regular non-module TU.
      Node = makeWithAlloc<NonModuleMDGNode>(Alloc, *Dep);
    } else {
      // There is a module name; this is a named module interface unit.
      Node = makeWithAlloc<CXXNamedModuleMDGNode>(Alloc, *Dep);
      const auto [It, Inserted] = NamedModuleMap.try_emplace(
          Dep->ID.ModuleName, static_cast<CXXNamedModuleMDGNode *>(Node));
      if (!Inserted) {
        // We have multiple source files which define the same module.
        Diags.Report(diag::err_mod_graph_named_module_redefinition)
            << Dep->ID.ModuleName << It->second->InputDeps.FileDeps.front()
            << Dep->FileDeps.front();
        HasDuplicate = true;
      }
    }

    Graph.addNode(*Node);
  }

  return !HasDuplicate;
}

/// Adds edges from \c Importer to nodes referenced in \c Map for each
/// dependency in \c Dependencies.
template <typename DepTy, typename MapTy>
static void addNodeEdges(MDGNode &Importer, ArrayRef<DepTy> Dependencies,
                         MapTy &NodeMap,
                         llvm::SmallPtrSetImpl<MDGNode *> &HasIncoming,
                         llvm::BumpPtrAllocator &Alloc) {
  for (const auto &Dep : Dependencies) {
    if (auto It = NodeMap.find(Dep); It != NodeMap.end()) {
      // TODO: For imports to unknown modules, check if a prebuilt module is
      // provided via -fmodule-file.
      // FIXME: TranslationUnitDeps::PrebuiltModuleDeps does currently not
      // provide this information for named modules provided via
      // -fmodule-file.
      HasIncoming.insert(It->second);
      auto *Edge = makeWithAlloc<MDGEdge>(Alloc, *It->second);
      Importer.addEdge(*Edge);
    }
  }
}

/// Connects all nodes in \c Graph to their dependencies and links the root
/// node to nodes with otherwise no incoming edges.
static void connectGraphNodes(
    ModuleDependencyGraph &Graph,
    const llvm::DenseMap<deps::ModuleID, ClangModuleMDGNode *> &ClangModuleMap,
    const llvm::DenseMap<StringRef, CXXNamedModuleMDGNode *> &NamedModuleMap) {
  auto &Alloc = Graph.getAllocator();

  llvm::SmallPtrSet<MDGNode *, 16> HasIncoming;
  HasIncoming.reserve(Graph.size());

  for (auto *Node : Graph) {
    addNodeEdges(*Node, Node->getClangDeps(), ClangModuleMap, HasIncoming,
                 Alloc);
    addNodeEdges(*Node, Node->getNamedDeps(), NamedModuleMap, HasIncoming,
                 Alloc);
  }

  // Link the root node to all other nodes with no incoming edges.
  assert(*Graph.begin() == Graph.getRoot() &&
         "Expected root node to be first in graph iteration order!");
  auto NodesWithoutRoot = llvm::drop_begin(Graph);
  for (auto *Node : NodesWithoutRoot) {
    if (!HasIncoming.contains(Node)) {
      auto *Edge = makeWithAlloc<MDGEdge>(Alloc, *Node);
      Graph.getRoot()->addEdge(*Edge);
    }
  }
}

/// Construct a module dependency graph from the scan result.
static std::optional<ModuleDependencyGraph>
buildModuleDependencyGraph(DependencyScanResult &ScanResult,
                           DiagnosticsEngine &Diags) {
  ModuleDependencyGraph Graph;

  // Lookup maps, used for connecting the nodes.
  llvm::DenseMap<deps::ModuleID, ClangModuleMDGNode *> ClangModuleMap;
  llvm::DenseMap<StringRef, CXXNamedModuleMDGNode *> NamedModuleMap;

  buildClangModuleNodes(Graph, ScanResult.ClangModuleDeps, ClangModuleMap);
  if (!buildTranslationUnitNodes(Graph, ScanResult.InputDeps, NamedModuleMap,
                                 Diags))
    return std::nullopt;
  connectGraphNodes(Graph, ClangModuleMap, NamedModuleMap);

  return Graph;
}

namespace llvm {

/// Non-const versions of the GraphTraits specializations for ModuleDepGraph.
template <> struct GraphTraits<MDGNode *> {
  using NodeRef = MDGNode *;

  static NodeRef MDGGetTargetNode(MDGEdgeBase *E) {
    return &E->getTargetNode();
  }

  using ChildIteratorType =
      mapped_iterator<MDGNode::iterator, decltype(&MDGGetTargetNode)>;
  using ChildEdgeIteratorType = MDGNode::iterator;

  static NodeRef getEntryNode(NodeRef N) { return N; }

  static ChildIteratorType child_begin(NodeRef N) {
    return ChildIteratorType(N->begin(), &MDGGetTargetNode);
  }

  static ChildIteratorType child_end(NodeRef N) {
    return ChildIteratorType(N->end(), &MDGGetTargetNode);
  }

  static ChildEdgeIteratorType child_edge_begin(NodeRef N) {
    return N->begin();
  }
  static ChildEdgeIteratorType child_edge_end(NodeRef N) { return N->end(); }
};

template <>
struct GraphTraits<ModuleDependencyGraph *> : GraphTraits<MDGNode *> {
  using GraphRef = ModuleDependencyGraph *;
  using NodeRef = MDGNode *;

  using nodes_iterator = ModuleDependencyGraph::iterator;

  static NodeRef getEntryNode(GraphRef G) { return G->getRoot(); }

  static nodes_iterator nodes_begin(GraphRef G) { return G->begin(); }

  static nodes_iterator nodes_end(GraphRef G) { return G->end(); }
};

/// Const versions of the GraphTraits specializations for ModuleDepGraph.
template <> struct GraphTraits<const MDGNode *> {
  using NodeRef = const MDGNode *;

  static NodeRef MDGGetTargetNode(const MDGEdgeBase *E) {
    return &E->getTargetNode();
  }

  using ChildIteratorType =
      mapped_iterator<MDGNode::const_iterator, decltype(&MDGGetTargetNode)>;
  using ChildEdgeIteratorType = MDGNode::const_iterator;

  static NodeRef getEntryNode(NodeRef N) { return N; }

  static ChildIteratorType child_begin(NodeRef N) {
    return ChildIteratorType(N->begin(), &MDGGetTargetNode);
  }

  static ChildIteratorType child_end(NodeRef N) {
    return ChildIteratorType(N->end(), &MDGGetTargetNode);
  }

  static ChildEdgeIteratorType child_edge_begin(NodeRef N) {
    return N->begin();
  }

  static ChildEdgeIteratorType child_edge_end(NodeRef N) { return N->end(); }
};

template <>
struct GraphTraits<const ModuleDependencyGraph *>
    : GraphTraits<const MDGNode *> {
  using GraphRef = const ModuleDependencyGraph *;
  using NodeRef = const MDGNode *;

  using nodes_iterator = ModuleDependencyGraph::const_iterator;

  static NodeRef getEntryNode(GraphRef G) { return G->getRoot(); }

  static nodes_iterator nodes_begin(GraphRef G) { return G->begin(); }

  static nodes_iterator nodes_end(GraphRef G) { return G->end(); }
};

template <>
struct DOTGraphTraits<const ModuleDependencyGraph *> : DefaultDOTGraphTraits {
  explicit DOTGraphTraits(bool IsSimple = false)
      : DefaultDOTGraphTraits(IsSimple) {}

  static std::string getGraphName(const ModuleDependencyGraph *) {
    return "Module Dependency Graph";
  }

  static std::string getGraphProperties(const ModuleDependencyGraph *) {
    return "\tnode [colorscheme=pastel13,style=filled,shape=Mrecord];\n\tedge "
           "[dir=\"back\"];\n";
  }

  static bool isNodeHidden(const MDGNode *N, const ModuleDependencyGraph *G) {
    assert(N && "Node must not be null");
    return isa<RootMDGNode>(N);
  }

  static std::string getNodeIdentifier(const MDGNode *N,
                                       const ModuleDependencyGraph *) {
    assert(N && "Node must not be null");
    return llvm::TypeSwitch<const MDGNode *, std::string>(N)
        .Case<ClangModuleMDGNode>([](const ClangModuleMDGNode *Node) {
          const auto &ID = Node->getModuleID();
          return (Twine(ID.ModuleName) + ":" + ID.ContextHash).str();
        })
        .Case<CXXNamedModuleMDGNode>([](const CXXNamedModuleMDGNode *Node) {
          return Node->getModuleID().ModuleName;
        })
        .Case<NonModuleMDGNode>(
            [](const NonModuleMDGNode *Node) { return Node->getFilename(); });
  }

  static std::string getNodeLabel(const MDGNode *N,
                                  const ModuleDependencyGraph *) {
    assert(N && "Node must not be null");
    SmallString<128> Buf;
    raw_svector_ostream OS(Buf);

    auto PrintModuleKind = [&](StringRef Kind) { OS << "Kind: " << Kind; };
    auto PrintModuleName = [&](StringRef Name) {
      OS << "Module name: " << Name;
    };
    auto PrintFilename = [&](StringRef Filename) {
      OS << "Filename: " << Filename;
    };
    auto PrintInputOrigin = [&](bool IsSystem) {
      OS << "Input origin: " << (IsSystem ? "System" : "User");
    };
    auto PrintContextHash = [&](StringRef Hash) { OS << "Hash: " << Hash; };

    llvm::TypeSwitch<const MDGNode *>(N)
        .Case<ClangModuleMDGNode>([&](const ClangModuleMDGNode *Node) {
          PrintModuleKind("Clang module");
          OS << " \\| ";
          PrintModuleName(Node->getModuleID().ModuleName);
          OS << " \\| ";
          OS << "Modulemap file: " << Node->ModuleDeps.ClangModuleMapFile;
          OS << " \\| ";
          PrintInputOrigin(Node->ModuleDeps.IsSystem);
          OS << " \\| ";
          PrintContextHash(Node->getModuleID().ContextHash);
        })
        .Case<CXXNamedModuleMDGNode>([&](const CXXNamedModuleMDGNode *Node) {
          PrintModuleKind("C++ named module");
          OS << " \\| ";
          PrintModuleName(Node->getModuleID().ModuleName);
          OS << " \\| ";
          PrintFilename(Node->getFilename());
          OS << " \\| ";
          PrintInputOrigin(Node->InputDeps.IsSystem);
          OS << " \\| ";
          PrintContextHash(Node->getModuleID().ContextHash);
        })
        .Case<NonModuleMDGNode>([&](const NonModuleMDGNode *Node) {
          PrintModuleKind("Non-module");
          OS << " \\| ";
          PrintFilename(Node->getFilename());
        });

    return std::string(OS.str());
  }

  static std::string getNodeAttributes(const MDGNode *N,
                                       const ModuleDependencyGraph *) {
    assert(N && "Node must not be null");
    return llvm::TypeSwitch<const MDGNode *, std::string>(N)
        .Case<ClangModuleMDGNode>(
            [&](const ClangModuleMDGNode *) { return "fillcolor=1"; })
        .Case<CXXNamedModuleMDGNode>(
            [&](const CXXNamedModuleMDGNode *) { return "fillcolor=2"; })
        .Case<NonModuleMDGNode>(
            [&](const NonModuleMDGNode *) { return "fillcolor=3"; });
  }
};

/// GraphWriter specialization for ModuleDepGraph.
///
/// Uses human-readable identifiers instead of raw pointers and separates node
/// definitions from import edges for a more remark-friendly output.
template <>
class GraphWriter<const ModuleDependencyGraph *>
    : public GraphWriterBase<const ModuleDependencyGraph *,
                             GraphWriter<const ModuleDependencyGraph *>> {
public:
  using GraphType = const ModuleDependencyGraph *;
  using Base = GraphWriterBase<GraphType, GraphWriter<GraphType>>;

  GraphWriter(llvm::raw_ostream &O, const GraphType &G, bool IsSimple)
      : Base(O, G, IsSimple) {}

  void writeNodes();

private:
  using Base::DOTTraits;
  using Base::GTraits;
  using Base::NodeRef;

  DenseMap<NodeRef, std::string> NodeIDMap;

  void writeNodeDefinitions(ArrayRef<NodeRef> Nodes);
  void writeNodeRelations(ArrayRef<NodeRef> Nodes);
};

void llvm::GraphWriter<const ModuleDependencyGraph *>::writeNodes() {
  auto IsNodeVisible = [&](NodeRef N) { return !DTraits.isNodeHidden(N, G); };
  const auto VisibleNodeRange = make_filter_range(nodes(G), IsNodeVisible);
  const SmallVector<NodeRef, 0> VisibleNodes(VisibleNodeRange);

  writeNodeDefinitions(VisibleNodes);
  writeNodeRelations(VisibleNodes);
}

void llvm::GraphWriter<const ModuleDependencyGraph *>::writeNodeDefinitions(
    ArrayRef<NodeRef> Nodes) {
  for (const auto *Node : Nodes) {
    const auto NodeID = DTraits.getNodeIdentifier(Node, G);
    const auto NodeLabel = DTraits.getNodeLabel(Node, G);
    O << "\t\"" << DOT::EscapeString(NodeID) << "\" [ "
      << DTraits.getNodeAttributes(Node, G) << ",label=\"{ "
      << DOT::EscapeString(NodeLabel) << " }\"];\n";
    NodeIDMap.try_emplace(Node, std::move(NodeID));
  }
  O << "\n";
}

void llvm::GraphWriter<const ModuleDependencyGraph *>::writeNodeRelations(
    ArrayRef<NodeRef> Nodes) {
  for (const auto *Node : Nodes) {
    const auto &SourceNodeID = NodeIDMap.at(Node);
    for (const auto *Edge : Node->getEdges()) {
      const auto *TargetNode = GTraits::MDGGetTargetNode(Edge);
      const auto &TargetNodeID = NodeIDMap.at(TargetNode);
      O << "\t\"" << DOT::EscapeString(SourceNodeID) << "\" -> \""
        << DOT::EscapeString(TargetNodeID) << "\";\n";
    }
  }
}

} // namespace llvm

/// Adds each system include directory in \p SystemIncludeDirs to \p Job's
/// arguments.
static void
addSystemIncludeDirsFromManifest(Compilation &C, Command &Job,
                                 ArrayRef<std::string> SystemIncludeDirs) {
  const auto &TC = Job.getCreator().getToolChain();
  const auto &TCArgs = C.getArgsForToolChain(
      &TC, /*BoundArch*/ "", Job.getSource().getOffloadingDeviceKind());
  auto &CC1Args = Job.getArguments();

  for (const auto &IncludeDir : SystemIncludeDirs)
    TC.addSystemInclude(TCArgs, CC1Args, IncludeDir);
}

/// Applies local module arguments from the \c Manifest to the corresponding
/// system input jobs in \c ScanJobs.
static void applyLocalArgsFromManifest(Compilation &C, JobVector &ScanJobs,
                                       size_t FirstSystemInputIndex,
                                       const StdModuleManifest &Manifest) {
  auto SystemInputJobs = ArrayRef(ScanJobs).slice(FirstSystemInputIndex);
  for (auto &&[Job, ManifestEntry] :
       llvm::zip_equal(SystemInputJobs, Manifest.ModuleEntries)) {
    const auto &LocalArgs = ManifestEntry.LocalArgs;
    if (LocalArgs)
      addSystemIncludeDirsFromManifest(C, *Job, LocalArgs->SystemIncludeDirs);
  }
}

/// Computes the -fmodule-cache-path for this compilation.
static SmallString<128> getModuleCachePath(DerivedArgList &Args) {
  SmallString<128> Path;
  if (const auto *A = Args.getLastArg(options::OPT_fmodules_cache_path))
    Path = A->getValue();
  else
    driver::Driver::getDefaultModuleCachePath(Path);
  return Path;
}

void driver::modules::planDriverManagedModuleCompilation(
    Compilation &C, const StdModuleManifest &Manifest) {
  llvm::PrettyStackTraceString CrashInfo("Planning modules build.");
  auto &Diags = C.getDriver().getDiags();

  auto [ScanInputJobs, OtherJobs] =
      splitCommandsByScanEligibility(C.getJobs().takeJobs());

  const size_t SystemInputCount = Manifest.ModuleEntries.size();
  const size_t FirstSystemInputIndex = ScanInputJobs.size() - SystemInputCount;

#ifndef NDEBUG
  // System module inputs are appended to the end of the compilation input list,
  // in the same order as they appear in the standard module manifest.
  // We assume these manifest-provided inputs are appended last.
  // If this assumption ever breaks, explicitly partition the jobs by matching
  // their inputs against the manifest paths.
  const auto SysInputJobsForScan =
      ArrayRef(ScanInputJobs).take_back(SystemInputCount);
  for (const auto &[Job, ManifestEntry] :
       llvm::zip_equal(SysInputJobsForScan, Manifest.ModuleEntries)) {
    const auto &InputInfos = Job->getInputInfos();
    assert(InputInfos.size() == 1 && "Expected exactly one dependency "
                                     "scanning input for each system module");
    assert(InputInfos.front().getFilename() == ManifestEntry.SourcePath &&
           "System module input order should match order in manifest!");
  }
#endif

  // Apply manifest-specified local arguments before scanning as they may affect
  // the scan results.
  applyLocalArgsFromManifest(C, ScanInputJobs, FirstSystemInputIndex, Manifest);

  const auto ModuleCachePath = getModuleCachePath(C.getArgs());

  // Run the dependency scan.
  auto ScanResults = scanDependencies(
      ScanInputJobs, Manifest, FirstSystemInputIndex, C, ModuleCachePath);
  if (!ScanResults) {
    Diags.Report(diag::err_failed_dependency_scan);
    return;
  }

  // TODO: Remove driver jobs for module inputs generated from the standard
  // library manifest that are unused in this compilation (i.e., each job
  // corresponding to a std::nullopt in ScanResults).

  // TODO: Generate driver jobs for each Clang module and update the other
  // driver jobs with the scan-generated command lines.

  // Construct the module dependency graph.
  // TODO: Attach all jobs to the graph during construction.
  auto MaybeModuleGraph = buildModuleDependencyGraph(*ScanResults, Diags);
  if (!MaybeModuleGraph) {
    Diags.Report(diag::err_building_dependency_graph);
    return;
  }
  Diags.Report(diag::remark_printing_module_graph);
  if (!Diags.isLastDiagnosticIgnored())
    llvm::WriteGraph<const ModuleDependencyGraph *>(llvm::errs(),
                                                    &(*MaybeModuleGraph));

  // TODO: Detect cyclic dependencies in the module dependency graph.

  // TODO: Update each driver job's command line to emit or pass-in the correct
  // module files.

  // Merge the jobs back into the compilation's job list.
  for (auto &Job :
       llvm::concat<std::unique_ptr<Command>>(ScanInputJobs, OtherJobs))
    C.addCommand(std::move(Job));
}
