/*
 * HidamaWt.cpp — RFD66606-5014 slice B, in-simulator: WebTransport/HTTP-3 -> REBAC authority commit,
 * deterministic under the Flow simulator. (FDB 8.0 port: Flow actors are C++20 coroutines — ACTOR/
 * state/wait() became plain functions + co_await/co_return; the fz_quic driving and the REBAC commit
 * are unchanged.)
 *
 * fz_quic (picoquic + picotls on mbedTLS, sans-io: "no sockets, no threads, no clock of its own") is
 * driven entirely inside this Flow workload — a logical microsecond clock feeds now_us, and its
 * entropy is forced to the host pool and fed from the simulator's deterministic RNG, so two runs at
 * the same seed produce bit-identical TLS. A client opens a QUIC+mTLS connection, brings up a
 * WebTransport session on /zone, and sends authority requests as WT datagrams; the workload runs each
 * as the REBAC authority commit (spec/Hidama/Authority.lean: holds=9, owner/controls=4, clock=5) on
 * the ambient Flow Transaction. The live refutation of RFD 5005's "QUIC can't run in Sim2" (true for
 * the dropped quinn/h3; false for sans-io fz_quic, which brings its own TLS + takes clock/entropy from
 * the host).
 */
#include "fdbclient/NativeAPI.h"
#include "fdbserver/tester/workloads.h"
#include "flow/Trace.h"
extern "C" {
#include "fz_ca.h"
#include "fz_quic.h"
}
extern "C" void fz_set_fixed_time(int64_t when); // spike 5014: fixed logical clock for x509 verify

namespace {
enum { GRAB = 0, TAKE = 1, STATE = 2, RELEASE = 3 };
enum { OUT_COMMITTED = 0, OUT_DENIED = 1, OUT_CONFLICT = 2, OUT_ERR = 3 };
const char* OUT_NAME[] = { "committed", "denied", "conflict", "error" };
const uint8_t CLEAR_TAGS[4] = { 2, 4, 5, 9 }; // transform/owner/clock/holds, for the clean slate
const uint32_t LOOPBACK_IP = 0x7f000001;
const int STEPS[7][3] = { { GRAB, 7, 101 },    { GRAB, 7, 202 },    { STATE, 7, 101 }, { STATE, 7, 202 },
	                      { RELEASE, 7, 202 }, { RELEASE, 7, 101 }, { TAKE, 7, 202 } };

// Every byte buffer that must live across a co_await goes in one HwtBuf held in the coroutine frame
// (the actor-compiler-era reason — a raw `state` C array couldn't be carried — is gone, but one struct
// keeps the buffers tidy and is cheap in the frame).
struct HwtBuf {
	char root[4096], sCert[4096], sKey[4096], cCert[4096], cKey[4096];
	uint8_t dg[1600], got[1600], req[100];
};

// keys mirror spec/Hidama + netphys_gen.py: tag byte + big-endian zone + big-endian gid.
Key authKey(uint8_t tag, uint32_t zone, uint32_t gid) {
	std::string s(9, '\0');
	s[0] = (char)tag;
	for (int i = 0; i < 4; i++)
		s[1 + i] = (char)(zone >> (24 - 8 * i));
	for (int i = 0; i < 4; i++)
		s[5 + i] = (char)(gid >> (24 - 8 * i));
	return Key(StringRef(s));
}
Value vU32(uint32_t v) {
	std::string s(4, '\0');
	for (int i = 0; i < 4; i++)
		s[i] = (char)(v >> (24 - 8 * i));
	return Value(StringRef(s));
}
Value vU64(uint64_t v) {
	std::string s(8, '\0');
	for (int i = 0; i < 8; i++)
		s[i] = (char)(v >> (56 - 8 * i));
	return Value(StringRef(s));
}
uint32_t beU32(const Value& v) {
	uint32_t r = 0;
	for (int i = 0; i < 4 && i < (int)v.size(); i++)
		r = (r << 8) | (uint8_t)v[i];
	return r;
}
uint64_t beU64(const Value& v) {
	uint64_t r = 0;
	for (int i = 0; i < 8 && i < (int)v.size(); i++)
		r = (r << 8) | (uint8_t)v[i];
	return r;
}
} // namespace

struct HidamaWtWorkload : TestWorkload {
	static constexpr auto NAME = "HidamaWt";
	uint32_t zone;
	std::vector<int> outcomes; // the observed outcome sequence, for check() + the double-run compare
	bool verified = false;

	HidamaWtWorkload(WorkloadContext const& wcx) : TestWorkload(wcx) {
		zone = (uint32_t)getOption(options, "zone"_sr, 7777);
	}

	Future<Void> start(Database const& cx) override { return clientId == 0 ? _run(this, cx) : Void(); }
	Future<bool> check(Database const& cx) override { return clientId != 0 || verified; }
	void getMetrics(std::vector<PerfMetric>&) override {}

