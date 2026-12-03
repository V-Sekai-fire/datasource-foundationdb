// seed.cpp — seed the cube-world cluster via libfdb_c (the sealed seam):
//   1. the MuJoCo guest ELF as the content-addressed asset relation ("asset","mujoco-guest",shaHex,idxBE8)
//      -> 1 KiB chunks, 64 per commit (~64 KiB), the exact keyspace RelEngine::foldChunks folds back.
//   2. the initial cube world: TF transform bytes on authority tag 10, a 4x4 grid of 16 cubes.
//   3. the REBAC relations for grab/throw/reset authority, as EDB facts (rules/facts as DATA).
#define FDB_API_VERSION 800
#include "foundationdb/fdb_c.h"
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <thread>
#include <fstream>

// ---- the engine's string-tuple encoding (verbatim from RelEngine.h encodeElement/encodeTuple) ----
static void encodeElement(std::string& out, const std::string& e) {
	out.push_back('\x02');
	for (char c : e) {
		out.push_back(c);
		if (c == 0)
			out.push_back('\xff');
	}
	out.push_back('\x00');
}
static std::string encodeTuple(const std::vector<std::string>& els) {
	std::string o;
	for (auto& e : els)
		encodeElement(o, e);
	return o;
}
// authority key (NetphysCore detail::authKey): tag u8 | zone be32 | gid be32
static std::string authKey(uint8_t tag, uint32_t zone, uint32_t gid) {
	std::string k(9, '\0');
	k[0] = (char)tag;
	for (int i = 0; i < 4; i++)
		k[1 + i] = (char)(zone >> (24 - 8 * i));
	for (int i = 0; i < 4; i++)
		k[5 + i] = (char)(gid >> (24 - 8 * i));
	return k;
}

