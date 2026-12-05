/*
 * netphys_loadclient.cpp -- a load generator for netphysd's WebTransport edge, and the self-test that gates it.
 *
 *   netphys_loadclient run --cert-dir DIR [--port 7443] [--zone 7777] [--sessions 1] [--entities 20]
 *       [--hertz 15] [--seconds 20] [--warmup 5] [--first-gid 1] [--player-base 1000] [--reset]
 *       [--server-name server.fdb.fabric.internal]
 *   netphys_loadclient self-test
 *   netphys_loadclient stub-server --cert-dir DIR [--zone 7777] [--seconds 60]
 *
 * Each session is one bot with its own UDP socket, so netphysd sees it as its own peer. A bot GRABs `entities`
 * cubes, streams a STATE pose for each of them at `hertz`, staggered over the period, and counts the feed. The
 * feed tells what the server did: each awake cube is broadcast once per tick, and its hlc counts the authority
 * commits on it. fz_quic holds one datagram each way, so a send is flushed before the next one and a received
 * packet's datagram is taken before the next packet is read. `run` prints one JSON line.
 */
extern "C" {
#include "fz_ca.h"
#include "fz_quic.h"
}
extern "C" void fz_set_fixed_time(int64_t when);

#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/NetphysLeaves.h"
#include "fdbserver/netphys/NetphysWire.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cmath>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr uint32_t LOOPBACK_ADDRESS = 0x7f000001;
constexpr uint8_t ACTION_RESET = 4; // netphysd's RESET, an opcode above the carved wire
constexpr uint8_t CLASS_PROP = 4; // the EntityPacket class byte of a cube
constexpr long FIRST_FLIGHT_PAUSE_NANOSECONDS = 20000000;

volatile sig_atomic_t g_stopRequested = 0;

void onStopSignal(int) {
	g_stopRequested = 1;
}

uint64_t monotonicMicroseconds() {
	struct timespec now{};
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000000ull + (uint64_t)now.tv_nsec / 1000ull;
}

// A non-blocking UDP socket on 127.0.0.1 and an ephemeral port (0) or a fixed one.
int openLoopbackSocket(uint16_t p_port, uint16_t& r_boundPort) {
	int descriptor = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	if (descriptor < 0) {
		return -1;
	}
	int bufferBytes = 4 << 20;
	setsockopt(descriptor, SOL_SOCKET, SO_RCVBUF, &bufferBytes, sizeof bufferBytes);
	struct sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(LOOPBACK_ADDRESS);
	address.sin_port = htons(p_port);
	if (bind(descriptor, (struct sockaddr*)&address, sizeof address) != 0) {
		close(descriptor);
		return -1;
	}
	struct sockaddr_in bound{};
	socklen_t boundLength = sizeof bound;
	getsockname(descriptor, (struct sockaddr*)&bound, &boundLength);
	r_boundPort = ntohs(bound.sin_port);
	return descriptor;
}

// What one engine sent and received, and where its last packet went: the evidence when a session stalls.
struct LinkCounters {
	uint64_t packetsIn = 0;
	uint64_t packetsOut = 0;
	uint64_t sendFailures = 0;
	int lastSendError = 0;
	uint16_t lastDestinationPort = 0;
};

// Send everything the engine has ready; returns the engine's next wake time.
uint64_t flushEngine(fz_quic* p_quic, int p_socket, uint64_t p_now, LinkCounters& r_link) {
	uint8_t packet[2048];
	for (int round = 0; round < 64; round++) {
		size_t count = 0;
		uint32_t toAddress = 0;
		uint16_t toPort = 0;
		fz_quic_prepare(p_quic, p_now, packet, sizeof packet, &count, &toAddress, &toPort);
		if (count == 0) {
			break;
		}
		struct sockaddr_in destination{};
		destination.sin_family = AF_INET;
		destination.sin_addr.s_addr = htonl(toAddress);
		destination.sin_port = htons(toPort);
		r_link.lastDestinationPort = toPort;
		if (sendto(p_socket, packet, count, 0, (struct sockaddr*)&destination, sizeof destination) < 0) {
			r_link.sendFailures++;
			r_link.lastSendError = errno;
		} else {
			r_link.packetsOut++;
		}
	}
	return fz_quic_next_wake(p_quic, p_now);
}

bool startCrypto() {
	fz_set_fixed_time((int64_t)time(nullptr));
	fz_entropy_force_host(0);
	return fz_crypto_init() == 0;
}

// ---- the options and the summary of a load run ---------------------------------------------------------

struct LoadOptions {
	std::string certificateDirectory;
	std::string serverName = netphys::SERVER_LEAF_NAME;
	uint16_t serverPort = 7443;
	uint32_t zone = 7777;
	int sessions = 1;
	int entitiesPerSession = 20;
	double hertz = 15.0;
	double measureSeconds = 20.0;
	double warmupSeconds = 5.0;
	uint32_t firstGid = 1;
	uint32_t playerBase = 1000;
	bool resetWorld = false;
};

struct LoadSummary {
	int sessions = 0;
	int sessionsUp = 0;
	int entitiesPerSession = 0;
	double hertz = 0.0;
	double measureSeconds = 0.0;
	double handshakeMillisecondsMaximum = 0.0;
	int resetOutcome = -1;
	uint64_t grabsCommitted = 0;
	uint64_t grabsRefused = 0;
	uint64_t requestTimeouts = 0;
	uint64_t reconnects = 0;
	uint64_t statesSent = 0;
	uint64_t slotsMissed = 0;
	double statesPerSecond = 0.0;
	double latenessMicrosecondsMedian = 0.0;
	double latenessMicrosecondsP99 = 0.0;
	double latenessMicrosecondsMaximum = 0.0;
	uint64_t feedDatagrams = 0;
	double feedDatagramsPerSessionPerSecond = 0.0;
	uint64_t heldEntities = 0;
	double heldFeedHertzMean = 0.0;
	double heldFeedHertzMinimum = 0.0;
	double heldCommittedPerSecondTotal = 0.0;
	double heldCommittedPerEntityMean = 0.0;
};

std::string summaryJson(LoadSummary const& p_summary, LoadOptions const& p_options) {
	char line[2048];
	std::snprintf(line,
	              sizeof line,
	              "{\"tool\":\"netphys_loadclient\",\"zone\":%u,\"port\":%u,\"sessions\":%d,\"sessions_up\":%d,"
	              "\"entities\":%d,\"hertz\":%.3f,\"seconds\":%.3f,\"handshake_ms_max\":%.1f,\"reset_outcome\":%d,"
	              "\"grabs_committed\":%llu,\"grabs_refused\":%llu,\"request_timeouts\":%llu,\"reconnects\":%llu,"
	              "\"states_sent\":%llu,"
	              "\"states_per_second\":%.1f,\"slots_missed\":%llu,\"lateness_us_p50\":%.0f,"
	              "\"lateness_us_p99\":%.0f,\"lateness_us_max\":%.0f,\"feed_datagrams\":%llu,"
	              "\"feed_per_session_per_second\":%.1f,\"held_entities\":%llu,\"held_feed_hz_mean\":%.2f,"
	              "\"held_feed_hz_min\":%.2f,\"held_committed_per_second\":%.1f,"
	              "\"held_committed_per_entity_hz\":%.2f}",
	              p_options.zone,
	              (unsigned)p_options.serverPort,
	              p_summary.sessions,
	              p_summary.sessionsUp,
	              p_summary.entitiesPerSession,
	              p_summary.hertz,
	              p_summary.measureSeconds,
	              p_summary.handshakeMillisecondsMaximum,
	              p_summary.resetOutcome,
	              (unsigned long long)p_summary.grabsCommitted,
	              (unsigned long long)p_summary.grabsRefused,
	              (unsigned long long)p_summary.requestTimeouts,
	              (unsigned long long)p_summary.reconnects,
	              (unsigned long long)p_summary.statesSent,
	              p_summary.statesPerSecond,
	              (unsigned long long)p_summary.slotsMissed,
	              p_summary.latenessMicrosecondsMedian,
	              p_summary.latenessMicrosecondsP99,
	              p_summary.latenessMicrosecondsMaximum,
	              (unsigned long long)p_summary.feedDatagrams,
	              p_summary.feedDatagramsPerSessionPerSecond,
	              (unsigned long long)p_summary.heldEntities,
	              p_summary.heldFeedHertzMean,
	              p_summary.heldFeedHertzMinimum,
	              p_summary.heldCommittedPerSecondTotal,
	              p_summary.heldCommittedPerEntityMean);
	return line;
}

