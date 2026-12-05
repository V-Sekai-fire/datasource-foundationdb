/*
 * island_tick_proof.cpp — the island tick on netphysd's STATE frames (contract-entity-packet
 * PropPayload.lean), with no FDB and no network.
 *
 * Codec: the prop payload codec against the contract's prop_payload_golden.csv (the argument). Each row's
 * packet reads as its angular velocity and tick, reads the same with its reserved bytes set, writes back to
 * its bytes over a payload of 0xff, and does not read as a prop under a command's or an avatar's class byte.
 *
 * Stamp: a cube frame carries the island tick at bytes 68-75, and every other byte is the frame netphysd
 * built before, so a page that does not read the tick sees no change.
 *
 * Owner loop: one island under netphysd's owner loop (tools/OwnerLoop.h), over a MemTxn that fails commits
 * the way the FDB client does. After each tick a node commits, its heartbeat and then its frames go through
 * the real builders and codec to a page that keeps the newest tick of each cube and drops a strictly lower
 * one. A frame's pose is the count of ticks its world stepped, so a frame of a staged tick shows. On each
 * path by which a node starts to host the island (claim, resume, seed restart, merge, replica promotion)
 * each frame must carry the durable tick and that tick's pose, the heartbeat the same tick, and the page
 * must drop none. A host that starts from a wrong tick is fenced on its first commit and sends nothing.
 * Without a lease, or after a store wipe, the tick starts again; the page forgets on reconnect and on a
 * lower epoch, which the heartbeat brings ahead of the frames. While an attempt is staged a reply sends no
 * frame. Two planted defects must fail: a stamp from the node's own count of ticks under a lease, and a
 * reply frame while an attempt is staged.
 *
 * netphysd's own functions here: the codec, frameOfCube, islandTick, posesCommitted, islandHeartbeat and
 * the lease transactions. The loop around them mirrors netphysd's.
 */
#include "fdbserver/netphys/NetphysFeed.h"
#include "fdbserver/netphys/NetphysLease.h"
#include "fdbserver/netphys/NetphysSnapshot.h"
#include "fdbserver/netphys/NetphysWire.h"
#include "fdbserver/netphys/tools/MemTxn.h"
#include "fdbserver/netphys/tools/OwnerLoop.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace {

using owner_loop::TTL;
using owner_loop::ZONE;

int g_failures = 0;

void report(bool p_passed, const char* p_check, std::string const& p_detail) {
	std::printf("island_tick_proof: %s  %s: %s\n", p_passed ? "PASS" : "FAIL", p_check, p_detail.c_str());
	if (!p_passed) {
		g_failures++;
	}
}

// ---- the codec -------------------------------------------------------------------------------------------

// The 100 bytes a row's hex spells; false when it is not 200 lowercase hex digits.
bool bytesOfHex(std::string const& p_hex, uint8_t r_bytes[netphys::ENTITY_PACKET_BYTES]) {
	if (p_hex.size() != 2 * (size_t)netphys::ENTITY_PACKET_BYTES) {
		return false;
	}
	auto digit = [](char p_character) -> int {
		if (p_character >= '0' && p_character <= '9') {
			return p_character - '0';
		}
		return p_character >= 'a' && p_character <= 'f' ? p_character - 'a' + 10 : -1;
	};
	for (size_t index = 0; index < (size_t)netphys::ENTITY_PACKET_BYTES; index++) {
		int high = digit(p_hex[2 * index]);
		int low = digit(p_hex[2 * index + 1]);
		if (high < 0 || low < 0) {
			return false;
		}
		r_bytes[index] = (uint8_t)(high * 16 + low);
	}
	return true;
}

constexpr size_t PAYLOAD_OFFSET = 62;
constexpr size_t RESERVED_OFFSET = 76;
constexpr size_t PAYLOAD_END = 98; // the packet's own reserved bytes follow the payload
constexpr size_t CLASS_BYTE = 51; // the top byte of classOwner, a little-endian u32 at 48
constexpr size_t TICK_OFFSET = 68;