// ---- compact SHA-256 (same core as NetphysCompute.cpp) ----
struct Sha256 {
	uint32_t h[8];
	uint64_t len;
	uint8_t buf[64];
	size_t n;
	Sha256() : len(0), n(0) {
		const uint32_t iv[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
			                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
		for (int i = 0; i < 8; i++)
			h[i] = iv[i];
	}
	static uint32_t ror(uint32_t x, int r) { return (x >> r) | (x << (32 - r)); }
	void block(const uint8_t* p) {
		static const uint32_t k[64] = {
			0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
			0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
			0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
			0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
			0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
			0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
			0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
			0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
		};
		uint32_t w[64];
		for (int i = 0; i < 16; i++) {
			size_t j = (size_t)i * 4;
			w[i] = ((uint32_t)p[j] << 24) | ((uint32_t)p[j + 1] << 16) | ((uint32_t)p[j + 2] << 8) | p[j + 3];
		}
		for (int i = 16; i < 64; i++) {
			uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
			uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
		for (int i = 0; i < 64; i++) {
			uint32_t S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25), ch = (e & f) ^ (~e & g);
			uint32_t t1 = hh + S1 + ch + k[i] + w[i];
			uint32_t S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22), maj = (a & b) ^ (a & c) ^ (b & c);
			uint32_t t2 = S0 + maj;
			hh = g;
			g = f;
			f = e;
			e = d + t1;
			d = c;
			c = b;
			b = a;
			a = t1 + t2;
		}
		h[0] += a;
		h[1] += b;
		h[2] += c;
		h[3] += d;
		h[4] += e;
		h[5] += f;
		h[6] += g;
		h[7] += hh;
	}
	void update(const uint8_t* p, size_t c) {
		len += c;
		while (c) {
			buf[n++] = *p++;
			c--;
			if (n == 64) {
				block(buf);
				n = 0;
			}
		}
	}
	void finish(uint8_t out[32]) {
		uint64_t bits = len * 8;
		uint8_t pad = 0x80;
		update(&pad, 1);
		uint8_t z = 0;
		while (n != 56)
			update(&z, 1);
		uint8_t lb[8];
		for (int i = 0; i < 8; i++)
			lb[i] = (uint8_t)(bits >> (56 - 8 * i));
		update(lb, 8);
		for (int i = 0; i < 8; i++) {
			size_t j = (size_t)i * 4;
			out[j] = (uint8_t)(h[i] >> 24);
			out[j + 1] = (uint8_t)(h[i] >> 16);
			out[j + 2] = (uint8_t)(h[i] >> 8);
			out[j + 3] = (uint8_t)h[i];
		}
	}
};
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
		build(tr);
		FDBFuture* cf = fdb_transaction_commit(tr);
		check(fdb_future_block_until_ready(cf), "commit_block");
		fdb_error_t ce = fdb_future_get_error(cf);
		fdb_future_destroy(cf);
		if (ce == 0) {
			fdb_transaction_destroy(tr);
			return;
		}
		FDBFuture* ef = fdb_transaction_on_error(tr, ce);
		check(fdb_future_block_until_ready(ef), "onerror_block");
		fdb_error_t ee = fdb_future_get_error(ef);
		fdb_future_destroy(ef);
		check(ee, "on_error");
	}
}
static void setKV(FDBTransaction* tr, const std::string& k, const std::string& v) {
	fdb_transaction_set(tr, (const uint8_t*)k.data(), (int)k.size(), (const uint8_t*)v.data(), (int)v.size());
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
	Sha256 s;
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
		});
		commits++;
	}
	printf("seeded asset: %zu chunks in %zu commits (<=64 KiB each)\n", total, commits);

	// 2. the initial cube world: 16 cubes, 4x4 grid, TF transform on authority tag 10 (TF_LEN=36).
	const uint32_t ZONE = 7777, GRID = 4, CUBES = GRID * GRID;
	doTxn([&](FDBTransaction* tr) {
		for (uint32_t gi = 0; gi < CUBES; gi++) {
			uint32_t gid = gi + 1;
			uint32_t gx = gi % GRID, gy = gi / GRID;
			uint8_t tf[36];
			memset(tf, 0, sizeof tf);
			putI64LE(tf + 0, (int64_t)gx * 500000 - 750000); // x micrometres, grid spacing 0.5 m
			putI64LE(tf + 8, (int64_t)gy * 500000 - 750000); // y
			putI64LE(tf + 16, 1000000); // z = 1.0 m (drops under gravity)
			putI16LE(tf + 24, 0);
			putI16LE(tf + 26, 0);
			putI16LE(tf + 28, 0); // vel
			putI16LE(tf + 30, 0);
			putI16LE(tf + 32, 0);
			putI16LE(tf + 34, 0); // rot codes (identity)
			setKV(tr, authKey(10, ZONE, gid), std::string((const char*)tf, sizeof tf));
			// clock starts at 0 (absent = 0); holds/owner absent = ungrabbed.
		}
	});
	printf("seeded cube world: %u cubes (4x4 grid, z=1.0m) on zone %u\n", CUBES, ZONE);

	// 3. REBAC relations for grab/throw/reset authority, as EDB facts (rules/facts as data). Two players
	//    (101, 202) are members of the zone and may grab; stored as the binary EDB relation "member"
	//    plus its reverse index "edbr", exactly the keyspace RelEngine resolves.
	doTxn([&](FDBTransaction* tr) {
		auto zoneStr = std::to_string(ZONE);
		for (uint32_t player : { 101u, 202u }) {
			auto ps = std::to_string(player);
			setKV(tr, encodeTuple({ "edb", "member", ps, zoneStr }), "");
			setKV(tr, encodeTuple({ "edbr", "member", zoneStr, ps }), "");
			// may_grab(player, "cube") capability fact
			setKV(tr, encodeTuple({ "edb", "may_grab", ps, "cube" }), "");
			setKV(tr, encodeTuple({ "edbr", "may_grab", "cube", ps }), "");
		}
	});
	printf("seeded REBAC: members {101,202} of zone %u, may_grab cube (EDB + reverse index)\n", ZONE);

	fdb_stop_network();
	net.join();
	printf("SEED OK\n");
	return 0;
}
