/*
 * NetphysServer.cpp — Plan H S0: the externally-reachable netphys WebTransport SERVER role.
 *
 * FlowQuicUdp (RFD 5018) proved the sans-io fz_quic core over a real Net2/Sim2 IUDPSocket as a
 * loopback echo. This extends that one driver into a server that accepts many browser WebTransport
 * sessions, routes each incoming GRAB/TAKE/RELEASE datagram to the authority, and pushes a STATE feed:
 * after every commit it broadcasts the affected EntityPacket to all sessions, plus a periodic full
 * snapshot of the cube subspace. The authority is rebacApply — reused verbatim from HidamaWt.cpp:81-108
 * (spec/Hidama/Authority.lean: holds=9, owner/controls=4, clock=5); per Plan H it is NOT unified with
 * the op-32 referee. The fz_ca short-lived self-signed leaf's SHA-256 is exposed (base64url) so a
 * browser pins it via serverCertificateHashes.
 *
 * fz_quic is single-connection, so the server keeps one engine per peer and demultiplexes datagrams by
 * sender address — the model a real public UDP socket uses too. Determinism (the Plan H gate): the core
 * is sans-io on an injected clock + sim entropy and the authority commit is the serializable guarded
 * commit, so `fdbserver -r simulation -b on` is fork-free and double-run bit-identical. Browsers cannot
 * run in-sim, so the gate drives sim client engines over Sim2 sockets as stand-ins; a Net2 edge swaps
 * real time/entropy and a bound public UDP socket with this driver unchanged.
 */
#include <cstring>
#include <optional>
#include "fdbclient/NativeAPI.h"
#include "fdbserver/tester/workloads.h"
#include "flow/IUDPSocket.h"
#include "flow/Trace.h"
// Plan I Stage 2: the authority + wire now live in libnetphys, behind the two seams. This workload is
// the sim-gate DRIVER: it provides the gate's seam-A adapter (Flow `Transaction` -> the NetphysTxn
// concept) and drives the carved layer, proving the carve is behaviour-identical under BUGGIFY.
#include "fdbserver/netphys/INetphysTxn.h"
#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/NetphysWire.h"
extern "C" {
#include "fz_ca.h"
#include "fz_quic.h"
}
extern "C" void fz_set_fixed_time(int64_t when);

