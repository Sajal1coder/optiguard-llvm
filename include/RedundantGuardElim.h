#ifndef OPTIGUARD_REDUNDANT_GUARD_ELIM_H
#define OPTIGUARD_REDUNDANT_GUARD_ELIM_H

#include "llvm/IR/PassManager.h"

namespace optiguard {

/// New Pass Manager FunctionPass that eliminates redundant conditional
/// branches and bounds checks implied by dominating guards or loop
/// induction bounds proven via DominatorTree and ScalarEvolution (SCEV).
class RedundantGuardElimPass
    : public llvm::PassInfoMixin<RedundantGuardElimPass> {
public:
  llvm::PreservedAnalyses run(llvm::Function &F,
                              llvm::FunctionAnalysisManager &FAM);

  static bool isRequired() { return false; }
};

} // namespace optiguard

#endif // OPTIGUARD_REDUNDANT_GUARD_ELIM_H
