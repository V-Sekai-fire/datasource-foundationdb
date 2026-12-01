// SPDX-FileCopyrightText: 2026 K. S. Ernest (iFire) Lee
// SPDX-License-Identifier: MIT
// Standalone validation for the native casync asset layer: SHA-512/256 (OpenSSL EVP) against the
// NIST vectors, the in-memory and FDB-backed ChunkStores, caibx round-trip, dedup, integrity, and
// the CH_ASSET serve/Fetch protocol over the deterministic loopback transport. No FDB/Flow needed.
#include "casync.h"
#include "casync_fdb.h"
#include "../transport/transport.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <string>

using namespace fabric;
using namespace fabric::casync;

static int g_fails = 0;
#define CHECK(cond, msg)                                                                             \
	do {                                                                                             \
		if (!(cond)) {                                                                               \
			std::printf("FAIL: %s\n", msg);                                                          \
			++g_fails;                                                                               \
		} else {                                                                                     \
			std::printf("ok:   %s\n", msg);                                                          \
		}                                                                                            \
	} while (0)

static std::string sha_hex(const char *s) {
	return hex_from_id(sha512_256(reinterpret_cast<const uint8_t *>(s), std::strlen(s)));
}

int main() {
	// (a) SHA-512/256 vs the NIST vectors — proves the OpenSSL EVP swap and ties the chunk id to the
	// hidama Lean spec (which validates the same standard SHA-512/256).
	CHECK(sha_hex("") == "c672b8d1ef56ed28ab87c3622c5114069bdd3ad7b8f9737498d0c01ecef0967a", "NIST SHA-512/256 empty");
	CHECK(sha_hex("abc") == "53048e2681941ef99b2e29b76b4c7dabe4c2d0c634fc6d46e0e2f13107e7af23", "NIST SHA-512/256 abc");
	CHECK(sha_hex("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu")
	          == "3928e184fb8690f840da3988121d31be65cb9d3ef83ee6146feac861e19b563a",
		"NIST SHA-512/256 112-byte (2-block + length straddle)");

	// A sub-16KiB blob is one span, so its id == sha512_256(whole blob) — the exact single-chunk
	// identity the Lean spec's chunker golden asserts.
	Bytes small;
	for (int i = 0; i < 1000; ++i) small.push_back(uint8_t((i * 37 + 11) & 0xFF));
	{
		auto spans = chunk_spans(small);
		CHECK(spans.size() == 1 && spans[0].start == 0 && spans[0].size == small.size(), "sub-16KiB blob = one span");
		ChunkId direct = sha512_256(small.data(), small.size());
		ChunkId viaSpan = sha512_256(small.data() + spans[0].start, spans[0].size);
		CHECK(direct == viaSpan, "single-span id == sha512_256(blob) (spec id identity)");
	}

	// A ~600 KiB blob exercises multi-chunk CDC + a multi-entry caibx table.
	Bytes blob;
	for (int i = 0; i < 600000; ++i) blob.push_back(uint8_t((i * 2654435761u) >> 13));
	CHECK(chunk_spans(blob).size() >= 3, "600 KiB blob cuts into several chunks");

	// (c) in-memory ChunkStore put -> assemble round-trip.
	ChunkStore store;
	Bytes caibx = store.put(blob);
	Bytes out;
	std::string err;
	CHECK(assemble(caibx, store, out, err) && out == blob, "in-memory store put/assemble round-trip");

	// caibx write -> parse -> write round-trips byte-for-byte.
	std::vector<CaibxChunk> parsed;
	CHECK(parse_caibx(caibx, parsed, err), "caibx parse");
	CHECK(write_caibx(parsed) == caibx, "caibx write(parse(x)) == x");

	// FDB-backed store over a mock transaction (std::map): round-trip, dedup, integrity.
	std::map<Bytes, Bytes> kv;
	FdbChunkStore fstore(
		[&](const Bytes &k, Bytes &o) { auto it = kv.find(k); if (it == kv.end()) return false; o = it->second; return true; },
		[&](const Bytes &k, const Bytes &v) { kv[k] = v; });
	Bytes fcaibx = fstore.put(blob);
	Bytes fout;
	CHECK(fstore.assemble(fcaibx, fout, err) && fout == blob, "FDB-backed store round-trip");
	size_t keysAfterFirst = kv.size();
	fstore.put(blob);
	CHECK(kv.size() == keysAfterFirst, "FDB dedup: re-putting the same blob adds no keys");
	CHECK(fcaibx == caibx, "FDB and in-memory stores agree on the caibx (same chunking + ids)");
	{
		// Tamper one stored (compressed) chunk; the digest re-check must reject it.
		auto it = kv.begin();
		it->second[it->second.size() / 2] ^= 0xFF;
		Bytes t;
		CHECK(!fstore.assemble(fcaibx, t, err), "integrity: a tampered chunk is rejected, not returned");
	}

	// CH_ASSET serve/Fetch over the deterministic loopback transport.
	{
		const int SERVER = 1, CLIENT = 2;
		LoopbackNet net;
		LoopbackNet::Endpoint &serverEp = net.add(SERVER);
		LoopbackNet::Endpoint &clientEp = net.add(CLIENT);
		ChunkStore server; // seed the server with every chunk the blob needs
		server.put(blob);
		Fetch f;
		CHECK(f.begin(caibx, SERVER, err), "Fetch.begin parses the index");
		bool done = false;
		for (int round = 0; round < 100000 && !f.failed() && !done; ++round) {
			done = f.poll(clientEp);
			net.deliver();
			serve(serverEp, server);
			net.deliver();
		}
		Bytes got;
		CHECK(done && !f.failed() && f.result(got) && got == blob, "Fetch reassembles the blob from the server");

		// A server missing a chunk -> Fetch fails cleanly (CHUNK_MISSING path), never corrupt data.
		LoopbackNet net2;
		LoopbackNet::Endpoint &s2 = net2.add(SERVER);
		LoopbackNet::Endpoint &c2 = net2.add(CLIENT);
		ChunkStore holed; // empty: every request answered with CHUNK_MISSING
		Fetch f2;
		f2.begin(caibx, SERVER, err);
		bool done2 = false;
		for (int round = 0; round < 100000 && !f2.failed() && !done2; ++round) {
			done2 = f2.poll(c2);
			net2.deliver();
			serve(s2, holed);
			net2.deliver();
		}
		CHECK(f2.failed() || !done2, "Fetch against a holed server fails, does not falsely complete");
	}

	std::printf(g_fails ? "\n%d CHECK(S) FAILED\n" : "\nALL CHECKS PASSED\n", g_fails);
	return g_fails ? 1 : 0;
}
