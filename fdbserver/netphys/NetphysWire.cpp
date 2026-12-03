/*
 * NetphysWire.cpp — Plan I: the EntityPacket + rot swing-twist codec bodies (pure, Txn/Io-free).
 *
 * Ported from the canonical Lean specs (domain/spec/Hidama/EntityPacket.lean, domain/rot/
 * HidamaRot.lean), NOT the JS net/*.mjs. The EntityPacket codec is a 1:1 port of the integral core:
 * little-endian field moves, `rot` carried verbatim as three Int16 codes. The rot swing-twist codec
 * ports HidamaRot's codesToBasis / basisToCodes onto a unit quaternion using the Lean quantization
 * constants. No Txn, no Io, no flow: this is the standalone static-archive translation unit that
 * proves libnetphys has a flow-free closure.
 */
#include "fdbserver/netphys/NetphysWire.h"

#include <cmath>

namespace netphys {

namespace {

// ---- little-endian scalar readers/writers (EntityPacket.lean putU32/getU32/... ) ----------------
void putUint32LittleEndian(uint8_t* p_out, uint32_t p_value) {
	for (int byteIndex = 0; byteIndex < 4; byteIndex++) {
		p_out[byteIndex] = (uint8_t)(p_value >> (8 * byteIndex));
	}
}
uint32_t getUint32LittleEndian(const uint8_t* p_in) {
	uint32_t value = 0;
	for (int byteIndex = 0; byteIndex < 4; byteIndex++) {
		value |= ((uint32_t)p_in[byteIndex]) << (8 * byteIndex);
	}
	return value;
}
void putUint64LittleEndian(uint8_t* p_out, uint64_t p_value) {
	for (int byteIndex = 0; byteIndex < 8; byteIndex++) {
		p_out[byteIndex] = (uint8_t)(p_value >> (8 * byteIndex));
	}
}
uint64_t getUint64LittleEndian(const uint8_t* p_in) {
	uint64_t value = 0;
	for (int byteIndex = 0; byteIndex < 8; byteIndex++) {
		value |= ((uint64_t)p_in[byteIndex]) << (8 * byteIndex);
	}
	return value;
}
void putInt64LittleEndian(uint8_t* p_out, int64_t p_value) {
	putUint64LittleEndian(p_out, (uint64_t)p_value);
}
int64_t getInt64LittleEndian(const uint8_t* p_in) {
	return (int64_t)getUint64LittleEndian(p_in);
}
void putInt16LittleEndian(uint8_t* p_out, int16_t p_value) {
	uint16_t unsignedValue = (uint16_t)p_value;
	p_out[0] = (uint8_t)unsignedValue;
	p_out[1] = (uint8_t)(unsignedValue >> 8);
}
int16_t getInt16LittleEndian(const uint8_t* p_in) {
	return (int16_t)((uint16_t)p_in[0] | ((uint16_t)p_in[1] << 8));
}

// EntityPacket field offsets (EntityPacket.lean OFF_*; identical to NetphysServer.cpp EP_*).
enum {
	OFFSET_GID = 0,
	OFFSET_POS = 4,
	OFFSET_VEL = 28,
	OFFSET_ACCEL = 34,
	OFFSET_HLC = 40,
	OFFSET_CLASS_OWNER = 48,
	OFFSET_SUB_INDEX = 52,
	OFFSET_ROT = 56,
	OFFSET_PAYLOAD = 62
};

// EntityPacket.lean Class.ofByte?: a class byte not in this set is not a class (drop the packet).
bool isListedClassByte(uint8_t p_classByte) {
	return p_classByte <= 7 || p_classByte == 128;
}

// HidamaRot.lean quantization: SWING_LSB_PER_RAD = 32767/pi, TWIST_LSB_PER_RAD = 65536/(2*pi).
const double PI = 3.141592653589793;
const double SWING_LSB_PER_RADIAN = 32767.0 / PI;
const double TWIST_LSB_PER_RADIAN = 65536.0 / (2.0 * PI);

// HidamaRot.lean swingCode: round to the nearest LSB, taken as an Int16 (wrapping, as Float.toInt16).
int16_t swingCode(double p_radians) {
	return (int16_t)(int64_t)std::llround(p_radians * SWING_LSB_PER_RADIAN);
}
// HidamaRot.lean twistCode: round, then wrap into [-32768, 32767] so +pi and -pi share a code.
int16_t twistCode(double p_radians) {
	int64_t raw = std::llround(p_radians * TWIST_LSB_PER_RADIAN);
	int64_t wrapped = ((raw + 32768) % 65536 + 65536) % 65536 - 32768;
	return (int16_t)wrapped;
}

// Hamilton product of two {w, x, y, z} quaternions (HidamaRot composes rotations; quaternions are the
// f64 guest's native carrier for the same swing * twist).
void quaternionMultiply(const double p_left[4], const double p_right[4], double r_out[4]) {
	double leftW = p_left[0], leftX = p_left[1], leftY = p_left[2], leftZ = p_left[3];
	double rightW = p_right[0], rightX = p_right[1], rightY = p_right[2], rightZ = p_right[3];
	r_out[0] = leftW * rightW - leftX * rightX - leftY * rightY - leftZ * rightZ;
	r_out[1] = leftW * rightX + leftX * rightW + leftY * rightZ - leftZ * rightY;
	r_out[2] = leftW * rightY - leftX * rightZ + leftY * rightW + leftZ * rightX;
	r_out[3] = leftW * rightZ + leftX * rightY - leftY * rightX + leftZ * rightW;
}

} // namespace

// ---- EntityPacket (EntityPacket.lean encode / decode) -------------------------------------------

void encodeEntityPacket(EntityPacket const& p_packet, uint8_t p_out[ENTITY_PACKET_BYTES]) {
	for (int byteIndex = 0; byteIndex < ENTITY_PACKET_BYTES; byteIndex++) {
		p_out[byteIndex] = 0;
	}
	putUint32LittleEndian(p_out + OFFSET_GID, p_packet.gid);
	for (int axis = 0; axis < 3; axis++) {
		putInt64LittleEndian(p_out + OFFSET_POS + (size_t)axis * 8, p_packet.posUm[axis]);
	}
	for (int axis = 0; axis < 3; axis++) {
		putInt16LittleEndian(p_out + OFFSET_VEL + (size_t)axis * 2, p_packet.vel[axis]);
		putInt16LittleEndian(p_out + OFFSET_ACCEL + (size_t)axis * 2, p_packet.accel[axis]);
		putInt16LittleEndian(p_out + OFFSET_ROT + (size_t)axis * 2, p_packet.rot[axis]);
	}
	putUint64LittleEndian(p_out + OFFSET_HLC, p_packet.hlc);
	putUint32LittleEndian(p_out + OFFSET_CLASS_OWNER, p_packet.classOwner);
	putUint32LittleEndian(p_out + OFFSET_SUB_INDEX, p_packet.subIndex);
	for (size_t payloadIndex = 0; payloadIndex < p_packet.payload.size(); payloadIndex++) {
		p_out[OFFSET_PAYLOAD + payloadIndex] = p_packet.payload[payloadIndex];
	}
}

bool decodeEntityPacket(const uint8_t p_in[ENTITY_PACKET_BYTES], EntityPacket& r_out) {
	r_out.gid = getUint32LittleEndian(p_in + OFFSET_GID);
	for (int axis = 0; axis < 3; axis++) {
		r_out.posUm[axis] = getInt64LittleEndian(p_in + OFFSET_POS + (size_t)axis * 8);
		r_out.vel[axis] = getInt16LittleEndian(p_in + OFFSET_VEL + (size_t)axis * 2);
		r_out.accel[axis] = getInt16LittleEndian(p_in + OFFSET_ACCEL + (size_t)axis * 2);
		r_out.rot[axis] = getInt16LittleEndian(p_in + OFFSET_ROT + (size_t)axis * 2);
	}
	r_out.hlc = getUint64LittleEndian(p_in + OFFSET_HLC);
	r_out.classOwner = getUint32LittleEndian(p_in + OFFSET_CLASS_OWNER);
	r_out.subIndex = getUint32LittleEndian(p_in + OFFSET_SUB_INDEX);
	for (size_t payloadIndex = 0; payloadIndex < r_out.payload.size(); payloadIndex++) {
		r_out.payload[payloadIndex] = p_in[OFFSET_PAYLOAD + payloadIndex];
	}
	return isListedClassByte((uint8_t)(r_out.classOwner >> 24));
}

// ---- authority request / reply ------------------------------------------------------------------

bool decodeRequest(const uint8_t p_in[WIRE_REQUEST_BYTES], WireRequest& r_out) {
	r_out.action = p_in[0];
	r_out.zone = ((uint32_t)p_in[1] << 24) | ((uint32_t)p_in[2] << 16) | ((uint32_t)p_in[3] << 8) | p_in[4];
	r_out.gid = ((uint32_t)p_in[5] << 24) | ((uint32_t)p_in[6] << 16) | ((uint32_t)p_in[7] << 8) | p_in[8];
	r_out.player = ((uint32_t)p_in[9] << 24) | ((uint32_t)p_in[10] << 16) | ((uint32_t)p_in[11] << 8) | p_in[12];
	return r_out.action <= OP_RELEASE;
}

void encodeRequest(WireRequest const& p_request, uint8_t p_out[WIRE_REQUEST_BYTES]) {
	p_out[0] = p_request.action;
	p_out[1] = (uint8_t)(p_request.zone >> 24);
	p_out[2] = (uint8_t)(p_request.zone >> 16);
	p_out[3] = (uint8_t)(p_request.zone >> 8);
	p_out[4] = (uint8_t)p_request.zone;
	p_out[5] = (uint8_t)(p_request.gid >> 24);
	p_out[6] = (uint8_t)(p_request.gid >> 16);
	p_out[7] = (uint8_t)(p_request.gid >> 8);
	p_out[8] = (uint8_t)p_request.gid;
	p_out[9] = (uint8_t)(p_request.player >> 24);
	p_out[10] = (uint8_t)(p_request.player >> 16);
	p_out[11] = (uint8_t)(p_request.player >> 8);
	p_out[12] = (uint8_t)p_request.player;
}

void encodeReply(uint8_t p_outcome, uint32_t p_gid, uint8_t p_out[WIRE_REPLY_BYTES]) {
	p_out[0] = p_outcome;
	p_out[1] = (uint8_t)(p_gid >> 24);
	p_out[2] = (uint8_t)(p_gid >> 16);
	p_out[3] = (uint8_t)(p_gid >> 8);
	p_out[4] = (uint8_t)p_gid;
}

bool decodeReply(const uint8_t p_in[WIRE_REPLY_BYTES], uint8_t& r_outcome, uint32_t& r_gid) {
	r_outcome = p_in[0];
	r_gid = ((uint32_t)p_in[1] << 24) | ((uint32_t)p_in[2] << 16) | ((uint32_t)p_in[3] << 8) | p_in[4];
	return r_outcome <= 3; // COMMITTED/DENIED/CONFLICT/ERR
}

// ---- rot swing-twist (HidamaRot.lean codesToBasis / basisToCodes), on a unit quaternion ---------

void decodeRotSwingTwist(const int16_t p_codes[3], double r_outQuat[4]) {
	double swingVectorX = (double)p_codes[0] / SWING_LSB_PER_RADIAN;
	double swingVectorZ = (double)p_codes[1] / SWING_LSB_PER_RADIAN;
	double twistAngle = (double)p_codes[2] / TWIST_LSB_PER_RADIAN;

	// Swing: angle = |rotation vector|, axis the normalized (x, 0, z) rotation vector.
	double swingAngle = std::sqrt(swingVectorX * swingVectorX + swingVectorZ * swingVectorZ);
	double axisX = 1.0, axisZ = 0.0;
	if (swingAngle >= 1e-9) {
		axisX = swingVectorX / swingAngle;
		axisZ = swingVectorZ / swingAngle;
	}
	double swingHalf = swingAngle * 0.5;
	double swingSin = std::sin(swingHalf);
	double swingQuaternion[4] = { std::cos(swingHalf), axisX * swingSin, 0.0, axisZ * swingSin };

	// Twist about +Y.
	double twistHalf = twistAngle * 0.5;
	double twistQuaternion[4] = { std::cos(twistHalf), 0.0, std::sin(twistHalf), 0.0 };

	// HidamaRot: swing * twist (twist applied first).
	quaternionMultiply(swingQuaternion, twistQuaternion, r_outQuat);
}

void encodeRotSwingTwist(const double p_quat[4], int16_t r_outCodes[3]) {
	double w = p_quat[0], x = p_quat[1], y = p_quat[2], z = p_quat[3];

	// Swing-twist decomposition about +Y: the twist is q projected onto the +Y axis.
	double twistW = w, twistY = y;
	double twistNorm = std::sqrt(twistW * twistW + twistY * twistY);
	if (twistNorm < 1e-9) {
		twistW = 1.0;
		twistY = 0.0;
		twistNorm = 1.0;
	}
	twistW /= twistNorm;
	twistY /= twistNorm;
	double twistAngle = 2.0 * std::atan2(twistY, twistW);

	// swing = q * conj(twist); conj(twist) = {twistW, 0, -twistY, 0}.
	double twistConjugate[4] = { twistW, 0.0, -twistY, 0.0 };
	double quaternion[4] = { w, x, y, z };
	double swing[4];
	quaternionMultiply(quaternion, twistConjugate, swing);

	// Swing rotation vector = angle * axis, read off the swing quaternion's vector part.
	double swingW = swing[0];
	if (swingW < -1.0) {
		swingW = -1.0;
	}
	if (swingW > 1.0) {
		swingW = 1.0;
	}
	double swingAngle = 2.0 * std::acos(swingW);
	double swingSin = std::sqrt(1.0 - swingW * swingW);
	double rotationVectorX = 0.0, rotationVectorZ = 0.0;
	if (swingSin >= 1e-9) {
		rotationVectorX = swingAngle * swing[1] / swingSin;
		rotationVectorZ = swingAngle * swing[3] / swingSin;
	}

	r_outCodes[0] = swingCode(rotationVectorX);
	r_outCodes[1] = swingCode(rotationVectorZ);
	r_outCodes[2] = twistCode(twistAngle);
}

} // namespace netphys