enum class Flag {
	CertificateDirectory,
	Port,
	Zone,
	Sessions,
	Entities,
	Hertz,
	Seconds,
	Warmup,
	FirstGid,
	PlayerBase,
	Reset,
	ServerName
};

struct FlagName {
	const char* name;
	Flag flag;
	bool takesValue;
};

const FlagName FLAG_NAMES[] = {
	{ "--cert-dir", Flag::CertificateDirectory, true },
	{ "--port", Flag::Port, true },
	{ "--zone", Flag::Zone, true },
	{ "--sessions", Flag::Sessions, true },
	{ "--entities", Flag::Entities, true },
	{ "--hertz", Flag::Hertz, true },
	{ "--seconds", Flag::Seconds, true },
	{ "--warmup", Flag::Warmup, true },
	{ "--first-gid", Flag::FirstGid, true },
	{ "--player-base", Flag::PlayerBase, true },
	{ "--reset", Flag::Reset, false },
	{ "--server-name", Flag::ServerName, true },
};

bool parseOptions(int p_count, char** p_arguments, int p_first, LoadOptions& r_options) {
	for (int index = p_first; index < p_count; index++) {
		const FlagName* match = nullptr;
		for (FlagName const& candidate : FLAG_NAMES) {
			if (std::strcmp(candidate.name, p_arguments[index]) == 0) {
				match = &candidate;
			}
		}
		if (match == nullptr || (match->takesValue && index + 1 >= p_count)) {
			std::fprintf(stderr, "netphys_loadclient: bad option %s\n", p_arguments[index]);
			return false;
		}
		const char* value = match->takesValue ? p_arguments[++index] : "";
		switch (match->flag) {
		case Flag::CertificateDirectory:
			r_options.certificateDirectory = value;
			break;
		case Flag::Port:
			r_options.serverPort = (uint16_t)std::strtoul(value, nullptr, 10);
			break;
		case Flag::Zone:
			r_options.zone = (uint32_t)std::strtoul(value, nullptr, 10);
			break;
		case Flag::Sessions:
			r_options.sessions = std::atoi(value);
			break;
		case Flag::Entities:
			r_options.entitiesPerSession = std::atoi(value);
			break;
		case Flag::Hertz:
			r_options.hertz = std::strtod(value, nullptr);
			break;
		case Flag::Seconds:
			r_options.measureSeconds = std::strtod(value, nullptr);
			break;
		case Flag::Warmup:
			r_options.warmupSeconds = std::strtod(value, nullptr);
			break;
		case Flag::FirstGid:
			r_options.firstGid = (uint32_t)std::strtoul(value, nullptr, 10);
			break;
		case Flag::PlayerBase:
			r_options.playerBase = (uint32_t)std::strtoul(value, nullptr, 10);
			break;
		case Flag::Reset:
			r_options.resetWorld = true;
			break;
		case Flag::ServerName:
			r_options.serverName = value;
			break;
		}
	}
	return !r_options.certificateDirectory.empty() && r_options.sessions > 0 && r_options.entitiesPerSession > 0 &&
	       r_options.hertz > 0.0 && r_options.measureSeconds > 0.0 && r_options.firstGid > 0;
}

// ---- the bots -------------------------------------------------------------------------------------------

constexpr uint64_t REQUEST_TIMEOUT_MICROSECONDS = 400000;
constexpr int REQUEST_ATTEMPTS = 8;
constexpr uint64_t CONNECT_TIMEOUT_MICROSECONDS = 12000000;
constexpr uint64_t CONNECT_RETRY_MICROSECONDS = 2000000;
constexpr int CONNECT_ATTEMPTS = 4;
constexpr uint64_t GRAB_TIMEOUT_MICROSECONDS = 20000000;
constexpr double HOLD_HEIGHT_METRES = 0.55;
constexpr double HOLD_CIRCLE_METRES = 0.05;
constexpr double HOLD_CIRCLE_HERTZ = 0.5;
constexpr double PI = 3.141592653589793;

double percentile(std::vector<uint32_t>& r_values, double p_fraction) {
	if (r_values.empty()) {
		return 0.0;
	}
	size_t index = (size_t)std::floor(p_fraction * (double)(r_values.size() - 1));
	std::nth_element(r_values.begin(), r_values.begin() + (std::ptrdiff_t)index, r_values.end());
	return (double)r_values[index];
}

struct HeldEntity {
	uint32_t gid = 0;
	bool held = false;
	uint64_t nextSendMicroseconds = 0;
	uint64_t feedPackets = 0;
	uint64_t firstHlc = 0;
	uint64_t lastHlc = 0;
	uint64_t firstSeenMicroseconds = 0;
	uint64_t lastSeenMicroseconds = 0;
};

struct BotSession {
	int socketDescriptor = -1;
	fz_quic* quic = nullptr;
	uint16_t localPort = 0;
	uint32_t player = 0;
	bool up = false;
	uint64_t upAtMicroseconds = 0;
	uint64_t connectStartedMicroseconds = 0;
	int connectAttempts = 0;
	LinkCounters link;
	uint64_t nextWakeMicroseconds = 0;
	std::vector<HeldEntity> entities;
	bool requestPending = false;
	uint8_t requestAction = 0;
	uint32_t requestGid = 0;
	uint64_t requestSentMicroseconds = 0;
	int requestAttempts = 0;
	size_t nextGrabIndex = 0;
	uint64_t statesSent = 0;
	uint64_t slotsMissed = 0;
	uint64_t feedDatagrams = 0;
	uint64_t replies = 0;
	uint64_t requestTimeouts = 0;
	std::array<uint64_t, 256> grabOutcomes{};
};

enum class Phase { Connect, Reset, Grab, Stream, Done };

struct LoadRun {
	LoadOptions options;
	netphys::LeafSet const* leaves = nullptr;
	std::vector<BotSession> bots;
	Phase phase = Phase::Connect;
	uint64_t startMicroseconds = 0;
	uint64_t phaseDeadlineMicroseconds = 0;
	uint64_t streamStartMicroseconds = 0;
	uint64_t measureStartMicroseconds = 0;
	uint64_t measureEndMicroseconds = 0;
	uint64_t periodMicroseconds = 0;
	int resetOutcome = -1;
	std::vector<uint32_t> latenessMicroseconds;
};

bool insideMeasureWindow(LoadRun const& p_run, uint64_t p_now) {
	return p_run.measureStartMicroseconds != 0 && p_now >= p_run.measureStartMicroseconds &&
	       p_now < p_run.measureEndMicroseconds;
}

