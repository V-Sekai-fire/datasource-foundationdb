// SPDX-License-Identifier: MIT
// Spike 5014 in-simulator determinism: feed mbedTLS's x509 time check a FIXED logical clock instead
// of the wall clock, so cert notBefore/notAfter is still validated but reproducibly. Call
// fz_set_fixed_time() once before the handshake; mint certs whose window brackets that value.
// Requires MBEDTLS_PLATFORM_TIME_ALT (see src/mbedtls_config/fz_mbedtls_config.h).
#include <mbedtls/platform_time.h>
#include <cstdint>

static mbedtls_time_t g_fz_fixed_time = 0;
static mbedtls_time_t fz_fixed_time_cb(mbedtls_time_t* t) {
	if (t) *t = g_fz_fixed_time;
	return g_fz_fixed_time;
}

extern "C" void fz_set_fixed_time(int64_t when) {
	g_fz_fixed_time = (mbedtls_time_t)when;
	mbedtls_platform_set_time(fz_fixed_time_cb);
}
