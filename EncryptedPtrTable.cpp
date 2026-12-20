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

		static GlobalVariable* makeGuard(Module& M, StringRef Name) {
			LLVMContext& C = M.getContext();
			Type* I8 = Type::getInt8Ty(C);
			auto* Guard = new GlobalVariable(
				M, I8, /*isConstant=*/false, GlobalValue::PrivateLinkage,
				ConstantInt::get(I8, 0), Name);
			Guard->setAlignment(Align(1));
			Guard->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
			Guard->setExternallyInitialized(true);
			return Guard;
		}

		static BasicBlock* findInitBlock(Function& Fn) {
			for (BasicBlock& BB : Fn)
				if (BB.getName() == "obf.init")
					return &BB;
			return nullptr;
		}

		static Function* makeInitFunction(Module& M, StringRef Name,
			GlobalVariable* Guard, Instruction*& PublishInst) {
			LLVMContext& C = M.getContext();
			Type* I8 = Type::getInt8Ty(C);
			FunctionType* FT = FunctionType::get(Type::getVoidTy(C), false);
			Function* Fn = Function::Create(FT, GlobalValue::PrivateLinkage, Name, M);
			Fn->addFnAttr(Attribute::NoInline);
			Fn->addFnAttr(Attribute::OptimizeNone);
			Fn->addFnAttr(Attribute::NoUnwind);
			markObfGenerated(*Fn);

			BasicBlock* Entry = BasicBlock::Create(C, "entry", Fn);
			BasicBlock* Claim = BasicBlock::Create(C, "obf.claim", Fn);
			BasicBlock* Init = BasicBlock::Create(C, "obf.init", Fn);
			BasicBlock* Wait = BasicBlock::Create(C, "obf.wait", Fn);
			BasicBlock* Done = BasicBlock::Create(C, "obf.done", Fn);

			// Fast path: already initialized. Acquire pairs with the release
			// publication below, making all table stores visible to this caller.
			IRBuilder<> EB(Entry);
			LoadInst* InitialState = EB.CreateLoad(I8, Guard, "obf.guard.state");
			InitialState->setAtomic(AtomicOrdering::Acquire);
			InitialState->setAlignment(Align(1));
			Value* IsDone = EB.CreateICmpEQ(
				InitialState, ConstantInt::get(I8, 2), "obf.guard.ready");
			EB.CreateCondBr(IsDone, Done, Claim);

			// Exactly one thread changes 0 -> 1 and owns initialization.
			IRBuilder<> CB(Claim);
			AtomicCmpXchgInst* CAS = CB.CreateAtomicCmpXchg(
				Guard, ConstantInt::get(I8, 0), ConstantInt::get(I8, 1),
				Align(1), AtomicOrdering::AcquireRelease, AtomicOrdering::Acquire);
			CAS->setWeak(false);
			Value* Won = CB.CreateExtractValue(CAS, 1, "obf.guard.claimed");
			CB.CreateCondBr(Won, Init, Wait);

			// Pointer stores are inserted immediately before PublishInst.
			// Publishing state 2 with release ordering occurs only after all
			// stores have completed.
			IRBuilder<> IB(Init);
			PublishInst = IB.CreateStore(ConstantInt::get(I8, 2), Guard);
			cast<StoreInst>(PublishInst)->setAtomic(AtomicOrdering::Release);
			cast<StoreInst>(PublishInst)->setAlignment(Align(1));
			IB.CreateBr(Done);

			// Contending callers wait until the initializer publishes state 2.
			IRBuilder<> WB(Wait);
			LoadInst* State = WB.CreateLoad(I8, Guard, "obf.guard.wait.state");
			State->setAtomic(AtomicOrdering::Acquire);
			State->setAlignment(Align(1));
			Value* Ready = WB.CreateICmpEQ(
				State, ConstantInt::get(I8, 2), "obf.guard.wait.ready");
			WB.CreateCondBr(Ready, Done, Wait);

			IRBuilder<> DB(Done);
			DB.CreateRetVoid();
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
			GV->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
			GV->setExternallyInitialized(true);
			return GV;
		}

		static void emitStores(IRBuilder<>& B, GlobalVariable* Table,
			GlobalVariable* ShareTable, uint64_t Key, unsigned Base,
			ArrayRef<Constant*> Pointers) {
			LLVMContext& C = Table->getContext();
			Type* I64 = Type::getInt64Ty(C);
			auto* TableTy = cast<ArrayType>(Table->getValueType());
			Value* BaseV = B.CreatePtrToInt(Table, I64, "obf.enc.base");
			Value* KeyV = ConstantInt::get(I64, Key);
			for (unsigned i = 0; i < Pointers.size(); ++i) {
				Value* Raw = B.CreatePtrToInt(Pointers[i], I64, "obf.enc.raw");
				Value* Off = B.CreateSub(Raw, BaseV, "obf.enc.off");
				Value* GepA = B.CreateInBoundsGEP(
					TableTy, Table,
					{ConstantInt::get(I64, 0), ConstantInt::get(I64, Base + i)},
					"obf.enc.share.a.slot");
				if (ShareTable) {
					auto* ShareTy = cast<ArrayType>(ShareTable->getValueType());
					// Share A contains a per-slot mask. Share B is materialized
					// from the runtime target address; neither global embeds a pointer.
					uint64_t Mask = mix64(
						Key ^ (0x9e3779b97f4a7c15ull *
						       static_cast<uint64_t>(Base + i + 1)));
					if (!Mask)
						Mask = 0xd1b54a32d192ed03ull;
					Value* MaskV = ConstantInt::get(I64, Mask);
					Value* ShareB = B.CreateXor(
						B.CreateXor(Off, KeyV, "obf.enc.share.b.key"),
						MaskV, "obf.enc.share.b");
					Value* GepB = B.CreateInBoundsGEP(
						ShareTy, ShareTable,
						{ConstantInt::get(I64, 0), ConstantInt::get(I64, Base + i)},
						"obf.enc.share.b.slot");
					B.CreateStore(MaskV, GepA)->setVolatile(true);
					B.CreateStore(ShareB, GepB)->setVolatile(true);
				} else {
					Value* Enc = B.CreateXor(Off, KeyV, "obf.enc.xor");
					B.CreateStore(Enc, GepA)->setVolatile(true);
				}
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
		Value* GepA = B.CreateInBoundsGEP(
			TableTy, Table,
			{ConstantInt::get(I64, 0), ConstantInt::get(I64, Index)},
			(Tag + ".share.a.slot").str());
		LoadInst* ShareA = B.CreateLoad(I64, GepA, (Tag + ".share.a").str());
		ShareA->setVolatile(true);
		ShareA->setAlignment(Align(8));
		Value* EncodedOffset = nullptr;
		if (ShareTable) {
			auto* ShareTy = cast<ArrayType>(ShareTable->getValueType());
			Value* GepB = B.CreateInBoundsGEP(
				ShareTy, ShareTable,
				{ConstantInt::get(I64, 0), ConstantInt::get(I64, Index)},
				(Tag + ".share.b.slot").str());
			LoadInst* ShareB = B.CreateLoad(I64, GepB, (Tag + ".share.b").str());
			ShareB->setVolatile(true);
			ShareB->setAlignment(Align(8));
			Value* Combined = B.CreateXor(ShareA, ShareB, (Tag + ".shares").str());
			EncodedOffset = B.CreateXor(
				Combined, ConstantInt::get(I64, Key), (Tag + ".off").str());
		} else {
			EncodedOffset = B.CreateXor(
				ShareA, ConstantInt::get(I64, Key), (Tag + ".off").str());
		}
		Value* BaseV = B.CreatePtrToInt(Table, I64, (Tag + ".base").str());
		Value* Addr = B.CreateAdd(EncodedOffset, BaseV, (Tag + ".addr").str());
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
		uint64_t KeyIn, ArrayRef<Constant*> Pointers, bool DualShare) {
		EncryptedPtrTable T;
		if (Pointers.empty())
			return T;

		T.Key = nonzeroKey(KeyIn);
		T.Base = 0;
		T.Count = (unsigned)Pointers.size();
		std::string TabName = (".obf." + Name + ".tab").str();
		std::string GuardName = (".obf." + Name + ".guard").str();
		std::string InitName = ("__obf_" + Name + "_init").str();
		T.Table = makeTable(M, TabName, T.Count);
		if (DualShare) {
			std::string ShareName = (".obf." + Name + ".share").str();
			T.ShareTable = makeTable(M, ShareName, T.Count);
		}
		T.Guard = makeGuard(M, GuardName);
		T.InitFn = makeInitFunction(M, InitName, T.Guard, T.PublishInst);

		IRBuilder<> B(T.PublishInst);
		emitStores(B, T.Table, T.ShareTable, T.Key, /*Base=*/0, Pointers);
		return T;
	}

	EncryptedPtrTable EncryptedPtrTable::buildModuleTable(Module& M, StringRef PassId,
		uint64_t ModuleKey, ArrayRef<Constant*> Pointers) {
		EncryptedPtrTable T;
		if (Pointers.empty())
			return T;

		std::string TabName = (".obf." + PassId + ".modtab").str();
		std::string GuardName = (".obf." + PassId + ".modguard").str();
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

		T.Table = M.getGlobalVariable(TabName, true);
		if (!T.Table)
			T.Table = makeTable(M, TabName, kModuleCap);

		T.Guard = M.getGlobalVariable(GuardName, true);
		if (!T.Guard)
			T.Guard = makeGuard(M, GuardName);

		T.InitFn = M.getFunction(InitName);
		if (!T.InitFn) {
			T.InitFn = makeInitFunction(M, InitName, T.Guard, T.PublishInst);
		} else {
			for (BasicBlock& BB : *T.InitFn)
				if (BB.getName() == "obf.init")
					for (Instruction& I : BB)
						if (auto* SI = dyn_cast<StoreInst>(&I))
							if (SI->isAtomic() && SI->getOrdering() == AtomicOrdering::Release) {
								T.PublishInst = SI;
								break;
							}
		}
		if (!T.PublishInst)
			return EncryptedPtrTable();

		BasicBlock* InitBlock = findInitBlock(*T.InitFn);
		if (!InitBlock)
			return EncryptedPtrTable();

		unsigned Used = 0;
		for (Instruction& I : *InitBlock)
			if (isa<StoreInst>(I) && &I != T.PublishInst)
				++Used;
		if (Used + Pointers.size() > kModuleCap)
			return EncryptedPtrTable();

		T.Key = Key;
		T.Base = Used;
		T.Count = (unsigned)Pointers.size();

		IRBuilder<> B(T.PublishInst);
		emitStores(B, T.Table, nullptr, T.Key, T.Base, Pointers);
		return T;
	}

} // namespace llvm::obf
