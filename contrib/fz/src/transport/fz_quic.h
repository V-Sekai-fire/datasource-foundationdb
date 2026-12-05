// SPDX-FileCopyrightText: 2026 K. S. Ernest (iFire) Lee
// SPDX-License-Identifier: MIT
// QUIC with mutual TLS and a WebTransport session over HTTP/3, driven by datagrams the host relays
// and the time it passes in: no sockets, no threads, no clock of its own. Both ends present a
// certificate from ca.elf and accept only that root. Addresses are IPv4 in host byte order.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	FZ_QUIC_IDLE = 0,
	FZ_QUIC_HANDSHAKE = 1,
	FZ_QUIC_READY = 2,
	FZ_QUIC_CLOSED = 3,
};

#define FZ_QUIC_ALPN "h3"
#define FZ_WT_PATH "/zone"
#define FZ_WT_DATAGRAM_MAX 1200

enum {
	FZ_WT_NONE = 0,
	FZ_WT_UP = 1,
	FZ_WT_REFUSED = 2,
	FZ_WT_CLOSED = 3,
};

typedef struct fz_quic fz_quic;

fz_quic *fz_quic_new(int p_is_server, const char *p_cert_pem, const char *p_key_pem, const char *p_root_pem,
		uint64_t p_now_us);
void fz_quic_free(fz_quic *p_quic);
int fz_quic_connect(fz_quic *p_quic, uint32_t p_ip, uint16_t p_port, const char *p_server_name, uint64_t p_now_us);
int fz_quic_incoming(fz_quic *p_quic, const uint8_t *p_bytes, size_t p_count, uint32_t p_from_ip, uint16_t p_from_port,
		uint32_t p_to_ip, uint16_t p_to_port, uint64_t p_now_us);
int fz_quic_prepare(fz_quic *p_quic, uint64_t p_now_us, uint8_t *r_out, size_t p_capacity, size_t *r_count,
		uint32_t *r_to_ip, uint16_t *r_to_port);
// Browser-facing mode: a browser WebTransport client presents NO client certificate, so a server that
// must accept browsers turns mutual-TLS off and relies on serverCertificateHashes pinning + app-layer
// auth. Call after fz_quic_new on a server engine, before the handshake. Default (never called) is
// mutual TLS on, the server-to-server / sim posture.
void fz_quic_set_require_client_cert(fz_quic *p_quic, int p_require);

// Once the connection closes, a server engine drops it (picoquic deletes it) and reports FZ_QUIC_CLOSED
// and FZ_WT_CLOSED from then on; it refuses datagrams and takes no new connection, so free it.
int fz_quic_state(const fz_quic *p_quic);
uint64_t fz_quic_error(const fz_quic *p_quic);
uint64_t fz_quic_next_wake(fz_quic *p_quic, uint64_t p_now_us);

// The WebTransport session on FZ_WT_PATH over the connection, and datagrams on it (one queued each way).
int fz_quic_session(const fz_quic *p_quic);
int fz_quic_send_datagram(fz_quic *p_quic, const uint8_t *p_bytes, size_t p_count);
size_t fz_quic_take_datagram(fz_quic *p_quic, uint8_t *r_out, size_t p_capacity);

// Every incoming datagram to the host, in the order of its frames: once set, fz_quic_incoming calls
// p_receiver for each DATAGRAM frame, so frames that arrive together are not overwritten, and
// fz_quic_take_datagram has nothing to take.
typedef void (*fz_datagram_receiver)(void *p_context, const uint8_t *p_bytes, size_t p_count);
void fz_quic_set_datagram_receiver(fz_quic *p_quic, fz_datagram_receiver p_receiver, void *p_context);

// Outgoing datagrams pulled when the connection can send them, so none waits in fz to be overwritten: once
// set, each packet that may carry a datagram, and has none from fz_quic_send_datagram, asks p_source for
// one of at most p_capacity bytes. The source writes it to r_out and returns its length (0: none that
// fits), and sets *r_more while it holds another. One datagram goes in each packet, as on the slot path.
typedef size_t (*fz_datagram_source)(void *p_context, uint64_t p_now_us, uint8_t *r_out, size_t p_capacity,
		int *r_more);
void fz_quic_set_datagram_source(fz_quic *p_quic, fz_datagram_source p_source, void *p_context);
// The source holds a datagram: the connection asks for it, and for the next, as fast as it may send.
int fz_quic_datagram_ready(fz_quic *p_quic);

#ifdef __cplusplus
}
#endif
