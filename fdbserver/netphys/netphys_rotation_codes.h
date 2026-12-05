/*
 * netphys_rotation_codes.h -- the packet's three rotation codes as a unit quaternion (HidamaRot.lean
 * codesToBasis).
 *
 * Swing X and swing Z are a rotation vector with 32767 at pi; the twist about +Y has 65536 to a turn and
 * is applied first. This is floating point with libm: it turns codes into a pose for the physics or the
 * screen. Prediction stays in whole numbers (netphys_motion_sample.h). C99, header-only: the world guest
 * (C) and the wire codec (NetphysWire.cpp) include this one file.
 */
#ifndef NETPHYS_ROTATION_CODES_H
#define NETPHYS_ROTATION_CODES_H

#include <math.h>
#include <stdint.h>

#define NETPHYS_PI 3.141592653589793
#define NETPHYS_SWING_CODES_PER_RADIAN (32767.0 / NETPHYS_PI)
#define NETPHYS_TWIST_CODES_PER_RADIAN (65536.0 / (2.0 * NETPHYS_PI))

/* Hamilton product of two {w, x, y, z} quaternions. */
static inline void netphys_quaternion_multiply(const double p_left[4], const double p_right[4], double r_product[4]) {
	double left_w = p_left[0], left_x = p_left[1], left_y = p_left[2], left_z = p_left[3];
	double right_w = p_right[0], right_x = p_right[1], right_y = p_right[2], right_z = p_right[3];
	r_product[0] = left_w * right_w - left_x * right_x - left_y * right_y - left_z * right_z;
	r_product[1] = left_w * right_x + left_x * right_w + left_y * right_z - left_z * right_y;
	r_product[2] = left_w * right_y - left_x * right_z + left_y * right_w + left_z * right_x;
	r_product[3] = left_w * right_z + left_x * right_y - left_y * right_x + left_z * right_w;
}

/* {w, x, y, z} of swing * twist, in the canonical frame (Y-up, right-handed). */
static inline void netphys_rotation_codes_to_quaternion(const int16_t p_codes[3], double r_quaternion[4]) {
	double swing_vector_x = (double)p_codes[0] / NETPHYS_SWING_CODES_PER_RADIAN;
	double swing_vector_z = (double)p_codes[1] / NETPHYS_SWING_CODES_PER_RADIAN;
	double twist_angle = (double)p_codes[2] / NETPHYS_TWIST_CODES_PER_RADIAN;
	double swing_angle = sqrt(swing_vector_x * swing_vector_x + swing_vector_z * swing_vector_z);
	double axis_x = 1.0;
	double axis_z = 0.0;
	if (swing_angle >= 1e-9) {
		axis_x = swing_vector_x / swing_angle;
		axis_z = swing_vector_z / swing_angle;
	}
	double swing_half = swing_angle * 0.5;
	double swing_sine = sin(swing_half);
	double swing[4] = { cos(swing_half), axis_x * swing_sine, 0.0, axis_z * swing_sine };
	double twist_half = twist_angle * 0.5;
	double twist[4] = { cos(twist_half), 0.0, sin(twist_half), 0.0 };
	netphys_quaternion_multiply(swing, twist, r_quaternion);
}

#endif /* NETPHYS_ROTATION_CODES_H */
