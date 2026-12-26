#include "HotPathProfiler.h"
#include "RedundantGuardElim.h"

#include "llvm/Config/llvm-config.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/Compiler.h"

using namespace llvm;

namespace {

bool parsePipelinePass(StringRef Name, ModulePassManager &MPM,
                       ArrayRef<PassBuilder::PipelineElement> /*Inner*/) {
  if (Name == "optiguard-dce") {
    MPM.addPass(createModuleToFunctionPassAdaptor(
        optiguard::RedundantGuardElimPass()));
    return true;
  }
  if (Name == "optiguard-prof") {
    MPM.addPass(optiguard::HotPathProfilerPass());
    return true;
  }
  return false;
}

bool parseFunctionPipelinePass(
    StringRef Name, FunctionPassManager &FPM,
    ArrayRef<PassBuilder::PipelineElement> /*Inner*/) {
  if (Name == "optiguard-dce") {
    FPM.addPass(optiguard::RedundantGuardElimPass());
    return true;
  }
  return false;
}

void registerOptiGuardCallbacks(PassBuilder &PB) {
  // Explicit opt -passes="optiguard-dce" / "optiguard-prof" support
  PB.registerPipelineParsingCallback(parsePipelinePass);
  PB.registerPipelineParsingCallback(parseFunctionPipelinePass);

  // Automatic execution inside clang -O2 -fpass-plugin=libOptiGuard.so
  PB.registerPeepholeEPCallback(
      [](FunctionPassManager &FPM, OptimizationLevel Level) {
        if (Level != OptimizationLevel::O0)
          FPM.addPass(optiguard::RedundantGuardElimPass());
      });

#if LLVM_VERSION_MAJOR >= 19
  PB.registerOptimizerLastEPCallback([](ModulePassManager &MPM,
                                        OptimizationLevel Level,
                                        ThinOrFullLTOPhase /*Phase*/) {
    if (Level != OptimizationLevel::O0) {
      MPM.addPass(createModuleToFunctionPassAdaptor(
          optiguard::RedundantGuardElimPass()));
    }
  });
#else
  PB.registerOptimizerLastEPCallback(
      [](ModulePassManager &MPM, OptimizationLevel Level) {
        if (Level != OptimizationLevel::O0) {
          MPM.addPass(createModuleToFunctionPassAdaptor(
              optiguard::RedundantGuardElimPass()));
        }
      });
#endif
}

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
  return {LLVM_PLUGIN_API_VERSION, "OptiGuard", "1.0.0",
          registerOptiGuardCallbacks};
}
