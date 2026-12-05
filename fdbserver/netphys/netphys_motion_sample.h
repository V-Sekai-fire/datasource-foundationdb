/*
 * netphys_motion_sample.h -- one body's motion as the wire carries it, and its integer dead reckoning.
 *
 * NetphysMotionSample holds the EntityPacket's posUm, vel and rot fields. Its 36-byte little-endian form is
 * the stored transform record (TF_TAG) and the payload of the world guest's hold-sample op. Position is
 * predicted by contract-entity-packet EntityPacket/Predict.lean dispUm (net/predict.mjs). C99, header-only,
 * no libm: the RV64 world guest (C), netphysd (C++) and the gates include this one file, so every end
 * computes the same micrometres and the same codes.
 */
#ifndef NETPHYS_MOTION_SAMPLE_H
#define NETPHYS_MOTION_SAMPLE_H

#include <stdint.h>

#define NETPHYS_VELOCITY_FULL_SCALE_UM_PER_TICK 500000 /* EntityPacket.lean V_MAX_UM_PER_TICK */
#define NETPHYS_VELOCITY_CODE_FULL_SCALE 32767 /* Predict.lean RAW_MAX */
#define NETPHYS_PREDICT_QUANTUM 65536 /* Predict.lean PQ */

typedef struct NetphysMotionSample { /* NOLINT(modernize-use-using): C99 has no using */
	int64_t positionMicrometres[3]; /* absolute, canonical frame: Y-up, right-handed, -Z forward */
	int16_t velocityCodes[3]; /* NETPHYS_VELOCITY_FULL_SCALE_UM_PER_TICK per tick at code 32767 */
	int16_t rotationCodes[3]; /* swing X, swing Z, twist about +Y */
} NetphysMotionSample;

/* Little-endian: position 3 x i64 at 0, velocity 3 x i16 at 24, rotation 3 x i16 at 30. */
#define NETPHYS_MOTION_SAMPLE_BYTES 36

static inline void netphys_motion_sample_write(uint8_t* r_bytes, const NetphysMotionSample* p_sample) {
	for (int axis = 0; axis < 3; axis++) {
		uint64_t position = (uint64_t)p_sample->positionMicrometres[axis];
		for (int byte = 0; byte < 8; byte++) {
			r_bytes[axis * 8 + byte] = (uint8_t)(position >> (8 * byte));
		}
		uint16_t velocity = (uint16_t)p_sample->velocityCodes[axis];
		uint16_t rotation = (uint16_t)p_sample->rotationCodes[axis];
		r_bytes[24 + axis * 2] = (uint8_t)velocity;
		r_bytes[25 + axis * 2] = (uint8_t)(velocity >> 8);
		r_bytes[30 + axis * 2] = (uint8_t)rotation;
		r_bytes[31 + axis * 2] = (uint8_t)(rotation >> 8);
	}
}

static inline void netphys_motion_sample_read(const uint8_t* p_bytes, NetphysMotionSample* r_sample) {
	for (int axis = 0; axis < 3; axis++) {
		uint64_t position = 0;
		for (int byte = 0; byte < 8; byte++) {
			position |= (uint64_t)p_bytes[axis * 8 + byte] << (8 * byte);
		}
		r_sample->positionMicrometres[axis] = (int64_t)position;
		r_sample->velocityCodes[axis] = (int16_t)(uint16_t)(p_bytes[24 + axis * 2] | (p_bytes[25 + axis * 2] << 8));
		r_sample->rotationCodes[axis] = (int16_t)(uint16_t)(p_bytes[30 + axis * 2] | (p_bytes[31 + axis * 2] << 8));
	}
}

/* The numerator reaches lag^4 * quantum * full scale, so the kernel works in 128 bits. Keep lag under
 * about ten thousand ticks, or the products overflow. */
__extension__ typedef __int128 netphys_wide; /* NOLINT(modernize-use-using): C99 has no using */

/* A rounding division; the denominator is positive. The kernel takes it as a parameter, as Predict.lean's
 * dispWith does, so a gate can plant another rounding. */
/* NOLINTNEXTLINE(modernize-use-using): C99 has no using */
typedef netphys_wide (*NetphysRounding)(netphys_wide p_numerator, netphys_wide p_denominator);

static inline netphys_wide netphys_wide_magnitude(netphys_wide p_value) {
	return p_value < 0 ? -p_value : p_value;
}

/* The modified-Akima tangent through four scaled samples (Godot makima_interpolate_in_time). */
static inline netphys_wide netphys_akima_tangent(netphys_wide p_0,
                                                 netphys_wide p_1,
                                                 netphys_wide p_2,
                                                 netphys_wide p_3) {
	netphys_wide weight_after = 2 * netphys_wide_magnitude(p_3 - p_2) + netphys_wide_magnitude(p_3 + p_2);
	netphys_wide weight_before = 2 * netphys_wide_magnitude(p_1 - p_0) + netphys_wide_magnitude(p_1 + p_0);
	netphys_wide weights = weight_after + weight_before;
	return weights == 0 ? (p_1 + p_2) / 2 : (weight_after * p_1 + weight_before * p_2) / weights;
}

