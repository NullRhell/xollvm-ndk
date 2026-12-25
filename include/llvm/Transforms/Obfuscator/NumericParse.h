#pragma once
// ============================================================================
// NumericParse.h — single hardened implementation of the numeric-literal
// parsing/validation that every *Config::fromPassConfig() in
// ObfuscationConfig.cpp needs for its annotation key=value pairs.
//
// Before this header existed, each of the ~16 Config structs reimplemented
// its own local getU/getI/parseI/GetUInt/GetInt lambda by hand (22 separate
// copies). That duplication is exactly where 9 real validation bugs came
// from across two dedicated audit rounds:
//   - a leading '-' silently wrapping around via strtoul's own sign
//     handling (e.g. "level=-4294967295" landing back inside a valid
//     unsigned range after the 2^32 wrap, bypassing validate() entirely —
//     the FlatteningConfig bug);
//   - a string not fully consumed ("50x" parsed as 50 instead of rejected);
//   - a value that fits the wide intermediate type std::stoul/std::stoull
//     returns (unsigned long / unsigned long long) but silently truncates
//     once narrowed into the `unsigned` destination field, with no
//     numeric_limits<unsigned>::max() check in between. MBAConfig's parser
//     was the one place that already did this extra check; the plain
//     (no-Limit) getU lambdas in FlatteningConfig/SubstitutionConfig/
//     ConstEncConfig/FunctionMergingConfig/AntiDecompilerConfig did not —
//     this header closes that gap for all of them at once.
//
// Call sites that already pass every value through a small application
// bound (the `Limit` overload below, e.g. "maxsites <= 128") were already
// safe from the leading-'-' wraparound even without an explicit check,
// because the wrapped-around huge value always exceeds Limit — that
// behavior is preserved exactly by parseUnsigned(Key, S, Limit) below, it
// is not a separate code path bolted on top.
// ============================================================================

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>

namespace llvm {
	namespace obf {

		/// Parses S as a base-10 non-negative integer fitting `unsigned`.
		/// Throws std::invalid_argument(Key + " must be an unsigned integer") on
		/// any of: empty string, a leading '-', trailing/non-digit garbage (the
		/// string must be fully consumed), or a value too large for `unsigned`
		/// (checked explicitly against numeric_limits, not left to overflow in
		/// the wide std::stoull intermediate and then truncated silently).
		inline unsigned parseUnsigned(const std::string& Key, const std::string& S) {
			if (S.empty() || S[0] == '-')
				throw std::invalid_argument(Key + " must be an unsigned integer");
			std::size_t Consumed = 0;
			unsigned long long Value;
			try {
				Value = std::stoull(S, &Consumed, 10);
			}
			catch (const std::exception&) {
				throw std::invalid_argument(Key + " must be an unsigned integer");
			}
			if (Consumed != S.size() ||
				Value > (unsigned long long)(std::numeric_limits<unsigned>::max)())
				throw std::invalid_argument(Key + " must be an unsigned integer");
			return (unsigned)Value;
		}

		/// Same as the two-argument overload, with an additional caller-supplied
		/// upper bound (e.g. a pass-specific "this can't sensibly exceed 128"
		/// limit). Throws std::out_of_range(Key + " is not a bounded integer")
		/// if the parsed value exceeds Limit — matching the message callers
		/// already used before this header existed.
		inline unsigned parseUnsigned(const std::string& Key, const std::string& S,
			unsigned Limit) {
			// Reuse the hardened two-argument parse so a leading '-' or a
			// value overflowing `unsigned` is rejected the same way here too,
			// not just mapped onto "exceeds Limit".
			unsigned Value = parseUnsigned(Key, S);
			if (Value > Limit)
				throw std::out_of_range(Key + " is not a bounded integer");
			return Value;
		}

		/// Parses S as a base-10 signed integer fitting `int`. Throws
		/// std::invalid_argument(Key + " must be an integer") on an empty
		/// string, trailing garbage, or a value outside [INT_MIN, INT_MAX].
		inline int parseSigned(const std::string& Key, const std::string& S) {
			if (S.empty())
				throw std::invalid_argument(Key + " must be an integer");
			std::size_t Consumed = 0;
			long long Value;
			try {
				Value = std::stoll(S, &Consumed, 10);
			}
			catch (const std::exception&) {
				throw std::invalid_argument(Key + " must be an integer");
			}
			if (Consumed != S.size() ||
				Value < (long long)(std::numeric_limits<int>::min)() ||
				Value > (long long)(std::numeric_limits<int>::max)())
				throw std::invalid_argument(Key + " must be an integer");
			return (int)Value;
		}

	} // namespace obf
} // namespace llvm