// One row of prop_payload_golden.csv: the packet reads as the fields, and as the same fields with its
// reserved bytes set; the fields written over a payload of 0xff give the packet's bytes; and the same bytes
// under a command's or an avatar's class byte do not read as a prop.
bool propPayloadRowAgrees(std::string const& p_hex, netphys::PropPayload const& p_fields) {
	uint8_t wire[netphys::ENTITY_PACKET_BYTES];
	netphys::EntityPacket packet;
	netphys::PropPayload read;
	if (!bytesOfHex(p_hex, wire) || !netphys::decodeEntityPacket(wire, packet) ||
	    !netphys::readPropPayload(packet, read) || !(read == p_fields)) {
		return false;
	}
	netphys::EntityPacket reserved = packet;
	std::memset(reserved.payload.data() + (RESERVED_OFFSET - PAYLOAD_OFFSET), 0xff, PAYLOAD_END - RESERVED_OFFSET);
	if (!netphys::readPropPayload(reserved, read) || !(read == p_fields)) {
		return false;
	}
	netphys::EntityPacket written = packet;
	std::memset(written.payload.data(), 0xff, PAYLOAD_END - PAYLOAD_OFFSET);
	netphys::writePropPayload(p_fields, written);
	uint8_t writtenWire[netphys::ENTITY_PACKET_BYTES];
	netphys::encodeEntityPacket(written, writtenWire);
	if (std::memcmp(writtenWire, wire, sizeof wire) != 0) {
		return false;
	}
	for (uint8_t other : { netphys::CLASS_COMMAND, (uint8_t)1 }) {
		wire[CLASS_BYTE] = other;
		netphys::EntityPacket impostor;
		if (netphys::decodeEntityPacket(wire, impostor) && netphys::readPropPayload(impostor, read)) {
			return false;
		}
	}
	return true;
}

void provePropPayloadCodec(const char* p_goldenPath) {
	std::printf("island_tick_proof: the prop payload codec against contract-entity-packet's vectors\n");
	std::ifstream vectors(p_goldenPath);
	std::string line;
	if (!std::getline(vectors, line) || line != "hex,ang_vel_x,ang_vel_y,ang_vel_z,tick") {
		report(false,
		       "the prop payload codec is the contract's",
		       std::string(p_goldenPath) + " is not the contract's CSV");
		return;
	}
	size_t rows = 0;
	size_t agreeing = 0;
	while (std::getline(vectors, line)) {
		rows++;
		char hex[2 * netphys::ENTITY_PACKET_BYTES + 1] = {};
		int angVel[3] = { 0, 0, 0 };
		unsigned long long tick = 0;
		if (std::sscanf(line.c_str(), "%200[0-9a-f],%d,%d,%d,%llu", hex, &angVel[0], &angVel[1], &angVel[2], &tick) !=
		    5) {
			continue;
		}
		netphys::PropPayload fields;
		for (int axis = 0; axis < 3; axis++) {
			fields.angVel[axis] = (int16_t)angVel[axis];
		}
		fields.tick = tick;
		agreeing += propPayloadRowAgrees(hex, fields) ? 1 : 0;
	}
	report(rows > 0 && agreeing == rows,
	       "the prop payload codec is the contract's",
	       std::to_string(agreeing) + " of " + std::to_string(rows) + " rows agree");
}

// ---- the stamp -------------------------------------------------------------------------------------------

// A cube frame stamped with p_tick: the tick at bytes 68-75, the rest of the payload zero, and every other
// byte the frame netphysd built before it carried a tick.
bool frameCarriesOnlyTheTick(uint64_t p_tick) {
	NetphysMotionSample sample{};
	for (int axis = 0; axis < 3; axis++) {
		sample.positionMicrometres[axis] = -1234567 + 1000003 * (int64_t)axis;
		sample.velocityCodes[axis] = (int16_t)(-300 + 211 * axis);
		sample.rotationCodes[axis] = (int16_t)(4096 - 1500 * axis);
	}
	netphys::CubeAuthority authority;
	authority.owner = 0x00abcdef;
	authority.clock = 0x0123456789abcdefULL;
	uint8_t stamped[netphys::ENTITY_PACKET_BYTES];
	netphys::encodeEntityPacket(netphys::frameOfCube(7, 3, sample, authority, p_tick), stamped);
	netphys::EntityPacket before; // the frame as netphysd built it before it carried a tick
	before.gid = 3;
	before.subIndex = 7;
	before.classOwner = ((uint32_t)netphys::CLASS_PROP << 24) | authority.owner;
	before.hlc = authority.clock;
	for (int axis = 0; axis < 3; axis++) {
		before.posUm[axis] = sample.positionMicrometres[axis];
		before.vel[axis] = sample.velocityCodes[axis];
		before.rot[axis] = sample.rotationCodes[axis];
	}
	uint8_t expected[netphys::ENTITY_PACKET_BYTES];
	netphys::encodeEntityPacket(before, expected);
	for (size_t index = 0; index < 8; index++) {
		expected[TICK_OFFSET + index] = (uint8_t)(p_tick >> (8 * index));
	}
	return std::memcmp(stamped, expected, sizeof expected) == 0;
}