namespace {
enum { GRAB = 0, TAKE = 1, STATE = 2, RELEASE = 3 };
enum { OUT_COMMITTED = 0, OUT_DENIED = 1, OUT_CONFLICT = 2, OUT_ERR = 3 };
const char* OUT_NAME[] = { "committed", "denied", "conflict", "error" };
const uint32_t LOOPBACK_IP = 0x7f000001;
const uint8_t CLASS_PROP = 4; // EntityPacket.lean Class.prop, the cube class

// EntityPacket.lean / net/entity-packet.mjs byte offsets (100-byte, all little-endian).
enum {
	EP_SIZE = 100,
	EP_GID = 0,
	EP_POS = 4,
	EP_VEL = 28,
	EP_ACCEL = 34,
	EP_HLC = 40,
	EP_CLASS_OWNER = 48,
	EP_SUB_INDEX = 52,
	EP_ROT = 56
};
// The transform the STATE push carries, stored on its own authority tag: posUm[3] i64 + vel[3] i16 + rot[3] i16.
enum { TF_TAG = 10, TF_LEN = 36 };

// keys mirror spec/Hidama + netphys_gen.py: tag byte + big-endian zone + big-endian gid (HidamaWt.cpp:44).
Key authKey(uint8_t tag, uint32_t zone, uint32_t gid) {
	std::string s(9, '\0');
	s[0] = (char)tag;
	for (int i = 0; i < 4; i++) {
		s[1 + i] = (char)(zone >> (24 - 8 * i));
	}
	for (int i = 0; i < 4; i++) {
		s[5 + i] = (char)(gid >> (24 - 8 * i));
	}
	return Key(StringRef(s));
}
uint32_t beU32(const Value& v) {
	uint32_t r = 0;
	for (int i = 0; i < 4 && i < (int)v.size(); i++) {
		r = (r << 8) | (uint8_t)v[i];
	}
	return r;
}
uint64_t beU64(const Value& v) {
	uint64_t r = 0;
	for (int i = 0; i < 8 && i < (int)v.size(); i++) {
		r = (r << 8) | (uint8_t)v[i];
	}
	return r;
}

// little-endian scalar writers/readers for the EntityPacket wire.
void putU32LE(uint8_t* p, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		p[i] = (uint8_t)(v >> (8 * i));
	}
}
void putU64LE(uint8_t* p, uint64_t v) {
	for (int i = 0; i < 8; i++) {
		p[i] = (uint8_t)(v >> (8 * i));
	}
}
void putI64LE(uint8_t* p, int64_t v) {
	putU64LE(p, (uint64_t)v);
}
int64_t getI64LE(const uint8_t* p) {
	uint64_t u = 0;
	for (int i = 0; i < 8; i++) {
		u |= ((uint64_t)p[i]) << (8 * i);
	}
	return (int64_t)u;
}
int16_t getI16LE(const uint8_t* p) {
	return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

// ── a compact, dependency-free SHA-256 + base64url, for the serverCertificateHashes pin ──────────────
struct Sha256 {
	uint32_t h[8];
	uint64_t len;
	uint8_t buf[64];
	size_t n;
	Sha256() : len(0), n(0) {
		const uint32_t iv[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
			                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
		for (int i = 0; i < 8; i++) {
			h[i] = iv[i];
		}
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
			size_t j = (size_t)i * 4; // widen the index multiply before it is used as a subscript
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
		while (n != 56) {
			update(&z, 1);
		}
		uint8_t lb[8];
		for (int i = 0; i < 8; i++) {
			lb[i] = (uint8_t)(bits >> (56 - 8 * i));
		}
		update(lb, 8);
		for (int i = 0; i < 8; i++) {
			size_t j = (size_t)i * 4; // widen the index multiply before it is used as a subscript
			out[j] = (uint8_t)(h[i] >> 24);
			out[j + 1] = (uint8_t)(h[i] >> 16);
			out[j + 2] = (uint8_t)(h[i] >> 8);
			out[j + 3] = (uint8_t)h[i];
		}
	}
};
std::string base64url(const uint8_t* p, size_t n) {
	static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	std::string o;
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)p[i] << 16;
		if (i + 1 < n) {
			v |= (uint32_t)p[i + 1] << 8;
		}
		if (i + 2 < n) {
			v |= p[i + 2];
		}
		o += t[(v >> 18) & 63];
		o += t[(v >> 12) & 63];
		if (i + 1 < n) {
			o += t[(v >> 6) & 63];
		}
		if (i + 2 < n) {
			o += t[v & 63];
		}
	}
	return o; // base64url, no padding — the serverCertificateHashes form
}
// A PEM certificate's leaf-DER SHA-256, base64url. Decodes the first base64 body between the markers.
std::string certHashB64Url(const char* pem) {
	int8_t dec[256];
	for (int i = 0; i < 256; i++) {
		dec[i] = -1;
	}
	const char* alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	for (int i = 0; i < 64; i++) {
		dec[(uint8_t)alpha[i]] = (int8_t)i;
	}
	std::string body;
	const char* b = strstr(pem, "-----BEGIN");
	if (b) {
		b = strchr(b, '\n');
	}
	const char* e = pem ? strstr(pem, "-----END") : nullptr;
	for (const char* q = b; q && e && q < e; q++) {
		if (dec[(uint8_t)*q] >= 0) {
			body += *q;
		}
	}
	std::vector<uint8_t> der;
	uint32_t acc = 0;
	int bits = 0;
	for (char ch : body) {
		acc = (acc << 6) | (uint32_t)dec[(uint8_t)ch];
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			der.push_back((uint8_t)(acc >> bits));
		}
	}
	Sha256 s;
	s.update(der.data(), der.size());
	uint8_t h[32];
	s.finish(h);
	return base64url(h, 32);
}

