// route_differential.cpp -- Stage F pure-logic gate: the Morton (Z-order) island placement and the
// lease-driven routing, with NO FDB and NO network, mirroring lease_differential.cpp.
//
// Two things are checked. (1) The C++ Morton encoder (NetphysMorton.h) matches the canonical scheme
// domain/spec/Hidama/PositionalKey.lean on fixed vectors -- if it drifts, the placement code a node
// computes would no longer equal the keyspace's, breaking AOI co-location. (2) The routing logic runs
// over the same in-memory Txn the lease gate uses: three islands are PLACED by their centroids across
// two nodes, each node claims exactly the islands its placement index owns, and a non-owner resolves
// the owner + endpoint through the directory (the discovery/redirect path). The gate asserts
// spatially-adjacent islands co-locate and that no node claims an island it is not placed to hold.
#include "fdbserver/netphys/NetphysLease.h"
#include "fdbserver/netphys/NetphysMorton.h"
#include "fdbserver/netphys/NetphysNodeId.h"
#include "fdbserver/netphys/NetphysRoute.h"

#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <vector>

using netphys::ByteString;
using netphys::ByteView;
using netphys::TxnError;
using netphys::Unit;

// ---- the synchronous eager coroutine Result + in-memory Txn, identical to lease_differential.cpp ----
template <class T>
struct Sync {
	struct promise_type {
		T value{};
		Sync get_return_object() { return Sync{ std::coroutine_handle<promise_type>::from_promise(*this) }; }
		std::suspend_never initial_suspend() noexcept { return {}; }
		std::suspend_always final_suspend() noexcept { return {}; }
		void return_value(T p_value) { value = std::move(p_value); }
		void unhandled_exception() { std::terminate(); }
	};
	std::coroutine_handle<promise_type> handle;
	explicit Sync(std::coroutine_handle<promise_type> p_handle) : handle(p_handle) {}
	Sync(Sync&& p_other) noexcept : handle(p_other.handle) { p_other.handle = nullptr; }
	Sync(const Sync&) = delete;
	~Sync() {
		if (handle) {
			handle.destroy();
		}
	}
	bool await_ready() const noexcept { return true; }
	void await_suspend(std::coroutine_handle<>) const noexcept {}
	T await_resume() { return std::move(handle.promise().value); }
	T get() { return std::move(handle.promise().value); }
};

struct MemTxn {
	std::map<std::string, std::string>* store;
	std::map<std::string, std::optional<std::string>> buffered;

	template <class T>
	using Result = Sync<T>;

	Sync<std::optional<ByteString>> get(ByteView p_key) {
		std::string key(p_key);
		auto b = buffered.find(key);
		if (b != buffered.end()) {
			co_return b->second.has_value() ? std::optional<ByteString>(*b->second) : std::optional<ByteString>{};
		}
		auto s = store->find(key);
		co_return s != store->end() ? std::optional<ByteString>(s->second) : std::optional<ByteString>{};
	}
	void set(ByteView p_key, ByteView p_value) { buffered[std::string(p_key)] = std::string(p_value); }
	void clear(ByteView p_key) { buffered[std::string(p_key)] = std::nullopt; }
	Sync<Unit> commit() {
		for (auto const& w : buffered) {
			if (w.second.has_value()) {
				(*store)[w.first] = *w.second;
			} else {
				store->erase(w.first);
			}
		}
		buffered.clear();
		co_return Unit{};
	}
	Sync<Unit> onError(int) {
		buffered.clear();
		co_return Unit{};
	}
	void reset() { buffered.clear(); }
};

static int g_fail = 0;
static void expect(const char* p_what, bool p_ok) {
	std::printf("  %-54s %s\n", p_what, p_ok ? "OK" : "FAIL <<<");
	if (!p_ok) {
		g_fail++;
	}
}
static void expectEq(const char* p_what, uint64_t p_got, uint64_t p_want) {
	bool ok = p_got == p_want;
	std::printf("  %-54s got=%llu want=%llu %s\n",
	            p_what,
	            (unsigned long long)p_got,
	            (unsigned long long)p_want,
	            ok ? "OK" : "FAIL <<<");
	if (!ok) {
		g_fail++;
	}
}

