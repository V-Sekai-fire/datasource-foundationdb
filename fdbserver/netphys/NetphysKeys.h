/*
 * NetphysKeys.h — the one encoding of the netphys authority keyspace.
 *
 * A single source of truth for the authority key layout (tag byte, big-endian zone, big-endian gid) and
 * its u32/u64 value codecs, which were copy-pasted into NetphysCore's detail:: helpers, the cube-world
 * seeder and the conflict probe. Header-only, no flow dependency. NetphysCore.h delegates its detail::
 * names here so the gate, netphysd and the bring-up tools all share this one definition.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSKEYS_H
#define FDBSERVER_NETPHYS_NETPHYSKEYS_H
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace netphys {
namespace keys {

// Authority tag bytes (the first key byte). The world-authority tags 2/4/5/9/10/11 live in
// HidamaWt / NetphysCore; Stage C adds the island-lease directory and its state-tick CAS counter:
//   LEASE_TAG       authKey(LEASE_TAG, zone, 0)       -> (owner, epoch, expiry_hlc)  -- lease + routing
//   LEASE_STATE_TAG authKey(LEASE_STATE_TAG, zone, 0) -> u64 committed tick          -- the no-double-apply CAS
inline constexpr uint8_t LEASE_TAG = 12;
inline constexpr uint8_t LEASE_STATE_TAG = 13;

// Authority key (spec/Hidama + netphys_gen.py; HidamaWt.cpp:44-76): tag byte, big-endian zone, big-endian
// gid. 9 bytes.
inline std::string authKey(uint8_t p_tag, uint32_t p_zone, uint32_t p_gid) {
	std::string key(9, '\0');
	key[0] = (char)p_tag;
	for (int i = 0; i < 4; i++) {
		key[1 + i] = (char)(p_zone >> (24 - 8 * i));
	}
	for (int i = 0; i < 4; i++) {
		key[5 + i] = (char)(p_gid >> (24 - 8 * i));
	}
	return key;
}
inline std::string valueU32(uint32_t p_value) {
	std::string value(4, '\0');
	for (int i = 0; i < 4; i++) {
		value[i] = (char)(p_value >> (24 - 8 * i));
	}
	return value;
}
inline std::string valueU64(uint64_t p_value) {
	std::string value(8, '\0');
	for (int i = 0; i < 8; i++) {
		value[i] = (char)(p_value >> (56 - 8 * i));
	}
	return value;
}

// Decode a big-endian u64 (the inverse of valueU64). Short/absent input decodes the bytes present.
inline uint64_t parseU64(std::string_view p_value) {
	uint64_t result = 0;
	for (int i = 0; i < 8 && i < (int)p_value.size(); i++) {
		result = (result << 8) | (uint8_t)p_value[i];
	}
	return result;
}

// The island lease: (owner_node, epoch, expiry_hlc), three big-endian u64 == 24 bytes (IslandLease.lean
// `Lease` minus the island field, which is the key's zone). epoch is the monotonic split-brain fence;
// expiry_hlc is the TTL deadline (latency policy only, never correctness -- the fence is the epoch).
struct LeaseRecord {
	uint64_t owner = 0;
	uint64_t epoch = 0;
	uint64_t expiry = 0;
};
inline std::string leaseValue(uint64_t p_owner, uint64_t p_epoch, uint64_t p_expiry) {
	return valueU64(p_owner) + valueU64(p_epoch) + valueU64(p_expiry);
}
inline std::optional<LeaseRecord> parseLease(std::string_view p_value) {
	if (p_value.size() < 24) {
		return std::nullopt;
	}
	return LeaseRecord{ parseU64(p_value.substr(0, 8)),
		                parseU64(p_value.substr(8, 8)),
		                parseU64(p_value.substr(16, 8)) };
}

} // namespace keys
} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSKEYS_H
