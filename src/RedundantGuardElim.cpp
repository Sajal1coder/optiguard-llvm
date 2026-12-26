#include "RedundantGuardElim.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Local.h"

#include <optional>
#include <utility>

#define DEBUG_TYPE "optiguard-dce"

STATISTIC(NumGuardsEliminated,
          "Number of redundant guards and bounds checks eliminated");

using namespace llvm;

namespace {

struct KnownPredicate {
  CmpInst::Predicate Pred;
  Value *LHS;
  Value *RHS;
};

struct ClosedInterval {
  APInt Lo;
  APInt Hi;
  bool IsSigned;
  bool IsEmpty;
};

/// Construct an exact closed integer interval for `x <Pred> C` on relational
/// predicates (SLT, SLE, SGT, SGE, ULT, ULE, UGT, UGE). Returns std::nullopt
/// for EQ/NE (handled directly).
std::optional<ClosedInterval> buildInterval(CmpInst::Predicate Pred,
                                            const APInt &C) {
  const unsigned BW = C.getBitWidth();
  if (BW == 0)
    return std::nullopt;

  switch (Pred) {
  case CmpInst::ICMP_SLT: {
    APInt MinS = APInt::getSignedMinValue(BW);
    if (C == MinS)
      return ClosedInterval{MinS, MinS, true, true};
    return ClosedInterval{MinS, C - 1, true, false};
  }
  case CmpInst::ICMP_SLE:
    return ClosedInterval{APInt::getSignedMinValue(BW), C, true, false};
  case CmpInst::ICMP_SGT: {
    APInt MaxS = APInt::getSignedMaxValue(BW);
    if (C == MaxS)
      return ClosedInterval{MaxS, MaxS, true, true};
    return ClosedInterval{C + 1, MaxS, true, false};
  }
  case CmpInst::ICMP_SGE:
    return ClosedInterval{C, APInt::getSignedMaxValue(BW), true, false};
  case CmpInst::ICMP_ULT: {
    APInt MinU = APInt::getMinValue(BW);
    if (C == MinU)
      return ClosedInterval{MinU, MinU, false, true};
    return ClosedInterval{MinU, C - 1, false, false};
  }
  case CmpInst::ICMP_ULE:
    return ClosedInterval{APInt::getMinValue(BW), C, false, false};
  case CmpInst::ICMP_UGT: {
    APInt MaxU = APInt::getMaxValue(BW);
    if (C == MaxU)
      return ClosedInterval{MaxU, MaxU, false, true};
    return ClosedInterval{C + 1, MaxU, false, false};
  }
  case CmpInst::ICMP_UGE:
    return ClosedInterval{C, APInt::getMaxValue(BW), false, false};
  default:
    return std::nullopt;
  }
}

bool intervalContains(const ClosedInterval &Outer,
                      const ClosedInterval &Inner) {
  if (Inner.IsEmpty)
    return true;
  if (Outer.IsEmpty)
    return false;
  if (Outer.IsSigned != Inner.IsSigned)
    return false;
  if (Outer.IsSigned)
    return Outer.Lo.sle(Inner.Lo) && Inner.Hi.sle(Outer.Hi);
  return Outer.Lo.ule(Inner.Lo) && Inner.Hi.ule(Outer.Hi);
}

bool predicateImpliesConst(CmpInst::Predicate KP, const APInt &KC,
                           CmpInst::Predicate TP, const APInt &TC) {
  if (KC.getBitWidth() != TC.getBitWidth())
    return false;

  // Known x == KC implies target iff KC satisfies target against TC.
  if (KP == CmpInst::ICMP_EQ)
    return ICmpInst::compare(KC, TC, TP);

  // Target x != TC is implied iff x == TC violates the known predicate.
  if (TP == CmpInst::ICMP_NE)
    return !ICmpInst::compare(TC, KC, KP);

  // Known x != KC only implies x != TC (handled above) unless KC/TC domain
  // collapses to a single value (1-bit integer).
  if (KP == CmpInst::ICMP_NE) {
    if (KC.getBitWidth() == 1)
      return ICmpInst::compare(~KC, TC, TP);
    return false;
  }

  auto KRange = buildInterval(KP, KC);
  if (!KRange)
    return false;

  if (TP == CmpInst::ICMP_EQ) {
    // Only possible if KRange is a singleton equal to TC.
    return !KRange->IsEmpty && KRange->Lo == TC && KRange->Hi == TC;
  }

  auto TRange = buildInterval(TP, TC);
  if (!TRange)
    return false;

  return intervalContains(*TRange, *KRange);
}

bool directImplies(const KnownPredicate &K, CmpInst::Predicate TP, Value *TL,
                   Value *TR) {
  // Check exact operand match
  if (K.LHS == TL && K.RHS == TR) {
    if (K.Pred == TP)
      return true;
    if (K.Pred == CmpInst::ICMP_EQ)
      return CmpInst::isTrueWhenEqual(TP);
    switch (K.Pred) {
    case CmpInst::ICMP_SLT:
      return TP == CmpInst::ICMP_SLE || TP == CmpInst::ICMP_NE;
    case CmpInst::ICMP_SGT:
      return TP == CmpInst::ICMP_SGE || TP == CmpInst::ICMP_NE;
    case CmpInst::ICMP_ULT:
      return TP == CmpInst::ICMP_ULE || TP == CmpInst::ICMP_NE;
    case CmpInst::ICMP_UGT:
      return TP == CmpInst::ICMP_UGE || TP == CmpInst::ICMP_NE;
    default:
      break;
    }
  }

  // Constant-bound comparison on the exact same SSA LHS value
  if (K.LHS == TL) {
    if (auto *KC = dyn_cast<ConstantInt>(K.RHS)) {
      if (auto *TC = dyn_cast<ConstantInt>(TR))
        return predicateImpliesConst(K.Pred, KC->getValue(), TP,
                                     TC->getValue());
    }
  }

  return false;
}

bool predicatePairImplies(const KnownPredicate &K, CmpInst::Predicate TP,
                          Value *TL, Value *TR) {
  if (directImplies(K, TP, TL, TR))
    return true;
  if (directImplies(K, CmpInst::getSwappedPredicate(TP), TR, TL))
    return true;

  KnownPredicate KSwapped{CmpInst::getSwappedPredicate(K.Pred), K.RHS, K.LHS};
  if (directImplies(KSwapped, TP, TL, TR))
    return true;
  if (directImplies(KSwapped, CmpInst::getSwappedPredicate(TP), TR, TL))
    return true;

  return false;
}

struct RelEdge {
  Value *To;
  bool Strict; // true for '<', false for '<=' or '=='
};

enum class RelDomain { EqOnly, Signed, Unsigned };

void collectRelEdges(ArrayRef<KnownPredicate> Facts, RelDomain Domain,
                     DenseMap<Value *, SmallVector<RelEdge, 4>> &Adj) {
  for (const KnownPredicate &F : Facts) {
    if (F.Pred == CmpInst::ICMP_EQ) {
      Adj[F.LHS].push_back({F.RHS, false});
      Adj[F.RHS].push_back({F.LHS, false});
      continue;
    }
    if (Domain == RelDomain::Signed) {
      if (F.Pred == CmpInst::ICMP_SLT)
        Adj[F.LHS].push_back({F.RHS, true});
      else if (F.Pred == CmpInst::ICMP_SLE)
        Adj[F.LHS].push_back({F.RHS, false});
      else if (F.Pred == CmpInst::ICMP_SGT)
        Adj[F.RHS].push_back({F.LHS, true});
      else if (F.Pred == CmpInst::ICMP_SGE)
        Adj[F.RHS].push_back({F.LHS, false});
    } else if (Domain == RelDomain::Unsigned) {
      if (F.Pred == CmpInst::ICMP_ULT)
        Adj[F.LHS].push_back({F.RHS, true});
      else if (F.Pred == CmpInst::ICMP_ULE)
        Adj[F.LHS].push_back({F.RHS, false});
      else if (F.Pred == CmpInst::ICMP_UGT)
        Adj[F.RHS].push_back({F.LHS, true});
      else if (F.Pred == CmpInst::ICMP_UGE)
        Adj[F.RHS].push_back({F.LHS, false});
    }
  }
}

/// BFS over the dominating relational graph checking whether `Src` reaches
/// `Dst`, optionally requiring at least one strict `<` edge along the path.
bool relReachable(const DenseMap<Value *, SmallVector<RelEdge, 4>> &Adj,
                  Value *Src, Value *Dst, bool RequireStrict) {
  if (Src == Dst && !RequireStrict)
    return true;

  // Track best state per node: bit 0 = reached non-strict, bit 1 = reached strict
  DenseMap<Value *, unsigned> Seen;
  SmallVector<std::pair<Value *, bool>, 16> Worklist;
  Worklist.push_back({Src, false});
  Seen[Src] = 1U;

  constexpr size_t MaxSteps = 64;
  size_t Steps = 0;

  while (!Worklist.empty() && Steps < MaxSteps) {
    auto [Cur, HasStrict] = Worklist.pop_back_val();
    ++Steps;

    auto It = Adj.find(Cur);
    if (It == Adj.end())
      continue;

    for (const RelEdge &E : It->second) {
      bool NextStrict = HasStrict || E.Strict;
      if (E.To == Dst && (!RequireStrict || NextStrict))
        return true;

      unsigned Flag = NextStrict ? 2U : 1U;
      unsigned &Mask = Seen[E.To];
      if ((Mask & Flag) == 0U) {
        Mask |= Flag;
        Worklist.push_back({E.To, NextStrict});
      }
    }
  }

  return false;
}

/// Check if `Facts` transitively imply `Pred(LHS, RHS)` via equality
/// substitution and relational chains of matching signedness.
bool transitiveImplies(ArrayRef<KnownPredicate> Facts, CmpInst::Predicate Pred,
                       Value *LHS, Value *RHS) {
  if (Facts.empty())
    return false;

  auto checkOrder = [&](RelDomain Domain, Value *Src, Value *Dst,
                        bool Strict) -> bool {
    DenseMap<Value *, SmallVector<RelEdge, 4>> Adj;
    collectRelEdges(Facts, Domain, Adj);
    return relReachable(Adj, Src, Dst, Strict);
  };

  switch (Pred) {
  case CmpInst::ICMP_EQ:
    return checkOrder(RelDomain::EqOnly, LHS, RHS, false);
  case CmpInst::ICMP_SLT:
    return checkOrder(RelDomain::Signed, LHS, RHS, true);
  case CmpInst::ICMP_SLE:
    return checkOrder(RelDomain::Signed, LHS, RHS, false);
  case CmpInst::ICMP_SGT:
    return checkOrder(RelDomain::Signed, RHS, LHS, true);
  case CmpInst::ICMP_SGE:
    return checkOrder(RelDomain::Signed, RHS, LHS, false);
  case CmpInst::ICMP_ULT:
    return checkOrder(RelDomain::Unsigned, LHS, RHS, true);
  case CmpInst::ICMP_ULE:
    return checkOrder(RelDomain::Unsigned, LHS, RHS, false);
  case CmpInst::ICMP_UGT:
    return checkOrder(RelDomain::Unsigned, RHS, LHS, true);
  case CmpInst::ICMP_UGE:
    return checkOrder(RelDomain::Unsigned, RHS, LHS, false);
  case CmpInst::ICMP_NE:
    if (checkOrder(RelDomain::Signed, LHS, RHS, true) ||
        checkOrder(RelDomain::Signed, RHS, LHS, true) ||
        checkOrder(RelDomain::Unsigned, LHS, RHS, true) ||
        checkOrder(RelDomain::Unsigned, RHS, LHS, true)) {
      return true;
    }
    // Check known inequality facts up to equality substitution
    for (const KnownPredicate &F : Facts) {
      if (F.Pred != CmpInst::ICMP_NE)
        continue;
      if ((checkOrder(RelDomain::EqOnly, LHS, F.LHS, false) &&
           checkOrder(RelDomain::EqOnly, RHS, F.RHS, false)) ||
          (checkOrder(RelDomain::EqOnly, LHS, F.RHS, false) &&
           checkOrder(RelDomain::EqOnly, RHS, F.LHS, false))) {
        return true;
      }
    }
    return false;
  default:
    return false;
  }
}

bool isProvenByDominatingFacts(ArrayRef<KnownPredicate> Facts,
                               CmpInst::Predicate Pred, Value *LHS,
                               Value *RHS) {
  for (const KnownPredicate &K : Facts) {
    if (predicatePairImplies(K, Pred, LHS, RHS))
      return true;
  }
  return transitiveImplies(Facts, Pred, LHS, RHS);
}

std::optional<bool> tryProveBranchCondition(
    BranchInst *BI, ArrayRef<KnownPredicate> Facts, LoopInfo &LI,
    ScalarEvolution &SE) {
  auto *ICI = dyn_cast<ICmpInst>(BI->getCondition());
  if (!ICI)
    return std::nullopt;

  CmpInst::Predicate Pred = ICI->getPredicate();
  CmpInst::Predicate InvPred = CmpInst::getInversePredicate(Pred);
  Value *LHS = ICI->getOperand(0);
  Value *RHS = ICI->getOperand(1);

  // 1. Dominator-tree predicate stack (direct, stronger, and transitive)
  if (isProvenByDominatingFacts(Facts, Pred, LHS, RHS))
    return true;
  if (isProvenByDominatingFacts(Facts, InvPred, LHS, RHS))
    return false;

  // 2. ScalarEvolution (SCEV) static proof (handles loop induction bounds)
  if (SE.isSCEVable(LHS->getType()) && SE.isSCEVable(RHS->getType())) {
    const SCEV *LHSSCEV = SE.getSCEV(LHS);
    const SCEV *RHSSCEV = SE.getSCEV(RHS);

    if (SE.isKnownPredicate(Pred, LHSSCEV, RHSSCEV) ||
        SE.isKnownPredicateAt(Pred, LHSSCEV, RHSSCEV, BI)) {
      return true;
    }
    if (SE.isKnownPredicate(InvPred, LHSSCEV, RHSSCEV) ||
        SE.isKnownPredicateAt(InvPred, LHSSCEV, RHSSCEV, BI)) {
      return false;
    }

    // Check loop entry guard only when both operands are loop-invariant so
    // the fact is guaranteed to hold on every iteration of the loop.
    if (Loop *L = LI.getLoopFor(BI->getParent())) {
      if (L->isLoopInvariant(LHS) && L->isLoopInvariant(RHS)) {
        if (SE.isLoopEntryGuardedByCond(L, Pred, LHSSCEV, RHSSCEV))
          return true;
        if (SE.isLoopEntryGuardedByCond(L, InvPred, LHSSCEV, RHSSCEV))
          return false;
      }
    }
  }

  return std::nullopt;
}

KnownPredicate makeCanonicalPredicate(CmpInst::Predicate Pred, Value *LHS,
                                      Value *RHS) {
  if (isa<ConstantInt>(LHS) && !isa<ConstantInt>(RHS))
    return {CmpInst::getSwappedPredicate(Pred), RHS, LHS};
  return {Pred, LHS, RHS};
}

void walkDomTree(DomTreeNode *Node, SmallVectorImpl<KnownPredicate> &Stack,
                 DominatorTree &DT, LoopInfo &LI, ScalarEvolution &SE,
                 SmallVectorImpl<std::pair<BranchInst *, bool>> &ToFold) {
  BasicBlock *BB = Node->getBlock();
  auto *BI = dyn_cast<BranchInst>(BB->getTerminator());

  if (BI && BI->isConditional()) {
    if (auto Proven = tryProveBranchCondition(BI, Stack, LI, SE)) {
      ToFold.push_back({BI, *Proven});
      LLVM_DEBUG(dbgs() << "[optiguard-dce] Proven "
                        << (*Proven ? "true" : "false") << " in %"
                        << BB->getName() << ": " << *BI->getCondition()
                        << "\n");
    }
  }

  // Recurse into dominator-tree children, pushing dominating edge facts.
  for (DomTreeNode *Child : Node->children()) {
    BasicBlock *ChildBB = Child->getBlock();
    bool Pushed = false;

    if (BI && BI->isConditional()) {
      auto *ICI = dyn_cast<ICmpInst>(BI->getCondition());
      BasicBlock *TrueSucc = BI->getSuccessor(0);
      BasicBlock *FalseSucc = BI->getSuccessor(1);

      if (ICI && TrueSucc != FalseSucc) {
        if (DT.dominates(BasicBlockEdge(BB, TrueSucc), ChildBB)) {
          Stack.push_back(makeCanonicalPredicate(
              ICI->getPredicate(), ICI->getOperand(0), ICI->getOperand(1)));
          Pushed = true;
        } else if (DT.dominates(BasicBlockEdge(BB, FalseSucc), ChildBB)) {
          Stack.push_back(makeCanonicalPredicate(
              CmpInst::getInversePredicate(ICI->getPredicate()),
              ICI->getOperand(0), ICI->getOperand(1)));
          Pushed = true;
        }
      }
    }

    walkDomTree(Child, Stack, DT, LI, SE, ToFold);

    if (Pushed)
      Stack.pop_back();
  }
}

} // namespace

