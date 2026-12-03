/*
 * NetphysWire.cpp — Plan I Stage 1: the one concrete flow-free translation unit of libnetphys.
 *
 * Holds the EntityPacket + rot swing-twist codec bodies (ported from net/entity-packet.mjs /
 * net/rot.mjs / spec/Hidama/EntityPacket.lean). Pure byte functions: no Txn, no Io, no flow -- this
 * is the TU that proves libnetphys can be a standalone static archive with a flow-free closure.
 *
 * STATUS: SKELETON. The header's codec declarations are commented pending the mechanical port; this TU
 * exists so `add_library(netphys STATIC ...)` configures and builds an archive today.
 */
#include "fdbserver/netphys/NetphysWire.h"

namespace netphys {
// Codec bodies land here (encodeEntityPacket / decodeEntityPacket / decodeRequest / encodeReply /
// encodeRotSwingTwist / decodeRotSwingTwist) when the box frees. See NetphysWire.h for the contract.
} // namespace netphys
