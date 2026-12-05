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

// The class byte of a cube on the STATE feed (EntityPacket.lean `prop`).
constexpr uint8_t CLASS_PROP = 4;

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

// EntityPacket wire codec (spec/Hidama/EntityPacket.lean encode/decode). Pure little-endian byte
// moves; `rot` is carried verbatim as three Int16 wire codes (the Lean spec stores it verbatim and
// omits the rendering math). decodeEntityPacket returns false when the class byte is not a listed
// class (Lean splitClassOwner -> none, "drop the packet").
void encodeEntityPacket(EntityPacket const& packet, uint8_t out[ENTITY_PACKET_BYTES]);
bool decodeEntityPacket(const uint8_t in[ENTITY_PACKET_BYTES], EntityPacket& out);

// Authority request (13 bytes, big-endian: action u8 | zone be32 | gid be32 | player be32) and reply
// (5 bytes: outcome u8 | gid be32). The server decodes the request + encodes the reply; a client (the
// browser, the WT test client) encodes the request + decodes the reply -- both directions live here so
// the request/reply codec is one source of truth. decodeRequest/decodeReply return false on a malformed
// action / short buffer.
bool decodeRequest(const uint8_t in[WIRE_REQUEST_BYTES], WireRequest& out);
void encodeRequest(WireRequest const& request, uint8_t out[WIRE_REQUEST_BYTES]);
void encodeReply(uint8_t outcome, uint32_t gid, uint8_t out[WIRE_REPLY_BYTES]);
bool decodeReply(const uint8_t in[WIRE_REPLY_BYTES], uint8_t& outOutcome, uint32_t& outGid);

// Rot swing-twist codec (domain/rot/HidamaRot.lean codesToBasis / basisToCodes): three Int16 wire
// codes <-> a unit quaternion {w, x, y, z}. The codes are swing rotation-vector X, swing
// rotation-vector Z and twist about +Y, dequantized with the Lean constants SWING_LSB_PER_RAD =
// 32767/pi and TWIST_LSB_PER_RAD = 65536/(2*pi). The math is double-precision (the Lean spec is
// Float, not fixed-point): the server's deterministic f64 guest and the f64 client agree because both
// evaluate the same IEEE-754 sequence. Not on the authority data path (the store keeps rot verbatim);
// provided for the client/guest rendering bridge.
void decodeRotSwingTwist(const int16_t codes[3], double outQuat[4]);
void encodeRotSwingTwist(const double quat[4], int16_t outCodes[3]);

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSWIRE_H
