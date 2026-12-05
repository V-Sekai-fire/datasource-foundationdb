/*
 * NetphysCompute.cpp - Plan I: the PHYSICS determinism gate for the carved libnetphys COMPUTE layer.
 *
 * The de-risk spike 5023 proved, standalone, that MuJoCo mj_step runs bit-identically on the FlowRV
 * interpreter core (144.5M instructions, fork-free, double-run bit-identical digest). This gate proves
 * the same property THROUGH the carved layer with the REAL guest: it stores the rv64gc MuJoCo cube-world
 * server ELF (the embedded cube+floor+gravity model, 1000 real mj_steps, libm/libc/libstdc++ compiled
 * INTO the guest -- no host ecalls for math) as a content-addressed asset RELATION in FDB, loads it back
 * with a RelEngine ordered-fold query (guest-as-data), runs it on the carved FlowRV interpreter inside
 * the Sim2/BUGGIFY world over the gate's seam-A/-B adapters, and checks the guest's mjc_digest is (a) the
 * cross-host golden MuJoCo value (seed-independent -- the carve preserved the exact f64 instruction
 * semantics) and (b) double-run bit-identical, together with an IODIGEST that folds the IIoDriver
 * clock/entropy seam (seed-dependent, double-run stable). The guest talks the real MuJoCo glibc syscall
 * ABI (write/getrandom/clock_gettime/brk/mmap/exit_group), so the carved Linux-syscall bridge is
 * exercised end to end; the cubes fall under gravity and rest on the floor.
 *
 * Determinism (the Plan I gate): the interpreter is pure arithmetic over a flat arena and the seam-B
 * clock + entropy are injected (a counter + a seeded PRNG), so `fdbserver -r simulation -b on` is
 * fork-free and double-run bit-identical.
 */
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>
#include "fdbclient/NativeAPI.h"
#include "fdbserver/tester/workloads.h"
#include "flow/Trace.h"
// Plan I: the COMPUTE layer lives in libnetphys behind the two seams. This workload is the gate DRIVER:
// it provides the gate's seam-A adapter (Flow `Transaction` -> the NetphysTxn concept) and a seam-B sim
// IIoDriver (an injected deterministic clock + a seeded entropy stream), and drives the carved layer.
#include "fdbserver/netphys/IIoDriver.h"
#include "fdbserver/netphys/INetphysTxn.h"
#include "NetphysFlowTxn.h"
#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/RelEngine.h"
#include "fdbserver/netphys/Sha256.h"

namespace {

// The cross-host golden MuJoCo digest: the qpos/qvel hash after 1000 real mj_steps of the cube+floor+
// gravity world (de-risk evidence/mujoco_mjstep.txt: double-run and address-independent on this core).
// The carved interpreter must reproduce it bit-for-bit, seed-independently.
const uint64_t MJC_GOLDEN = 0x3d1cb7abfcbe0740ULL;

using netphys::gate::FlowTxnAdapter;

// ── seam B (gate): the sim IIoDriver -- an INJECTED deterministic clock + a seeded entropy stream. ──
// The two double-run passes construct a fresh driver from the SAME captured seed, so the clock and
// entropy are bit-identical across the passes (the sim's own RNG would have advanced between them).
// The seed itself comes from deterministicRandom(), so it varies per sim seed (fork-free) and the
// sim's Unseed replay reproduces it. The compute gate uses no UDP; udp_* are inert.
struct SimIoDriver final : netphys::IIoDriver {
	uint64_t clock;
	uint64_t rngState;
	explicit SimIoDriver(uint64_t p_seed)
	  : clock(1000000 + (p_seed & 0xffff) * 1000), rngState(p_seed ^ 0x9e3779b97f4a7c15ULL) {}
	uint64_t now_us() override {
		clock += netphys::TICK_PERIOD_US;
		return clock;
	}
	void entropy_feed(const uint8_t*, size_t) override {}
	void random_fill(uint8_t* r_buf, size_t p_count) override {
		for (size_t i = 0; i < p_count; i++) {
			rngState = rngState * 6364136223846793005ULL + 1442695040888963407ULL;
			r_buf[i] = (uint8_t)(rngState >> 33);
		}
	}
	size_t udp_poll(uint32_t*, uint16_t*, uint8_t*, size_t) override { return 0; }
	void udp_send(uint32_t, uint16_t, const uint8_t*, size_t) override {}
};

// A compact dependency-free SHA-256 for the content address (same core as NetphysServer.cpp).
std::string hex(const uint8_t* p, size_t n) {
	std::string out;
	for (size_t i = 0; i < n; i++) {
		static const char* d = "0123456789abcdef";
		out.push_back(d[p[i] >> 4]);
		out.push_back(d[p[i] & 0xf]);
	}
	return out;
}

} // namespace