void proveFrameStamp() {
	std::printf("island_tick_proof: a cube frame carries the island tick and nothing else new\n");
	const uint64_t ticks[] = { 0, 1, 1000, 0x8000000000000001ULL, ~0ULL };
	size_t carrying = 0;
	for (uint64_t tick : ticks) {
		carrying += frameCarriesOnlyTheTick(tick) ? 1 : 0;
	}
	report(carrying == std::size(ticks),
	       "a frame is the old frame with the tick at bytes 68-75",
	       std::to_string(carrying) + " of " + std::to_string(std::size(ticks)) +
	           " ticks, 0 and the largest among them");
}

// ---- the owner loop --------------------------------------------------------------------------------------

constexpr uint32_t CUBES = 3;

// The planted defects: a stamp from the node's own count of ticks under a lease, and a reply frame while
// an attempt is staged.
bool g_plantOwnCount = false;
bool g_plantReplyWhileStaged = false;

// What a page holds of the island: the newest tick of each cube, and the epoch of the last heartbeat.
struct Page {
	std::map<uint32_t, uint64_t> newestTick; // by gid
	uint64_t epoch = 0;

	void reconnect() {
		newestTick.clear();
		epoch = 0;
	}
	void take(netphys::IslandHeartbeat const& p_heartbeat) {
		if (p_heartbeat.epoch < epoch) {
			newestTick.clear(); // a lower epoch is a store that started again
		}
		epoch = p_heartbeat.epoch;
	}
	// False when the page drops the frame: its tick is strictly lower than the one the page holds.
	bool take(uint32_t p_gid, uint64_t p_tick) {
		auto held = newestTick.find(p_gid);
		if (held != newestTick.end() && p_tick < held->second) {
			return false;
		}
		newestTick[p_gid] = p_tick;
		return true;
	}
};

// One node that hosts the island, leased or not, and the frames it sent and their faults.
struct Host {
	Host(uint64_t p_id, char p_name, bool p_leased) : node(p_id, p_name), leased(p_leased) {}
	owner_loop::Node node;
	bool leased = true;
	size_t frames = 0;
	size_t unreadable = 0; // frames whose tick does not read
	size_t offTick = 0; // a leased frame's tick other than the durable tick
	size_t offPose = 0; // a pose other than the tick's
	size_t offHeartbeat = 0; // a heartbeat whose tick is not its frames'
	size_t dropped = 0; // frames the page dropped

	netphys::IslandTickChain const* lease() const { return leased ? &node.chain : nullptr; }
	uint64_t stamp() const { return g_plantOwnCount ? node.simTicks : netphys::islandTick(lease(), node.simTicks); }
};

// Cube p_gid's frame as netphysd builds it, read back as the page reads it. Its pose is the count of ticks
// the host's world stepped.
void sendFrame(owner_loop::Rig const& p_rig, Host& r_host, Page& r_page, uint32_t p_gid) {
	NetphysMotionSample sample{};
	sample.positionMicrometres[0] = (int64_t)r_host.node.world.size();
	uint8_t wire[netphys::ENTITY_PACKET_BYTES];
	netphys::encodeEntityPacket(netphys::frameOfCube(ZONE, p_gid, sample, netphys::CubeAuthority{}, r_host.stamp()),
	                            wire);
	netphys::EntityPacket frame;
	netphys::PropPayload payload;
	r_host.frames++;
	if (!netphys::decodeEntityPacket(wire, frame) || !netphys::readPropPayload(frame, payload)) {
		r_host.unreadable++;
		return;
	}
	r_host.offTick += r_host.leased && payload.tick != owner_loop::durableTick(p_rig) ? 1 : 0;
	r_host.offPose += frame.posUm[0] != (int64_t)payload.tick ? 1 : 0;
	r_host.dropped += r_page.take(p_gid, payload.tick) ? 0 : 1;
}

// After a tick the host committed: the island's heartbeat, then every cube's frame, as netphysd sends them.
void sendTick(owner_loop::Rig const& p_rig, Host& r_host, Page& r_page) {
	netphys::IslandHeartbeat heartbeat =
	    netphys::islandHeartbeat(ZONE, r_host.node.id, r_host.lease(), r_host.node.simTicks);
	r_page.take(heartbeat);
	r_host.offHeartbeat += heartbeat.tick != r_host.stamp() ? 1 : 0;
	for (uint32_t gid = 1; gid <= CUBES; gid++) {
		sendFrame(p_rig, r_host, r_page, gid);
	}
}

