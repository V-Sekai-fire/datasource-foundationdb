/*
 * IslandLeaseReference.h — the one reference lease fold the netphys differential tools check against.
 *
 * domain/spec/Hidama/IslandLease.lean `apply` (hidama-fdb, reconciled in #123), ported op by op: each
 * function returns (record', wrote?) exactly as the Lean does, with the Lean's parameter names so the two
 * read side by side. lease_differential and ghost_differential both include this one copy, so their
 * oracles cannot drift apart. Owner 0 is the Lean's nobody, written here as a literal rather than taken
 * from NetphysLease.h, so the oracle never follows the code it checks. Header-only and flow-free.
 */
#ifndef FDBSERVER_NETPHYS_TOOLS_ISLANDLEASEREFERENCE_H
#define FDBSERVER_NETPHYS_TOOLS_ISLANDLEASEREFERENCE_H
#pragma once

#include <cstdint>
#include <utility>

struct RefRecord {
	uint64_t owner, epoch, expiry, tick;
};
// returns (record', wrote?) exactly as Lean `apply`.
inline std::pair<RefRecord, bool> refClaim(RefRecord r, uint64_t me, uint64_t now, uint64_t ttl) {
	if (r.owner != me && now < r.expiry)
		return { r, false }; // another owner's lease is still live: the fork's claim policy
	return { RefRecord{ me, r.epoch + 1, now + ttl, r.tick }, true }; // epoch += 1, tick untouched
}
inline std::pair<RefRecord, bool> refRenew(RefRecord r, uint64_t me, uint64_t e, uint64_t now, uint64_t ttl) {
	if (r.owner == me && r.epoch == e)
		return { RefRecord{ r.owner, r.epoch, now + ttl, r.tick }, true };
	return { r, false };
}
inline std::pair<RefRecord, bool> refTransfer(RefRecord r,
                                              uint64_t frm,
                                              uint64_t dst,
                                              uint64_t e,
                                              uint64_t now,
                                              uint64_t ttl) {
	if (r.owner == frm && r.epoch == e)
		return { RefRecord{ dst, r.epoch + 1, now + ttl, r.tick }, true };
	return { r, false };
}
inline std::pair<RefRecord, bool> refCommit(RefRecord r,
                                            uint64_t me,
                                            uint64_t e,
                                            uint64_t prevTick,
                                            uint64_t now,
                                            uint64_t ttl) {
	if (r.owner == me && r.epoch == e && r.tick == prevTick)
		return { RefRecord{ r.owner, r.epoch, now + ttl, r.tick + 1 }, true };
	return { r, false };
}
// A release is a transfer to nobody (owner 0, expiry 0) that bumps the epoch, so it never goes backwards.
inline std::pair<RefRecord, bool> refRelease(RefRecord r, uint64_t me, uint64_t e) {
	if (r.owner == me && r.epoch == e)
		return { RefRecord{ 0, r.epoch + 1, 0, r.tick }, true };
	return { r, false };
}

#endif // FDBSERVER_NETPHYS_TOOLS_ISLANDLEASEREFERENCE_H