struct NetphysComputeWorkload : TestWorkload {
	static constexpr auto NAME = "NetphysCompute";
	std::string guestElfPath;
	uint32_t zone;
	int64_t arenaMiB;
	bool verified = false;
	uint64_t mjcDigest = 0, ioDigestFirst = 0, ioDigestSecond = 0;
	bool golden = false, doubleRunIdentical = false, worldOk = false;

	NetphysComputeWorkload(WorkloadContext const& wcx) : TestWorkload(wcx) {
		guestElfPath = getOption(options, "guestElf"_sr, "mjc_world_guest.elf"_sr).toString();
		zone = (uint32_t)getOption(options, "zone"_sr, 7777);
		arenaMiB = getOption(options, "arenaMiB"_sr, (int64_t)16);
	}

	Future<Void> start(Database const& cx) override { return clientId == 0 ? _run(this, cx) : Void(); }
	Future<bool> check(Database const& cx) override { return clientId != 0 || verified; }
	void getMetrics(std::vector<PerfMetric>&) override {}

	// Chunk the guest ELF into the content-addressed asset relation ("asset","mujoco-guest",sha,idxBE8)
	// -> bytes, exactly the keyspace RelEngine::foldChunks folds back in key order (guest-as-data). The
	// real MuJoCo guest is ~3.6 MiB, so the chunks are seeded in small batched transactions rather than
	// one commit: the memory storage engine's single-commit path chokes on a multi-MiB write under
	// BUGGIFY fault injection on some seeds, and foldChunks reads the relation in key order regardless of
	// how many transactions wrote it. Each batch retries on its own transient.
	static Future<Void> seedGuestAsset(Database cx, std::string path, std::string shaHex, std::vector<uint8_t> elf) {
		const size_t CHUNK = 1024;
		const size_t CHUNKS_PER_TXN = 64; // ~64 KiB a commit -- small enough for the sim's fault injection
		size_t totalChunks = (elf.size() + CHUNK - 1) / CHUNK;
		for (size_t batchStart = 0; batchStart < totalChunks; batchStart += CHUNKS_PER_TXN) {
			size_t batchEnd = std::min(batchStart + CHUNKS_PER_TXN, totalChunks);
			Transaction tr(cx);
			for (;;) {
				// co_await must not appear in a catch handler: capture the error, retry after.
				Error err;
				try {
					for (size_t chunkIndex = batchStart; chunkIndex < batchEnd; chunkIndex++) {
						size_t offset = chunkIndex * CHUNK;
						size_t count = std::min(CHUNK, elf.size() - offset);
						std::string indexBE(8, '\0');
						for (int b = 0; b < 8; b++) {
							indexBE[b] = (char)(chunkIndex >> (56 - 8 * b));
						}
						netphys::ByteString key = netphys::releng::encodeTuple({ netphys::ByteView("asset"),
						                                                         netphys::ByteView("mujoco-guest"),
						                                                         netphys::ByteView(shaHex),
						                                                         netphys::ByteView(indexBE) });
						netphys::ByteString value((const char*)&elf[offset], count);
						tr.set(Key(StringRef((const uint8_t*)key.data(), key.size())),
						       Value(StringRef((const uint8_t*)value.data(), value.size())));
					}
					co_await tr.commit();
					break;
				} catch (Error& e) {
					err = e;
				}
				co_await tr.onError(err);
			}
		}
		co_return;
	}

