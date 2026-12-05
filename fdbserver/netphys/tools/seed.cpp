// seed.cpp — seed the cube-world cluster via libfdb_c (the sealed seam):
//   1. the MuJoCo guest ELF as the content-addressed asset relation ("asset","mujoco-guest",shaHex,idxBE8)
//      -> 1 KiB chunks, 64 per commit (~64 KiB), the exact keyspace RelEngine::foldChunks folds back.
//   2. the initial cube world: TF transform bytes on authority tag 10, a 4x4 grid of 16 cubes.
//   3. the REBAC relations for grab/throw/reset authority, as EDB facts (rules/facts as DATA).
#define FDB_API_VERSION 800
#include "foundationdb/fdb_c.h"

#include "fdbserver/netphys/NetphysKeys.h" // the shared authority-key codecs
#include "fdbserver/netphys/NetphysMorton.h" // Stage F: the Z-order island placement code
#include "fdbserver/netphys/RelEngine.h" // the shared FDB string-tuple codec (encodeTuple)
#include "fdbserver/netphys/Sha256.h" // the shared SHA-256

#include <array>
#include <map>
#include <optional>
#include <utility>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using netphys::keys::authKey;
using netphys::releng::encodeTuple;

static std::string hex(const uint8_t* p, size_t n) {
	static const char* d = "0123456789abcdef";
	std::string o;
	for (size_t i = 0; i < n; i++) {
		o += d[p[i] >> 4];
		o += d[p[i] & 15];
	}
	return o;
}

static void putI64LE(uint8_t* p, int64_t v) {
	for (int i = 0; i < 8; i++)
		p[i] = (uint8_t)((uint64_t)v >> (8 * i));
}
static void putI16LE(uint8_t* p, int16_t v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)((uint16_t)v >> 8);
}

static FDBDatabase* g_db = nullptr;
static void check(fdb_error_t e, const char* what) {
	if (e) {
		fprintf(stderr, "FATAL %s: %s\n", what, fdb_get_error(e));
		exit(1);
	}
}

// commit a transaction built by `build`, retrying transients via on_error.
template <class F>
static void doTxn(F build) {
	FDBTransaction* tr = nullptr;
	check(fdb_database_create_transaction(g_db, &tr), "create_txn");
	for (;;) {
		fdb_error_t error = build(tr);
		if (!error) {
			FDBFuture* cf = fdb_transaction_commit(tr);
			check(fdb_future_block_until_ready(cf), "commit_block");
			error = fdb_future_get_error(cf);
			fdb_future_destroy(cf);
		}
		if (!error) {
			fdb_transaction_destroy(tr);
			return;
		}
		FDBFuture* ef = fdb_transaction_on_error(tr, error);
		check(fdb_future_block_until_ready(ef), "onerror_block");
		fdb_error_t ee = fdb_future_get_error(ef);
		fdb_future_destroy(ef);
		check(ee, "on_error");
	}
}
static void setKV(FDBTransaction* tr, const std::string& k, const std::string& v) {
	fdb_transaction_set(tr, (const uint8_t*)k.data(), (int)k.size(), (const uint8_t*)v.data(), (int)v.size());
}

static fdb_error_t keyPresent(FDBTransaction* tr, const std::string& key, bool& result) {
	FDBFuture* future = fdb_transaction_get(tr, (const uint8_t*)key.data(), (int)key.size(), 0);
	check(fdb_future_block_until_ready(future), "get_block");
	fdb_bool_t present = 0;
	const uint8_t* value = nullptr;
	int valueLength = 0;
	fdb_error_t error = fdb_future_get_value(future, &present, &value, &valueLength);
	fdb_future_destroy(future);
	result = present != 0;
	return error;
}

