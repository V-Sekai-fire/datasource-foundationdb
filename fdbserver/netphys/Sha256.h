/*
 * Sha256.h — the one dependency-free SHA-256 for the netphys layer.
 *
 * A single source of truth for the compact SHA-256 that was copy-pasted across netphysd (the fz_ca leaf
 * hash for serverCertificateHashes pinning), the cube-world seeder (content-addressing the guest ELF), and
 * the fdbserver gate (NetphysServer / NetphysCompute). Header-only, no flow / fdbclient dependency, so
 * every consumer -- the sealed sidecar and the gate alike -- includes this one definition.
 *
 * Usage: netphys::Sha256 s; s.update(bytes, n); uint8_t digest[32]; s.finish(digest);
 */
#ifndef FDBSERVER_NETPHYS_SHA256_H
#define FDBSERVER_NETPHYS_SHA256_H
#pragma once

#include <cstddef>
#include <cstdint>

namespace netphys {

struct Sha256 {
	uint32_t h[8];
	uint64_t len;
	uint8_t buf[64];
	size_t n;
	Sha256() : len(0), n(0) {
		const uint32_t iv[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
			                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
		for (int i = 0; i < 8; i++)
			h[i] = iv[i];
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
			size_t j = (size_t)i * 4;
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
		while (n != 56)
			update(&z, 1);
		uint8_t lb[8];
		for (int i = 0; i < 8; i++)
			lb[i] = (uint8_t)(bits >> (56 - 8 * i));
		update(lb, 8);
		for (int i = 0; i < 8; i++) {
			size_t j = (size_t)i * 4;
			out[j] = (uint8_t)(h[i] >> 24);
			out[j + 1] = (uint8_t)(h[i] >> 16);
			out[j + 2] = (uint8_t)(h[i] >> 8);
			out[j + 3] = (uint8_t)h[i];
		}
	}
};

} // namespace netphys

#endif // FDBSERVER_NETPHYS_SHA256_H