// Each held cube circles a few centimetres in the air above its seed slot in netphysd's 4-wide layout, so
// held cubes never touch. Godot frame (Y up): the slot is MuJoCo (x, y) -> Godot (x, -y).
void holdTarget(uint32_t p_gid, double p_seconds, double r_target[3]) {
	uint32_t index = p_gid - 1;
	uint32_t columnIndex = index % 4;
	uint32_t rowIndex = index / 4;
	double column = (double)columnIndex;
	double row = (double)rowIndex;
	double slotX = (column - 2.0) * 0.35 + 0.175;
	double slotY = (row - 2.0) * 0.35 + 0.175;
	double phase = 2.0 * PI * HOLD_CIRCLE_HERTZ * p_seconds + 0.7 * (double)index;
	r_target[0] = slotX + HOLD_CIRCLE_METRES * std::cos(phase);
	r_target[1] = HOLD_HEIGHT_METRES;
	r_target[2] = -slotY + HOLD_CIRCLE_METRES * std::sin(phase);
}

void flushBot(BotSession& r_bot, uint64_t p_now) {
	r_bot.nextWakeMicroseconds = flushEngine(r_bot.quic, r_bot.socketDescriptor, p_now, r_bot.link);
}

void sendRequest(BotSession& r_bot, uint8_t p_action, uint32_t p_zone, uint32_t p_gid, uint64_t p_now) {
	uint8_t request[netphys::WIRE_REQUEST_BYTES];
	netphys::encodeRequest(netphys::WireRequest{ p_action, p_zone, p_gid, r_bot.player }, request);
	fz_quic_send_datagram(r_bot.quic, request, sizeof request);
	flushBot(r_bot, p_now);
	r_bot.requestPending = true;
	r_bot.requestAction = p_action;
	r_bot.requestGid = p_gid;
	r_bot.requestSentMicroseconds = p_now;
	r_bot.requestAttempts++;
}

// p_outcome is the reply's outcome byte, or -1 when every attempt timed out.
void finishRequest(LoadRun& r_run, BotSession& r_bot, int p_outcome) {
	r_bot.requestPending = false;
	r_bot.requestAttempts = 0;
	if (p_outcome < 0) {
		r_bot.requestTimeouts++;
	}
	switch (r_bot.requestAction) {
	case ACTION_RESET:
		r_run.resetOutcome = p_outcome;
		break;
	case netphys::OP_GRAB:
		if (p_outcome >= 0) {
			r_bot.grabOutcomes[(size_t)p_outcome]++;
			r_bot.entities[r_bot.nextGrabIndex].held = p_outcome == netphys::OUT_COMMITTED;
		}
		r_bot.nextGrabIndex++;
		break;
	default:
		break;
	}
}

void sendState(LoadRun const& p_run, BotSession& r_bot, HeldEntity const& p_entity, uint64_t p_now) {
	netphys::EntityPacket packet;
	packet.gid = p_entity.gid;
	double target[3];
	holdTarget(p_entity.gid, (double)(p_now - p_run.streamStartMicroseconds) / 1e6, target);
	for (int axis = 0; axis < 3; axis++) {
		packet.posUm[axis] = (int64_t)std::llround(target[axis] * 1e6);
	}
	packet.hlc = r_bot.statesSent;
	packet.classOwner = ((uint32_t)CLASS_PROP << 24) | (r_bot.player & 0xffffffu);
	packet.subIndex = p_run.options.zone;
	uint8_t bytes[netphys::ENTITY_PACKET_BYTES];
	netphys::encodeEntityPacket(packet, bytes);
	fz_quic_send_datagram(r_bot.quic, bytes, sizeof bytes);
	flushBot(r_bot, p_now);
}

void handleBotDatagram(LoadRun& r_run, BotSession& r_bot, const uint8_t* p_bytes, size_t p_length, uint64_t p_now) {
	switch (p_length) {
	case netphys::WIRE_REPLY_BYTES: {
		uint8_t outcome = 0;
		uint32_t gid = 0;
		netphys::decodeReply(p_bytes, outcome, gid);
		r_bot.replies++;
		if (r_bot.requestPending && gid == r_bot.requestGid) {
			finishRequest(r_run, r_bot, outcome);
		}
		break;
	}
	case netphys::ENTITY_PACKET_BYTES: {
		netphys::EntityPacket packet;
		// A cube frame. An island heartbeat is 100 bytes too, and is not one.
		if (!netphys::decodeEntityPacket(p_bytes, packet) || (packet.classOwner >> 24) != CLASS_PROP ||
		    !insideMeasureWindow(r_run, p_now)) {
			break;
		}
		r_bot.feedDatagrams++;
		uint32_t firstOwnGid = r_bot.entities.front().gid;
		if (packet.subIndex != r_run.options.zone || packet.gid < firstOwnGid ||
		    packet.gid - firstOwnGid >= (uint32_t)r_bot.entities.size()) {
			break;
		}
		HeldEntity& entity = r_bot.entities[packet.gid - firstOwnGid];
		if (entity.feedPackets == 0) {
			entity.firstHlc = packet.hlc;
			entity.firstSeenMicroseconds = p_now;
		}
		entity.feedPackets++;
		entity.lastHlc = packet.hlc;
		entity.lastSeenMicroseconds = p_now;
		break;
	}
	default:
		break;
	}
}

// Read every queued packet. The engine keeps one datagram, so it is taken before the next packet is read.
void drainBot(LoadRun& r_run, BotSession& r_bot, uint64_t p_now) {
	uint8_t packet[2048];
	uint8_t datagram[FZ_WT_DATAGRAM_MAX];
	for (int round = 0; round < 1024; round++) {
		struct sockaddr_in source{};
		socklen_t sourceLength = sizeof source;
		ssize_t received =
		    recvfrom(r_bot.socketDescriptor, packet, sizeof packet, 0, (struct sockaddr*)&source, &sourceLength);
		if (received <= 0) {
			break;
		}
		r_bot.link.packetsIn++;
		fz_quic_incoming(r_bot.quic,
		                 packet,
		                 (size_t)received,
		                 ntohl(source.sin_addr.s_addr),
		                 ntohs(source.sin_port),
		                 LOOPBACK_ADDRESS,
		                 r_bot.localPort,
		                 p_now);
		size_t length = fz_quic_take_datagram(r_bot.quic, datagram, sizeof datagram);
		if (length > 0) {
			handleBotDatagram(r_run, r_bot, datagram, length, p_now);
		}
	}
	flushBot(r_bot, p_now);
}

// A fresh socket and client engine, connected to the server.
bool connectBot(LoadRun const& p_run, BotSession& r_bot, uint64_t p_now) {
	netphys::LeafSet const& leaves = *p_run.leaves;
	r_bot.socketDescriptor = openLoopbackSocket(0, r_bot.localPort);
	if (r_bot.socketDescriptor < 0) {
		return false;
	}
	r_bot.quic = fz_quic_new(0, leaves.clientCertificate.c_str(), leaves.clientKey.c_str(), leaves.root.c_str(), p_now);
	if (r_bot.quic == nullptr ||
	    fz_quic_connect(
	        r_bot.quic, LOOPBACK_ADDRESS, p_run.options.serverPort, p_run.options.serverName.c_str(), p_now) != 0) {
		return false;
	}
	r_bot.connectStartedMicroseconds = p_now;
	r_bot.connectAttempts++;
	flushBot(r_bot, p_now);
	return true;
}

