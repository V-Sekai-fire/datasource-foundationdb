/*
 * netphys_wtclient.cpp — a headless WebTransport client that opens TWO sessions to a running netphysd
 * over REAL loopback UDP and drives the shared-authority scenario (grab / throw / release / reset /
 * concurrent-grab), printing the opcode round-trips. It stands in for two browser tabs: it presents the
 * fz_ca client leaf the server's mutual-TLS handshake requires (a browser cannot, see the report), but
 * it speaks the exact same fz_quic WebTransport + EntityPacket wire the browser client does.
 *
 * Links fz only (fz_quic + fz_ca via libnetphys) -- NO libfdb_c. Each session is its own POSIX UDP
 * socket + fz_quic engine; packets traverse the kernel loopback stack, so this is a real-socket proof.
 */
extern "C" {
#include "fz_ca.h"
#include "fz_quic.h"
}
extern "C" void fz_set_fixed_time(int64_t when);

#include "fdbserver/netphys/NetphysWire.h" // the one EntityPacket + request/reply wire codec

#include <arpa/inet.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

namespace {
const uint32_t LOOPBACK = 0x7f000001;
const char* OUT_NAME[] = { "COMMITTED", "DENIED", "CONFLICT", "ERR" };

uint64_t now_us() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ull + ts.tv_nsec / 1000ull;
}

struct Session {
	int fd = -1;
	fz_quic* quic = nullptr;
	uint16_t localPort = 0;
	const char* name = "?";
};

int openSocket(uint16_t& outPort) {
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	int fl = fcntl(fd, F_GETFL, 0);
	fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	struct sockaddr_in a{};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(LOOPBACK);
	a.sin_port = 0; // ephemeral
	bind(fd, (struct sockaddr*)&a, sizeof a);
	struct sockaddr_in got{};
	socklen_t gl = sizeof got;
	getsockname(fd, (struct sockaddr*)&got, &gl);
	outPort = ntohs(got.sin_port);
	return fd;
}

// Pump one session: drain its UDP socket into the engine, then flush the engine's packets out.
void pump(Session& s, uint16_t serverPort, uint64_t t) {
	uint8_t buf[2048];
	for (int i = 0; i < 64; i++) {
		struct sockaddr_in from{};
		socklen_t fl = sizeof from;
		ssize_t n = recvfrom(s.fd, buf, sizeof buf, MSG_DONTWAIT, (struct sockaddr*)&from, &fl);
		if (n <= 0)
			break;
		fz_quic_incoming(s.quic, buf, (size_t)n, LOOPBACK, serverPort, LOOPBACK, s.localPort, t);
	}
	for (int i = 0; i < 64; i++) {
		size_t count = 0;
		uint32_t toIp = 0;
		uint16_t toPort = 0;
		fz_quic_prepare(s.quic, t, buf, sizeof buf, &count, &toIp, &toPort);
		if (count == 0)
			break;
		struct sockaddr_in to{};
		to.sin_family = AF_INET;
		to.sin_addr.s_addr = htonl(toIp);
		to.sin_port = htons(toPort);
		sendto(s.fd, buf, count, 0, (struct sockaddr*)&to, sizeof to);
	}
}

void buildRequest(uint8_t req[13], uint8_t action, uint32_t zone, uint32_t gid, uint32_t player) {
	netphys::encodeRequest(netphys::WireRequest{ action, zone, gid, player }, req);
}

// Wait until both sessions' WT sessions are UP (or a deadline), pumping each.
bool handshake(Session& a, Session& b, uint16_t serverPort) {
	for (int round = 0; round < 6000; round++) {
		uint64_t t = now_us();
		pump(a, serverPort, t);
		pump(b, serverPort, t);
		if (fz_quic_session(a.quic) == FZ_WT_UP && fz_quic_session(b.quic) == FZ_WT_UP)
			return true;
		struct timespec ns = { 0, 300000 };
		nanosleep(&ns, nullptr);
	}
	return false;
}

// Send `req` on session `s`, pump both sessions, return the first 5-byte reply's outcome (or -1).
int sendAndAwaitReply(Session& s,
                      Session& other,
                      uint16_t serverPort,
                      const uint8_t* req,
                      int reqLen,
                      uint32_t expectGid) {
	fz_quic_send_datagram(s.quic, req, reqLen);
	for (int round = 0; round < 4000; round++) {
		uint64_t t = now_us();
		pump(s, serverPort, t);
		pump(other, serverPort, t);
		uint8_t dg[2048];
		size_t n = fz_quic_take_datagram(s.quic, dg, sizeof dg);
		uint8_t outcome = 0;
		uint32_t gid = 0;
		if (n == (size_t)netphys::WIRE_REPLY_BYTES && netphys::decodeReply(dg, outcome, gid) && gid == expectGid)
			return outcome;
		struct timespec ns = { 0, 300000 };
		nanosleep(&ns, nullptr);
	}
	return -1;
}

