/*
 * StoreTuple.h — the relational store v1 tuple codec (flow-free).
 *
 * Scaffold for the red-first gate: the element and order types and the codec's public surface, with
 * the pack/unpack/order bodies left unimplemented so store_tuple_differential fails against the spec's
 * corpus. The next commit fills the bodies in as a byte-exact port of domain/spec/Hidama/Tuple.lean in
 * V-Sekai-fire/hidama-fdb (FDB's standard tuple layer, design/tuple.md).
 */
#ifndef FDBSERVER_NETPHYS_STORETUPLE_H
#define FDBSERVER_NETPHYS_STORETUPLE_H
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace netphys {
namespace store {

// 128-bit, because a store integer spans the full +/-(2^64 - 1): the magnitude 2^64 - 1 exceeds int64,
// and the refused edge 2^64 exceeds uint64, so only a wider type lets that edge reach elementValid()
// rather than overflow before it. Mirrors netphys_motion_sample.h's netphys_wide.
__extension__ typedef __int128 StoreInteger; // NOLINT(modernize-use-using): matches the C guest headers

enum class TypeFamily : uint8_t { Bytes, String, Nested, Integer, Double, Boolean };

// One tuple element. A double keeps its IEEE binary64 bit pattern, so -0.0 and each NaN payload stay
// distinct, as their encodings are. A string keeps its UTF-8 bytes, which is what the codec orders.
struct Element {
	TypeFamily family = TypeFamily::Boolean;
	std::vector<uint8_t> bytes; // Bytes payload, or a String's UTF-8 bytes
	std::vector<Element> nested; // Nested elements
	StoreInteger integer = 0;
	uint64_t doubleBits = 0;
	bool boolean = false;

	static Element makeBytes(std::vector<uint8_t> p_value) {
		Element element;
		element.family = TypeFamily::Bytes;
		element.bytes = std::move(p_value);
		return element;
	}
	static Element makeString(std::vector<uint8_t> p_utf8) {
		Element element;
		element.family = TypeFamily::String;
		element.bytes = std::move(p_utf8);
		return element;
	}
	static Element makeNested(std::vector<Element> p_elements) {
		Element element;
		element.family = TypeFamily::Nested;
		element.nested = std::move(p_elements);
		return element;
	}
	static Element makeInteger(StoreInteger p_value) {
		Element element;
		element.family = TypeFamily::Integer;
		element.integer = p_value;
		return element;
	}
	static Element makeDouble(uint64_t p_bits) {
		Element element;
		element.family = TypeFamily::Double;
		element.doubleBits = p_bits;
		return element;
	}
	static Element makeBoolean(bool p_value) {
		Element element;
		element.family = TypeFamily::Boolean;
		element.boolean = p_value;
		return element;
	}

	bool operator==(const Element& p_other) const {
		if (family != p_other.family) {
			return false;
		}
		switch (family) {
		case TypeFamily::Bytes:
		case TypeFamily::String:
			return bytes == p_other.bytes;
		case TypeFamily::Nested:
			return nested == p_other.nested;
		case TypeFamily::Integer:
			return integer == p_other.integer;
		case TypeFamily::Double:
			return doubleBits == p_other.doubleBits;
		case TypeFamily::Boolean:
			return boolean == p_other.boolean;
		}
		return false;
	}
	bool operator!=(const Element& p_other) const { return !(*this == p_other); }
};

enum class Order : int { Less = -1, Equal = 0, Greater = 1 };

// Not yet implemented: the red-first gate expects these to disagree with the spec's corpus.
inline std::string packElements(const std::vector<Element>&) {
	return std::string();
}

inline std::optional<std::string> pack(const std::vector<Element>&) {
	return std::nullopt;
}

inline std::optional<std::vector<Element>> unpack(const std::vector<uint8_t>&) {
	return std::nullopt;
}

inline std::optional<std::vector<Element>> unpack(const std::string&) {
	return std::nullopt;
}

inline Order compareElements(const std::vector<Element>&, const std::vector<Element>&) {
	return Order::Equal;
}

inline Order compareBytes(const std::string&, const std::string&) {
	return Order::Equal;
}

} // namespace store
} // namespace netphys

#endif // FDBSERVER_NETPHYS_STORETUPLE_H