// A session that is not up after CONNECT_RETRY_MICROSECONDS starts again on a new socket, and says why.
void reconnectStalledBots(LoadRun& r_run, uint64_t p_now) {
	for (size_t index = 0; index < r_run.bots.size(); index++) {
		BotSession& bot = r_run.bots[index];
		if (bot.up || bot.connectAttempts >= CONNECT_ATTEMPTS ||
		    p_now - bot.connectStartedMicroseconds < CONNECT_RETRY_MICROSECONDS) {
			continue;
		}
		std::fprintf(stderr,
		             "netphys_loadclient: session %zu (port %u) is not up after %.1f s: state %d, %llu packets in, "
		             "%llu out, %llu sends failed (last errno %d); connecting again\n",
		             index,
		             (unsigned)bot.localPort,
		             (double)(p_now - bot.connectStartedMicroseconds) / 1e6,
		             fz_quic_session(bot.quic),
		             (unsigned long long)bot.link.packetsIn,
		             (unsigned long long)bot.link.packetsOut,
		             (unsigned long long)bot.link.sendFailures,
		             bot.link.lastSendError);
		fz_quic_free(bot.quic);
		close(bot.socketDescriptor);
		bot.link = LinkCounters{};
		if (!connectBot(r_run, bot, p_now)) {
			bot.connectAttempts = CONNECT_ATTEMPTS;
		}
	}
}

bool openBots(LoadRun& r_run, uint64_t p_now) {
	LoadOptions const& options = r_run.options;
	r_run.bots.resize((size_t)options.sessions);
	for (int index = 0; index < options.sessions; index++) {
		BotSession& bot = r_run.bots[(size_t)index];
		if (!connectBot(r_run, bot, p_now)) {
			return false;
		}
		bot.player = options.playerBase + (uint32_t)index;
		bot.entities.resize((size_t)options.entitiesPerSession);
		for (int entityIndex = 0; entityIndex < options.entitiesPerSession; entityIndex++) {
			bot.entities[(size_t)entityIndex].gid =
			    options.firstGid + (uint32_t)(index * options.entitiesPerSession + entityIndex);
		}
	}
	return true;
}

// Stagger every bot's cubes evenly over one period, so the offered load is smooth.
void scheduleStream(LoadRun& r_run, uint64_t p_now) {
	size_t botCount = r_run.bots.size();
	size_t entityCount = (size_t)r_run.options.entitiesPerSession;
	r_run.streamStartMicroseconds = p_now;
	r_run.measureStartMicroseconds = p_now + (uint64_t)(r_run.options.warmupSeconds * 1e6);
	r_run.measureEndMicroseconds = r_run.measureStartMicroseconds + (uint64_t)(r_run.options.measureSeconds * 1e6);
	for (size_t botIndex = 0; botIndex < botCount; botIndex++) {
		for (size_t entityIndex = 0; entityIndex < entityCount; entityIndex++) {
			uint64_t slot = (uint64_t)(entityIndex * botCount + botIndex);
			r_run.bots[botIndex].entities[entityIndex].nextSendMicroseconds =
			    p_now + slot * r_run.periodMicroseconds / (uint64_t)(botCount * entityCount);
		}
	}
	r_run.latenessMicroseconds.reserve((size_t)((double)(botCount * entityCount) * r_run.options.hertz *
	                                            (r_run.options.warmupSeconds + r_run.options.measureSeconds + 1.0)));
}

void sendDueStates(LoadRun& r_run, BotSession& r_bot, uint64_t p_now) {
	for (HeldEntity& entity : r_bot.entities) {
		if (!entity.held || entity.nextSendMicroseconds > p_now) {
			continue;
		}
		while (entity.nextSendMicroseconds + r_run.periodMicroseconds <= p_now) {
			entity.nextSendMicroseconds += r_run.periodMicroseconds;
			r_bot.slotsMissed++;
		}
		sendState(r_run, r_bot, entity, p_now);
		if (insideMeasureWindow(r_run, p_now)) {
			r_bot.statesSent++;
			r_run.latenessMicroseconds.push_back((uint32_t)(p_now - entity.nextSendMicroseconds));
		}
		entity.nextSendMicroseconds += r_run.periodMicroseconds;
	}
}

void advancePhase(LoadRun& r_run, uint64_t p_now) {
	switch (r_run.phase) {
	case Phase::Connect: {
		bool allUp = true;
		for (BotSession& bot : r_run.bots) {
			if (!bot.up && fz_quic_session(bot.quic) == FZ_WT_UP) {
				bot.up = true;
				bot.upAtMicroseconds = p_now;
			}
			allUp = allUp && bot.up;
		}
		reconnectStalledBots(r_run, p_now);
		if (allUp || p_now >= r_run.phaseDeadlineMicroseconds) {
			r_run.phase = r_run.options.resetWorld ? Phase::Reset : Phase::Grab;
			r_run.phaseDeadlineMicroseconds = p_now + GRAB_TIMEOUT_MICROSECONDS;
			if (r_run.options.resetWorld && r_run.bots.front().up) {
				sendRequest(r_run.bots.front(), ACTION_RESET, r_run.options.zone, 0, p_now);
			}
		}
		break;
	}
	case Phase::Reset:
		if (!r_run.bots.front().requestPending) {
			r_run.phase = Phase::Grab;
		}
		break;
	case Phase::Grab: {
		bool allDone = true;
		for (BotSession& bot : r_run.bots) {
			if (!bot.up) {
				continue;
			}
			if (!bot.requestPending && bot.nextGrabIndex < bot.entities.size()) {
				sendRequest(bot, netphys::OP_GRAB, r_run.options.zone, bot.entities[bot.nextGrabIndex].gid, p_now);
			}
			allDone = allDone && bot.nextGrabIndex >= bot.entities.size();
		}
		if (allDone || p_now >= r_run.phaseDeadlineMicroseconds) {
			r_run.phase = Phase::Stream;
			scheduleStream(r_run, p_now);
		}
		break;
	}
	case Phase::Stream:
		for (BotSession& bot : r_run.bots) {
			if (bot.up) {
				sendDueStates(r_run, bot, p_now);
			}
		}
		if (p_now >= r_run.measureEndMicroseconds) {
			r_run.phase = Phase::Done;
		}
		break;
	case Phase::Done:
		break;
	}
}

void retryRequests(LoadRun& r_run, uint64_t p_now) {
	for (BotSession& bot : r_run.bots) {
		if (!bot.requestPending || p_now - bot.requestSentMicroseconds < REQUEST_TIMEOUT_MICROSECONDS) {
			continue;
		}
		if (bot.requestAttempts >= REQUEST_ATTEMPTS) {
			finishRequest(r_run, bot, -1);
			continue;
		}
		sendRequest(bot, bot.requestAction, r_run.options.zone, bot.requestGid, p_now);
	}
}

uint64_t nextDeadline(LoadRun const& p_run, uint64_t p_now) {
	uint64_t deadline = p_now + 2000;
	for (BotSession const& bot : p_run.bots) {
		deadline = std::min(deadline, bot.nextWakeMicroseconds);
		if (bot.requestPending) {
			deadline = std::min(deadline, bot.requestSentMicroseconds + REQUEST_TIMEOUT_MICROSECONDS);
		}
		if (p_run.phase != Phase::Stream) {
			continue;
		}
		for (HeldEntity const& entity : bot.entities) {
			if (entity.held) {
				deadline = std::min(deadline, entity.nextSendMicroseconds);
			}
		}
	}
	return deadline;
}

