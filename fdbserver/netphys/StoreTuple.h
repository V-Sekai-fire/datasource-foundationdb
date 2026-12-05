/*
 * StoreTuple.h — the relational store v1 tuple codec (flow-free).
 *
 * A byte-exact port of domain/spec/Hidama/Tuple.lean in V-Sekai-fire/hidama-fdb: FDB's standard tuple
 * layer (design/tuple.md), restricted to the six families the store uses. Keys and values are tuples,
 * so any FDB client reads the store with its own tuple layer. Header-only and std-only (no flow, no
 * fdbclient), so it links into libnetphys, which the Nix why-depends check keeps flow-free.
 *
 * Six families: bytes 0x01, string 0x02 (valid UTF-8), nested 0x05, integer 0x0C-0x1C, double 0x21,
 * boolean 0x26/0x27. The decoder rejects every other code and every non-canonical form (non-minimal
 * integers, invalid UTF-8, the arbitrary-precision integer spellings), so equal tuples are equal bytes.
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

// The tuple-layer type code each family is named by; the integer's is its zero code 0x14, the value a
// cross-family comparison orders it at.
inline uint8_t familyCode(TypeFamily p_family) {
	switch (p_family) {
	case TypeFamily::Bytes:
		return 0x01;
	case TypeFamily::String:
		return 0x02;
	case TypeFamily::Nested:
		return 0x05;
	case TypeFamily::Integer:
		return 0x14;
	case TypeFamily::Double:
		return 0x21;
	case TypeFamily::Boolean:
		return 0x26;
	}
	return 0;
}

inline std::optional<TypeFamily> familyOfCode(uint8_t p_code) {
	switch (p_code) {
	case 0x01:
		return TypeFamily::Bytes;
	case 0x02:
		return TypeFamily::String;
	case 0x05:
		return TypeFamily::Nested;
	case 0x21:
		return TypeFamily::Double;
	case 0x26:
	case 0x27:
		return TypeFamily::Boolean;
	default:
		if (p_code >= 0x0C && p_code <= 0x1C) {
			return TypeFamily::Integer;
		}
		return std::nullopt;
	}
}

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

/* ---- validity: the store's domain ---------------------------------------------------------------- */

bool elementValid(const Element& p_element);

inline bool elementsValid(const std::vector<Element>& p_elements) {
	for (const Element& element : p_elements) {
		if (!elementValid(element)) {
			return false;
		}
	}
	return true;
}

inline bool elementValid(const Element& p_element) {
	switch (p_element.family) {
	case TypeFamily::Integer: {
		const StoreInteger limit = (StoreInteger)1 << 64; // 2^64
		return p_element.integer > -limit && p_element.integer < limit;
	}
	case TypeFamily::Nested:
		return elementsValid(p_element.nested);
	default:
		return true;
	}
}

/* ---- encode -------------------------------------------------------------------------------------- */

inline void appendEscaped(std::string& p_out, const std::vector<uint8_t>& p_payload) {
	for (uint8_t byte : p_payload) {
		p_out.push_back((char)byte);
		if (byte == 0x00) {
			p_out.push_back((char)0xFF); // stuff a NUL to 0x00 0xFF so the lone terminator stays unambiguous
		}
	}
}

inline void appendBigEndian(std::string& p_out, unsigned p_width, uint64_t p_value) {
	for (unsigned index = p_width; index-- > 0;) {
		p_out.push_back((char)(uint8_t)(p_value >> (8 * index)));
	}
}

inline unsigned byteLength(uint64_t p_magnitude) {
	unsigned length = 0;
	while (p_magnitude != 0) {
		p_magnitude >>= 8;
		length++;
	}
	return length;
}

// Assumes elementValid: a valid magnitude is below 2^64, so it fits uint64 and width is at most 8.
inline void appendInteger(std::string& p_out, StoreInteger p_value) {
	bool negative = p_value < 0;
	uint64_t magnitude = (uint64_t)(negative ? -p_value : p_value);
	unsigned width = byteLength(magnitude);
	if (negative) {
		p_out.push_back((char)(uint8_t)(0x14 - width));
		// Store the one's complement of the magnitude, so a larger negative sorts below a smaller one.
		uint64_t mask = width >= 8 ? ~(uint64_t)0 : (((uint64_t)1 << (8 * width)) - 1);
		appendBigEndian(p_out, width, mask - magnitude);
	} else {
		p_out.push_back((char)(uint8_t)(0x14 + width));
		appendBigEndian(p_out, width, magnitude);
	}
}