// ── seam A (gate): a Flow `Transaction` wrapped as the NetphysTxn concept ─────────────────────────
// This is the ONE place the gate maps Flow's internal transaction onto the neutral seam the carved
// layer runs behind. It names `Transaction`/`Future`/`Error` -- which is why it STAYS OUT of
// libnetphys (CARVE_MAP: the gate txn adapter is driver glue). `Result<T>` is Flow `Future<T>`, so a
// carved core coroutine instantiated over this adapter is itself a Flow coroutine and legally
// co_awaits these futures; libnetphys.a never sees Flow (the template compiles into this TU).
StringRef toStringRef(netphys::ByteView bytes) {
	return StringRef((const uint8_t*)bytes.data(), bytes.size());
}
netphys::ByteString toByteString(StringRef s) {
	return netphys::ByteString((const char*)s.begin(), s.size());
}

struct FlowTxnAdapter {
	Transaction* transaction = nullptr;

	template <class T>
	using Result = Future<T>;

	// Non-snapshot, conflict-tracked point read (seam A get). A failed read surfaces the raw FDB code
	// as TxnError so the carved guarded commit / rebacApply can branch 1020; cancellation propagates.
	Future<std::optional<netphys::ByteString>> get(netphys::ByteView key) {
		Key copied = Key(toStringRef(key));
		try {
			Optional<Value> value = co_await transaction->get(copied);
			if (value.present()) {
				co_return std::optional<netphys::ByteString>(toByteString(value.get()));
			}
			co_return std::optional<netphys::ByteString>();
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw netphys::TxnError{ error.code() };
		}
	}

	// Forward, key-ordered range [begin, end); `limit` caps rows. Only the carved RelEngine uses it.
	Future<netphys::RangeResult> getRange(netphys::ByteView beginKey, netphys::ByteView endKey, int limit) {
		Key beginCopied = Key(toStringRef(beginKey));
		Key endCopied = Key(toStringRef(endKey));
		try {
			RangeResult rows = co_await transaction->getRange(KeyRangeRef(beginCopied, endCopied), limit);
			netphys::RangeResult out;
			out.reserve(rows.size());
			for (KeyValueRef const& row : rows) {
				out.push_back(netphys::KeyValue{ toByteString(row.key), toByteString(row.value) });
			}
			co_return out;
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw netphys::TxnError{ error.code() };
		}
	}

	void set(netphys::ByteView key, netphys::ByteView value) {
		transaction->set(Key(toStringRef(key)), Value(toStringRef(value)));
	}
	void clear(netphys::ByteView key) { transaction->clear(Key(toStringRef(key))); }

	Future<netphys::Unit> commit() {
		try {
			co_await transaction->commit();
			co_return netphys::Unit{};
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw netphys::TxnError{ error.code() }; // 1020 (not_committed) -> the caller's terminal CONFLICT
		}
	}

	Future<netphys::Unit> onError(int code) {
		try {
			co_await transaction->onError(Error::fromCode(code));
			co_return netphys::Unit{};
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			throw netphys::TxnError{ error.code() };
		}
	}

	void reset() { transaction->reset(); }
};
} // namespace

struct NetphysServerWorkload : TestWorkload {
	static constexpr auto NAME = "NetphysServer";
	uint32_t zone;
	int peerCount;
	std::vector<int> outcomes; // observed authority outcomes, for check() + the double-run compare
	bool feedSeen = false;
	bool verified = false;

	NetphysServerWorkload(WorkloadContext const& wcx) : TestWorkload(wcx) {
		zone = (uint32_t)getOption(options, "zone"_sr, 7777);
		peerCount = (int)getOption(options, "peers"_sr, 2);
	}