namespace optiguard {

PreservedAnalyses RedundantGuardElimPass::run(Function &F,
                                              FunctionAnalysisManager &FAM) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  DominatorTree &DT = FAM.getResult<DominatorTreeAnalysis>(F);
  LoopInfo &LI = FAM.getResult<LoopAnalysis>(F);
  ScalarEvolution &SE = FAM.getResult<ScalarEvolutionAnalysis>(F);

  DomTreeNode *Root = DT.getRootNode();
  if (!Root)
    return PreservedAnalyses::all();

  SmallVector<KnownPredicate, 16> Stack;
  SmallVector<std::pair<BranchInst *, bool>, 16> ToFold;

  walkDomTree(Root, Stack, DT, LI, SE, ToFold);

  if (ToFold.empty())
    return PreservedAnalyses::all();

  bool Changed = false;
  for (auto [BI, ProvenValue] : ToFold) {
    if (!BI->isConditional())
      continue;
    BasicBlock *BB = BI->getParent();
    Value *OldCond = BI->getCondition();
    BI->setCondition(ConstantInt::getBool(BB->getContext(), ProvenValue));
    ConstantFoldTerminator(BB, /*DeleteDeadConditions=*/true);
    RecursivelyDeleteTriviallyDeadInstructions(OldCond);
    ++NumGuardsEliminated;
    Changed = true;
  }

  if (Changed) {
    EliminateUnreachableBlocks(F);
    return PreservedAnalyses::none();
  }

  return PreservedAnalyses::all();
}

} // namespace optiguard