	// Feed the fz entropy pool from the simulator's deterministic RNG (reproducible per seed).
	static void feedEntropy() {
		// pool_left() is bytes AVAILABLE in the pool, not free space — top it up to a healthy margin.
		while (fz_entropy_pool_left() < 4096) {
			uint32_t v = deterministicRandom()->randomUInt32();
			if (fz_entropy_feed((const unsigned char*)&v, 4) != 0)
				break; // pool full
		}
	}

	// The REBAC authority commit on the ambient Flow transaction (Authority.lean, live in-sim).
	static Future<int> rebacApply(Database cx, uint32_t zone, uint32_t gid, uint32_t player, int action) {
		Transaction tr(cx);
		try {
			Optional<Value> h = co_await tr.get(authKey(9, zone, gid));
			Optional<Value> o = co_await tr.get(authKey(4, zone, gid));
			Optional<Value> c = co_await tr.get(authKey(5, zone, gid));
			uint64_t clk = c.present() ? beU64(c.get()) : 0;
			bool blocked = h.present() && beU32(h.get()) != player; // blockedBy: held by another
			if (action == GRAB || action == TAKE) {
				if (blocked)
					co_return OUT_DENIED;
				if (action == GRAB)
					tr.set(authKey(9, zone, gid), vU32(player));
				tr.set(authKey(4, zone, gid), vU32(player)); // a grab takes controls too
			} else if (action == STATE) {
				uint32_t ctrl = o.present() ? beU32(o.get()) : 0;
				if (ctrl != player)
					co_return OUT_DENIED;
				tr.set(authKey(2, zone, gid), vU32(player)); // stand-in transform
			} else { // RELEASE
				if (!(h.present() && beU32(h.get()) == player))
					co_return OUT_DENIED;
				tr.clear(authKey(9, zone, gid));
			}
			tr.set(authKey(5, zone, gid), vU64(clk + 1));
			co_await tr.commit();
			co_return OUT_COMMITTED;
		} catch (Error& e) {
			if (e.code() == error_code_not_committed)
				co_return OUT_CONFLICT;
			co_return OUT_ERR;
		}
	}

