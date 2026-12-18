#include "llvm/Transforms/Obfuscator/EncryptedPtrTable.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <string>

using namespace llvm;

namespace llvm::obf {

	namespace {

		static constexpr unsigned kModuleCap = 4096;

		static uint64_t nonzeroKey(uint64_t Key) {
			return Key ? Key : 0x9e3779b97f4a7c15ull;
		}

		static Function* makeInitFunction(Module& M, StringRef Name) {
			LLVMContext& C = M.getContext();
			FunctionType* FT = FunctionType::get(Type::getVoidTy(C), false);
			Function* Fn = Function::Create(FT, GlobalValue::PrivateLinkage, Name, M);
			Fn->addFnAttr(Attribute::NoInline);
			Fn->addFnAttr(Attribute::OptimizeNone);
			Fn->addFnAttr(Attribute::NoUnwind);
			markObfGenerated(*Fn);
			BasicBlock* Entry = BasicBlock::Create(C, "entry", Fn);
			IRBuilder<> B(Entry);
			B.CreateRetVoid();
			return Fn;
		}

		static GlobalVariable* makeTable(Module& M, StringRef Name, unsigned N) {
			LLVMContext& C = M.getContext();
			Type* I64 = Type::getInt64Ty(C);
			auto* Ty = ArrayType::get(I64, N);
			auto* GV = new GlobalVariable(
				M, Ty, /*isConstant=*/false, GlobalValue::PrivateLinkage,
				ConstantAggregateZero::get(Ty), Name);
			GV->setAlignment(Align(8));
			// The address is the offset base, so it is significant.
			GV->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
			// Stop the optimizer from treating the zeroinitializer as the
			// runtime value (the init function fills it).
			GV->setExternallyInitialized(true);
			return GV;
		}

		static void emitStores(IRBuilder<>& B, GlobalVariable* Table, uint64_t Key,
			unsigned Base, ArrayRef<Constant*> Pointers) {
			LLVMContext& C = Table->getContext();
			Type* I64 = Type::getInt64Ty(C);
			auto* TableTy = cast<ArrayType>(Table->getValueType());
			Value* BaseV = B.CreatePtrToInt(Table, I64, "obf.enc.base");
			Value* KeyV = ConstantInt::get(I64, Key);
			for (unsigned i = 0; i < Pointers.size(); ++i) {
				Value* Raw = B.CreatePtrToInt(Pointers[i], I64, "obf.enc.raw");
				Value* Off = B.CreateSub(Raw, BaseV, "obf.enc.off");
				Value* Enc = B.CreateXor(Off, KeyV, "obf.enc.xor");
				Value* Gep = B.CreateInBoundsGEP(
					TableTy, Table,
					{ConstantInt::get(I64, 0), ConstantInt::get(I64, Base + i)},
					"obf.enc.slot");
				B.CreateStore(Enc, Gep)->setVolatile(true);
			}
		}

	} // namespace

	Value* EncryptedPtrTable::decrypt(IRBuilder<>& B, unsigned LocalIndex,
		StringRef Tag) const {
		assert(Table && LocalIndex < Count && "decrypt slot out of range");
		LLVMContext& C = Table->getContext();
		Type* I64 = Type::getInt64Ty(C);
		auto* TableTy = cast<ArrayType>(Table->getValueType());
		unsigned Index = Base + LocalIndex;
		Value* Gep = B.CreateInBoundsGEP(
			TableTy, Table,
			{ConstantInt::get(I64, 0), ConstantInt::get(I64, Index)},
			(Tag + ".slot").str());
		LoadInst* Ld = B.CreateLoad(I64, Gep, (Tag + ".enc").str());
		Ld->setVolatile(true);
		Ld->setAlignment(Align(8));
		Value* Off = B.CreateXor(Ld, ConstantInt::get(I64, Key), (Tag + ".off").str());
		Value* BaseV = B.CreatePtrToInt(Table, I64, (Tag + ".base").str());
		Value* Addr = B.CreateAdd(Off, BaseV, (Tag + ".addr").str());
		return B.CreateIntToPtr(Addr, PointerType::getUnqual(C), (Tag + ".ptr").str());
	}

	void EncryptedPtrTable::arm(Function& F) const {
		if (empty() || &F == InitFn)
			return;
		Instruction* IP = getAllocaIP(F);
		if (!IP)
			IP = F.getEntryBlock().getTerminator();
		if (!IP)
			return;
		IRBuilder<> B(IP);
		B.CreateCall(InitFn->getFunctionType(), InitFn);
	}

	EncryptedPtrTable EncryptedPtrTable::buildFunctionTable(Module& M, StringRef Name,
		uint64_t KeyIn, ArrayRef<Constant*> Pointers) {
		EncryptedPtrTable T;
		if (Pointers.empty())
			return T;
		T.Key = nonzeroKey(KeyIn);
		T.Base = 0;
		T.Count = (unsigned)Pointers.size();
		std::string TabName = (".obf." + Name + ".tab").str();
		std::string InitName = ("__obf_" + Name + "_init").str();
		T.Table = makeTable(M, TabName, T.Count);
		T.InitFn = makeInitFunction(M, InitName);
		Instruction* Ret = T.InitFn->getEntryBlock().getTerminator();
		IRBuilder<> B(Ret);
		emitStores(B, T.Table, T.Key, /*Base=*/0, Pointers);
		return T;
	}

	EncryptedPtrTable EncryptedPtrTable::buildModuleTable(Module& M, StringRef PassId,
		uint64_t ModuleKey, ArrayRef<Constant*> Pointers) {
		EncryptedPtrTable T;
		if (Pointers.empty())
			return T;

		// State lives in the module (named globals), not in a process-lifetime
		// map, so slot assignment stays deterministic for one pipeline run and
		// does not dangle if the module is destroyed.
		std::string TabName = (".obf." + PassId + ".modtab").str();
		std::string InitName = ("__obf_" + PassId + "_modinit").str();
		std::string KeyName = (".obf." + PassId + ".modkey").str();

		uint64_t Key = nonzeroKey(ModuleKey);
		if (GlobalVariable* KeyGV = M.getGlobalVariable(KeyName, true)) {
			if (auto* CI = dyn_cast_or_null<ConstantInt>(KeyGV->getInitializer()))
				Key = CI->getZExtValue();
		} else {
			Type* I64 = Type::getInt64Ty(M.getContext());
			new GlobalVariable(M, I64, /*isConstant=*/true, GlobalValue::PrivateLinkage,
				ConstantInt::get(I64, Key), KeyName);
		}

		GlobalVariable* Table = M.getGlobalVariable(TabName, true);
		if (!Table)
			Table = makeTable(M, TabName, kModuleCap);
		Function* Init = M.getFunction(InitName);
		if (!Init)
			Init = makeInitFunction(M, InitName);
		if (!llvm::obf::hasTerminatorCompat(*Init->begin()))
			return T;

		unsigned Used = 0;
		for (Instruction& I : *Init->begin())
			if (isa<StoreInst>(I))
				++Used;
		if (Used + Pointers.size() > kModuleCap)
			return T;

		T.Table = Table;
		T.InitFn = Init;
		T.Key = Key;
		T.Base = Used;
		T.Count = (unsigned)Pointers.size();

		Instruction* Ret = Init->getEntryBlock().getTerminator();
		IRBuilder<> B(Ret);
		emitStores(B, T.Table, T.Key, T.Base, Pointers);
		return T;
	}

} // namespace llvm::obf