	Future<Void> start(Database const& cx) override { return clientId == 0 ? _run(this, cx) : Void(); }
	Future<bool> check(Database const& cx) override { return clientId != 0 || verified; }
	void getMetrics(std::vector<PerfMetric>&) override {}

	static void feedEntropy() {
		while (fz_entropy_pool_left() < 4096) {
			uint32_t v = deterministicRandom()->randomUInt32();
			if (fz_entropy_feed((const unsigned char*)&v, 4) != 0) {
				break;
			}
		}
	}

	// The REBAC authority commit — now CARVED into libnetphys (netphys::rebacApply, NetphysCore.h). The
	// gate drives it on a fresh Flow transaction wrapped as the NetphysTxn concept, so the observed
	// outcomes come from the carved layer, not an inline copy. Behaviour-identical to HidamaWt.cpp:
	// same read/write/commit order, 1020 -> terminal CONFLICT.
	static Future<int> rebacApply(Database cx, uint32_t zone, uint32_t gid, uint32_t player, int action) {
		Transaction tr(cx);
		FlowTxnAdapter adapter{ &tr };
		int outcome = co_await netphys::rebacApply(adapter, zone, gid, player, action);
		co_return outcome;
	}

	// Persist the transform bytes a STATE push carried, so the feed can rebroadcast real positions.
	static Future<Void> storeTransform(Database cx, uint32_t zone, uint32_t gid, const uint8_t* bytes, int len) {
		Standalone<StringRef> tf = makeString(len);
		memcpy(mutateString(tf), bytes, len);
		Transaction tr(cx);
		for (;;) {
			// co_await must not appear in a catch handler ([expr.await]): capture the error, retry after.
			Error err;
			try {
				tr.set(authKey(TF_TAG, zone, gid), tf);
				co_await tr.commit();
				co_return;
			} catch (Error& e) {
				err = e;
			}
			co_await tr.onError(err);
		}
	}

	// Build the 100-byte STATE EntityPacket for a cube from the authority: owner, clock, stored transform.
	static Future<Standalone<StringRef>> snapshotPacket(Database cx, uint32_t zone, uint32_t gid) {
		Transaction tr(cx);
		Optional<Value> owner, clk, tf;
		for (;;) {
			// co_await must not appear in a catch handler ([expr.await]): capture the error, retry after.
			Error err;
			try {
				owner = co_await tr.get(authKey(4, zone, gid));
				clk = co_await tr.get(authKey(5, zone, gid));
				tf = co_await tr.get(authKey(TF_TAG, zone, gid));
				break;
			} catch (Error& e) {
				err = e;
			}
			co_await tr.onError(err);
		}
		// Build the STATE EntityPacket through the carved codec (netphys::encodeEntityPacket zeroes the
		// buffer, so accel/sub_index/payload stay 0 exactly as the inline build left them).
		netphys::EntityPacket packet;
		packet.gid = gid;
		uint32_t own = owner.present() ? beU32(owner.get()) : 0;
		packet.classOwner = ((uint32_t)CLASS_PROP << 24) | (own & 0xffffff);
		packet.hlc = clk.present() ? beU64(clk.get()) : 0;
		if (tf.present() && tf.get().size() >= TF_LEN) {
			const uint8_t* b = tf.get().begin();
			for (int a = 0; a < 3; a++) {
				packet.posUm[a] = getI64LE(b + (size_t)a * 8);
				packet.vel[a] = getI16LE(b + 24 + (size_t)a * 2);
				packet.rot[a] = getI16LE(b + 30 + (size_t)a * 2);
			}
		}
		Standalone<StringRef> pkt = makeString(EP_SIZE);
		netphys::encodeEntityPacket(packet, mutateString(pkt));
		co_return pkt;
	}

