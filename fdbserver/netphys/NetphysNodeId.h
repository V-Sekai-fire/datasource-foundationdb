/*
 * NetphysNodeId.h
 *
 * This source file is part of the FoundationDB open source project
 *
 * Copyright 2013-2026 Apple Inc. and the FoundationDB project authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
/*
 * Stable node identity derived from Fly machine IDs.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSNODEID_H
#define FDBSERVER_NETPHYS_NETPHYSNODEID_H
#pragma once

#include "fdbserver/netphys/Sha256.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace netphys {

// Use the first eight SHA-256 digest bytes as a big-endian node ID. Zero is reserved for "unset".
inline uint64_t nodeIdFromMachineId(std::string_view p_machineId) {
	if (p_machineId.empty()) {
		return 0;
	}

	Sha256 hash;
	hash.update(reinterpret_cast<const uint8_t*>(p_machineId.data()), p_machineId.size());
	uint8_t digest[32];
	hash.finish(digest);

	uint64_t nodeId = 0;
	for (size_t i = 0; i < sizeof(nodeId); ++i) {
		nodeId = (nodeId << 8) | digest[i];
	}
	return nodeId == 0 ? 1 : nodeId;
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSNODEID_H