	// Run the carved COMPUTE layer once: load the guest ELF by a RelEngine fold over the asset relation,
	// then step it on the carved FlowRV interpreter over the gate seam adapters. Returns the captured
	// guest stdout (the thin-Variant pose/digest out-buffer) to the caller.
	static Future<std::string> runWorld(Database cx, std::string shaHex, int64_t arenaMiB, uint64_t ioSeed) {
		SimIoDriver io(ioSeed);
		netphys::NetphysCore<FlowTxnAdapter> core(io);
		core.setGuest(netphys::ByteView("mujoco-guest"),
		              netphys::ByteView(shaHex),
		              (uint64_t)arenaMiB * 1024 * 1024,
		              200000000ull);
		Transaction tr(cx);
		FlowTxnAdapter adapter{ &tr };
		// The fold read of the multi-MiB asset relation can hit a transient (transaction_too_old /
		// future_version) while the distributor relocates its shard; onError resets to a fresh read version
		// and backs off, then the whole load replays (a fresh FlowRV and a fresh fold each attempt, so the
		// guest step -- which runs only after a successful fold -- never repeats). getRange re-raises the
		// raw Flow Error, so the transient keeps its code across the foldChunks coroutine boundary instead
		// of flattening to unknown_error. Deterministic under BUGGIFY: the same seed drives the same
		// shard-move schedule, so both passes replay alike.
		for (;;) {
			// co_await must not appear in a catch handler: capture the error, call onError after it.
			Error err;
			try {
				co_await core.loadAndStepWorld(adapter);
				break;
			} catch (netphys::TxnError& e) {
				if (e.code == error_code_actor_cancelled)
					throw Error::fromCode(error_code_actor_cancelled);
				err = Error::fromCode(e.code);
			} catch (Error& e) {
				if (e.code() == error_code_actor_cancelled)
					throw;
				err = e;
			}
			co_await tr.onError(err);
		}
		co_return core.lastWorldStdout();
	}

	static Future<Void> _run(NetphysComputeWorkload* self, Database cx) {
		// 1. Read the guest ELF and content-address it.
		std::vector<uint8_t> elf;
		{
			std::ifstream file(self->guestElfPath, std::ios::binary);
			elf.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
		}
		ASSERT(!elf.empty());
		uint8_t digest[32];
		netphys::Sha256 sha;
		sha.update(elf.data(), elf.size());
		sha.finish(digest);
		std::string shaHex = hex(digest, 32);

		// 2. Store it as the content-addressed asset RELATION in the logical DB.
		co_await seedGuestAsset(cx, self->guestElfPath, shaHex, elf);

		// 3+4. Two independent passes, seeded from ONE captured deterministicRandom() value so the seam-B
		// clock + entropy are bit-identical across the passes: the double-run physics determinism check.
		uint64_t ioSeed = deterministicRandom()->randomUInt64();
		std::string out1 = co_await runWorld(cx, shaHex, self->arenaMiB, ioSeed);
		std::string out2 = co_await runWorld(cx, shaHex, self->arenaMiB, ioSeed);

		std::optional<uint64_t> mjc1 = netphys::NetphysCore<FlowTxnAdapter>::digestFromStdout(out1, "MJC");
		std::optional<uint64_t> mjc2 = netphys::NetphysCore<FlowTxnAdapter>::digestFromStdout(out2, "MJC");
		std::optional<uint64_t> io1 = netphys::NetphysCore<FlowTxnAdapter>::digestFromStdout(out1, "IODIGEST");
		std::optional<uint64_t> io2 = netphys::NetphysCore<FlowTxnAdapter>::digestFromStdout(out2, "IODIGEST");

		self->worldOk = mjc1.has_value() && mjc2.has_value() && io1.has_value() && io2.has_value();
		if (self->worldOk) {
			self->mjcDigest = mjc1.value();
			self->ioDigestFirst = io1.value();
			self->ioDigestSecond = io2.value();
			// The cross-host golden MuJoCo digest (carve preserved the exact f64 semantics; seed-independent).
			self->golden = mjc1.value() == MJC_GOLDEN && mjc2.value() == MJC_GOLDEN;
			// Double-run bit-identical (both the real mj_step compute AND the IIoDriver clock/entropy seam).
			self->doubleRunIdentical = mjc1.value() == mjc2.value() && io1.value() == io2.value();
		}

		TraceEvent("NetphysComputeResult")
		    .detail("GuestSha256", shaHex)
		    .detail("WorldOk", self->worldOk)
		    .detail("MjcDigest", format("%016llx", (unsigned long long)self->mjcDigest))
		    .detail("Golden", self->golden)
		    .detail("IoDigest", format("%016llx", (unsigned long long)self->ioDigestFirst))
		    .detail("DoubleRunIdentical", self->doubleRunIdentical);

		ASSERT(self->worldOk && self->golden && self->doubleRunIdentical);
		self->verified = true;
		co_return;
	}
};

WorkloadFactory<NetphysComputeWorkload> NetphysComputeWorkloadFactory(UntrustedMode::False);
