// SPDX-FileCopyrightText: 2026 K. S. Ernest (iFire) Lee
// SPDX-License-Identifier: MIT
// FDB-backed content-addressed chunk store (hidama's design): casync's in-memory std::map ChunkStore
// re-homed onto a FoundationDB transaction. Chunks live under a casync subspace, keyed by their
// 32-byte SHA-512/256 content digest; the value is the zstd-compressed chunk. Content-addressing
// gives dedup (one key per distinct chunk) and integrity (get re-hashes on decompress). The
// transaction is injected as get/set callbacks so the store logic is real and testable without Flow;
// the in-sim adapter binds these to a real FDB `Transaction` (tr->get / tr->set) over the ambient
// commit (the same store that is "the referee"). The chunk id matches the hidama Lean spec
// (spec/Hidama/Asset.lean) byte-for-byte because both hash the plaintext with SHA-512/256.
#pragma once

#include "casync.h"

#include <functional>
#include <map>

namespace fabric::casync {

// Chunk subspace prefix. Distinct from the ETNF relation tags (1-7), the transfer-epoch fence (20),
// and the Lean asset model's tags (30/31): the native store owns tag 0x40 for chunk bytes.
constexpr uint8_t CASYNC_CHUNK_SUBSPACE = 0x40;

// key = [0x40][32-byte content digest].
inline Bytes chunk_key(const ChunkId &p_id) {
	Bytes k;
	k.reserve(size_t(1 + CHUNK_ID_BYTES));
	k.push_back(CASYNC_CHUNK_SUBSPACE);
	k.insert(k.end(), p_id.begin(), p_id.end());
	return k;
}

// Injected transaction surface. `get` returns false when the key is absent (an FDB empty read).
using TxnGet = std::function<bool(const Bytes &p_key, Bytes &r_val)>;
using TxnSet = std::function<void(const Bytes &p_key, const Bytes &p_val)>;

class FdbChunkStore {
public:
	FdbChunkStore(TxnGet p_get, TxnSet p_set) : get_(std::move(p_get)), set_(std::move(p_set)) {}

	// Chunk the blob, store each compressed chunk under its digest (set only when absent = dedup),
	// and return the .caibx index. Single transaction's worth of writes; no batching across blobs.
	Bytes put(const Bytes &p_data) {
		std::vector<CaibxChunk> chunks;
		for (const Span &s : chunk_spans(p_data)) {
			CaibxChunk c;
			c.id = sha512_256(p_data.data() + s.start, s.size);
			c.start = s.start;
			c.size = s.size;
			Bytes probe;
			if (!get_(chunk_key(c.id), probe)) {
				set_(chunk_key(c.id), compress_chunk(p_data.data() + s.start, s.size));
			}
			chunks.push_back(c);
		}
		return write_caibx(chunks);
	}

	// Reassemble a blob from its .caibx, fetching each chunk from FDB and verifying its digest + size.
	bool assemble(const Bytes &p_caibx, Bytes &r_out, std::string &r_error) {
		std::vector<CaibxChunk> chunks;
		if (!parse_caibx(p_caibx, chunks, r_error)) {
			return false;
		}
		r_out.clear();
		for (const CaibxChunk &c : chunks) {
			Bytes comp;
			if (!get_(chunk_key(c.id), comp)) {
				r_error = "store is missing a chunk the index names";
				return false;
			}
			Bytes plain;
			if (!decompress_and_verify(comp, c.id, plain, r_error)) {
				return false;
			}
			if (plain.size() != c.size) {
				r_error = "chunk size disagrees with the index";
				return false;
			}
			r_out.insert(r_out.end(), plain.begin(), plain.end());
		}
		return true;
	}

private:
	TxnGet get_;
	TxnSet set_;
};

} // namespace fabric::casync