	// ── per-peer transport state: one fz_quic engine each side, demultiplexed by the peer's UDP port ──
	struct Peer {
		Reference<IUDPSocket> clientSock; // the sim stand-in for a browser (a Net2 edge has no client side)
		fz_quic* client = nullptr;
		fz_quic* server = nullptr; // the server-side engine for this peer
		uint16_t clientPort = 0;
		NetworkAddress clientAddr;
	};
	struct Rt {
		char root[4096], sCert[4096], sKey[4096], cCert[4096], cKey[4096];
		uint8_t dg[1600], got[1600];
		std::vector<Peer> peers;
		Reference<IUDPSocket> serverSock;
		NetworkAddress serverAddr;
		uint16_t serverPort = 0;
	};

	static Future<Void> drainOutgoing(fz_quic* q, Reference<IUDPSocket> sock, NetworkAddress peer, uint64_t t) {
		uint8_t dg[1600];
		size_t count = 0;
		uint32_t toip;
		uint16_t toport;
		for (int k = 0; k < 32; k++) {
			fz_quic_prepare(q, t, dg, sizeof dg, &count, &toip, &toport);
			if (!count) {
				break;
			}
			co_await sock->sendTo(dg, dg + count, peer);
		}
		co_return;
	}

	// Server socket receive loop: route each datagram to the engine for the peer that sent it.
	static Future<Void> serverReceiveLoop(Rt* rt) {
		std::vector<uint8_t> buf(IUDPSocket::MAX_PACKET_SIZE);
		while (true) {
			NetworkAddress sender;
			int n = co_await rt->serverSock->receiveFrom(&buf[0], &buf[0] + buf.size(), &sender);
			if (n <= 0) {
				continue;
			}
			uint64_t t = (uint64_t)(g_network->now() * 1e6);
			for (Peer& p : rt->peers) {
				if (p.clientPort == sender.port) {
					fz_quic_incoming(
					    p.server, &buf[0], (size_t)n, LOOPBACK_IP, p.clientPort, LOOPBACK_IP, rt->serverPort, t);
				}
			}
		}
	}
	// Each sim client's own socket feeds its own client engine.
	static Future<Void> clientReceiveLoop(Rt* rt, int idx) {
		std::vector<uint8_t> buf(IUDPSocket::MAX_PACKET_SIZE);
		while (true) {
			NetworkAddress sender;
			int n = co_await rt->peers[idx].clientSock->receiveFrom(&buf[0], &buf[0] + buf.size(), &sender);
			if (n <= 0) {
				continue;
			}
			uint64_t t = (uint64_t)(g_network->now() * 1e6);
			fz_quic_incoming(rt->peers[idx].client,
			                 &buf[0],
			                 (size_t)n,
			                 LOOPBACK_IP,
			                 rt->serverPort,
			                 LOOPBACK_IP,
			                 rt->peers[idx].clientPort,
			                 t);
		}
	}

	// Drain every engine's outgoing datagrams to its socket for one pump round.
	static Future<Void> pumpAll(Rt* rt) {
		uint64_t t = (uint64_t)(g_network->now() * 1e6);
		for (Peer& p : rt->peers) {
			co_await drainOutgoing(p.client, p.clientSock, rt->serverAddr, t);
			co_await drainOutgoing(p.server, rt->serverSock, p.clientAddr, t);
		}
		co_return;
	}

	// Broadcast one cube's EntityPacket to every connected session (the STATE feed).
	static Future<Void> broadcast(NetphysServerWorkload* self, Rt* rt, Database cx, uint32_t gid) {
		Standalone<StringRef> pk = co_await snapshotPacket(cx, self->zone, gid);
		for (Peer& p : rt->peers) {
			fz_quic_send_datagram(p.server, pk.begin(), pk.size());
		}
		co_return;
	}

