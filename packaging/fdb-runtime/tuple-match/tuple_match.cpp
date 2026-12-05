/* tuple_match.cpp — the store v1 tuple codec (fdbserver/netphys/StoreTuple.h) against fdbclient's own C++
 * Tuple, byte for byte, built apart from the fork through find_package(FdbRuntime CONFIG) and fdb::client.
 *
 * Only the intersection of the two is compared, and only encodings: fdbclient's Tuple appends byte strings,
 * UTF-8 strings, int32 and int64, doubles and booleans, and has no nested tuple and no integer beyond int64.
 * Its decoder is lenient by design, so it is not a reference for what the store rejects. Where a case is
 * one of the known vectors of domain/spec/Hidama/StoreCases.lean (hidama-fdb), both encodings must also
 * equal those bytes.
 *
 * The planted control: fdbclient tags any bytes 0x02 without checking that they are UTF-8, so the store's
 * decoder must reject the string fdbclient packs from raw bytes, and accept the same bytes tagged 0x01.
 *
 * Usage: store_tuple_fdbclient_match */
#include "fdbclient/Tuple.h"
#include "fdbserver/netphys/StoreTuple.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace {

using netphys::store::Element;

struct MatchCase {
	std::string name;
	std::function<void(Tuple&)> appendToFdbclient;
	std::vector<Element> storeElements;
	std::string knownHex; // empty when the spec pins no bytes for the case
};

std::string hexOf(const std::string& p_bytes) {
	static const char digits[] = "0123456789abcdef";
	std::string hex;
	for (char character : p_bytes) {
		uint8_t byte = (uint8_t)character;
		hex.push_back(digits[byte >> 4]);
		hex.push_back(digits[byte & 0x0F]);
	}
	return hex;
}

std::vector<uint8_t> bytesOf(const std::string& p_text) {
	return std::vector<uint8_t>(p_text.begin(), p_text.end());
}

StringRef referenceOf(const std::string& p_text) {
	return StringRef((const uint8_t*)p_text.data(), (int)p_text.size());
}

double doubleOfBits(uint64_t p_bits) {
	double value = 0;
	std::memcpy(&value, &p_bits, sizeof value);
	return value;
}

MatchCase byteStringCase(const std::string& p_name, const std::string& p_value, const std::string& p_knownHex) {
	return { p_name,
		     [p_value](Tuple& r_tuple) { r_tuple.append(referenceOf(p_value)); },
		     { Element::makeBytes(bytesOf(p_value)) },
		     p_knownHex };
}

MatchCase stringCase(const std::string& p_name, const std::string& p_utf8, const std::string& p_knownHex) {
	return { p_name,
		     [p_utf8](Tuple& r_tuple) { r_tuple.append(Tuple::UnicodeStr(referenceOf(p_utf8))); },
		     { Element::makeString(bytesOf(p_utf8)) },
		     p_knownHex };
}

MatchCase integerCase(const std::string& p_name, int64_t p_value, const std::string& p_knownHex) {
	return {
		p_name, [p_value](Tuple& r_tuple) { r_tuple.append(p_value); }, { Element::makeInteger(p_value) }, p_knownHex
	};
}

MatchCase int32Case(const std::string& p_name, int32_t p_value) {
	return { p_name, [p_value](Tuple& r_tuple) { r_tuple.append(p_value); }, { Element::makeInteger(p_value) }, "" };
}

MatchCase doubleCase(const std::string& p_name, uint64_t p_bits, const std::string& p_knownHex) {
	return { p_name,
		     [p_bits](Tuple& r_tuple) { r_tuple.append(doubleOfBits(p_bits)); },
		     { Element::makeDouble(p_bits) },
		     p_knownHex };
}

MatchCase booleanCase(const std::string& p_name, bool p_value, const std::string& p_knownHex) {
	return {
		p_name, [p_value](Tuple& r_tuple) { r_tuple.append(p_value); }, { Element::makeBoolean(p_value) }, p_knownHex
	};
}

