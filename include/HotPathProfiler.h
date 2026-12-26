#ifndef OPTIGUARD_HOT_PATH_PROFILER_H
#define OPTIGUARD_HOT_PATH_PROFILER_H

#include "llvm/IR/PassManager.h"

namespace optiguard {

/// New Pass Manager ModulePass that injects lightweight, atomic-free
/// per-function basic-block execution counters and registers a module
/// constructor / atexit hook into liboptiguard_rt.a to dump hot-block
/// execution profiles on exit.
class HotPathProfilerPass : public llvm::PassInfoMixin<HotPathProfilerPass> {
public:
  llvm::PreservedAnalyses run(llvm::Module &M,
                              llvm::ModuleAnalysisManager &MAM);

  static bool isRequired() { return false; }
};

} // namespace optiguard

#endif // OPTIGUARD_HOT_PATH_PROFILER_H