// A leased host's turn: its frames go out only when the turn's own tick commits.
int leasedTurn(owner_loop::Rig& r_rig, Host& r_host, Page& r_page, uint64_t p_now) {
	int outcome = owner_loop::ownerTurn(
	    r_host.node, [&] { return owner_loop::sendStaged(r_rig, r_host.node, p_now, [](int /*p_outcome*/) {}); });
	if (outcome == netphys::LEASE_COMMITTED) {
		sendTick(r_rig, r_host, r_page);
	}
	return outcome;
}

// A host without a lease steps and sends every tick; nothing is committed under a fence.
void unleasedTurn(owner_loop::Rig const& p_rig, Host& r_host, Page& r_page) {
	r_host.node.turns++;
	r_host.node.simTicks++;
	r_host.node.world.push_back(std::string(1, r_host.node.name) + std::to_string(r_host.node.turns));
	sendTick(p_rig, r_host, r_page);
}

// A reply to a committed request: the cube's frame, when the island's poses are a committed tick's.
void reply(owner_loop::Rig const& p_rig, Host& r_host, Page& r_page) {
	if (g_plantReplyWhileStaged || netphys::posesCommitted(r_host.lease())) {
		sendFrame(p_rig, r_host, r_page, 1);
	}
}

// A host that starts at p_epoch from p_tick with the durable log as its world, as netphysd brings an
// island up after a merge or a promotion.
void bringUp(owner_loop::Rig const& p_rig, Host& r_host, uint64_t p_epoch, uint64_t p_tick) {
	r_host.node.chain = netphys::IslandTickChain{ p_epoch, p_tick, std::nullopt };
	r_host.node.world = owner_loop::durableLog(p_rig);
	r_host.node.worldUp = true;
	r_host.node.simTicks = 0;
}

// The frames of p_hosts, and whether each carried its committed tick and pose and the page kept it.
struct Verdict {
	size_t frames = 0;
	size_t faults = 0;
	std::string detail;
};

Verdict verdictOf(std::vector<Host const*> const& p_hosts) {
	Verdict verdict;
	for (Host const* host : p_hosts) {
		size_t faults = host->unreadable + host->offTick + host->offPose + host->offHeartbeat + host->dropped;
		verdict.frames += host->frames;
		verdict.faults += faults;
		verdict.detail += (verdict.detail.empty() ? "" : "; ") + std::string(1, host->node.name) + ": " +
		                  std::to_string(host->frames) + " frames, " + std::to_string(host->unreadable) +
		                  " unreadable, " + std::to_string(host->offTick) + " off the durable tick, " +
		                  std::to_string(host->offPose) + " off their tick's pose, " +
		                  std::to_string(host->offHeartbeat) + " heartbeats off, " + std::to_string(host->dropped) +
		                  " dropped";
	}
	return verdict;
}

void expectCarried(const char* p_check, std::vector<Host const*> const& p_hosts) {
	Verdict verdict = verdictOf(p_hosts);
	report(verdict.frames > 0 && verdict.faults == 0, p_check, verdict.detail);
}

Verdict claimAndTakeOver() {
	// A claims and commits; its lease expires and B claims and commits; then A claims again after B's
	// lease expires, and its kept world is stale, so it starts again from the durable log (a seed restart).
	owner_loop::Rig rig;
	Host a{ 7, 'A', true };
	Host b{ 9, 'B', true };
	Page page;
	owner_loop::claimIsland(rig, a.node, 0);
	for (int turn = 0; turn < 4; turn++) {
		leasedTurn(rig, a, page, 0);
	}
	owner_loop::claimIsland(rig, b.node, TTL);
	for (int turn = 0; turn < 3; turn++) {
		leasedTurn(rig, b, page, TTL);
	}
	leasedTurn(rig, a, page, TTL); // fenced: it sends nothing
	bool stale = !owner_loop::claimIsland(rig, a.node, 3 * TTL);
	for (int turn = 0; turn < 3; turn++) {
		leasedTurn(rig, a, page, 3 * TTL);
	}
	Verdict verdict = verdictOf({ &a, &b });
	verdict.faults += stale ? 0 : 1;
	return verdict;
}

