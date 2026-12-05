/*
 * NetphysRoute.h — Plan I Stage F: routing reads/writes over the one FDB routing directory.
 *
 * Stage C made the lease key authority AND routing directory. Stage F adds two more directories in the
 * SAME keyspace (NetphysKeys.h NODE_TAG / CENTROID_TAG) and the small set of transactions that touch
 * them -- there is no separate router process. Templated over the NetphysTxn concept (seam A), exactly
 * like NetphysLease.h, so no flow / fdbclient / fdbserver type is named and the carve stays sealed.
 *
 *   nodeEndpointPublish  each node advertises its own reachable endpoint (self-authoritative; a node
 *                        owns its own registry entry, so no fence -- it is not an island's authority).
 *   nodeEndpointRead     discovery turns a lease owner id into that endpoint, to redirect a client.
 *   centroidCodeRead     a node reads an island's Z-order placement code (NetphysMorton.h) to decide,
 *                        with placementNodeIndex, whether the island belongs to it.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSROUTE_H
#define FDBSERVER_NETPHYS_NETPHYSROUTE_H
#pragma once

#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysKeys.h"

#include <coroutine>
#include <cstdint>
#include <optional>
#include <string>

namespace netphys {

// Publish this node's reachable endpoint ("host:udpPort:discoveryPort:certHash") under its registry key. Self-owned, so
// it is a plain serializable set+commit with transient-only retry; a conflict just means another write
// of OUR own entry won, which is fine (the value is idempotent).
template <class Txn>
typename Txn::template Result<bool> nodeEndpointPublish(Txn& p_txn, uint64_t p_nodeId, ByteView p_endpoint) {
	for (;;) {
		int transient = 0;
		try {
			p_txn.set(keys::nodeKey(p_nodeId), p_endpoint);
			co_await p_txn.commit();
			p_txn.reset();
			co_return true;
		} catch (TxnError& error) {
			if (error.code == TXN_OPERATION_CANCELLED) {
				throw;
			}
			if (error.code == TXN_NOT_COMMITTED) {
				p_txn.reset();
				co_return true; // a concurrent write of our own idempotent entry won: still published
			}
			transient = error.code;
		}
		co_await p_txn.onError(transient);
	}
}

// Read a node's advertised endpoint. nullopt == the node has not published one (it is not reachable
// through the directory; discovery then tells the client the island is unrouted).
template <class Txn>
typename Txn::template Result<std::optional<ByteString>> nodeEndpointRead(Txn& p_txn, uint64_t p_nodeId) {
	std::optional<ByteString> raw = co_await p_txn.get(keys::nodeKey(p_nodeId));
	co_return raw;
}

// Read an island's Z-order placement code. nullopt == the island was never placed (no CENTROID_TAG);
// the caller then falls back to its configured default (treat as code 0).
template <class Txn>
typename Txn::template Result<std::optional<uint64_t>> centroidCodeRead(Txn& p_txn, uint32_t p_zone) {
	std::optional<ByteString> raw = co_await p_txn.get(keys::authKey(keys::CENTROID_TAG, p_zone, 0));
	if (!raw.has_value()) {
		co_return std::optional<uint64_t>{};
	}
	co_return std::optional<uint64_t>(keys::parseU64(*raw));
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSROUTE_H