// FDB's order-preserving binary64: flip the sign bit of a non-negative, every bit of a negative.
inline uint64_t orderedDouble(uint64_t p_bits) {
	const uint64_t signBit = (uint64_t)1 << 63;
	return p_bits < signBit ? p_bits + signBit : ~(uint64_t)0 - p_bits;
}

inline uint64_t doubleOfOrdered(uint64_t p_ordered) {
	const uint64_t signBit = (uint64_t)1 << 63;
	return p_ordered >= signBit ? p_ordered - signBit : ~(uint64_t)0 - p_ordered;
}

void appendElement(std::string& p_out, const Element& p_element);

inline std::string packElements(const std::vector<Element>& p_elements) {
	std::string out;
	for (const Element& element : p_elements) {
		appendElement(out, element);
	}
	return out;
}

inline void appendElement(std::string& p_out, const Element& p_element) {
	switch (p_element.family) {
	case TypeFamily::Bytes:
		p_out.push_back((char)0x01);
		appendEscaped(p_out, p_element.bytes);
		p_out.push_back((char)0x00);
		break;
	case TypeFamily::String:
		p_out.push_back((char)0x02);
		appendEscaped(p_out, p_element.bytes);
		p_out.push_back((char)0x00);
		break;
	case TypeFamily::Nested:
		p_out.push_back((char)0x05);
		p_out.append(packElements(p_element.nested));
		p_out.push_back((char)0x00);
		break;
	case TypeFamily::Integer:
		appendInteger(p_out, p_element.integer);
		break;
	case TypeFamily::Double:
		p_out.push_back((char)0x21);
		appendBigEndian(p_out, 8, orderedDouble(p_element.doubleBits));
		break;
	case TypeFamily::Boolean:
		p_out.push_back((char)(uint8_t)(p_element.boolean ? 0x27 : 0x26));
		break;
	}
}

// Packs a tuple to its key bytes, or nothing when a value falls outside the store's domain.
inline std::optional<std::string> pack(const std::vector<Element>& p_elements) {
	if (!elementsValid(p_elements)) {
		return std::nullopt;
	}
	return packElements(p_elements);
}

/* ---- decode -------------------------------------------------------------------------------------- */

// Reads one escaped payload up to its unescaped 0x00 terminator; fails if the bytes run out first.
inline bool parsePayload(const std::vector<uint8_t>& p_input, size_t& p_pos, std::vector<uint8_t>& p_out) {
	while (true) {
		if (p_pos >= p_input.size()) {
			return false;
		}
		uint8_t byte = p_input[p_pos++];
		if (byte != 0x00) {
			p_out.push_back(byte);
			continue;
		}
		if (p_pos >= p_input.size() || p_input[p_pos] != 0xFF) {
			return true; // a 0x00 that 0xFF does not follow is the terminator; leave p_pos on the next byte
		}
		p_out.push_back(0x00);
		p_pos++;
	}
}

inline std::optional<StoreInteger> parseIntegerAt(uint8_t p_code, const std::vector<uint8_t>& p_input, size_t& p_pos) {
	if (p_code < 0x0C || p_code > 0x1C) {
		return std::nullopt; // outside 0x0C-0x1C the code would name a 9-to-255 byte magnitude (0x0B/0x1D)
	}
	if (p_code == 0x14) {
		return (StoreInteger)0;
	}
	bool negative = p_code < 0x14;
	unsigned width = negative ? (unsigned)(0x14 - p_code) : (unsigned)(p_code - 0x14);
	if (p_pos + width > p_input.size()) {
		return std::nullopt; // truncated
	}
	uint64_t raw = 0;
	for (unsigned index = 0; index < width; index++) {
		raw = (raw << 8) | p_input[p_pos++];
	}
	// Canonical form: the magnitude's leading byte is non-zero, so no integer has a second spelling.
	const StoreInteger base = (StoreInteger)1 << (8 * width); // 256^width
	const StoreInteger lead = (StoreInteger)1 << (8 * (width - 1)); // 256^(width-1)
	if (negative) {
		StoreInteger complement = (StoreInteger)raw;
		if (complement + lead >= base) {
			return std::nullopt;
		}
		return -(base - 1 - complement);
	}
	StoreInteger magnitude = (StoreInteger)raw;
	if (magnitude < lead) {
		return std::nullopt;
	}
	return magnitude;
}

