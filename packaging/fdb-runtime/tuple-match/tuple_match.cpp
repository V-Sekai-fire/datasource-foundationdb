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

StringRef referenceOf(const std::string& p_text) {
	return StringRef((const uint8_t*)p_text.data(), (int)p_text.size());
}

// The cases land with the next commit; until then the gate has nothing to compare and must fail.
std::vector<MatchCase> matchCases() {
	return {};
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