// Micrometres from metres, for readable centroid literals.
static constexpr int64_t M = 1000000;

// ---- 0. node identity uses the shared SHA-256 implementation ----------------------------------------
static void nodeIdVectors() {
	std::printf("Stable node identity:\n");
	expectEq("SHA-256('abc') prefix, big-endian", netphys::nodeIdFromMachineId("abc"), 0xba7816bf8f01cfeaull);
	expectEq("empty machine ID remains unset", netphys::nodeIdFromMachineId(""), 0);
	expect("identical machine IDs produce identical node IDs",
	       netphys::nodeIdFromMachineId("fly-machine-a") == netphys::nodeIdFromMachineId("fly-machine-a"));
	expect("different machine IDs produce different node IDs",
	       netphys::nodeIdFromMachineId("fly-machine-a") != netphys::nodeIdFromMachineId("fly-machine-b"));
}

// ---- 1. the Morton encoder matches PositionalKey.lean on fixed vectors ------------------------------
static void mortonVectors() {
	std::printf("Morton encoder vs PositionalKey.lean:\n");
	using namespace netphys::morton;
	expectEq("part1by2(1)", part1by2(1), 1);
	expectEq("part1by2(2)", part1by2(2), 8); // bit 1 -> position 3
	expectEq("morton3D(1,0,0)", morton3D(1, 0, 0), 4); // x leads: bit 0 -> position 2
	expectEq("morton3D(0,1,0)", morton3D(0, 1, 0), 2);
	expectEq("morton3D(0,0,1)", morton3D(0, 0, 1), 1);
	expectEq("morton3D(1,1,1)", morton3D(1, 1, 1), 7);
	expectEq("normalizeCoord(0) in 2048m box", normalizeCoord(0, WORLD_MIN_UM, WORLD_EXTENT_UM), 512);
	expectEq("normalizeCoord(min) clamps to 0", normalizeCoord(WORLD_MIN_UM, WORLD_MIN_UM, WORLD_EXTENT_UM), 0);
	expectEq("centroidCode(0,0,0)", centroidCode(0, 0, 0), 939524096); // morton3D(512,512,512)
}

// ---- 2. Z-order co-locates spatially-adjacent islands ------------------------------------------------
// Three islands: A and B 5 m apart near one corner, C near the opposite corner. With two nodes, A and B
// must land on the SAME node (adjacent code -> same contiguous range) and C on the OTHER.
static constexpr uint32_t NODE_COUNT = 2;
static constexpr uint32_t ZONE_A = 7777, ZONE_B = 7778, ZONE_C = 7801;
static uint32_t codeA, codeB, codeC;
static void placementLocality() {
	std::printf("Morton placement (2 nodes):\n");
	using namespace netphys::morton;
	codeA = centroidCode(-800 * M, -800 * M, -800 * M);
	codeB = centroidCode(-795 * M, -800 * M, -800 * M); // 5 m from A -> spatially adjacent
	codeC = centroidCode(800 * M, 800 * M, -800 * M); // far corner
	uint32_t nA = placementNodeIndex(codeA, NODE_COUNT);
	uint32_t nB = placementNodeIndex(codeB, NODE_COUNT);
	uint32_t nC = placementNodeIndex(codeC, NODE_COUNT);
	std::printf("  codes A=%u B=%u C=%u -> nodes %u %u %u\n", codeA, codeB, codeC, nA, nB, nC);
	expect("adjacent islands A,B co-locate on one node", nA == nB);
	expect("far island C is placed on the OTHER node", nC != nA);
}

// Write an island's placement code the way the seeder does (CENTROID_TAG -> u64 Morton code).
static void placeIsland(std::map<std::string, std::string>& p_store, uint32_t p_zone, uint32_t p_code) {
	p_store[netphys::keys::authKey(netphys::keys::CENTROID_TAG, p_zone, 0)] = netphys::keys::valueU64(p_code);
}
// The zones a node of index p_index (of NODE_COUNT) owns, read from the placement directory -- exactly
// netphysd's claim-pass filter.
static std::vector<uint32_t> ownedZones(std::map<std::string, std::string>& p_store,
                                        const std::vector<uint32_t>& p_candidates,
                                        uint32_t p_index) {
	std::vector<uint32_t> owned;
	for (uint32_t zone : p_candidates) {
		MemTxn txn{ &p_store, {} };
		std::optional<uint64_t> code = netphys::centroidCodeRead(txn, zone).get();
		uint32_t placed = netphys::morton::placementNodeIndex(code.value_or(0), NODE_COUNT);
		if (placed == p_index) {
			owned.push_back(zone);
		}
	}
	return owned;
}