int main(int argc, char** argv) {
	const char* clusterFile = argc > 1 ? argv[1] : nullptr;
	const char* elfPath = argc > 2 ? argv[2] : "/mnt/fire/5-repository/netphys-guests/mjc_world_guest.elf";
	check(fdb_select_api_version(FDB_API_VERSION), "select_api");
	check(fdb_setup_network(), "setup_network");
	std::thread net([]() { fdb_run_network(); });
	check(fdb_create_database(clusterFile, &g_db), "create_db");

	// 1. read the guest ELF, content-address it.
	std::ifstream in(elfPath, std::ios::binary);
	if (!in) {
		fprintf(stderr, "cannot open %s\n", elfPath);
		return 1;
	}
	std::vector<uint8_t> elf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	netphys::Sha256 s;
	s.update(elf.data(), elf.size());
	uint8_t dg[32];
	s.finish(dg);
	std::string shaHex = hex(dg, 32);
	printf("guest ELF %s bytes=%zu sha256=%s\n", elfPath, elf.size(), shaHex.c_str());

	// seed the asset relation: CHUNK=1024, 64 chunks (~64 KiB) per commit.
	const size_t CHUNK = 1024, PER_TXN = 64;
	size_t total = (elf.size() + CHUNK - 1) / CHUNK;
	size_t commits = 0;
	for (size_t bs = 0; bs < total; bs += PER_TXN) {
		size_t be = std::min(bs + PER_TXN, total);
		doTxn([&](FDBTransaction* tr) {
			for (size_t ci = bs; ci < be; ci++) {
				size_t off = ci * CHUNK, cnt = std::min(CHUNK, elf.size() - off);
				std::string idxBE(8, '\0');
				for (int b = 0; b < 8; b++)
					idxBE[b] = (char)(ci >> (56 - 8 * b));
				std::string key = encodeTuple({ "asset", "mujoco-guest", shaHex, idxBE });
				setKV(tr, key, std::string((const char*)&elf[off], cnt));
			}
			return fdb_error_t(0);
		});
		commits++;
	}
	printf("seeded asset: %zu chunks in %zu commits (<=64 KiB each)\n", total, commits);

	// The zones (islands) to seed. SEED_ZONES is a comma-separated list (e.g. "7777,7778"); unset seeds the
	// single zone 7777, so a one-island bring-up is unchanged. Each zone gets its own cube-world + REBAC
	// facts (the asset relation above is content-addressed, shared across zones). Stage B: the 2-island
	// demo seeds both zones so each island's keyspace partition exists before netphysd steps it.
	std::vector<uint32_t> zones;
	if (const char* z = getenv("SEED_ZONES")) {
		std::string list(z);
		for (size_t pos = 0; pos < list.size();) {
			size_t comma = list.find(',', pos);
			std::string tok = list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
			uint32_t parsed = (uint32_t)strtoul(tok.c_str(), nullptr, 10);
			if (parsed != 0)
				zones.push_back(parsed);
			pos = comma == std::string::npos ? list.size() : comma + 1;
		}
	}
	if (zones.empty())
		zones.push_back(7777);

	// Stage F: each island's world CENTROID, in metres, as "zone:x,y,z;zone:x,y,z" (SEED_ORIGINS). The
	// seeder offsets the island's cubes to that centroid AND writes the Z-order placement code
	// (NetphysMorton.h) so netphysd can place the island on the node its code maps to. An island with no
	// listed origin stays at the world origin (0,0,0), its prior single-world position.
	std::map<uint32_t, std::array<int64_t, 3>> origins;
	if (const char* o = getenv("SEED_ORIGINS")) {
		std::string list(o);
		for (size_t pos = 0; pos < list.size();) {
			size_t semi = list.find(';', pos);
			std::string entry = list.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
			size_t colon = entry.find(':');
			if (colon != std::string::npos) {
				uint32_t z = (uint32_t)strtoul(entry.substr(0, colon).c_str(), nullptr, 10);
				std::array<int64_t, 3> c = { 0, 0, 0 };
				std::string xyz = entry.substr(colon + 1);
				int axis = 0;
				for (size_t cp = 0; cp < xyz.size() && axis < 3;) {
					size_t comma = xyz.find(',', cp);
					c[axis++] = (int64_t)strtoll(xyz.c_str() + cp, nullptr, 10) * 1000000; // metres -> micrometres
					cp = comma == std::string::npos ? xyz.size() : comma + 1;
				}
				origins[z] = c;
			}
			pos = semi == std::string::npos ? list.size() : semi + 1;
		}
	}

	const uint32_t GRID = 4, CUBES = GRID * GRID;
	for (uint32_t ZONE : zones) {
		std::array<int64_t, 3> origin = { 0, 0, 0 };
		auto oit = origins.find(ZONE);
		if (oit != origins.end())
			origin = oit->second;
		const std::string zoneStr = std::to_string(ZONE);
		const std::string marker = encodeTuple({ "netphys", "seed-v1", zoneStr });
		const uint32_t code = netphys::morton::centroidCode(origin[0], origin[1], origin[2]);
		bool initialized = false;
		doTxn([&](FDBTransaction* tr) {
			initialized = false;
			bool present = false;
			fdb_error_t error = keyPresent(tr, marker, present);
			if (error || present)
				return error;

			bool centroidPresent = false;
			error = keyPresent(tr, authKey(netphys::keys::CENTROID_TAG, ZONE, 0), centroidPresent);
			if (error)
				return error;
			bool legacyTransformsPresent = false;
			for (uint32_t gid = 1; gid <= CUBES; gid++) {
				error = keyPresent(tr, authKey(10, ZONE, gid), present);
				if (error)
					return error;
				legacyTransformsPresent = legacyTransformsPresent || present;
			}
			if (legacyTransformsPresent && !centroidPresent) {
				fprintf(stderr, "zone %u has existing transforms but no centroid; manual migration required\n", ZONE);
				exit(1);
			}
			if (centroidPresent) {
				setKV(tr, marker, "1");
				return fdb_error_t(0);
			}

			for (uint32_t gi = 0; gi < CUBES; gi++) {
				uint32_t gid = gi + 1;
				uint32_t gx = gi % GRID, gy = gi / GRID;
				uint8_t tf[36];
				memset(tf, 0, sizeof tf);
				putI64LE(tf + 0, origin[0] + (int64_t)gx * 500000 - 750000); // x micrometres, grid spacing 0.5 m
				putI64LE(tf + 8, origin[1] + (int64_t)gy * 500000 - 750000); // y
				putI64LE(tf + 16, origin[2] + 1000000); // z = origin + 1.0 m (drops under gravity)
				putI16LE(tf + 24, 0);
				putI16LE(tf + 26, 0);
				putI16LE(tf + 28, 0); // vel
				putI16LE(tf + 30, 0);
				putI16LE(tf + 32, 0);
				putI16LE(tf + 34, 0); // rot codes (identity)
				setKV(tr, authKey(10, ZONE, gid), std::string((const char*)tf, sizeof tf));
			}
			setKV(tr, authKey(netphys::keys::CENTROID_TAG, ZONE, 0), netphys::keys::valueU64(code));
			for (uint32_t player : { 101u, 202u }) {
				auto ps = std::to_string(player);
				setKV(tr, encodeTuple({ "edb", "member", ps, zoneStr }), "");
				setKV(tr, encodeTuple({ "edbr", "member", zoneStr, ps }), "");
				setKV(tr, encodeTuple({ "edb", "may_grab", ps, "cube" }), "");
				setKV(tr, encodeTuple({ "edbr", "may_grab", "cube", ps }), "");
			}
			setKV(tr, marker, "1");
			initialized = true;
			return fdb_error_t(0);
		});
		printf("zone %u: %s\n", ZONE, initialized ? "initialized" : "already initialized");
	}

	fdb_stop_network();
	net.join();
	printf("SEED OK\n");
	return 0;
}
