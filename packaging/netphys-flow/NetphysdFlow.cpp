/*
 * NetphysdFlow.cpp — netphysd_flow: netphysd's server on FoundationDB's own runtime (NativeAPI, Net2, Flow
 * coroutine actors), stage 1a.
 *
 * This first cut links the space's WebTransport edge (fz and libnetphys, compiled from the tree) with
 * fdb::client in one program and serves it on Net2. The UDP edge and the discovery listener are Net2 sockets,
 * and every datagram goes through the space's SpaceFeed. It hosts no island yet. The lease, the islands, the
 * tick commit, the Bao-sourced CA seed, the cert dir and the discovery answers join as the server's logic lands on the
 * netphys code that netphysd shares, never on copies of netphysd_main.cpp.
 *
 * It logs the way FoundationDB's programs do: TraceEvents, with a severity and details, in rolled JSON trace files
 * (trace.*.json in NETPHYSD_TRACE_DIR, default the working directory), not lines on stderr.
 *
 * Environment, with netphysd's names and defaults: NETPHYSD_PORT (UDP, 7443), NETPHYSD_HASH_PORT (TCP
 * discovery, 0 == the UDP port + 1), NETPHYSD_BIND (dotted IPv4, empty == every address), NETPHYSD_MTLS (1),
 * NETPHYSD_CLUSTER_FILE (empty == the default cluster file), NETPHYSD_CERT_SECONDS, NETPHYSD_RUN_SECONDS
 * (0 == until the process is stopped), and NETPHYSD_TRACE_DIR.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fdbclient/NativeAPI.h"
#include "flow/ActorCollection.h"
#include "flow/ApiVersion.h"
#include "flow/IConnection.h"
#include "flow/IUDPSocket.h"
#include "flow/Platform.h"
#include "flow/Trace.h"
#include "flow/genericactors.h"

#include "fdbserver/netphys/NetphysFeed.h"

#include "fz_ca.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <string>
#include <utility>

extern "C" void fz_set_fixed_time(int64_t when);

namespace {

// The address the space's clients dial, as netphysd gives it to its SpaceFeed.
constexpr uint32_t SERVER_IP = 0x7f000001;
constexpr double FEED_WAKE_CAP_SECONDS = 0.05;

std::string environmentOr(const char* p_name, const char* p_fallback) {
	const char* value = std::getenv(p_name);
	return value != nullptr ? std::string(value) : std::string(p_fallback);
}

struct ServerConfig {
	uint16_t port = 7443;
	uint16_t discoveryPort = 0;
	uint32_t bindIp = 0;
	bool requireClientCertificate = true;
	bool bindRejected = false;
	std::string clusterFile;
	int64_t certificateSeconds = 1123200;
	int runSeconds = 0;
};

ServerConfig readConfig() {
	ServerConfig config;
	config.port = (uint16_t)std::atoi(environmentOr("NETPHYSD_PORT", "7443").c_str());
	config.discoveryPort = (uint16_t)std::atoi(environmentOr("NETPHYSD_HASH_PORT", "0").c_str());
	if (config.discoveryPort == 0) {
		config.discoveryPort = (uint16_t)(config.port + 1);
	}
	std::string bind = environmentOr("NETPHYSD_BIND", "");
	if (!bind.empty()) {
		Optional<IPAddress> parsed = IPAddress::parse(bind);
		if (parsed.present() && parsed.get().isV4()) {
			config.bindIp = parsed.get().toV4();
		} else {
			config.bindRejected = true;
		}
	}
	config.requireClientCertificate = std::atoi(environmentOr("NETPHYSD_MTLS", "1").c_str()) != 0;
	config.clusterFile = environmentOr("NETPHYSD_CLUSTER_FILE", "");
	config.certificateSeconds = (int64_t)std::atoll(environmentOr("NETPHYSD_CERT_SECONDS", "1123200").c_str());
	config.runSeconds = std::atoi(environmentOr("NETPHYSD_RUN_SECONDS", "0").c_str());
	return config;
}

uint64_t nowUs() {
	return (uint64_t)(now() * 1e6);
}

// The space's UDP edge. Net2 gives asio the caller's buffer and asio writes or reads it later, so the edge owns
// both kinds: the receive buffer for the socket's life, and each outgoing datagram until its send completes.
// The socket closes before the edge is freed, after which asio touches neither.
struct UdpEdge : ReferenceCounted<UdpEdge> {
	// A full kernel send buffer drops a datagram, and so does a full lane; QUIC sends it again.
	static constexpr size_t SEND_LANE_LIMIT = 256;

	Reference<IUDPSocket> socket;
	std::array<uint8_t, 2048> receiveBuffer{};
	std::deque<std::pair<Standalone<StringRef>, NetworkAddress>> sendLane;
	AsyncTrigger sendQueued;
	uint64_t droppedSends = 0;

	void queue(uint32_t p_toIp, uint16_t p_toPort, const uint8_t* p_bytes, size_t p_count) {
		if (sendLane.size() >= SEND_LANE_LIMIT) {
			droppedSends++;
			return;
		}
		sendLane.emplace_back(Standalone<StringRef>(StringRef(p_bytes, (int)p_count)),
		                      NetworkAddress(p_toIp, p_toPort));
		sendQueued.trigger();
	}
};

Future<Void> sendLoop(Reference<UdpEdge> p_edge) {
	for (;;) {
		while (!p_edge->sendLane.empty()) {
			std::pair<Standalone<StringRef>, NetworkAddress> const& datagram = p_edge->sendLane.front();
			try {
				co_await p_edge->socket->sendTo(datagram.first.begin(), datagram.first.end(), datagram.second);
			} catch (Error& error) {
				if (error.code() == error_code_actor_cancelled) {
					throw;
				}
			}
			p_edge->sendLane.pop_front();
		}
		co_await p_edge->sendQueued.onTrigger();
	}
}

struct EdgeService {
	netphys::SpaceFeed* feed = nullptr;
	netphys::SessionCredentials credentials;
	AsyncTrigger feedChanged;
	uint64_t received = 0;
	uint64_t sessionsUp = 0;
};

// Everything a turn of netphysd's loop does after a datagram, short of serving the session's requests: those
// join with the islands.
void serviceFeed(EdgeService* p_service) {
	p_service->feed->flush(nowUs());
	p_service->feed->reapClosed();
	p_service->sessionsUp += p_service->feed->takeSessionsUp();
	p_service->feed->takeDatagrams();
	p_service->feedChanged.trigger();
}

Future<Void> receiveLoop(Reference<UdpEdge> p_edge, EdgeService* p_service) {
	for (;;) {
		NetworkAddress sender;
		int count = co_await p_edge->socket->receiveFrom(
		    p_edge->receiveBuffer.data(), p_edge->receiveBuffer.data() + p_edge->receiveBuffer.size(), &sender);
		if (count <= 0 || !sender.ip.isV4()) {
			continue;
		}
		p_service->received++;
		p_service->feed->receive(p_edge->receiveBuffer.data(),
		                         (size_t)count,
		                         sender.ip.toV4(),
		                         sender.port,
		                         p_service->credentials,
		                         nowUs());
		serviceFeed(p_service);
	}
}

// The QUIC timers of every session: handshake resends, acknowledgements, idle closes.
Future<Void> feedTimerLoop(EdgeService* p_service) {
	for (;;) {
		double wait = (double)p_service->feed->untilNextWakeUs(nowUs(), (uint64_t)(FEED_WAKE_CAP_SECONDS * 1e6)) / 1e6;
		co_await Choose()
		    .When(delay(wait), [](Void const&) {})
		    .When(p_service->feedChanged.onTrigger(), [](Void const&) {})
		    .run();
		p_service->feed->flush(nowUs());
		p_service->feed->reapClosed();
	}
}

// The discovery listener is bound so the port is held; its answers (/cert-hash, /owner) join with the shared
// discovery code, so a connection is closed for now.
Future<Void> discoveryLoop(Reference<IListener> p_listener) {
	for (;;) {
		Reference<IConnection> connection = co_await p_listener->accept();
		connection->close();
	}
}

// Runs the edge until NETPHYSD_RUN_SECONDS pass (or for good), then closes it.
Future<Void> runEdge(ServerConfig p_config, netphys::SessionLeaves const* p_leaves, int* r_exitCode) {
	Reference<UdpEdge> edge = makeReference<UdpEdge>();
	NetworkAddress edgeAddress(p_config.bindIp, p_config.port);
	edge->socket = co_await INetworkConnections::net()->createUDPSocket(false);
	edge->socket->bind(edgeAddress);
	Reference<IListener> listener =
	    INetworkConnections::net()->listen(NetworkAddress(p_config.bindIp, p_config.discoveryPort));

	netphys::SpaceFeed feed(
	    SERVER_IP, p_config.port, [edge](uint32_t p_toIp, uint16_t p_toPort, const uint8_t* p_bytes, size_t p_count) {
		    edge->queue(p_toIp, p_toPort, p_bytes, p_count);
	    });
	EdgeService service;
	service.feed = &feed;
	service.credentials = netphys::SessionCredentials{
		p_leaves->serverCertificate, p_leaves->serverKey, p_leaves->root, p_config.requireClientCertificate
	};

	TraceEvent("NetphysdFlowServing")
	    .detail("Transport", "WebTransport")
	    .detail("Address", edgeAddress.toString())
	    .detail("DiscoveryPort", p_config.discoveryPort)
	    .detail("Islands", 0);
	{
		ActorCollection edgeActors(false);
		edgeActors.add(sendLoop(edge));
		edgeActors.add(receiveLoop(edge, &service));
		edgeActors.add(feedTimerLoop(&service));
		edgeActors.add(discoveryLoop(listener));
		try {
			if (p_config.runSeconds > 0) {
				co_await Choose()
				    .When(edgeActors.getResult(), [](Void const&) {})
				    .When(delay(p_config.runSeconds), [](Void const&) {})
				    .run();
			} else {
				co_await edgeActors.getResult();
			}
		} catch (Error& error) {
			if (error.code() == error_code_actor_cancelled) {
				throw;
			}
			TraceEvent(SevError, "NetphysdFlowEdgeStopped").error(error);
			*r_exitCode = 1;
		}
		// asio touches the edge's buffers until its socket closes, so close it before the loops and the edge go.
		edge->socket->close();
	}
	TraceEvent("NetphysdFlowStopping")
	    .detail("DatagramsReceived", service.received)
	    .detail("SessionsUp", service.sessionsUp)
	    .detail("SendsDropped", edge->droppedSends);
}

Future<Void> serve(int* r_exitCode) {
	// Tracing and createDatabase run on the network thread, which is only Net2's once runNetwork() turns.
	co_await delay(0.0);
	selectTraceFormatter("json");
	openTraceFile({},
	              TRACE_DEFAULT_ROLL_SIZE,
	              TRACE_DEFAULT_MAX_LOGS_SIZE,
	              environmentOr("NETPHYSD_TRACE_DIR", "."),
	              "trace",
	              "netphysd-flow");
	ServerConfig config = readConfig();
	TraceEvent("NetphysdFlowStart")
	    .detail("Port", config.port)
	    .detail("DiscoveryPort", config.discoveryPort)
	    .detail("ClusterFile", config.clusterFile)
	    .detail("RunSeconds", config.runSeconds);
	if (config.bindRejected) {
		TraceEvent(SevWarnAlways, "NetphysdFlowBindRejected")
		    .detail("Bind", environmentOr("NETPHYSD_BIND", ""))
		    .detail("Using", "every address");
	}
	int64_t wallNow = (int64_t)std::time(nullptr);
	fz_set_fixed_time(wallNow);
	fz_entropy_force_host(0); // TLS entropy from the OS getrandom source, as netphysd draws it
	// The session leaves are .fdb.fabric.internal names, which only a seeded CA issues. This cut seeds it from the
	// OS for the process's life; the Bao-sourced seed file joins with the shared cert code.
	unsigned char seed[FZ_SEED_BYTES];
	fz_ca* certificateAuthority = nullptr;
	if (fz_crypto_init() == 0 && fz_entropy_probe(seed) == FZ_ENTROPY_OS) {
		certificateAuthority = fz_ca_new_seeded(seed, sizeof seed, wallNow - 60, config.certificateSeconds);
	}
	std::memset(seed, 0, sizeof seed);
	netphys::SessionLeaves leaves;
	if (certificateAuthority == nullptr ||
	    !netphys::issueSessionLeaves(certificateAuthority, wallNow, config.certificateSeconds, leaves)) {
		TraceEvent(SevError, "NetphysdFlowCertificateInitFailed");
		*r_exitCode = 1;
	} else {
		TraceEvent(SevWarnAlways, "NetphysdFlowEphemeralCertificateAuthority")
		    .detail("Seed", "the OS, for the process's life")
		    .detail("Pending", "the Bao-sourced seed file");
		Optional<Database> database;
		try {
			database = Database::createDatabase(config.clusterFile, ApiVersion::LATEST_VERSION);
		} catch (Error& error) {
			TraceEvent(SevWarnAlways, "NetphysdFlowNoDatabase").error(error).detail("ClusterFile", config.clusterFile);
		}
		try {
			co_await runEdge(config, &leaves, r_exitCode);
		} catch (Error& error) {
			TraceEvent(SevError, "NetphysdFlowCouldNotServe").error(error);
			*r_exitCode = 1;
		}
	}
	if (certificateAuthority != nullptr) {
		fz_ca_free(certificateAuthority);
	}
	g_network->stop();
}

} // namespace

int main() {
	platformInit();
	setupNetwork();
	int exitCode = 0;
	Future<Void> server = serve(&exitCode);
	runNetwork();
	flushAndExit(exitCode);
}