/* Rounds half away from zero (Predict.lean rdiv). */
static inline netphys_wide netphys_rounded_divide(netphys_wide p_numerator, netphys_wide p_denominator) {
	return p_numerator >= 0 ? (2 * p_numerator + p_denominator) / (2 * p_denominator)
	                        : -((-2 * p_numerator + p_denominator) / (2 * p_denominator));
}

/* The velocity code of a displacement of p_micrometres in one tick: rounded half away from zero, clamped to
 * the code's full scale. */
static inline int16_t netphys_velocity_code_from_um_per_tick(int64_t p_micrometres) {
	netphys_wide code = netphys_rounded_divide((netphys_wide)p_micrometres * NETPHYS_VELOCITY_CODE_FULL_SCALE,
	                                           NETPHYS_VELOCITY_FULL_SCALE_UM_PER_TICK);
	if (code > NETPHYS_VELOCITY_CODE_FULL_SCALE) {
		return NETPHYS_VELOCITY_CODE_FULL_SCALE;
	}
	if (code < -NETPHYS_VELOCITY_CODE_FULL_SCALE) {
		return -NETPHYS_VELOCITY_CODE_FULL_SCALE;
	}
	return (int16_t)code;
}

/* The velocity a code carries, in micrometres per tick: the inverse of netphys_velocity_code_from_um_per_tick,
 * up to its rounding. */
static inline double netphys_velocity_um_per_tick_from_code(int16_t p_code) {
	return (double)p_code * NETPHYS_VELOCITY_FULL_SCALE_UM_PER_TICK / NETPHYS_VELOCITY_CODE_FULL_SCALE;
}

/* Predict.lean dispWith: the displacement of one axis p_lag ticks past sample L, in units of p_full_scale
 * per tick at code 32767, clamped to p_full_scale * p_lag. The samples are the codes at L-2, L-1, L and
 * L+lag. Every division but the last truncates toward zero. */
static inline int64_t netphys_predict_displacement_with(NetphysRounding p_round,
                                                        int64_t p_before_previous,
                                                        int64_t p_previous,
                                                        int64_t p_from,
                                                        int64_t p_to,
                                                        int64_t p_lag,
                                                        int64_t p_full_scale) {
	if (p_lag <= 0) {
		return 0;
	}
	netphys_wide lag = p_lag;
	netphys_wide quantum = NETPHYS_PREDICT_QUANTUM;
	netphys_wide full_scale = p_full_scale;
	netphys_wide acceleration_from = (netphys_wide)(p_to - p_from) * quantum;
	netphys_wide acceleration_before = lag * (p_from - p_previous) * quantum;
	netphys_wide acceleration_earlier = lag * (p_previous - p_before_previous) * quantum;
	netphys_wide acceleration_after = 2 * acceleration_from - acceleration_before;
	netphys_wide acceleration_later = 2 * acceleration_after - acceleration_from;
	netphys_wide tangent_from =
	    netphys_akima_tangent(acceleration_earlier, acceleration_before, acceleration_from, acceleration_after);
	netphys_wide tangent_to =
	    netphys_akima_tangent(acceleration_before, acceleration_from, acceleration_after, acceleration_later);
	/* Closed-form sums over k = 1..lag of the cubic Hermite numerators. */
	netphys_wide sum_1 = lag * (lag + 1) / 2;
	netphys_wide sum_2 = lag * (lag + 1) * (2 * lag + 1) / 6;
	netphys_wide sum_3 = sum_1 * sum_1;
	netphys_wide numerator = (2 * sum_3 - 3 * lag * sum_2 + lag * lag * lag * lag) * p_from * quantum +
	                         (sum_3 - 2 * lag * sum_2 + lag * lag * sum_1) * tangent_from +
	                         (-2 * sum_3 + 3 * lag * sum_2) * p_to * quantum + (sum_3 - lag * sum_2) * tangent_to;
	netphys_wide displacement =
	    p_round(numerator * full_scale, (netphys_wide)NETPHYS_VELOCITY_CODE_FULL_SCALE * quantum * lag * lag * lag);
	netphys_wide cap = full_scale * lag;
	return (int64_t)(displacement > cap ? cap : (displacement < -cap ? -cap : displacement));
}

/* Predict.lean dispUm at the wire's velocity full scale: micrometres. */
static inline int64_t netphys_predict_displacement_um(int64_t p_before_previous,
                                                      int64_t p_previous,
                                                      int64_t p_from,
                                                      int64_t p_to,
                                                      int64_t p_lag) {
	return netphys_predict_displacement_with(netphys_rounded_divide,
	                                         p_before_previous,
	                                         p_previous,
	                                         p_from,
	                                         p_to,
	                                         p_lag,
	                                         NETPHYS_VELOCITY_FULL_SCALE_UM_PER_TICK);
}

/* Predict.lean predictPosUm: p_base plus the displacement, saturated to Int64. */
static inline int64_t netphys_predict_position_um(int64_t p_base,
                                                  int64_t p_before_previous,
                                                  int64_t p_previous,
                                                  int64_t p_from,
                                                  int64_t p_to,
                                                  int64_t p_lag) {
	netphys_wide position =
	    (netphys_wide)p_base + netphys_predict_displacement_um(p_before_previous, p_previous, p_from, p_to, p_lag);
	return position > INT64_MAX ? INT64_MAX : (position < INT64_MIN ? INT64_MIN : (int64_t)position);
}

#endif /* NETPHYS_MOTION_SAMPLE_H */