void proveClaimAndSeedRestart() {
	Verdict verdict = claimAndTakeOver();
	report(verdict.frames > 0 && verdict.faults == 0,
	       "claim, takeover and seed restart: each frame carries its committed tick",
	       verdict.detail);
}

void proveStagedAttempts() {
	// A's tick conflicts, so its attempt stays staged; a request is served meanwhile. Then a commit times
	// out in flight and lands late. Each resend commits the same attempt.
	owner_loop::Rig rig;
	Host a{ 7, 'A', true };
	Page page;
	owner_loop::claimIsland(rig, a.node, 0);
	leasedTurn(rig, a, page, 0);
	rig.faults.armed = { CommitFault::CONFLICT };
	leasedTurn(rig, a, page, 0);
	size_t before = a.frames;
	reply(rig, a, page); // served while the attempt is staged
	size_t whileStaged = a.frames - before;
	leasedTurn(rig, a, page, 0);
	rig.faults.armed = { CommitFault::TIMEOUT_IN_FLIGHT };
	leasedTurn(rig, a, page, 0);
	landInFlight(rig.faults, rig.store, 0);
	leasedTurn(rig, a, page, 0);
	reply(rig, a, page); // served with nothing staged
	expectCarried("a conflict and a late landing: each frame carries its committed tick", { &a });
	report(whileStaged == 0,
	       "a reply while an attempt is staged sends no frame",
	       std::to_string(whileStaged) + " frames while staged");
}

void proveResume() {
	// A's commit times out in flight and B claims, but B commits nothing before A claims again: A keeps its
	// world and continues it.
	owner_loop::Rig rig;
	Host a{ 7, 'A', true };
	Host b{ 9, 'B', true };
	Page page;
	owner_loop::claimIsland(rig, a.node, 0);
	leasedTurn(rig, a, page, 0);
	rig.faults.armed = { CommitFault::TIMEOUT_IN_FLIGHT };
	leasedTurn(rig, a, page, 0);
	owner_loop::claimIsland(rig, b.node, TTL);
	leasedTurn(rig, a, page, TTL); // fenced
	bool resumed = owner_loop::claimIsland(rig, a.node, 2 * TTL);
	for (int turn = 0; turn < 3; turn++) {
		leasedTurn(rig, a, page, 2 * TTL);
	}
	Verdict verdict = verdictOf({ &a });
	report(resumed && verdict.frames > 0 && verdict.faults == 0,
	       "resume: each frame carries its committed tick",
	       std::string(resumed ? "resumed; " : "did not resume; ") + verdict.detail);
}

void proveMerge() {
	// A hands the island to B (leaseTransfer, at a higher epoch); B reads the durable tick and continues it.
	// Then B hands it to C, whose read of the tick fails, as a read that times out returns 0: C starts from
	// tick 0, is fenced on its first commit, and sends nothing.
	owner_loop::Rig rig;
	Host a{ 7, 'A', true };
	Host b{ 9, 'B', true };
	Host c{ 11, 'C', true };
	Page page;
	owner_loop::claimIsland(rig, a.node, 0);
	for (int turn = 0; turn < 3; turn++) {
		leasedTurn(rig, a, page, 0);
	}
	MemTxn toB{ &rig.store, {}, &rig.faults };
	bool movedToB = valueOr(netphys::leaseTransfer(toB, ZONE, a.node.id, a.node.chain.epoch, b.node.id, 0, TTL), false);
	bringUp(rig, b, a.node.chain.epoch + 1, owner_loop::durableTick(rig));
	for (int turn = 0; turn < 3; turn++) {
		leasedTurn(rig, b, page, 0);
	}
	MemTxn toC{ &rig.store, {}, &rig.faults };
	bool movedToC = valueOr(netphys::leaseTransfer(toC, ZONE, b.node.id, b.node.chain.epoch, c.node.id, 0, TTL), false);
	bringUp(rig, c, b.node.chain.epoch + 1, 0);
	int first = leasedTurn(rig, c, page, 0);
	Verdict verdict = verdictOf({ &a, &b });
	report(movedToB && verdict.frames > 0 && verdict.faults == 0,
	       "merge: each frame carries its committed tick",
	       verdict.detail);
	report(movedToC && first == netphys::LEASE_FENCED && c.frames == 0,
	       "a host that starts from a wrong tick is fenced and sends nothing",
	       std::string("C's first commit ") + (first == netphys::LEASE_FENCED ? "FENCED" : "not fenced") + ", " +
	           std::to_string(c.frames) + " frames");
}