	static Future<Void> _run(HidamaWtWorkload* self, Database cx) {
		// deterministic crypto: a fixed logical clock for x509 time validation, host entropy from the sim RNG.
		const int64_t SIM_TIME = 1700000000;
		fz_set_fixed_time(SIM_TIME);
		fz_entropy_force_host(1);
		feedEntropy();
		ASSERT(fz_crypto_init() == 0);

		fz_ca* ca = fz_ca_new(SIM_TIME - 3600, 86400);
		ASSERT(ca != nullptr);
		HwtBuf b;
		ASSERT(fz_ca_root_pem(ca, b.root, sizeof b.root) >= 0);
		{
			char csr[4096];
			fz_key* sk = fz_key_new();
			ASSERT(sk != nullptr);
			ASSERT(fz_key_csr_pem(sk, "server.zone.fabric.internal", csr, sizeof csr) >= 0);
			ASSERT(fz_key_pem(sk, b.sKey, sizeof b.sKey) >= 0);
			ASSERT(
			    fz_ca_issue(
			        ca, csr, "server.zone.fabric.internal", SIM_TIME - 60, FZ_MAX_SECONDS, b.sCert, sizeof b.sCert) >=
			    0);
			fz_key_free(sk);
			fz_key* ck = fz_key_new();
			ASSERT(ck != nullptr);
			ASSERT(fz_key_csr_pem(ck, "client.zone.fabric.internal", csr, sizeof csr) >= 0);
			ASSERT(fz_key_pem(ck, b.cKey, sizeof b.cKey) >= 0);
			ASSERT(
			    fz_ca_issue(
			        ca, csr, "client.zone.fabric.internal", SIM_TIME - 60, FZ_MAX_SECONDS, b.cCert, sizeof b.cCert) >=
			    0);
			fz_key_free(ck);
		}

		uint64_t t = 1000000; // logical microsecond clock (never the wall clock)
		fz_quic* server = fz_quic_new(1, b.sCert, b.sKey, b.root, t);
		fz_quic* client = fz_quic_new(0, b.cCert, b.cKey, b.root, t);
		ASSERT(server && client);
		fz_quic_connect(client, LOOPBACK_IP, 4433, "server.zone.fabric.internal", t);

		// Pump the two peers to a live WebTransport session (the shim.cpp pattern), advancing the
		// logical clock and letting the simulator's time pass between rounds.
		int round = 0;
		for (; round < 300; round++) {
			t += 1000;
			feedEntropy();
			size_t count = 0;
			uint32_t toip;
			uint16_t toport;
			for (int k = 0; k < 20; k++) {
				fz_quic_prepare(client, t, b.dg, sizeof b.dg, &count, &toip, &toport);
				if (!count)
					break;
				fz_quic_incoming(server, b.dg, count, LOOPBACK_IP, 50000, LOOPBACK_IP, 4433, t + 5000);
			}
			t += 5000;
			for (int k = 0; k < 20; k++) {
				fz_quic_prepare(server, t, b.dg, sizeof b.dg, &count, &toip, &toport);
				if (!count)
					break;
				fz_quic_incoming(client, b.dg, count, LOOPBACK_IP, 4433, LOOPBACK_IP, 50000, t + 5000);
			}
			t += 5000;
			if (fz_quic_session(client) == FZ_WT_UP && fz_quic_session(server) == FZ_WT_UP)
				break;
			if (round % 4 == 0)
				co_await delay(0.001); // deterministic sim-time advance + yield
		}
		ASSERT(fz_quic_session(client) == FZ_WT_UP && fz_quic_session(server) == FZ_WT_UP);
		TraceEvent("HidamaWtSessionUp").detail("Rounds", round);

		// Clean slate for the demo cube, then drive the authority scenario over WT datagrams.
		Transaction tr(cx);
		while (true) {
			Error err;
			try {
				for (int ti = 0; ti < 4; ti++)
					tr.clear(authKey(CLEAR_TAGS[ti], self->zone, 7));
				co_await tr.commit();
				break;
			} catch (Error& e) {
				err = e;
			}
			co_await tr.onError(err);
		} // co_await forbidden in a catch handler (C++20)

		for (int si = 0; si < 7; si++) {
			memset(b.req, 0, sizeof b.req);
			b.req[0] = (uint8_t)STEPS[si][0];
			for (int i = 0; i < 4; i++)
				b.req[1 + i] = (uint8_t)(self->zone >> (24 - 8 * i));
			for (int i = 0; i < 4; i++)
				b.req[5 + i] = (uint8_t)((uint32_t)STEPS[si][1] >> (24 - 8 * i));
			for (int i = 0; i < 4; i++)
				b.req[9 + i] = (uint8_t)((uint32_t)STEPS[si][2] >> (24 - 8 * i));
			fz_quic_send_datagram(client, b.req, sizeof b.req);
			int outcome = OUT_ERR;
			for (int r2 = 0; r2 < 300; r2++) {
				t += 1000;
				feedEntropy();
				{
					size_t count = 0;
					uint32_t toip;
					uint16_t toport; // block-scoped: must not cross the co_await below
					for (int k = 0; k < 20; k++) {
						fz_quic_prepare(client, t, b.dg, sizeof b.dg, &count, &toip, &toport);
						if (!count)
							break;
						fz_quic_incoming(server, b.dg, count, LOOPBACK_IP, 50000, LOOPBACK_IP, 4433, t + 5000);
					}
				}
				t += 5000;
				size_t n = fz_quic_take_datagram(server, b.got, sizeof b.got);
				if (n >= 13) {
					int o = co_await rebacApply(cx,
					                            (uint32_t)(((uint32_t)b.got[1] << 24) | ((uint32_t)b.got[2] << 16) |
					                                       ((uint32_t)b.got[3] << 8) | b.got[4]),
					                            (uint32_t)(((uint32_t)b.got[5] << 24) | ((uint32_t)b.got[6] << 16) |
					                                       ((uint32_t)b.got[7] << 8) | b.got[8]),
					                            (uint32_t)(((uint32_t)b.got[9] << 24) | ((uint32_t)b.got[10] << 16) |
					                                       ((uint32_t)b.got[11] << 8) | b.got[12]),
					                            (int)b.got[0]);
					uint8_t rep[4] = { (uint8_t)o, 0, 0, 0 };
					fz_quic_send_datagram(server, rep, sizeof rep);
				}
				{
					size_t count = 0;
					uint32_t toip;
					uint16_t toport; // fresh scratch: this pump is after the co_await
					for (int k = 0; k < 20; k++) {
						fz_quic_prepare(server, t, b.dg, sizeof b.dg, &count, &toip, &toport);
						if (!count)
							break;
						fz_quic_incoming(client, b.dg, count, LOOPBACK_IP, 4433, LOOPBACK_IP, 50000, t + 5000);
					}
				}
				t += 5000;
				n = fz_quic_take_datagram(client, b.got, sizeof b.got);
				if (n >= 1) {
					outcome = (int)b.got[0];
					break;
				}
				if (r2 % 4 == 0)
					co_await delay(0.001);
			}
			self->outcomes.push_back(outcome);
			TraceEvent("HidamaWtStep")
			    .detail("Step", si)
			    .detail("Action", STEPS[si][0])
			    .detail("Player", STEPS[si][2])
			    .detail("Outcome", OUT_NAME[outcome < 4 ? outcome : 3]);
		}

		// The REBAC policy, enforced across HTTP/3 into the serializable store:
		// grab, denied, committed, denied, denied, committed, committed.
		static const int expect[7] = { OUT_COMMITTED, OUT_DENIED,    OUT_COMMITTED, OUT_DENIED,
			                           OUT_DENIED,    OUT_COMMITTED, OUT_COMMITTED };
		bool ok = self->outcomes.size() == 7;
		for (int i = 0; ok && i < 7; i++)
			ok = self->outcomes[i] == expect[i];
		TraceEvent("HidamaWtResult").detail("Ok", ok);
		ASSERT(ok);
		fz_quic_free(client);
		fz_quic_free(server);
		fz_ca_free(ca);
		self->verified = true;
		co_return;
	}
};

WorkloadFactory<HidamaWtWorkload> HidamaWtWorkloadFactory(UntrustedMode::False);
