/*
 * NetphysWire.h — Plan I Stage 1: the EntityPacket + rot swing-twist wire codecs (pure, Txn/Io-free).
 *
 * The integer wire the browser and the authority share. These are pure byte functions -- no Txn, no
 * Io, no flow -- so they are the easiest part of the carve and compile into libnetphys as-is. Ported
 * from the pinned contract (Plan A "Wire contract"), 1:1 with the client's net/entity-packet.mjs and
 * spec/Hidama/EntityPacket.lean; the rot codec mirrors net/rot.mjs predictRotCodes (swing-twist).
 *
 * Wire contract (STATE feed, 100 bytes little-endian):
 *   gid u32@0 | posUm 3xi64@4 (micrometres) | vel 3xi16@28 | accel 3xi16@34 | hlc u64@40 |
 *   classOwner u32@48 | subIndex u32@52 | rot 3xi16@56 (swing-twist codes) | payload@62..100
 * Request (up, 13 bytes big-endian):  action u8 | zone be32 | gid be32 | player be32
 * Reply   (down, 5 bytes):            outcome u8 | gid be32
 * Opcodes: GRAB=0 TAKE=1 STATE=2 RELEASE=3.  Outcomes: COMMITTED=0 DENIED=1 CONFLICT=2 ERR=3.
 *
 * STATUS: SKELETON + STUBS. Bodies port mechanically from the .mjs/.lean once the box frees.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSWIRE_H
#define FDBSERVER_NETPHYS_NETPHYSWIRE_H
#pragma once

#include <array>
#include <cstdint>

namespace netphys {

enum WireOp : uint8_t { OP_GRAB = 0, OP_TAKE = 1, OP_STATE = 2, OP_RELEASE = 3 };

constexpr int ENTITY_PACKET_BYTES = 100;
constexpr int WIRE_REQUEST_BYTES = 13;
constexpr int WIRE_REPLY_BYTES = 5;

// The decoded STATE packet. posUm is micrometres (integer wire); rot is three swing-twist codes.
struct EntityPacket {
	uint32_t gid = 0;
	int64_t posUm[3] = { 0, 0, 0 };
	int16_t vel[3] = { 0, 0, 0 };
	int16_t accel[3] = { 0, 0, 0 };
	uint64_t hlc = 0;
	uint32_t classOwner = 0;
	uint32_t subIndex = 0;
	int16_t rot[3] = { 0, 0, 0 };
	std::array<uint8_t, ENTITY_PACKET_BYTES - 62> payload = {};
};

// An authority request off a WT datagram (13 bytes big-endian).
struct WireRequest {
	uint8_t action = 0;
	uint32_t zone = 0;
	uint32_t gid = 0;
	uint32_t player = 0;
};

// void encodeEntityPacket(EntityPacket const& p, uint8_t out[ENTITY_PACKET_BYTES]);   // TODO port
// bool decodeEntityPacket(const uint8_t in[ENTITY_PACKET_BYTES], EntityPacket& out);   // TODO port
// bool decodeRequest(const uint8_t in[WIRE_REQUEST_BYTES], WireRequest& out);          // TODO port
// void encodeReply(uint8_t outcome, uint32_t gid, uint8_t out[WIRE_REPLY_BYTES]);      // TODO port

// Rot swing-twist codec (net/rot.mjs predictRotCodes): a unit quaternion <-> three i16 codes. Pure
// integer/fixed-point so the server (deterministic f64 guest) and the client agree bit-for-bit.
// void encodeRotSwingTwist(const int32_t quatFixed[4], int16_t outCodes[3]);           // TODO port
// void decodeRotSwingTwist(const int16_t codes[3], int32_t outQuatFixed[4]);           // TODO port

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSWIRE_H
