// conflict_probe.cpp — the zero-forks proof at the serializable-transaction level. Two concurrent
// authority transactions both GRAB the SAME ungrabbed cube: each reads holds=empty (same read version),
// each writes the holder, each commits. Under FDB serializable isolation exactly ONE commits and the
// other gets not_committed (1020) -> CONFLICT. Never both -> the authority never forks.
#define FDB_API_VERSION 800
#include "foundationdb/fdb_c.h"
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>
#include <thread>

static FDBDatabase* g_db = nullptr;
static std::string authKey(uint8_t tag, uint32_t zone, uint32_t gid) {
	std::string k(9, '\0');
	k[0] = (char)tag;
	for (int i = 0; i < 4; i++)
		k[1 + i] = (char)(zone >> (24 - 8 * i));
	for (int i = 0; i < 4; i++)
		k[5 + i] = (char)(gid >> (24 - 8 * i));
	return k;
}
static std::string valU32(uint32_t v) {
	std::string s(4, '\0');
	for (int i = 0; i < 4; i++)
		s[i] = (char)(v >> (24 - 8 * i));
	return s;
}

// one GRAB attempt that mirrors rebacApply's read-check-write-commit, NO retry (so a 1020 is observed).
static int grabOnce(uint32_t zone, uint32_t gid, uint32_t player, int readBarrier, int* readyCount) {
	FDBTransaction* tr = nullptr;
	fdb_database_create_transaction(g_db, &tr);
	std::string hk = authKey(9, zone, gid), ok = authKey(4, zone, gid);
	FDBFuture* gf = fdb_transaction_get(tr, (const uint8_t*)hk.data(), (int)hk.size(), 0);
	fdb_future_block_until_ready(gf);
	fdb_bool_t present = 0;
	const uint8_t* val = nullptr;
	int vlen = 0;
	fdb_future_get_value(gf, &present, &val, &vlen);
	fdb_future_destroy(gf);
	// barrier: make sure BOTH transactions have taken their read before EITHER commits (true concurrency)
	__atomic_add_fetch(readyCount, 1, __ATOMIC_SEQ_CST);
	if (readBarrier)
		while (__atomic_load_n(readyCount, __ATOMIC_SEQ_CST) < 2) {
		}
	if (present) {
		fdb_transaction_destroy(tr);
		return 1; /*DENIED: already held*/
	}
	std::string pv = valU32(player);
	fdb_transaction_set(tr, (const uint8_t*)hk.data(), (int)hk.size(), (const uint8_t*)pv.data(), (int)pv.size());
	fdb_transaction_set(tr, (const uint8_t*)ok.data(), (int)ok.size(), (const uint8_t*)pv.data(), (int)pv.size());
	FDBFuture* cf = fdb_transaction_commit(tr);
	fdb_future_block_until_ready(cf);
	fdb_error_t ce = fdb_future_get_error(cf);
	fdb_future_destroy(cf);
	fdb_transaction_destroy(tr);
	if (ce == 0)
		return 0; // COMMITTED
	if (ce == 1020)
		return 2; // CONFLICT (not_committed)
	return 3; // ERR
}

int main(int argc, char** argv) {
	const char* cf = argc > 1 ? argv[1] : nullptr;
	uint32_t zone = argc > 2 ? (uint32_t)strtoul(argv[2], 0, 10) : 7777;
	uint32_t gid = argc > 3 ? (uint32_t)strtoul(argv[3], 0, 10) : 7; // a fresh ungrabbed cube
	fdb_select_api_version(FDB_API_VERSION);
	fdb_setup_network();
	std::thread net([]() { fdb_run_network(); });
	fdb_create_database(cf, &g_db);
	// clear the cube first so both see holds=empty.
	{
		FDBTransaction* tr = nullptr;
		fdb_database_create_transaction(g_db, &tr);
		std::string hk = authKey(9, zone, gid), ok = authKey(4, zone, gid);
		fdb_transaction_clear(tr, (const uint8_t*)hk.data(), 9);
		fdb_transaction_clear(tr, (const uint8_t*)ok.data(), 9);
		FDBFuture* c = fdb_transaction_commit(tr);
		fdb_future_block_until_ready(c);
		fdb_future_destroy(c);
		fdb_transaction_destroy(tr);
	}
	const char* NM[] = { "COMMITTED", "DENIED", "CONFLICT", "ERR" };
	int ready = 0, r1 = 3, r2 = 3;
	std::thread a([&]() { r1 = grabOnce(zone, gid, 101, 1, &ready); });
	std::thread b([&]() { r2 = grabOnce(zone, gid, 202, 1, &ready); });
	a.join();
	b.join();
	printf("concurrent GRAB cube %u: player101 -> %s , player202 -> %s\n", gid, NM[r1 & 3], NM[r2 & 3]);
	int committed = (r1 == 0) + (r2 == 0), conflict = (r1 == 2) + (r2 == 2);
	printf("committed=%d conflict=%d  => %s\n",
	       committed,
	       conflict,
	       (committed == 1 && conflict == 1) ? "ZERO FORKS (one winner, one conflict) PASS"
	                                         : (committed == 1 ? "one winner (other denied/err)" : "UNEXPECTED"));
	fdb_stop_network();
	net.join();
	return (committed == 1) ? 0 : 1;
}