std::vector<MatchCase> matchCases() {
	std::vector<MatchCase> cases = {
		byteStringCase("tuple.md byte string", std::string("foo\0bar", 7), "01666f6f00ff62617200"),
		byteStringCase("empty byte string", "", "0100"),
		byteStringCase("byte string of zeros", std::string("\0\0", 2), "0100ff00ff00"),
		byteStringCase("byte string with 0xFF", std::string("\xff\0\xff", 3), "01ff00ffff00"),
		stringCase("tuple.md unicode string", std::string("F\xc3\x94O\0bar", 8), "0246c3944f00ff62617200"),
		stringCase("empty string", "", "0200"),
		stringCase("U+10348, a four-byte scalar", "\xf0\x90\x8d\x88", "02f0908d8800"),
		stringCase("U+0080", "\xc2\x80", "02c28000"),
		stringCase("U+07FF", "\xdf\xbf", "02dfbf00"),
		stringCase("U+0800", "\xe0\xa0\x80", "02e0a08000"),
		stringCase("U+D7FF", "\xed\x9f\xbf", "02ed9fbf00"),
		stringCase("U+E000", "\xee\x80\x80", "02ee808000"),
		stringCase("U+10FFFF", "\xf4\x8f\xbf\xbf", "02f48fbfbf00"),
		integerCase("tuple.md integer", -5551212, "11ab4b93"),
		integerCase("zero", 0, "14"),
		integerCase("one", 1, "1501"),
		integerCase("minus one", -1, "13fe"),
		integerCase("255", 255, "15ff"),
		integerCase("256", 256, "160100"),
		integerCase("-255", -255, "1300"),
		integerCase("-256", -256, "12feff"),
		integerCase("2^32 - 1", 4294967295LL, "18ffffffff"),
		integerCase("2^32", 4294967296LL, "190100000000"),
		integerCase("i64 max", std::numeric_limits<int64_t>::max(), "1c7fffffffffffffff"),
		integerCase("i64 min", std::numeric_limits<int64_t>::min(), "0c7fffffffffffffff"),
		int32Case("i32 max", std::numeric_limits<int32_t>::max()),
		int32Case("i32 min", std::numeric_limits<int32_t>::min()),
		int32Case("i32 minus one", -1),
		doubleCase("double 0.0", 0x0000000000000000ULL, "218000000000000000"),
		doubleCase("double -0.0", 0x8000000000000000ULL, "217fffffffffffffff"),
		doubleCase("double 1.0", 0x3FF0000000000000ULL, "21bff0000000000000"),
		doubleCase("double -1.0", 0xBFF0000000000000ULL, "21400fffffffffffff"),
		doubleCase("double +inf", 0x7FF0000000000000ULL, "21fff0000000000000"),
		doubleCase("double -inf", 0xFFF0000000000000ULL, "21000fffffffffffff"),
		doubleCase("double NaN", 0x7FF8000000000000ULL, "21fff8000000000000"),
		doubleCase("double -NaN", 0xFFF8000000000000ULL, "210007ffffffffffff"),
		doubleCase("double smallest subnormal", 0x0000000000000001ULL, "218000000000000001"),
		booleanCase("false", false, "26"),
		booleanCase("true", true, "27"),
		{ "('foo', 1)",
		  [](Tuple& r_tuple) { r_tuple.append(Tuple::UnicodeStr("foo"_sr)).append((int64_t)1); },
		  { Element::makeString(bytesOf("foo")), Element::makeInteger(1) },
		  "02666f6f001501" },
		{ "space, relation, key columns",
		  [](Tuple& r_tuple) {
		      r_tuple.append((int64_t)0)
		          .append((int64_t)7)
		          .append((int64_t)42)
		          .append(referenceOf(std::string("\0\x01", 2)));
		  },
		  { Element::makeInteger(0),
		    Element::makeInteger(7),
		    Element::makeInteger(42),
		    Element::makeBytes(bytesOf(std::string("\0\x01", 2))) },
		  "141507152a0100ff0100" },
	};
	// Every integer width boundary fdbclient can append: +/-(256^n - 1) and +/-256^n for n = 1..7.
	for (int width = 1; width < 8; width++) {
		int64_t power = (int64_t)1 << (8 * width);
		for (int64_t value : { power - 1, power, -(power - 1), -power }) {
			cases.push_back(integerCase("width boundary " + std::to_string(value), value, ""));
		}
	}
	return cases;
}

} // namespace

int main() {
	std::vector<MatchCase> cases = matchCases();
	size_t mismatches = 0;
	for (const MatchCase& matchCase : cases) {
		Tuple fdbclientTuple;
		matchCase.appendToFdbclient(fdbclientTuple);
		Standalone<StringRef> fdbclientPacked = fdbclientTuple.pack();
		std::string fdbclientBytes((const char*)fdbclientPacked.begin(), fdbclientPacked.size());
		std::optional<std::string> storeBytes = netphys::store::pack(matchCase.storeElements);
		bool matches = storeBytes.has_value() && storeBytes.value() == fdbclientBytes &&
		               (matchCase.knownHex.empty() || hexOf(fdbclientBytes) == matchCase.knownHex);
		if (!matches) {
			mismatches++;
			std::printf("  mismatch: %s: fdbclient %s, store %s, known %s\n",
			            matchCase.name.c_str(),
			            hexOf(fdbclientBytes).c_str(),
			            storeBytes.has_value() ? hexOf(storeBytes.value()).c_str() : "(refused)",
			            matchCase.knownHex.empty() ? "-" : matchCase.knownHex.c_str());
		}
	}

	// fdbclient packs raw bytes as a 0x02 string; the store must refuse them there and take them as 0x01.
	std::string notUtf8("\xc3\x28", 2);
	Tuple plantedString;
	plantedString.append(Tuple::UnicodeStr(referenceOf(notUtf8)));
	Standalone<StringRef> plantedPacked = plantedString.pack();
	std::vector<uint8_t> plantedBytes(plantedPacked.begin(), plantedPacked.end());
	bool plantedRejected = !netphys::store::unpack(plantedBytes).has_value();
	std::vector<uint8_t> retyped = plantedBytes;
	if (!retyped.empty()) {
		retyped[0] = 0x01;
	}
	bool retypedAccepted = netphys::store::unpack(retyped).has_value();
	bool plantedHeld = plantedRejected && retypedAccepted;

	bool pass = !cases.empty() && mismatches == 0 && plantedHeld;
	std::printf(
	    "STORE TUPLE FDBCLIENT MATCH (StoreTuple.h against fdbclient's Tuple, encodings in the intersection)\n");
	std::printf("  %zu cases, %zu mismatches -> %s\n",
	            cases.size(),
	            mismatches,
	            cases.empty() ? "NO CASES" : (mismatches == 0 ? "byte for byte" : "DIFFERS"));
	std::printf("  planted: fdbclient's 0x02 of non-UTF-8 bytes %s by the store, the same bytes as 0x01 %s -> %s\n",
	            plantedRejected ? "rejected" : "ACCEPTED",
	            retypedAccepted ? "accepted" : "REJECTED",
	            plantedHeld ? "held" : "NOT HELD");
	std::printf("  %s\n", pass ? "PASS" : "FAIL");
	return pass ? 0 : 1;
}