void waitForTraffic(LoadRun& r_run, std::vector<struct pollfd>& r_polls, uint64_t p_now) {
	uint64_t deadline = nextDeadline(r_run, p_now);
	uint64_t waitMicroseconds = deadline > p_now ? deadline - p_now : 0;
	struct timespec timeout{};
	timeout.tv_sec = (time_t)(waitMicroseconds / 1000000ull);
	timeout.tv_nsec = (long)(waitMicroseconds % 1000000ull) * 1000L;
	for (struct pollfd& entry : r_polls) {
		entry.revents = 0;
	}
	int ready = ppoll(r_polls.data(), (nfds_t)r_polls.size(), &timeout, nullptr);
	uint64_t now = monotonicMicroseconds();
	for (size_t index = 0; index < r_polls.size() && ready > 0; index++) {
		if ((r_polls[index].revents & POLLIN) != 0) {
			drainBot(r_run, r_run.bots[index], now);
		}
	}
	for (BotSession& bot : r_run.bots) {
		if (bot.nextWakeMicroseconds <= now) {
			flushBot(bot, now);
		}
	}
}

LoadSummary summarize(LoadRun& r_run) {
	LoadSummary summary;
	LoadOptions const& options = r_run.options;
	summary.sessions = options.sessions;
	summary.entitiesPerSession = options.entitiesPerSession;
	summary.hertz = options.hertz;
	summary.measureSeconds = options.measureSeconds;
	summary.resetOutcome = r_run.resetOutcome;
	double feedHertzSum = 0.0;
	double committedPerEntitySum = 0.0;
	summary.heldFeedHertzMinimum = -1.0;
	for (BotSession const& bot : r_run.bots) {
		if (bot.up) {
			summary.sessionsUp++;
			summary.handshakeMillisecondsMaximum = std::max(
			    summary.handshakeMillisecondsMaximum, (double)(bot.upAtMicroseconds - r_run.startMicroseconds) / 1e3);
		}
		summary.grabsCommitted += bot.grabOutcomes[netphys::OUT_COMMITTED];
		for (size_t outcome = 1; outcome < bot.grabOutcomes.size(); outcome++) {
			summary.grabsRefused += bot.grabOutcomes[outcome];
		}
		summary.requestTimeouts += bot.requestTimeouts;
		summary.reconnects += (uint64_t)(bot.connectAttempts - 1);
		summary.statesSent += bot.statesSent;
		summary.slotsMissed += bot.slotsMissed;
		summary.feedDatagrams += bot.feedDatagrams;
		for (HeldEntity const& entity : bot.entities) {
			if (!entity.held) {
				continue;
			}
			summary.heldEntities++;
			double feedHertz = (double)entity.feedPackets / options.measureSeconds;
			feedHertzSum += feedHertz;
			summary.heldFeedHertzMinimum =
			    summary.heldFeedHertzMinimum < 0.0 ? feedHertz : std::min(summary.heldFeedHertzMinimum, feedHertz);
			double seenSeconds = (double)(entity.lastSeenMicroseconds - entity.firstSeenMicroseconds) / 1e6;
			double committedPerSecond =
			    seenSeconds > 0.0 ? (double)(entity.lastHlc - entity.firstHlc) / seenSeconds : 0.0;
			committedPerEntitySum += committedPerSecond;
			summary.heldCommittedPerSecondTotal += committedPerSecond;
		}
	}
	summary.heldFeedHertzMinimum = std::max(summary.heldFeedHertzMinimum, 0.0);
	if (summary.heldEntities > 0) {
		summary.heldFeedHertzMean = feedHertzSum / (double)summary.heldEntities;
		summary.heldCommittedPerEntityMean = committedPerEntitySum / (double)summary.heldEntities;
	}
	summary.statesPerSecond = (double)summary.statesSent / options.measureSeconds;
	if (summary.sessionsUp > 0) {
		summary.feedDatagramsPerSessionPerSecond =
		    (double)summary.feedDatagrams / (double)summary.sessionsUp / options.measureSeconds;
	}
	summary.latenessMicrosecondsMedian = percentile(r_run.latenessMicroseconds, 0.5);
	summary.latenessMicrosecondsP99 = percentile(r_run.latenessMicroseconds, 0.99);
	summary.latenessMicrosecondsMaximum = percentile(r_run.latenessMicroseconds, 1.0);
	return summary;
}

bool runLoad(LoadOptions const& p_options, netphys::LeafSet const& p_leaves, LoadSummary& r_summary) {
	LoadRun run;
	run.options = p_options;
	run.periodMicroseconds = (uint64_t)std::llround(1e6 / p_options.hertz);
	run.startMicroseconds = monotonicMicroseconds();
	run.phaseDeadlineMicroseconds = run.startMicroseconds + CONNECT_TIMEOUT_MICROSECONDS;
	run.leaves = &p_leaves;
	if (!openBots(run, run.startMicroseconds)) {
		std::fprintf(stderr, "netphys_loadclient: cannot open %d sessions\n", p_options.sessions);
		return false;
	}
	std::vector<struct pollfd> polls(run.bots.size());
	for (size_t index = 0; index < run.bots.size(); index++) {
		polls[index].fd = run.bots[index].socketDescriptor;
		polls[index].events = POLLIN;
	}
	while (run.phase != Phase::Done && g_stopRequested == 0) {
		uint64_t now = monotonicMicroseconds();
		advancePhase(run, now);
		retryRequests(run, now);
		for (size_t index = 0; index < run.bots.size(); index++) {
			polls[index].fd = run.bots[index].socketDescriptor;
		}
		waitForTraffic(run, polls, now);
	}
	r_summary = summarize(run);
	for (BotSession& bot : run.bots) {
		fz_quic_free(bot.quic);
		close(bot.socketDescriptor);
	}
	return true;
}

// ---- the stub server: the self-test's stand-in for netphysd's edge ----------------------------------

struct StubEntity {
	bool grabbed = false;
	uint64_t states = 0;
	uint64_t firstMicroseconds = 0;
	uint64_t lastMicroseconds = 0;
};

struct StubPeer {
	fz_quic* quic = nullptr;
	uint16_t port = 0;
	uint32_t player = 0;
	bool up = false;
	uint64_t nextWakeMicroseconds = 0;
	LinkCounters link;
	std::map<uint32_t, StubEntity> entities;
};

struct StubPeerReport {
	unsigned port = 0;
	int up = 0;
	unsigned grabbed = 0;
	unsigned streamed = 0;
	unsigned long long states = 0;
	double totalRate = 0.0;
	double minimumEntityRate = 0.0;
	double maximumEntityRate = 0.0;
};

void replyFromStub(StubPeer& r_peer, int p_socket, uint8_t p_outcome, uint32_t p_gid, uint64_t p_now) {
	uint8_t reply[netphys::WIRE_REPLY_BYTES];
	netphys::encodeReply(p_outcome, p_gid, reply);
	fz_quic_send_datagram(r_peer.quic, reply, sizeof reply);
	r_peer.nextWakeMicroseconds = flushEngine(r_peer.quic, p_socket, p_now, r_peer.link);
}

