#ifndef FDBSERVER_NETPHYS_NETPHYSNODEID_H
#define FDBSERVER_NETPHYS_NETPHYSNODEID_H
#pragma once

#include <cstdint>
#include <cstdlib>
#include <string>

namespace netphys {

enum class NodeIdSource { None, NodeIdVariable, MachineIdVariable };

struct ResolvedNodeId {
	uint64_t nodeId = 0;
	NodeIdSource source = NodeIdSource::None;
};

// The node id is the island-lease owner id, and one netphysd is one machine. A number above 0 in the
// NETPHYSD_NODE_ID text wins. Otherwise the NETPHYSD_MACHINE_ID text is hashed (FNV-1a 64, a hash of 0
// mapped to 1) so a machine id that is stable per machine gives a stable node id. Both empty gives 0.
inline ResolvedNodeId resolveNodeId(const std::string& nodeIdText, const std::string& machineIdText) {
	ResolvedNodeId resolved;
	const uint64_t explicitNodeId = strtoull(nodeIdText.c_str(), nullptr, 10);
	if (explicitNodeId > 0) {
		resolved.nodeId = explicitNodeId;
		resolved.source = NodeIdSource::NodeIdVariable;
		return resolved;
	}
	if (!machineIdText.empty()) {
		uint64_t hash = 1469598103934665603ull;
		for (char character : machineIdText) {
			hash = (hash ^ (uint8_t)character) * 1099511628211ull;
		}
		resolved.nodeId = hash == 0 ? 1 : hash;
		resolved.source = NodeIdSource::MachineIdVariable;
	}
	return resolved;
}

} // namespace netphys

#endif