// Strict UTF-8 well-formedness (Unicode Table 3-7), equal to Lean's String.fromUTF8?: it rejects
// overlong forms, surrogates and scalars above U+10FFFF, so a string column holds exactly one byte form.
inline bool validUtf8(const std::vector<uint8_t>& p_bytes) {
	size_t index = 0;
	size_t size = p_bytes.size();
	while (index < size) {
		uint8_t b0 = p_bytes[index];
		if (b0 <= 0x7F) {
			index += 1;
			continue;
		}
		unsigned length = 0;
		uint8_t lo1 = 0x80;
		uint8_t hi1 = 0xBF;
		switch (b0) {
		case 0xE0:
			length = 3;
			lo1 = 0xA0;
			break;
		case 0xED:
			length = 3;
			hi1 = 0x9F;
			break;
		case 0xF0:
			length = 4;
			lo1 = 0x90;
			break;
		case 0xF4:
			length = 4;
			hi1 = 0x8F;
			break;
		default:
			if (b0 >= 0xC2 && b0 <= 0xDF) {
				length = 2;
			} else if ((b0 >= 0xE1 && b0 <= 0xEC) || b0 == 0xEE || b0 == 0xEF) {
				length = 3;
			} else if (b0 >= 0xF1 && b0 <= 0xF3) {
				length = 4;
			} else {
				return false; // a continuation byte as a lead, or an out-of-range lead
			}
			break;
		}
		if (index + length > size) {
			return false;
		}
		uint8_t b1 = p_bytes[index + 1];
		if (b1 < lo1 || b1 > hi1) {
			return false;
		}
		for (unsigned offset = 2; offset < length; offset++) {
			uint8_t continuation = p_bytes[index + offset];
			if (continuation < 0x80 || continuation > 0xBF) {
				return false;
			}
		}
		index += length;
	}
	return true;
}

std::optional<std::vector<Element>> parseNested(const std::vector<uint8_t>& p_input, size_t& p_pos, size_t p_fuel);

// p_fuel bounds the nesting depth so the recursion terminates; the top call passes input length + 1.
inline std::optional<Element> parseElement(const std::vector<uint8_t>& p_input, size_t& p_pos, size_t p_fuel) {
	if (p_fuel == 0 || p_pos >= p_input.size()) {
		return std::nullopt;
	}
	uint8_t code = p_input[p_pos++];
	std::optional<TypeFamily> family = familyOfCode(code);
	if (!family.has_value()) {
		return std::nullopt;
	}
	switch (family.value()) {
	case TypeFamily::Bytes: {
		std::vector<uint8_t> payload;
		if (!parsePayload(p_input, p_pos, payload)) {
			return std::nullopt;
		}
		return Element::makeBytes(std::move(payload));
	}
	case TypeFamily::String: {
		std::vector<uint8_t> payload;
		if (!parsePayload(p_input, p_pos, payload) || !validUtf8(payload)) {
			return std::nullopt;
		}
		return Element::makeString(std::move(payload));
	}
	case TypeFamily::Nested: {
		std::optional<std::vector<Element>> elements = parseNested(p_input, p_pos, p_fuel - 1);
		if (!elements.has_value()) {
			return std::nullopt;
		}
		return Element::makeNested(std::move(elements.value()));
	}
	case TypeFamily::Integer: {
		std::optional<StoreInteger> value = parseIntegerAt(code, p_input, p_pos);
		if (!value.has_value()) {
			return std::nullopt;
		}
		return Element::makeInteger(value.value());
	}
	case TypeFamily::Double: {
		if (p_pos + 8 > p_input.size()) {
			return std::nullopt;
		}
		uint64_t ordered = 0;
		for (unsigned index = 0; index < 8; index++) {
			ordered = (ordered << 8) | p_input[p_pos++];
		}
		return Element::makeDouble(doubleOfOrdered(ordered));
	}
	case TypeFamily::Boolean:
		return Element::makeBoolean(code == 0x27);
	}
	return std::nullopt;
}

inline std::optional<std::vector<Element>> parseNested(const std::vector<uint8_t>& p_input,
                                                       size_t& p_pos,
                                                       size_t p_fuel) {
	std::vector<Element> elements;
	while (true) {
		if (p_pos >= p_input.size()) {
			return std::nullopt; // the nested tuple's 0x00 terminator never arrived
		}
		if (p_input[p_pos] == 0x00) {
			p_pos++;
			if (p_pos < p_input.size() && p_input[p_pos] == 0xFF) {
				return std::nullopt; // 0x00 0xFF would be a null, which the store never writes
			}
			return elements;
		}
		std::optional<Element> element = parseElement(p_input, p_pos, p_fuel);
		if (!element.has_value()) {
			return std::nullopt;
		}
		elements.push_back(std::move(element.value()));
	}
}

