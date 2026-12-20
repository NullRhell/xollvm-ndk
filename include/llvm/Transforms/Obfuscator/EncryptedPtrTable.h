#pragma once

// ============================================================================
// EncryptedPtrTable — PIC-safe encrypted pointer table
//
// The on-disk table is a private zeroinitializer [N x i64] global (BSS, no
// dynamic relocations, so Android ELF64 / -fPIC shared objects do not pick up
// text relocations or RELA relocs against raw addresses). A private
// noinline+optnone initializer materializes each pointer with ptrtoint and
// stores:
//
//   enc = (ptrtoint(target) - ptrtoint(table)) xor Key
//
// Initialization is guarded by an i8 state machine:
//   0 = uninitialized, 1 = initializing, 2 = initialized.
// One thread claims state 0 with cmpxchg, fills the table, then publishes
// state 2 with release ordering. Other threads wait using acquire loads.
// The acquire/release pair makes the completed table visible to all callers.
//
// Legacy use sites volatile-load one encoded slot. Dual-share use sites load two
// volatile shares and XOR them with the key. Both add the table base and inttoptr.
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
		/// Second XOR share, present only for the dual-share encoding.
		GlobalVariable* ShareTable = nullptr;
		GlobalVariable* Guard = nullptr;
		Function* InitFn = nullptr;
		Instruction* PublishInst = nullptr;
		uint64_t Key = 0;
		unsigned Base = 0;
		unsigned Count = 0;

		bool empty() const {
			return Count == 0 || !Table || !Guard || !InitFn || !PublishInst;
		}

		/// Decrypt slot Base+LocalIndex. Inserted at B's point.
		Value* decrypt(IRBuilder<>& B, unsigned LocalIndex, StringRef Tag) const;

		/// Call the synchronized initializer at function entry.
		void arm(Function& F) const;

		/// Private per-function table sized exactly to Pointers. When DualShare
		/// is true, each encoded relative pointer is split across two globals.
		static EncryptedPtrTable buildFunctionTable(Module& M, StringRef Name,
			uint64_t Key, ArrayRef<Constant*> Pointers, bool DualShare = false);

		/// Module-scoped table (fixed capacity). Returns an empty table when
		/// the shared capacity is exhausted; the caller should fall back to
		/// buildFunctionTable.
		static EncryptedPtrTable buildModuleTable(Module& M, StringRef PassId,
			uint64_t ModuleKey, ArrayRef<Constant*> Pointers);
	};

} // namespace llvm::obf
