/*
 * NetphysFeed.cpp — the session table (NetphysFeed.h). Links fz only.
 */
#include "fdbserver/netphys/NetphysFeed.h"

#include <utility>

namespace netphys {

namespace {

bool issueLeaf(fz_ca* p_ca,
               const char* p_name,
               int64_t p_now,
               int64_t p_seconds,
               char* r_certificate,
               size_t p_certificateCapacity,
               char* r_key,
               size_t p_keyCapacity) {
	char request[8192];
	fz_key* key = fz_key_new();
	if (key == nullptr) {
		return false;
	}
	bool issued = fz_key_csr_pem(key, p_name, request, sizeof request) >= 0 &&
	              fz_key_pem(key, r_key, p_keyCapacity) >= 0 &&
	              fz_ca_issue(p_ca, request, p_name, p_now - 60, p_seconds, r_certificate, p_certificateCapacity) >= 0;
	fz_key_free(key);
	return issued;
}

} // namespace

bool issueSessionLeaves(fz_ca* p_ca, int64_t p_now, int64_t p_seconds, SessionLeaves& r_leaves) {
	return fz_ca_root_pem(p_ca, r_leaves.root, sizeof r_leaves.root) >= 0 &&
	       issueLeaf(p_ca,
	                 SESSION_SERVER_NAME,
	                 p_now,
	                 p_seconds,
	                 r_leaves.serverCertificate,
	                 sizeof r_leaves.serverCertificate,
	                 r_leaves.serverKey,
	                 sizeof r_leaves.serverKey) &&
	       issueLeaf(p_ca,
	                 SESSION_CLIENT_NAME,
	                 p_now,
	                 p_seconds,
	                 r_leaves.clientCertificate,
	                 sizeof r_leaves.clientCertificate,
	                 r_leaves.clientKey,
	                 sizeof r_leaves.clientKey);
}

SpaceFeed::SpaceFeed(uint32_t p_localIp, uint16_t p_localPort, DatagramSender p_send)
  : localIp(p_localIp), localPort(p_localPort), send(std::move(p_send)) {}

SpaceFeed::~SpaceFeed() {
	for (std::pair<const uint64_t, SpaceSession>& entry : sessions) {
		fz_quic_free(entry.second.quic);
	}
}

bool SpaceFeed::receive(const uint8_t* p_bytes,
                        size_t p_count,
                        uint32_t p_fromIp,
                        uint16_t p_fromPort,
                        SessionCredentials const& p_credentials,
                        uint64_t p_nowUs) {
	uint64_t key = ((uint64_t)p_fromIp << 16) | p_fromPort;
	auto found = sessions.find(key);
	bool created = false;
	if (found == sessions.end()) {
		SpaceSession session;
		session.ip = p_fromIp;
		session.port = p_fromPort;
		session.quic =
		    fz_quic_new(1, p_credentials.certificatePem, p_credentials.keyPem, p_credentials.rootPem, p_nowUs);
		if (session.quic == nullptr) {
			return false;
		}
		fz_quic_set_require_client_cert(session.quic, p_credentials.requireClientCertificate ? 1 : 0);
		found = sessions.emplace(key, session).first;
		created = true;
	}
	SpaceSession& session = found->second;
	fz_quic_incoming(session.quic, p_bytes, p_count, p_fromIp, p_fromPort, localIp, localPort, p_nowUs);
	// A server session comes up while it takes the CONNECT, so only here.
	if (session.upSequence == 0 && fz_quic_session(session.quic) == FZ_WT_UP) {
		session.upSequence = ++sessionsCameUp;
	}
	return created;
}

size_t SpaceFeed::reapClosed() {
	size_t freed = 0;
	for (auto entry = sessions.begin(); entry != sessions.end();) {
		if (fz_quic_state(entry->second.quic) == FZ_QUIC_CLOSED) {
			fz_quic_free(entry->second.quic);
			entry = sessions.erase(entry);
			freed++;
		} else {
			++entry;
		}
	}
	return freed;
}

void SpaceFeed::publish(const uint8_t* p_bytes, size_t p_count, uint64_t p_nowUs) {
	for (std::pair<const uint64_t, SpaceSession>& entry : sessions) {
		if (fz_quic_session(entry.second.quic) == FZ_WT_UP) {
			fz_quic_send_datagram(entry.second.quic, p_bytes, p_count);
		}
	}
	flush(p_nowUs);
}

void SpaceFeed::publishPacket(EntityPacket const& p_packet, uint64_t p_nowUs) {
	uint8_t bytes[ENTITY_PACKET_BYTES];
	encodeEntityPacket(p_packet, bytes);
	publish(bytes, ENTITY_PACKET_BYTES, p_nowUs);
}

void SpaceFeed::sendTo(SpaceSession& p_session, const uint8_t* p_bytes, size_t p_count, uint64_t p_nowUs) {
	fz_quic_send_datagram(p_session.quic, p_bytes, p_count);
	flushSession(p_session, p_nowUs);
}

void SpaceFeed::flush(uint64_t p_nowUs) {
	for (std::pair<const uint64_t, SpaceSession>& entry : sessions) {
		flushSession(entry.second, p_nowUs);
	}
}

void SpaceFeed::flushSession(SpaceSession& p_session, uint64_t p_nowUs) {
	uint8_t buffer[2048];
	for (int round = 0; round < 64; round++) {
		size_t count = 0;
		uint32_t toIp = 0;
		uint16_t toPort = 0;
		fz_quic_prepare(p_session.quic, p_nowUs, buffer, sizeof buffer, &count, &toIp, &toPort);
		if (count == 0) {
			break;
		}
		send(toIp, toPort, buffer, count);
	}
}

bool SpaceFeed::fullStateOwed(uint32_t p_zone, uint64_t p_epoch) {
	auto [found, hostedNow] = islandStreams.try_emplace(p_zone);
	IslandStream& stream = found->second;
	if (hostedNow || stream.epoch != p_epoch) {
		stream.epoch = p_epoch;
		stream.everyoneOwed = true;
	}
	return stream.everyoneOwed || sessionsCameUp > stream.fullStateThrough;
}

bool SpaceFeed::owes(IslandStream const& p_stream, SpaceSession const& p_session) const {
	return fz_quic_session(p_session.quic) == FZ_WT_UP &&
	       (p_stream.everyoneOwed || p_session.upSequence > p_stream.fullStateThrough);
}

bool SpaceFeed::anySessionOwed(IslandStream const& p_stream) const {
	for (std::pair<const uint64_t, SpaceSession> const& entry : sessions) {
		if (owes(p_stream, entry.second)) {
			return true;
		}
	}
	return false;
}

void SpaceFeed::sendToOwed(IslandStream const& p_stream, EntityPacket const& p_packet, uint64_t p_nowUs) {
	uint8_t bytes[ENTITY_PACKET_BYTES];
	encodeEntityPacket(p_packet, bytes);
	for (std::pair<const uint64_t, SpaceSession>& entry : sessions) {
		if (owes(p_stream, entry.second)) {
			fz_quic_send_datagram(entry.second.quic, bytes, sizeof bytes);
			flushSession(entry.second, p_nowUs);
		}
	}
}

uint64_t SpaceFeed::untilNextWakeUs(uint64_t p_nowUs, uint64_t p_capUs) {
	uint64_t waitUs = p_capUs;
	for (std::pair<const uint64_t, SpaceSession>& entry : sessions) {
		uint64_t wakeUs = fz_quic_next_wake(entry.second.quic, p_nowUs);
		if (wakeUs > p_nowUs && wakeUs - p_nowUs < waitUs) {
			waitUs = wakeUs - p_nowUs;
		}
	}
	return waitUs;
}

} // namespace netphys
