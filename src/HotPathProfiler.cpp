#include "HotPathProfiler.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

#include <string>

using namespace llvm;

namespace {

constexpr const char *kInitFnName = "__optiguard_init";
constexpr const char *kRegisterFnName = "__optiguard_register";
constexpr const char *kReportFnName = "__optiguard_report";
constexpr const char *kAtexitFnName = "atexit";

struct InstrumentedFunctionInfo {
  Constant *FuncNamePtr;
  Constant *BlockNamesPtr;
  Constant *CounterArrayPtr;
  uint64_t NumBlocks;
};

} // namespace

namespace optiguard {

PreservedAnalyses HotPathProfilerPass::run(Module &M,
                                           ModuleAnalysisManager & /*MAM*/) {
  LLVMContext &Ctx = M.getContext();
  Type *VoidTy = Type::getVoidTy(Ctx);
  Type *I32Ty = Type::getInt32Ty(Ctx);
  Type *I64Ty = Type::getInt64Ty(Ctx);
  PointerType *PtrTy = PointerType::getUnqual(Ctx);

  Constant *Zero64 = ConstantInt::get(I64Ty, 0);
  Constant *One64 = ConstantInt::get(I64Ty, 1);

  SmallVector<InstrumentedFunctionInfo, 16> Instrumented;

  for (Function &F : M) {
    if (F.isDeclaration() || F.isIntrinsic() || F.getName() == kInitFnName)
      continue;

    SmallVector<BasicBlock *, 16> ProfiledBlocks;
    for (BasicBlock &BB : F) {
      auto InsertPt = BB.getFirstInsertionPt();
      if (InsertPt == BB.end())
        continue;
      if (isa<CatchSwitchInst>(*InsertPt))
        continue;
      ProfiledBlocks.push_back(&BB);
    }

    if (ProfiledBlocks.empty())
      continue;

    const uint64_t NumBlocks = static_cast<uint64_t>(ProfiledBlocks.size());
    ArrayType *CounterArrTy = ArrayType::get(I64Ty, NumBlocks);
    ArrayType *NamesArrTy = ArrayType::get(PtrTy, NumBlocks);

    // Zero-initialized per-function basic-block execution counter array
    auto *CounterGV = new GlobalVariable(
        M, CounterArrTy, /*isConstant=*/false, GlobalValue::PrivateLinkage,
        ConstantAggregateZero::get(CounterArrTy),
        "__optiguard_cnt_" + F.getName().str());
    CounterGV->setAlignment(Align(8));

    IRBuilder<> GlobalBuilder(Ctx);
    SmallVector<Constant *, 16> BlockNamePtrs;
    BlockNamePtrs.reserve(NumBlocks);

    for (uint64_t Idx = 0; Idx < NumBlocks; ++Idx) {
      BasicBlock *BB = ProfiledBlocks[Idx];
      std::string BlockLabel = BB->hasName()
                                   ? BB->getName().str()
                                   : ("bb" + std::to_string(Idx));

      auto *LabelGV = GlobalBuilder.CreateGlobalString(
          BlockLabel, "__optiguard_bbname_" + F.getName().str(), 0, &M);
      BlockNamePtrs.push_back(LabelGV);

      // Insert atomic-free load -> add 1 -> store at first valid point
      IRBuilder<> Builder(BB, BB->getFirstInsertionPt());
      Value *SlotPtr = Builder.CreateInBoundsGEP(
          CounterArrTy, CounterGV, {Zero64, ConstantInt::get(I64Ty, Idx)},
          "og.cnt.ptr");
      LoadInst *Cur = Builder.CreateLoad(I64Ty, SlotPtr, "og.cnt");
      Cur->setAlignment(Align(8));
      Value *Next = Builder.CreateAdd(Cur, One64, "og.cnt.next");
      StoreInst *St = Builder.CreateStore(Next, SlotPtr);
      St->setAlignment(Align(8));
    }

    auto *NamesGV = new GlobalVariable(
        M, NamesArrTy, /*isConstant=*/true, GlobalValue::PrivateLinkage,
        ConstantArray::get(NamesArrTy, BlockNamePtrs),
        "__optiguard_names_" + F.getName().str());

    auto *FuncNameGV = GlobalBuilder.CreateGlobalString(
        F.getName(), "__optiguard_fname_" + F.getName().str(), 0, &M);

    Instrumented.push_back({FuncNameGV, NamesGV, CounterGV, NumBlocks});
  }

  if (Instrumented.empty())
    return PreservedAnalyses::all();

  // Declare minimal C runtime hooks
  FunctionCallee RegisterFn = M.getOrInsertFunction(
      kRegisterFnName,
      FunctionType::get(VoidTy, {PtrTy, PtrTy, PtrTy, I64Ty}, false));
  FunctionCallee ReportFn =
      M.getOrInsertFunction(kReportFnName, FunctionType::get(VoidTy, false));
  FunctionCallee AtexitFn = M.getOrInsertFunction(
      kAtexitFnName, FunctionType::get(I32Ty, {PtrTy}, false));

  // Emit module constructor registering counters and installing atexit hook
  Function *InitFn = Function::Create(
      FunctionType::get(VoidTy, false), GlobalValue::InternalLinkage,
      kInitFnName, &M);
  BasicBlock *InitBB = BasicBlock::Create(Ctx, "entry", InitFn);
  IRBuilder<> InitBuilder(InitBB);

  for (const InstrumentedFunctionInfo &Info : Instrumented) {
    InitBuilder.CreateCall(
        RegisterFn, {Info.FuncNamePtr, Info.BlockNamesPtr, Info.CounterArrayPtr,
                     ConstantInt::get(I64Ty, Info.NumBlocks)});
  }
  InitBuilder.CreateCall(AtexitFn, {ReportFn.getCallee()});
  InitBuilder.CreateRetVoid();

  appendToGlobalCtors(M, InitFn, /*Priority=*/65535);

  // CFG and existing functions remain structurally valid, but instructions
  // and globals were added across the module.
  return PreservedAnalyses::none();
}

} // namespace optiguard