	static Future<Void> _run(NetphysServerWorkload* self, Database cx) {
		const int64_t SIM_TIME = 1700000000;
		fz_set_fixed_time(SIM_TIME);
		fz_entropy_force_host(1);
		feedEntropy();
		ASSERT(fz_crypto_init() == 0);

		std::unique_ptr<Rt> rt = std::make_unique<Rt>();
		fz_ca* ca = fz_ca_new(SIM_TIME - 3600, 86400);
		ASSERT(ca != nullptr);
		ASSERT(fz_ca_root_pem(ca, rt->root, sizeof rt->root) >= 0);
		{
			char csr[4096];
			fz_key* sk = fz_key_new();
			ASSERT(sk);
			ASSERT(fz_key_csr_pem(sk, "server.zone.fabric.internal", csr, sizeof csr) >= 0);
			ASSERT(fz_key_pem(sk, rt->sKey, sizeof rt->sKey) >= 0);
			ASSERT(fz_ca_issue(ca,
			                   csr,
			                   "server.zone.fabric.internal",
			                   SIM_TIME - 60,
			                   FZ_MAX_SECONDS,
			                   rt->sCert,
			                   sizeof rt->sCert) >= 0);
			fz_key_free(sk);
			fz_key* ck = fz_key_new();
			ASSERT(ck);
			ASSERT(fz_key_csr_pem(ck, "client.zone.fabric.internal", csr, sizeof csr) >= 0);
			ASSERT(fz_key_pem(ck, rt->cKey, sizeof rt->cKey) >= 0);
			ASSERT(fz_ca_issue(ca,
			                   csr,
			                   "client.zone.fabric.internal",
			                   SIM_TIME - 60,
			                   FZ_MAX_SECONDS,
			                   rt->cCert,
			                   sizeof rt->cCert) >= 0);
			fz_key_free(ck);
		}
		// Expose the leaf cert hash the browser pins (base64url SHA-256). A Net2 edge serves this on
		// GET /api/v1/shards; in-sim it is a TraceEvent so the gate records it deterministically.
		std::string pin = certHashB64Url(rt->sCert);
		TraceEvent("NetphysCertHash").detail("Sha256Base64Url", pin);

		// One bound server socket; `peers` sim clients each on their own socket (browser stand-ins).
		self->peerCount = self->peerCount < 1 ? 1 : self->peerCount;
		rt->serverPort = (uint16_t)deterministicRandom()->randomInt(5000, 6000);
		rt->serverAddr = NetworkAddress(g_network->getLocalAddress().ip, rt->serverPort, true, false);
		rt->serverSock = co_await INetworkConnections::net()->createUDPSocket(rt->serverAddr.isV6());
		rt->serverSock->bind(rt->serverAddr);

		uint64_t t0 = (uint64_t)(g_network->now() * 1e6);
		rt->peers.resize(self->peerCount);
		for (int i = 0; i < self->peerCount; i++) {
			Peer& p = rt->peers[i];
			p.clientPort = (uint16_t)(rt->serverPort + 1 + i);
			p.clientAddr = NetworkAddress(g_network->getLocalAddress().ip, p.clientPort, true, false);
			p.clientSock = co_await INetworkConnections::net()->createUDPSocket(p.clientAddr.isV6());
			p.clientSock->bind(p.clientAddr);
			p.server = fz_quic_new(1, rt->sCert, rt->sKey, rt->root, t0);
			p.client = fz_quic_new(0, rt->cCert, rt->cKey, rt->root, t0);
			ASSERT(p.server && p.client);
			fz_quic_connect(p.client, LOOPBACK_IP, rt->serverPort, "server.zone.fabric.internal", t0);
		}

		Future<Void> rx = serverReceiveLoop(rt.get());
		for (int i = 0; i < self->peerCount; i++) {
			rx = rx && clientReceiveLoop(rt.get(), i);
		}

		// Pump every engine until all peer WebTransport sessions are up.
		int round = 0;
		for (; round < 4000; round++) {
			feedEntropy();
			uint64_t t = (uint64_t)(g_network->now() * 1e6);
			for (Peer& p : rt->peers) {
				co_await drainOutgoing(p.client, p.clientSock, rt->serverAddr, t);
				co_await drainOutgoing(p.server, rt->serverSock, p.clientAddr, t);
			}
			bool allUp = true;
			for (Peer& p : rt->peers) {
				allUp = allUp && fz_quic_session(p.server) == FZ_WT_UP && fz_quic_session(p.client) == FZ_WT_UP;
			}
			if (allUp) {
				break;
			}
			co_await delay(0.001);
		}
		for (Peer& p : rt->peers) {
			ASSERT(fz_quic_session(p.server) == FZ_WT_UP);
		}
		TraceEvent("NetphysServerUp").detail("Peers", self->peerCount).detail("Rounds", round);

		// Scenario (deterministic stand-in for two browsers): peer 0 grabs cube 1 and pushes its
		// transform; peer 1 contends for cube 1 (denied) then grabs cube 2. Every commit fans out on
		// the STATE feed, and both peers must receive the feed.
		// peer 0 GRAB cube 1
		{
			uint8_t req[13] = { GRAB, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
			req[4] = (uint8_t)self->zone;
			req[1] = (uint8_t)(self->zone >> 24);
			req[2] = (uint8_t)(self->zone >> 16);
			req[3] = (uint8_t)(self->zone >> 8);
			req[8] = 1;
			req[12] = 101;
			fz_quic_send_datagram(rt->peers[0].client, req, sizeof req);
		}
		int served = 0, feedCount = 0;
		std::vector<int> feedAt(self->peerCount, 0);
		for (int r = 0; r < 8000 && served < 3; r++) {
			co_await pumpAll(rt.get());
			// serve any request sitting on a server engine
			for (int i = 0; i < self->peerCount; i++) {
				size_t n = fz_quic_take_datagram(rt->peers[i].server, rt->got, sizeof rt->got);
				if (n >= 13 && n < EP_SIZE) {
					// Decode the authority request through the carved wire codec.
					netphys::WireRequest request;
					netphys::decodeRequest(rt->got, request);
					uint32_t gid = request.gid;
					int o = co_await rebacApply(cx, request.zone, gid, request.player, (int)request.action);
					self->outcomes.push_back(o);
					uint8_t rep[netphys::WIRE_REPLY_BYTES];
					netphys::encodeReply((uint8_t)o, gid, rep);
					fz_quic_send_datagram(rt->peers[i].server, rep, sizeof rep);
					co_await pumpAll(
					    rt.get()); // flush the reply before queuing a STATE packet (one datagram queued each way)
					if (o == OUT_COMMITTED) {
						co_await broadcast(self, rt.get(), cx, gid);
					}
					served++;
					// issue the next scripted request on the first served reply
					if (served == 1) {
						// peer 0 pushes cube 1's transform (held at x=0.30 m, y=0.60 m)
						uint8_t pk[EP_SIZE];
						memset(pk, 0, sizeof pk);
						putU32LE(pk + EP_GID, 1);
						putI64LE(pk + EP_POS, 300000);
						putI64LE(pk + EP_POS + 8, 600000);
						putU32LE(pk + EP_CLASS_OWNER, ((uint32_t)CLASS_PROP << 24) | 101);
						fz_quic_send_datagram(rt->peers[0].client, pk, sizeof pk);
						// peer 1 contends for cube 1, then (scripted below) cube 2
						uint8_t req[13];
						memset(req, 0, sizeof req);
						req[0] = GRAB;
						req[1] = (uint8_t)(self->zone >> 24);
						req[2] = (uint8_t)(self->zone >> 16);
						req[3] = (uint8_t)(self->zone >> 8);
						req[4] = (uint8_t)self->zone;
						req[8] = 1;
						req[12] = 202;
						fz_quic_send_datagram(rt->peers[1].client, req, sizeof req);
					}
					if (served == 2) {
						uint8_t req[13];
						memset(req, 0, sizeof req);
						req[0] = GRAB;
						req[1] = (uint8_t)(self->zone >> 24);
						req[2] = (uint8_t)(self->zone >> 16);
						req[3] = (uint8_t)(self->zone >> 8);
						req[4] = (uint8_t)self->zone;
						req[8] = 2;
						req[12] = 202;
						fz_quic_send_datagram(rt->peers[1].client, req, sizeof req);
					}
				} else if (n >= EP_SIZE) { // a held-transform push upstream: verify owner, store, rebroadcast
					// Decode the pushed EntityPacket through the carved codec.
					netphys::EntityPacket push;
					netphys::decodeEntityPacket(rt->got, push);
					uint32_t gid = push.gid;
					uint32_t player = push.classOwner & 0xffffff;
					int o = co_await rebacApply(cx, self->zone, gid, player, STATE);
					if (o == OUT_COMMITTED) {
						uint8_t tf[TF_LEN];
						memcpy(tf, rt->got + EP_POS, 24);
						memcpy(tf + 24, rt->got + EP_VEL, 6);
						memcpy(tf + 30, rt->got + EP_ROT, 6);
						co_await storeTransform(cx, self->zone, gid, tf, TF_LEN);
						co_await broadcast(self, rt.get(), cx, gid);
					}
				}
			}
			// count the STATE feed each peer's client receives
			for (int i = 0; i < self->peerCount; i++) {
				size_t n = fz_quic_take_datagram(rt->peers[i].client, rt->dg, sizeof rt->dg);
				if (n >= EP_SIZE) {
					feedAt[i]++;
					feedCount++;
				}
			}
			if (r % 4 == 0) {
				co_await delay(0.001);
			}
		}
		// A periodic full snapshot of the cube subspace (a Net2 edge fires this on a timer). fz_quic queues
		// one datagram each way, so each cube is sent, then pumped and taken, before the next — one cube per
		// drain round, round-robin over the GRID^2 cubes, so a late-joining session catches up on all of them.
		const uint32_t CUBE_COUNT = 16; // GRID(4)^2, matching the client layout
		for (int r = 0; r < 800; r++) {
			uint32_t g = (uint32_t)(r % CUBE_COUNT) + 1;
			co_await broadcast(self, rt.get(), cx, g);
			co_await pumpAll(rt.get());
			for (int i = 0; i < self->peerCount; i++) {
				size_t n = fz_quic_take_datagram(rt->peers[i].client, rt->dg, sizeof rt->dg);
				if (n >= EP_SIZE) {
					feedAt[i]++;
					feedCount++;
				}
			}
			bool allCubes = true;
			for (int i = 0; i < self->peerCount; i++) {
				allCubes = allCubes && feedAt[i] >= (int)CUBE_COUNT;
			}
			if (allCubes) {
				break;
			}
			if (r % 4 == 0) {
				co_await delay(0.001);
			}
		}
		TraceEvent("NetphysServerFeed").detail("Served", served).detail("FeedDatagrams", feedCount);

		// The gate: the authority outcomes are grab/denied/committed and the feed reached both peers.
		bool ok = self->outcomes.size() >= 3;
		if (ok) {
			ok = self->outcomes[0] == OUT_COMMITTED && self->outcomes[1] == OUT_DENIED &&
			     self->outcomes[2] == OUT_COMMITTED;
		}
		bool bothFed = true;
		for (int i = 0; i < self->peerCount; i++) {
			bothFed = bothFed && feedAt[i] > 0;
		}
		self->feedSeen = feedCount > 0 && bothFed;
		TraceEvent("NetphysServerResult")
		    .detail("OutcomesOk", ok)
		    .detail("FeedSeen", self->feedSeen)
		    .detail("O0", !self->outcomes.empty() ? OUT_NAME[self->outcomes[0] & 3] : "none");
		ASSERT(ok && self->feedSeen);

		rx.cancel();
		for (Peer& p : rt->peers) {
			fz_quic_free(p.client);
			fz_quic_free(p.server);
			p.clientSock->close();
		}
		rt->serverSock->close();
		fz_ca_free(ca);
		self->verified = true;
		co_return;
	}
};

WorkloadFactory<NetphysServerWorkload> NetphysServerWorkloadFactory(UntrustedMode::False);
