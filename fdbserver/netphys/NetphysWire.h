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
 * Prop payload (class 4, contract-entity-packet PropPayload.lean): angVel 3xi16@62 | tick u64@68 |
 *   reserved@76..98, zero
 * Island heartbeat (STATE feed, 100 bytes little-endian, command type 1; zero where not listed):
 *   zone u32@4 | owner u64@8 | epoch u64@16 | tick u64@24 | durableTick u64@32 |
 *   classOwner 0x80000000@48 | subIndex 0x00240001@52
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
#include <cstddef>
#include <cstdint>

namespace netphys {

enum WireOp : uint8_t { OP_GRAB = 0, OP_TAKE = 1, OP_STATE = 2, OP_RELEASE = 3 };

// The class byte of a cube on the STATE feed (EntityPacket.lean `prop`).
constexpr uint8_t CLASS_PROP = 4;
// The class byte of a command (EntityPacket.lean `command`): sub_index is (bytes used << 16) | type.
constexpr uint8_t CLASS_COMMAND = 128;
// Command type 1 (contract-entity-packet EntityPacket/Heartbeat.lean).
constexpr uint32_t COMMAND_ISLAND_HEARTBEAT = 1;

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

// What a node that steps an island says of it to every session: the lease's owner node and epoch, the
// island tick T it is sent for, before T's frames, and the last tick committed. On the wire it is a command
// packet whose fields fill data run A; every other byte is zero, gid included.
struct IslandHeartbeat {
	uint32_t zone = 0;
	uint64_t owner = 0;
	uint64_t epoch = 0;
	uint64_t tick = 0;
	uint64_t durableTick = 0;

	bool operator==(IslandHeartbeat const&) const = default;
};

// What a prop's payload says: its angular velocity codes, 1024 per rad/s, and a tick. On a STATE frame the
// tick is the island tick whose committed state the frame's pose is; on a page's push, the page's own tick,
// 0 when the push is not stamped. The two clocks are never compared.
struct PropPayload {
	int16_t angVel[3] = { 0, 0, 0 };
	uint64_t tick = 0;

	bool operator==(PropPayload const&) const = default;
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

// The island heartbeat codec, held to contract-entity-packet's heartbeat_golden.csv by space_feed_proof.
// decodeIslandHeartbeat is false unless the count bytes are exactly a heartbeat. It reads the class byte
// before sub_index, because a cube frame carries its zone in sub_index.
void encodeIslandHeartbeat(IslandHeartbeat const& heartbeat, uint8_t out[ENTITY_PACKET_BYTES]);
bool decodeIslandHeartbeat(const uint8_t* in, size_t count, IslandHeartbeat& out);

// A prop's payload codec, held to contract-entity-packet's prop_payload_golden.csv by island_tick_proof.
// writePropPayload writes the fields and zeroes the rest of the payload, bytes 62-97, and no other field.
// readPropPayload is false unless the packet's class byte is prop, because every other class reads its
// payload its own way; it does not read the reserved bytes, which a later field may use.
void writePropPayload(PropPayload const& payload, EntityPacket& packet);
bool readPropPayload(EntityPacket const& packet, PropPayload& out);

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