void handleStubDatagram(StubPeer& r_peer, int p_socket, const uint8_t* p_bytes, size_t p_length, uint64_t p_now) {
	switch (p_length) {
	case netphys::WIRE_REQUEST_BYTES: {
		netphys::WireRequest request;
		netphys::decodeRequest(p_bytes, request);
		switch (request.action) {
		case netphys::OP_GRAB:
			r_peer.entities[request.gid].grabbed = true;
			r_peer.player = request.player;
			replyFromStub(r_peer, p_socket, netphys::OUT_COMMITTED, request.gid, p_now);
			break;
		case ACTION_RESET:
			replyFromStub(r_peer, p_socket, netphys::OUT_COMMITTED, 0, p_now);
			break;
		default:
			replyFromStub(r_peer, p_socket, netphys::OUT_DENIED, request.gid, p_now);
			break;
		}
		break;
	}
	case netphys::ENTITY_PACKET_BYTES: {
		netphys::EntityPacket packet;
		if (!netphys::decodeEntityPacket(p_bytes, packet)) {
			break;
		}
		if (!r_peer.entities.contains(packet.gid) || !r_peer.entities.at(packet.gid).grabbed) {
			break;
		}
		StubEntity& entity = r_peer.entities.at(packet.gid);
		if (entity.states == 0) {
			entity.firstMicroseconds = p_now;
		}
		entity.states++;
		entity.lastMicroseconds = p_now;
		break;
	}
	default:
		break;
	}
}

// Like netphysd: every tick, every grabbed cube goes to every peer, each datagram flushed before the next.
void broadcastStubFeed(std::map<uint64_t, StubPeer>& r_peers, int p_socket, uint32_t p_zone, uint64_t p_now) {
	for (std::pair<const uint64_t, StubPeer>& holder : r_peers) {
		for (std::pair<const uint32_t, StubEntity>& held : holder.second.entities) {
			if (!held.second.grabbed) {
				continue;
			}
			netphys::EntityPacket packet;
			packet.gid = held.first;
			packet.hlc = held.second.states;
			packet.classOwner = ((uint32_t)CLASS_PROP << 24) | (holder.second.player & 0xffffffu);
			packet.subIndex = p_zone;
			uint8_t bytes[netphys::ENTITY_PACKET_BYTES];
			netphys::encodeEntityPacket(packet, bytes);
			for (std::pair<const uint64_t, StubPeer>& receiver : r_peers) {
				if (!receiver.second.up) {
					continue;
				}
				fz_quic_send_datagram(receiver.second.quic, bytes, sizeof bytes);
				receiver.second.nextWakeMicroseconds =
				    flushEngine(receiver.second.quic, p_socket, p_now, receiver.second.link);
			}
		}
	}
}

StubPeerReport reportStubPeer(StubPeer const& p_peer) {
	StubPeerReport report;
	report.port = p_peer.port;
	report.up = p_peer.up ? 1 : 0;
	report.minimumEntityRate = -1.0;
	for (std::pair<const uint32_t, StubEntity> const& entry : p_peer.entities) {
		StubEntity const& entity = entry.second;
		if (!entity.grabbed) {
			continue;
		}
		report.grabbed++;
		report.states += entity.states;
		double rate = 0.0;
		if (entity.states >= 2) {
			report.streamed++;
			rate = (double)(entity.states - 1) / ((double)(entity.lastMicroseconds - entity.firstMicroseconds) / 1e6);
		}
		report.totalRate += rate;
		report.minimumEntityRate = report.minimumEntityRate < 0.0 ? rate : std::min(report.minimumEntityRate, rate);
		report.maximumEntityRate = std::max(report.maximumEntityRate, rate);
	}
	report.minimumEntityRate = std::max(report.minimumEntityRate, 0.0);
	return report;
}

int runStubServer(std::string const& p_certificateDirectory, uint32_t p_zone, double p_seconds) {
	netphys::LeafSet leaves;
	if (!startCrypto() || !netphys::readServerLeaves(p_certificateDirectory, leaves)) {
		std::fprintf(
		    stderr, "netphys_loadclient stub: cannot start crypto or read %s\n", p_certificateDirectory.c_str());
		return 1;
	}
	uint16_t port = 0;
	int stubSocket = openLoopbackSocket(0, port);
	if (stubSocket < 0) {
		return 1;
	}
	std::signal(SIGTERM, onStopSignal);
	std::printf("PORT %u\n", (unsigned)port);
	std::fflush(stdout);
	std::map<uint64_t, StubPeer> peers;
	uint64_t now = monotonicMicroseconds();
	uint64_t deadline = now + (uint64_t)(p_seconds * 1e6);
	uint64_t nextTick = now + netphys::TICK_PERIOD_US;
	uint8_t packet[2048];
	uint8_t datagram[FZ_WT_DATAGRAM_MAX];
	while (g_stopRequested == 0 && now < deadline) {
		uint64_t wake = nextTick;
		for (std::pair<const uint64_t, StubPeer> const& entry : peers) {
			wake = std::min(wake, entry.second.nextWakeMicroseconds);
		}
		uint64_t waitMicroseconds = wake > now ? std::min<uint64_t>(wake - now, 2000) : 0;
		struct pollfd poll{};
		poll.fd = stubSocket;
		poll.events = POLLIN;
		struct timespec timeout{};
		timeout.tv_nsec = (long)waitMicroseconds * 1000L;
		ppoll(&poll, 1, &timeout, nullptr);
		now = monotonicMicroseconds();
		for (int round = 0; round < 1024; round++) {
			struct sockaddr_in source{};
			socklen_t sourceLength = sizeof source;
			ssize_t received = recvfrom(stubSocket, packet, sizeof packet, 0, (struct sockaddr*)&source, &sourceLength);
			if (received <= 0) {
				break;
			}
			// Stamp each packet with the time it is read. A reply read with the time of the send it answers
			// gives picoquic a first RTT of 0, and its pacer then never sends on that connection again.
			now = monotonicMicroseconds();
			uint32_t sourceAddress = ntohl(source.sin_addr.s_addr);
			uint16_t sourcePort = ntohs(source.sin_port);
			uint64_t key = ((uint64_t)sourceAddress << 16) | sourcePort;
			if (!peers.contains(key)) {
				StubPeer joining;
				joining.port = sourcePort;
				joining.quic = fz_quic_new(
				    1, leaves.serverCertificate.c_str(), leaves.serverKey.c_str(), leaves.root.c_str(), now);
				if (joining.quic == nullptr) {
					continue;
				}
				peers.emplace(key, joining);
			}
			StubPeer& peer = peers.at(key);
			fz_quic_incoming(
			    peer.quic, packet, (size_t)received, sourceAddress, sourcePort, LOOPBACK_ADDRESS, port, now);
			peer.up = peer.up || fz_quic_session(peer.quic) == FZ_WT_UP;
			size_t length = fz_quic_take_datagram(peer.quic, datagram, sizeof datagram);
			if (length > 0) {
				handleStubDatagram(peer, stubSocket, datagram, length, now);
			}
			peer.link.packetsIn++;
			uint64_t packetsOutBefore = peer.link.packetsOut;
			peer.nextWakeMicroseconds = flushEngine(peer.quic, stubSocket, now, peer.link);
			if (packetsOutBefore == 0 && peer.link.packetsOut > 0) {
				// Act as a server descheduled right after its first flight, as CI runners are at random: the
				// client's reply is then queued before the stub reads again.
				struct timespec pause{};
				pause.tv_nsec = FIRST_FLIGHT_PAUSE_NANOSECONDS;
				nanosleep(&pause, nullptr);
			}
		}
		if (now >= nextTick) {
			nextTick = std::max(nextTick + netphys::TICK_PERIOD_US, now);
			broadcastStubFeed(peers, stubSocket, p_zone, now);
		}
		for (std::pair<const uint64_t, StubPeer>& entry : peers) {
			if (entry.second.nextWakeMicroseconds <= now) {
				entry.second.nextWakeMicroseconds = flushEngine(entry.second.quic, stubSocket, now, entry.second.link);
			}
		}
	}
	for (std::pair<const uint64_t, StubPeer> const& entry : peers) {
		StubPeerReport report = reportStubPeer(entry.second);
		LinkCounters const& link = entry.second.link;
		std::printf("PEER port=%u up=%d grabbed=%u streamed=%u states=%llu total_rate=%.4f min_rate=%.4f "
		            "max_rate=%.4f in=%llu out=%llu send_failures=%llu last_errno=%d last_port=%u\n",
		            report.port,
		            report.up,
		            report.grabbed,
		            report.streamed,
		            report.states,
		            report.totalRate,
		            report.minimumEntityRate,
		            report.maximumEntityRate,
		            (unsigned long long)link.packetsIn,
		            (unsigned long long)link.packetsOut,
		            (unsigned long long)link.sendFailures,
		            link.lastSendError,
		            (unsigned)link.lastDestinationPort);
		fz_quic_free(entry.second.quic);
	}
	std::printf("DONE\n");
	std::fflush(stdout);
	close(stubSocket);
	return 0;
}