// Unpacks key bytes to a tuple, or nothing when the bytes are not a canonical store tuple. The whole
// input must be consumed: trailing bytes are not a tuple.
inline std::optional<std::vector<Element>> unpack(const std::vector<uint8_t>& p_key) {
	size_t pos = 0;
	size_t fuel = p_key.size() + 1;
	std::vector<Element> elements;
	while (pos < p_key.size()) {
		std::optional<Element> element = parseElement(p_key, pos, fuel);
		if (!element.has_value()) {
			return std::nullopt;
		}
		elements.push_back(std::move(element.value()));
	}
	return elements;
}

inline std::optional<std::vector<Element>> unpack(const std::string& p_key) {
	return unpack(std::vector<uint8_t>(p_key.begin(), p_key.end()));
}

/* ---- order: FDB's tuple order -------------------------------------------------------------------- */

enum class Order : int { Less = -1, Equal = 0, Greater = 1 };

inline Order compareUnsignedBytes(const std::vector<uint8_t>& p_a, const std::vector<uint8_t>& p_b) {
	size_t limit = p_a.size() < p_b.size() ? p_a.size() : p_b.size();
	for (size_t index = 0; index < limit; index++) {
		if (p_a[index] != p_b[index]) {
			return p_a[index] < p_b[index] ? Order::Less : Order::Greater;
		}
	}
	if (p_a.size() == p_b.size()) {
		return Order::Equal;
	}
	return p_a.size() < p_b.size() ? Order::Less : Order::Greater;
}

inline Order compareBytes(const std::string& p_a, const std::string& p_b) {
	return compareUnsignedBytes(std::vector<uint8_t>(p_a.begin(), p_a.end()),
	                            std::vector<uint8_t>(p_b.begin(), p_b.end()));
}

inline Order compareInteger(StoreInteger p_a, StoreInteger p_b) {
	if (p_a < p_b) {
		return Order::Less;
	}
	return p_a > p_b ? Order::Greater : Order::Equal;
}

inline Order compareDouble(uint64_t p_a, uint64_t p_b) {
	const uint64_t signBit = (uint64_t)1 << 63;
	bool aNonNegative = p_a < signBit;
	bool bNonNegative = p_b < signBit;
	if (aNonNegative && bNonNegative) {
		return p_a < p_b ? Order::Less : (p_a > p_b ? Order::Greater : Order::Equal);
	}
	if (!aNonNegative && !bNonNegative) {
		return p_b < p_a ? Order::Less : (p_b > p_a ? Order::Greater : Order::Equal);
	}
	return aNonNegative ? Order::Greater : Order::Less;
}

inline Order compareBoolean(bool p_a, bool p_b) {
	if (p_a == p_b) {
		return Order::Equal;
	}
	return !p_a ? Order::Less : Order::Greater;
}

Order compareElements(const std::vector<Element>& p_a, const std::vector<Element>& p_b);

inline Order compareElement(const Element& p_a, const Element& p_b) {
	if (p_a.family != p_b.family) {
		return familyCode(p_a.family) < familyCode(p_b.family) ? Order::Less : Order::Greater;
	}
	switch (p_a.family) {
	case TypeFamily::Bytes:
	case TypeFamily::String:
		return compareUnsignedBytes(p_a.bytes, p_b.bytes);
	case TypeFamily::Nested:
		return compareElements(p_a.nested, p_b.nested);
	case TypeFamily::Integer:
		return compareInteger(p_a.integer, p_b.integer);
	case TypeFamily::Double:
		return compareDouble(p_a.doubleBits, p_b.doubleBits);
	case TypeFamily::Boolean:
		return compareBoolean(p_a.boolean, p_b.boolean);
	}
	return Order::Equal;
}

inline Order compareElements(const std::vector<Element>& p_a, const std::vector<Element>& p_b) {
	size_t limit = p_a.size() < p_b.size() ? p_a.size() : p_b.size();
	for (size_t index = 0; index < limit; index++) {
		Order order = compareElement(p_a[index], p_b[index]);
		if (order != Order::Equal) {
			return order;
		}
	}
	if (p_a.size() == p_b.size()) {
		return Order::Equal;
	}
	return p_a.size() < p_b.size() ? Order::Less : Order::Greater;
}

} // namespace store
} // namespace netphys

#endif // FDBSERVER_NETPHYS_STORETUPLE_H
