#include "llvm/Transforms/Obfuscator/ShuffleOperations.h"

#include "llvm/ADT/Statistic.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/IntrinsicInst.h"
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

using namespace llvm;

#define DEBUG_TYPE "obf-shuffle"

STATISTIC(NumShuffleSwaps, "Number of independent instruction swaps");

namespace {

struct ShuffleOperationsConfig {
  bool Enable = false;
  unsigned Prob = 35;
  unsigned MaxSites = 32; // 0 = unlimited

  static ShuffleOperationsConfig fromPassConfig(const PassConfig &PC) {
    ShuffleOperationsConfig C;
    C.Enable = PC.enabled;
    try {
      for (const auto &KV : PC.params) {
        std::string Key = KV.first;
        std::transform(Key.begin(), Key.end(), Key.begin(),
                       [](unsigned char Ch) { return (char)std::tolower(Ch); });
        size_t Used = 0;
        if (Key == "prob") {
          unsigned long V = std::stoul(KV.second, &Used, 10);
          if (Used != KV.second.size() || V > 100)
            throw std::out_of_range("prob must be in 0..100");
          C.Prob = (unsigned)V;
        } else if (Key == "maxsites") {
          unsigned long V = std::stoul(KV.second, &Used, 10);
          if (Used != KV.second.size() || V > 10000)
            throw std::out_of_range("maxSites must be in 0..10000");
          C.MaxSites = (unsigned)V;
        }
      }
    } catch (const std::exception &E) {
      errs() << "[shuffle] invalid parameter: " << E.what()
             << "; disabling pass for this function\n";
      C.Enable = false;
    }
    return C;
  }
};

static bool isShuffleCandidate(const Instruction &I) {
  if (I.isTerminator() || isa<PHINode>(I) || isa<AllocaInst>(I) ||
      isa<CallBase>(I) || I.isEHPad() || I.mayReadOrWriteMemory() ||
      I.mayHaveSideEffects())
    return false;

  if (const auto *BO = dyn_cast<BinaryOperator>(&I)) {
    switch (BO->getOpcode()) {
    case Instruction::Add:
    case Instruction::Sub:
    case Instruction::Mul:
    case Instruction::And:
    case Instruction::Or:
    case Instruction::Xor:
    case Instruction::Shl:
    case Instruction::LShr:
    case Instruction::AShr:
      return BO->getType()->isIntegerTy();
    default:
      return false;
    }
  }

  return isa<ICmpInst>(I) || isa<CastInst>(I);
}

static bool areIndependent(const Instruction &A, const Instruction &B) {
  // Adjacent instructions can be exchanged only when neither consumes the
  // other's result. Memory and side-effecting operations are excluded above.
  for (const Use &U : A.operands())
    if (U.get() == &B)
      return false;
  for (const Use &U : B.operands())
    if (U.get() == &A)
      return false;
  return true;
}

} // namespace

PreservedAnalyses ShuffleOperationsPass::run(Function &F,
                                               FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || F.empty())
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx PassCtx(F, AM, "shuffle");
  auto PC = PassCtx.OC.getPassConfig("shuffle");
  if (!PC)
    return PreservedAnalyses::all();

  ShuffleOperationsConfig Cfg =
      ShuffleOperationsConfig::fromPassConfig(*PC);
  if (!Cfg.Enable || Cfg.Prob == 0)
    return PreservedAnalyses::all();

  auto &FOC = *AM.getResult<FunctionObfContextAnalysis>(F);
  if (F.hasFnAttribute(Attribute::Naked) || F.hasFnAttribute(Attribute::ReturnsTwice) ||
      F.hasFnAttribute("presplitcoroutine") || F.hasFnAttribute("interrupt") || FOC.HasEHPad || FOC.HasCallBr ||
      FOC.HasMustTail) {
    llvm::obf::recordObfPassSkip(FOC, "shuffle", "unsupported_function_shape");
    return PreservedAnalyses::all();
  }

  auto SelectRng = PassCtx.R.fork("adjacent-pairs");
  unsigned Swaps = 0;
  bool HadCandidate = false;

  for (BasicBlock &BB : F) {
    if (BB.isEHPad())
      continue;

    SmallVector<Instruction *, 32> Snapshot;
    for (Instruction &I : BB)
      if (!isa<DbgInfoIntrinsic>(I))
        Snapshot.push_back(&I);

    for (size_t I = 0; I + 1 < Snapshot.size();) {
      Instruction *A = Snapshot[I];
      Instruction *B = Snapshot[I + 1];
      if (!A->getParent() || !B->getParent() ||
          A->getParent() != &BB || B->getParent() != &BB) {
        ++I;
        continue;
      }

      if (!isShuffleCandidate(*A) || !isShuffleCandidate(*B) ||
          !areIndependent(*A, *B)) {
        ++I;
        continue;
      }

      HadCandidate = true;
      if (SelectRng.range(100) >= Cfg.Prob) {
        ++I;
        continue;
      }

      // Swap only adjacent, independent, side-effect-free instructions.
      // No instruction is speculated across a branch or memory operation.
      B->moveBefore(A);
      ++NumShuffleSwaps;
      ++Swaps;
      I += 2;

      if (Cfg.MaxSites != 0 && Swaps >= Cfg.MaxSites)
        break;
    }

    if (Cfg.MaxSites != 0 && Swaps >= Cfg.MaxSites)
      break;
  }

  if (Swaps == 0) {
    llvm::obf::recordObfPassSkip(
        FOC, "shuffle", HadCandidate ? "probability_rejected" : "no_independent_pairs");
    return PreservedAnalyses::all();
  }

  return PreservedAnalyses::none();
}
