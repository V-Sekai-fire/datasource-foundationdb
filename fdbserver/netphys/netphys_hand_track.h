/*
 * netphys_hand_track.h -- a held cube's hand, dead-reckoned between its holder's pushes.
 *
 * The page pushes the hand only when this model would be off by more than its epsilon, or at least every
 * 16 ticks, so the page and the server must run the same model: the page in JavaScript, the world guest
 * and the gates through this file. A tick without a push carries the newest velocity codes forward, so the
 * three velocity codes always belong to three consecutive ticks, and the prediction is Predict.lean's
 * predictPosUm with the newest code as the target, as net/reconcile.mjs does. A grab starts the hand from
 * rest. The rotation codes hold until the integer spherical makima lands. C99, header-only, no libm.
 */
#ifndef NETPHYS_HAND_TRACK_H
#define NETPHYS_HAND_TRACK_H

#include "netphys_motion_sample.h"

#include <stdint.h>

/* The hand stops moving after this many ticks without a push. The hold lease lapses no later, and the cap
 * keeps the kernel's lag far inside its 128-bit range. */
#define NETPHYS_HAND_TRACK_HORIZON_TICKS 64

/* The world guest welds a held cube to a target that leads the hand along its velocity by this many ticks, so
 * the cube runs with the hand; a difference in the hand's velocity moves the cube this many ticks' worth. */
#define NETPHYS_HOLD_LEAD_TICKS 3

typedef struct NetphysHandTrack { /* NOLINT(modernize-use-using): C99 has no using */
	int64_t positionMicrometres[3]; /* at the last correction */
	int16_t velocityCodes[3]; /* at the last correction */
	int16_t velocityCodesTickBefore[3];
	int16_t velocityCodesTwoTicksBefore[3];
	int16_t rotationCodes[3];
	int64_t ticksSinceCorrection;
} NetphysHandTrack;

/* A grab or a take: the hand at the cube's pose, at rest. */
static inline void netphys_hand_track_grab(NetphysHandTrack* r_track, const NetphysMotionSample* p_pose) {
	for (int axis = 0; axis < 3; axis++) {
		r_track->positionMicrometres[axis] = p_pose->positionMicrometres[axis];
		r_track->velocityCodes[axis] = 0;
		r_track->velocityCodesTickBefore[axis] = 0;
		r_track->velocityCodesTwoTicksBefore[axis] = 0;
		r_track->rotationCodes[axis] = p_pose->rotationCodes[axis];
	}
	r_track->ticksSinceCorrection = 0;
}

/* One tick passes. */
static inline void netphys_hand_track_tick(NetphysHandTrack* r_track) {
	if (r_track->ticksSinceCorrection < NETPHYS_HAND_TRACK_HORIZON_TICKS) {
		r_track->ticksSinceCorrection++;
	}
}

/* A push for this tick. The ticks since the last correction carried its velocity codes. */
static inline void netphys_hand_track_correct(NetphysHandTrack* r_track, const NetphysMotionSample* p_push) {
	for (int axis = 0; axis < 3; axis++) {
		switch (r_track->ticksSinceCorrection) {
		case 0:
			break;
		case 1:
			r_track->velocityCodesTwoTicksBefore[axis] = r_track->velocityCodesTickBefore[axis];
			r_track->velocityCodesTickBefore[axis] = r_track->velocityCodes[axis];
			break;
		default:
			r_track->velocityCodesTwoTicksBefore[axis] = r_track->velocityCodes[axis];
			r_track->velocityCodesTickBefore[axis] = r_track->velocityCodes[axis];
			break;
		}
		r_track->positionMicrometres[axis] = p_push->positionMicrometres[axis];
		r_track->velocityCodes[axis] = p_push->velocityCodes[axis];
		r_track->rotationCodes[axis] = p_push->rotationCodes[axis];
	}
	r_track->ticksSinceCorrection = 0;
}

/* The hand this tick: the predicted position, the carried velocity codes and the held rotation codes. */
static inline void netphys_hand_track_predict(const NetphysHandTrack* p_track, NetphysMotionSample* r_hand) {
	for (int axis = 0; axis < 3; axis++) {
		r_hand->positionMicrometres[axis] = netphys_predict_position_um(p_track->positionMicrometres[axis],
		                                                                p_track->velocityCodesTwoTicksBefore[axis],
		                                                                p_track->velocityCodesTickBefore[axis],
		                                                                p_track->velocityCodes[axis],
		                                                                p_track->velocityCodes[axis],
		                                                                p_track->ticksSinceCorrection);
		r_hand->velocityCodes[axis] = p_track->velocityCodes[axis];
		r_hand->rotationCodes[axis] = p_track->rotationCodes[axis];
	}
}

/* The world guest's hold-sample op: after the opcode and gid, the sample (NETPHYS_MOTION_SAMPLE_BYTES, as
 * netphys_motion_sample_write lays it out) and then its kind as a little-endian u32. */
#define NETPHYS_WORLD_OP_HOLD_SAMPLE 4
#define NETPHYS_HOLD_SAMPLE_GRAB 1
#define NETPHYS_HOLD_SAMPLE_PUSH 2
#define NETPHYS_HOLD_SAMPLE_BYTES (NETPHYS_MOTION_SAMPLE_BYTES + 4)

static inline void netphys_hold_sample_write(uint8_t* r_bytes, uint32_t p_kind, const NetphysMotionSample* p_sample) {
	netphys_motion_sample_write(r_bytes, p_sample);
	for (int byte = 0; byte < 4; byte++) {
		r_bytes[NETPHYS_MOTION_SAMPLE_BYTES + byte] = (uint8_t)(p_kind >> (8 * byte));
	}
}

/* Returns the kind. */
static inline uint32_t netphys_hold_sample_read(const uint8_t* p_bytes, NetphysMotionSample* r_sample) {
	netphys_motion_sample_read(p_bytes, r_sample);
	uint32_t kind = 0;
	for (int byte = 0; byte < 4; byte++) {
		kind |= (uint32_t)p_bytes[NETPHYS_MOTION_SAMPLE_BYTES + byte] << (8 * byte);
	}
	return kind;
}

#endif /* NETPHYS_HAND_TRACK_H */