void provePromotion() {
	// B keeps a replica of A's world, the durable log. A stops; B claims at a higher epoch, adopts its
	// replica's tick as the durable tick, and continues from it.
	owner_loop::Rig rig;
	Host a{ 7, 'A', true };
	Host b{ 9, 'B', true };
	Page page;
	owner_loop::claimIsland(rig, a.node, 0);
	for (int turn = 0; turn < 4; turn++) {
		leasedTurn(rig, a, page, 0);
	}
	uint64_t replicaTick = owner_loop::durableTick(rig);
	MemTxn claimTxn{ &rig.store, {}, &rig.faults };
	netphys::ClaimResult claim =
	    valueOr(netphys::leaseClaim(claimTxn, ZONE, b.node.id, TTL, TTL), netphys::ClaimResult{});
	MemTxn adoptTxn{ &rig.store, {}, &rig.faults };
	int adopted =
	    valueOr(netphys::leaseAdoptCheckpoint(adoptTxn, ZONE, b.node.id, claim.epoch, replicaTick, TTL, TTL, {}),
	            (int)netphys::LEASE_CONFLICT);
	bringUp(rig, b, claim.epoch, replicaTick);
	for (int turn = 0; turn < 3; turn++) {
		leasedTurn(rig, b, page, TTL);
	}
	Verdict verdict = verdictOf({ &a, &b });
	report(claim.claimed && adopted == netphys::LEASE_COMMITTED && verdict.frames > 0 && verdict.faults == 0,
	       "replica promotion: each frame carries its committed tick",
	       verdict.detail);
}

void proveTickStartsAgain() {
	// Without a lease the tick is the node's own count, which starts again when the node does; the page
	// reconnects to the new node. After a store wipe the lease starts again at a lower epoch.
	owner_loop::Rig rig;
	Host first{ 7, 'A', false };
	Host restarted{ 7, 'A', false };
	Page page;
	for (int turn = 0; turn < 4; turn++) {
		unleasedTurn(rig, first, page);
	}
	page.reconnect();
	for (int turn = 0; turn < 2; turn++) {
		unleasedTurn(rig, restarted, page);
	}
	expectCarried("no lease: the tick starts again, and the page forgets on reconnect", { &first, &restarted });

	owner_loop::Rig wiped;
	Host a{ 7, 'A', true };
	Host b{ 9, 'B', true };
	Page wipedPage;
	owner_loop::claimIsland(wiped, a.node, 0);
	leasedTurn(wiped, a, wipedPage, 0);
	owner_loop::claimIsland(wiped, b.node, TTL);
	for (int turn = 0; turn < 3; turn++) {
		leasedTurn(wiped, b, wipedPage, TTL);
	}
	wiped.store.clear();
	owner_loop::claimIsland(wiped, a.node, 2 * TTL);
	for (int turn = 0; turn < 2; turn++) {
		leasedTurn(wiped, a, wipedPage, 2 * TTL);
	}
	expectCarried("a store wipe: the tick starts again, and the page forgets on the lower epoch", { &a, &b });
}

void provePlants() {
	g_plantOwnCount = true;
	Verdict ownCount = claimAndTakeOver();
	g_plantOwnCount = false;
	report(ownCount.faults > 0, "a planted stamp from the node's own count under a lease fails", ownCount.detail);

	g_plantReplyWhileStaged = true;
	owner_loop::Rig rig;
	Host a{ 7, 'A', true };
	Page page;
	owner_loop::claimIsland(rig, a.node, 0);
	leasedTurn(rig, a, page, 0);
	rig.faults.armed = { CommitFault::CONFLICT };
	leasedTurn(rig, a, page, 0);
	reply(rig, a, page);
	g_plantReplyWhileStaged = false;
	Verdict staged = verdictOf({ &a });
	report(staged.faults > 0, "a planted reply frame while an attempt is staged fails", staged.detail);
}

} // namespace

int main(int argc, char** argv) {
	provePropPayloadCodec(argc > 1 ? argv[1] : "fdbserver/netphys/tools/prop_payload_golden.csv");
	proveFrameStamp();
	std::printf("island_tick_proof: the owner loop's frames, on each path by which a node hosts the island\n");
	proveClaimAndSeedRestart();
	proveStagedAttempts();
	proveResume();
	proveMerge();
	provePromotion();
	proveTickStartsAgain();
	provePlants();
	std::printf("island_tick_proof: %s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
	return g_failures == 0 ? 0 : 1;
}