// ---- 3. the routing path: placement -> claim -> discovery owner+endpoint -> redirect decision --------
static void routingPath() {
	std::printf("Routing over the lease + node directory:\n");
	std::map<std::string, std::string> store;
	placeIsland(store, ZONE_A, codeA);
	placeIsland(store, ZONE_B, codeB);
	placeIsland(store, ZONE_C, codeC);
	const std::vector<uint32_t> candidates = { ZONE_A, ZONE_B, ZONE_C };
	const uint64_t NODE0 = 1, NODE1 = 2;

	std::vector<uint32_t> owned0 = ownedZones(store, candidates, 0);
	std::vector<uint32_t> owned1 = ownedZones(store, candidates, 1);
	expect("node0 is placed to own both adjacent islands", owned0.size() == 2);
	expect("node1 is placed to own the one far island", owned1.size() == 1 && owned1[0] == ZONE_C);

	// Each node publishes its endpoint and claims ONLY its placed islands (the fence makes the claim the
	// authority); it never claims one it is not placed to hold -- "no node serves an island it lacks".
	{
		MemTxn txn{ &store, {} };
		netphys::nodeEndpointPublish(
		    txn, NODE0, ByteView("127.0.0.1:7443:7444:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"))
		    .get();
	}
	{
		MemTxn txn{ &store, {} };
		netphys::nodeEndpointPublish(
		    txn, NODE1, ByteView("127.0.0.1:7543:7544:BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB"))
		    .get();
	}
	for (uint32_t zone : owned0) {
		MemTxn txn{ &store, {} };
		netphys::leaseClaim(txn, zone, NODE0, 1000, 3000).get();
	}
	for (uint32_t zone : owned1) {
		MemTxn txn{ &store, {} };
		netphys::leaseClaim(txn, zone, NODE1, 1000, 3000).get();
	}

	// Discovery for island A: read the lease owner, resolve its endpoint -> this is what the client is
	// handed so its FIRST connect is direct to the owner.
	MemTxn rtx{ &store, {} };
	std::optional<netphys::keys::LeaseRecord> leaseA = netphys::leaseRead(rtx, ZONE_A).get();
	expect("island A has an owner in the lease directory", leaseA.has_value() && leaseA->owner == NODE0);
	MemTxn etx{ &store, {} };
	std::optional<ByteString> endpointA = netphys::nodeEndpointRead(etx, leaseA ? leaseA->owner : 0).get();
	expect("discovery resolves A's owner endpoint and pin",
	       endpointA.has_value() && *endpointA == "127.0.0.1:7443:7444:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");

	// A client that lands on node1 and asks for island A: node1 does NOT hold A, reads the lease, sees a
	// DIFFERENT owner, and so REDIRECTS. This is the direct-or-forward decision in one lease read.
	MemTxn ntx{ &store, {} };
	std::optional<netphys::keys::LeaseRecord> seenByNode1 = netphys::leaseRead(ntx, ZONE_A).get();
	bool node1HoldsA = false;
	for (uint32_t zone : owned1) {
		node1HoldsA = node1HoldsA || zone == ZONE_A;
	}
	expect("node1 does not hold island A (it is not placed there)", !node1HoldsA);
	expect("node1 sees A owned elsewhere -> it must REDIRECT",
	       seenByNode1.has_value() && seenByNode1->owner != NODE1 && seenByNode1->owner == NODE0);
}

int main() {
	std::printf("route_differential -- Stage F Morton placement + lease routing\n");
	nodeIdVectors();
	mortonVectors();
	placementLocality();
	routingPath();
	std::printf("%s\n", g_fail == 0 ? "ALL PASS" : "FAILURES PRESENT");
	return g_fail == 0 ? 0 : 1;
}
