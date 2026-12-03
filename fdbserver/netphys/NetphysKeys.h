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
#include <string>

namespace netphys {
namespace keys {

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

} // namespace keys
} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSKEYS_H