// ---- the self-test --------------------------------------------------------------------------------------

struct SelfTestExpectation {
	int sessions = 4;
	int entities = 20;
	double hertz = 15.0;
	double tolerance = 0.10;
};

bool withinTolerance(double p_value, double p_expected, double p_tolerance) {
	return std::fabs(p_value - p_expected) <= p_tolerance * p_expected;
}

// What the stub saw: exactly the expected sessions, every cube grabbed and streamed, each at the asked rate.
// A session the client gave up on and opened again leaves one idle peer (up or not, nothing grabbed) on the
// stub; there must be no more idle peers than the client's reconnects.
std::vector<std::string> checkStubPeers(std::vector<StubPeerReport> const& p_peers,
                                        SelfTestExpectation const& p_expect,
                                        uint64_t p_reconnects) {
	std::vector<std::string> failures;
	std::vector<StubPeerReport> working;
	for (StubPeerReport const& peer : p_peers) {
		if (peer.up != 0 && peer.grabbed > 0) {
			working.push_back(peer);
		}
	}
	uint64_t idle = p_peers.size() - working.size();
	if ((int)working.size() != p_expect.sessions || idle > p_reconnects) {
		failures.push_back("stub saw " + std::to_string(working.size()) + " working sessions and " +
		                   std::to_string(idle) + " idle peers, expected " + std::to_string(p_expect.sessions) +
		                   " working and at most " + std::to_string(p_reconnects) + " idle");
	}
	double sessionRate = (double)p_expect.entities * p_expect.hertz;
	for (StubPeerReport const& peer : working) {
		std::string name = "peer " + std::to_string(peer.port);
		if ((int)peer.grabbed != p_expect.entities || (int)peer.streamed != p_expect.entities) {
			failures.push_back(name + " grabbed " + std::to_string(peer.grabbed) + " and streamed " +
			                   std::to_string(peer.streamed) + " cubes, expected " + std::to_string(p_expect.entities));
		}
		if (!withinTolerance(peer.totalRate, sessionRate, p_expect.tolerance)) {
			failures.push_back(name + " STATE rate " + std::to_string(peer.totalRate) + "/s, expected " +
			                   std::to_string(sessionRate) + "/s");
		}
		if (!withinTolerance(peer.minimumEntityRate, p_expect.hertz, p_expect.tolerance) ||
		    !withinTolerance(peer.maximumEntityRate, p_expect.hertz, p_expect.tolerance)) {
			failures.push_back(name + " per-cube rate " + std::to_string(peer.minimumEntityRate) + ".." +
			                   std::to_string(peer.maximumEntityRate) + " Hz, expected " +
			                   std::to_string(p_expect.hertz) + " Hz");
		}
	}
	return failures;
}

// What the client saw: its sessions up, its cubes grabbed, and the feed for them. Only that the feed arrives is
// checked: the sender's one-slot datagram queue drops part of each tick's burst, as netphysd's does.
std::vector<std::string> checkClientSummary(LoadSummary const& p_summary, SelfTestExpectation const& p_expect) {
	std::vector<std::string> failures;
	if (p_summary.sessionsUp != p_expect.sessions) {
		failures.push_back("client has " + std::to_string(p_summary.sessionsUp) + " sessions up, expected " +
		                   std::to_string(p_expect.sessions));
	}
	uint64_t expectedGrabs = (uint64_t)p_expect.sessions * (uint64_t)p_expect.entities;
	if (p_summary.grabsCommitted != expectedGrabs) {
		failures.push_back("client grabbed " + std::to_string(p_summary.grabsCommitted) + " cubes, expected " +
		                   std::to_string(expectedGrabs));
	}
	if (p_summary.heldFeedHertzMean <= 0.0 || p_summary.heldCommittedPerSecondTotal <= 0.0) {
		failures.push_back("client saw no feed for its cubes");
	}
	return failures;
}

// The checker must reject runs that are wrong in each way it claims to catch.
std::vector<std::string> checkPlantedControls(SelfTestExpectation const& p_expect) {
	StubPeerReport nominal;
	nominal.up = 1;
	nominal.grabbed = (unsigned)p_expect.entities;
	nominal.streamed = (unsigned)p_expect.entities;
	nominal.totalRate = (double)p_expect.entities * p_expect.hertz;
	nominal.minimumEntityRate = p_expect.hertz;
	nominal.maximumEntityRate = p_expect.hertz;
	std::vector<StubPeerReport> good((size_t)p_expect.sessions, nominal);
	std::vector<std::string> failures;
	if (!checkStubPeers(good, p_expect, 0).empty()) {
		failures.push_back("planted control: the checker rejects a nominal run");
	}
	std::vector<StubPeerReport> oneShort(good.begin(), good.end() - 1);
	std::vector<StubPeerReport> doubleRate = good;
	doubleRate[0].totalRate *= 2.0;
	doubleRate[0].maximumEntityRate *= 2.0;
	std::vector<StubPeerReport> starved = good;
	starved[0].streamed -= 1;
	starved[0].minimumEntityRate = 0.0;
	starved[0].totalRate -= p_expect.hertz;
	std::vector<StubPeerReport> idleExtra = good;
	StubPeerReport idlePeer;
	idlePeer.up = 1;
	idleExtra.push_back(idlePeer);
	const std::pair<const char*, std::vector<StubPeerReport> const*> controls[] = {
		{ "one session short", &oneShort },
		{ "double STATE rate", &doubleRate },
		{ "one starved cube", &starved },
		{ "an idle peer and no reconnect", &idleExtra },
	};
	for (std::pair<const char*, std::vector<StubPeerReport> const*> const& control : controls) {
		bool rejected = !checkStubPeers(*control.second, p_expect, 0).empty();
		std::printf("  planted control (%s): %s\n", control.first, rejected ? "rejected" : "ACCEPTED");
		if (!rejected) {
			failures.push_back(std::string("planted control accepted: ") + control.first);
		}
	}
	return failures;
}

bool parseStubPeer(const char* p_line, StubPeerReport& r_report) {
	return std::sscanf(p_line,
	                   "PEER port=%u up=%d grabbed=%u streamed=%u states=%llu total_rate=%lf min_rate=%lf "
	                   "max_rate=%lf",
	                   &r_report.port,
	                   &r_report.up,
	                   &r_report.grabbed,
	                   &r_report.streamed,
	                   &r_report.states,
	                   &r_report.totalRate,
	                   &r_report.minimumEntityRate,
	                   &r_report.maximumEntityRate) == 8;
}