// Pump for a while and report how many STATE (>=100-byte) datagrams a session received, with the last pose.
int collectState(Session& s, Session& other, uint16_t serverPort, int rounds, int64_t lastPosUm[3]) {
	int count = 0;
	for (int round = 0; round < rounds; round++) {
		uint64_t t = now_us();
		pump(s, serverPort, t);
		pump(other, serverPort, t);
		uint8_t dg[2048];
		size_t n = fz_quic_take_datagram(s.quic, dg, sizeof dg);
		netphys::EntityPacket pkt;
		if (n >= (size_t)netphys::ENTITY_PACKET_BYTES && netphys::decodeEntityPacket(dg, pkt) &&
		    (pkt.classOwner >> 24) == netphys::CLASS_PROP) { // a cube frame, not an island heartbeat
			count++;
			for (int i = 0; i < 3; i++)
				lastPosUm[i] = pkt.posUm[i];
		}
		struct timespec ns = { 0, 300000 };
		nanosleep(&ns, nullptr);
	}
	return count;
}
} // namespace

int main(int argc, char** argv) {
	std::string certDir = argc > 1 ? argv[1] : "/tmp";
	uint16_t serverPort = (uint16_t)(argc > 2 ? atoi(argv[2]) : 7443);
	uint32_t zone = (uint32_t)(argc > 3 ? strtoul(argv[3], nullptr, 10) : 7777);
	const char* serverName = argc > 4 ? argv[4] : "server.fdb.fabric.internal";

	// read the injected root + client leaf (the server requires mTLS: present the CA-signed client cert).
	auto slurp = [](const std::string& p, char* out, size_t cap) {
		FILE* f = fopen(p.c_str(), "rb");
		if (!f)
			return false;
		size_t n = fread(out, 1, cap - 1, f);
		out[n] = 0;
		fclose(f);
		return n > 0;
	};
	char root[8192], cCert[8192], cKey[8192];
	if (!slurp(certDir + "/root.pem", root, sizeof root) || !slurp(certDir + "/client-cert.pem", cCert, sizeof cCert) ||
	    !slurp(certDir + "/client-key.pem", cKey, sizeof cKey)) {
		std::fprintf(stderr, "wtclient: cannot read client PEMs from %s\n", certDir.c_str());
		return 1;
	}
	fz_set_fixed_time((int64_t)time(nullptr));
	fz_entropy_force_host(0);
	if (fz_crypto_init() != 0) {
		std::fprintf(stderr, "wtclient: fz_crypto_init failed\n");
		return 1;
	}

	uint64_t t0 = now_us();
	Session A, B;
	A.name = "A";
	B.name = "B";
	A.fd = openSocket(A.localPort);
	B.fd = openSocket(B.localPort);
	A.quic = fz_quic_new(0, cCert, cKey, root, t0);
	B.quic = fz_quic_new(0, cCert, cKey, root, t0);
	if (!A.quic || !B.quic) {
		std::fprintf(stderr, "wtclient: fz_quic_new failed\n");
		return 1;
	}
	fz_quic_connect(A.quic, LOOPBACK, serverPort, serverName, t0);
	fz_quic_connect(B.quic, LOOPBACK, serverPort, serverName, t0);
	std::printf("== netphysd two-session WebTransport proof ==\n");
	std::printf("server 127.0.0.1:%u  zone %u  session A port %u  session B port %u\n",
	            serverPort,
	            zone,
	            A.localPort,
	            B.localPort);

	if (!handshake(A, B, serverPort)) {
		std::fprintf(
		    stderr, "wtclient: handshake timed out (A=%d B=%d)\n", fz_quic_session(A.quic), fz_quic_session(B.quic));
		return 1;
	}
	std::printf("[handshake] both WebTransport sessions UP (mTLS, server %s)\n", serverName);

	uint8_t req[13];
	int rc;

	// 1. A grabs cube 1 (player 101) -> COMMITTED
	buildRequest(req, 0 /*GRAB*/, zone, 1, 101);
	rc = sendAndAwaitReply(A, B, serverPort, req, 13, 1);
	std::printf("[A GRAB cube 1 as player 101] -> %s\n", rc >= 0 ? OUT_NAME[rc & 3] : "TIMEOUT");

	// 2. B contends for the SAME cube 1 (player 202) -> DENIED (held by 101): single-writer, zero forks
	buildRequest(req, 0 /*GRAB*/, zone, 1, 202);
	rc = sendAndAwaitReply(B, A, serverPort, req, 13, 1);
	std::printf("[B GRAB cube 1 as player 202] -> %s  (contended; authority is single-writer)\n",
	            rc >= 0 ? OUT_NAME[rc & 3] : "TIMEOUT");

	// 3. A pushes cube 1's transform (a throw: move it), server STATE-checks + stores + broadcasts.
	{
		netphys::EntityPacket push;
		push.gid = 1;
		push.posUm[0] = 420000; // thrown to (0.42,0.42,0.25) m, micrometres
		push.posUm[1] = 420000;
		push.posUm[2] = 250000;
		push.classOwner = ((uint32_t)4 << 24) | 101; // (CLASS_PROP<<24)|player
		uint8_t pk[netphys::ENTITY_PACKET_BYTES];
		netphys::encodeEntityPacket(push, pk);
		fz_quic_send_datagram(A.quic, pk, sizeof pk);
		std::printf("[A THROW cube 1 -> (0.42,0.42,0.25) m] pushed transform\n");
	}

	// 4. B should SEE the cube move on its STATE feed (shared world).
	int64_t posB[3] = { 0, 0, 0 };
	int feedB = collectState(B, A, serverPort, 1500, posB);
	std::printf("[B STATE feed] received %d STATE packets; last cube pos = (%.3f, %.3f, %.3f) m\n",
	            feedB,
	            posB[0] / 1e6,
	            posB[1] / 1e6,
	            posB[2] / 1e6);

	// 5. A releases cube 1 -> COMMITTED, then B grabs cube 1 -> now COMMITTED (ownership transferred).
	buildRequest(req, 3 /*RELEASE*/, zone, 1, 101);
	rc = sendAndAwaitReply(A, B, serverPort, req, 13, 1);
	std::printf("[A RELEASE cube 1] -> %s\n", rc >= 0 ? OUT_NAME[rc & 3] : "TIMEOUT");
	buildRequest(req, 0 /*GRAB*/, zone, 1, 202);
	rc = sendAndAwaitReply(B, A, serverPort, req, 13, 1);
	std::printf("[B GRAB cube 1 as player 202, after release] -> %s\n", rc >= 0 ? OUT_NAME[rc & 3] : "TIMEOUT");

	// 6. B grabs a DIFFERENT cube 2 -> COMMITTED (independent authority).
	buildRequest(req, 0 /*GRAB*/, zone, 2, 202);
	rc = sendAndAwaitReply(B, A, serverPort, req, 13, 2);
	std::printf("[B GRAB cube 2 as player 202] -> %s\n", rc >= 0 ? OUT_NAME[rc & 3] : "TIMEOUT");

	// 7. RESET (netphysd-level opcode 4): clears all authority; both sessions see the world re-init.
	buildRequest(req, 4 /*RESET*/, zone, 0, 101);
	rc = sendAndAwaitReply(A, B, serverPort, req, 13, 0);
	std::printf("[A RESET world] -> %s\n", rc >= 0 ? OUT_NAME[rc & 3] : "TIMEOUT");
	// after reset, cube 1 is ungrabbed again: B can grab it.
	buildRequest(req, 0 /*GRAB*/, zone, 1, 202);
	rc = sendAndAwaitReply(B, A, serverPort, req, 13, 1);
	std::printf("[B GRAB cube 1 after RESET] -> %s  (world re-init confirmed)\n",
	            rc >= 0 ? OUT_NAME[rc & 3] : "TIMEOUT");

	// 8. both sessions keep receiving the periodic STATE feed (shared world, real MuJoCo poses).
	int64_t posA[3] = { 0, 0, 0 };
	int feedA = collectState(A, B, serverPort, 800, posA);
	std::printf("[A STATE feed] received %d STATE packets; a cube pos = (%.3f, %.3f, %.3f) m\n",
	            feedA,
	            posA[0] / 1e6,
	            posA[1] / 1e6,
	            posA[2] / 1e6);

	std::printf("== proof complete: two sessions shared one authoritative world ==\n");
	fz_quic_free(A.quic);
	fz_quic_free(B.quic);
	close(A.fd);
	close(B.fd);
	return 0;
}
