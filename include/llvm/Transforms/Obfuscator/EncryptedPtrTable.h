#pragma once

// ============================================================================
// EncryptedPtrTable — PIC-safe encrypted pointer table
//
// The on-disk table is a private zeroinitializer [N x i64] global (BSS, no
// dynamic relocations, so Android ELF64 / -fPIC shared objects do not pick up
// text relocations or RELA relocs against raw addresses). A private
// noinline+optnone initializer, called at function entry, materializes each
// pointer with ptrtoint (PC-relative ADRP+ADD for local symbols, GOT for
// external ones) and stores:
//
//   enc = (ptrtoint(target) - ptrtoint(table)) xor Key
//
// Use sites volatile-load, xor the key back, add the table base, and
// inttoptr. The offset is computed at runtime, so it stays valid under ASLR
// for both local and external symbols. Volatile ops plus optnone stop LLVM
// from folding the indirect branch/call/load back into a direct reference.
// ============================================================================

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"

namespace llvm::obf {

	class EncryptedPtrTable {
	public:
		GlobalVariable* Table = nullptr;
		Function* InitFn = nullptr;
		uint64_t Key = 0;
		unsigned Base = 0;
		unsigned Count = 0;

		bool empty() const { return Count == 0 || !Table || !InitFn; }

		/// Decrypt slot Base+LocalIndex. Inserted at B's point.
		Value* decrypt(IRBuilder<>& B, unsigned LocalIndex, StringRef Tag) const;

		/// Call InitFn at function entry, after allocas. Idempotent.
		void arm(Function& F) const;

		/// Private per-function table sized exactly to Pointers.
		static EncryptedPtrTable buildFunctionTable(Module& M, StringRef Name,
			uint64_t Key, ArrayRef<Constant*> Pointers);

		/// Module-scoped table (fixed capacity). Returns an empty table when
		/// the shared capacity is exhausted; the caller should fall back to
		/// buildFunctionTable.
		static EncryptedPtrTable buildModuleTable(Module& M, StringRef PassId,
			uint64_t ModuleKey, ArrayRef<Constant*> Pointers);
	};

} // namespace llvm::obf