// netphysd's leaf names end in FZ_FDB_NAME_SUFFIX, which only a seeded CA issues.
bool mintSelfTestLeaves(std::string const& p_directory) {
	int64_t now = (int64_t)time(nullptr);
	unsigned char seed[FZ_SEED_BYTES];
	if (getrandom(seed, sizeof seed, 0) != (ssize_t)sizeof seed) {
		return false;
	}
	fz_ca* authority = fz_ca_new_seeded(seed, sizeof seed, now - 60, 3600);
	std::memset(seed, 0, sizeof seed);
	if (authority == nullptr) {
		return false;
	}
	netphys::LeafSet leaves;
	bool minted = netphys::mintLeafSet(authority, now - 60, 3600, leaves) && netphys::writeLeafSet(p_directory, leaves);
	fz_ca_free(authority);
	return minted;
}

void removeSelfTestLeaves(std::string const& p_directory) {
	for (const char* name : { netphys::ROOT_FILE,
	                          netphys::SERVER_CERTIFICATE_FILE,
	                          netphys::SERVER_KEY_FILE,
	                          netphys::CLIENT_CERTIFICATE_FILE,
	                          netphys::CLIENT_KEY_FILE }) {
		unlink((p_directory + "/" + name).c_str());
	}
	rmdir(p_directory.c_str());
}

// The stub is this binary re-executed, so it starts its own crypto in a fresh process.
pid_t spawnStub(std::string const& p_directory, FILE*& r_output) {
	int pipeDescriptors[2];
	if (pipe(pipeDescriptors) != 0) {
		return -1;
	}
	pid_t child = fork();
	if (child == 0) {
		dup2(pipeDescriptors[1], STDOUT_FILENO);
		close(pipeDescriptors[0]);
		close(pipeDescriptors[1]);
		execl("/proc/self/exe",
		      "netphys_loadclient",
		      "stub-server",
		      "--cert-dir",
		      p_directory.c_str(),
		      "--seconds",
		      "60",
		      (char*)nullptr);
		_exit(127);
	}
	close(pipeDescriptors[1]);
	r_output = fdopen(pipeDescriptors[0], "r");
	return child;
}

int runSelfTest() {
	SelfTestExpectation expect;
	const char* temporaryRoot = std::getenv("TMPDIR");
	std::string pattern = std::string(temporaryRoot != nullptr ? temporaryRoot : "/tmp") + "/netphys_loadclient.XXXXXX";
	std::vector<char> directoryName(pattern.begin(), pattern.end());
	directoryName.push_back('\0');
	if (mkdtemp(directoryName.data()) == nullptr) {
		std::fprintf(stderr, "self-test: cannot make a cert dir under %s\n", pattern.c_str());
		return 1;
	}
	std::string directory(directoryName.data());
	if (!startCrypto() || !mintSelfTestLeaves(directory)) {
		std::fprintf(stderr, "self-test: cannot mint the test leaves\n");
		removeSelfTestLeaves(directory);
		return 1;
	}
	FILE* stubOutput = nullptr;
	pid_t stub = spawnStub(directory, stubOutput);
	char line[512];
	unsigned stubPort = 0;
	if (stub < 0 || stubOutput == nullptr || std::fgets(line, sizeof line, stubOutput) == nullptr ||
	    std::sscanf(line, "PORT %u", &stubPort) != 1) {
		std::fprintf(stderr, "self-test: the stub server did not start\n");
		removeSelfTestLeaves(directory);
		return 1;
	}
	std::printf("== netphys_loadclient self-test: %d sessions x %d cubes x %.0f Hz against a loopback stub ==\n",
	            expect.sessions,
	            expect.entities,
	            expect.hertz);
	LoadOptions options;
	options.certificateDirectory = directory;
	options.serverPort = (uint16_t)stubPort;
	options.sessions = expect.sessions;
	options.entitiesPerSession = expect.entities;
	options.hertz = expect.hertz;
	options.warmupSeconds = 1.0;
	options.measureSeconds = 3.0;
	netphys::LeafSet leaves;
	LoadSummary summary;
	bool ran = netphys::readClientLeaves(directory, leaves) && runLoad(options, leaves, summary);
	std::printf("  client: %s\n", summaryJson(summary, options).c_str());
	kill(stub, SIGTERM);
	std::vector<StubPeerReport> peers;
	while (std::fgets(line, sizeof line, stubOutput) != nullptr) {
		StubPeerReport report;
		if (parseStubPeer(line, report)) {
			peers.push_back(report);
		}
		std::printf("  stub: %s", line);
	}
	std::fclose(stubOutput);
	int stubStatus = 0;
	waitpid(stub, &stubStatus, 0);
	removeSelfTestLeaves(directory);

	std::vector<std::string> failures;
	if (!ran) {
		failures.emplace_back("the load run did not start");
	}
	for (std::vector<std::string> const& found : { checkStubPeers(peers, expect, summary.reconnects),
	                                               checkClientSummary(summary, expect),
	                                               checkPlantedControls(expect) }) {
		failures.insert(failures.end(), found.begin(), found.end());
	}
	for (std::string const& failure : failures) {
		std::printf("  FAIL: %s\n", failure.c_str());
	}
	std::printf("== self-test %s ==\n", failures.empty() ? "PASS" : "FAIL");
	return failures.empty() ? 0 : 1;
}

int printUsage() {
	std::fprintf(stderr,
	             "usage: netphys_loadclient run --cert-dir DIR [--port P] [--zone Z] [--sessions N] [--entities E]\n"
	             "           [--hertz H] [--seconds S] [--warmup W] [--first-gid G] [--player-base B] [--reset]\n"
	             "           [--server-name NAME]\n"
	             "       netphys_loadclient self-test\n"
	             "       netphys_loadclient stub-server --cert-dir DIR [--zone Z] [--seconds S]\n");
	return 64;
}

} // namespace

int main(int argc, char** argv) {
	if (argc < 2) {
		return printUsage();
	}
	std::signal(SIGPIPE, SIG_IGN);
	std::string mode = argv[1];
	if (mode == "self-test") {
		return runSelfTest();
	}
	LoadOptions options;
	options.measureSeconds = mode == "stub-server" ? 60.0 : options.measureSeconds;
	if (!parseOptions(argc, argv, 2, options)) {
		return printUsage();
	}
	if (mode == "stub-server") {
		return runStubServer(options.certificateDirectory, options.zone, options.measureSeconds);
	}
	if (mode != "run") {
		return printUsage();
	}
	netphys::LeafSet leaves;
	if (!startCrypto() || !netphys::readClientLeaves(options.certificateDirectory, leaves)) {
		std::fprintf(
		    stderr, "netphys_loadclient: cannot read the client leaves in %s\n", options.certificateDirectory.c_str());
		return 1;
	}
	std::signal(SIGINT, onStopSignal);
	std::signal(SIGTERM, onStopSignal);
	LoadSummary summary;
	if (!runLoad(options, leaves, summary)) {
		return 1;
	}
	std::printf("%s\n", summaryJson(summary, options).c_str());
	bool complete = summary.sessionsUp == options.sessions &&
	                summary.grabsCommitted == (uint64_t)options.sessions * (uint64_t)options.entitiesPerSession;
	return complete ? 0 : 2;
}
